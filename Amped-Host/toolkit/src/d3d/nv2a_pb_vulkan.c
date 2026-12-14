/**
 * A Vulkan backend for the pushbuffer executor (struct nv2a_pb_backend): the
 * native-Linux sibling of nv2a_pb_metal.m, and a port of it. Where this file
 * does what the Metal backend does, it does it the same way and in the same
 * order, and the comments there apply; what differs is Vulkan's:
 *
 *   on_clear  -> a dynamic-rendering pass with loadOp CLEAR on the surface's
 *                render target (one per guest surface, grown to its largest
 *                clip); a clear of part of it (clip, clear rect) is
 *                vkCmdClearAttachments on the open pass
 *   on_draw   -> vertex-program batches through the program as GLSL
 *                (d3d8_vsh_glsl.c), pre-transformed ones through vs_pass;
 *                pixels through the register combiners as GLSL
 *                (d3d8_combiners_glsl.c) when programmed, else fs_basic.
 *                GLSL becomes SPIR-V with glslang (nv2a_vk_glsl.c, cached on
 *                disk); pipelines go through a VkPipelineCache saved to disk.
 *   on_flip   -> submit without waiting: two frames in flight, each with its
 *                own command buffers, rings and descriptor pools, reused once
 *                the timeline semaphore says the frame two flips back is
 *                done. With the SDL window's Vulkan presenter up
 *                (src/video/fb_present_vulkan.c, whose device this backend
 *                adopts), the surface the walker picked is copied into the
 *                window's back slot on the GPU and published: no CPU copy.
 *                xemu's Vulkan renderer waits for the frame at every flip
 *                (hw/xbox/nv2a/pgraph/vk/draw.c, pgraph_vk_finish); this does
 *                not.
 *   sync_guest -> write a surface back to guest memory when the executor
 *                dumps it, on demand (vk_writeback=lazy, the default) or at
 *                every flip (vk_writeback=always, vk_no_rtt), as Metal.
 *
 * Surfaces as the Metal backend: a render target per guest surface (RT_MAX
 * 32, toolkit 73ed271), every draw scissored to the surface clip (eedf538),
 * a dirty target written back before it is evicted (6407087), 16-bit
 * (R5G6B5) targets sampled directly through a view whose alpha reads 1, the
 * render-target ownership check (nv2a_rt_own) and render.scale. Visibility
 * tests through the shared tracker (nv2a_occ) with occlusion queries, one
 * per render pass a stretch spans, reset from the host.
 *
 * Coordinates: the emitters produce D3D-style clip space (y up, z 0..1), as
 * for Metal; the viewport has a negative height (Vulkan 1.1), so framebuffer
 * rows, scissors and winding are the Metal backend's as they are.
 *
 * Command buffers: the frame's main one, and an upload one submitted ahead
 * of it, which takes every copy into an image made for it (texture uploads,
 * seeds of new render targets): those can be recorded while a pass is open
 * on the main one, as Metal's replaceRegion can. Everything that touches an
 * image the main command buffer already uses goes there, outside a pass.
 *
 * Everything runs on the NV2A ack thread (or the smoke test's main thread),
 * except the window present, which only shares the queue (nvk_queue_lock).
 *
 * Opt-in: RECOMP_PB_BACKEND=vulkan (nv2a_pb_vulkan_register_from_env).
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#if defined(_WIN32)
#include <windows.h>
#endif

#include "amped_gather_trace.h"
#include "amped_gather_fast.h"
#include "nv2a_powder_strip.h"
#include "nv2a_vk_texture_set_memo.h"
#include "nv2a_vk_texture_hash_memo.h"
#if defined(AMPED_SETTINGS_EXPERIMENT)
#include "settings_sampler_probe.h"
#endif
#include "nv2a_vk_core.h"
#ifdef AMPED_TEMPORAL_SDK
#include "nv2a_temporal_sdk.h"
#endif
#include "nv2a_vk_depth_snapshot.h"
#include "nv2a_vk_draw_probe.h"
#include "nv2a_vk_capture_signature.h"
#include "nv2a_vk_mesh_content.h"
#include "amped_draw_env.h"
#include "nv2a_vk_glsl.h"
#include "nv2a_pb_state.h"
#include "nv2a_backend_common.h"
#include "d3d8_glsl.h"
#include "../video/hdr_shaders.h"   /* BO-244: the HDR maths shared with Metal */
#include "d3d8_swizzle.h"
#include "nv2a_texrep.h"
#include "nv2a_texscale.h"
#include "nv2a_texmip.h"
#include "kernel_pause.h"
#include "kernel_pacing.h"
#include "nv2a_texup.h"
#include "recomp_exe_dir.h"
static void scale_prepare_loaded(void);
static void texup_cmd_begin(VkCommandBuffer cb);   /* BO-245 */
static void texup_cmd_end(VkCommandBuffer cb);
void xbox_FrametimeGpu(double gpu_ms, double tu_ms, double tu_pred);   /* kernel.h */
uint64_t xbox_FrametimeThreadCpuNs(uint64_t now);
int  xbox_FrametimeOn(void);
static int ui_scale_log(void);
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include "nv2a_pcache.h"
#include "recomp_env.h"
#include <pthread.h>
#include "../platform/xr_log.h"   /* the print gate (also force-included) */

ptrdiff_t xbox_GetMemoryOffset(void);
size_t xbox_GetMappedSize(void);


#define LOGP "[vulkan] "

extern void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch);
extern int  xbox_FramebufferWindowRunning(void);
extern void xbox_FramebufferWindowPresentPixels(const void *px, uint32_t w, uint32_t h,
                                                uint32_t pitch, uint32_t bpp);
/* The Vulkan window (fb_present_vulkan.c through fb_present_sdl.c): 1 when
 * it presents slot images on the core's device; the back slot (a struct
 * nvk_image *) a frame is copied into, and its publish. */
extern int   xbox_FramebufferWindowVulkan(void);
extern void *xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h);
extern void  xbox_FramebufferWindowPublishTexture(void);

/* ---- shader ABI ------------------------------------------------------------ */

_Static_assert(sizeof(struct nv2a_vp_consts) == 80, "nv2a_vp_consts is not 5 x 16 bytes");
_Static_assert(sizeof(((struct nv2a_pb_vsh *)0)->c) == NV2A_VS_MAX_CONSTANTS * 16,
               "vertex constants are not 192 vec4");
_Static_assert(sizeof(struct nv2a_ps_consts) == 416, "nv2a_ps_consts size changed");

/* D3D8_GLSL_PSCONSTS: the shared constants, then tex_bias, std140. */
typedef struct {
    struct nv2a_ps_consts b;
    float tex_bias[4];
    float bump_mat[4][4];   /* per stage: SET_TEXTURE_SET_BUMP_ENV_MAT 00 01 10 11 */
    float bump_lum[4][4];   /* per stage: x bump-env luminance scale, y offset */
    float hdr[4];           /* BO-110: x the colour bound of the HDR combiners (unread by SDR ones) */
} VkPsConsts;
_Static_assert(offsetof(VkPsConsts, tex_bias) == 416 && offsetof(VkPsConsts, bump_mat) == 432
               && offsetof(VkPsConsts, bump_lum) == 496 && offsetof(VkPsConsts, hdr) == 560
               && sizeof(VkPsConsts) == 576,
               "VkPsConsts tail moved (D3D8_GLSL_PSCONSTS)");

#define VS_C_BYTES  (NV2A_VS_MAX_CONSTANTS * 16)
#define VP_C_BYTES  ((uint32_t)sizeof(struct nv2a_vp_consts))
#define PS_C_BYTES  ((uint32_t)sizeof(VkPsConsts))

/* One expanded vertex of a pass-through batch: attributes 0, 3, 4, 9..12,
 * as Metal's. */
#define VTX_F4 7
static const int s_vtx_attr[VTX_F4] = {0, 3, 4, 9, 10, 11, 12};

static const char s_vs_pass_glsl[] =
    "#version 450\n"
    "layout(set = 0, binding = 1, std140) uniform VpC { vec4 c[3]; uvec4 u[2]; } vp;\n"
    "layout(location = 0) in vec4 a_pos;\n"
    "layout(location = 1) in vec4 a_d0;\n"
    "layout(location = 2) in vec4 a_d1;\n"
    "layout(location = 3) in vec4 a_t0;\n"
    "layout(location = 4) in vec4 a_t1;\n"
    "layout(location = 5) in vec4 a_t2;\n"
    "layout(location = 6) in vec4 a_t3;\n"
    D3D8_GLSL_VS_OUT
    /* Attribute 0 is already in surface pixels (x, y, z, rhw): c[0] is
     * (2/w, -2/h, 1/zmax, 0) and c[1] (-1, 1, 0, 0), as Metal's vs_pass. */
    "void main() {\n"
    "    gl_Position = vec4(a_pos.xy * vp.c[0].xy + vp.c[1].xy,\n"
    "                       clamp(a_pos.z * vp.c[0].z + vp.c[0].w, 0.0, 1.0), 1.0);\n"
    "    o_d0 = a_d0; o_d1 = a_d1;\n"
    "    o_t0 = a_t0; o_t1 = a_t1; o_t2 = a_t2; o_t3 = a_t3;\n"
    "    o_fog = 1.0;\n"
    "    gl_PointSize = 1.0;\n"
    "}\n";

/* Experimental unskinned indexed visibility-box transform. CMAT produces
 * homogeneous surface coordinates; retain W for Vulkan clipping. */
static const char s_vs_occ_ff_glsl[] =
    "#version 450\n"
    "layout(set = 0, binding = 0, std140) uniform VsC { vec4 c[192]; } vs;\n"
    "layout(set = 0, binding = 1, std140) uniform VpC { vec4 c[3]; uvec4 u[2]; } vp;\n"
    "layout(location = 0) in vec4 a_pos;\n"
    "layout(location = 1) in vec4 a_d0;\n"
    "layout(location = 2) in vec4 a_d1;\n"
    "layout(location = 3) in vec4 a_t0;\n"
    "layout(location = 4) in vec4 a_t1;\n"
    "layout(location = 5) in vec4 a_t2;\n"
    "layout(location = 6) in vec4 a_t3;\n"
    D3D8_GLSL_VS_OUT
    "void main() {\n"
    "    vec4 p = vec4(dot(a_pos, vs.c[0]), dot(a_pos, vs.c[1]),\n"
    "                  dot(a_pos, vs.c[2]), dot(a_pos, vs.c[3]));\n"
    "    gl_Position = vec4(p.xy * vp.c[0].xy + p.w * vp.c[1].xy,\n"
    "                       p.z * vp.c[0].z + p.w * vp.c[0].w, p.w);\n"
    "    o_d0 = a_d0; o_d1 = a_d1;\n"
    "    o_t0 = a_t0; o_t1 = a_t1; o_t2 = a_t2; o_t3 = a_t3;\n"
    "    o_fog = 1.0; gl_PointSize = 1.0;\n"
    "}\n";

/* Metal's fs_basic: MODULATE, then the alpha test. */
static const char s_fs_basic_glsl[] =
    "#version 450\n"
    D3D8_GLSL_PSCONSTS
    D3D8_GLSL_FS_IN
    "layout(set = 1, binding = 0) uniform sampler2D tex0;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "void main() {\n"
    "    vec4 c = i_d0;\n"
    "    if (pc.tex_mode.x == 4u) {\n"
    "        c *= clamp(i_t0, 0.0, 1.0);\n"
    "    } else if (pc.tex_mode.x != 0u) {\n"
    "        vec2 uv = i_t0.xy;\n"
    "        if (pc.tex_mode.x == 1u && i_t0.w != 0.0 && i_t0.w != 1.0) uv /= i_t0.w;\n"
    "        c *= texture(tex0, uv * pc.tex_scale[0].xy, pc.tex_bias.x);\n"
    "    }\n"
    "    if (pc.atest.z != 0u) {\n"
    "        float ref = uintBitsToFloat(pc.atest.x);\n"
    "        uint a = uint(clamp(c.a, 0.0, 1.0) * 255.0 + 0.5), r = uint(ref * 255.0 + 0.5);\n"
    "        bool ok = true;\n"
    "        uint f = pc.atest.y;\n"
    "        if      (f == 1u) ok = false;\n"
    "        else if (f == 2u) ok = a <  r;\n"
    "        else if (f == 3u) ok = a == r;\n"
    "        else if (f == 4u) ok = a <= r;\n"
    "        else if (f == 5u) ok = a >  r;\n"
    "        else if (f == 6u) ok = a != r;\n"
    "        else if (f == 7u) ok = a >= r;\n"
    "        if (!ok) discard;\n"
    "    }\n"
    "    o_color = c;\n"
    "}\n";

/* ---- device ---------------------------------------------------------------- */

#define FRAMES_MAX 2
#define RT_FORMAT  VK_FORMAT_B8G8R8A8_UNORM   /* X8R8G8B8's bytes */

/* ---- HDR (BO-110), the Metal design (nv2a_pb_metal.m) ------------------------
 *
 * With HDR on, colour render targets are R16G16B16A16_SFLOAT: blending into
 * them does not clamp, so the title's additive light (lamps, sparks, brake
 * lights, streaks, the bloom's add) passes 1.0 by itself. The HDR variant of
 * the combiner shader (d3d8_combiners_glsl.c) takes its colour bound from
 * pc.hdr.x: s_hdr_hi between the title's scene marks (the 3D of a view,
 * nv2a_pb_stream_tag() == HDR_TAG_SCENE), 1.0 elsewhere (HUD, menus, front
 * end: paper white).
 *
 * The HUD apart, cheaper than Metal's snapshot + compare: when the first UI
 * draw follows a view's 3D (or the flip comes), a compute pass maps the
 * scene in place, only pixels past 1.0 written (or all when the HUD white
 * differs from paper white): a hue-kept shoulder on the brightest channel in
 * linear light, slope 1 at paper white, towards the peak, in units of the
 * HUD's white. The HUD and menus then draw over it at <= 1.0. The presenter
 * takes the frame as extended sRGB with 1.0 = the HUD's white and encodes it
 * for the display (HDR10 PQ). With HDR off nothing here runs: formats,
 * shaders, pipelines and usage flags are the SDR ones. */
#define RT_FORMAT_HDR VK_FORMAT_R16G16B16A16_SFLOAT
#define HDR_TAG_SCENE 1u
static int   s_hdr;               /* the colour targets are half float now */
static int   s_hdr_ab;            /* RECOMP_DEBUG=hdr_ab=n */
static float s_hdr_hi = 64.0f;
static uint64_t s_hdr_draws[2], s_hdr_maps;
#define RT_FMT (s_hdr ? RT_FORMAT_HDR : RT_FORMAT)
static uint16_t s_h8[256];        /* byte / 255 as a half float */

static const struct nvk_core *C;
static VkDevice               s_dev;
static int                    s_failed;
static int                    s_win;           /* the window takes slot images */
static uint32_t               s_max_dim;
static int                    s_frames = FRAMES_MAX;
static VkDeviceSize           s_ubo_align;

static VkSemaphore            s_timeline;
static uint64_t               s_next_serial = 1;   /* the next submit signals it */
static uint64_t               s_done_serial;       /* known complete */

static VkDescriptorSetLayout  s_dsl[2];
static VkPipelineLayout       s_playout;
static VkDescriptorPool       s_set0_pool;
static VkDescriptorSet        s_set0;
static VkPipelineCache        s_pcache;
static VkShaderModule         s_vs_pass, s_vs_occ_ff, s_fs_basic;
static VkQueryPool            s_vkq;
static int                    s_qprecise;

/* Rings: one buffer each, FRAMES_MAX regions; a frame's region is reused
 * when its serial is done. Vertex and index as Metal's; uniform for the
 * three constant blocks of each draw; staging for uploads. */
enum { RING_VB, RING_IB, RING_UB, RING_UP, RING_N };
static struct nvk_buffer s_ring[RING_N];
static VkDeviceSize      s_ring_size[RING_N];      /* per frame */
static VkDeviceSize      s_ring_pos[RING_N];       /* within the frame's region */

typedef struct {
    VkCommandPool     pool;
    VkCommandBuffer  *cbs;
    uint32_t          ncbs, used;
    uint64_t          serial;          /* last submit while this frame was current */
    VkFence           fence;           /* vk_poll=0: signalled by the submit fence_serial */
    uint64_t          fence_serial;    /* 0: not armed */
    VkDescriptorPool *dps;
    uint32_t          ndps, dp_cur;
} Frame;
static Frame    s_fr[FRAMES_MAX];
static int      s_fi;                  /* the frame being recorded */

/* What the main command buffer has bound and set (vk_on_draw); nothing is
 * known of a new one. */
typedef struct {
    VkPipeline    pso;
    VkBool32      ztest, zwrite, stest;
    VkCompareOp   zcmp, scmp;
    VkStencilOp   sop[3];
    uint32_t      srmask, swmask, sref, vw, vh;
    float         slope, bf[4];
    VkRect2D      sr;
    VkFrontFace   front;
    VkCullModeFlags cull;
} DynState;
static DynState s_dyn;
static int      s_dyn_valid;

static VkCommandBuffer s_cmd;          /* main, begun lazily */
static VkCommandBuffer s_up;           /* uploads, submitted ahead of s_cmd */
static int             s_pass;         /* a render pass is open on s_cmd */

/* Resources an in-flight command buffer may still use, freed once the
 * serial they were last recorded under is done. */
typedef struct {
    struct nvk_image  im;
    VkImageView       view2;
    struct nvk_buffer buf;
    VkDescriptorPool  pool;           /* BO-245: an upscaler job's sets */
    uint64_t          serial;
} Garbage;
static Garbage *s_garbage;
static size_t   s_ngarbage, s_garbage_cap;

static uint64_t s_presents, s_clears, s_draws, s_draws_skipped, s_draws_prog,
                s_draws_culled, s_draws_tex, s_tex_uploads, s_tex_rehash,
                s_tex_changed, s_flushes, s_writebacks, s_submit_errors,
                s_pso_created, s_pso_since_save, s_frame_waits, s_frame_wait_ns;

/* BO-128: what the command buffers of the next submit hold, for its line in
 * nvk_submit_note (printed when the device is lost). */
static struct {
    uint32_t draws, passes, zpasses, occ, d2, scaled, uploads, swaps, max_idx;
    uint32_t rt_w, rt_h;
} s_sn;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int vk_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_VK_TRACE) != NULL;
    return on;
}

/* ---- RECOMP_TRACE=vk_frame=<file> -------------------------------------------
 *
 * One CSV line per flip, to say what a frame cost the backend beyond its
 * draws: how many queue submits and why, how many render passes and how many
 * of them went back to a target the frame had already drawn (a tile-based
 * GPU stores and loads the whole target for each), and where the backend
 * called into the driver's waits. The frame's GPU time comes from a pair of
 * timestamp queries round each submit, read four flips later, so a line is
 * written that much after its frame. Off, each site is one load and a
 * branch (s_vf is NULL). */
enum { FL_FLIP, FL_READY, FL_REPORT, FL_POLL, FL_RING, FL_SAMPLER, FL_READBACK, FL_BATCH, FL_DRAW_SPLIT, FL_N };
static const char *const s_flush_reason[FL_N] = {
    "flip", "ready", "report", "poll", "ring", "sampler", "readback", "batch", "draw_split"
};
#define VF_RING 8
#define VF_LAG  4
#define VF_TS   24                     /* submits a frame with a timestamp pair */
typedef struct {
    uint64_t record, record_cpu, flush, flush_cpu, submit, submit_end, lock,
             report_deferred, wait_at_record, record_wait;
    uint32_t draws, commands;
    int reason;
} VkBatchRec;
typedef struct {
    uint64_t present, t_ns;
    uint32_t flip, draws, passes, p_clear, p_load, p_resumed, p_empty, p_maxdraws,
             rt_switch, zload, zresumed, pass_draws,
             d_main, d_square, d_other;   /* draws by target: >= 640 wide, square, the rest */
    uint32_t sub[FL_N];
    uint32_t polls, waits, qres, nts, ready_done;
    uint64_t submit_ns, submit_max_ns, qlock_ns, poll_ns, poll_max_ns, wait_ns,
             qres_ns, endpass_ns, f_total, f_back, f_copy, f_submit, f_pub, f_adv;
    VkBatchRec batch[VF_TS];
} VkFrameRec;
static VkFrameRec   s_vfr[VF_RING];
static VkFrameRec  *s_vf;              /* the frame being recorded; NULL: off */
static FILE        *s_vf_out;
static FILE        *s_batch_out;
static VkQueryPool  s_vf_qp;
static int          s_vf_ts_open;      /* s_cmd has its start timestamp */
static void        *s_vf_last_rt;

/* ---- serials and garbage ---------------------------------------------------- */

/* How far the GPU is. With a timeline semaphore of the driver's own that is
 * one cheap question (vkGetSemaphoreCounterValue), asked wherever it helps.
 * Mesa's Turnip on Qualcomm's KGSL kernel interface (Android) has no such
 * semaphore: Mesa emulates it with a list of pending submits and answers the
 * question by "polling" each with IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID and
 * timeout 0 (vk_sync_timeline_gc_locked -> kgsl_syncobj_wait ->
 * wait_timestamp_safe, Mesa 26.2.4), and on the Retroid Pocket 5's 4.19
 * kernel that call does not return until the GPU has retired the submit:
 * measured 6 ms a call in a heavy frame at 2x, up to 11.9 ms (BO-85). Every
 * question was a wait for all the GPU work submitted so far, so the two
 * frames in flight never overlapped. A submit that signals such a semaphore
 * asks the same question of the oldest pending one
 * (vk_sync_timeline_alloc_point_locked), and waited as long. There
 * (vk_poll=0, the default on Android) the semaphore is not used and the
 * question is never asked: the last submit of a frame signals
 * the frame's fence, the fence is waited for when the frame's slot is taken
 * again (two flips on, long done), and what is known done is what such a
 * wait has shown. Garbage and occlusion slots are freed that much later;
 * occlusion counts are read from the query pool as soon as they are there. */
static int poll_ok(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_VK_POLL);
#if defined(__ANDROID__)
        on = e && *e == '1';
#else
        on = !(e && *e == '0');
#endif
    }
    return on;
}

static void serial_known(uint64_t v)
{
    if (v > s_done_serial)
        s_done_serial = v;
}

static uint64_t serial_done(void)
{
    uint64_t v = 0, t0;
    if (!poll_ok())
        return s_done_serial;
    t0 = s_vf ? now_ns() : 0;
    if (vkGetSemaphoreCounterValue(s_dev, s_timeline, &v) == VK_SUCCESS && v > s_done_serial)
        s_done_serial = v;
    if (s_vf) {
        uint64_t d = now_ns() - t0;
        s_vf->polls++;
        s_vf->poll_ns += d;
        if (d > s_vf->poll_max_ns)
            s_vf->poll_max_ns = d;
    }
    return s_done_serial;
}

/* A GPU wait that did not prove the work done: drawing stops for the run
 * (vk_on_* return early once s_failed is set) and, unless the run is
 * ending anyway (a cancelled wait), the device is reported lost, which tells
 * the player and ends the run (nvk_device_lost). Whatever the wait was for
 * is left as it is: not reset, reused, freed or read. */
static void wait_failed(int outcome, VkResult r, const char *what)
{
    if (!s_failed)
        fprintf(stderr, LOGP "%s: the GPU wait failed (%s): drawing stops\n", what,
                outcome == NVK_WAIT_TIMEOUT ? "timed out for good"
                : outcome == NVK_WAIT_CANCELLED ? "cancelled" : nvk_result_str(r));
    s_failed = 1;
    nvk_wait_fatal(outcome, r, what);
}

/* vk_poll=0: everything submitted so far is waited for through this fence,
 * an empty submit's (nvk_wait_queue): vkQueueWaitIdle, but bounded. */
static VkFence s_idle_fence;

/* Wait until the GPU has finished serial v. 1 when it is proven done; 0
 * when the wait failed (wait_failed has stopped drawing): the caller then
 * leaves alone whatever v's submits use. */
static int serial_wait(uint64_t v, int site)
{
    uint64_t t0;
    VkResult r = VK_SUCCESS;
    int out;
    if (!v || serial_done() >= v)
        return 1;
    if (s_failed)
        return 0;
    t0 = s_vf ? now_ns() : 0;
    if (!poll_ok()) {
        /* No semaphore to wait on (see poll_ok): everything submitted. A
         * readback or a full ring, not a frame's normal path. */
        uint64_t last = s_next_serial - 1;
        if (!s_idle_fence) {
            VkFenceCreateInfo fci;
            memset(&fci, 0, sizeof fci);
            fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (vkCreateFence(s_dev, &fci, NULL, &s_idle_fence) != VK_SUCCESS)
                s_idle_fence = VK_NULL_HANDLE;
        }
        if (s_idle_fence) {
            out = nvk_wait_queue(site, "backend queue", s_idle_fence, &r);
        } else {
            nvk_queue_lock();
            r = vkQueueWaitIdle(C->queue);
            nvk_queue_unlock();
            out = r == VK_SUCCESS ? NVK_WAIT_OK
                  : r == VK_ERROR_DEVICE_LOST ? NVK_WAIT_LOST : NVK_WAIT_ERROR;
        }
        if (out == NVK_WAIT_OK)
            serial_known(last);
    } else {
        out = nvk_wait_timeline(site, "backend serial", s_timeline, v, &r);
        if (out == NVK_WAIT_OK)
            serial_known(v);
    }
    if (s_vf) {
        s_vf->waits++;
        s_vf->wait_ns += now_ns() - t0;
    }
    if (out != NVK_WAIT_OK) {
        char what[96];
        snprintf(what, sizeof what, "backend wait for serial %llu", (unsigned long long)v);
        wait_failed(out, r, what);
        return 0;
    }
    serial_done();
    return 1;
}

static void texture_set_memo_reset(void);

static void garbage_push_(const struct nvk_image *im, VkImageView view2,
                          const struct nvk_buffer *buf, VkDescriptorPool pool)
{
    Garbage *g;
    if (s_ngarbage == s_garbage_cap) {
        size_t nc = s_garbage_cap ? s_garbage_cap * 2 : 64;
        Garbage *n = (Garbage *)realloc(s_garbage, nc * sizeof *n);
        if (!n) {
            /* Out of memory: wait for the GPU and free now; when the
             * wait fails, they are left (drawing has stopped). */
            if (!serial_wait(s_next_serial - 1, NVK_WAIT_SERIAL))
                return;
            texture_set_memo_reset();
            if (im) { struct nvk_image t = *im; nvk_image_free(&t); }
            if (view2) vkDestroyImageView(s_dev, view2, NULL);
            if (buf) { struct nvk_buffer t = *buf; nvk_buffer_free(&t); }
            if (pool) vkDestroyDescriptorPool(s_dev, pool, NULL);
            return;
        }
        s_garbage = n;
        s_garbage_cap = nc;
    }
    g = &s_garbage[s_ngarbage++];
    memset(g, 0, sizeof *g);
    if (im)
        g->im = *im;
    g->view2 = view2;
    if (buf)
        g->buf = *buf;
    g->pool = pool;
    /* Whatever was recorded so far is in this or an earlier serial. */
    g->serial = s_next_serial;
}

static void garbage_push(const struct nvk_image *im, VkImageView view2,
                         const struct nvk_buffer *buf)
{
    garbage_push_(im, view2, buf, VK_NULL_HANDLE);
}

static void garbage_collect(void)
{
    uint64_t done = serial_done();
    size_t i = 0;
    while (i < s_ngarbage) {
        Garbage *g = &s_garbage[i];
        if (g->serial > done) {
            i++;
            continue;
        }
        if (g->view2)
            vkDestroyImageView(s_dev, g->view2, NULL);
        if (g->im.img || g->im.view)
            nvk_image_free(&g->im);
        if (g->buf.buf)
            nvk_buffer_free(&g->buf);
        if (g->pool)
            vkDestroyDescriptorPool(s_dev, g->pool, NULL);
        s_garbage[i] = s_garbage[--s_ngarbage];
    }
}

/* ---- command buffers ---------------------------------------------------------- */

static VkCommandBuffer cb_new(void)
{
    Frame *f = &s_fr[s_fi];
    VkCommandBufferBeginInfo bi;
    VkCommandBuffer cb;

    if (f->used == f->ncbs) {
        VkCommandBufferAllocateInfo ai;
        VkCommandBuffer *n = (VkCommandBuffer *)realloc(f->cbs, (f->ncbs + 8) * sizeof *n);
        if (!n)
            return VK_NULL_HANDLE;
        f->cbs = n;
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = f->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 8;
        if (vkAllocateCommandBuffers(s_dev, &ai, f->cbs + f->ncbs) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        f->ncbs += 8;
    }
    cb = f->cbs[f->used++];
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

#ifdef AMPED_TEMPORAL_SDK
static void temporal_prime_pipelines(void);
#endif

static void ensure_cmd(void)
{
    if (!s_cmd) {
        s_cmd = cb_new();
        s_dyn_valid = 0;
#ifdef AMPED_TEMPORAL_SDK
        /* First game command buffer, after the optional startup animation.
         * No synthetic input, motion, history or feature evaluation. */
        static int checked_dlaa;
        if (s_cmd && !checked_dlaa) {
            checked_dlaa=1;
            uint32_t w=0,h=0;
            nv2a_host_size_x2(640,480,nv2a_host_render_scale_x2(),s_max_dim,&w,&h);
            nvk_temporal_sdk_prepare_dlaa(s_cmd,w,h);
            temporal_prime_pipelines();
        }
#endif
        if (s_cmd)
            texup_cmd_begin(s_cmd);   /* BO-245: the frame's GPU time */
        if (s_vf && s_vf_qp && s_cmd && s_vf->nts < VF_TS) {
            if (s_batch_out) {
                VkBatchRec *b = &s_vf->batch[s_vf->nts];
                b->record = now_ns();
                b->record_cpu = xbox_FrametimeThreadCpuNs(b->record);
                b->wait_at_record = s_vf->wait_ns;
            }
            vkCmdWriteTimestamp(s_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, s_vf_qp,
                                (uint32_t)((s_vf - s_vfr) * 2 * VF_TS + 2 * s_vf->nts));
            s_vf_ts_open = 1;
        }
    }
}

static void ensure_up(void)
{
    if (!s_up)
        s_up = cb_new();
}

/* Visibility tests: the slot counting on the open pass. */
static void occ_pass_begin(void);
static void occ_pass_end(void);
static void occ_after_wait(void);

typedef struct DepthTarget DepthTarget;
typedef struct RenderTarget RenderTarget;
static RenderTarget *s_enc_rt;   /* the target the open pass draws into */
static DepthTarget  *s_enc_dt;   /* and its depth attachment, or NULL */

static void end_encoder(void)
{
    if (s_pass) {
        occ_pass_end();
        if (s_vf) {
            uint64_t t0 = now_ns();
            vkCmdEndRendering(s_cmd);
            s_vf->endpass_ns += now_ns() - t0;
            if (!s_vf->pass_draws)
                s_vf->p_empty++;
            if (s_vf->pass_draws > s_vf->p_maxdraws)
                s_vf->p_maxdraws = s_vf->pass_draws;
        } else {
            vkCmdEndRendering(s_cmd);
        }
        s_pass = 0;
    }
    s_enc_rt = NULL;
    s_enc_dt = NULL;
}

/* Last uniform data placed, per block, so an unchanged block is not placed
 * again; reset with the ring. */
static struct {
    int          valid[3];
    VkDeviceSize off[3];
    uint8_t      vs[VS_C_BYTES];
    uint8_t      vp[sizeof(struct nv2a_vp_consts)];
    uint8_t      ps[sizeof(VkPsConsts)];
} s_umemo;
static VkDescriptorSet s_tset_last;      /* the last texture set, this frame */
static VkImageView     s_tset_views[4];
static VkSampler       s_tset_smp[4];
static NvkTextureSetMemo s_tset_memo;
static int s_tset_memo_on = -1;
static int s_tset_memo_stats;
static uint64_t s_tset_memo_hits, s_tset_memo_allocations;

/* A set is immutable and its pool remains live for the whole batch.
 * Invalidate before reuse can outlive the recorded batch or its handles. */
static void texture_set_memo_reset(void)
{
    if (s_tset_memo_on > 0) {
        s_tset_last = VK_NULL_HANDLE;
        nvk_texture_set_memo_reset(&s_tset_memo);
    }
}

static void rings_reset(void)
{
    int k;
    for (k = 0; k < RING_N; k++)
        s_ring_pos[k] = 0;
    memset(s_umemo.valid, 0, sizeof s_umemo.valid);
}

/* End the open pass, submit what is recorded (uploads first) and, with
 * `wait`, block until the GPU is done with it. After a wait every ring is
 * free again. Returns 0 when drawing has stopped (a lost device, a failed
 * wait): then nothing the GPU may still use was reset, and nothing it
 * wrote is there to be read. */
static int s_flush_fence;    /* the next submit signals the frame's fence */

/* vk_batch: a frame's commands go to the GPU in parts, at the boundaries
 * between render passes, so it draws the first part while the rest is being
 * recorded. With one submit a frame the GPU began only when the CPU had
 * finished, and a frame heavy on both (dense traffic) had the two times one
 * after the other. Never in the middle of a pass: a pass cut in two is
 * stored and loaded again by a tile-based GPU. */
static uint64_t s_batch_draw0, s_batch_t0;   /* s_draws and the time at the last submit */
static int      s_report_defer;              /* a report's counts wait for the pass to end */
static uint64_t s_report_defer_t;

static unsigned batch_draws(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = recomp_env(RENV_VK_BATCH);
#if defined(__ANDROID__)
        n = e && *e ? atoi(e) : 300;
#else
        n = e && *e ? atoi(e) : 0;
#endif
        if (n < 0)
            n = 0;
    }
    return (unsigned)n;
}

static int flush(int wait, int why)
{
    VkCommandBuffer cbs[2];
    VkSubmitInfo si;
    VkTimelineSemaphoreSubmitInfo ti;
    uint64_t serial;
    uint32_t n = 0;
    uint64_t t0 = 0, t1 = 0;
    VkFence fence = VK_NULL_HANDLE;
    VkResult r;
    VkBatchRec *batch = NULL;

    if (s_batch_out && s_cmd && s_vf_ts_open && s_vf) {
        batch = &s_vf->batch[s_vf->nts];
        batch->flush = now_ns();
        batch->flush_cpu = xbox_FrametimeThreadCpuNs(batch->flush);
        batch->record_wait = s_vf->wait_ns - batch->wait_at_record;
        batch->report_deferred = s_report_defer ? s_report_defer_t : 0;
        batch->reason = why;
    }

    end_encoder();
    texture_set_memo_reset();
    if (!s_failed && nvk_core_lost()) {
        /* Lost where the window found it (a wait or a present of its own). */
        fprintf(stderr, LOGP "the device is reported lost: drawing stops\n");
        s_failed = 1;
    }
    if (s_failed) {
        /* The device is gone or a wait failed: nothing more is submitted. */
        s_cmd = VK_NULL_HANDLE;
        s_up = VK_NULL_HANDLE;
        s_flush_fence = 0;
        return 0;
    }
    if (s_flush_fence && (s_cmd || s_up) && s_fr[s_fi].fence && !s_fr[s_fi].fence_serial)
        fence = s_fr[s_fi].fence;
    s_flush_fence = 0;
    if (!s_cmd && !s_up) {
        if (wait) {
            if (!serial_wait(s_next_serial - 1, NVK_WAIT_SERIAL))
                return 0;
            rings_reset();
            s_flushes++;
            occ_after_wait();
        }
        return 1;
    }
    if (s_up) {
        vkEndCommandBuffer(s_up);
        cbs[n++] = s_up;
    }
    if (s_cmd) {
        if (s_vf_ts_open && s_vf && s_vf_qp) {
            vkCmdWriteTimestamp(s_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, s_vf_qp,
                                (uint32_t)((s_vf - s_vfr) * 2 * VF_TS + 2 * s_vf->nts + 1));
            s_vf->nts++;
        }
        s_vf_ts_open = 0;
        texup_cmd_end(s_cmd);
        vkEndCommandBuffer(s_cmd);
        cbs[n++] = s_cmd;
    }
    serial = s_next_serial++;
    memset(&ti, 0, sizeof ti);
    ti.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ti.signalSemaphoreValueCount = 1;
    ti.pSignalSemaphoreValues = &serial;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &ti;
    si.commandBufferCount = n;
    si.pCommandBuffers = cbs;
    if (poll_ok()) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &s_timeline;
    } else {
        si.pNext = NULL;
    }
    if (s_vf)
        t0 = now_ns();
    nvk_queue_lock();
    if (s_vf)
        t1 = now_ns();
    r = vkQueueSubmit(C->queue, 1, &si, fence);
    if (r == VK_SUCCESS) {
        if (batch) {
            batch->submit = t1;
            batch->submit_end = now_ns();
            batch->lock = t1 - t0;
            batch->draws = s_sn.draws;
            batch->commands = n;
        }
        char what[160];
        snprintf(what, sizeof what, "backend flip %llu %s%s: %u draws (%u 2D), %u scaled binds, %u passes"
                 " (%u with depth, last %ux%u), %u occlusion, %u uploads, %u swaps, max %u idx",
                 (unsigned long long)s_presents, why >= 0 && why < FL_N ? s_flush_reason[why] : "?",
                 fence ? " +fence" : "", s_sn.draws, s_sn.d2, s_sn.scaled, s_sn.passes,
                 s_sn.zpasses, s_sn.rt_w, s_sn.rt_h, s_sn.occ, s_sn.uploads, s_sn.swaps,
                 s_sn.max_idx);
        nvk_submit_note(what);
    }
    nvk_queue_unlock();
    memset(&s_sn, 0, sizeof s_sn);
    {
        /* RECOMP_DEBUG=vk_device_lost=<flip>: this submit counts as lost. */
        static long at = -2;
        if (at == -2) {
            const char *e = recomp_env(RENV_VK_DEVICE_LOST);
            at = e && *e ? atol(e) : -1;
        }
        if (at >= 0 && (long)s_presents >= at && !s_failed) {
            fprintf(stderr, LOGP "vk_device_lost=%ld: this submit is treated as lost\n", at);
            r = VK_ERROR_DEVICE_LOST;
        }
    }
    if (fence && r == VK_SUCCESS)
        s_fr[s_fi].fence_serial = serial;
    if (s_vf) {
        uint64_t d = now_ns() - t1;
        s_vf->sub[why]++;
        s_vf->qlock_ns += t1 - t0;
        s_vf->submit_ns += d;
        if (d > s_vf->submit_max_ns)
            s_vf->submit_max_ns = d;
    }
    if (r != VK_SUCCESS) {
        s_submit_errors++;
        if (s_submit_errors <= 4)
            XR_ERROR( LOGP "vkQueueSubmit failed: %s\n", nvk_result_str(r));
        if (r == VK_ERROR_DEVICE_LOST) {
            fprintf(stderr, LOGP "device lost: drawing stops\n");
            s_failed = 1;
            nvk_device_lost("vkQueueSubmit: VK_ERROR_DEVICE_LOST");
        } else {
            /* Out of memory: the batch did not go (the spec leaves its
             * semaphores and fence as they were), so its serial is the next
             * submit's; a wait for it would otherwise be on a value nothing
             * signals. The frame's fence was not taken (fence_serial 0). */
            s_next_serial = serial;
        }
    }
    if (r == VK_SUCCESS)
        s_fr[s_fi].serial = serial;
    s_cmd = VK_NULL_HANDLE;
    s_up = VK_NULL_HANDLE;
    s_flushes++;
    s_report_defer = 0;
    if (batch_draws()) {
        s_batch_draw0 = s_draws;
        s_batch_t0 = now_ns();
    }
    if (s_failed)
        return 0;
    if (wait) {
        /* After a submit that did not go: what went before it. */
        if (!serial_wait(r == VK_SUCCESS ? serial : serial - 1, NVK_WAIT_SERIAL))
            return 0;
        rings_reset();
        occ_after_wait();
    }
    return 1;
}

/* `bytes` from ring k, aligned; on overflow the frame so far is flushed
 * (and waited for) and the ring starts over. Returns the mapped pointer
 * and *off, the offset in the ring's buffer; NULL if it can never fit. */
static void *ring_alloc(int k, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *off)
{
    VkDeviceSize at = (s_ring_pos[k] + align - 1) & ~(align - 1);
    if (bytes > s_ring_size[k])
        return NULL;
    if (at + bytes > s_ring_size[k]) {
        if (!flush(1, FL_RING))   /* resets every ring */
            return NULL;          /* or drawing has stopped */
        at = 0;
    }
    s_ring_pos[k] = at + bytes;
    *off = (VkDeviceSize)s_fi * s_ring_size[k] + at;
    return (uint8_t *)s_ring[k].map + *off;
}

/* ---- render targets: one per guest surface --------------------------------- */

#define DT_MAX 4
struct DepthTarget {
    uint32_t         zeta, w, h;
    uint32_t         hw, hh;     /* host size: w x h at render.scale */
    struct nvk_image im;
    uint64_t         last_use;
    int              fresh;      /* contents undefined: the next pass clears */
    int              amped_readback; /* opt-in D32 depth transfer is supported */
    uint64_t         pass_flip;  /* vk_frame: s_presents + 1 at its last pass */
    struct nvk_image amped_snapshot; /* separate sampled depth image */
    VkImageView alpine_depth;       /* depth-only alias for a sampleable live attachment */
    uint64_t         amped_write_flip, amped_write_gen, amped_copy_gen;
};

/* As Metal: 32 slots hold any frame Burnout 3 draws (14 surfaces in Crash
 * mode); xemu keeps an unbounded surface list. */
#define RT_MAX 32
struct RenderTarget {
    uint32_t         offset;     /* color_offset, as the title set it */
    uint32_t         addr;       /* its guest address (nv2a_pb_dma_resolve) */
    uint32_t         w, h;       /* guest size: the cache key, the mapping */
    uint32_t         hw, hh;     /* host size: the image (render.scale) */
    struct nvk_image im;
    VkImageView      opaque;     /* a view with alpha read as 1 (16-bit) */
    uint64_t         last_use;
    DepthTarget     *dt;         /* the depth buffer its passes attach, or NULL */
    uint32_t         pitch;      /* the guest pitch it was made with */
    int              swz;        /* made as a swizzled surface (format type 2) */
    int              dirty;      /* drawn since its last write-back */
    uint64_t         gen;        /* s_rt_seq at its last clear or draw */
    int              presented;  /* ever picked by present_target */
    uint64_t         pass_flip;  /* vk_frame: s_presents + 1 at its last pass */
    struct nv2a_rt_own own;      /* is the guest memory under it still its own */
};

static RenderTarget  s_rt[RT_MAX];
/* Opt-in Amped bring-up: a host-only color attachment for a guest pass that
 * writes depth with no color surface. It is deliberately outside s_rt so it
 * can never be presented, matched as guest memory, or written back. */
static RenderTarget  s_depth_only_rt;
static struct nvk_buffer s_amped_depth_rb;
static uint64_t      s_rt_seq;   /* bumped by every pass begun and draw recorded */
static DepthTarget   s_dt[DT_MAX];
static uint64_t      s_tick;
static NvkTextureHashMemo s_tex_hash_memo;
static int s_tex_hash_memo_stats;
static uint64_t s_tex_hash_memo_calls, s_tex_hash_memo_reuses;
static uint64_t      s_zclears, s_draws_z, s_rtt_binds, s_self_copies;
static uint64_t      s_stale_drops, s_retired, s_decode_syncs;
static uint64_t      s_grows, s_partial_clears;

/* Called only by explicit core shutdown, after the executor is parked and
 * vkDeviceWaitIdle has returned. The normal Windows process-exit path, like
 * the rest of the backend, leaves device objects to process termination. */
static int world_fx_on(void)
{
#ifdef AMPED_TEMPORAL_SDK
    return nv2a_host_world_fx() != 0;
#else
    return 0;
#endif
}
static void rail_mesh_cleanup(int idle);
static void scene_stream_cleanup(int idle);
static void temporal_skin_cleanup(void);
static void temporal_motion_gpu_cleanup(int idle);
static void temporal_skin_gpu_cleanup(int idle);
#ifdef AMPED_TEMPORAL_SDK
static void temporal_fast_gpu_cleanup(int idle);
#endif
static void temporal_private_gpu_cleanup(int idle)
{
    if (idle) temporal_skin_cleanup();
    temporal_skin_gpu_cleanup(idle);
    temporal_motion_gpu_cleanup(idle);
#ifdef AMPED_TEMPORAL_SDK
    temporal_fast_gpu_cleanup(idle);
#endif
}

/* Independent preview switches, read once on the render thread. */
static struct { int pines, mips, shadow, powder, sampler, edges, snow, drifts, rime, treeline, shutter, frost_fade, snow_pine; } s_preview;
static int preview_flag(const char *name)
{
    const char *value = getenv(name);
    return value && !strcmp(value, "1");
}

/* A managed preset is authoritative. Only unmodded developer builds
 * consult the old individual switches for comparison runs. */
enum { ALPINE_LIGHT = 1, ALPINE_SLOPES = 2, ALPINE_MATERIALS = 4 };
extern unsigned amped_alpine_groups(void);
static int alpine_option(unsigned group, const char *probe)
{
    unsigned enabled = amped_alpine_groups();
    return enabled ? (enabled & group) != 0 : preview_flag(probe);
}

static void foliage_cleanup(int idle);
static void drs_cleanup(int idle);

static void amped_diagnostic_idle_cleanup(int idle)
{
    scene_stream_cleanup(idle);
    temporal_private_gpu_cleanup(idle);
    foliage_cleanup(idle);
    drs_cleanup(idle);
    rail_mesh_cleanup(idle);
    int i;
    nvk_texture_hash_memo_clear(&s_tex_hash_memo);
    if (idle) {
        nvk_image_free(&s_depth_only_rt.im);
        nvk_buffer_free(&s_amped_depth_rb);
        for (i = 0; i < DT_MAX; ++i) {
            if (s_dt[i].alpine_depth) vkDestroyImageView(s_dev,s_dt[i].alpine_depth,NULL);
            s_dt[i].alpine_depth=VK_NULL_HANDLE;
            nvk_image_free(&s_dt[i].amped_snapshot);
        }
    } else {
        memset(&s_depth_only_rt.im, 0, sizeof s_depth_only_rt.im);
        memset(&s_amped_depth_rb, 0, sizeof s_amped_depth_rb);
        for (i = 0; i < DT_MAX; ++i)
            memset(&s_dt[i].amped_snapshot, 0, sizeof s_dt[i].amped_snapshot);
    }
    if (s_enc_rt == &s_depth_only_rt) {
        s_enc_rt = NULL;
        s_enc_dt = NULL;
        s_pass = 0;
    }
    for (i = 0; i < DT_MAX; ++i)
        s_dt[i].amped_copy_gen = s_dt[i].amped_write_gen = s_dt[i].amped_write_flip = 0;
    memset(&s_depth_only_rt, 0, sizeof s_depth_only_rt);
}

static int amped_shadow_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *s = getenv("AMPED_SHADOW_EXPERIMENT");
        enabled = s && !strcmp(s, "1");
    }
    return enabled;
}

/* The mesh probe counts backend flips; window captures use guest flip ids.
 * Emit the paired counters only within three backend frames of its target. */
static int amped_pair_trace(void)
{
    static int parsed, enabled;
    static uint64_t wanted;
    if (!parsed) {
        const char *s = getenv("AMPED_MESH_TRACE_FRAME");
        char *end;
        parsed = 1;
        if (s && *s >= '0' && *s <= '9') {
            errno = 0;
            wanted = strtoull(s, &end, 10);
            enabled = !errno && !*end;
        }
    }
    return enabled && (s_presents >= wanted ? s_presents - wanted : wanted - s_presents) <= 3;
}

static void amped_pair_write(const char *op, const DepthTarget *dt)
{
    static uint64_t last_frame = UINT64_MAX;
    static unsigned written;
    if (!dt || dt->zeta != 0x00FD0600u || !amped_pair_trace()) return;
    if (last_frame != s_presents) { last_frame = s_presents; written = 0; }
    if (written++ < 64)
        (fprintf)(stderr, "[AMPED_PAIR] backend=%llu guest=%u depth_%s zeta=%08X gen=%llu frame=%llu\n",
                  (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
                  op, dt->zeta, (unsigned long long)dt->amped_write_gen,
                  (unsigned long long)dt->amped_write_flip);
    else if (written == 65)
        (fprintf)(stderr, "[AMPED_PAIR] depth writes capped at 64 for backend=%llu\n",
                  (unsigned long long)s_presents);
}

/* Diagnostic only: an exact raw guest zeta offset, e.g. 0x00FD0600. */
static int amped_depth_probe_match(uint32_t zeta)
{
    static int parsed, enabled;
    static uint32_t target;
    if (!parsed) {
        const char *s = getenv("AMPED_DEPTH_READBACK");
        char *end = NULL;
        parsed = 1;
        if (s && *s) {
            unsigned long v = strtoul(s, &end, 0);
            if (end != s && !*end && v <= UINT32_MAX) {
                target = (uint32_t)v;
                enabled = 1;
            }
        }
    }
    return enabled && target == zeta;
}

#include "nv2a_temporal_scene.inc"
#include "nv2a_temporal_motion_probe.inc"
#include "nv2a_dynamic_resolution.inc"

static int wb_always(void)
{
    const char *e = recomp_env(RENV_VK_WRITEBACK);
    return (e && !strcasecmp(e, "always")) || recomp_env(RENV_VK_NO_RTT) != NULL;
}

/* ---- render-target ownership: as Metal (nv2a_backend_common.h) ------------- */

static int alias_check_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_RT_ALIAS_CHECK);
        on = !(e && e[0] == '0');
    }
    return on;
}

static void rt_sync(RenderTarget *rt, uint32_t pitch);
static void rt_free(RenderTarget *rt);

static void rt_own_reset(RenderTarget *rt)
{
    if (!alias_check_on() || !rt->pitch)
        return;
    nv2a_rt_own_reset(&rt->own, (const uint8_t *)xbox_GetMemoryOffset(), rt->addr,
                      rt->pitch, rt->h, (uint32_t)s_presents);
}

static int rt_drop_if_stale(RenderTarget *rt, const char *why)
{
    static int said;
    if (!alias_check_on() || !rt->im.img || !rt->pitch)
        return 0;
    if (!nv2a_rt_own_stale(&rt->own, (const uint8_t *)xbox_GetMemoryOffset(), rt->addr,
                           rt->pitch, rt->h, (uint32_t)s_presents))
        return 0;
    s_stale_drops++;
    if (said < 20 || vk_trace()) {
        said++;
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target dropped (%s): the title"
                " rewrote its %u bytes; last drawn at flip %u, now %llu%s\n",
                rt->offset, rt->w, rt->h, why, rt->pitch * rt->h, rt->own.draw_flip,
                (unsigned long long)s_presents, said == 20 ? " (further drops: the"
                " present summary)" : "");
    }
    rt->dirty = 0;   /* the title's bytes win: no write-back */
    rt_free(rt);
    return 1;
}

static void rt_free(RenderTarget *rt)
{
    if (rt->dirty && rt->presented && rt_drop_if_stale(rt, "evict"))
        return;
    if (rt->dirty && rt->presented)
        rt_sync(rt, rt->pitch);
    if (s_enc_rt == rt)
        end_encoder();
    garbage_push(&rt->im, rt->opaque, NULL);
    memset(rt, 0, sizeof *rt);
}

static DepthTarget *depth_target(uint32_t w, uint32_t h)
{
    uint32_t zeta = nv2a_pb_vsh_state()->zeta_offset;
    DepthTarget *e = NULL, *lru = &s_dt[0];
    int i;

    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (d->im.img && d->zeta == zeta && d->w == w && d->h == h) {
            d->last_use = s_tick;
            return d;
        }
        if (!d->im.img && !e)
            e = d;
        if (d->last_use < lru->last_use)
            lru = d;
    }
    if (!e) {
        e = lru;
        if (getenv("AMPED_DEPTH_LIFETIME_TRACE"))
            (fprintf)(stderr, "[AMPED_DEPTH_LIFE] evict zeta=%08X resolved=%08X size=%ux%u flip=%llu\n",
                      e->zeta, nv2a_pb_dma_resolve(e->zeta), e->w, e->h, (unsigned long long)s_presents);
        if (s_enc_dt == e)
            end_encoder();
        for (i = 0; i < RT_MAX; i++)
            if (s_rt[i].dt == e)
                s_rt[i].dt = NULL;
        if (s_depth_only_rt.dt == e)
            s_depth_only_rt.dt = NULL;
        garbage_push(&e->im, e->alpine_depth, NULL);
        if (e->amped_snapshot.img)
            garbage_push(&e->amped_snapshot, VK_NULL_HANDLE, NULL);
        memset(e, 0, sizeof *e);
    }
    nv2a_host_size_x2(w, h, nv2a_host_render_scale_x2(), s_max_dim, &e->hw, &e->hh);
    VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    int probe_transfer = 0;
    if ((amped_depth_probe_match(zeta) || amped_shadow_enabled()
#ifdef AMPED_TEMPORAL_SDK
        || zeta == 0x0061C000u /* live FX may be enabled after allocation */
#endif
        ) &&
        C->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        VkImageFormatProperties props;
        VkImageUsageFlags wanted = depth_usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        PFN_vkGetPhysicalDeviceImageFormatProperties get_props =
            (PFN_vkGetPhysicalDeviceImageFormatProperties)vkGetInstanceProcAddr(
                C->inst, "vkGetPhysicalDeviceImageFormatProperties");
        if (get_props && get_props(C->phys, C->depth_format,
                VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, wanted, 0, &props) == VK_SUCCESS &&
            e->hw <= props.maxExtent.width && e->hh <= props.maxExtent.height &&
            (props.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) {
            depth_usage = wanted;
            probe_transfer = 1;
        } else {
            (fprintf)(stderr, "[AMPED_DEPTH_PROBE] unsupported D32S8 attachment+transfer usage\n");
        }
    }
#ifdef AMPED_TEMPORAL_SDK
    /* A sampleable depth target avoids a D32S8 copy. Keep the existing
     * transfer fallback when the selected device cannot combine the uses. */
    if (probe_transfer && zeta == 0x0061C000u && (nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK)
        && alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_DIRECT_DEPTH")) {
        VkImageFormatProperties props;
        VkImageUsageFlags sampled=depth_usage|VK_IMAGE_USAGE_SAMPLED_BIT;
        PFN_vkGetPhysicalDeviceImageFormatProperties query =
            (PFN_vkGetPhysicalDeviceImageFormatProperties)vkGetInstanceProcAddr(
                C->inst,"vkGetPhysicalDeviceImageFormatProperties");
        if (query && query(C->phys,C->depth_format,VK_IMAGE_TYPE_2D,VK_IMAGE_TILING_OPTIMAL,
                sampled,0,&props)==VK_SUCCESS && e->hw<=props.maxExtent.width && e->hh<=props.maxExtent.height
                && (props.sampleCounts&VK_SAMPLE_COUNT_1_BIT))
            depth_usage=sampled;
    }
#endif
    VkImageAspectFlags depth_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!nvk_image_new(&e->im, C->depth_format, e->hw, e->hh, 1, depth_usage, depth_aspects)) {
        if (!(depth_usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return NULL;
        depth_usage &= ~VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!nvk_image_new(&e->im,C->depth_format,e->hw,e->hh,1,depth_usage,depth_aspects)) return NULL;
        (fprintf)(stderr,"[ALPINE] sampleable depth unavailable, using a copy\n");
    }
    if (depth_usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
        VkImageViewCreateInfo vi={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image=e->im.img,.viewType=VK_IMAGE_VIEW_TYPE_2D,.format=e->im.format,
            .subresourceRange={VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1}};
        if (vkCreateImageView(s_dev,&vi,NULL,&e->alpine_depth)!=VK_SUCCESS)
            e->alpine_depth=VK_NULL_HANDLE;
        else nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    }
    e->amped_readback = probe_transfer;
    e->zeta = zeta;
    e->w = w;
    e->h = h;
    e->last_use = s_tick;
    e->fresh = 1;
    if (getenv("AMPED_DEPTH_LIFETIME_TRACE"))
        (fprintf)(stderr, "[AMPED_DEPTH_LIFE] create zeta=%08X resolved=%08X size=%ux%u flip=%llu\n",
                  zeta, nv2a_pb_dma_resolve(zeta), w, h, (unsigned long long)s_presents);
    if (e->hw != w)
        fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer (%ux%u host)\n",
                zeta, w, h, e->hw, e->hh);
    else
        fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer\n", zeta, w, h);
    return e;
}

/* Open a pass on rt: with `clear`, loadOp CLEAR to c; else LOAD. As Metal's
 * begin_pass: the depth buffer rt->dt is attached when it has one, zmask
 * (bit 0 depth, bit 1 stencil) clears it to z / st, and a fresh one clears
 * to the far plane and stencil 0. */
static void begin_pass(RenderTarget *rt, int clear, const float c[4],
                       unsigned zmask, float z, uint32_t st)
{
    DepthTarget *dt = rt->dt;
    VkRenderingAttachmentInfo ca, da, sa;
    VkRenderingInfo ri;

    end_encoder();
    if (s_cmd && batch_draws()
            && (s_report_defer || s_draws - s_batch_draw0 >= batch_draws()
                || (s_draws != s_batch_draw0 && now_ns() - s_batch_t0 > 2000000ull)))
        flush(0, s_report_defer ? FL_REPORT : FL_BATCH);
    ensure_cmd();
    rt->dirty = 1;
    rt->gen = ++s_rt_seq;
    nv2a_rt_own_drawn(&rt->own, (uint32_t)s_presents);
    nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    memset(&ca, 0, sizeof ca);
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca.imageView = rt->im.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = rt == &s_depth_only_rt ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
              : clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = rt == &s_depth_only_rt ? VK_ATTACHMENT_STORE_OP_DONT_CARE
               : VK_ATTACHMENT_STORE_OP_STORE;
    if (clear)
        memcpy(ca.clearValue.color.float32, c, 16);
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.extent.width = rt->hw;
    ri.renderArea.extent.height = rt->hh;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (dt) {
        int zc = (zmask & 1u) || dt->fresh, sc = (zmask & 2u) || dt->fresh;
        nvk_image_to(s_cmd, &dt->im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        memset(&da, 0, sizeof da);
        da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        da.imageView = dt->im.view;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        sa = da;
        da.loadOp = zc ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        if (zc && (amped_shadow_enabled() || world_fx_on())) {
            dt->amped_write_flip = s_presents + 1;
            ++dt->amped_write_gen;
            amped_pair_write("clear_pass", dt);
        }
        da.clearValue.depthStencil.depth = (zmask & 1u) ? z : 1.0f;
        sa.loadOp = sc ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        sa.clearValue.depthStencil.stencil = (zmask & 2u) ? (st & 0xFFu) : 0u;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &sa;
        dt->fresh = 0;
    }
    vkCmdBeginRendering(s_cmd, &ri);
    s_sn.passes++;
    s_sn.zpasses += dt != NULL;
    s_sn.rt_w = rt->hw;
    s_sn.rt_h = rt->hh;
    if (s_vf) {
        s_vf->passes++;
        s_vf->pass_draws = 0;
        if (clear)
            s_vf->p_clear++;
        else
            s_vf->p_load++;
        if (!clear && rt->pass_flip == s_presents + 1)
            s_vf->p_resumed++;
        if (s_vf_last_rt != (void *)rt)
            s_vf->rt_switch++;
        s_vf_last_rt = rt;
        rt->pass_flip = s_presents + 1;
        if (dt) {
            if (da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                s_vf->zload++;
                if (dt->pass_flip == s_presents + 1)
                    s_vf->zresumed++;
            }
            dt->pass_flip = s_presents + 1;
        }
    }
    s_pass = 1;
    s_enc_rt = rt;
    s_enc_dt = dt;
    occ_pass_begin();
}

static void begin_encoder(RenderTarget *rt, int clear, const float c[4])
{
    begin_pass(rt, clear, c, 0, 1.0f, 0);
}

/* Bytes into image `im` (level `level`, w x h, tightly packed BGRA8) through
 * the staging ring, on the upload command buffer: im must be new this
 * batch (nothing in s_cmd uses it yet). Leaves it in `final`. */
/* BO-110: BGRA8 bytes as RGBA half floats (n pixels). */
static void hdr_bgra_to_half(uint16_t *o, const uint8_t *p, size_t n)
{
    if (!s_h8[255]) {
        int i;
        for (i = 0; i < 256; i++) {
            /* byte / 255 in [0, 1] as an IEEE half, rounded to nearest. */
            float f = (float)i / 255.0f;
            uint32_t b;
            memcpy(&b, &f, 4);
            if (!i) { s_h8[i] = 0; continue; }
            {
                int e = (int)((b >> 23) & 0xFF) - 127 + 15;
                uint32_t m = b & 0x7FFFFFu;
                if (e <= 0) {           /* subnormal half */
                    m |= 0x800000u;
                    s_h8[i] = (uint16_t)((m >> (14 - e)) + ((m >> (13 - e)) & 1u));
                } else {
                    uint32_t h = ((uint32_t)e << 10) | (m >> 13);
                    if ((m >> 12) & 1u) h++;
                    s_h8[i] = (uint16_t)h;
                }
            }
        }
    }
    while (n--) {
        o[0] = s_h8[p[2]];
        o[1] = s_h8[p[1]];
        o[2] = s_h8[p[0]];
        o[3] = s_h8[p[3]];
        o += 4;
        p += 4;
    }
}

static float hdr_h2f(uint16_t h)
{
    uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FFu, b;
    float f;
    if (!e) return (float)m * (1.0f / 16777216.0f) * ((h & 0x8000u) ? -1.0f : 1.0f);
    if (e == 31) return (h & 0x8000u) ? -65504.0f : 65504.0f;
    b = ((uint32_t)(h & 0x8000u) << 16) | ((e - 15 + 127) << 23) | (m << 13);
    memcpy(&f, &b, 4);
    return f;
}

static int upload_layer(struct nvk_image *im, uint32_t layer, uint32_t level, uint32_t w,
                        uint32_t h, const void *px, VkImageLayout final, int last)
{
    VkDeviceSize off;
    VkBufferImageCopy bc;
    int half = im->format == RT_FORMAT_HDR;
    void *dst = ring_alloc(RING_UP, (VkDeviceSize)w * h * (half ? 8u : 4u), 16, &off);

    if (!dst)
        return 0;
    if (half)
        hdr_bgra_to_half((uint16_t *)dst, (const uint8_t *)px, (size_t)w * h);
    else
        memcpy(dst, px, (size_t)w * h * 4u);
    ensure_up();
    if (!s_up)
        return 0;
    if (im->layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        nvk_image_to(s_up, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&bc, 0, sizeof bc);
    bc.bufferOffset = off;
    bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bc.imageSubresource.mipLevel = level;
    bc.imageSubresource.baseArrayLayer = layer;
    bc.imageSubresource.layerCount = 1;
    bc.imageExtent.width = w;
    bc.imageExtent.height = h;
    bc.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_up, s_ring[RING_UP].buf, im->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    if (last)
        nvk_image_to(s_up, im, final);
    return 1;
}

static int upload_level(struct nvk_image *im, uint32_t level, uint32_t w, uint32_t h,
                        const void *px, VkImageLayout final, int last)
{
    return upload_layer(im, 0, level, w, h, px, final, last);
}

/* BO-110: the format of a colour target of w x h guest pixels with HDR on.
 * Half float where the scene's light is kept: a view (640 wide or more) and
 * the reflections' square faces; the title's small 2D targets (its bloom
 * levels, the radial blur's copy, HUD and front-end pieces) stay BGRA8: they
 * hold what they hold in SDR, at half the bytes, so the bloom adds back what
 * it adds in SDR instead of a low-resolution copy of the scene's light past
 * paper white (blocky round blobs around lamps and sign lights).
 * RECOMP_DEBUG=hdr_rt8=0: every target half float (as before). */
static VkFormat rt_format(uint32_t w, uint32_t h)
{
    static int small8 = -1;
    if (!s_hdr)
        return RT_FORMAT;
    if (small8 < 0) {
        const char *e = recomp_env(RENV_HDR_RT8);
        small8 = !(e && *e == '0');
    }
    {
        VkFormat f = !small8 || w >= 640 || w == h ? RT_FORMAT_HDR : RT_FORMAT;
        static int said;
        if (said++ < 12)
            fprintf(stderr, LOGP "HDR: colour target %ux%u %s\n", w, h,
                    f == RT_FORMAT_HDR ? "half float" : "BGRA8");
        return f;
    }
}

static int rt_image_new(struct nvk_image *im, uint32_t hw, uint32_t hh, uint32_t w, uint32_t h)
{
    return nvk_image_new(im, rt_format(w, h), hw, hh, 1,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                         | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT);
}

/* Keep the experimental path out of ordinary draws and color clears. */
static int depth_only_wanted(int is_clear, uint32_t color_offset,
                             uint32_t color_keep, uint32_t clear_param, int use_z)
{
    if (!getenv("AMPED_DEPTH_ONLY_EXPERIMENT") || color_offset)
        return 0;
    if (is_clear)
        return (clear_param & 3u) != 0 && !(clear_param & 0xF0u);
    return color_keep == 0xFFFFFFFFu && use_z;
}

/* Never seed this attachment from guest VA zero. It exists only to satisfy
 * the existing one-color-attachment pipeline while color writes are masked. */
static RenderTarget *depth_only_surface(void)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    RenderTarget *rt = &s_depth_only_rt;
    uint64_t ww = (uint64_t)g->clip_x + g->clip_w;
    uint64_t hh = (uint64_t)g->clip_y + g->clip_h;
    uint32_t w, h, hw, host_h;

    if (!ww || !hh || ww > 4096 || hh > 4096)
        return NULL;
    w = (uint32_t)ww;
    h = (uint32_t)hh;
    nv2a_host_size_x2(w, h, nv2a_host_render_scale_x2(), s_max_dim, &hw, &host_h);
    if (rt->im.img && rt->w == w && rt->h == h && rt->hw == hw && rt->hh == host_h
            && rt->im.format == rt_format(w, h))
        return rt;
    if (s_enc_rt == rt)
        end_encoder();
    if (rt->im.img)
        garbage_push(&rt->im, VK_NULL_HANDLE, NULL);
    memset(rt, 0, sizeof *rt);
    if (!rt_image_new(&rt->im, hw, host_h, w, h))
        return NULL;
    rt->w = w; rt->h = h; rt->hw = hw; rt->hh = host_h;
    nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    if (getenv("AMPED_DEPTH_LIFETIME_TRACE"))
        (fprintf)(stderr, "[AMPED_DEPTH_ONLY] host-only color attachment %ux%u host=%ux%u\n",
                  w, h, hw, host_h);
    return rt;
}

/* im (w x h guest, hw x hh host, new) from the guest's bytes at addr when
 * the surface is 32-bit, as Metal's rt_seed; else cleared to transparent
 * black, as a new Metal target's margin is. On the upload command buffer;
 * im ends as a colour attachment. */
/* Swizzled render targets (BO-24, as Metal): a surface of format type 2 lies
 * in guest memory in the NV2A's Z order (d3d8_swizzle.h); the seed reads it
 * so and a write-back stores it so, through a linear staging copy. Only a
 * power-of-two size is a swizzled layout. */
static int rt_swz_ok(int swz, uint32_t w, uint32_t h)
{
    return swz && w && h && !(w & (w - 1)) && !(h & (h - 1));
}

static uint8_t *s_swz_lin;
static size_t   s_swz_cap;

static uint8_t *swz_staging(size_t bytes)
{
    if (s_swz_cap < bytes) {
        uint8_t *n = (uint8_t *)realloc(s_swz_lin, bytes);
        if (!n)
            return NULL;
        s_swz_lin = n;
        s_swz_cap = bytes;
    }
    return s_swz_lin;
}

static void rt_seed(struct nvk_image *im, uint32_t addr, uint32_t pitch, uint32_t w,
                    uint32_t h, uint32_t hw, uint32_t hh, int swz)
{
    const uint8_t *src = (const uint8_t *)xbox_GetMemoryOffset() + addr;
    VkDeviceSize off;
    uint8_t *dst;

    if (pitch >= w * 4u && rt_swz_ok(swz, w, h)) {
        uint8_t *lin = swz_staging((size_t)w * h * 4u);
        if (lin) {
            xbox_unswizzle_rect(lin, src, w, h, 4);
            src = lin;
            pitch = w * 4u;
        }
    }

    if (pitch >= w * 4u && im->format == RT_FORMAT_HDR) {
        /* BO-110: a half-float target, seeded through a BGRA8 copy. */
        uint8_t *tmp = (uint8_t *)malloc((size_t)hw * hh * 4u);
        uint16_t *hp = tmp ? (uint16_t *)ring_alloc(RING_UP, (VkDeviceSize)hw * hh * 8u, 16, &off)
                           : NULL;
        if (hp) {
            VkBufferImageCopy bc;
            uint32_t y;
            if (hw == w) {
                for (y = 0; y < h; y++)
                    memcpy(tmp + (size_t)y * w * 4u, src + (size_t)y * pitch, (size_t)w * 4u);
            } else if (hw % w == 0 && hh == h * (hw / w)) {
                nv2a_upscale_nearest32(src, pitch, w, h, hw / w, tmp, hw * 4u);
            } else {
                nv2a_resample_nearest32(src, pitch, w, h, tmp, hw * 4u, hw, hh);
            }
            hdr_bgra_to_half(hp, tmp, (size_t)hw * hh);
            free(tmp);
            ensure_up();
            nvk_image_to(s_up, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            memset(&bc, 0, sizeof bc);
            bc.bufferOffset = off;
            bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bc.imageSubresource.layerCount = 1;
            bc.imageExtent.width = hw;
            bc.imageExtent.height = hh;
            bc.imageExtent.depth = 1;
            vkCmdCopyBufferToImage(s_up, s_ring[RING_UP].buf, im->img,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
            nvk_image_to(s_up, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            return;
        }
        free(tmp);
        pitch = 0;          /* cleared below */
    }
    if (pitch >= w * 4u
            && (dst = (uint8_t *)ring_alloc(RING_UP, (VkDeviceSize)hw * hh * 4u, 16, &off))) {
        VkBufferImageCopy bc;
        if (hw == w) {
            uint32_t y;
            for (y = 0; y < h; y++)
                memcpy(dst + (size_t)y * w * 4u, src + (size_t)y * pitch, (size_t)w * 4u);
        } else if (hw % w == 0 && hh == h * (hw / w)) {
            nv2a_upscale_nearest32(src, pitch, w, h, hw / w, dst, hw * 4u);
        } else {            /* 1.5x */
            nv2a_resample_nearest32(src, pitch, w, h, dst, hw * 4u, hw, hh);
        }
        ensure_up();
        nvk_image_to(s_up, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&bc, 0, sizeof bc);
        bc.bufferOffset = off;
        bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bc.imageSubresource.layerCount = 1;
        bc.imageExtent.width = hw;
        bc.imageExtent.height = hh;
        bc.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(s_up, s_ring[RING_UP].buf, im->img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    } else {
        VkClearColorValue z;
        VkImageSubresourceRange r;
        memset(&z, 0, sizeof z);
        memset(&r, 0, sizeof r);
        r.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.levelCount = 1;
        r.layerCount = 1;
        ensure_up();
        nvk_image_to(s_up, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(s_up, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
    }
    nvk_image_to(s_up, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

/* rt made w x h (guest pixels), what it holds kept at its top left: Metal's
 * rt_grow. The new image is seeded on the upload command buffer, which runs
 * first, and the old contents are copied over it on the main one. */
static int rt_grow(RenderTarget *rt, uint32_t w, uint32_t h)
{
    static int said;
    struct nvk_image im;
    uint32_t hw, hh;
    int keep;

    /* The scale it has now against the scale it would get (in halves: 1.5x
     * is 3), by the sizes each gives its present guest size. */
    {
        uint32_t kw, kh;
        nv2a_host_size_x2(rt->w, rt->h, nv2a_host_render_scale_x2(), s_max_dim, &kw, &kh);
        keep = rt->hw == kw && rt->hh == kh;
    }
    nv2a_host_size_x2(w, h, nv2a_host_render_scale_x2(), s_max_dim, &hw, &hh);
    if (!keep)
        rt_sync(rt, rt->pitch);
    end_encoder();
    if (!rt_image_new(&im, hw, hh, w, h))
        return 0;
    rt_seed(&im, rt->addr, rt->pitch, w, h, hw, hh, rt->swz);
    if (keep) {
        VkImageCopy ic;
        ensure_cmd();
        nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd, &im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&ic, 0, sizeof ic);
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource = ic.srcSubresource;
        ic.extent.width = rt->hw;
        ic.extent.height = rt->hh;
        ic.extent.depth = 1;
        vkCmdCopyImage(s_cmd, rt->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im.img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    }
    if (said++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target grown to %ux%u\n",
                rt->offset, rt->w, rt->h, w, h);
    garbage_push(&rt->im, rt->opaque, NULL);
    rt->opaque = VK_NULL_HANDLE;
    rt->im = im;
    rt->w = w;
    rt->h = h;
    rt->hw = hw;
    rt->hh = hh;
    rt->dt = NULL;
    rt_own_reset(rt);
    s_grows++;
    return 1;
}

/* rt (free) made as the target for the surface at offset, w x h guest,
 * seeded from the guest's bytes there. */
static int rt_make(RenderTarget *rt, uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
                   int swz)
{
    uint32_t hw, hh;

    nv2a_host_size_x2(w, h, nv2a_host_render_scale_x2(), s_max_dim, &hw, &hh);
    if (!rt_image_new(&rt->im, hw, hh, w, h))
        return 0;
    rt->offset = offset;
    rt->addr = nv2a_pb_dma_resolve(offset);
    rt->w = w;
    rt->h = h;
    rt->hw = hw;
    rt->hh = hh;
    rt->pitch = pitch;
    rt->swz = swz;
    rt->last_use = s_tick;
    rt_own_reset(rt);
    rt_seed(&rt->im, rt->addr, pitch, w, h, hw, hh, rt->swz);
    if (hw != w)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host)\n",
                offset, w, h, hw, hh);
    else
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target\n", offset, w, h);
    return 1;
}

/* The render target for the surface at color_offset: Metal's surface(),
 * rule for rule (see the comments there). */
static RenderTarget *surface(void)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t w = g->clip_x + g->clip_w, h = g->clip_y + g->clip_h;
    RenderTarget *free_rt = NULL, *lru = &s_rt[0];
    int i, swz = ((g->format >> 8) & 0xF) == 2;   /* the layout guest memory holds it in */

    if (!g->color_offset || !w || !h || w > 4096 || h > 4096)
        return NULL;
    s_tick++;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->im.img && rt->offset == g->color_offset && rt->w == w && rt->h == h) {
            if (rt_drop_if_stale(rt, "reuse"))
                break;
            rt->last_use = s_tick;
            rt->swz = swz;   /* the guest layout for its next seed or write-back */
            return rt;
        }
    }
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->im.img || rt->offset != g->color_offset || rt->pitch != g->pitch)
            continue;
        if (rt_drop_if_stale(rt, "reuse"))
            break;
        if ((rt->w >= w && rt->h >= h)
                || rt_grow(rt, rt->w > w ? rt->w : w, rt->h > h ? rt->h : h)) {
            rt->last_use = s_tick;
            rt->swz = swz;   /* the guest layout for its next seed or write-back */
            return rt;
        }
        break;
    }
    if (alias_check_on()) {
        uint32_t addr = nv2a_pb_dma_resolve(g->color_offset);
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            if (!rt->im.img || !nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, addr, g->pitch * h))
                continue;
            if (rt_drop_if_stale(rt, "overlap"))
                continue;
            rt_sync(rt, rt->pitch);
            if (s_retired++ < 20)
                fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target retired:"
                        " 0x%08X %ux%u overlaps it\n", rt->offset, rt->w, rt->h,
                        g->color_offset, w, h);
            rt_free(rt);
        }
    }
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->im.img && !free_rt)
            free_rt = rt;
        if (rt->last_use < lru->last_use)
            lru = rt;
    }
    if (!free_rt) {
        /* Out of slots: the least recently used target goes, written back
         * first, presented or not (6407087, BO-47). */
        free_rt = lru;
        if (free_rt->dirty && !rt_drop_if_stale(free_rt, "evict"))
            rt_sync(free_rt, free_rt->pitch);
        if (free_rt->im.img)
            rt_free(free_rt);
    }
    return rt_make(free_rt, g->color_offset, w, h, g->pitch, swz) ? free_rt : NULL;
}

/* ---- visibility tests (declared early: clears pause the count) --------------- */

#define VIS_SLOTS  8192
#define OCC_QSLOTS 16
#define OCC_POOL   (NV2A_OCC_PENDING * 2 + NV2A_OCC_SEG)
#define AMPED_OCC_DRAWS 8
typedef struct AmpedOccDraw {
    uint32_t prim, count, program, inline_data, inline_bytes, start;
    uint32_t color, format, pitch, keep, zeta, clip_x, clip_y, clip_w, clip_h;
    int depth, depth_mask, cull, stencil, alpha, accepted;
    uint32_t depth_func, cull_face, front_face, atest_func, atest_ref;
    float vp_off[4], vp_scale[4];
    VertexAttr attr0;
    uint16_t indices[8];
    unsigned nindices;
    unsigned vertices;
    float matrix[4][4];
    struct { uint32_t index, address; float raw[3], projected[3], w; int projected_ok; } vertex[8];
} AmpedOccDraw;
typedef struct OccQuery {
    int              slot[OCC_QSLOTS];
    uint64_t         serial[OCC_QSLOTS];   /* the submit it is recorded in */
    int              n, ovf;
    unsigned         amped_draws;
    AmpedOccDraw     amped_draw[AMPED_OCC_DRAWS];
    struct OccQuery *next;                 /* free list */
} OccQuery;
static OccQuery         *s_occ_q;          /* the query counting now, or NULL */
static int               s_occ_slot = -1;  /* its slot on the open pass */

static AmpedOccDraw *amped_occ_draw_snapshot(const struct nv2a_pb_draw *d,
                                             const struct nv2a_pb_gpu *g,
                                             const struct nv2a_pb_vsh *v)
{
    static int enabled = -1;
    AmpedOccDraw *s;
    unsigned i;
    if (enabled < 0) enabled = getenv("AMPED_OCC_TRACE") != NULL;
    if (!enabled || !s_occ_q) return NULL;
    i = s_occ_q->amped_draws++;
    if (i >= AMPED_OCC_DRAWS) return NULL;
    s = &s_occ_q->amped_draw[i];
    memset(s, 0, sizeof *s);
    s->prim = d->prim; s->count = d->idx_count; s->program = d->program;
    s->inline_data = d->inline_data; s->inline_bytes = d->inline_bytes; s->start = v->start;
    s->color = g->color_offset; s->format = g->format; s->pitch = g->pitch;
    s->keep = g->color_keep; s->zeta = v->zeta_offset;
    s->clip_x = g->clip_x; s->clip_y = g->clip_y; s->clip_w = g->clip_w; s->clip_h = g->clip_h;
    s->depth = v->depth_enable; s->depth_mask = v->depth_mask; s->depth_func = v->depth_func;
    s->cull = v->cull_enable; s->cull_face = v->cull_face; s->front_face = v->front_face;
    s->stencil = v->stencil_enable; s->alpha = v->atest_enable;
    s->atest_func = v->atest_func; s->atest_ref = v->atest_ref;
    memcpy(s->vp_off, v->vp_off, sizeof s->vp_off);
    memcpy(s->vp_scale, v->vp_scale, sizeof s->vp_scale);
    if (d->attr) s->attr0 = d->attr[0];
    if (d->idx) {
        s->nindices = d->idx_count < 8 ? d->idx_count : 8;
        for (i = 0; i < s->nindices; i++) s->indices[i] = d->idx[i];
    }
    if (getenv("AMPED_OCC_VERTICES") && !d->program && !d->inline_data && d->idx && d->attr &&
        d->attr[0].type == NV2A_VTX_FLOAT && d->attr[0].size == 3 && d->attr[0].stride >= 12) {
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
        unsigned k, n = d->idx_count < 256 ? d->idx_count : 256;
        memcpy(s->matrix, v->c, sizeof s->matrix);
        for (i = 0; mem && i < n && s->vertices < 8; i++) {
            uint32_t ix = d->idx[i];
            uint64_t addr = (uint64_t)d->attr[0].offset + (uint64_t)ix * d->attr[0].stride;
            float in[4], out[4];
            for (k = 0; k < s->vertices && s->vertex[k].index != ix; k++) {}
            if (k != s->vertices) continue;
            if (!((addr >= 0x10000u && addr + 12u <= 0x04000000ull) ||
                  (addr >= 0x80000000ull && addr + 12u <= 0x84000000ull))) continue;
            k = s->vertices++;
            s->vertex[k].index = ix; s->vertex[k].address = (uint32_t)addr;
            memcpy(s->vertex[k].raw, mem + (size_t)addr, 12);
            memcpy(in, s->vertex[k].raw, 12); in[3] = 1.0f;
            for (unsigned row = 0; row < 4; row++)
                out[row] = in[0] * s->matrix[row][0] + in[1] * s->matrix[row][1] +
                           in[2] * s->matrix[row][2] + s->matrix[row][3];
            s->vertex[k].w = out[3];
            if (isfinite(out[3]) && fabsf(out[3]) > 1e-6f &&
                isfinite(out[0]) && isfinite(out[1]) && isfinite(out[2])) {
                s->vertex[k].projected_ok = 1;
                for (unsigned row = 0; row < 3; row++) s->vertex[k].projected[row] = out[row] / out[3];
            }
        }
    }
    return s;
}

/* ---- clears -------------------------------------------------------------------- */

/* A colour clear covers its clip and clear rect only (nv2a_clear_box), as on
 * Metal: a box that is the whole target is a clearing pass, a smaller one
 * vkCmdClearAttachments on a loading pass. A clear is not a zpass sample:
 * the query counting on the pass is ended around it and the count goes on
 * in a new slot. */
static void vk_on_clear(uint32_t param);
static int init(void);
static void occ_query_begin(void);

/* A CLEAR_SURFACE of depth and colour reaches the backend as on_zclear and
 * then on_clear. Each used to open its own pass: one that cleared the depth
 * buffer and loaded the colour, ended at once without a draw, then one that
 * cleared the colour and loaded the depth; on a tile-based GPU the second
 * loads a whole buffer that was just cleared. on_zclear leaves its clear
 * here when on_clear is to follow, and on_clear opens one pass that clears
 * both (or, when its box is not the whole target, the depth-clearing pass
 * as before). */
static struct {
    RenderTarget *rt;
    unsigned      zmask;
    float         z;
    uint32_t      st;
} s_zpend;

static void zpend_flush(void)
{
    if (s_zpend.rt) {
        RenderTarget *rt = s_zpend.rt;
        s_zpend.rt = NULL;
        begin_pass(rt, 0, NULL, s_zpend.zmask, s_zpend.z, s_zpend.st);
    }
}

static void vk_on_clear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    RenderTarget *rt;
    float c[4];
    uint32_t b[4];
    VkClearAttachment ca;
    VkClearRect cr;

    if (!(param & 0xF0) || !init())
        return;
    rt = surface();
    if (!rt || !nv2a_clear_box(g, rt->w, rt->h, b)) {
        zpend_flush();
        return;
    }
    c[0] = (float)((g->clear_color >> 16) & 0xFF) / 255.0f;
    c[1] = (float)((g->clear_color >> 8) & 0xFF) / 255.0f;
    c[2] = (float)(g->clear_color & 0xFF) / 255.0f;
    c[3] = (float)(g->clear_color >> 24) / 255.0f;
    s_clears++;
    if (b[0] == 0 && b[1] == 0 && b[2] == rt->w && b[3] == rt->h) {
        if (s_zpend.rt == rt) {
            s_zpend.rt = NULL;
            begin_pass(rt, 1, c, s_zpend.zmask, s_zpend.z, s_zpend.st);
        } else {
            zpend_flush();
            begin_encoder(rt, 1, c);
        }
        return;
    }
    zpend_flush();
    if (!s_pass || s_enc_rt != rt)
        begin_encoder(rt, 0, NULL);
    memset(&ca, 0, sizeof ca);
    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ca.colorAttachment = 0;
    memcpy(ca.clearValue.color.float32, c, 16);
    memset(&cr, 0, sizeof cr);
    cr.rect.offset.x = (int32_t)((uint64_t)b[0] * rt->hw / rt->w);
    cr.rect.offset.y = (int32_t)((uint64_t)b[1] * rt->hh / rt->h);
    cr.rect.extent.width = (uint32_t)((uint64_t)b[2] * rt->hw / rt->w) - (uint32_t)cr.rect.offset.x;
    cr.rect.extent.height = (uint32_t)((uint64_t)b[3] * rt->hh / rt->h) - (uint32_t)cr.rect.offset.y;
    cr.layerCount = 1;
    if (!cr.rect.extent.width || !cr.rect.extent.height)
        return;
    if (s_occ_slot >= 0) {
        occ_pass_end();
        vkCmdClearAttachments(s_cmd, 1, &ca, 1, &cr);
        occ_query_begin();
    } else {
        vkCmdClearAttachments(s_cmd, 1, &ca, 1, &cr);
    }
    s_partial_clears++;
}

static void vk_on_zclear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    RenderTarget *rt;
    DepthTarget *dt;

    if (getenv("AMPED_DEPTH_SOURCE_TRACE") && v->zeta_offset == 0x00FD0600u) {
        static unsigned samples;
        if (samples++ < 16)
            (fprintf)(stderr, "[AMPED_DEPTH_SOURCE] clear param=%08X color=%08X format=%08X flip=%llu\n",
                      param, g->color_offset, g->format, (unsigned long long)s_presents);
    }

    if (!(param & 3u) || !init())
        return;
    rt = surface();
    if (!rt && depth_only_wanted(1, g->color_offset, g->color_keep, param, 1))
        rt = depth_only_surface();
    if (!rt)
        return;
    dt = depth_target(rt->w, rt->h);
    if (!dt)
        return;
    if (param & 1u)
        s_zclears++;
    zpend_flush();
    if (param & 1u) {
        if (s_drs.source && dt->zeta == 0x0061C000u) drs_resolve(rt);
        scene_depth_before_clear(rt, dt);
    }
    if (param & 0xF0) {
        /* on_clear follows for the same CLEAR_SURFACE and opens the pass. */
        rt->dt = dt;
        s_zpend.rt = rt;
        s_zpend.zmask = param & 3u;
        s_zpend.z = nv2a_zclear_depth(g->format, v->zclear);
        s_zpend.st = v->zclear & 0xFFu;
        return;
    }
    if (s_pass && s_enc_rt == rt && s_enc_dt == dt && rt->dt == dt) {
        /* The pass on this target is open with this depth buffer: clear in
         * it. Ending it for a clearing pass would store and load the colour
         * for nothing. As a colour clear, not a zpass sample. */
        VkClearAttachment ca;
        VkClearRect cr;
        int counting = s_occ_slot >= 0;
        memset(&ca, 0, sizeof ca);
        ca.aspectMask = ((param & 1u) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                      | ((param & 2u) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca.clearValue.depthStencil.depth = nv2a_zclear_depth(g->format, v->zclear);
        ca.clearValue.depthStencil.stencil = v->zclear & 0xFFu;
        memset(&cr, 0, sizeof cr);
        cr.rect.extent.width = rt->hw < dt->hw ? rt->hw : dt->hw;
        cr.rect.extent.height = rt->hh < dt->hh ? rt->hh : dt->hh;
        cr.layerCount = 1;
        if (counting)
            occ_pass_end();
        vkCmdClearAttachments(s_cmd, 1, &ca, 1, &cr);
        if (counting)
            occ_query_begin();
        rt->gen = ++s_rt_seq;
        if ((param & 1u) && (amped_shadow_enabled() || world_fx_on())) {
            dt->amped_write_flip = s_presents + 1;
            ++dt->amped_write_gen;
            amped_pair_write("clear_open", dt);
        }
        if (param & 1u)
            amped_depth_probe(dt, 1, nv2a_zclear_depth(g->format, v->zclear), 0);
        return;
    }
    rt->dt = dt;
    begin_pass(rt, 0, NULL, param & 3u, nv2a_zclear_depth(g->format, v->zclear),
               v->zclear & 0xFFu);
    if (param & 1u)
        amped_depth_probe(dt, 1, nv2a_zclear_depth(g->format, v->zclear), 0);
}

/* ---- shaders -------------------------------------------------------------------- */

static uint64_t s_compile_errors, s_vs_compiled, s_fs_compiled, s_glsl_compiles;
#define COUNT(x) __atomic_add_fetch(&(x), 1, __ATOMIC_RELAXED)

/* ---- the shader and pipeline tables, and who builds into them --------------------
 *
 * s_vs, s_fs and s_pso are filled by two threads: the ack thread, with what
 * a draw needs and the tables lack, and the pre-warm thread (pc_prewarm),
 * with the key list from disk, so that a start with a list builds nothing on
 * the ack thread (as the Metal backend). s_pc_mu guards the tables' slots; an
 * entry never moves or goes once it is in, so the ack thread keeps its memos
 * without the lock. Every build is counted by thread and kind
 * (RECOMP_TRACE=pcache logs each, =<file> adds one CSV line a flip). */
static pthread_mutex_t s_pc_mu = PTHREAD_MUTEX_INITIALIZER;
enum { PC_VS = 0, PC_FS = 1, PC_PSO = 2,
       PC_FS_HDR = 3 };   /* BO-110: a combiner state's HDR variant (a build without HDR skips the type) */
static const char *const s_pc_kind[3] = { "vs", "fs", "pso" };
static struct {
    uint64_t n[2][3], ns[2][3];          /* [ack thread, pre-warm][kind] */
    uint64_t rt_flip_n, rt_flip_ns;      /* ack thread, since the last flip */
    uint64_t rt_10s;                     /* ack thread, first 10 s of the process */
    double   rt_max_ms;
} s_cs;
static int      s_pc_trace;              /* RECOMP_TRACE=pcache */
static FILE    *s_pc_csv;                /* RECOMP_TRACE=pcache=<file> */
static uint64_t s_t0_ns;                 /* process start, for the trace */

static uint64_t now_ns(void);
__attribute__((constructor)) static void pc_t0(void)
{
    s_t0_ns = now_ns();
}

/* One build done: counted, and logged under RECOMP_TRACE=pcache. */
static void pc_note(int prewarm, int kind, uint64_t t_start, const char *what)
{
    uint64_t t = now_ns(), ns = t - t_start;
    double ms = (double)ns / 1e6, at = (double)(t - s_t0_ns) / 1e9;
    pthread_mutex_lock(&s_pc_mu);
    s_cs.n[prewarm][kind]++;
    s_cs.ns[prewarm][kind] += ns;
    if (!prewarm) {
        s_cs.rt_flip_n++;
        s_cs.rt_flip_ns += ns;
        if (at < 10.0)
            s_cs.rt_10s++;
        if (ms > s_cs.rt_max_ms)
            s_cs.rt_max_ms = ms;
    }
    nv2a_pcache_stat_built(prewarm, kind, ns);
    pthread_mutex_unlock(&s_pc_mu);
    if (s_pc_trace)
        fprintf(stderr, LOGP "pcache: compiled %s %s on the %s thread: %.2f ms at %.3f s\n",
                s_pc_kind[kind], what, prewarm ? "pre-warm" : "ack", ms, at);
}

/* The ack thread missed while the start-up pre-warm is still on the
 * pipelines of the key list and their shaders (the first frames of a start,
 * which race it): what it needs is most likely on its way, so it waits for
 * that key instead of compiling the same thing beside it (pc_wait_more:
 * look again every half millisecond until it is there, the pipelines' part
 * is done, or the time is up).
 *
 * Bounded so that it cannot reach gameplay: only the pre-warm the backend
 * starts with has this part (a later one, after a pre-build has added to the
 * list, is never waited for), and all waits together end 3 s after it
 * started, which is 3 s after the title's first draw. Past that the ack
 * thread compiles what it needs itself, as without a list. Each wait is
 * logged. */
static int      s_pc_warming;           /* a pre-warm thread is running (atomic) */
static int      s_pc_warm_urgent;       /* the first one is on the pipelines' part (atomic) */
static uint64_t s_pc_wait_until;        /* the ack thread's waits end here */
static uint64_t s_pc_waits, s_pc_wait_ns;
#define PC_WARMING() __atomic_load_n(&s_pc_warm_urgent, __ATOMIC_ACQUIRE)
static uint64_t s_pc_cap_ns = 180000000000ull;  /* BO-208: the most the title is held, in all */
static uint64_t s_pc_hold_t0;                    /* when the first pre-warm began */
static int pc_wait_more(void)
{
    uint64_t now;
    if (!PC_WARMING())
        return 0;
    now = now_ns();
    if (now >= __atomic_load_n(&s_pc_wait_until, __ATOMIC_ACQUIRE)) {
        /* BO-208: past the first 3 s, still holding while the pre-warm is doing
         * real compiling (a driver, OS or shader-generator change that the
         * lists could not tell beforehand): a build with the caches warm is
         * lookups and has spent far less than this by now. */
        uint64_t busy = s_cs.ns[1][0] + s_cs.ns[1][1] + s_cs.ns[1][2];
        if (now >= s_pc_hold_t0 + s_pc_cap_ns || busy < 400000000ull)
            return 0;
        __atomic_store_n(&s_pc_wait_until, now + 1000000000ull, __ATOMIC_RELEASE);
    }
    nv2a_pcache_stat_waiting(1);        /* the window shows a line meanwhile */
    usleep(500);
    return 1;
}
static void pc_waited(uint64_t t0, const char *what)
{
    uint64_t t = now_ns();
    nv2a_pcache_stat_waiting(0);
    s_pc_waits++;
    s_pc_wait_ns += t - t0;
    fprintf(stderr, LOGP "pcache: the ack thread waited %.1f ms for the pre-warm's %s"
            " at %.3f s\n", (double)(t - t0) / 1e6, what, (double)(t - s_t0_ns) / 1e9);
}

/* Any thread. */
static VkShaderModule module_from_glsl(enum nvk_stage stage, const char *src, const char *what)
{
    char err[2048];
    const uint32_t *w;
    size_t n;
    int compiled;
    VkShaderModuleCreateInfo ci;
    VkShaderModule m = VK_NULL_HANDLE;

    if (!nvk_glsl_spirv(stage, src, &w, &n, &compiled, err, sizeof err)) {
        if (COUNT(s_compile_errors) <= 4)
            XR_ERROR( LOGP "\x1b[1;31m%s: GLSL compile failed: %s\x1b[0m\n%s\n",
                    what, err, src);
        return VK_NULL_HANDLE;
    }
    if (compiled)
        COUNT(s_glsl_compiles);
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = n * 4;
    ci.pCode = w;
    if (vkCreateShaderModule(s_dev, &ci, NULL, &m) != VK_SUCCESS) {
        COUNT(s_compile_errors);
        XR_ERROR( LOGP "%s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    if (vk_trace())
        fprintf(stderr, LOGP "%s: %s (%zu words)\n", what,
                compiled ? "compiled" : "from the SPIR-V cache", n);
    return m;
}

#define VS_MAX 2048
typedef struct {
    uint32_t       hash;
    uint16_t       inputs;
    int            used, bad;
    uint64_t       kid;       /* nv2a_fnv64 of the slots: the disk key's id */
    VkShaderModule mod;
} VsEntry;
static VsEntry s_vs[VS_MAX];

/* The key list on disk (nv2a_pcache.h, the Metal pipeline cache's format):
 * what was built, as keys (types PC_VS, PC_FS, PC_PSO), so the next start
 * builds it before the title draws with it (pc_prewarm). */
#define PC_VS_PASS  1ull      /* ids of the two built-in shaders */
#define PC_FS_BASIC 2ull
#define PC_VS_OCC_FF 3ull     /* opt-in fixed-function visibility proxy */
static nv2a_pcache *s_pcf;
static pthread_mutex_t s_pcf_mu = PTHREAD_MUTEX_INITIALIZER;   /* s_pcf itself */
static void pc_put(uint32_t type, const void *data, uint32_t len);
static void pc_warm_begin(int first);

/* The module for `n` slots of program (up to its FINAL), or VK_NULL_HANDLE;
 * its inputs in *inputs. Any thread: `parsed` and `glsl` (65536) are the
 * caller's. */
static VkShaderModule vs_build(const uint32_t *slots, int n, uint32_t hash, uint16_t *inputs,
                               NV2AVshProgram *parsed, char *glsl, int prewarm)
{
    VkShaderModule m = VK_NULL_HANDLE;
    uint64_t t = now_ns();
    char what[32];

    snprintf(what, sizeof what, "program %08X", hash);
    d3d8_vsh_parse(slots, n, parsed);
    extern int nvk_board_powder_enabled(void);
    unsigned flags = D3D8_GLSL_SCREEN_SPACE | (nvk_board_powder_enabled() ? 256u : 0u);
    if ((flags & 256u) && hash == 0x1cd0b088u && parsed->inputs_read == 7u)
        flags |= 512u; /* Retail board-powder vertex layout, including prewarm. */
    if (d3d8_vsh_generate_glsl(parsed, flags, glsl, 65536) <= 0) {
        COUNT(s_compile_errors);
        fprintf(stderr, LOGP "%s: no GLSL\n", what);
    } else if ((m = module_from_glsl(NVK_STAGE_VERTEX, glsl, what)) != VK_NULL_HANDLE) {
        *inputs = parsed->inputs_read;
        COUNT(s_vs_compiled);
        pc_note(prewarm, PC_VS, t, what);
    }
    return m;
}

/* s_pc_mu held. */
static VsEntry *vs_find(uint32_t hash)
{
    int i;
    for (i = 0; i < VS_MAX; i++)
        if (s_vs[i].used && s_vs[i].hash == hash)
            return &s_vs[i];
    return NULL;
}

/* s_pc_mu held. A free entry taken for `hash`, or NULL when the table is full. */
static VsEntry *vs_take(uint32_t hash, uint64_t kid, VkShaderModule mod, uint16_t inputs)
{
    int i;
    for (i = 0; i < VS_MAX && s_vs[i].used; i++)
        ;
    if (i == VS_MAX)
        return NULL;
    s_vs[i].hash = hash;
    s_vs[i].kid = kid;
    s_vs[i].mod = mod;
    s_vs[i].inputs = inputs;
    s_vs[i].bad = mod ? 0 : 1;
    s_vs[i].used = 1;
    return &s_vs[i];
}

/* The id of a vertex program's key: nv2a_fnv64 of its slots. */
static uint64_t vs_kid(const void *slots, size_t bytes)
{
    uint64_t kid = nv2a_fnv64(slots, bytes, NV2A_FNV64_INIT);
    extern int nvk_board_powder_enabled(void);
    if (nvk_board_powder_enabled())
        kid ^= 0x424f415244505453ull;
    return kid <= PC_FS_BASIC ? kid + 3 : kid;
}

/* As Metal's vs_cache: the program from its start slot, parsed, emitted as
 * GLSL with the screen-space epilogue, keyed by nv2a_vsh_program_hash. */
static VsEntry *vs_cache(void)
{
    static NV2AVshProgram parsed;
    static char glsl[65536];
    static struct { int valid; uint32_t dwords, start; VsEntry *e; } memo;
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t hash, len = 0;
    VsEntry *e;

    if (memo.valid && memo.dwords == v->prog_dwords && memo.start == v->start)
        return memo.e;
    hash = nv2a_vsh_program_hash(v, &len);
    if (!hash)
        hash = 1;
    pthread_mutex_lock(&s_pc_mu);
    e = vs_find(hash);
    pthread_mutex_unlock(&s_pc_mu);
    if (!e && PC_WARMING()) {
        uint64_t t0 = now_ns();
        do {
            pthread_mutex_lock(&s_pc_mu);
            e = vs_find(hash);
            pthread_mutex_unlock(&s_pc_mu);
        } while (!e && pc_wait_more());
        pc_waited(t0, "vertex shader");
    }
    if (!e) {
        const uint32_t *slots = &v->prog[v->start][0];
        uint16_t inputs = 0;
        VkShaderModule mod;
        if (!len || len > NV2A_VSH_SLOTS - v->start)
            len = NV2A_VSH_SLOTS - v->start;
        mod = vs_build(slots, (int)len, hash, &inputs, &parsed, glsl, 0);
        pthread_mutex_lock(&s_pc_mu);
        if ((e = vs_find(hash)) != NULL) {
            if (mod)                    /* the pre-warm thread was first */
                vkDestroyShaderModule(s_dev, mod, NULL);
            mod = VK_NULL_HANDLE;
        } else {
            e = vs_take(hash, vs_kid(slots, (size_t)len * 16u), mod, inputs);
        }
        pthread_mutex_unlock(&s_pc_mu);
        if (!e)
            return NULL;                /* the table is full */
        if (mod) {
            pc_put(PC_VS, slots, len * 16u);
            pc_warm_begin(0);           /* BO-208: the manifest's pipelines for a program only the title assembles */
        }
    }
    memo.valid = 1;
    memo.dwords = v->prog_dwords;
    memo.start = v->start;
    memo.e = e->bad ? NULL : e;
    return memo.e;
}

#define FS_MAX 2048
typedef struct {
    uint32_t          hash;
    int               bad;
    int               hdr;      /* BO-110: the HDR variant */
    uint64_t          kid;
    NV2ACombinerState st;
    VkShaderModule    mod;
} FsEntry;
static FsEntry *s_fs;         /* FS_MAX, allocated in init */
static int      s_fs_n;

/* The module for combiner state `st`, or VK_NULL_HANDLE. Any thread: `glsl`
 * (65536) is the caller's. */
static VkShaderModule fs_build(const NV2ACombinerState *st, uint32_t hash, char *glsl,
                               int prewarm, int hdr)
{
    VkShaderModule m = VK_NULL_HANDLE;
    uint64_t t = now_ns();
    char what[32];

    snprintf(what, sizeof what, "combiners %08X", hash);
    if ((hdr ? d3d8_combiners_generate_glsl_hdr(st, glsl, 65536)
             : d3d8_combiners_generate_glsl(st, glsl, 65536)) <= 0) {
        COUNT(s_compile_errors);
        fprintf(stderr, LOGP "%s: no GLSL\n", what);
    } else if ((m = module_from_glsl(NVK_STAGE_FRAGMENT, glsl, what)) != VK_NULL_HANDLE) {
        COUNT(s_fs_compiled);
        pc_note(prewarm, PC_FS, t, what);
    }
    return m;
}

/* s_pc_mu held. */
static FsEntry *fs_find(uint32_t hash, const NV2ACombinerState *st, int hdr)
{
    int n;
    for (n = 0; n < s_fs_n; n++)
        if (s_fs[n].hash == hash && s_fs[n].hdr == hdr && !memcmp(&s_fs[n].st, st, sizeof *st))
            return &s_fs[n];
    return NULL;
}

/* The id of a combiner state's key (its HDR variant's apart: the pipelines'
 * records name the one they use). */
static uint64_t fs_kid(const void *st, size_t bytes, int hdr)
{
    uint64_t kid = nv2a_fnv64(st, bytes, NV2A_FNV64_INIT);
    if (hdr)
        kid ^= 0x4844520000000000ull;
    return kid <= PC_FS_BASIC ? kid + 3 : kid;
}

/* The HDR variant's id from the SDR one's (fs_kid; its guard aside). */
static uint64_t fs_kid_hdr_of(uint64_t sdr_kid)
{
    uint64_t kid = sdr_kid ^ 0x4844520000000000ull;
    return kid <= PC_FS_BASIC ? kid + 3 : kid;
}

/* s_pc_mu held. The next entry taken for `st`, or NULL when the table is full. */
static FsEntry *fs_take(uint32_t hash, const NV2ACombinerState *st, VkShaderModule mod, int hdr)
{
    FsEntry *e;
    if (s_fs_n == FS_MAX)
        return NULL;
    e = &s_fs[s_fs_n];
    e->hash = hash;
    e->st = *st;
    e->mod = mod;
    e->hdr = hdr;
    e->bad = mod ? 0 : 1;
    e->kid = fs_kid(st, sizeof *st, hdr);
    s_fs_n++;               /* last: fs_find reads up to it */
    return e;
}

static uint32_t fnv(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t h = 0x811c9dc5u;
    while (n--) {
        h ^= *b++;
        h *= 0x01000193u;
    }
    return h;
}

typedef struct nv2a_stage Stage;
static Stage s_stage[4];

/* Identify the original dense board plume, including the material bytes. */
static int board_powder(const struct nv2a_pb_draw *draw, const struct nv2a_pb_gpu *gpu,
                        const struct nv2a_pb_vsh *shader)
{
    extern int nvk_board_powder_enabled(void);
    const Stage *t = &s_stage[3];
    if (draw->prim != 1 || !nvk_board_powder_enabled() || !gpu->blend_enable
            || !shader->depth_enable || shader->depth_mask || shader->stencil_enable
            || !shader->rc_set || (shader->rc_ctl & 0xffu) != 1
            || shader->rc_cicw[0] != 0x0b040000u || shader->rc_aicw[0] != 0x1b140000u
            || shader->rc_cocw[0] != 0x00000c00u || shader->rc_aocw[0] != 0x00000c00u
            || shader->rc_fcw0 != 0x0000000cu || shader->rc_fcw1 != 0x00001c80u)
        return 0;
    if (!t->valid || t->mode != 1 || t->raw_mode != 1 || t->dims != 2 || t->cube
            || t->levels != 1 || t->color != 0x06 || t->width != 64 || t->height != 64 || t->pitch)
        return 0;
    const uint64_t end = (uint64_t)t->offset + 64u * 64u * 4u;
    if (!t->offset || (end > xbox_GetMappedSize() && (t->offset < NV2A_RT_CONTIG_BASE
            || end > (uint64_t)NV2A_RT_CONTIG_BASE + NV2A_RT_CONTIG_SIZE)))
        return 0;
    const uint8_t *memory = (const uint8_t *)xbox_GetMemoryOffset();
    return nv2a_texrep_hash(memory + t->offset, t->color, t->width, t->height, t->pitch)
        == 0x0f431568487ba487ull;
}

static int amped_hd_pack_loaded(void);

/* As Metal's fs_select: the combiners when programmed, else fs_basic; only
 * 2D textures are bound, so every sampling mode goes to the combiners as 2D. */
static VkShaderModule fs_select(const struct nv2a_pb_vsh *v, uint32_t shadow_mask, int powder,
                                int projected_pine, int filter_shadow, int snow, int wake)
{
    static char glsl[65536];
    /* The registers a module was chosen for, 64 of them by a hash of the
     * key: a race frame switches between a few dozen combiner setups, and a
     * single remembered one sent most draws to the state's decode, a byte-wise
     * hash of it and the table's linear search. */
    static struct { int valid; uint32_t r[42]; VkShaderModule m; } memo[64];
    NV2ACombinerState st;
    uint32_t key[42], modes = 0, signs = 0, hash, kh = 2166136261u;
    FsEntry *e;
    int n;

    if (!(v->rc_set && (v->rc_ctl & 0xFF)))
        return s_fs_basic;
    for (n = 0; n < 4; n++) {
        uint32_t m = (uint32_t)s_stage[n].mode;
        if (projected_pine && n == 1)
            m = AMPED_TEXMODE_PINE;
        else if (s_stage[n].raw_mode == 5)
            m = 5;
        else if (m == 3 && s_stage[n].cube)
            m = 3;          /* CUBEMAP: a samplerCube (cube_bind) */
        else if ((m == 6 || m == 7) && n > 0)
            ;               /* BUMPENVMAP(_LUM): offset by the previous stage */
        else if (m && m != 4) m = 1;
        if (snow && n == 2 && m == 1)
            m = s_preview.drifts ? AMPED_TEXMODE_WIND_SNOW : AMPED_TEXMODE_SNOW;
        modes |= m << (5 * n);
        if (m == 1 || m == 6 || m == 7 || m == AMPED_TEXMODE_SNOW || m == AMPED_TEXMODE_WIND_SNOW)
            signs |= (uint32_t)nv2a_tex_signed_mask(s_stage[n].filter) << (4 * n);
    }
    if (s_preview.rime && projected_pine && (modes & 31u) == 1 && !s_hdr && amped_hd_pack_loaded())
        modes = (modes & ~31u) | (s_preview.snow_pine ? AMPED_TEXMODE_SNOW_PINE :
                                  s_preview.frost_fade ? AMPED_TEXMODE_RIME_FADE : AMPED_TEXMODE_RIME);
    memcpy(key, v->rc_cicw, 32);
    memcpy(key + 8, v->rc_aicw, 32);
    memcpy(key + 16, v->rc_cocw, 32);
    memcpy(key + 24, v->rc_aocw, 32);
    key[32] = v->rc_ctl;
    key[33] = v->rc_fcw0;
    key[34] = v->rc_fcw1;
    const int hd_powder = powder && amped_hd_pack_loaded();
    key[35] = modes | (powder ? 0x80000000u : 0u) | (hd_powder ? 0x40000000u : 0u);
    if (hd_powder && s_preview.powder) key[35] |= 0x20000000u;
    if (wake) key[35] |= 0x10000000u;
    key[36] = signs;
    key[37] = v->shader_ctl & 0x00FF0000u;  /* stage 2 and 3 input stages */
    key[38] = v->clip_plane_mode | (nv2a_alpha_kill_mask(s_stage, nv2a_pb_gpu_state()->flips) << 16);
    key[39] = (uint32_t)s_hdr;
    key[40] = shadow_mask;
    key[41] = shadow_mask ? (v->shadow_depth_func | (filter_shadow ? 128u : 0u)) : 0;
    for (n = 0; n < 42; n++)
        kh = (kh ^ key[n]) * 16777619u;
    kh = (kh ^ (kh >> 15)) & 63u;
    if (memo[kh].valid && !memcmp(memo[kh].r, key, sizeof key))
        return memo[kh].m;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(v->rc_cicw, v->rc_aicw, v->rc_cocw, v->rc_aocw,
                             v->rc_ctl, v->rc_fcw0, v->rc_fcw1, modes, &st);
    st.fog_input = 1;
    st.amped_shadow_mask = shadow_mask;
    st.amped_shadow_func = (uint8_t)key[41];
    st.amped_powder_detail = wake ? AMPED_POWDER_WAKE :
                             (hd_powder && s_preview.powder ? AMPED_POWDER_RIM : 0);
    for (n = 0; n < 4; n++) {
        st.tex_signed[n] = (uint8_t)((signs >> (4 * n)) & 0xFu);
        st.clip_mode[n] = (uint8_t)((v->clip_plane_mode >> (4 * n)) & 0xFu);
    }
    st.alpha_kill = (uint8_t)nv2a_alpha_kill_mask(s_stage, nv2a_pb_gpu_state()->flips);
    if (powder) st.alpha_kill |= 192u;
    if (hd_powder) st.alpha_kill |= 32u | 16u;
    st.input_tex[2] = (uint8_t)((v->shader_ctl >> 16) & 0xFu);
    st.input_tex[3] = (uint8_t)((v->shader_ctl >> 20) & 0xFu);
    hash = fnv(&st, sizeof st);
    if (s_hdr)
        hash ^= 0x48445200u;            /* BO-110: the HDR variant, its own entry */
    pthread_mutex_lock(&s_pc_mu);
    e = fs_find(hash, &st, s_hdr);
    pthread_mutex_unlock(&s_pc_mu);
    if (!e && PC_WARMING()) {
        uint64_t t0 = now_ns();
        do {
            pthread_mutex_lock(&s_pc_mu);
            e = fs_find(hash, &st, s_hdr);
            pthread_mutex_unlock(&s_pc_mu);
        } while (!e && pc_wait_more());
        pc_waited(t0, "fragment shader");
    }
    if (!e) {
        VkShaderModule mod = fs_build(&st, hash, glsl, 0, s_hdr);
        pthread_mutex_lock(&s_pc_mu);
        if ((e = fs_find(hash, &st, s_hdr)) != NULL) {
            if (mod)                    /* the pre-warm thread was first */
                vkDestroyShaderModule(s_dev, mod, NULL);
            mod = VK_NULL_HANDLE;
        } else {
            e = fs_take(hash, &st, mod, s_hdr);
        }
        pthread_mutex_unlock(&s_pc_mu);
        if (!e)
            return s_fs_basic;          /* the table is full */
        if (mod)
            pc_put(s_hdr ? PC_FS_HDR : PC_FS, &st, sizeof st);
    }
    memcpy(memo[kh].r, key, sizeof key);
    memo[kh].valid = 1;
    memo[kh].m = e->bad ? s_fs_basic : e->mod;
    return memo[kh].m;
}

/* ---- pipelines -------------------------------------------------------------------- */

static VkBlendOp blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B:
    case 0xF005: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

static VkBlendFactor blend_factor(uint32_t gl, int alpha)
{
    static const VkBlendFactor map[NV2A_BF_UNKNOWN + 1] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        /* One RGBA constant, which nv2a_blend_constant() fills for _COLOR
         * or _ALPHA use, as Metal and D3D11. */
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE,                      /* unknown */
    };
    uint32_t bf = nv2a_blend_from_gl(gl);
    return map[alpha ? nv2a_blend_for_alpha(bf) : bf];
}

/* A pipeline: its two modules, the vertex inputs, the blend state and
 * colour mask, the depth attachment and the topology. Everything else
 * (viewport, scissor, cull, winding, depth and stencil tests, blend
 * constant, stencil reference) is dynamic state, set per draw. */
typedef struct {
    uint64_t vs, fs;
    uint32_t nf4, topo, depth, wmask;
    uint32_t blend[4];       /* enable, src, dst, op */
} PsoKey;
#define PSO_CAP 8192         /* power of two */
static struct { PsoKey k; VkPipeline p; int used; } *s_pso;
static uint32_t s_pso_n;

/* Any thread. */
static VkPipeline pipeline_new(const PsoKey *k, int prewarm)
{
    uint64_t t0 = now_ns();
    VkPipelineShaderStageCreateInfo ss[2];
    VkVertexInputBindingDescription vb;
    VkVertexInputAttributeDescription va[NV2A_VS_MAX_INPUTS];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo pr;
    VkGraphicsPipelineCreateInfo gp;
    VkFormat cf = (k->depth & 2u) ? RT_FORMAT_HDR : RT_FORMAT;
    VkPipeline p = VK_NULL_HANDLE;
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    };
    uint32_t i;
    VkResult r;

    memset(ss, 0, sizeof ss);
    ss[0].sType = ss[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ss[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    ss[0].module = (VkShaderModule)(uintptr_t)k->vs;
    ss[0].pName = "main";
    ss[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    ss[1].module = (VkShaderModule)(uintptr_t)k->fs;
    ss[1].pName = "main";
    memset(&vb, 0, sizeof vb);
    vb.binding = 0;
    vb.stride = k->nf4 * 16u;
    vb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    for (i = 0; i < k->nf4; i++) {
        va[i].location = i;
        va[i].binding = 0;
        va[i].format = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[i].offset = i * 16u;
    }
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = k->nf4 ? 1 : 0;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = k->nf4;
    vi.pVertexAttributeDescriptions = va;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = k->topo == NV2A_TOPO_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : k->topo == NV2A_TOPO_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    memset(&cba, 0, sizeof cba);
    cba.blendEnable = k->blend[0] ? VK_TRUE : VK_FALSE;
    if (k->blend[0]) {
        cba.srcColorBlendFactor = blend_factor(k->blend[1], 0);
        cba.dstColorBlendFactor = blend_factor(k->blend[2], 0);
        cba.srcAlphaBlendFactor = blend_factor(k->blend[1], 1);
        cba.dstAlphaBlendFactor = blend_factor(k->blend[2], 1);
        cba.colorBlendOp = (VkBlendOp)k->blend[3];
        cba.alphaBlendOp = (VkBlendOp)k->blend[3];
    }
    cba.colorWriteMask = ((k->wmask & 0x00FF0000u) ? 0 : VK_COLOR_COMPONENT_R_BIT)
                       | ((k->wmask & 0x0000FF00u) ? 0 : VK_COLOR_COMPONENT_G_BIT)
                       | ((k->wmask & 0x000000FFu) ? 0 : VK_COLOR_COMPONENT_B_BIT)
                       | ((k->wmask & 0xFF000000u) ? 0 : VK_COLOR_COMPONENT_A_BIT);
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    memset(&dy, 0, sizeof dy);
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]);
    dy.pDynamicStates = dyn;
    memset(&pr, 0, sizeof pr);
    pr.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pr.colorAttachmentCount = 1;
    pr.pColorAttachmentFormats = &cf;
    pr.depthAttachmentFormat = (k->depth & 1u) ? C->depth_format : VK_FORMAT_UNDEFINED;
    pr.stencilAttachmentFormat = (k->depth & 1u) ? C->depth_format : VK_FORMAT_UNDEFINED;
    memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.pNext = &pr;
    gp.stageCount = 2;
    gp.pStages = ss;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dy;
    gp.layout = s_playout;
    r = vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &gp, NULL, &p);
    if (r != VK_SUCCESS) {
        static int said;
        if (!said++)
            XR_ERROR( LOGP "pipeline failed: %s\n", nvk_result_str(r));
        return VK_NULL_HANDLE;
    }
    COUNT(s_pso_created);
    COUNT(s_pso_since_save);
    {
        char what[48];
        snprintf(what, sizeof what, "%016llX/%016llX", (unsigned long long)k->vs,
                 (unsigned long long)k->fs);
        pc_note(prewarm, PC_PSO, t0, what);
    }
    return p;
}

/* s_pc_mu held. The slot of `k`: its entry when *found, else the free slot
 * it would take. */
static uint32_t pso_slot(const PsoKey *k, int *found)
{
    uint32_t i = fnv(k, sizeof *k) & (PSO_CAP - 1);
    for (; s_pso[i].used; i = (i + 1) & (PSO_CAP - 1))
        if (!memcmp(&s_pso[i].k, k, sizeof *k)) {
            *found = 1;
            return i;
        }
    *found = 0;
    return i;
}

/* A pipeline key on disk: the shaders by id, not by module. */
typedef struct {
    uint64_t vs, fs;
    uint32_t nf4, topo, depth, wmask;
    uint32_t blend[4];
} PsoDisk;

static uint64_t module_kid(VkShaderModule m)
{
    int i;
    if (m == s_vs_pass)
        return PC_VS_PASS;
    if (m && m == s_vs_occ_ff)
        return PC_VS_OCC_FF;
    if (m == s_fs_basic)
        return PC_FS_BASIC;
    for (i = 0; i < VS_MAX; i++)
        if (s_vs[i].used && s_vs[i].mod == m)
            return s_vs[i].kid;
    for (i = 0; i < s_fs_n; i++)
        if (s_fs[i].mod == m)
            return s_fs[i].kid;
    return 0;
}

static void pso_disk(const PsoKey *k, PsoDisk *d)
{
    memset(d, 0, sizeof *d);
    pthread_mutex_lock(&s_pc_mu);
    d->vs = module_kid((VkShaderModule)(uintptr_t)k->vs);
    d->fs = module_kid((VkShaderModule)(uintptr_t)k->fs);
    pthread_mutex_unlock(&s_pc_mu);
    d->nf4 = k->nf4;
    d->topo = k->topo;
    d->depth = k->depth;
    d->wmask = k->wmask;
    memcpy(d->blend, k->blend, sizeof d->blend);
}

static VkPipeline pipeline(VkShaderModule vs, VkShaderModule fs, uint32_t nf4,
                           enum nv2a_topology topo)
{
    /* The slots of the last keys, 32 of them by a hash of the key (as
     * fs_select's memo): the table's own lookup hashes the key byte by byte
     * under the lock. */
    static uint32_t last[32] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    PsoKey k;
    uint32_t i, mh = 2166136261u, w[sizeof(PsoKey) / 4];
    unsigned q;
    int found, full;

    memset(&k, 0, sizeof k);
    k.vs = (uint64_t)(uintptr_t)vs;
    k.fs = (uint64_t)(uintptr_t)fs;
    k.nf4 = nf4;
    k.topo = (uint32_t)topo;
    /* BO-110: bit 1, a half-float target */
    k.depth = (s_enc_dt ? 1u : 0u)
              | (s_enc_rt && s_enc_rt->im.format == RT_FORMAT_HDR ? 2u : 0u);
    k.wmask = g->color_keep;
    k.blend[0] = g->blend_enable ? 1 : 0;
    k.blend[1] = k.blend[0] ? g->blend_sfactor : 0;
    k.blend[2] = k.blend[0] ? g->blend_dfactor : 0;
    k.blend[3] = k.blend[0] ? (uint32_t)blend_op(g->blend_equation) : 0;
    memcpy(w, &k, sizeof w);
    for (q = 0; q < sizeof w / 4; q++)
        mh = (mh ^ w[q]) * 16777619u;
    mh = (mh ^ (mh >> 15)) & 31u;
    if (last[mh] < PSO_CAP && s_pso[last[mh]].used && !memcmp(&s_pso[last[mh]].k, &k, sizeof k))
        return s_pso[last[mh]].p;
    pthread_mutex_lock(&s_pc_mu);
    i = pso_slot(&k, &found);
    pthread_mutex_unlock(&s_pc_mu);
    if (!found && PC_WARMING()) {
        uint64_t t0 = now_ns();
        do {
            pthread_mutex_lock(&s_pc_mu);
            i = pso_slot(&k, &found);
            pthread_mutex_unlock(&s_pc_mu);
        } while (!found && pc_wait_more());
        pc_waited(t0, "pipeline");
    }
    pthread_mutex_lock(&s_pc_mu);
    full = !found && s_pso_n + 1 >= PSO_CAP * 3 / 4;
    pthread_mutex_unlock(&s_pc_mu);
    if (!found) {
        VkPipeline p;
        if (full)
            return VK_NULL_HANDLE;   /* a title with this many wants eviction */
        p = pipeline_new(&k, 0);
        pthread_mutex_lock(&s_pc_mu);
        i = pso_slot(&k, &found);
        if (!found) {
            /* A failed one is kept too, so it is not tried at every draw. */
            s_pso[i].k = k;
            s_pso[i].p = p;
            s_pso[i].used = 1;
            s_pso_n++;
        }
        pthread_mutex_unlock(&s_pc_mu);
        if (found) {                 /* the pre-warm thread was first */
            if (p)
                vkDestroyPipeline(s_dev, p, NULL);
        } else if (p) {
            PsoDisk dk;
            pso_disk(&k, &dk);
            pc_put(PC_PSO, &dk, sizeof dk);
            if (vk_trace())
                fprintf(stderr, LOGP "pipeline #%u: blend %u %04X/%04X op %u mask %08X"
                        " depth %u topo %u inputs %u\n", s_pso_n, k.blend[0], k.blend[1],
                        k.blend[2], k.blend[3], k.wmask, k.depth, k.topo, k.nf4);
        }
    }
    last[mh] = i;
    return s_pso[i].p;
}

/* ---- textures: Metal's cache, key and invalidation ------------------------- */

#define TEX_MAX_TEXELS (2048u * 2048u)
#define TEX_CACHE 256
typedef struct {
    uint32_t         offset, color, width, height, pitch, palette, levels;
    uint32_t         sign;          /* nv2a_tex_signed_mask the bytes carry */
    uint32_t         gen, used;
    uint64_t         hash;
    uint32_t         rep;           /* nv2a_texrep generation it was uploaded at; 0: not a replaced texture */
    uint8_t          ui;            /* a 2D draw has bound it (nv2a_texscale.h); stays */
    uint8_t          scale;         /* the factor wanted when it was uploaded: 0, 2, 4 */
    uint8_t          salgo;         /* and the scaler */
    uint8_t          hd_levels, hd_snow, hd_bough;
    uint8_t          up_scale;      /* the factor the image has (0 where the scaler refused) */
    uint8_t          use;           /* RECOMP_DEBUG=ui_scale_log: the kinds of draw seen */
    uint8_t          pend;          /* its scaled picture is being made (nv2a_texscale_get) */
    uint32_t         cut;           /* the alpha test its levels were made for (nv2a_texmip_cut_ref); 0: the title's */
    float            zbias;         /* nv2a_texrep_zbias of its bytes (BO-176); 0: none */
    uint64_t         rhash;         /* nv2a_texrep_hash, with zbias_probe/ztint only (BO-204) */
    const struct nv2a_texrep_hdr_gain *hgain;   /* BO-110: a registered light texture's; NULL: none */
    uint8_t          solo;          /* BO-203: nv2a_texrep_hdr_stage0_only of its bytes */
    uint32_t         pal_len, pgen; /* P8 entries; the flip pend was last asked at */
    uint64_t         skey;          /* nv2a_texscale_key of the texels uploaded */
    /* graphics.texture_upscale (BO-245), as Metal's */
    uint8_t          tu, tu_slot, tu_add, tu_demote;
    uint32_t         tgen, tu_flip;
    uint64_t         tu_hash, tu_bytes;
    int              live;
    struct nvk_image im;
} TexEntry;

static TexEntry         s_tc[TEX_CACHE];

/* BO-45, as Metal: the channels stage t's filter reads as signed, honoured
 * for textures decoded from guest memory when the pixel stage is a combiner
 * shader; uploaded offset by 128 (nv2a_tex_signed_xor) for the shader to
 * take back (d3d8_combiners_glsl.c). xemu #587. */
static int s_signed_on;
static uint8_t stage_signed(const struct nv2a_stage *t)
{
    return s_signed_on ? nv2a_tex_signed_mask(t->filter) : 0;
}
static uint32_t         s_tc_clock;
static uint32_t        *s_texels;
static size_t           s_texels_cap;
static struct nvk_image s_black, s_magenta;
static struct nvk_image s_clear;   /* BO-203: transparent black, stages 1..3 of a stage0_only draw */

static int solid_texture(struct nvk_image *im, uint32_t argb)
{
    if (!nvk_image_new(im, RT_FORMAT, 1, 1, 1,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    return upload_level(im, 0, 1, 1, &argb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1);
}

static int no_mips(void)
{
    static int off = -1;
    if (off < 0)
        off = recomp_env(RENV_VK_NO_MIPS) != NULL;
    return off;
}

static void build_stages(void)
{
    const uint32_t *regs = nv2a_pb_tex_regs();
    const uint8_t  *sets = nv2a_pb_tex_regs_set();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    int n;

    for (n = 0; n < 4; n++) {
        Stage *t = &s_stage[n];
        nv2a_stage_decode(n, &regs[(0x40u * n) / 4], &sets[(0x40u * n) / 4],
                          v->shader_set, v->shader_prog, nv2a_pb_dma_resolve,
                          NV2A_STAGE_P8_PALETTE | NV2A_STAGE_PITCH_LINEAR
                          | (no_mips() ? 0u : NV2A_STAGE_MIPS), t);
        if (t->mode == 5)
            t->mode = 0;
    }
}

static uint64_t tex_hash_pal(const uint8_t *mem, const Stage *t, uint32_t bytes)
{
    static int enabled = -1, reported;
    uint64_t h;
    if (enabled < 0) {
        const char *flag = getenv("AMPED_TEXTURE_HASH_MEMO");
        enabled = flag && !strcmp(flag, "1");
        flag = getenv("AMPED_TEXTURE_HASH_MEMO_STATS");
        s_tex_hash_memo_stats = enabled && flag && !strcmp(flag, "1");
        if (enabled)
            nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    }
    if (enabled) {
        int reused;
        h = nvk_texture_hash_memo(&s_tex_hash_memo, mem + t->offset, t->offset, bytes, &reused);
        if (s_tex_hash_memo_stats) {
            ++s_tex_hash_memo_calls;
            s_tex_hash_memo_reuses += reused;
        }
        if (reused && !reported) {
            (fprintf)(stderr, "[AMPED_TEXTURE_HASH_MEMO] verified identical texture bytes\n");
            reported = 1;
        }
    } else {
        h = nv2a_tex_hash(mem + t->offset, bytes, NV2A_TEX_HASH_SEED);
    }
    if (t->color == NV2A_TEX_P8)
        h ^= nv2a_tex_hash(mem + t->palette, t->pal_len * 4u, NV2A_TEX_HASH_SEED) * 31u;
    return h;
}

/* RECOMP_TRACE=pcache: this frame's new textures (tex_upload_log). */
static struct { uint32_t n; uint64_t texels, decode, image, copy; } s_fup;

/* Decoded on the CPU by the shared decode, uploaded as BGRA8 into a new
 * image: a draw already recorded this frame keeps the texels it was
 * recorded with, as Metal's new MTLTexture per change. */
static uint32_t s_tex_rep;    /* the last tex_upload's nv2a_texrep_apply */

/* graphics.ui_scale (nv2a_texscale.h), as Metal: the draw being recorded is
 * a 2D one, and the factor the texture tex_bind last returned has. */
static int       s_draw_2d;
static unsigned  s_bind_scale;
/* The depth offset the texture tex_bind returned asks for (nv2a_texrep_zbias,
 * BO-176), as Metal. */
static float     s_bind_zbias;
static uint64_t  s_bind_rhash, s_up_rhash;   /* BO-204 debug: texrep hash of the bind/upload */
static const struct nv2a_texrep_hdr_gain *s_bind_hgain;   /* BO-110, as the depth offset */
static int s_bind_solo;          /* BO-203: the bound texture is a stage0_only HDR picture */
static uint32_t *s_scaled;
static size_t    s_scaled_cap;

static unsigned scale_levels(unsigned f)
{
    return f == 4 ? 3u : f == 2 ? 2u : 1u;
}

static uint32_t  s_swap_flip = 0xFFFFFFFFu;   /* the flip of the last swap */
static int       s_up_pend;    /* the last tex_upload queued the scaled picture */
static uint64_t  s_up_key;

/* The disk cache of scaled textures: beside the shader cache. Once. */
static void scale_store_init(void)
{
    static int done;
    char dir[900], sub[1000];
    if (done)
        return;
    done = 1;
    if (nvk_cache_dir(dir, sizeof dir)) {
#if defined(__ANDROID__)
        /* BO-208: the key lists and driver caches are in the app's files
         * (they are the build, they must stay); the scaled art may be wiped
         * by the system and is made again, so it stays in the cache folder. */
        const char *xc = getenv("XDG_CACHE_HOME");
        if (xc && *xc)
            snprintf(sub, sizeof sub, "%s/%s/ui_scale", xc, nv2a_pcache_app());
        else
#endif
        snprintf(sub, sizeof sub, "%s/ui_scale", dir);
        nv2a_texscale_cache_dir(sub);
    }
}

static int scaled_room(const Stage *t, unsigned f)
{
    size_t n = nv2a_tex_texels(t->width * f, t->height * f, scale_levels(f));
    if (n > s_scaled_cap) {
        uint32_t *p = (uint32_t *)realloc(s_scaled, n * 4);
        if (!p)
            return 0;
        s_scaled = p;
        s_scaled_cap = n;
    }
    return 1;
}

/* s_scaled's level 0 (the texture f times as large) as an image with the
 * levels down to the title's size (as Metal). 0: no image (out untouched). */
static int scaled_image(const Stage *t, unsigned f, struct nvk_image *out)
{
    uint32_t w = t->width * f, h = t->height * f, levels = scale_levels(f), l;
    const uint32_t *src;

    nv2a_texscale_mips(s_scaled, w, h, levels);
    if (!nvk_image_new(out, RT_FORMAT, w, h, levels,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    for (l = 0, src = s_scaled; l < levels; l++) {
        uint32_t lw = nv2a_tex_level_dim(w, l), lh = nv2a_tex_level_dim(h, l);
        if (!upload_level(out, l, lw, lh, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          l + 1 == levels)) {
            garbage_push(out, VK_NULL_HANDLE, NULL);
            memset(out, 0, sizeof *out);
            return 0;
        }
        src += (size_t)lw * lh;
    }
    return 1;
}

/* The scaled picture of s_texels, if the store has it ready; else it is
 * queued (s_up_pend) and the title's own texture is uploaded meanwhile.
 * Nothing is scaled on this thread. */
static int tex_upload_scaled(const Stage *t, unsigned f, int algo, struct nvk_image *out)
{
    uint64_t t0 = ui_scale_log() ? now_ns() : 0;
    int r;

    s_up_pend = 0;
    /* Every texture a 2D draw binds, opaque pictures too (the World Tour's
     * photographs, the loading pictures): the owner wants the whole 2D front
     * end scaled. Transparency only steers the switch-on pass below. */
    if (!scaled_room(t, f))
        return 0;
    scale_store_init();
    s_up_key = nv2a_texscale_key(s_texels, t->width, t->height);
    r = nv2a_texscale_get(s_up_key, s_texels, t->width, t->height, f,
                          (enum nv2a_texscale_algo)algo, 0, s_scaled);
    if (ui_scale_log())
        fprintf(stderr, "[UISCALE] ask %016llx %ux%u x%u: %s, %.3f ms on the render thread,"
                " flip %llu\n", (unsigned long long)s_up_key, t->width, t->height, f,
                r == NV2A_TEXSCALE_READY ? "ready" : r == NV2A_TEXSCALE_PENDING ? "queued"
                                                                               : "not taken",
                (double)(now_ns() - t0) / 1e6, (unsigned long long)s_presents);
    if (r == NV2A_TEXSCALE_READY)
        return scaled_image(t, f, out);
    s_up_pend = r == NV2A_TEXSCALE_PENDING;
    return 0;
}

/* Read a bounded local pack. HD1 carries one added mip per entry. HD2 adds
 * a mip count to each entry and stores the new levels from largest to smallest. */
#define AMPED_HD_MAX_ENTRIES 34
#define AMPED_HD_MAX_DIM 512u
#define AMPED_HD_MAX_FILE (12u + 13u * (16u + 256u * 256u * 161u / 2u))

static struct {
    uint32_t width, height, format;
    unsigned levels;
    const uint8_t *original, *replacement;
    int logged;
} s_hd_entries[AMPED_HD_MAX_ENTRIES];
static unsigned s_hd_count, s_hd_levels;
static int s_hd_snow, s_bind_snow;
static uint8_t s_hd_bough, s_bind_bough;

static int amped_hd_pack_loaded(void) { return s_hd_count != 0; }
static uint8_t *s_hd_data;

static uint32_t amped_hd_word(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8
        | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static int amped_hd_opaque_bc1(const uint8_t *bytes, size_t length)
{
    for (size_t i = 0; i < length; i += 8) {
        uint32_t palette = amped_hd_word(bytes + i);
        uint32_t selectors = amped_hd_word(bytes + i + 4);
        if ((palette & 65535u) <= (palette >> 16)
                && (selectors & (selectors >> 1) & 0x55555555u))
            return 0;
    }
    return 1;
}

/* Swizzled ARGB is limited to the single-level board trails and powder sprite. */
static int amped_hd_argb_size(uint32_t w, uint32_t h)
{
    return w == h && (w == 64 || w == 128);
}

static size_t amped_hd_key_size(uint32_t format, uint32_t w, uint32_t h)
{
    size_t pixels = (size_t)w * h;
    if (format == 0x06) return pixels * 4;
    return format == 0x0E ? pixels : pixels / 2;
}

static void amped_hd_free(void)
{
    free(s_hd_data);
}

static void amped_hd_load(const char *path)
{
    FILE *file = fopen(path, "rb");
    uint8_t *data = NULL;
    long length;
    unsigned entries;
    int version;
    size_t pos = 12;

    if (!file)
        goto invalid;
    if (fseek(file, 0, SEEK_END) || (length = ftell(file)) < 12
            || length > (long)AMPED_HD_MAX_FILE || fseek(file, 0, SEEK_SET))
        goto invalid;
    data = (uint8_t *)malloc((size_t)length);
    if (!data || fread(data, 1, (size_t)length, file) != (size_t)length
            || memcmp(data, "AMPEDHD", 7) || (data[7] != '1' && data[7] != '2'))
        goto invalid;
    version = data[7] - '0';
    entries = amped_hd_word(data + 8);
    if (!entries || entries > AMPED_HD_MAX_ENTRIES)
        goto invalid;
    for (unsigned i = 0; i < entries; ++i) {
        unsigned header = version == 2 ? 16u : 12u;
        if ((size_t)length - pos < header)
            goto invalid;
        uint32_t w = amped_hd_word(data + pos), h = amped_hd_word(data + pos + 4);
        uint32_t format = amped_hd_word(data + pos + 8);
        unsigned levels = version == 2 ? amped_hd_word(data + pos + 12) : 1u;
        pos += header;
        if (w < 16 || h < 16 || w > AMPED_HD_MAX_DIM || h > AMPED_HD_MAX_DIM
                || (w & (w - 1)) || (h & (h - 1))
                || (format != 0x0C && !(version == 2 && levels == 1 &&
                    (format == 0x0E || (format == 0x06 && amped_hd_argb_size(w, h)))))
                || levels < 1 || levels > 2
                || ((w > 256 || h > 256) && (version != 2 || format != 0x0C)))
            goto invalid;
        size_t original_bytes = amped_hd_key_size(format, w, h);
        size_t replacement_bytes = (size_t)w * h * (levels == 2 ? 80u : 16u);
        if ((size_t)length - pos < original_bytes + replacement_bytes)
            goto invalid;
        if (format == 0x0C) {
            if (!amped_hd_opaque_bc1(data + pos, original_bytes))
                goto invalid;
            for (size_t a = 3; a < replacement_bytes; a += 4)
                if (data[pos + original_bytes + a] != 255u)
                    goto invalid;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (format == s_hd_entries[j].format && w == s_hd_entries[j].width && h == s_hd_entries[j].height
                    && !memcmp(data + pos, s_hd_entries[j].original, original_bytes))
                goto invalid;
        }
        s_hd_entries[i].format = format;
        s_hd_entries[i].width = w;
        s_hd_entries[i].height = h;
        s_hd_entries[i].levels = levels;
        s_hd_entries[i].original = data + pos;
        s_hd_entries[i].replacement = data + pos + original_bytes;
        pos += original_bytes + replacement_bytes;
    }
    if (pos != (size_t)length || atexit(amped_hd_free))
        goto invalid;
    fclose(file);
    s_hd_data = data;
    s_hd_count = entries;
    (fprintf)(stderr, "[AMPED_HD] loaded HD%d %u textures, %ld bytes\n", version, entries, length);
    return;

invalid:
    if (file)
        fclose(file);
    free(data);
    (fprintf)(stderr, "[AMPED_HD] invalid or unavailable pack, using original textures\n");
}

static int s_hd_checked;

static void amped_hd_prepare(void)
{
    const char *dir = recomp_exe_dir();
    char path[2048];
    if (!dir) return;
    int n = snprintf(path, sizeof path, "%s/snow-summit-visible.ahd", dir);
    if (n > 0 && (size_t)n < sizeof path) amped_hd_load(path);
}

/* Called once at settings initialization, before Vulkan starts. The same
 * validated archive stays resident for uploads. No dependency on file size. */
int amped_alpine_materials_ready(int keep_base_hd)
{
    int snow = 0, pine = 0;
    if (!s_hd_checked) {
        s_hd_checked = 1;
        amped_hd_prepare();
    }
    for (unsigned i = 0; i < s_hd_count; ++i) {
        unsigned w = s_hd_entries[i].width, h = s_hd_entries[i].height;
        unsigned fmt = s_hd_entries[i].format;
        if (fmt == 0x0C && w == 256 && h == 256) snow = 1;
        if (fmt == 0x0E && (w == 128 || w == 256) && h == 128) pine = 1;
    }
    if (snow && pine) return 1;
    if (!keep_base_hd && s_hd_count) {
        free(s_hd_data);
        s_hd_data = NULL;
        s_hd_count = 0;
        memset(s_hd_entries,0,sizeof s_hd_entries);
    }
    return 0;
}

static int amped_hd_upload(const Stage *t, const uint8_t *bytes, struct nvk_image *out)
{
    if (!s_hd_checked) {
        extern int amped_hd_textures_enabled(void);
        s_hd_checked = 1;
        if (amped_hd_textures_enabled()) amped_hd_prepare();
    }
    if (!s_hd_count || t->dims != 2 || t->cube || stage_signed(t)
            || t->width > AMPED_HD_MAX_DIM || t->height > AMPED_HD_MAX_DIM)
        return 0;
    if (t->color == 0x06) {
        if (t->levels != 1 || !amped_hd_argb_size(t->width, t->height))
            return 0;
    } else if (t->levels < 2 || (t->color != 0x0C && t->color != 0x0E)) {
        return 0;
    }
    for (unsigned i = 0; i < s_hd_count; ++i) {
        uint32_t w = s_hd_entries[i].width, h = s_hd_entries[i].height;
        unsigned added = s_hd_entries[i].levels;
        uint32_t top_w = w << added, top_h = h << added;
        if (t->color != s_hd_entries[i].format || w != t->width || h != t->height || top_w > s_max_dim || top_h > s_max_dim
                || memcmp(bytes, s_hd_entries[i].original, amped_hd_key_size(t->color, w, h)))
            continue;
        unsigned max_levels = 1;
        for (uint32_t dim = w > h ? w : h; dim > 1u; dim >>= 1)
            ++max_levels;
        if (t->levels > max_levels)
            return 0;
        if (!nvk_image_new(out, RT_FORMAT, top_w, top_h, t->levels + added,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                           | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
            return 0;
        const uint8_t *replacement = s_hd_entries[i].replacement;
        for (unsigned level = 0; level < added; ++level) {
            uint32_t lw = top_w >> level, lh = top_h >> level;
            if (!upload_level(out, level, lw, lh, replacement,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0))
                goto failed;
            replacement += (size_t)lw * lh * 4u;
        }
        const uint32_t *src = s_texels;
        for (uint32_t level = 0; level < t->levels; ++level) {
            uint32_t lw = nv2a_tex_level_dim(w, level), lh = nv2a_tex_level_dim(h, level);
            if (!upload_level(out, level + added, lw, lh, src,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, level + 1 == t->levels))
                goto failed;
            src += (size_t)lw * lh;
        }
        s_hd_levels = added;
        /* Stable original BC1 keys for groomed tracks, packed snow and rough
         * powder. HD archive order may change. Identify once per upload. */
        if ((s_preview.mips || s_preview.snow) && w == 256 && h == 256 && t->color == 0x0C) {
            uint32_t key = fnv(bytes, amped_hd_key_size(t->color, w, h));
            s_hd_snow = key == 0x891b1912u || key == 0x4259a33bu || key == 0x55be7561u;
        }
        /* Identify original BC2 needle swatches once. The trunk, fences and
         * existing snowy branches use the same format and stay untouched. */
        if (s_preview.rime && h == 128 && (w == 128 || w == 256) && t->color == 0x0E) {
            uint32_t key = fnv(bytes, amped_hd_key_size(t->color, w, h));
            if (w == 256 && (key == 0xa56d33bau || key == 0x6852d10eu ||
                             key == 0xffdf677cu || key == 0x24abf623u))
                s_hd_bough = 1;
            if (w == 128 && key == 0x796c138du)
                s_hd_bough = 2;
        }
        if (!s_hd_entries[i].logged) {
            s_hd_entries[i].logged = 1;
            (fprintf)(stderr, "[AMPED_HD] texture=%u %ux%u -> %ux%u added=%u original_mips=%u present=%llu\n",
                      i + 1, w, h, top_w, top_h, added, t->levels, (unsigned long long)s_presents);
        }
        return 1;
    }
    return 0;

failed:
    garbage_push(out, VK_NULL_HANDLE, NULL);
    memset(out, 0, sizeof *out);
    return 0;
}

/* The distant pine cards use the original BC2 data, even when a nearby
 * needle material is replaced by the HD pack. Classify once at upload.
 * The keys cover level zero only. No trunk, maple or bare-branch images. */
static int alpine_far_pine(const Stage *t, const uint8_t *bytes)
{
    const unsigned w=t->width, h=t->height;
    if (t->color!=0x0e || t->dims!=2 || t->cube || stage_signed(t) ||
        (w!=64 && w!=128 && w!=256) || (h!=128 && h!=256)) return 0;
    switch (fnv(bytes,amped_hd_key_size(t->color,w,h))) {
    case 0xa29cf2f9u: return w==128 && h==256; /* df20m_f.xpr */
    case 0x4351a08du: return w==128 && h==256; /* hsb_pine_20m_f.xpr */
    case 0x5c873411u: return w==128 && h==256; /* m7p_f.xpr */
    case 0x4789538au: return w==128 && h==256; /* p_30mf.xpr */
    case 0xf503d0fdu: return w==64 && h==256; /* p10_f.xpr */
    case 0xeb185f0au: return w==128 && h==256; /* p11_f.xpr */
    case 0x976c01d6u: return w==64 && h==256; /* p15_f.xpr */
    case 0xc2b86bffu: return w==128 && h==256; /* p17_f.xpr */
    case 0x308a7806u: return w==128 && h==256; /* p20_f.xpr */
    case 0x62011588u: return w==64 && h==256; /* p25_f.xpr */
    case 0xe94b4be1u: return w==64 && h==256; /* p33_f.xpr */
    case 0x84eb402bu: return w==64 && h==256; /* p40_f.xpr */
    case 0xb54101f5u: return w==64 && h==256; /* p50_f.xpr */
    case 0x94e01cc0u: return w==64 && h==256; /* p7_f.xpr */
    case 0xce821762u: return w==128 && h==256; /* pp15_f.xpr */
    case 0xc39aba58u: return w==128 && h==256; /* pp20_f.xpr */
    case 0x9d8f3a4fu: return w==128 && h==256; /* pp25_f.xpr */
    case 0xebc011f1u: return w==128 && h==256; /* pp25_f.xpr */
    case 0xd6be14bdu: return w==128 && h==256; /* pp30_f.xpr */
    case 0x2ca77301u: return w==64 && h==256; /* pp35_f.xpr */
    case 0xb409401du: return w==64 && h==256; /* pp45m_f.xpr */
    case 0xcd83cae4u: return w==128 && h==256; /* sbp_10m_f.xpr */
    case 0xb5e50de7u: return w==128 && h==256; /* sbp_11mf.xpr */
    case 0x0f600e32u: return w==128 && h==256; /* sbp_15mf.xpr */
    case 0x329a101du: return w==128 && h==256; /* sbp_17mf.xpr */
    case 0x751ef444u: return w==128 && h==256; /* sbp_25mf.xpr */
    case 0x7360245fu: /* sbp_40mf.xpr, the nearby model has snow on its boughs */
        return w==128 && h==256 ? (s_preview.snow_pine ? 2 : 1) : 0;
    case 0xc632f85cu: return w==64 && h==256; /* sps10mf.xpr */
    case 0xf052ecdfu: return w==64 && h==256; /* sps11mf.xpr */
    case 0xf5937edfu: return w==64 && h==256; /* sps15mf.xpr */
    case 0x7cc5b1a1u: return w==64 && h==256; /* sps17mf.xpr */
    case 0x2acef3d8u: return w==64 && h==256; /* sps20mf.xpr */
    case 0x5ca3dcfbu: return w==64 && h==256; /* sps25mf.xpr */
    case 0xd1f85418u: return w==64 && h==256; /* sps40mf.xpr */
    default: return 0;
    }
}

static int tex_upload(const Stage *t, unsigned scale, int algo, uint32_t cut,
                      struct nvk_image *out)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    size_t n = nv2a_tex_texels(t->width, t->height, t->levels);
    const uint32_t *pal = NULL, *src;
    uint64_t t0, t1, t2;
    uint32_t l;

    if (n > s_texels_cap) {
        uint32_t *p = (uint32_t *)realloc(s_texels, n * 4);
        if (!p)
            return 0;
        s_texels = p;
        s_texels_cap = n;
    }
    if (t->color == NV2A_TEX_P8)
        pal = (const uint32_t *)(mem + t->palette);
    t0 = s_pc_trace ? now_ns() : 0;
    nv2a_tex_decode(mem + t->offset, t->color, t->width, t->height, t->pitch,
                    t->levels, pal, pal ? t->pal_len : 0, s_texels);
    /* The title's button prompts as the pad in use prints them (input.glyphs,
     * nv2a_texrep.h): rectangles of a registered texture replaced here. */
    s_tex_rep = nv2a_texrep_apply(mem + t->offset, t->color, t->width, t->height,
                                  t->pitch, t->levels, s_texels);
    /* BO-204 debug: the texture's texrep hash; a ztint one goes magenta. */
    s_up_rhash = nv2a_texrep_ztint_apply(mem + t->offset, t->color, t->width, t->height,
                                         t->pitch, s_texels, n);
    /* An alpha-tested draw binds it: levels 1.. made again with level 0's
     * alpha coverage (nv2a_texmip.h). */
    (void)nv2a_texmip_apply(mem + t->offset, t->color, t->width, t->height, t->pitch,
                            t->levels, cut, s_texels);
    if (stage_signed(t)) {
        uint32_t x = nv2a_tex_signed_xor(stage_signed(t));
        size_t i;
        for (i = 0; i < n; i++)
            s_texels[i] ^= x;
    }
    s_bind_scale = 0;
    s_up_pend = 0;
    s_hd_levels = 0;
    s_hd_snow = 0;
    s_hd_bough = 0;
    if (!scale && !s_tex_rep && amped_hd_upload(t, mem + t->offset, out)) {
        s_tex_uploads++;
        s_sn.uploads++;
        return 1;
    }
    if (s_preview.treeline && !scale && !s_tex_rep && amped_hd_pack_loaded()) {
        int far_kind = alpine_far_pine(t, mem+t->offset);
        if (far_kind) s_hd_bough = far_kind == 2 ? 4 : 3;
    }
    if (scale && tex_upload_scaled(t, scale, algo, out)) {
        s_bind_scale = scale;
        s_tex_uploads++;
        s_sn.uploads++;
        return 1;
    }
    t1 = s_pc_trace ? now_ns() : 0;
    /* TRANSFER_SRC: graphics.texture_upscale blits the title's levels out of
     * it (tu_blit_levels; BO-245). */
    if (!nvk_image_new(out, RT_FORMAT, t->width, t->height, t->levels,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                       | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    t2 = s_pc_trace ? now_ns() : 0;
    for (l = 0, src = s_texels; l < t->levels; l++) {
        uint32_t w = nv2a_tex_level_dim(t->width, l), h = nv2a_tex_level_dim(t->height, l);
        if (!upload_level(out, l, w, h, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          l + 1 == t->levels)) {
            garbage_push(out, VK_NULL_HANDLE, NULL);
            memset(out, 0, sizeof *out);
            return 0;
        }
        src += (size_t)w * h;
    }
    s_tex_uploads++;
    s_sn.uploads++;
    if (s_pc_trace) {
        uint64_t t3 = now_ns();
        s_fup.n++;
        s_fup.texels += n;
        s_fup.decode += t1 - t0;
        s_fup.image += t2 - t1;
        s_fup.copy += t3 - t2;
    }
    return 1;
}

/* RECOMP_TRACE=pcache: a frame that spent 2 ms or more on new textures says
 * so at its flip. Pipelines are not the only first-use cost: a scene's first
 * frame decodes and uploads every texture it draws with (a race's first
 * frame: some 150, 70 ms on the RX 9060 XT). */
static void tex_upload_log(void)
{
    uint64_t ns = s_fup.decode + s_fup.image + s_fup.copy;
    if (s_fup.n && ns >= 2000000u)
        fprintf(stderr, LOGP "textures: the frame before present #%llu uploaded %u"
                " (%.1f M texels) in %.2f ms: decode %.2f, image %.2f, copy %.2f\n",
                (unsigned long long)s_presents + 1, s_fup.n, s_fup.texels / 1e6,
                ns / 1e6, s_fup.decode / 1e6, s_fup.image / 1e6, s_fup.copy / 1e6);
    memset(&s_fup, 0, sizeof s_fup);
}

static void rt_sync(RenderTarget *rt, uint32_t pitch);

/* graphics.ui_scale switched on (or changed) in the overlay: while the title
 * is held for the pause, every loaded texture the rule could scale is decoded
 * and queued, to be made and written to the disk cache in the background
 * (nothing is uploaded here; a texture's own bind takes its picture from the
 * cache later). "Could scale": one level, swizzled or DXT, some transparency;
 * whether a 2D draw uses it is not known for a texture bound before the
 * setting was on, so some that never will be are made too. The executor's
 * thread (xbox_HostPauseIdleFn), which is the thread of every other use of
 * the cache. */
static void scale_prepare_loaded(void)
{
    static uint32_t done_gen;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    unsigned f = nv2a_texscale_factor(), queued = 0;
    int algo = (int)nv2a_texscale_algo(), i;

    if (done_gen == nv2a_texscale_generation())
        return;
    done_gen = nv2a_texscale_generation();
    if (!f)
        return;
    scale_store_init();
    if (!nv2a_texscale_cache_path(NULL, 0))
        return;
    for (i = 0; i < TEX_CACHE; i++) {
        TexEntry *e = &s_tc[i];
        Stage st;
        const uint32_t *pal = NULL;
        uint32_t bytes;
        size_t n;

        if (!e->live || e->sign || e->up_scale == f || e->pend
                || !nv2a_texscale_tex_ok(nv2a_tex_size_from_format(e->color), e->width,
                                         e->height, e->levels))
            continue;
        /* Nothing says here whether a 2D draw uses a texture, and the larger
         * one-level textures with alpha are mostly the world's (car
         * liveries, tree lines, sky strips, 8 MB each at 4x): those are left
         * to their own bind, which knows. Fonts and HUD art are within this. */
        if ((uint64_t)e->width * e->height > 256u * 256u)
            continue;
        memset(&st, 0, sizeof st);
        st.offset = e->offset;
        st.color = e->color;
        st.width = e->width;
        st.height = e->height;
        st.pitch = e->pitch;
        st.palette = e->palette;
        st.pal_len = e->pal_len;
        st.levels = e->levels;
        bytes = nv2a_tex_extent(st.color, st.width, st.height, st.pitch, st.levels);
        /* Only what is still the texture that was uploaded. */
        if (!bytes || tex_hash_pal(mem, &st, bytes) != e->hash)
            continue;
        n = nv2a_tex_texels(st.width, st.height, st.levels);
        if (n > s_texels_cap) {
            uint32_t *p = (uint32_t *)realloc(s_texels, n * 4);
            if (!p)
                return;
            s_texels = p;
            s_texels_cap = n;
        }
        if (st.color == NV2A_TEX_P8)
            pal = (const uint32_t *)(mem + st.palette);
        nv2a_tex_decode(mem + st.offset, st.color, st.width, st.height, st.pitch, st.levels,
                        pal, pal ? st.pal_len : 0, s_texels);
        (void)nv2a_texrep_apply(mem + st.offset, st.color, st.width, st.height, st.pitch,
                                st.levels, s_texels);
        /* Not known to be 2D here: art cut out with alpha is the likely kind;
         * an opaque picture waits for its own 2D bind. */
        if (!nv2a_texscale_has_alpha(s_texels, (size_t)st.width * st.height))
            continue;
        if (nv2a_texscale_get(nv2a_texscale_key(s_texels, st.width, st.height), s_texels,
                              st.width, st.height, f, (enum nv2a_texscale_algo)algo,
                              NV2A_TEXSCALE_DISK_ONLY, NULL) == NV2A_TEXSCALE_PENDING)
            queued++;
    }
    fprintf(stderr, "[UISCALE] setting changed to %ux: %u loaded textures queued for the"
            " cache\n", f, queued);
}

/* RECOMP_DEBUG=ui_scale_log, as Metal. */
static int ui_scale_log(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_UI_SCALE_LOG) != NULL;
    return on;
}

static void ui_scale_use(TexEntry *e, const Stage *t, const uint8_t *mem)
{
    uint8_t bit = s_draw_2d ? 1 : 2;
    if (e->use & bit)
        return;
    e->use |= bit;
    fprintf(stderr, "[UISCALE] tex %016llx fmt 0x%02x %ux%u levels %u use %u scale %u flip %llu\n",
            (unsigned long long)nv2a_texrep_hash(mem + t->offset, t->color, t->width,
                                                 t->height, t->pitch),
            t->color, t->width, t->height, t->levels, e->use, e->up_scale,
            (unsigned long long)s_presents);
}

/* ---- graphics.texture_upscale (BO-245, nv2a_texup.h), as Metal ------------
 *
 * The same steps as nv2a_pb_metal.m's section: a slot per texture, the disk
 * cache first, else the one compute job in chunks under the governor, the
 * swap at the next bind once the GPU is done. Here the chunks are recorded
 * into the upload command buffer right after the frame's submit and
 * submitted at once (one queue: the frame's work first, then the chunks),
 * timed with two timestamps; scratch images stay in GENERAL for the job's
 * life; the result is RGBA8 (a storage format every desktop driver writes),
 * the title's levels blitted below the model's; the result's level 0 is
 * copied to a host buffer for the disk cache and read once its serial is
 * done. A disk result is uploaded into a BGRA8 image (the files are BGRA8)
 * through the upload ring under the byte budget. Old images go through
 * garbage_push as every texture does.
 *
 * Off: as Metal, texup_bind is not called for an entry that never had a
 * slot, nothing is timed, nothing is made. */

enum { TU_NONE, TU_SEEN, TU_DISK, TU_WAIT, TU_BUSY, TU_UP, TU_NO };

enum { TP_LUMA, TP_RECOMBINE, TP_NNEDI3, TP_FSR0, TP_N = TP_FSR0 + 13 };
static const char *const k_tp_file[TP_N] = {
    "luma", "recombine", "nnedi3",
    "fsrcnnx_00", "fsrcnnx_01", "fsrcnnx_02", "fsrcnnx_03", "fsrcnnx_04", "fsrcnnx_05",
    "fsrcnnx_06", "fsrcnnx_07", "fsrcnnx_08", "fsrcnnx_09", "fsrcnnx_10", "fsrcnnx_11",
    "fsrcnnx_12",
};
/* Layout A: binding 0 a sampled image, 1 a storage image, 4 the output (luma,
 * recombine). Layout B: 0..2 storage images, 4 the output (FSRCNNX, NNEDI3). */
static int tp_layout(int p) { return p == TP_LUMA || p == TP_RECOMBINE ? 0 : 1; }

static VkDescriptorSetLayout s_tu_dsl[2];
static VkPipelineLayout      s_tu_pl[2];
static VkPipeline            s_tu_pipe[TP_N];
static VkSampler             s_tu_point;
static int                   s_tu_state;      /* 0 not yet, 1 ready, -1 failed (atomic) */

struct tu_pc { int32_t origin[2], size[2], wrap[2], mode, pad0; };

static int tu_file(const char *dir, const char *name, char **out)
{
    char path[1200];
    FILE *f;
    long n;
    snprintf(path, sizeof path, "%s/%s.comp", dir, name);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *out = (char *)malloc((size_t)n + 1);
    if (!*out || fread(*out, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(*out);
        return 0;
    }
    (*out)[n] = 0;
    fclose(f);
    return 1;
}

static void *tu_load_main(void *arg)
{
    char *dir = (char *)arg;
    int i, ok = 1;
    for (i = 0; i < TP_N && ok; i++) {
        char *src = NULL, err[1024] = "";
        const uint32_t *w;
        size_t n;
        int compiled;
        VkShaderModuleCreateInfo mi;
        VkShaderModule mod = VK_NULL_HANDLE;
        VkComputePipelineCreateInfo ci;
        if (!tu_file(dir, k_tp_file[i], &src)) {
            fprintf(stderr, "[TEXUP] cannot read %s/%s.comp\n", dir, k_tp_file[i]);
            ok = 0;
            break;
        }
        if (!nvk_glsl_spirv(NVK_STAGE_COMPUTE, src, &w, &n, &compiled, err, sizeof err)) {
            fprintf(stderr, "[TEXUP] %s: %s\n", k_tp_file[i], err);
            free(src);
            ok = 0;
            break;
        }
        free(src);
        memset(&mi, 0, sizeof mi);
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = n * 4;
        mi.pCode = w;
        if (vkCreateShaderModule(s_dev, &mi, NULL, &mod) != VK_SUCCESS) {
            ok = 0;
            break;
        }
        memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = mod;
        ci.stage.pName = "main";
        ci.layout = s_tu_pl[tp_layout(i)];
        if (vkCreateComputePipelines(s_dev, VK_NULL_HANDLE, 1, &ci, NULL, &s_tu_pipe[i])
                != VK_SUCCESS)
            ok = 0;
        vkDestroyShaderModule(s_dev, mod, NULL);
    }
    fprintf(stderr, "[TEXUP] shaders from %s: %s\n", dir, ok ? "ready" : "failed");
    __atomic_store_n(&s_tu_state, ok ? 1 : -1, __ATOMIC_RELEASE);
    free(dir);
    return NULL;
}

static int tu_state(void)
{
    return __atomic_load_n(&s_tu_state, __ATOMIC_ACQUIRE);
}

/* The layouts and the sampler here (the render thread), the pipelines on a
 * thread of their own. */
static void tu_pipes_async(const char *dir)
{
    static int started;
    VkDescriptorSetLayoutBinding b[5];
    VkDescriptorSetLayoutCreateInfo li;
    VkPipelineLayoutCreateInfo pi;
    VkPushConstantRange pr;
    VkSamplerCreateInfo sc;
    pthread_t th;
    char *d;
    int l, i;

    if (started)
        return;
    started = 1;
    for (l = 0; l < 2; l++) {
        uint32_t n = 0;
        memset(b, 0, sizeof b);
        for (i = 0; i < 5; i++) {
            if (i == 3 || (l == 0 && i == 2))
                continue;
            b[n].binding = (uint32_t)i;
            b[n].descriptorType = l == 0 && i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                   : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            b[n].descriptorCount = 1;
            b[n].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            n++;
        }
        memset(&li, 0, sizeof li);
        li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        li.bindingCount = n;
        li.pBindings = b;
        memset(&pr, 0, sizeof pr);
        pr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        pr.size = sizeof(struct tu_pc);
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pi.setLayoutCount = 1;
        pi.pSetLayouts = &s_tu_dsl[l];
        pi.pushConstantRangeCount = 1;
        pi.pPushConstantRanges = &pr;
        if (vkCreateDescriptorSetLayout(s_dev, &li, NULL, &s_tu_dsl[l]) != VK_SUCCESS
                || vkCreatePipelineLayout(s_dev, &pi, NULL, &s_tu_pl[l]) != VK_SUCCESS) {
            s_tu_state = -1;
            return;
        }
    }
    memset(&sc, 0, sizeof sc);
    sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
    sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(s_dev, &sc, NULL, &s_tu_point) != VK_SUCCESS) {
        s_tu_state = -1;
        return;
    }
    d = strdup(dir);
    if (!d || pthread_create(&th, NULL, tu_load_main, d) != 0) {
        free(d);
        s_tu_state = -1;
        return;
    }
    pthread_detach(th);
}

/* â”€â”€ a job â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

#define TU_STEPS 40
typedef struct {
    int      pipe, cls, mode;
    VkDescriptorSet set;
    VkImage  out_img;                 /* the image the step writes (for its barrier) */
    uint32_t dom_w, dom_h, size_w, size_h, group, row, col;
} TuStep;

typedef struct {
    struct nvk_image src;             /* the title's: the entry's until it lets go (src_owned) */
    struct nvk_image dst;             /* RGBA8, levels: the model's + the title's */
    VkImageView      lv[2];           /* dst's levels 0 and 1 */
    struct nvk_image scratch[16];
    int              nscratch;
    VkDescriptorPool pool;
    struct nvk_buffer rb;             /* level 0 (and 1) for the disk cache, then the title's
                                       * level 0 (the result check) */
    VkDeviceSize      rb_model;       /* the model's bytes at its start */
    struct nvk_buffer db;             /* RECOMP_DEBUG=texup_dump: the luma and SUBCONV1 */
    uint32_t w, h, levels, scale, wrap;
    int      algo, nstep, cur, started, finished;
    int      src_owned;               /* the entry let go of src: freed with the job */
    int      rb_idle;                 /* rb's copy is done and read: it may go to the pool */
    TuStep   step[TU_STEPS];
} TuJob;

/* BO-272: the jobs' scratch images and readback buffers are kept for the
 * next job instead of being made and freed for each (on Windows a job's
 * nine vkAllocateMemory calls cost 2.6-3.6 ms of the render thread). One
 * queue runs every job in order and each job's chunks begin with a full
 * compute/transfer barrier, so a later job may write what an earlier one
 * read; a buffer is handed back only when its job's copy is done and read.
 * At most TU_POOL_BYTES are kept; the oldest go through the garbage. */
#define TU_POOL      48
#define TU_POOL_BYTES (96ull << 20)
static struct { struct nvk_image im; uint64_t t; } s_tu_pim[TU_POOL];
static struct { struct nvk_buffer b; uint64_t t; } s_tu_pbuf[16];
static uint64_t s_tu_pool_bytes, s_tu_pool_t, s_tu_pool_hits, s_tu_pool_miss;

static void tu_pool_trim(void)
{
    while (s_tu_pool_bytes > TU_POOL_BYTES) {
        int i, old = -1, buf = 0;
        for (i = 0; i < TU_POOL; i++)
            if (s_tu_pim[i].im.img && (old < 0 || s_tu_pim[i].t < (buf ? s_tu_pbuf[old].t
                                                                      : s_tu_pim[old].t))) {
                old = i;
                buf = 0;
            }
        for (i = 0; i < 16; i++)
            if (s_tu_pbuf[i].b.buf && (old < 0 || s_tu_pbuf[i].t < (buf ? s_tu_pbuf[old].t
                                                                       : s_tu_pim[old].t))) {
                old = i;
                buf = 1;
            }
        if (old < 0)
            break;
        if (buf) {
            s_tu_pool_bytes -= s_tu_pbuf[old].b.size;
            garbage_push(NULL, VK_NULL_HANDLE, &s_tu_pbuf[old].b);
            memset(&s_tu_pbuf[old], 0, sizeof s_tu_pbuf[old]);
        } else {
            s_tu_pool_bytes -= s_tu_pim[old].im.bytes;
            garbage_push(&s_tu_pim[old].im, VK_NULL_HANDLE, NULL);
            memset(&s_tu_pim[old], 0, sizeof s_tu_pim[old]);
        }
    }
}

static void tu_pool_put_image(const struct nvk_image *im)
{
    int i, old = 0;
    if (!im->img)
        return;
    for (i = 0; i < TU_POOL && s_tu_pim[i].im.img; i++)
        if (s_tu_pim[i].t < s_tu_pim[old].t)
            old = i;
    if (i == TU_POOL) {
        i = old;
        s_tu_pool_bytes -= s_tu_pim[i].im.bytes;
        garbage_push(&s_tu_pim[i].im, VK_NULL_HANDLE, NULL);
    }
    s_tu_pim[i].im = *im;
    s_tu_pim[i].t = ++s_tu_pool_t;
    s_tu_pool_bytes += im->bytes;
    tu_pool_trim();
}

static int tu_pool_get_image(struct nvk_image *out, VkFormat fmt, uint32_t w, uint32_t h)
{
    int i;
    for (i = 0; i < TU_POOL; i++)
        if (s_tu_pim[i].im.img && s_tu_pim[i].im.format == fmt && s_tu_pim[i].im.w == w
                && s_tu_pim[i].im.h == h) {
            *out = s_tu_pim[i].im;
            s_tu_pool_bytes -= out->bytes;
            memset(&s_tu_pim[i], 0, sizeof s_tu_pim[i]);
            s_tu_pool_hits++;
            return 1;
        }
    s_tu_pool_miss++;
    return 0;
}

static void tu_pool_put_buffer(const struct nvk_buffer *b)
{
    int i, old = 0;
    if (!b->buf)
        return;
    for (i = 0; i < 16 && s_tu_pbuf[i].b.buf; i++)
        if (s_tu_pbuf[i].t < s_tu_pbuf[old].t)
            old = i;
    if (i == 16) {
        i = old;
        s_tu_pool_bytes -= s_tu_pbuf[i].b.size;
        garbage_push(NULL, VK_NULL_HANDLE, &s_tu_pbuf[i].b);
    }
    s_tu_pbuf[i].b = *b;
    s_tu_pbuf[i].t = ++s_tu_pool_t;
    s_tu_pool_bytes += b->size;
    tu_pool_trim();
}

/* A buffer of at least size bytes and at most twice that. */
static int tu_pool_get_buffer(struct nvk_buffer *out, VkDeviceSize size)
{
    int i, best = -1;
    for (i = 0; i < 16; i++)
        if (s_tu_pbuf[i].b.buf && s_tu_pbuf[i].b.size >= size && s_tu_pbuf[i].b.size <= size * 2
                && (best < 0 || s_tu_pbuf[i].b.size < s_tu_pbuf[best].b.size))
            best = i;
    if (best < 0) {
        s_tu_pool_miss++;
        return 0;
    }
    *out = s_tu_pbuf[best].b;
    s_tu_pool_bytes -= out->size;
    memset(&s_tu_pbuf[best], 0, sizeof s_tu_pbuf[best]);
    s_tu_pool_hits++;
    return 1;
}

static void tu_job_free(TuJob *j)
{
    int i;
    if (!j)
        return;
    for (i = 0; i < j->nscratch; i++)
        garbage_push(&j->scratch[i], VK_NULL_HANDLE, NULL);
    for (i = 0; i < 2; i++)
        if (j->lv[i])
            garbage_push(NULL, j->lv[i], NULL);
    if (j->dst.img)
        garbage_push(&j->dst, VK_NULL_HANDLE, NULL);
    if (j->rb.buf && j->rb_idle)
        tu_pool_put_buffer(&j->rb);   /* its copy is done and read (BO-272) */
    else if (j->rb.buf)
        garbage_push(NULL, VK_NULL_HANDLE, &j->rb);
    if (j->db.buf)
        garbage_push(NULL, VK_NULL_HANDLE, &j->db);
    if (j->src_owned)
        garbage_push(&j->src, VK_NULL_HANDLE, NULL);
    /* Its sets are in command buffers that may still be out: the pool goes
     * with the images, once the GPU is done with them. */
    if (j->pool)
        garbage_push_(NULL, VK_NULL_HANDLE, NULL, j->pool);
    free(j);
}

static VkImageView tu_level_view(VkImage img, VkFormat fmt, uint32_t level)
{
    VkImageViewCreateInfo vi;
    VkImageView v = VK_NULL_HANDLE;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.baseMipLevel = level;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(s_dev, &vi, NULL, &v) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return v;
}

static struct nvk_image *tu_scratch(TuJob *j, uint32_t w, uint32_t h)
{
    struct nvk_image *im;
    if (j->nscratch >= 16)
        return NULL;
    im = &j->scratch[j->nscratch];
    if (!tu_pool_get_image(im, VK_FORMAT_R16G16B16A16_SFLOAT, w, h)
            && !nvk_image_new(im, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, 1,
                              VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        return NULL;
    j->nscratch++;
    return im;
}

/* A step: its descriptor set from the job's pool. in: views (0: sampled for
 * layout A), out: the storage view. */
static TuStep *tu_add(TuJob *j, int pipe, int cls, uint32_t dw, uint32_t dh, uint32_t sw,
                      uint32_t sh, uint32_t group, const VkImageView *in, int nin, VkImageView out,
                      VkImage out_img, int mode)
{
    VkDescriptorSetAllocateInfo ai;
    VkWriteDescriptorSet wr[5];
    VkDescriptorImageInfo ii[5];
    TuStep *s;
    int l = tp_layout(pipe), k, n = 0;
    if (j->nstep >= TU_STEPS)
        return NULL;
    s = &j->step[j->nstep];
    memset(s, 0, sizeof *s);
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = j->pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_tu_dsl[l];
    if (vkAllocateDescriptorSets(s_dev, &ai, &s->set) != VK_SUCCESS)
        return NULL;
    memset(wr, 0, sizeof wr);
    memset(ii, 0, sizeof ii);
    for (k = 0; k <= nin; k++) {
        int b = k == nin ? 4 : k;
        int sampled = l == 0 && b == 0;
        ii[n].sampler = sampled ? s_tu_point : VK_NULL_HANDLE;
        ii[n].imageView = k == nin ? out : in[k];
        ii[n].imageLayout = sampled && in[k] == j->src.view ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                           : VK_IMAGE_LAYOUT_GENERAL;
        wr[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[n].dstSet = s->set;
        wr[n].dstBinding = (uint32_t)b;
        wr[n].descriptorCount = 1;
        wr[n].descriptorType = sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                       : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr[n].pImageInfo = &ii[n];
        n++;
    }
    vkUpdateDescriptorSets(s_dev, (uint32_t)n, wr, 0, NULL);
    s->pipe = pipe;
    s->cls = cls;
    s->mode = mode;
    s->dom_w = dw;
    s->dom_h = dh;
    s->size_w = sw;
    s->size_h = sh;
    s->group = group;
    s->out_img = out_img;
    j->nstep++;
    return s;
}

/* One 2x round: in (sampled view, w x h) to out (a storage view of dst). */
static int tu_round(TuJob *j, VkImageView in, VkImageView out, uint32_t w, uint32_t h)
{
    struct nvk_image *y = tu_scratch(j, w, h);
    VkImageView v[3];
    if (!y)
        return 0;
    v[0] = in;
    if (!tu_add(j, TP_LUMA, NV2A_TEXUP_P_LUMA, w, h, w, h, 16, v, 1, y->view, y->img, 0))
        return 0;
    if (j->algo == NV2A_TEXUP_FSRCNNX) {
        struct nvk_image *f1 = tu_scratch(j, w, h), *f2 = tu_scratch(j, w, h);
        struct nvk_image *a1 = tu_scratch(j, w, h), *a2 = tu_scratch(j, w, h);
        struct nvk_image *b1 = tu_scratch(j, w, h), *b2 = tu_scratch(j, w, h);
        struct nvk_image *io[13][4];
        static const int cls[13] = {
            NV2A_TEXUP_P_FSR_FEATURE, NV2A_TEXUP_P_FSR_FEATURE,
            NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_MODEL,
            NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_MODEL,
            NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_MODEL,
            NV2A_TEXUP_P_FSR_MODEL, NV2A_TEXUP_P_FSR_SUBCONV,
        };
        int i, k;
        if (!f1 || !f2 || !a1 || !a2 || !b1 || !b2)
            return 0;
        {
            struct nvk_image *t[13][4] = {
                { y, NULL, NULL, f1 }, { y, NULL, NULL, f2 },
                { f1, f2, NULL, a1 }, { f1, f2, NULL, a2 },
                { a1, a2, NULL, b1 }, { a1, a2, NULL, b2 },
                { b1, b2, NULL, a1 }, { b1, b2, NULL, a2 },
                { a1, a2, NULL, b1 }, { a1, a2, NULL, b2 },
                { b1, b2, f1, a1 }, { b1, b2, f2, a2 },
                { a1, a2, NULL, b1 },
            };
            memcpy(io, t, sizeof io);
        }
        for (i = 0; i < 13; i++) {
            for (k = 0; k < 3 && io[i][k]; k++)
                v[k] = io[i][k]->view;
            if (!tu_add(j, TP_FSR0 + i, cls[i], w, h, w, h, 16, v, k, io[i][3]->view,
                        io[i][3]->img, 0))
                return 0;
        }
        v[0] = in;
        v[1] = b1->view;
        return tu_add(j, TP_RECOMBINE, NV2A_TEXUP_P_RECOMBINE, w * 2, h * 2, w, h, 16, v, 2, out,
                      j->dst.img, 0) != NULL;
    } else {
        struct nvk_image *y2 = tu_scratch(j, w * 2, h * 2);
        if (!y2)
            return 0;
        v[0] = y->view;
        if (!tu_add(j, TP_NNEDI3, NV2A_TEXUP_P_NNEDI3, w, h, w, h, 16, v, 1, y2->view, y2->img, 0))
            return 0;
        v[0] = in;
        v[1] = y2->view;
        return tu_add(j, TP_RECOMBINE, NV2A_TEXUP_P_RECOMBINE, w * 2, h * 2, w, h, 16, v, 2, out,
                      j->dst.img, 1) != NULL;
    }
}

static TuJob *tu_job_new(const struct nvk_image *src, uint32_t w, uint32_t h, uint32_t levels,
                         int algo, unsigned scale, unsigned wrap)
{
    TuJob *j = (TuJob *)calloc(1, sizeof *j);
    VkDescriptorPoolSize ps[2];
    VkDescriptorPoolCreateInfo pci;
    uint32_t add = scale == 4 ? 2u : 1u;
    VkDeviceSize rbytes = (VkDeviceSize)w * scale * h * scale * 4u
                        + (scale == 4 ? (VkDeviceSize)w * 2 * h * 2 * 4u : 0);
    VkDeviceSize rmodel = rbytes;
    rbytes += (VkDeviceSize)w * h * 4u;   /* the title's level 0, as dst holds it */
    if (!j)
        return NULL;
    j->src = *src;
    j->w = w;
    j->h = h;
    j->levels = levels;
    j->scale = scale;
    j->wrap = wrap;
    j->algo = algo;
    j->rb_model = rmodel;
    memset(ps, 0, sizeof ps);
    ps[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps[0].descriptorCount = 8;
    ps[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    ps[1].descriptorCount = 4 * TU_STEPS;
    memset(&pci, 0, sizeof pci);
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = TU_STEPS;
    pci.poolSizeCount = 2;
    pci.pPoolSizes = ps;
    if (vkCreateDescriptorPool(s_dev, &pci, NULL, &j->pool) != VK_SUCCESS)
        goto fail;
    if (!nvk_image_new(&j->dst, VK_FORMAT_R8G8B8A8_UNORM, w * scale, h * scale, levels + add,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                       | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        goto fail;
    j->lv[0] = tu_level_view(j->dst.img, VK_FORMAT_R8G8B8A8_UNORM, 0);
    if (!j->lv[0])
        goto fail;
    if (!tu_pool_get_buffer(&j->rb, rbytes)
            && !nvk_buffer_new(&j->rb, rbytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                               | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        goto fail;
    j->rb_idle = 1;                   /* nothing recorded into it yet */
    {
        static int dumped;
        const char *dd = recomp_env(RENV_TEXUP_DUMP);
        if (dd && *dd && algo == NV2A_TEXUP_FSRCNNX && dumped < 3
                && nvk_buffer_new(&j->db, (VkDeviceSize)w * h * 16u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                  | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0))
            dumped++;
    }
    if (scale == 2) {
        if (!tu_round(j, src->view, j->lv[0], w, h))
            goto fail;
    } else {
        j->lv[1] = tu_level_view(j->dst.img, VK_FORMAT_R8G8B8A8_UNORM, 1);
        if (!j->lv[1] || !tu_round(j, src->view, j->lv[1], w, h)
                || !tu_round(j, j->lv[1], j->lv[0], w * 2, h * 2))
            goto fail;
    }
    return j;
fail:
    tu_job_free(j);
    return NULL;
}

static double tu_job_cost(const TuJob *j)
{
    double c = 0;
    int i;
    for (i = 0; i < j->nstep; i++)
        c += nv2a_texup_pass_cost(j->step[i].cls, (double)j->step[i].dom_w * j->step[i].dom_h);
    return c;
}

static void tu_mem_barrier(VkCommandBuffer cb)
{
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof mb);
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                     | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
}

/* The title's levels into dst's levels add.. (a blit: dst may be RGBA8, the
 * title's BGRA8). src stays in its read layout around it; dst ends in
 * dst_final. */
static void tu_blit_levels(VkCommandBuffer cb, struct nvk_image *src, struct nvk_image *dst,
                           uint32_t w, uint32_t h, uint32_t levels, uint32_t add,
                           VkImageLayout dst_final)
{
    VkImageLayout src_was = src->layout;
    uint32_t l;
    nvk_image_to(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (dst->layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        nvk_image_to(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (l = 0; l < levels; l++) {
        VkImageBlit b;
        int32_t lw = (int32_t)nv2a_tex_level_dim(w, l), lh = (int32_t)nv2a_tex_level_dim(h, l);
        memset(&b, 0, sizeof b);
        b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.srcSubresource.mipLevel = l;
        b.dstSubresource.mipLevel = l + add;
        b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
        b.srcOffsets[1].x = b.dstOffsets[1].x = lw;
        b.srcOffsets[1].y = b.dstOffsets[1].y = lh;
        b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
        vkCmdBlitImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    }
    nvk_image_to(cb, src, src_was);
    nvk_image_to(cb, dst, dst_final);
}

static void tu_dispatch(VkCommandBuffer cb, const TuJob *j, const TuStep *s, uint32_t col0,
                        uint32_t row0, uint32_t cols, uint32_t rows)
{
    struct tu_pc pc;
    int l = tp_layout(s->pipe);
    memset(&pc, 0, sizeof pc);
    pc.origin[0] = (int32_t)col0;
    pc.origin[1] = (int32_t)row0;
    pc.size[0] = (int32_t)s->size_w;
    pc.size[1] = (int32_t)s->size_h;
    pc.wrap[0] = (j->wrap & 1) != 0;
    pc.wrap[1] = (j->wrap & 2) != 0;
    pc.mode = s->mode;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s_tu_pipe[s->pipe]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s_tu_pl[l], 0, 1, &s->set, 0,
                            NULL);
    vkCmdPushConstants(cb, s_tu_pl[l], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (cols + s->group - 1) / s->group, (rows + s->group - 1) / s->group, 1);
}

/* As nv2a_texup_metal.m's tum_job_encode: whole rows while they fit, else
 * tiles of one group's rows. The first call sets the images up; the last
 * copies the result out for the disk cache and leaves it readable. */
static double tu_job_encode(TuJob *j, VkCommandBuffer cb, double budget, double factor)
{
    double used = 0;
    if (!j->started) {
        uint32_t i;
        for (i = 0; i < (uint32_t)j->nscratch; i++)
            nvk_image_to(cb, &j->scratch[i], VK_IMAGE_LAYOUT_GENERAL);
        tu_blit_levels(cb, &j->src, &j->dst, j->w, j->h, j->levels, j->scale == 4 ? 2u : 1u,
                       VK_IMAGE_LAYOUT_GENERAL);
        j->started = 1;
    }
    tu_mem_barrier(cb);   /* the chunks of earlier submits */
    while (j->cur < j->nstep) {
        TuStep *s = &j->step[j->cur];
        double per = nv2a_texup_pass_cost(s->cls, 1.0) * factor;
        uint32_t left = s->dom_h - s->row, rows = 0, cols, band;
        double room = budget - used;
        if (per <= 0)
            per = 1e-9;
        if (!s->col) {
            rows = room > 0 ? (uint32_t)(room / (per * s->dom_w)) : 0;
            rows = rows / s->group * s->group;
            if (rows > left)
                rows = left;
        }
        if (rows) {
            tu_dispatch(cb, j, s, 0, s->row, s->dom_w, rows);
            used += per * s->dom_w * rows;
            s->row += rows;
        } else {
            band = s->group < left ? s->group : left;
            cols = room > 0 ? (uint32_t)(room / (per * band)) : 0;
            cols = cols / s->group * s->group;
            if (!cols)
                break;
            if (cols > s->dom_w - s->col)
                cols = s->dom_w - s->col;
            tu_dispatch(cb, j, s, s->col, s->row, cols, band);
            used += per * cols * band;
            s->col += cols;
            if (s->col >= s->dom_w) {
                s->col = 0;
                s->row += band;
            }
        }
        if (s->row >= s->dom_h) {
            j->cur++;
            tu_mem_barrier(cb);
        }
    }
    if (j->cur >= j->nstep && !j->finished) {
        VkBufferImageCopy bc[3];
        uint32_t n = 1, W = j->w * j->scale, H = j->h * j->scale;
        memset(bc, 0, sizeof bc);
        bc[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bc[0].imageSubresource.layerCount = 1;
        bc[0].imageExtent.width = W;
        bc[0].imageExtent.height = H;
        bc[0].imageExtent.depth = 1;
        if (j->scale == 4) {
            bc[1] = bc[0];
            bc[1].bufferOffset = (VkDeviceSize)W * H * 4u;
            bc[1].imageSubresource.mipLevel = 1;
            bc[1].imageExtent.width = W / 2;
            bc[1].imageExtent.height = H / 2;
            n = 2;
        }
        /* The title's level 0, below the model's: the result check. */
        bc[n] = bc[0];
        bc[n].bufferOffset = j->rb_model;
        bc[n].imageSubresource.mipLevel = j->scale == 4 ? 2u : 1u;
        bc[n].imageExtent.width = j->w;
        bc[n].imageExtent.height = j->h;
        n++;
        vkCmdCopyImageToBuffer(cb, j->dst.img, VK_IMAGE_LAYOUT_GENERAL, j->rb.buf, n, bc);
        if (j->db.buf && j->nscratch > 5) {
            /* RECOMP_DEBUG=texup_dump: the first round's luma and SUBCONV1
             * (FSRCNNX's last hook), RGBA16F, w x h each. */
            VkBufferImageCopy dc;
            memset(&dc, 0, sizeof dc);
            dc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            dc.imageSubresource.layerCount = 1;
            dc.imageExtent.width = j->w;
            dc.imageExtent.height = j->h;
            dc.imageExtent.depth = 1;
            vkCmdCopyImageToBuffer(cb, j->scratch[0].img, VK_IMAGE_LAYOUT_GENERAL, j->db.buf, 1, &dc);
            dc.bufferOffset = (VkDeviceSize)j->w * j->h * 8u;
            vkCmdCopyImageToBuffer(cb, j->scratch[5].img, VK_IMAGE_LAYOUT_GENERAL, j->db.buf, 1, &dc);
        }
        nvk_image_to(cb, &j->dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        j->finished = 1;
        j->rb_idle = 0;               /* the copy above writes it; idle again once read */
        /* BO-272: its scratch for the next job (recorded after this one on
         * the same queue, behind the barrier its chunks begin with). */
        if (!j->db.buf) {
            int i;
            for (i = 0; i < j->nscratch; i++)
                tu_pool_put_image(&j->scratch[i]);
            j->nscratch = 0;
        }
    }
    return used;
}

/* â”€â”€ slots, timing, the flip â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€ */

#define TU_SLOTS 8
typedef struct {
    int       used;
    TexEntry *e;
    struct nv2a_texup_key k;
    unsigned  scale;
    TuJob    *job;
    struct nvk_image tex;             /* from the disk */
    uint32_t *px;
    size_t    bytes;
    uint64_t  serial;                 /* the submit that completes it; 0: not yet */
    uint64_t  done_flip;
    uint64_t  start_flip;             /* taken */
    int       saved;
    int       verdict;                /* the result check: 0 not yet, 1 kept, -1 refused */
} TuSlot;
static TuSlot   s_tu[TU_SLOTS];
static int      s_tu_job = -1;
static int      s_tu_fifo[TEX_CACHE];
static unsigned s_tu_fh, s_tu_fn;
static struct nv2a_texup_gov s_gov;
static size_t   s_tu_bytes_left = 32u << 20;
static unsigned s_tu_3d;
static int      s_tu_draw_3d, s_bind_tu, s_tu_inited, s_tu_timing;
static uint64_t s_tu_resident;
static double   s_tu_last_pred;
static int      s_tu_disk_pending[TU_SLOTS], s_tu_ndisk;   /* disk results recorded this flip */
/* RECOMP_DEBUG=texup_log: the upscaler's own render-thread time in a flip,
 * by part (ns), said when it passes 1 ms: binds (disk-result uploads,
 * swaps), the readback copy for the disk cache, new jobs, recording, the
 * submit. */
static uint64_t s_tu_ns_bind, s_tu_ns_save, s_tu_ns_new, s_tu_ns_enc, s_tu_ns_sub;

/* Timestamps: the frames' (a pair per submit, up to 8 a frame, 8 frames)
 * and the chunk buffers' (16 pairs). */
#define TQ_FRAME 8
#define TQ_SUB   8
#define TQ_CHUNK 16
static VkQueryPool s_tq;
static unsigned    s_tq_n[TQ_FRAME];             /* pairs used by frame f */
static int         s_tq_open = -1;               /* the pair the open s_cmd began */
static uint64_t    s_tq_chunk_serial[TQ_CHUNK];  /* 0: free */
static double      s_tq_chunk_pred[TQ_CHUNK];
static int         s_tq_chunk_algo[TQ_CHUNK];
static unsigned    s_tq_chunk_next;

static int tu_log(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_TEXUP_LOG) != NULL;
    return on;
}

static void tq_init(void)
{
    VkQueryPoolCreateInfo qi;
    if (s_tq || C->props.limits.timestampPeriod <= 0.0f)
        return;
    memset(&qi, 0, sizeof qi);
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = (TQ_FRAME * TQ_SUB + TQ_CHUNK) * 2;
    if (vkCreateQueryPool(s_dev, &qi, NULL, &s_tq) != VK_SUCCESS)
        s_tq = VK_NULL_HANDLE;
    else
        vkResetQueryPool(s_dev, s_tq, 0, qi.queryCount);
}

/* ensure_cmd: a new frame command buffer begins. */
static void texup_cmd_begin(VkCommandBuffer cb)
{
    unsigned f = (unsigned)(s_presents % TQ_FRAME);
    s_tq_open = -1;
    if (!s_tu_timing || !s_tq || s_tq_n[f] >= TQ_SUB)
        return;
    s_tq_open = (int)(f * TQ_SUB + s_tq_n[f]++);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_tq, (uint32_t)s_tq_open * 2);
}

/* flush: the frame command buffer ends. */
static void texup_cmd_end(VkCommandBuffer cb)
{
    if (s_tq_open >= 0)
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_tq,
                            (uint32_t)s_tq_open * 2 + 1);
    s_tq_open = -1;
}

/* Frame f's GPU ms (the sum of its submits), -1 when not all are there. */
static double tq_frame(unsigned f)
{
    uint64_t ts[TQ_SUB * 2];
    double ms = 0;
    unsigned n = s_tq_n[f], i;
    if (!n)
        return -1;
    if (vkGetQueryPoolResults(s_dev, s_tq, f * TQ_SUB * 2, n * 2, sizeof ts, ts, 8,
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return -1;
    for (i = 0; i < n; i++)
        if (ts[i * 2 + 1] > ts[i * 2])
            ms += (double)(ts[i * 2 + 1] - ts[i * 2]) * C->props.limits.timestampPeriod / 1e6;
    vkResetQueryPool(s_dev, s_tq, f * TQ_SUB * 2, n * 2);
    s_tq_n[f] = 0;
    return ms;
}

static unsigned tu_add_of(unsigned scale)
{
    return scale == 4 ? 2u : scale == 2 ? 1u : 0u;
}

static void texup_init_once(void);

/* Called at every texture bind while the setting is on, so only the flag
 * is read here. The work in texup_init_once (getenv, recomp_exe_dir, the
 * path buffers) used to run before that test at every bind; on Windows
 * ucrt's getenv takes a lock and walks the environment, which cost about
 * 2-3 ms a frame on the render thread (BO-273). */
static void texup_init(void)
{
    if (!s_tu_inited)
        texup_init_once();
}

static void texup_init_once(void)
{
    char sh[1024], dir[900], sub[1000], ver[64] = "";
    char c0[1024] = "", c1[1024] = "", c2[1024] = "";
    const char *cand[4];
    const char *exe = recomp_exe_dir(), *xd = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    FILE *f;
    s_tu_inited = 1;
    nv2a_texup_gov_init(&s_gov);
    tq_init();
    if (xd && *xd)
        snprintf(c0, sizeof c0, "%s/%s/shaders/upscale", xd, nv2a_pcache_app());
    else if (home && *home)
        snprintf(c0, sizeof c0, "%s/.local/share/%s/shaders/upscale", home, nv2a_pcache_app());
    if (exe && *exe) {
        snprintf(c1, sizeof c1, "%s/shaders/upscale", exe);
        snprintf(c2, sizeof c2, "%s/../share/takedawn/shaders/upscale", exe);
    }
    cand[0] = c0; cand[1] = c1; cand[2] = c2; cand[3] = NULL;
    if (!nv2a_texup_shader_dir(cand, sh, sizeof sh)) {
        fprintf(stderr, "[TEXUP] no shader files found: texture upscale stays off\n");
        s_tu_state = -1;
        return;
    }
    snprintf(sub, sizeof sub, "%s/VERSION", sh);
    if ((f = fopen(sub, "rb")) != NULL) {
        if (!fgets(ver, sizeof ver, f))
            ver[0] = 0;
        fclose(f);
    }
    nv2a_texup_set_shaders(sh, strtoull(ver, NULL, 16));
    tu_pipes_async(sh);
    if (nvk_cache_dir(dir, sizeof dir)) {
        snprintf(sub, sizeof sub, "%s/texup", dir);
        nv2a_texup_store_dir(sub);
    }
}

static void tu_slot_free(int i)
{
    TuSlot *s = &s_tu[i];
    if (s->e && s->e->tu_slot == i + 1)
        s->e->tu_slot = 0;
    if (s->job)
        tu_job_free(s->job);   /* everything it has through the garbage */
    if (s->tex.img)
        garbage_push(&s->tex, VK_NULL_HANDLE, NULL);
    free(s->px);
    if (s_tu_job == i)
        s_tu_job = -1;
    memset(s, 0, sizeof *s);
}

static TuSlot *tu_slot_of(const TexEntry *e)
{
    return e->tu_slot ? &s_tu[e->tu_slot - 1] : NULL;
}

static void tu_detach(TexEntry *e, int dynamic)
{
    TuSlot *s = tu_slot_of(e);
    if (s) {
        s->e = NULL;
        e->tu_slot = 0;
    }
    if (e->tu_add) {
        s_tu_resident -= e->tu_bytes;
        nv2a_texup_stats_rw()->upscaled--;
    }
    e->tu = (uint8_t)(dynamic ? TU_NO : TU_NONE);
    e->tu_add = 0;
    e->tu_demote = 0;
    e->tu_bytes = 0;
}

static void tu_fifo_push(TexEntry *e)
{
    if (s_tu_fn < TEX_CACHE) {
        s_tu_fifo[(s_tu_fh + s_tu_fn) % TEX_CACHE] = (int)(e - s_tc);
        s_tu_fn++;
    }
    nv2a_texup_stats_rw()->queued = s_tu_fn;
}

static int tu_room(uint64_t bytes, const TexEntry *keep)
{
    uint64_t cap = nv2a_texup_cap_bytes();
    while (s_tu_resident + bytes > cap) {
        TexEntry *lru = NULL;
        int i;
        for (i = 0; i < TEX_CACHE; i++) {
            TexEntry *c = &s_tc[i];
            if (c->live && c->tu_add && !c->tu_demote && c != keep
                    && (!lru || c->used < lru->used))
                lru = c;
        }
        if (!lru)
            return 0;
        lru->tu_demote = 1;
        s_tu_resident -= lru->tu_bytes;
        lru->tu_bytes = 0;
        nv2a_texup_stats_rw()->demoted++;
    }
    return 1;
}

/* An entry lets go of its image (a new upload, another texture in the
 * entry, a scaled picture, an upscaled one). A job made from that image
 * reads it in its first and last passes, chunk by chunk over many flips:
 * the job takes it over and frees it with its own images, when the GPU is
 * done with its last chunk. Before, the image went once the frames then out
 * were done, and the job's next chunks sampled freed memory (a GPU page
 * fault, then a ring reset or a lost device: the Deck at the car select,
 * NNEDI3). Otherwise it goes when the frames that may use it are done. */
static void tex_retire(struct nvk_image *im)
{
    int i;
    if (im->img)
        for (i = 0; i < TU_SLOTS; i++) {
            TuJob *j = s_tu[i].used ? s_tu[i].job : NULL;
            if (j && !j->src_owned && j->src.img == im->img) {
                j->src_owned = 1;
                memset(im, 0, sizeof *im);
                return;
            }
        }
    garbage_push(im, VK_NULL_HANDLE, NULL);
}

/* The slot's image becomes the entry's (the job's dst or the disk one). */
static void tu_save(TuSlot *s);
static int tu_check(TuSlot *s);

static void tu_swap(TexEntry *e, TuSlot *s)
{
    uint64_t bytes = (uint64_t)nv2a_tex_texels(e->width * s->scale, e->height * s->scale,
                                               e->levels + tu_add_of(s->scale)) * 4u;
    struct nv2a_texup_stats *st = nv2a_texup_stats_rw();
    struct nvk_image ni;
    if (!tu_room(bytes, e)) {
        st->dropped++;
        e->tu = TU_NO;
        tu_slot_free((int)(s - s_tu));
        return;
    }
    if (s->job && !tu_check(s)) {
        e->tu = TU_NO;   /* the title's texture stays */
        tu_slot_free((int)(s - s_tu));
        return;
    }
    if (s->job) {
        tu_save(s);   /* its result to the disk cache before the job goes */
        s->job->rb_idle = 1;   /* done and read: its buffer may serve the next job */
        ni = s->job->dst;
        memset(&s->job->dst, 0, sizeof s->job->dst);   /* the entry owns it now */
    } else {
        ni = s->tex;
        memset(&s->tex, 0, sizeof s->tex);
    }
    tex_retire(&e->im);
    e->im = ni;
    e->tu_add = (uint8_t)tu_add_of(s->scale);
    e->tu_bytes = bytes;
    e->tu = TU_UP;
    s_tu_resident += bytes;
    st->resident_bytes = s_tu_resident;
    st->upscaled++;
    st->swaps++;
    if (tu_log())
        fprintf(stderr, "[TEXUP] swap %016llx %ux%u x%u (%s), flip %llu\n",
                (unsigned long long)e->hash, e->width, e->height, s->scale,
                s->job ? "computed" : "from disk", (unsigned long long)s_presents);
    tu_slot_free((int)(s - s_tu));
}

/* A disk result into a BGRA8 image: its levels by the upload ring, the
 * title's by a blit, on the upload command buffer. 0: no room or memory. */
static int tu_from_file(TuSlot *s, TexEntry *e)
{
    uint32_t add = tu_add_of(s->scale), W = e->width * s->scale, H = e->height * s->scale;
    if (!nvk_image_new(&s->tex, RT_FORMAT, W, H, e->levels + add,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    if (!upload_level(&s->tex, 0, W, H, s->px, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0)
            || (add == 2 && !upload_level(&s->tex, 1, W / 2, H / 2, s->px + (size_t)W * H,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0))) {
        garbage_push(&s->tex, VK_NULL_HANDLE, NULL);
        memset(&s->tex, 0, sizeof s->tex);
        return 0;
    }
    ensure_up();
    tu_blit_levels(s_up, &e->im, &s->tex, e->width, e->height, e->levels, add,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}

static void texup_bind_(TexEntry *e, const Stage *t, const uint8_t *mem);
static void tu_step(TexEntry *e, TuSlot *s);

static void texup_bind(TexEntry *e, const Stage *t, const uint8_t *mem)
{
    uint64_t t0 = tu_log() && e->tu >= TU_DISK && e->tu <= TU_BUSY ? now_ns() : 0;
    texup_bind_(e, t, mem);
    if (t0)
        s_tu_ns_bind += now_ns() - t0;
}

static void texup_bind_(TexEntry *e, const Stage *t, const uint8_t *mem)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t gen = nv2a_texup_generation();
    int algo = nv2a_texup_algo();
    TuSlot *s;

    if (e->tgen != gen) {
        tu_detach(e, 0);
        e->tgen = gen;
    }
    if (!algo)
        return;
    texup_init();
    if (tu_state() != 1)
        return;
    switch (e->tu) {
    case TU_NONE: {
        struct nv2a_texup_tex q;
        int why;
        memset(&q, 0, sizeof q);
        q.size_from_format = nv2a_tex_size_from_format(t->color);
        q.sign = e->sign != 0;
        q.cube = t->cube;
        q.replaced = e->rep != 0 || e->up_scale || e->scale;
        q.w = t->width;
        q.h = t->height;
        q.levels = t->levels;
        q.draw_3d = s_tu_draw_3d;
        q.ever_2d = e->ui;
        why = nv2a_texup_rule(&q);
        if (why == NV2A_TEXUP_OK) {
            e->tu = TU_SEEN;
            e->tu_flip = g->flips;
            e->tu_hash = e->hash;
            if (tu_log())    /* first sight: with the swap line, the wait for it */
                fprintf(stderr, "[TEXUP] seen %016llx %ux%u, flip %llu\n",
                        (unsigned long long)e->hash, t->width, t->height,
                        (unsigned long long)s_presents);
        } else if (why != NV2A_TEXUP_2D || e->ui) {
            e->tu = TU_NO;
        }
        break;
    }
    case TU_SEEN: {
        int i, r;
        uint32_t *px = NULL;
        size_t bytes = 0;
        if (e->hash != e->tu_hash || e->ui) {
            e->tu = TU_NO;
            break;
        }
        if (g->flips < e->tu_flip + 2)
            break;
        if (nv2a_texup_skip(nv2a_texrep_hash(mem + t->offset, t->color, t->width, t->height,
                                             t->pitch))) {
            e->tu = TU_NO;
            break;
        }
        for (i = 0; i < (int)nv2a_texup_slots() && s_tu[i].used; i++)
            ;
        if (i == (int)nv2a_texup_slots())
            break;
        s = &s_tu[i];
        memset(s, 0, sizeof *s);
        s->used = 1;
        s->e = e;
        s->start_flip = s_presents;
        s->scale = nv2a_texup_factor_for(t->width, t->height);
        s->k.hash = e->hash;
        s->k.w = t->width;
        s->k.h = t->height;
        s->k.format = t->color;
        s->k.algo = (uint32_t)algo;
        s->k.scale = s->scale;
        s->k.wrap = ((t->addr_u & 0xF) == 1 ? 1u : 0u) | ((t->addr_v & 0xF) == 1 ? 2u : 0u);
        s->k.shaders = nv2a_texup_shader_version();
        e->tu_slot = (uint8_t)(i + 1);
        e->tu = TU_DISK;
        nv2a_texup_stats_rw()->jobs++;
        r = nv2a_texup_load(&s->k, &px, &bytes);
        if (r == NV2A_TEXUP_ABSENT) {
            e->tu = TU_WAIT;
            tu_fifo_push(e);
        }
        break;
    }
    case TU_DISK:
    case TU_BUSY:
        s = tu_slot_of(e);
        if (!s) {
            e->tu = TU_NONE;
            break;
        }
        tu_step(e, s);
        break;
    default:
        break;
    }
}

/* A slot's next step, at a bind of its entry or at the flip (BO-272: a
 * result whose texture is not drawn again would otherwise hold its slot
 * until it is given back, 600 flips later, and the countdown's textures
 * waited behind the garage's). TU_DISK: the file's read, its upload under
 * the flip's byte slice, the swap once that upload is done; TU_BUSY: the
 * swap once the job's last submit is done. */
static void tu_step(TexEntry *e, TuSlot *s)
{
    if (e->tu == TU_DISK) {
        if (!s->px && !s->tex.img) {
            int r = nv2a_texup_load(&s->k, &s->px, &s->bytes);
            size_t want = (size_t)e->width * s->scale * e->height * s->scale * 4u
                        + (s->scale == 4 ? (size_t)e->width * 2 * e->height * 2 * 4u : 0);
            if (r == NV2A_TEXUP_ABSENT || (r == NV2A_TEXUP_READY && s->bytes != want)) {
                if (r == NV2A_TEXUP_ABSENT)
                    nv2a_texup_stats_rw()->absent++;
                free(s->px);
                s->px = NULL;
                e->tu = TU_WAIT;
                tu_fifo_push(e);
                return;
            }
        }
        if (s->px && !s->tex.img && s_tu_ndisk < TU_SLOTS
                && nv2a_texup_swap_fits(s->bytes, s_tu_bytes_left,
                                        nv2a_texup_gov_swap_bytes(&s_gov))) {
            if (!tu_from_file(s, e)) {
                e->tu = TU_NO;
                tu_slot_free((int)(s - s_tu));
                return;
            }
            s_tu_bytes_left -= s->bytes < s_tu_bytes_left ? s->bytes : s_tu_bytes_left;
            free(s->px);
            s->px = NULL;
            s_tu_disk_pending[s_tu_ndisk++] = (int)(s - s_tu);
            nv2a_texup_stats_rw()->from_disk++;
        }
        if (s->tex.img && s->serial && serial_done() >= s->serial)
            tu_swap(e, s);
    } else if (e->tu == TU_BUSY) {
        if (s->job && s->job->finished && s->serial && serial_done() >= s->serial)
            tu_swap(e, s);
    }
}

/* A finished job's level 0 (1) from its host buffer to the disk cache. */
static int tu_check(TuSlot *s)
{
    TuJob *j = s->job;
    if (!s->verdict) {
        const uint8_t *m = (const uint8_t *)j->rb.map;
        s->verdict = m && nv2a_texup_result_ok(m, m + j->rb_model, j->w, j->h, j->scale) ? 1 : -1;
        if (s->verdict < 0) {
            nv2a_texup_stats_rw()->refused++;
            fprintf(stderr, "[TEXUP] refused %016llx %ux%u x%u %s: the result does not match the"
                    " title's texture (alpha or brightness); the title's is kept, nothing saved\n",
                    (unsigned long long)s->k.hash, j->w, j->h, j->scale,
                    nv2a_texup_algo_name((int)s->k.algo));
        }
    }
    return s->verdict > 0;
}

static void tu_save(TuSlot *s)
{
    TuJob *j = s->job;
    size_t bytes = (size_t)j->rb_model;
    uint64_t t0;
    if (s->saved || !j->rb.map)
        return;
    s->saved = 1;
    if (!tu_check(s))
        return;
    t0 = tu_log() ? now_ns() : 0;
    if (j->db.map) {
        /* RECOMP_DEBUG=texup_dump: half floats out as floats. */
        const char *dd = recomp_env(RENV_TEXUP_DUMP);
        const uint16_t *hp = (const uint16_t *)j->db.map;
        int part;
        for (part = 0; part < 2 && dd; part++) {
            char path[1200];
            FILE *f;
            size_t i, n = (size_t)j->w * j->h * 4u;
            snprintf(path, sizeof path, "%s/%016llx_%ux%u_w%u_%s.f32", dd,
                     (unsigned long long)s->k.hash, j->w, j->h, j->wrap, part ? "model" : "luma");
            if ((f = fopen(path, "wb")) == NULL)
                continue;
            for (i = 0; i < n; i++) {
                float v = hdr_h2f(hp[part * n + i]);
                fwrite(&v, 4, 1, f);
            }
            fclose(f);
            fprintf(stderr, "[TEXUP] dump %s\n", path);
        }
    }
    nv2a_texup_save_rgba(&s->k, (const uint32_t *)j->rb.map, bytes);
    if (t0)
        s_tu_ns_save += now_ns() - t0;
}

static void texup_flip(void)
{
    static uint64_t last_ns, last_uploads;
    uint64_t now = now_ns();
    double frame_ms = last_ns ? (double)(now - last_ns) / 1e6 : 16.7, budget, gpu_ms = -1,
           tu_ms = 0;
    int algo = nv2a_texup_algo(), computed = s_tu_last_pred > 0, i;
    struct nv2a_texup_stats *st = nv2a_texup_stats_rw();
    uint64_t tl0 = 0, tl1;

    nv2a_texup_ctl(s_presents);
    s_tu_timing = algo != 0 || s_drs.policy.target || xbox_FrametimeOn();
    last_ns = now;
    if (s_tq) {
        uint64_t done = serial_done();
        if (s_presents >= 3)
            gpu_ms = tq_frame((unsigned)((s_presents - 3) % TQ_FRAME));
        for (i = 0; i < TQ_CHUNK; i++) {
            uint64_t ts[2];
            unsigned q = (TQ_FRAME * TQ_SUB + (unsigned)i) * 2;
            if (!s_tq_chunk_serial[i] || done < s_tq_chunk_serial[i])
                continue;
            if (vkGetQueryPoolResults(s_dev, s_tq, q, 2, sizeof ts, ts, 8,
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0]) {
                double ms = (double)(ts[1] - ts[0]) * C->props.limits.timestampPeriod / 1e6;
                tu_ms += ms;
                nv2a_texup_gov_measured(&s_gov, s_tq_chunk_algo[i], s_tq_chunk_pred[i], ms);
                st->chunk_gpu_ms += ms;
                st->chunk_pred_ms += s_tq_chunk_pred[i];
                st->chunk_buffers++;
            }
            vkResetQueryPool(s_dev, s_tq, q, 2);
            s_tq_chunk_serial[i] = 0;
        }
    }
    drs_feedback(gpu_ms);
    xbox_FrametimeGpu(gpu_ms, tu_ms, s_tu_last_pred);
    if (!s_tu_inited) {
        last_uploads = s_tex_uploads;
        s_tu_3d = 0;
        if (s_presents % 300 == 0 && tu_log())
            fprintf(stderr, "[TEXUP] flip %llu: off, images %.1f MB\n",
                    (unsigned long long)s_presents, (double)nvk_image_bytes() / 1048576.0);
        return;
    }
    tl0 = tu_log() ? now_ns() : 0;
    {
        /* BO-272: where the title is (its loading screen, the countdown);
         * graphics.texture_upscale_preload off: always play, as before. */
        int ld = nv2a_texup_preload() ? nv2a_texup_loading() : NV2A_TEXUP_PLAY;
        if (ld != s_gov.loading && tu_log())
            fprintf(stderr, "[TEXUP] title: %s, flip %llu\n",
                    ld == NV2A_TEXUP_LOADING ? "loading" : ld == NV2A_TEXUP_PRESTART ? "prestart"
                                                                                  : "play",
                    (unsigned long long)s_presents);
        nv2a_texup_gov_loading(&s_gov, ld);
    }
    nv2a_texup_gov_frame(&s_gov, now, gpu_ms, frame_ms,
                         nv2a_texup_preload()
                             ? nv2a_texup_period_ms(xbox_FlipHostPeriodNs(),
                                                    xbox_HostFlipIntervalAsked())
                             : nv2a_texup_period_ms(0, xbox_HostFlipIntervalAsked()),
                         s_tu_3d, (unsigned)(s_tex_uploads - last_uploads), computed);
    last_uploads = s_tex_uploads;
    s_tu_3d = 0;
    s_tu_last_pred = 0;
    s_tu_bytes_left = nv2a_texup_gov_swap_bytes(&s_gov);
    /* A finished job: its result to the disk cache once its submit is done. */
    for (i = 0; i < TU_SLOTS; i++) {
        TuSlot *s = &s_tu[i];
        int done;
        if (!s->used)
            continue;
        done = s->serial && serial_done() >= s->serial
            && (!s->job || s->job->finished);
        if (done && s->job) {
            tu_save(s);
            s->job->rb_idle = 1;
        }
        if (done && !s->done_flip)
            s->done_flip = s_presents;
        /* BO-272: the next step without waiting for a bind (preload off:
         * at the bind only, as before). */
        if (nv2a_texup_preload() && s->e && s->e->live && s->e->tu_slot == i + 1
                && (s->e->tu == TU_DISK || s->e->tu == TU_BUSY)) {
            tu_step(s->e, s);
            if (!s->used)
                continue;
        }
        /* ... and a disk read whose texture was not bound again in 10 s
         * gives its slot back (read again at the next bind), so a few
         * such cannot hold all eight. */
        if ((!s->e && (done || !s->serial) && i != s_tu_job)
                || (s->done_flip && s_presents - s->done_flip > nv2a_texup_free_flips())
                || (s->e && s->e->tu == TU_DISK && !s->tex.img && !s->serial
                    && s_presents - s->start_flip > nv2a_texup_free_flips())) {
            if (s->e)
                s->e->tu = TU_NONE;
            tu_slot_free(i);
        }
    }
    /* RECOMP_DEBUG=texup_stress=n: every n flips the running job's texture
     * is taken as changed (its entry uploads it again at its next bind), the
     * way a title's own change goes (the car select's textures): a stress
     * test of the job's hold on the image it reads. */
    {
        static int every = -1;
        if (every < 0) {
            const char *x = recomp_env(RENV_TEXUP_STRESS);
            every = x && *x ? atoi(x) : 0;
        }
        if (every > 0 && s_tu_job >= 0 && s_tu[s_tu_job].e && s_tu[s_tu_job].job
                && s_tu[s_tu_job].job->started && !s_tu[s_tu_job].job->finished
                && s_presents % (unsigned)every == 0) {
            TexEntry *e = s_tu[s_tu_job].e;
            if (tu_log())
                fprintf(stderr, "[TEXUP] stress: %016llx taken as changed, flip %llu\n",
                        (unsigned long long)e->hash, (unsigned long long)s_presents);
            e->hash ^= 1;
            e->gen = 0;
        }
    }
    if (s_tu_job >= 0 && s_tu[s_tu_job].job && s_tu[s_tu_job].job->finished
            && s_tu[s_tu_job].serial)
        s_tu_job = -1;
    if (algo && tu_state() == 1) {
        /* The jobs: in play one new job a flip and its chunks under the
         * budget; before the GO and on the loading screen (BO-272) the
         * budget is larger and, as long as it and the render-thread
         * allowance last, a finished job is followed by the next in the
         * same flip. */
        unsigned started = 0, maxj = nv2a_texup_gov_jobs(&s_gov);
        unsigned q = s_tq_chunk_next % TQ_CHUNK;
        double left, pred_all = 0, rt_ms = nv2a_texup_gov_rt_ms(&s_gov);
        uint64_t rt0 = now_ns();
        int timed = 0, algo0 = 0;
        budget = nv2a_texup_gov_budget(&s_gov, now);
        left = budget;
        for (;;) {
            TuSlot *s;
            double pred;
            uint64_t tn;
            if (s_tu_job >= 0 && s_tu[s_tu_job].job && s_tu[s_tu_job].job->finished
                    && s_tu[s_tu_job].serial)
                s_tu_job = -1;
            while (s_tu_job < 0 && s_tu_fn && started < maxj
                   && (!started || (double)(now_ns() - rt0) / 1e6 < rt_ms)) {
                TexEntry *e = &s_tc[s_tu_fifo[s_tu_fh]];
                s = tu_slot_of(e);
                s_tu_fh = (s_tu_fh + 1) % TEX_CACHE;
                s_tu_fn--;
                if (!e->live || e->tu != TU_WAIT || !s || s->e != e)
                    continue;
                tn = tl0 ? now_ns() : 0;
                s->job = tu_job_new(&e->im, e->width, e->height, e->levels, (int)s->k.algo,
                                    s->scale, s->k.wrap);
                if (tn)
                    s_tu_ns_new += now_ns() - tn;
                if (!s->job) {
                    e->tu = TU_NO;
                    tu_slot_free((int)(s - s_tu));
                    continue;
                }
                e->tu = TU_BUSY;
                s_tu_job = (int)(s - s_tu);
                st->computed++;
                started++;
                if (tu_log())
                    fprintf(stderr, "[TEXUP] job %016llx %ux%u x%u %s: %.2f ms predicted%s\n",
                            (unsigned long long)e->hash, e->width, e->height, s->scale,
                            nv2a_texup_algo_name((int)s->k.algo), tu_job_cost(s->job),
                            s_gov.loading ? " (before the race)" : "");
            }
            if (s_tu_job < 0 || left <= 0 || s_tu[s_tu_job].job->finished)
                break;
            s = &s_tu[s_tu_job];
            tn = tl0 ? now_ns() : 0;
            ensure_up();
            if (!timed && s_tq && !s_tq_chunk_serial[q]) {
                vkCmdWriteTimestamp(s_up, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_tq,
                                    (TQ_FRAME * TQ_SUB + q) * 2);
                timed = 1;
                algo0 = (int)s->k.algo;
            }
            pred = tu_job_encode(s->job, s_up, left, s_gov.factor[s->k.algo]);
            left -= pred;
            pred_all += pred;
            if (tn)
                s_tu_ns_enc += now_ns() - tn;
            /* Submitted at once, behind the frame: its serial is the next. */
            if (!s->job->finished)
                break;                   /* the budget ended inside it */
            s->serial = s_next_serial;
        }
        st->queued = s_tu_fn;
        if (timed) {
            vkCmdWriteTimestamp(s_up, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_tq,
                                (TQ_FRAME * TQ_SUB + q) * 2 + 1);
            s_tq_chunk_serial[q] = s_next_serial;
            s_tq_chunk_pred[q] = pred_all;
            s_tq_chunk_algo[q] = algo0;
            s_tq_chunk_next++;
        }
        s_tu_last_pred = pred_all;
    }
    if (s_tu_ndisk) {
        for (i = 0; i < s_tu_ndisk; i++)
            s_tu[s_tu_disk_pending[i]].serial = s_next_serial;
        s_tu_ndisk = 0;
    }
    if (s_up) {
        uint64_t tn = tl0 ? now_ns() : 0;
        flush(0, FL_FLIP);
        if (tn)
            s_tu_ns_sub += now_ns() - tn;
    }
    if (tl0) {
        tl1 = now_ns() - tl0 + s_tu_ns_bind;
        if (tl1 > 1000000u)
            fprintf(stderr, "[TEXUP] flip %llu: render thread %.2f ms (binds %.2f; readback"
                    " copies %.2f, at a bind or here; new jobs %.2f, recording %.2f, submit %.2f)\n",
                    (unsigned long long)s_presents, tl1 / 1e6, s_tu_ns_bind / 1e6,
                    s_tu_ns_save / 1e6, s_tu_ns_new / 1e6, s_tu_ns_enc / 1e6, s_tu_ns_sub / 1e6);
        s_tu_ns_bind = s_tu_ns_save = s_tu_ns_new = s_tu_ns_enc = s_tu_ns_sub = 0;
    }
    st->resident_bytes = s_tu_resident;
    if (s_presents % 300 == 0 && (algo || tu_log())) {
        struct nv2a_texup_stats x;
        nv2a_texup_stats(&x);
        fprintf(stderr, "[TEXUP] flip %llu: %s, images %.1f MB, %u upscaled (%.1f MB), %u waiting;"
                " jobs %llu, from disk %llu, computed %llu, saved %llu, dropped %llu, refused %llu,"
                " demoted %llu;"
                " chunks %.1f ms GPU (%.1f predicted) in %llu buffers; factor %.2f; pauses %llu\n",
                (unsigned long long)s_presents, nv2a_texup_algo_name(algo),
                (double)nvk_image_bytes() / 1048576.0, x.upscaled,
                (double)x.resident_bytes / 1048576.0, x.queued, (unsigned long long)x.jobs,
                (unsigned long long)x.from_disk, (unsigned long long)x.computed,
                (unsigned long long)x.saved, (unsigned long long)x.dropped,
                (unsigned long long)x.refused,
                (unsigned long long)x.demoted, x.chunk_gpu_ms, x.chunk_pred_ms,
                (unsigned long long)x.chunk_buffers, algo ? s_gov.factor[algo] : 0.0,
                (unsigned long long)s_gov.pauses);
    }
}

/* Detailed sampled CPU attribution, confined to experimental builds. */
#if defined(AMPED_TEXTURE_DETAIL_TEST)
static struct { uint64_t calls, samples, sync_ns, lookup_ns, hash_ns, hashes, last; } s_tex_detail;
static int amped_tex_detail_on(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *p = getenv("AMPED_TEXTURE_DETAIL");
        enabled = p && !strcmp(p, "1");
    }
    return enabled;
}
static void amped_tex_detail_flip(void)
{
    uint64_t frames;
    if (!amped_tex_detail_on() || !s_presents || s_presents - s_tex_detail.last < 300) return;
    frames = s_presents - s_tex_detail.last;
    (fprintf)(stderr, "[AMPED_TEXTURE_DETAIL] presents=%llu frames=%llu calls=%llu samples=%llu sync_ns=%llu lookup_ns=%llu hashes=%llu hash_ns=%llu\n",
              (unsigned long long)s_presents, (unsigned long long)frames,
              (unsigned long long)s_tex_detail.calls, (unsigned long long)s_tex_detail.samples,
              (unsigned long long)s_tex_detail.sync_ns, (unsigned long long)s_tex_detail.lookup_ns,
              (unsigned long long)s_tex_detail.hashes, (unsigned long long)s_tex_detail.hash_ns);
    s_tex_detail.calls = s_tex_detail.samples = s_tex_detail.sync_ns = 0;
    s_tex_detail.lookup_ns = s_tex_detail.hashes = s_tex_detail.hash_ns = 0;
    s_tex_detail.last = s_presents;
}
#endif

/* The texture cache's lookup (tex_bind): what makes an entry the stage's,
 * and a small table from a hash of that key to the entry last found. */
static int tc_match(const TexEntry *c, const Stage *t)
{
    return c->live && c->offset == t->offset && c->color == t->color
        && c->width == t->width && c->height == t->height
        && c->pitch == t->pitch && c->palette == t->palette
        && c->levels == t->levels && c->sign == stage_signed(t);
}

#define TC_HINT 1024
static uint16_t s_tc_hint[TC_HINT];   /* entry + 1, 0: none */

static unsigned tc_hint_key(const Stage *t)
{
    uint32_t h = t->offset * 0x9E3779B1u;
    h ^= ((uint32_t)t->color << 24) ^ (t->width << 12) ^ t->height ^ (t->palette * 0x85EBCA6Bu);
    h ^= h >> 15;
    return h & (TC_HINT - 1);
}

static VkImageView tex_bind(const Stage *t)
{
#if defined(AMPED_TEXTURE_DETAIL_TEST)
    int detail = amped_tex_detail_on() && !(++s_tex_detail.calls & 127u);
    uint64_t detail_mark = detail ? now_ns() : 0;
    if (detail) ++s_tex_detail.samples;
#endif
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes = 0, i;
    TexEntry *e = NULL, *victim = &s_tc[0];
    unsigned hk;
    unsigned want;
    uint32_t cut;
    int algo;

    s_bind_tu = 0;
    s_bind_snow = 0;
    s_bind_bough = 0;
    s_bind_scale = 0;
    s_bind_zbias = 0.0f;
    s_bind_hgain = NULL;
    s_bind_solo = 0;

    if (t->valid && (uint64_t)t->width * t->height <= TEX_MAX_TEXELS)
        bytes = nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    /* A render target over the bytes is written back first (Metal's decode
     * sync). */
    if (bytes) {
        uint32_t lo = t->offset & 0x07FFFFFFu, hi = lo + bytes;
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            uint32_t rlo = rt->addr & 0x07FFFFFFu;
            if (rt->im.img && rt->dirty && rt->pitch
                    && lo < rlo + rt->pitch * rt->h && rlo < hi) {
                if (rt_drop_if_stale(rt, "sync"))
                    continue;
                s_decode_syncs++;
                if (vk_trace())
                    fprintf(stderr, LOGP "decode sync: target 0x%08X %ux%u (%u bytes) for"
                            " texture 0x%08X fmt 0x%02X %ux%u (%u bytes), flip %llu\n",
                            rt->offset, rt->w, rt->h, rt->pitch * rt->h, t->offset,
                            t->color, t->width, t->height, bytes,
                            (unsigned long long)s_presents);
                rt_sync(rt, rt->pitch);
            }
        }
    }
#if defined(AMPED_TEXTURE_DETAIL_TEST)
    if (detail) { uint64_t now = now_ns(); s_tex_detail.sync_ns += now - detail_mark; detail_mark = now; }
#endif
    if (!bytes) {
        static uint8_t said[256];
        if ((uint64_t)t->width * t->height > TEX_MAX_TEXELS)
            return s_black.view;
        /* Amped comparison only: isolate whether the unsupported linear
         * D24S8 fallback contributes to the purple terrain. Black is not a
         * correct implementation of depth-texture sampling. */
        if (t->color == 0x2Eu && getenv("AMPED_DEPTH_BLACK_EXPERIMENT"))
            return s_black.view;
        if (!said[t->color & 0xFF]) {
            said[t->color & 0xFF] = 1;
            fprintf(stderr, LOGP "\x1b[1;35mtexture format 0x%02X (%ux%u at"
                    " 0x%08X) not decoded: drawn magenta\x1b[0m\n",
                    t->color, t->width, t->height, t->offset);
        }
        return s_magenta.view;
    }
    /* BO-277: the entry this stage's key found last, checked, before the
     * walk over all 256 (a texture bind is ~5 a draw, ~6000 a frame: the
     * walk was ~0.25 ms a frame of the render thread). A miss walks as
     * before, for the entry or the victim. */
    hk = tc_hint_key(t);
    if (s_tc_hint[hk] && tc_match(&s_tc[s_tc_hint[hk] - 1], t))
        e = &s_tc[s_tc_hint[hk] - 1];
    for (i = 0; !e && i < TEX_CACHE; i++) {
        TexEntry *c = &s_tc[i];
        if (tc_match(c, t)) {
            e = c;
            break;
        }
        if (!c->live || (victim->live && c->used < victim->used))
            victim = c;
    }
    s_tc_hint[hk] = (uint16_t)((e ? e : victim) - s_tc + 1);
#if defined(AMPED_TEXTURE_DETAIL_TEST)
    if (detail) { uint64_t now = now_ns(); s_tex_detail.lookup_ns += now - detail_mark; }
#endif
    /* graphics.ui_scale: a texture a 2D draw binds is scaled, from then on
     * and for every draw (off: want is 0 and nothing here differs). */
    want = nv2a_texscale_factor();
    algo = (int)nv2a_texscale_algo();
    if (want && !((s_draw_2d || (e && e->ui)) && !stage_signed(t)
                  && nv2a_texscale_tex_ok(nv2a_tex_size_from_format(t->color), t->width,
                                          t->height, t->levels)))
        want = 0;
    /* BO-171: a mipmapped texture an alpha-tested draw binds gets levels
     * made for that test, once (as Metal). */
    cut = 0;
    if (nv2a_texmip_mode() & NV2A_TEXMIP_LEVELS) {
        const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
        if (t->levels > 1 && nv2a_tex_filter_mip(t->filter) && !stage_signed(t))
            cut = nv2a_texmip_cut_ref(v->atest_enable, v->atest_func, v->atest_ref);
        if (e && e->cut)
            cut = e->cut;
    }
    if (e) {
        /* A replaced texture whose variant changed is uploaded again; so is
         * one whose scale is not the one wanted now. */
        int stale = (e->rep && e->rep != nv2a_texrep_generation())
                 || e->scale != want || (want && e->salgo != algo) || e->cut != cut
                 /* BO-245, as Metal */
                 || (e->tu_add && (e->tgen != nv2a_texup_generation() || e->tu_demote));
        if (s_draw_2d)
            e->ui = 1;
        if (e->gen != g->flips || stale) {
            uint64_t h;
#if defined(AMPED_TEXTURE_DETAIL_TEST)
            uint64_t hash_mark = detail ? now_ns() : 0;
#endif
            h = tex_hash_pal(mem, t, bytes);
#if defined(AMPED_TEXTURE_DETAIL_TEST)
            if (detail) { s_tex_detail.hash_ns += now_ns() - hash_mark; ++s_tex_detail.hashes; }
#endif
            s_tex_rehash++;
            e->gen = g->flips;
            if (h != e->hash || stale) {
                struct nvk_image ni;
                if (e->tu || e->tu_slot || e->tu_add)
                    tu_detach(e, e->tu == TU_SEEN && h != e->hash);
                e->hash = h;
                s_tex_changed++;
                if (!tex_upload(t, want, algo, cut, &ni))
                    return s_black.view;
                tex_retire(&e->im);
                e->rep = s_tex_rep;
                e->cut = cut;
                e->zbias = nv2a_texrep_zbias(mem + t->offset, t->color, t->width,
                                             t->height, t->pitch);
                e->rhash = s_up_rhash;
                e->hgain = nv2a_texrep_hdr_gain(mem + t->offset, t->color, t->width,
                                                t->height, t->pitch);
                e->solo = (uint8_t)nv2a_texrep_hdr_stage0_only(mem + t->offset, t->color,
                                                               t->width, t->height, t->pitch);
                e->im = ni;
                e->scale = (uint8_t)want;
                e->salgo = (uint8_t)algo;
                e->up_scale = (uint8_t)s_bind_scale;
                e->hd_levels = (uint8_t)s_hd_levels;
                e->hd_snow = (uint8_t)s_hd_snow;
                e->hd_bough = s_hd_bough;
                e->pend = (uint8_t)s_up_pend;
                e->skey = s_up_key;
                e->pgen = g->flips;
                e->pal_len = t->pal_len;
            }
        }
    } else {
        struct nvk_image ni;
        e = victim;
        if (e->live)
            tex_retire(&e->im);
        if (e->tu || e->tu_slot || e->tu_add)
            tu_detach(e, 0);
        e->tgen = nv2a_texup_generation();
        memset(&e->im, 0, sizeof e->im);
        e->live = 0;
        if (!tex_upload(t, want, algo, cut, &ni))
            return s_black.view;
        e->ui = (uint8_t)(s_draw_2d != 0);
        e->scale = (uint8_t)want;
        e->salgo = (uint8_t)algo;
        e->up_scale = (uint8_t)s_bind_scale;
        e->hd_levels = (uint8_t)s_hd_levels;
        e->hd_snow = (uint8_t)s_hd_snow;
        e->hd_bough = s_hd_bough;
        e->pend = (uint8_t)s_up_pend;
        e->skey = s_up_key;
        e->pgen = g->flips;
        e->pal_len = t->pal_len;
        e->use = 0;
        e->cut = cut;
        e->offset = t->offset;
        e->color = t->color;
        e->width = t->width;
        e->height = t->height;
        e->pitch = t->pitch;
        e->palette = t->palette;
        e->levels = t->levels;
        e->sign = stage_signed(t);
        e->gen = g->flips;
#if defined(AMPED_TEXTURE_DETAIL_TEST)
        { uint64_t hash_mark = detail ? now_ns() : 0;
          e->hash = tex_hash_pal(mem, t, bytes);
          if (detail) { s_tex_detail.hash_ns += now_ns() - hash_mark; ++s_tex_detail.hashes; } }
#else
        e->hash = tex_hash_pal(mem, t, bytes);
#endif
        e->rep = s_tex_rep;
        e->zbias = nv2a_texrep_zbias(mem + t->offset, t->color, t->width, t->height,
                                     t->pitch);
        e->rhash = s_up_rhash;
        e->hgain = nv2a_texrep_hdr_gain(mem + t->offset, t->color, t->width, t->height,
                                        t->pitch);
        e->solo = (uint8_t)nv2a_texrep_hdr_stage0_only(mem + t->offset, t->color, t->width,
                                                       t->height, t->pitch);
        e->im = ni;
        e->live = 1;
    }
    /* BO-245: graphics.texture_upscale's steps (Off: only an entry with a
     * slot still out). */
    if (!e->hd_levels && (nv2a_texup_algo() || e->tu_slot))
        texup_bind(e, t, mem);
    s_bind_snow = e->hd_snow;
    s_bind_bough = e->hd_bough;
    s_bind_tu = e->hd_levels ? -(int)e->hd_levels : e->tu_add;
    /* Its scaled picture was being made: asked for once a flip, swapped in
     * when it is there (as Metal). The old image goes when the frames that
     * may use it are done. */
    if (e->pend && e->pgen != g->flips && s_swap_flip != g->flips) {
        e->pgen = g->flips;
        if (!scaled_room(t, e->scale)) {
            e->pend = 0;
        } else {
            uint64_t t0 = ui_scale_log() ? now_ns() : 0;
            int r = nv2a_texscale_get(e->skey, NULL, t->width, t->height, e->scale,
                                      (enum nv2a_texscale_algo)e->salgo, 0, s_scaled);
            if (r == NV2A_TEXSCALE_READY) {
                struct nvk_image ni;
                s_swap_flip = g->flips;   /* one a flip: its upload is the cost */
                e->pend = 0;
                if (scaled_image(t, e->scale, &ni)) {
                    tex_retire(&e->im);
                    e->im = ni;
                    e->up_scale = e->scale;
                    s_tex_uploads++;
                    s_sn.swaps++;
                }
            } else if (r != NV2A_TEXSCALE_PENDING) {
                e->pend = 0;         /* refused or lost: stays as the title's */
            }
            if (ui_scale_log() && r != NV2A_TEXSCALE_PENDING)
                fprintf(stderr, "[UISCALE] swap %016llx %ux%u x%u: %s, %.3f ms on the render"
                        " thread, flip %llu\n", (unsigned long long)e->skey, t->width,
                        t->height, (unsigned)e->scale,
                        r == NV2A_TEXSCALE_READY ? "scaled texture in" : "no result",
                        (double)(now_ns() - t0) / 1e6, (unsigned long long)s_presents);
        }
    }
    e->used = ++s_tc_clock;
    s_bind_scale = e->up_scale;
    s_bind_zbias = e->zbias;
    s_bind_rhash = e->rhash;
    s_bind_hgain = e->hgain;
    s_bind_solo = e->solo;
    s_sn.scaled += e->up_scale != 0;
    if (ui_scale_log())
        ui_scale_use(e, t, mem);
    return e->im.view;
}

/* NV2A wrap modes: 1 wrap, 2 mirror, 3 clamp to edge, 4 border, 5 clamp. */
static VkSamplerAddressMode address_mode(uint32_t m)
{
    switch (m) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

#define SMP_MAX 128
static struct { uint64_t key; VkSampler s; } s_smp[SMP_MAX];
static int s_smp_n;

#if defined(AMPED_SETTINGS_EXPERIMENT)
static int s_amped_sampler_actual, s_amped_sampler_fallback;
#define AMPED_SAMPLER_ACTUAL(v, f) do { s_amped_sampler_actual = (v); s_amped_sampler_fallback = (f); } while (0)
/* outcome: 0 cache hit, 1 created, 2 fallback; no claim about eventual draw. */
static void amped_sampler_observe(int mip, int mn, unsigned scale, int aniso, int outcome)
{
    static int enabled = -1;
    static amped_sampler_counts counts;
    const struct nvk_core *core;
    if (enabled < 0) {
        const char *e = getenv("AMPED_SETTINGS_SAMPLER_TRACE");
        enabled = e && !strcmp(e, "1");
    }
    if (!enabled) return;
    core = nvk_core_get();
    amped_sampler_count(&counts, mip != 0, mn != 0, scale != 0,
                        core && core->max_aniso > 1.0f, aniso, outcome);
    if (amped_sampler_report_due(counts.calls)) {
        (fprintf)(stderr, "[AMPED_SAMPLER] requests=%llu eligible=%llu no_mip=%llu no_linear=%llu scaled=%llu no_cap=%llu selected=1:%llu,2:%llu,4:%llu,8:%llu,16:%llu,other:%llu cache=%llu created=%llu fallback=%llu enhanced_returned=%llu enhanced_fallback=%llu cap=%.2f\n",
            (unsigned long long)counts.calls, (unsigned long long)counts.eligible,
            (unsigned long long)counts.no_mip, (unsigned long long)counts.no_linear,
            (unsigned long long)counts.scaled, (unsigned long long)counts.no_cap,
            (unsigned long long)counts.selected_1, (unsigned long long)counts.selected_2,
            (unsigned long long)counts.selected_4, (unsigned long long)counts.selected_8,
            (unsigned long long)counts.selected_16, (unsigned long long)counts.selected_other,
            (unsigned long long)counts.cached, (unsigned long long)counts.created,
            (unsigned long long)counts.fallback, (unsigned long long)counts.enhanced_returned,
            (unsigned long long)counts.enhanced_fallback, core ? (double)core->max_aniso : 0.0);
    }
}
#define AMPED_SAMPLER_OBSERVE(outcome) amped_sampler_observe(mip, mn, scale, aniso, (outcome))
#else
#define AMPED_SAMPLER_OBSERVE(outcome) ((void)0)
#define AMPED_SAMPLER_ACTUAL(v, f) ((void)0)
#endif

static VkSampler sampler(const Stage *t, unsigned scale, int add, int force_point)
{
    static int point = -1;
    VkSamplerCreateInfo sc;
    VkSampler st;
    uint32_t u = t->addr_u & 0xF, v = t->addr_v & 0xF;
    int mn, mg, mip, i, aniso;
    uint64_t key;

    const int pack_mips = add < 0;
    if (pack_mips)
        add = -add;
    if (point < 0)
        point = recomp_env(RENV_VK_POINT) != NULL;
    mn = !point && !force_point && nv2a_tex_filter_linear(t->filter, 0);
    mg = !point && !force_point && nv2a_tex_filter_linear(t->filter, 1);
    mip = !force_point && t->levels > 1 ? nv2a_tex_filter_mip(t->filter) : 0;
    /* A scaled 2D texture has the levels down to the title's size, blended
     * between (as Metal). */
    if (scale)
        mip = 2;
    /* BO-245: an upscaled texture has 'add' levels above the title's; one
     * the title gave one level is blended down to its own size. */
    if (add && !mip && (!pack_mips || t->levels == 1))
        mip = 2;
    /* Anisotropy only on a mipmapped sampler with a linear minification
     * filter, as asked (RECOMP_GFX_ANISO), within the device's limit. */
    {
        const struct nvk_core *core = nvk_core_get();
        aniso = (mip && mn && !scale && !(pack_mips && t->levels == 1) && core && core->max_aniso > 1.0f)
            ? nv2a_host_aniso() : 1;
        if (aniso > 1 && (float)aniso > core->max_aniso)
            aniso = (int)core->max_aniso;
    }
    key = u | v << 4 | (uint64_t)mn << 8 | (uint64_t)mg << 9 | (uint64_t)mip << 10;
    if (mip)
        key |= (uint64_t)t->lod_min << 25 | (uint64_t)t->lod_max << 29;
    key |= (uint64_t)aniso << 33;       /* the level is part of the sampler */
    key |= (uint64_t)scale << 40;
    key |= (uint64_t)add << 44 | (uint64_t)pack_mips << 48;
    /* An enlarged single-level texture clamps to its disc mip. A mip chain
     * with the same guest filter settings can sample farther down. */
    key |= (uint64_t)(add && t->levels == 1) << 49;
    /* Store indices, never handles. Replacements can only cause a miss. */
    static unsigned char hint[256];
    unsigned slot = 0;
    if (s_preview.sampler) {
        slot = (unsigned)((key * UINT64_C(11400714819323198485)) >> 56);
        i = hint[slot];
        if (i < s_smp_n && s_smp[i].key == key) {
            AMPED_SAMPLER_OBSERVE(0);
            AMPED_SAMPLER_ACTUAL(aniso, 0);
            return s_smp[i].s;
        }
    }
    for (i = 0; i < s_smp_n; i++)
        if (s_smp[i].key == key) {
            if (s_preview.sampler) hint[slot] = (unsigned char)i;
            AMPED_SAMPLER_OBSERVE(0);
            AMPED_SAMPLER_ACTUAL(amped_sampler_level_from_key(s_smp[i].key), 0);
            return s_smp[i].s;
        }
    memset(&sc, 0, sizeof sc);
    sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sc.anisotropyEnable = aniso > 1 ? VK_TRUE : VK_FALSE;
    sc.maxAnisotropy = aniso > 1 ? (float)aniso : 1.0f;
    sc.minFilter = mn ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sc.magFilter = mg ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sc.mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sc.addressModeU = address_mode(u);
    sc.addressModeV = address_mode(v);
    sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sc.minLod = scale ? 0.0f : mip ? (float)t->lod_min : 0.0f;
    /* Not mipmapped: level 0, with the min/mag choice kept (the Vulkan
     * spec's maxLod 0.25 for Metal's MipFilterNotMipmapped). */
    sc.maxLod = scale ? (float)(scale_levels(scale) - 1u) : mip ? (float)t->lod_max : 0.25f;
    if (add && (!pack_mips || mip)) {
        /* The title's clamps move down by the levels added, except a
         * minimum of 0, which keeps the new detail (as Metal). */
        sc.minLod = t->levels > 1 && t->lod_min ? (float)(t->lod_min + (uint32_t)add) : 0.0f;
        sc.maxLod = t->levels > 1 ? (float)(t->lod_max + (uint32_t)add) : (float)add;
    }
    if (vkCreateSampler(s_dev, &sc, NULL, &st) != VK_SUCCESS) {
        AMPED_SAMPLER_OBSERVE(2);
        AMPED_SAMPLER_ACTUAL(s_smp_n ? amped_sampler_level_from_key(s_smp[0].key) : 0, 1);
        return s_smp_n ? s_smp[0].s : VK_NULL_HANDLE;
    }
    if (s_smp_n < SMP_MAX) {
        i = s_smp_n++;
    } else {
        static unsigned next;
        i = (int)(next++ % SMP_MAX);
        /* A recorded draw may still use it. */
        if (!flush(1, FL_SAMPLER)) {
            /* Drawing has stopped: the old one stays, the new one is unused. */
            vkDestroySampler(s_dev, st, NULL);
            AMPED_SAMPLER_OBSERVE(2);
            AMPED_SAMPLER_ACTUAL(amped_sampler_level_from_key(s_smp[i].key), 1);
            return s_smp[i].s;
        }
        vkDestroySampler(s_dev, s_smp[i].s, NULL);
    }
    if (s_preview.sampler) hint[slot] = (unsigned char)i;
    s_smp[i].key = key;
    s_smp[i].s = st;
    AMPED_SAMPLER_OBSERVE(1);
    AMPED_SAMPLER_ACTUAL(aniso, 0);
    return st;
}

/* ---- render-to-texture: Metal's rt_texture ----------------------------------
 *
 * A stage whose texture is a surface drawn here samples the render target
 * itself; 16-bit (R5G6B5) ones through a view whose alpha reads 1 (xemu's
 * check_surface_to_texture_compatiblity, hw/xbox/nv2a/pgraph/vk/texture.c).
 * The target being drawn into is sampled through a copy (s_self). The image
 * goes to SHADER_READ_ONLY, which ends an open pass when it is not there. */
static struct nvk_image s_self;       /* the copy */
static uint32_t         s_self_w, s_self_h, s_self_offset;

static VkImageView rt_opaque(RenderTarget *rt)
{
    if (!rt->opaque) {
        VkImageViewCreateInfo vi;
        memset(&vi, 0, sizeof vi);
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = rt->im.img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = rt->im.format;
        vi.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        vi.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        vi.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        vi.components.a = VK_COMPONENT_SWIZZLE_ONE;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(s_dev, &vi, NULL, &rt->opaque) != VK_SUCCESS)
            rt->opaque = VK_NULL_HANDLE;
    }
    return rt->opaque;
}

/* rt's image readable by the fragment shader: outside any pass. */
static void rt_to_sampled(struct nvk_image *im)
{
    if (im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        return;
    end_encoder();
    ensure_cmd();
    nvk_image_to(s_cmd, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void amped_color_capture(RenderTarget *rt, const Stage *t, const RenderTarget *consumer);
static void amped_color_capture_draw(const RenderTarget *rt);

static RenderTarget *rt_texture(const Stage *t, RenderTarget *cur, VkImageView *view,
                                uint32_t *sw, uint32_t *sh)
{
    static int off = -1;
    RenderTarget *self = NULL;
    int i, r565;

    if (off < 0)
        off = recomp_env(RENV_VK_NO_RTT) != NULL;
    if (off || !t->offset || d3d8_format_dxt_block_bytes(t->color))
        return NULL;
    r565 = nv2a_tex_linear_twin(t->color) == 0x11;
    if (!r565 && nv2a_tex_texel_bytes(nv2a_tex_linear_twin(t->color)) != 4)
        return NULL;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->im.img || ((rt->addr ^ t->offset) & 0x07FFFFFFu))
            continue;
        if (r565 && (rt->pitch / rt->w != 2u || rt->w != t->width || rt->h != t->height
                     || (t->color == 0x11 ? rt->swz || t->pitch != rt->pitch : !rt->swz)))
            continue;
        if (rt_drop_if_stale(rt, "bind"))
            continue;
        if (rt == cur) {
            if (!r565)
                self = rt;
            continue;
        }
        amped_color_capture(rt, t, cur);
        if (r565) {
            VkImageView ov = rt_opaque(rt);
            if (!ov)
                return NULL;
            *view = ov;
        } else {
            *view = rt->im.view;
        }
        rt_to_sampled(&rt->im);
        *sw = rt->w;
        *sh = rt->h;
        return rt;
    }
    if (!self)
        return NULL;
    if (!s_self.img || s_self_w != self->w || s_self_h != self->h
            || s_self.w != self->hw || s_self.h != self->hh || s_self.format != self->im.format) {
        if (s_self.img)
            garbage_push(&s_self, VK_NULL_HANDLE, NULL);
        if (!nvk_image_new(&s_self, self->im.format, self->hw, self->hh, 1,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT)) {
            memset(&s_self, 0, sizeof s_self);
            return NULL;
        }
        s_self_w = self->w;
        s_self_h = self->h;
    }
    {
        VkImageCopy ic;
        amped_color_capture(self, t, cur);
        end_encoder();
        ensure_cmd();
        nvk_image_to(s_cmd, &self->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd, &s_self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&ic, 0, sizeof ic);
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource = ic.srcSubresource;
        ic.extent.width = self->hw;
        ic.extent.height = self->hh;
        ic.extent.depth = 1;
        vkCmdCopyImage(s_cmd, self->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_self.img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        nvk_image_to(s_cmd, &s_self, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    s_self_offset = self->offset;
    s_self_copies++;
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "surface 0x%08X sampled while drawn into:"
                    " bound as a copy\n", self->offset);
    }
    *view = s_self.view;
    *sw = self->w;
    *sh = self->h;
    return self;
}

/* Experimental depth texture: never bind the depth attachment itself. The
 * copy is made after ending its pass, in command order after its writes. */
static VkImageView amped_shadow_snapshot(const Stage *t, uint32_t current_zeta)
{
    DepthTarget *src = NULL;
    VkImageFormatProperties props;
    VkFormatProperties fp;
    VkImageCopy copy;
    int i;
    if (!amped_shadow_enabled() || !t->valid || t->color != 0x2Eu || t->mode != 2)
        return VK_NULL_HANDLE;
    for (i = 0; i < DT_MAX; ++i) {
        DepthTarget *d = &s_dt[i];
        struct nvk_depth_snapshot_match m = {
            t->color, (uint32_t)t->mode, (uint32_t)t->valid, t->offset, t->width, t->height,
            d->zeta, current_zeta, d->im.img ? nv2a_pb_dma_resolve(d->zeta) : 0, d->w, d->h,
            d->amped_write_flip, s_presents + 1, d->amped_write_gen,
            d->im.img != VK_NULL_HANDLE, d->amped_readback, d->fresh
        };
        if (!nvk_depth_snapshot_matches(&m))
            continue;
        if (src) return VK_NULL_HANDLE; /* Ambiguous aliases are not proof. */
        src = d;
    }
    if (!src || src->im.format != VK_FORMAT_D32_SFLOAT_S8_UINT)
        return VK_NULL_HANDLE;
    if (!src->amped_snapshot.img) {
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        PFN_vkGetPhysicalDeviceImageFormatProperties get_props =
            (PFN_vkGetPhysicalDeviceImageFormatProperties)vkGetInstanceProcAddr(
                C->inst, "vkGetPhysicalDeviceImageFormatProperties");
        vkGetPhysicalDeviceFormatProperties(C->phys, src->im.format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
            !get_props || get_props(C->phys, src->im.format,
                VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &props) != VK_SUCCESS ||
            src->hw > props.maxExtent.width || src->hh > props.maxExtent.height ||
            !(props.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
            return VK_NULL_HANDLE;
        /* View exposes depth only; transitions cover both aspects because
         * separateDepthStencilLayouts is not enabled by the device. */
        if (!nvk_image_new(&src->amped_snapshot, src->im.format, src->hw, src->hh,
                           1, usage, VK_IMAGE_ASPECT_DEPTH_BIT))
            return VK_NULL_HANDLE;
        src->amped_snapshot.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    }
    if (src->amped_copy_gen != src->amped_write_gen) {
        end_encoder();
        ensure_cmd();
        nvk_image_to(s_cmd, &src->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd, &src->amped_snapshot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&copy, 0, sizeof copy);
        copy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        copy.srcSubresource.layerCount = 1;
        copy.dstSubresource = copy.srcSubresource;
        copy.extent.width = src->hw;
        copy.extent.height = src->hh;
        copy.extent.depth = 1;
        vkCmdCopyImage(s_cmd, src->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       src->amped_snapshot.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        nvk_image_to(s_cmd, &src->amped_snapshot, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        src->amped_copy_gen = src->amped_write_gen;
        if (amped_pair_trace())
            (fprintf)(stderr, "[AMPED_PAIR] backend=%llu guest=%u snapshot_copy tex=%08X zeta=%08X gen=%llu\n",
                      (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
                      t->offset, src->zeta, (unsigned long long)src->amped_copy_gen);
        {
            static unsigned said;
            if (said++ < 4)
                (fprintf)(stderr, "[AMPED_SHADOW] snapshot zeta=%08X tex=%08X size=%ux%u flip=%llu gen=%llu\n",
                          src->zeta, t->offset, src->hw, src->hh,
                          (unsigned long long)s_presents, (unsigned long long)src->amped_write_gen);
        }
    }
    if (amped_pair_trace()) {
        static uint64_t last_frame = UINT64_MAX;
        if (last_frame != s_presents) {
            last_frame = s_presents;
            (fprintf)(stderr, "[AMPED_PAIR] backend=%llu guest=%u snapshot_bind tex=%08X zeta=%08X gen=%llu\n",
                      (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
                      t->offset, src->zeta, (unsigned long long)src->amped_copy_gen);
        }
    }
    return src->amped_snapshot.view;
}

/* ---- cube maps (BO-8): Metal's cube_bind ---------------------------------------
 *
 * A CUBEMAP stage samples a samplerCube (d3d8_combiners_glsl.c). The six
 * faces sit face_stride apart (nv2a_tex_face_stride, xemu texture.c); a face
 * this backend drew -- Burnout 3 renders its car reflections into six 128x128
 * targets every frame -- is copied from that target on the GPU whenever it
 * was drawn since the last copy (xemu renders a surface into the texture
 * that reads it, pgraph/gl/surface.c pgraph_gl_render_surface_to_texture);
 * the other faces decode from guest memory, re-checked once per flip; a
 * change makes a new cube, so a frame in flight keeps the one it used. */
#define CUBE_MAX 8
typedef struct {
    uint32_t         offset, color, width, levels, side;   /* side: host face size */
    uint32_t         gen, used;
    uint64_t         hash;
    uint64_t         face_gen[6];
    struct nvk_image im;
} CubeEntry;
static CubeEntry        s_cube[CUBE_MAX];
static uint32_t         s_cube_clock;
static struct nvk_image s_black_cube;
static uint64_t         s_cube_copies, s_cube_uploads;

static VkImageView black_cube(void)
{
    if (!s_black_cube.img) {
        static const uint32_t px = 0xFF000000u;
        int f;
        if (!nvk_image_new_cube(&s_black_cube, RT_FORMAT, 1, 1,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return s_black.view;   /* a 2D view: invalid there, but never NULL */
        for (f = 0; f < 6; f++)
            upload_layer(&s_black_cube, (uint32_t)f, 0, 1, 1, &px,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, f == 5);
    }
    return s_black_cube.view;
}

static RenderTarget *cube_face_rt(uint32_t addr, uint32_t w)
{
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->im.img || ((rt->addr ^ addr) & 0x07FFFFFFu) || rt->w < w || rt->h < w)
            continue;
        if (rt_drop_if_stale(rt, "bind"))
            continue;
        return rt;
    }
    return NULL;
}

static VkImageView cube_bind(const Stage *t)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint32_t *pal = t->color == NV2A_TEX_P8 ? (const uint32_t *)(mem + t->palette) : NULL;
    RenderTarget *frt[6];
    uint32_t w = t->width, side = t->width, levels, stride, bytes, f, l;
    CubeEntry *e = NULL, *victim = &s_cube[0];
    int any = 0, all = 1, fresh = 0, ncopy = 0, i;

    if (!t->cube || !w || t->width != t->height || (uint64_t)w * w * 6u > TEX_MAX_TEXELS)
        return black_cube();
    stride = nv2a_tex_face_stride(t->color, w, w, t->pitch, t->fmt_levels);
    bytes = nv2a_tex_extent(t->color, w, w, t->pitch, t->levels);
    if (!bytes)
        return black_cube();
    for (f = 0; f < 6; f++) {
        frt[f] = cube_face_rt(t->offset + f * stride, w);
        if (frt[f]) {
            any = 1;
            side = w * frt[f]->hw / frt[f]->w;
        } else {
            all = 0;
        }
    }
    levels = any ? 1u : t->levels;
    for (i = 0; i < CUBE_MAX; i++) {
        CubeEntry *c = &s_cube[i];
        if (c->im.img && c->offset == t->offset && c->color == t->color
                && c->width == w && c->levels == levels) {
            e = c;
            break;
        }
        if (!c->im.img || (victim->im.img && c->used < victim->used))
            victim = c;
    }
    if (!e) {
        e = victim;
        if (e->im.img)
            garbage_push(&e->im, VK_NULL_HANDLE, NULL);
        memset(e, 0, sizeof *e);
        e->offset = t->offset;
        e->color = t->color;
        e->width = w;
        e->levels = levels;
        fresh = 1;
    }
    if (e->side != side || (e->im.img && e->im.format != (any ? RT_FMT : RT_FORMAT)))
        fresh = 1;
    if (!all && (fresh || e->gen != g->flips)) {
        uint64_t h = NV2A_TEX_HASH_SEED;
        for (f = 0; f < 6; f++)
            if (!frt[f])
                h = h * 31u + nv2a_tex_hash(mem + t->offset + f * stride, bytes,
                                            NV2A_TEX_HASH_SEED);
        if (pal)
            h ^= nv2a_tex_hash(mem + t->palette, t->pal_len * 4u, NV2A_TEX_HASH_SEED) * 31u;
        e->gen = g->flips;
        if (h != e->hash)
            fresh = 1;
        e->hash = h;
    }
    if (fresh) {
        size_t n = nv2a_tex_texels(w, w, levels);
        int uploaded = 0;
        if (e->im.img)
            garbage_push(&e->im, VK_NULL_HANDLE, NULL);
        memset(&e->im, 0, sizeof e->im);
        e->side = side;
        memset(e->face_gen, 0, sizeof e->face_gen);
        if (!nvk_image_new_cube(&e->im, any ? RT_FMT : RT_FORMAT, side, levels,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return black_cube();
        if (n > s_texels_cap) {
            uint32_t *p = (uint32_t *)realloc(s_texels, n * 4);
            if (!p)
                return black_cube();
            s_texels = p;
            s_texels_cap = n;
        }
        for (f = 0; f < 6; f++) {
            const uint32_t *src = s_texels;
            if (frt[f])
                continue;
            nv2a_tex_decode(mem + t->offset + f * stride, t->color, w, w, t->pitch,
                            levels, pal, pal ? t->pal_len : 0, s_texels);
            if (side != w) {    /* beside drawn faces at render.scale: upscaled */
                uint8_t *up = (uint8_t *)malloc((size_t)side * side * 4u);
                if (up) {
                    nv2a_upscale_nearest32((const uint8_t *)s_texels, w * 4u, w, w,
                                           side / w, up, side * 4u);
                    upload_layer(&e->im, f, 0, side, side, up,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
                    free(up);
                    uploaded = 1;
                }
                continue;
            }
            for (l = 0; l < levels; l++) {
                uint32_t lw = nv2a_tex_level_dim(w, l);
                upload_layer(&e->im, f, l, lw, lw, src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0);
                src += (size_t)lw * lw;
            }
            uploaded = 1;
        }
        if (uploaded && !any)
            nvk_image_to(s_up, &e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        else if (!uploaded) {
            /* All faces drawn: the copies below start from an undefined
             * image; a face never copied reads black (cleared). */
            VkClearColorValue z;
            VkImageSubresourceRange r;
            memset(&z, 0, sizeof z);
            z.float32[3] = 1.0f;
            memset(&r, 0, sizeof r);
            r.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            r.levelCount = VK_REMAINING_MIP_LEVELS;
            r.layerCount = VK_REMAINING_ARRAY_LAYERS;
            ensure_up();
            nvk_image_to(s_up, &e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdClearColorImage(s_up, e->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
            if (!any)
                nvk_image_to(s_up, &e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        s_cube_uploads++;
    }
    for (f = 0; f < 6; f++)
        if (frt[f] && frt[f]->gen != e->face_gen[f])
            ncopy++;
    if (ncopy) {
        end_encoder();
        ensure_cmd();
        nvk_image_to(s_cmd, &e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        for (f = 0; f < 6; f++) {
            VkImageCopy ic;
            if (!frt[f] || frt[f]->gen == e->face_gen[f])
                continue;
            nvk_image_to(s_cmd, &frt[f]->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            memset(&ic, 0, sizeof ic);
            ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ic.srcSubresource.layerCount = 1;
            ic.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ic.dstSubresource.baseArrayLayer = f;
            ic.dstSubresource.layerCount = 1;
            ic.extent.width = side;
            ic.extent.height = side;
            ic.extent.depth = 1;
            vkCmdCopyImage(s_cmd, frt[f]->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           e->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
            e->face_gen[f] = frt[f]->gen;
            s_cube_copies++;
        }
    }
    if (e->im.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        end_encoder();
        ensure_cmd();
        nvk_image_to(s_cmd, &e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    e->used = ++s_cube_clock;
    return e->im.view;
}

#include "nv2a_pine_volume.inc"
/* Snow UV scale can jump between neighbouring mesh patches. Use the actual
 * jittered raster transform, with clip W from interpolation, to put grain on
 * one continuous horizontal plane. The camera function already accepts both
 * surveyed snow shaders. Only unused z/w lanes travel to the fragment stage.
 * Key the inverse on the full transform, not on the draw order or address. */
static void snow_plane(const struct nv2a_pb_vsh *v, const struct nv2a_vp_consts *vc,
                       float scale[4][4], unsigned w, unsigned h)
{
    double m[16];
    if (!w || !h || !nvk_temporal_camera_clip(&v->c[96][0], v->c[58], v->c[59], vc->c, 1, m)) return;
    static double prior[16];
    static unsigned width, height;
    static float plane[4][2];
    if (w!=width || h!=height || memcmp(prior, m, sizeof m)) {
        /* Recover world.xz from (clip.x, clip.y, clip.w, 1). */
        const double eye[16]={m[0],m[1],m[3],0, m[4],m[5],m[7],0,
                              m[8],m[9],m[11],0, m[12],m[13],m[15],1};
        double inv[16];
        if (!nvk_temporal_inverse(eye,inv)) return;
        for (int i=0;i<2;++i) {
            const int j=i*2;
            const double frequency=1.0/8.0;
            /* Keep four complete 8 m grain tiles for the longer wind pattern. */
            plane[0][i]=(float)fmod(inv[12+j]*frequency,s_preview.drifts ? 4.0 : 1.0);
            plane[1][i]=(float)(inv[j]*frequency*2.0/w);
            plane[2][i]=(float)(inv[4+j]*frequency*2.0/h);
            plane[3][i]=(float)((inv[8+j]-inv[j]-inv[4+j])*frequency);
        }
        memcpy(prior,m,sizeof m);
        width=w; height=h;
    }
    for (unsigned i=0;i<4;++i) memcpy(&scale[i][2],plane[i],sizeof plane[i]);
}


/* ---- descriptor sets --------------------------------------------------------- */

static VkDescriptorSet texture_set(const VkImageView v[4], const VkSampler s[4])
{
    Frame *f = &s_fr[s_fi];
    VkDescriptorSetAllocateInfo ai;
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet w;
    VkDescriptorSet set = VK_NULL_HANDLE;
    unsigned slot = 0;
    int k;

    if (s_tset_memo_on < 0) {
        const char *flag = getenv("AMPED_TEXTURE_SET_CACHE");
        s_tset_memo_on = flag && !strcmp(flag, "1");
        flag = getenv("AMPED_TEXTURE_SET_CACHE_STATS");
        s_tset_memo_stats = flag && !strcmp(flag, "1");
    }
    if (s_tset_last && !memcmp(v, s_tset_views, sizeof s_tset_views)
            && !memcmp(s, s_tset_smp, sizeof s_tset_smp))
        return s_tset_last;
    if (s_tset_memo_on) {
        slot = nvk_texture_set_memo_slot(v, s);
        set = nvk_texture_set_memo_find(&s_tset_memo, slot, v, s);
        if (set) {
            static int reported;
            if (!reported) {
                (fprintf)(stderr, "[AMPED_TEXTURE_SET_CACHE] reused a nonconsecutive binding\n");
                reported = 1;
            }
            if (s_tset_memo_stats)
                ++s_tset_memo_hits;
            goto remember;
        }
    }
    for (;;) {
        if (f->dp_cur < f->ndps) {
            memset(&ai, 0, sizeof ai);
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = f->dps[f->dp_cur];
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &s_dsl[1];
            if (vkAllocateDescriptorSets(s_dev, &ai, &set) == VK_SUCCESS)
                break;
            f->dp_cur++;
            continue;
        }
        {
            VkDescriptorPoolSize ps;
            VkDescriptorPoolCreateInfo pi;
            VkDescriptorPool *n = (VkDescriptorPool *)realloc(f->dps, (f->ndps + 1) * sizeof *n);
            if (!n)
                return VK_NULL_HANDLE;
            f->dps = n;
            ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            ps.descriptorCount = 4096 * 4;
            memset(&pi, 0, sizeof pi);
            pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            pi.maxSets = 4096;
            pi.poolSizeCount = 1;
            pi.pPoolSizes = &ps;
            if (vkCreateDescriptorPool(s_dev, &pi, NULL, &f->dps[f->ndps]) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            f->ndps++;
        }
    }
    for (k = 0; k < 4; k++) {
        ii[k].sampler = s[k];
        ii[k].imageView = v[k];
        ii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    memset(&w, 0, sizeof w);
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 4;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = ii;
    vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
    if (s_tset_memo_on)
        nvk_texture_set_memo_store(&s_tset_memo, slot, set, v, s);
    if (s_tset_memo_stats)
        ++s_tset_memo_allocations;
remember:
    memcpy(s_tset_views, v, sizeof s_tset_views);
    memcpy(s_tset_smp, s, sizeof s_tset_smp);
    s_tset_last = set;
    return set;
}

/* One constant block into the uniform ring, unless it is the last placed. */
static int ubo_place(int which, const void *p, uint32_t n, VkDeviceSize *off)
{
    uint8_t *memo = which == 0 ? s_umemo.vs : which == 1 ? s_umemo.vp : s_umemo.ps;
    void *dst;

    if (s_umemo.valid[which] && !memcmp(memo, p, n)) {
        *off = s_umemo.off[which];
        return 1;
    }
    dst = ring_alloc(RING_UB, n, s_ubo_align, off);
    if (!dst)
        return 0;
    memcpy(dst, p, n);
    memcpy(memo, p, n);
    s_umemo.off[which] = *off;
    s_umemo.valid[which] = 1;
    return 1;
}

/* ---- draws ------------------------------------------------------------------- */

/* Metal's draw_scissor: the surface clip, clamped to rt, in host pixels
 * (xemu scissors every draw to it, pgraph/gl/draw.c). */
static int draw_scissor(const struct nv2a_pb_gpu *g, const RenderTarget *rt, VkRect2D *sr)
{
    uint32_t x0 = g->clip_x, y0 = g->clip_y;
    uint32_t x1 = g->clip_x + g->clip_w, y1 = g->clip_y + g->clip_h;

    if (x1 > rt->w) x1 = rt->w;
    if (y1 > rt->h) y1 = rt->h;
    if (x0 >= x1 || y0 >= y1)
        return 0;
    sr->offset.x = (int32_t)((uint64_t)x0 * rt->hw / rt->w);
    sr->offset.y = (int32_t)((uint64_t)y0 * rt->hh / rt->h);
    sr->extent.width = (uint32_t)((uint64_t)x1 * rt->hw / rt->w) - (uint32_t)sr->offset.x;
    sr->extent.height = (uint32_t)((uint64_t)y1 * rt->hh / rt->h) - (uint32_t)sr->offset.y;
    return 1;
}

/* ---- HDR (BO-110): the frame mapped for the display at the flip ------------
 *
 * The view's target holds the title's encoding past 1.0 where its light
 * stacked (the scene) and the HUD and menus at or below 1.0 (drawn after the
 * scene, x the HUD's white over paper white in the combiners). At the flip
 * one full-screen draw reads it and writes the window's slot, 10-bit, as the
 * display takes it: decoded (gamma 2.2 or sRGB), the shadows' power below
 * mid grey, the highlight gain and the hue-kept shoulder past paper white to
 * the peak (identity up to paper white, so the HUD passes as it is), x paper
 * white in nits, BT.709 to BT.2020, ST 2084. The presenter's AA, sharpening
 * and scale then work on 32-bit pixels and the scale writes the swapchain
 * as it is. */
static const char s_hf_vs_glsl[] =
    "#version 450\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
/* The maths is video/hdr_shaders.h's (BO-244), shared with the Metal
 * composite so both give the same nits: a = (the peak in paper whites,
 * paper white / 10,000 nits, the highlight gain, 1 = the sRGB curve),
 * b = (the shadows' power, the shoulder's softness, the black level /
 * 10,000 nits). */
static const char s_hf_fs_glsl[] = HDR_FLIP_GLSL;

#define HDR_SLOT_FORMAT VK_FORMAT_A2B10G10R10_UNORM_PACK32
static VkDescriptorSetLayout s_hf_dsl;
static VkPipelineLayout      s_hf_pl;
static VkPipeline            s_hf_pso;
static VkSampler             s_hf_smp;
static VkDescriptorPool      s_hf_pool[FRAMES_MAX];
static int                   s_hf_tried;

static VkShaderModule hf_module(enum nvk_stage stage, const char *src)
{
    VkShaderModuleCreateInfo mi;
    VkShaderModule m = VK_NULL_HANDLE;
    const uint32_t *w;
    size_t n;
    int compiled;
    char err[1024];
    if (!nvk_glsl_spirv(stage, src, &w, &n, &compiled, err, sizeof err)) {
        XR_ERROR(LOGP "HDR flip pass: GLSL compile failed: %s\n", err);
        return VK_NULL_HANDLE;
    }
    memset(&mi, 0, sizeof mi);
    mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    mi.codeSize = n * 4;
    mi.pCode = w;
    if (vkCreateShaderModule(s_dev, &mi, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

static int hf_init(void)
{
    VkDescriptorSetLayoutBinding lb;
    VkDescriptorSetLayoutCreateInfo li;
    VkPushConstantRange pcr;
    VkPipelineLayoutCreateInfo pli;
    VkSamplerCreateInfo si;
    VkShaderModule vs, fs;
    VkPipelineShaderStageCreateInfo ss[2];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo pr;
    VkGraphicsPipelineCreateInfo gp;
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkFormat cf = HDR_SLOT_FORMAT;
    int k;

    if (s_hf_tried)
        return s_hf_pso != VK_NULL_HANDLE;
    s_hf_tried = 1;
    memset(&lb, 0, sizeof lb);
    lb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    lb.descriptorCount = 1;
    lb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    memset(&li, 0, sizeof li);
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 1;
    li.pBindings = &lb;
    memset(&pcr, 0, sizeof pcr);
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.size = 32;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &s_hf_dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateDescriptorSetLayout(s_dev, &li, NULL, &s_hf_dsl) != VK_SUCCESS
            || vkCreatePipelineLayout(s_dev, &pli, NULL, &s_hf_pl) != VK_SUCCESS
            || vkCreateSampler(s_dev, &si, NULL, &s_hf_smp) != VK_SUCCESS)
        goto fail;
    for (k = 0; k < FRAMES_MAX; k++) {
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 };
        VkDescriptorPoolCreateInfo pi;
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pi.maxSets = 8;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        if (vkCreateDescriptorPool(s_dev, &pi, NULL, &s_hf_pool[k]) != VK_SUCCESS)
            goto fail;
    }
    vs = hf_module(NVK_STAGE_VERTEX, s_hf_vs_glsl);
    fs = hf_module(NVK_STAGE_FRAGMENT, s_hf_fs_glsl);
    if (vs && fs) {
        memset(ss, 0, sizeof ss);
        ss[0].sType = ss[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ss[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        ss[0].module = vs;
        ss[0].pName = ss[1].pName = "main";
        ss[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        ss[1].module = fs;
        memset(&vi, 0, sizeof vi);
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        memset(&ia, 0, sizeof ia);
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        memset(&vp, 0, sizeof vp);
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = vp.scissorCount = 1;
        memset(&rs, 0, sizeof rs);
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        memset(&ms, 0, sizeof ms);
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&cba, 0, sizeof cba);
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                           | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        memset(&cb, 0, sizeof cb);
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1;
        cb.pAttachments = &cba;
        memset(&dy, 0, sizeof dy);
        dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        memset(&pr, 0, sizeof pr);
        pr.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        pr.colorAttachmentCount = 1;
        pr.pColorAttachmentFormats = &cf;
        memset(&gp, 0, sizeof gp);
        gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gp.pNext = &pr;
        gp.stageCount = 2;
        gp.pStages = ss;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &dy;
        gp.layout = s_hf_pl;
        if (vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &gp, NULL, &s_hf_pso) != VK_SUCCESS)
            s_hf_pso = VK_NULL_HANDLE;
    }
    if (vs)
        vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs)
        vkDestroyShaderModule(s_dev, fs, NULL);
    if (!s_hf_pso)
        goto fail;
    return 1;
fail:
    XR_ERROR(LOGP "HDR flip pass unavailable: no HDR frame is shown\n");
    return 0;
}

/* rt (hcw x hch from its corner) mapped into the window's slot (see above),
 * on s_cmd; the slot is left in GENERAL, as the copy leaves it. 0: not done. */
static int hdr_flip_pass(RenderTarget *rt, struct nvk_image *slot, uint32_t hcw, uint32_t hch)
{
    VkDescriptorSetAllocateInfo ai;
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet wr;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkRenderingAttachmentInfo att;
    VkRenderingInfo ri;
    VkViewport vp;
    VkRect2D sc;
    float pk, pw, hw, sh, hl, sf, bl;
    int srgb;
    float pc[8];

    if (!hf_init() || !slot->view)
        return 0;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = s_hf_pool[s_fi];
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_hf_dsl;
    if (vkAllocateDescriptorSets(s_dev, &ai, &set) != VK_SUCCESS)
        return 0;
    memset(&ii, 0, sizeof ii);
    ii.sampler = s_hf_smp;
    ii.imageView = rt->im.view;
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = set;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    vkUpdateDescriptorSets(s_dev, 1, &wr, 0, NULL);
    nv2a_host_hdr_levels(&pk, &pw, &hw);
    nv2a_host_hdr_tone(&sh, &hl, &srgb);
    nv2a_host_hdr_shape(&sf, &bl);
    pc[0] = pk / pw;
    pc[1] = pw / 10000.0f;
    pc[2] = hl;
    pc[3] = srgb ? 1.0f : 0.0f;
    pc[4] = sh;
    pc[5] = sf;
    pc[6] = bl / 10000.0f;
    pc[7] = 0.0f;

    end_encoder();
    ensure_cmd();
    nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    /* GENERAL to GENERAL: after the last present that read it. */
    nvk_image_barrier(s_cmd, slot->img, VK_IMAGE_ASPECT_COLOR_BIT,
                      slot->layout == VK_IMAGE_LAYOUT_UNDEFINED
                      ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                      VK_IMAGE_LAYOUT_GENERAL);
    slot->layout = VK_IMAGE_LAYOUT_GENERAL;
    memset(&att, 0, sizeof att);
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = slot->view;
    att.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.extent.width = hcw;
    ri.renderArea.extent.height = hch;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;
    vkCmdBeginRendering(s_cmd, &ri);
    memset(&vp, 0, sizeof vp);
    vp.width = (float)hcw;
    vp.height = (float)hch;
    vp.maxDepth = 1.0f;
    memset(&sc, 0, sizeof sc);
    sc.extent.width = hcw;
    sc.extent.height = hch;
    vkCmdSetViewport(s_cmd, 0, 1, &vp);
    vkCmdSetScissor(s_cmd, 0, 1, &sc);
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_hf_pso);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_hf_pl, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(s_cmd, s_hf_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdDraw(s_cmd, 3, 1, 0, 0);
    vkCmdEndRendering(s_cmd);
    /* For the presenter's read on the queue after this submit. */
    nvk_image_barrier(s_cmd, slot->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                      VK_IMAGE_LAYOUT_GENERAL);
    s_dyn_valid = 0;
    s_tset_last = VK_NULL_HANDLE;
    s_hdr_maps++;
    return 1;
}

/* At a draw: its colour bound (x) and the factor on its colour (y), in the
 * title's encoding: scene draws keep light past 1.0; UI draws (the HUD,
 * menus, everything outside a view's 3D) are bound to 1.0, and those into
 * the target the last flip showed are scaled to the HUD's white over paper
 * white (a UI draw into another target is drawn into the frame later). */
static RenderTarget *s_hdr_prt[2];  /* the targets the last two flips showed (double buffering) */
static uint64_t      s_hdr_gain_draws;

/* RECOMP_DEBUG=hdr_gains=0: the title's per-texture gains are not applied;
 * =only:<hash>[+<hash>...] (BO-195): only those entries are. */
static uint64_t s_hg_only[16];
static int      s_hg_only_n;
static int hdr_gains_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_HDR_GAINS);
        on = !(e && (!strcmp(e, "0") || !strcmp(e, "off")));
        if (on && e && !strncmp(e, "only:", 5)) {
            e += 5;
            while (*e && s_hg_only_n < 16) {
                char *end;
                uint64_t v = strtoull(e, &end, 16);
                if (end == e)
                    break;
                s_hg_only[s_hg_only_n++] = v;
                e = *end ? end + 1 : end;
            }
            fprintf(stderr, LOGP "HDR gains: only %d of the title's entries\n", s_hg_only_n);
        }
    }
    return on;
}

/* BO-195, measuring one light class: RECOMP_DEBUG=hdr_gains_ab=n makes every
 * other block of n flips differ, so neighbouring flips of one run are about
 * the same moment with and without: with hdr_gains_probe those flips mark
 * one probe texture (its scene draws x4 in linear light: the one drawn in
 * the flip before with the fewest dumped marks so far), without it the gains are
 * off in them. s_hg_ab is the state of the frame being drawn (set at the
 * flip that starts it), s_hg_probe the probe it marks (-1 none); hdr_dump
 * writes both. Without hdr_gains_ab every probe is marked on every flip. */
static uint32_t s_hg_abn;
static int      s_hg_ab, s_hg_probe = -1;
static uint8_t  s_hg_seen[64];
static uint32_t s_hg_marks[64];

static float hdr_lodfade_span(void)
{
    static float span = -1.0f;
    if (span < 0.0f) {
        const char *e = recomp_env(RENV_HDR_LODFADE);
        span = e && *e ? (float)atof(e) : 2.0f;
        if (span < 0.0f || span > 8.0f)
            span = 2.0f;
    }
    return span;
}

static float hdr_gain_for(const struct nv2a_texrep_hdr_gain *e, int *mode)
{
    int p = nv2a_texrep_hdr_probes() ? nv2a_texrep_hdr_probe_index(e->hash) : -1, i;
    *mode = e->mode;
    if (p >= 0 && p < 64) {
        if (!s_hg_abn || (s_hg_ab && p == s_hg_probe)) {
            *mode = NV2A_HDR_GAIN_MUL;
            return 4.0f;
        }
        if (!s_hg_ab)
            s_hg_seen[p] = 1;
    }
    if (!hdr_gains_on() || (s_hg_abn && s_hg_ab && !nv2a_texrep_hdr_probes()))
        return 1.0f;
    if (s_hg_only_n) {
        for (i = 0; i < s_hg_only_n && s_hg_only[i] != e->hash; i++)
            ;
        if (i == s_hg_only_n)
            return 1.0f;
    }
    return e->gain > 0.0f ? e->gain : 1.0f;
}

/* At a flip: the state of the frame that starts (its draws see flips). */
static void hdr_gains_flip(uint32_t flip)
{
    static int read;
    int n = nv2a_texrep_hdr_probes(), i;
    if (!read) {
        const char *a = recomp_env(RENV_HDR_GAINS_AB);
        read = 1;
        s_hg_abn = a ? (uint32_t)strtoul(a, NULL, 0) : 0;
    }
    if (!s_hg_abn)
        return;
    s_hg_ab = (int)((flip / s_hg_abn) & 1u);
    s_hg_probe = -1;
    if (s_hg_ab && n) {
        for (i = 0; i < n && i < 64; i++)
            if (s_hg_seen[i] && (s_hg_probe < 0 || s_hg_marks[i] < s_hg_marks[s_hg_probe]))
                s_hg_probe = i;
        /* counted only on a frame hdr_dump writes (flip + 1 when shown),
         * so the dumped flips go round the probes in view */
        if (s_hg_probe >= 0 && nv2a_pb_dump_at_listed(flip + 1u))
            s_hg_marks[s_hg_probe]++;
    }
    if (!s_hg_ab)
        memset(s_hg_seen, 0, sizeof s_hg_seen);
}

/* RECOMP_DEBUG=hdr_texlog (as Metal): what the title draws with which blend,
 * by texrep_dump's hash of stage 0's texture, once per combination (id n);
 * every 1800 flips (BO-195) an [HDRTEXN] line per combination with its draws
 * and the number of flips it was drawn in so far. */
static int s_hdr_watch_hit;   /* hdr_watch: the watched texture drawn this frame (as Metal) */
static void hdr_texlog(const struct nv2a_pb_gpu *g)
{
    static int on = -1, nseen;
    static uint64_t watch, watch_from;
    static uint64_t seen[4096], last_sum;
    static uint32_t ndraw[4096], nflip[4096], lflip[4096];
    static FILE *out;
    const Stage *t = &s_stage[0];
    const uint8_t *mem;
    uint64_t h, k;
    int i;
    if (on < 0) {
        const char *e = recomp_env(RENV_HDR_TEXLOG);
        on = e != NULL;
        /* =<file>: appended there (a pre-build scene's log is deleted) */
        out = e && strchr(e, '/') ? fopen(e, "a") : NULL;
        if (!out)
            out = stderr;
        e = recomp_env(RENV_HDR_WATCH);
        watch = e ? strtoull(e, NULL, 16) : 0;
        /* hdr_watch=<hash>@<flip>: from that flip on */
        watch_from = e && strchr(e, '@') ? strtoull(strchr(e, '@') + 1, NULL, 10) : 0;
    }
    if ((!on && !watch) || !t->offset || !t->width || !t->valid)
        return;
    mem = (const uint8_t *)xbox_GetMemoryOffset();
    h = nv2a_texrep_hash(mem + t->offset, t->color, t->width, t->height, t->pitch);
    if (watch && h == watch && s_presents >= watch_from && g->blend_enable
            && (g->blend_dfactor == 0x1 || nv2a_pb_vsh_state()->atest_enable)
            && nv2a_pb_stream_tag() == HDR_TAG_SCENE)
        s_hdr_watch_hit = 1;
    if (!on || nseen >= 4096)
        return;
    k = h ^ ((uint64_t)(g->blend_enable ? g->blend_sfactor : 0xFFFF) << 32)
          ^ ((uint64_t)(g->blend_enable ? g->blend_dfactor : 0xFFFF) << 16)
          ^ nv2a_pb_stream_tag();
    if (s_presents / 1800u != last_sum / 1800u) {
        last_sum = s_presents;
        for (i = 0; i < nseen; i++)
            fprintf(out, "[HDRTEXN] id %d draws %u flips %u at %llu\n", i, ndraw[i],
                    nflip[i], (unsigned long long)s_presents);
        if (out != stderr)
            fflush(out);
    }
    for (i = 0; i < nseen; i++)
        if (seen[i] == k)
            break;
    if (i < nseen) {
        ndraw[i]++;
        if (lflip[i] != (uint32_t)s_presents + 1u) {
            lflip[i] = (uint32_t)s_presents + 1u;
            nflip[i]++;
        }
        return;
    }
    ndraw[nseen] = nflip[nseen] = 1;
    lflip[nseen] = (uint32_t)s_presents + 1u;
    {
        const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
        fprintf(out, "[HDRTEX] tex %016llx fmt 0x%02x %ux%u blend %d sf 0x%x df 0x%x tag %u flip %llu"
                " id %d atest %d func 0x%x ref %u\n", (unsigned long long)h, t->color, t->width,
                t->height, g->blend_enable, g->blend_sfactor, g->blend_dfactor,
                nv2a_pb_stream_tag(), (unsigned long long)s_presents, nseen,
                v->atest_enable, v->atest_func, v->atest_ref);
        /* BO-203: the other stages and the combiner words of the same draw. */
        for (i = 1; i < 4; i++) {
            const Stage *s = &s_stage[i];
            if (!s->mode || !s->offset || !s->width)
                continue;
            fprintf(out, "[HDRTEX]   id %d stage %d mode %d tex %016llx fmt 0x%02x %ux%u off 0x%08x"
                    " pitch %u levels %u\n", nseen, i, s->mode,
                    (unsigned long long)nv2a_texrep_hash(mem + s->offset, s->color, s->width,
                                                         s->height, s->pitch),
                    s->color, s->width, s->height, s->offset, s->pitch, s->levels);
        }
        fprintf(out, "[HDRTEX]   id %d stage 0 mode %d off 0x%08x pitch %u rc_ctl 0x%08x fcw0 0x%08x"
                " fcw1 0x%08x aicw %08x %08x aocw %08x %08x cicw %08x %08x cocw %08x %08x"
                " mask 0x%08x\n", nseen, t->mode, t->offset, t->pitch, v->rc_ctl, v->rc_fcw0,
                v->rc_fcw1, v->rc_aicw[0], v->rc_aicw[1], v->rc_aocw[0], v->rc_aocw[1],
                v->rc_cicw[0], v->rc_cicw[1], v->rc_cocw[0], v->rc_cocw[1], g->color_keep);
    }
    seen[nseen++] = k;
    if (out != stderr)
        fflush(out);
}
static void hdr_draw(const RenderTarget *rt, float hdr[4])
{
    int scene;
    hdr[0] = hdr[1] = hdr[2] = 1.0f;
    hdr[3] = 0.0f;
    if (!s_hdr)
        return;
    scene = nv2a_pb_stream_tag() == HDR_TAG_SCENE;
    s_hdr_draws[scene]++;
    if (scene) {
        hdr[0] = s_hdr_hi;
    } else if (rt && (rt == s_hdr_prt[0] || rt == s_hdr_prt[1])) {
        static float last_hw = -1.0f, last_pw, k = 1.0f;
        float pk, pw, hw;
        nv2a_host_hdr_levels(&pk, &pw, &hw);
        if (hw != last_hw || pw != last_pw) {
            last_hw = hw;
            last_pw = pw;
            k = powf(hw / pw, 1.0f / 2.2f);
        }
        hdr[1] = k;
    }
}

/* Hash raw float3 position bits by unique referenced vertex, independently
 * of index order and guest base address. Prefix-limited; not a mesh identity. */
static void amped_mesh_content(const struct nv2a_pb_draw *d, int depth, uint32_t ordinal)
{
    static int enabled = -1;
    uint8_t seen[8192] = {0};
    const VertexAttr *a = &d->attr[0];
    const uint8_t *region;
    uint64_t region_size, base, sum = 0, xors = 0;
    uint32_t i, n, unique = 0, finite = 0;
    float mn[3] = {0}, mx[3] = {0};
    if (enabled < 0) {
        const char *s = getenv("AMPED_MESH_CONTENT");
        enabled = s && !strcmp(s, "1");
    }
    if (!enabled) return;
    if (!d->idx || !a->size || a->type != NV2A_VTX_FLOAT || a->size < 3 || a->stride < 12)
        return;
    if (d->inline_data) {
        if (!d->inline_buf) return;
        region = (const uint8_t *)d->inline_buf;
        region_size = d->inline_bytes;
        base = a->offset;
    } else {
        uint64_t mapped = xbox_GetMappedSize();
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
        if (!a->offset) return;
        if (a->offset < mapped) {
            region = mem;
            region_size = mapped;
            base = a->offset;
        } else if (a->offset >= NV2A_RT_CONTIG_BASE &&
                   (uint64_t)a->offset < (uint64_t)NV2A_RT_CONTIG_BASE + NV2A_RT_CONTIG_SIZE) {
            region = mem + NV2A_RT_CONTIG_BASE;
            region_size = NV2A_RT_CONTIG_SIZE;
            base = a->offset - NV2A_RT_CONTIG_BASE;
        } else return;
    }
    n = d->idx_count < 4096u ? d->idx_count : 4096u;
    for (i = 0; i < n; ++i) {
        uint32_t index = d->idx[i], j;
        uint64_t at, h;
        float p[3];
        if (seen[index >> 3] & (1u << (index & 7))) continue;
        seen[index >> 3] |= (uint8_t)(1u << (index & 7));
        if (!nvk_mesh_position_offset(base, index, a->stride, region_size, &at)) {
            (fprintf)(stderr, "[AMPED_CONTENT] flip=%llu pass=%s ord=%u invalid_position_index=%u\n",
                      (unsigned long long)s_presents, depth ? "depth" : "color", ordinal, index);
            return;
        }
        h = nv2a_tex_hash(region + at, 12, NV2A_TEX_HASH_SEED);
        sum += h;
        xors ^= h;
        ++unique;
        memcpy(p, region + at, sizeof p);
        if (isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2])) {
            for (j = 0; j < 3; ++j) {
                if (!finite || p[j] < mn[j]) mn[j] = p[j];
                if (!finite || p[j] > mx[j]) mx[j] = p[j];
            }
            ++finite;
        }
    }
    (fprintf)(stderr, "[AMPED_CONTENT] flip=%llu pass=%s ord=%u indices=%u prefix=%u unique=%u finite=%u sum=%016llX xor=%016llX bbox=%.6g,%.6g,%.6g:%.6g,%.6g,%.6g\n",
              (unsigned long long)s_presents, depth ? "depth" : "color", ordinal,
              d->idx_count, n, unique, finite, (unsigned long long)sum,
              (unsigned long long)xors, mn[0], mn[1], mn[2], mx[0], mx[1], mx[2]);
}

/* One chosen flip only: stable ordinals for a depth-pass A/B, plus compact
 * signatures for correlating it with color draws. Logging and omission are
 * completely inactive without AMPED_MESH_TRACE_FRAME. */
static int amped_mesh_probe(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                            const struct nv2a_pb_gpu *g, const struct nv2a_pb_vsh *v)
{
    enum { CAP = 2048, HASH_INDICES = 4096 };
    static int parsed, enabled;
    static uint64_t frame;
    static uint32_t skip_first, skip_last, depth_ord, color_ord;
    uint32_t ordinal, length, hash = 0, n, k;
    uint16_t lo = 0xffffu, hi = 0;
    uint64_t ih = 0;
    int depth, skip;
    if (!parsed) {
        const char *s = getenv("AMPED_MESH_TRACE_FRAME"), *range;
        char *end;
        parsed = 1;
        if (s && *s >= '0' && *s <= '9') {
            errno = 0;
            frame = strtoull(s, &end, 10);
            enabled = !errno && !*end;
        }
        range = getenv("AMPED_DEPTH_SKIP_RANGE");
        if (range && !nvk_draw_probe_range(range, CAP, &skip_first, &skip_last))
            (fprintf)(stderr, "[AMPED_MESH] invalid depth skip range; omission disabled\n");
        if (s && !enabled)
            (fprintf)(stderr, "[AMPED_MESH] invalid trace frame; probe disabled\n");
    }
    if (!enabled || s_presents != frame) return 0;
    depth = rt == &s_depth_only_rt && v->zeta_offset == 0x00FD0600u;
    ordinal = depth ? ++depth_ord : ++color_ord;
    skip = nvk_draw_probe_selected(s_presents, frame, depth, ordinal,
                                   skip_first, skip_last);
    if (ordinal <= CAP) {
        n = d->idx_count < HASH_INDICES ? d->idx_count : HASH_INDICES;
        if (d->idx && n) {
            ih = nv2a_tex_hash((const uint8_t *)d->idx, n * sizeof(d->idx[0]), NV2A_TEX_HASH_SEED);
            for (k = 0; k < n; ++k) {
                if (d->idx[k] < lo) lo = d->idx[k];
                if (d->idx[k] > hi) hi = d->idx[k];
            }
        }
        if (d->program) hash = nv2a_vsh_program_hash(v, &length);
        (fprintf)(stderr, "[AMPED_MESH] flip=%llu pass=%s ord=%u skip=%d color=%08X zeta=%08X prim=%u indices=%u hash_n=%u ih=%016llX idx_min=%u idx_max=%u inline=%d vs=%08X start=%u",
                  (unsigned long long)s_presents, depth ? "depth" : "color", ordinal, skip,
                  g->color_offset, v->zeta_offset, d->prim, d->idx_count, n,
                  (unsigned long long)ih, lo, hi, d->inline_data, hash, v->start);
        for (k = 0; k < NV_VERTEX_ATTRS; ++k) {
            const VertexAttr *a = &d->attr[k];
            if (a->size)
                (fprintf)(stderr, " a%u=%08X/%u/%u/%u", k, a->offset, a->type, a->size, a->stride);
        }
        (fprintf)(stderr, "\n");
        amped_mesh_content(d, depth, ordinal);
    } else if (ordinal == CAP + 1) {
        (fprintf)(stderr, "[AMPED_MESH] flip=%llu pass=%s logging capped at %u draws\n",
                  (unsigned long long)s_presents, depth ? "depth" : "color", CAP);
    }
    return skip;
}

/* Opt-in one-frame layout-filtered submission survey, independent of the
 * general mesh trace's color cap. Logs attempted draws before later pipeline,
 * viewport, descriptor, or draw rejection; a match is not a visible pixel. */
static struct {
    int parsed, enabled;
    uint64_t frame;
    uint32_t color_ord, depth_ord, matches, printed;
} s_amped_skin_trace;

static void amped_skin_trace(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                             const struct nv2a_pb_gpu *g, const struct nv2a_pb_vsh *v)
{
    enum { CAP = 512, INDEX_CAP = 4096 };
    uint32_t ord, n, hash = 0, len;
    uint64_t ih = 0;
    VkRect2D scissor = {{0, 0}, {0, 0}};
    int depth, scissor_ok;
    const VertexAttr *a = d->attr;
    if (!s_amped_skin_trace.parsed) {
        const char *frame = getenv("AMPED_SKIN_TRACE_FRAME");
        char *end;
        s_amped_skin_trace.parsed = 1;
        if (frame && *frame >= '0' && *frame <= '9') {
            errno = 0;
            s_amped_skin_trace.frame = strtoull(frame, &end, 10);
            s_amped_skin_trace.enabled = !errno && !*end;
        }
        if (frame && !s_amped_skin_trace.enabled)
            (fprintf)(stderr, "[AMPED_SKIN] invalid frame; disabled\n");
    }
    if (!s_amped_skin_trace.enabled || s_presents != s_amped_skin_trace.frame) return;
    depth = rt == &s_depth_only_rt && v->zeta_offset == 0x00FD0600u;
    ord = depth ? ++s_amped_skin_trace.depth_ord : ++s_amped_skin_trace.color_ord;
    if (!nvk_draw_probe_skin_layout(a[0].type, a[0].size, a[0].stride,
                                    a[1].type, a[1].size, a[1].stride,
                                    a[2].type, a[2].size, a[2].stride)) return;
    ++s_amped_skin_trace.matches;
    if (s_amped_skin_trace.printed >= CAP) return;
    ++s_amped_skin_trace.printed;
    n = d->idx_count < INDEX_CAP ? d->idx_count : INDEX_CAP;
    if (d->idx && n) ih = nv2a_tex_hash((const uint8_t *)d->idx, n * sizeof(d->idx[0]), NV2A_TEX_HASH_SEED);
    if (d->program) hash = nv2a_vsh_program_hash(v, &len);
    scissor_ok = draw_scissor(g, rt, &scissor);
    (fprintf)(stderr, "[AMPED_SKIN] backend=%llu guest=%u pass=%s ord=%u color=%08X zeta=%08X prim=%u indices=%u hash_n=%u ih=%016llX vs=%08X a0=%08X/%u/%u/%u a1=%08X/%u/%u/%u a2=%08X/%u/%u/%u cull=%d face=%08X front=%08X depth=%d write=%d func=%08X stencil=%d keep=%08X alpha=%d alpha_func=%08X blend=%u clip=%u,%u,%u,%u scissor_ok=%d scissor=%d,%d,%u,%u host=%ux%u\n",
              (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips, depth ? "depth" : "color", ord,
              g->color_offset, v->zeta_offset, d->prim, d->idx_count, n, (unsigned long long)ih, hash,
              a[0].offset, a[0].type, a[0].size, a[0].stride,
              a[1].offset, a[1].type, a[1].size, a[1].stride,
              a[2].offset, a[2].type, a[2].size, a[2].stride,
              v->cull_enable, v->cull_face, v->front_face, v->depth_enable, v->depth_mask,
              v->depth_func, v->stencil_enable, g->color_keep, v->atest_enable, v->atest_func,
              g->blend_enable, g->clip_x, g->clip_y, g->clip_w, g->clip_h, scissor_ok,
              scissor.offset.x, scissor.offset.y, scissor.extent.width, scissor.extent.height,
              rt->hw, rt->hh);
}

/* Optional pre-acceptance survey of the same narrow layout as AMPED_SKIN.
 * In particular this runs before shader lookup and surface selection. It
 * records classification only; it does not change draw state or decisions. */
enum { ASR_ENTRY, ASR_INIT, ASR_NO_WRITES, ASR_EMPTY, ASR_VS,
       ASR_NO_SURFACE, ASR_ACCEPTED, ASR_COUNT };
static struct {
    int parsed, enabled, first, locked;
    uint64_t frame;
    uint32_t counts[ASR_COUNT], printed[ASR_COUNT];
} s_amped_skin_reject;

static void amped_skin_reject(const struct nv2a_pb_draw *d,
                              const struct nv2a_pb_gpu *g,
                              const struct nv2a_pb_vsh *v, unsigned reason)
{
    static const char *const names[ASR_COUNT] = {
        "entry", "init", "no_writes", "empty", "vs_cache", "no_surface", "accepted"
    };
    const VertexAttr *a = d->attr;
    if (!s_amped_skin_reject.parsed) {
        const char *frame = getenv("AMPED_SKIN_REJECT_FRAME");
        char *end;
        s_amped_skin_reject.parsed = 1;
        if (frame && !strcmp(frame, "first")) {
            s_amped_skin_reject.enabled = 1;
            s_amped_skin_reject.first = 1;
        } else if (frame && !strncmp(frame, "first:", 6) &&
                   frame[6] >= '0' && frame[6] <= '9') {
            errno = 0;
            s_amped_skin_reject.frame = strtoull(frame + 6, &end, 10);
            s_amped_skin_reject.enabled = !errno && !*end;
            s_amped_skin_reject.first = s_amped_skin_reject.enabled;
        } else if (frame && *frame >= '0' && *frame <= '9') {
            errno = 0;
            s_amped_skin_reject.frame = strtoull(frame, &end, 10);
            s_amped_skin_reject.enabled = !errno && !*end;
        }
        if (frame && !s_amped_skin_reject.enabled)
            (fprintf)(stderr, "[AMPED_SKIN_REJECT] invalid frame; disabled\n");
    }
    if (!s_amped_skin_reject.enabled || reason >= ASR_COUNT ||
        (s_amped_skin_reject.first && !s_amped_skin_reject.locked &&
         s_presents < s_amped_skin_reject.frame) ||
        ((!s_amped_skin_reject.first || s_amped_skin_reject.locked) &&
         s_presents != s_amped_skin_reject.frame) ||
        !nvk_draw_probe_skin_layout(a[0].type, a[0].size, a[0].stride,
                                    a[1].type, a[1].size, a[1].stride,
                                    a[2].type, a[2].size, a[2].stride)) return;
    if (s_amped_skin_reject.first && !s_amped_skin_reject.locked) {
        s_amped_skin_reject.frame = s_presents;
        s_amped_skin_reject.locked = 1;
        (fprintf)(stderr, "[AMPED_SKIN_REJECT] first matching frame=%llu guest=%u\n",
                  (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips);
    }
    if (s_presents != s_amped_skin_reject.frame) return;
    ++s_amped_skin_reject.counts[reason];
    /* Entry counts are summarized; bounded outcome details identify targets. */
    if (reason == ASR_ENTRY || s_amped_skin_reject.printed[reason] >= 16) return;
    ++s_amped_skin_reject.printed[reason];
    (fprintf)(stderr, "[AMPED_SKIN_REJECT] frame=%llu reason=%s color=%08X zeta=%08X keep=%08X depth=%d write=%d stencil=%d indices=%u program=%d a0=%08X/%u a1=%08X/%u a2=%08X/%u\n",
              (unsigned long long)s_presents, names[reason], g->color_offset,
              v->zeta_offset, g->color_keep, v->depth_enable, v->depth_mask,
              v->stencil_enable, d->idx_count, !!d->program,
              a[0].offset, a[0].stride, a[1].offset, a[1].stride,
              a[2].offset, a[2].stride);
}

/* Same-backend-frame, opt-in correlation of exact object-space float3 bits.
 * Shadow candidates are collected first; only later color draws can match.
 * Different LOD, CPU transforms, quantization or draw order can hide a match;
 * shared positions can cause unrelated matches. Not a mesh identity test. */
enum { AVM_DEPTH_CAP = 8192, AVM_DEPTH_SLOTS = 16384,
       AVM_DRAW_SLOTS = 1024, AVM_INDEX_CAP = 512, AVM_LOG_CAP = 64, AVM_DRAW_CAP = 4096 };
typedef struct { uint64_t hash; uint8_t xyz[12]; uint32_t generation; } AmpedVertexKey;
static struct {
    int parsed, enabled, first, locked;
    uint64_t frame;
    uint32_t depth_count, depth_draws, color_draws, early_color, matches, logged;
    uint32_t depth_eligible, color_eligible, depth_sampled, color_sampled;
    uint32_t color_no_vertices, color_overlap0, color_overlap1, color_overlap2;
    uint32_t bad_index, bad_address, nonfinite, depth_full, generation;
    AmpedVertexKey depth[AVM_DEPTH_SLOTS], draw[AVM_DRAW_SLOTS];
} s_amped_vertex_match;

static uint32_t amped_vertex_slot(AmpedVertexKey *table, uint32_t slots,
                                  uint32_t generation, uint64_t hash,
                                  const uint8_t *xyz, int *found)
{
    uint32_t slot = (uint32_t)hash & (slots - 1), start = slot;
    do {
        AmpedVertexKey *key = &table[slot];
        if (key->generation != generation) { *found = 0; return slot; }
        if (key->hash == hash && !memcmp(key->xyz, xyz, 12)) { *found = 1; return slot; }
        slot = (slot + 1) & (slots - 1);
    } while (slot != start);
    *found = 0; return slots;
}

static void amped_vertex_match(const struct nv2a_pb_draw *d,
                               const struct nv2a_pb_gpu *g, const struct nv2a_pb_vsh *v)
{
    const VertexAttr *a = &d->attr[0];
    const uint8_t *region;
    uint64_t region_size, base, first, last;
    uint8_t seen[8192];
    uint32_t i, n, unique = 0, overlap = 0, ord, shader = 0, shader_len;
    int depth, color;
    if (!s_amped_vertex_match.parsed) {
        const char *value = getenv("AMPED_VERTEX_MATCH_FRAME");
        const char *spec = value;
        s_amped_vertex_match.parsed = 1;
        if (spec && !strncmp(spec, "first:", 6)) {
            s_amped_vertex_match.first = 1;
            spec += 6;
        }
        if (spec && nvk_draw_probe_frames(spec, &first, &last) && first == last) {
            s_amped_vertex_match.frame = first;
            s_amped_vertex_match.enabled = 1;
        } else if (value) (fprintf)(stderr, "[AMPED_VERTEX_MATCH] invalid single backend frame or first:frame; disabled\n");
    }
    if (!s_amped_vertex_match.enabled ||
        (s_amped_vertex_match.first && !s_amped_vertex_match.locked && s_presents < s_amped_vertex_match.frame) ||
        ((!s_amped_vertex_match.first || s_amped_vertex_match.locked) && s_presents != s_amped_vertex_match.frame)) return;
    depth = g->color_offset == 0 && v->zeta_offset == 0x00FD0600u &&
            nvk_draw_probe_skin_layout(a[0].type, a[0].size, a[0].stride,
                                       a[1].type, a[1].size, a[1].stride,
                                       a[2].type, a[2].size, a[2].stride);
    color = g->color_offset != 0 && g->color_keep != 0xFFFFFFFFu;
    if (s_amped_vertex_match.first && !s_amped_vertex_match.locked) {
        if (!depth) return;
        s_amped_vertex_match.frame = s_presents;
        s_amped_vertex_match.locked = 1;
        (fprintf)(stderr, "[AMPED_VERTEX_MATCH] first shadow candidate backend=%llu guest=%u\n",
                  (unsigned long long)s_presents, g->flips);
    }
    if (!depth && !color) return;
    ord = depth ? ++s_amped_vertex_match.depth_draws : ++s_amped_vertex_match.color_draws;
    if (ord > AVM_DRAW_CAP) return;
    if (color && !s_amped_vertex_match.depth_count) { ++s_amped_vertex_match.early_color; return; }
    if (!d->idx || !a->size || a->type != NV2A_VTX_FLOAT || a->size < 3 || a->stride < 12) return;
    if (d->inline_data) {
        if (!d->inline_buf) return;
        region = (const uint8_t *)d->inline_buf; region_size = d->inline_bytes; base = a->offset;
    } else {
        uint64_t mapped = xbox_GetMappedSize();
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
        if (!a->offset) return;
        if (a->offset < mapped) { region = mem; region_size = mapped; base = a->offset; }
        else if (a->offset >= NV2A_RT_CONTIG_BASE &&
                 (uint64_t)a->offset < (uint64_t)NV2A_RT_CONTIG_BASE + NV2A_RT_CONTIG_SIZE) {
            region = mem + NV2A_RT_CONTIG_BASE; region_size = NV2A_RT_CONTIG_SIZE;
            base = a->offset - NV2A_RT_CONTIG_BASE;
        } else { ++s_amped_vertex_match.bad_address; return; }
    }
    if (depth) {
        ++s_amped_vertex_match.depth_eligible;
        if (d->idx_count > AVM_INDEX_CAP) ++s_amped_vertex_match.depth_sampled;
    } else {
        ++s_amped_vertex_match.color_eligible;
        if (d->idx_count > AVM_INDEX_CAP) ++s_amped_vertex_match.color_sampled;
    }
    memset(seen, 0, sizeof seen);
    ++s_amped_vertex_match.generation;
    n = d->idx_count < AVM_INDEX_CAP ? d->idx_count : AVM_INDEX_CAP;
    for (i = 0; i < n; ++i) {
        uint32_t index = d->idx[nvk_mesh_sample_slot(d->idx_count, AVM_INDEX_CAP, i)], slot;
        uint64_t at, hash;
        float p[3];
        int found;
        if (index >= 65536u) { ++s_amped_vertex_match.bad_index; continue; }
        if (seen[index >> 3] & (1u << (index & 7))) continue;
        seen[index >> 3] |= (uint8_t)(1u << (index & 7));
        if (!nvk_mesh_position_offset(base, index, a->stride, region_size, &at)) {
            ++s_amped_vertex_match.bad_address; continue;
        }
        memcpy(p, region + at, 12);
        if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) {
            ++s_amped_vertex_match.nonfinite; continue;
        }
        hash = nv2a_tex_hash(region + at, 12, NV2A_TEX_HASH_SEED);
        slot = amped_vertex_slot(s_amped_vertex_match.draw, AVM_DRAW_SLOTS,
                                 s_amped_vertex_match.generation, hash, region + at, &found);
        if (found || slot == AVM_DRAW_SLOTS) continue;
        s_amped_vertex_match.draw[slot].generation = s_amped_vertex_match.generation;
        s_amped_vertex_match.draw[slot].hash = hash;
        memcpy(s_amped_vertex_match.draw[slot].xyz, region + at, 12);
        ++unique;
        slot = amped_vertex_slot(s_amped_vertex_match.depth, AVM_DEPTH_SLOTS, 1, hash, region + at, &found);
        if (depth && !found) {
            if (s_amped_vertex_match.depth_count >= AVM_DEPTH_CAP || slot == AVM_DEPTH_SLOTS) {
                ++s_amped_vertex_match.depth_full; continue;
            }
            s_amped_vertex_match.depth[slot].generation = 1;
            s_amped_vertex_match.depth[slot].hash = hash;
            memcpy(s_amped_vertex_match.depth[slot].xyz, region + at, 12);
            ++s_amped_vertex_match.depth_count;
        } else if (color && found) ++overlap;
    }
    if (color && !unique) ++s_amped_vertex_match.color_no_vertices;
    else if (color && overlap == 0) ++s_amped_vertex_match.color_overlap0;
    else if (color && overlap == 1) ++s_amped_vertex_match.color_overlap1;
    else if (color && overlap == 2) ++s_amped_vertex_match.color_overlap2;
    if (color && overlap >= 3) {
        ++s_amped_vertex_match.matches;
        if (s_amped_vertex_match.logged++ >= AVM_LOG_CAP) return;
        if (d->program) shader = nv2a_vsh_program_hash(v, &shader_len);
        (fprintf)(stderr, "[AMPED_VERTEX_MATCH] backend=%llu guest=%u color_ord=%u rt=%08X zeta=%08X vs=%08X indices=%u sampled_slots=%u unique=%u overlap=%u depth_unique=%u a0=%08X/%u/%u/%u a1=%08X/%u/%u/%u a2=%08X/%u/%u/%u\n",
                  (unsigned long long)s_presents, g->flips, ord, g->color_offset, v->zeta_offset,
                  shader, d->idx_count, n, unique, overlap, s_amped_vertex_match.depth_count,
                  a[0].offset, a[0].type, a[0].size, a[0].stride,
                  a[1].offset, a[1].type, a[1].size, a[1].stride,
                  a[2].offset, a[2].type, a[2].size, a[2].stride);
    }
}

#if defined(AMPED_SHADER_ABLATE_V23)
#include "nv2a_vk_shader_ablate.h"
/* Strict diagnostic: one backend frame, known shader and main color target. */
static int amped_ui_shader_ablate(const struct nv2a_pb_draw *d, const RenderTarget *rt, const struct nv2a_pb_vsh *v)
{
    static int parsed, enabled; static uint64_t target_frame; static unsigned omitted;
    uint32_t hash=0,len=0;
    if(!parsed) { const char *flag=getenv("AMPED_UI_SHADER_ABLATE"),*frame=getenv("AMPED_UI_SHADER_ABLATE_FRAME"); uint64_t last; parsed=1;
        if(flag && !strcmp(flag,"1") && frame && nvk_draw_probe_frames(frame,&target_frame,&last) && target_frame==last)enabled=1;
        else if(flag && !strcmp(flag,"1"))(fprintf)(stderr,"[AMPED_SHADER_ABLATE] invalid frame; disabled\n");
    }
    if(!enabled || s_presents!=target_frame || !d->program)return 0;
    hash=nv2a_vsh_program_hash(v,&len);
    if(!nvk_shader_ablate_match(enabled,s_presents,target_frame,hash,0x4673ef5fu,rt->offset,0x00748000u,rt->w,rt->h,d->program,s_occ_q!=NULL,omitted))return 0;
    ++omitted;
    (fprintf)(stderr,"[AMPED_SHADER_ABLATE] backend=%llu guest=%u ordinal=%u hash=%08X target=%08X (one-frame experimental omission)\n",
              (unsigned long long)s_presents,nv2a_pb_gpu_state()->flips,omitted,hash,rt->offset);
    return 1;
}
#endif

#if defined(AMPED_UI_SURVEY_V23)
#include "nv2a_vk_ui_survey.h"
static void amped_ui_survey(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                            const struct nv2a_pb_gpu *g, const struct nv2a_pb_vsh *v)
{
    static int parsed; static uint64_t wanted[2]={UINT64_MAX,UINT64_MAX}, last=UINT64_MAX;
    static uint32_t ordinal; unsigned i; uint32_t hash=0,len=0;
    if (!parsed) {
        const char *envs[2]={getenv("AMPED_UI_SURVEY_FRAME0"),getenv("AMPED_UI_SURVEY_FRAME1")};
        parsed=1;
        for(i=0;i<2;i++) if(envs[i] && *envs[i]) {uint64_t first,last_frame;
            if(nvk_draw_probe_frames(envs[i],&first,&last_frame) && first==last_frame) wanted[i]=first;
            else (fprintf)(stderr,"[AMPED_UI_SURVEY] invalid frame%u; disabled\n",i);
        }
    }
    if(!nvk_ui_survey_next(s_presents,wanted[0],wanted[1],rt==&s_depth_only_rt,&last,&ordinal))return;
    if(d->program)hash=nv2a_vsh_program_hash(v,&len);
    (fprintf)(stderr,"[AMPED_UI_SURVEY] backend=%llu guest=%u ord=%u rt=%08X rt_wh=%ux%u program=%d vs=%08X prim=%u indices=%u depth_test=%d depth_write=%d blend=%u alpha=%d tex=%08X tex_wh=%ux%u tex_fmt=%02X a0=%u/%u/%u\n",
        (unsigned long long)s_presents,nv2a_pb_gpu_state()->flips,ordinal,rt->offset,rt->w,rt->h,d->program,hash,d->prim,d->idx_count,
        v->depth_enable,v->depth_mask,g->blend_enable,v->atest_enable,s_stage[0].offset,s_stage[0].width,s_stage[0].height,s_stage[0].color,
        d->attr?d->attr[0].type:0,d->attr?d->attr[0].size:0,d->attr?d->attr[0].stride:0);
}
#endif

static int amped_draw_capture_select(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                                     const struct nv2a_pb_vsh *v);
static void amped_draw_capture_before(RenderTarget *rt, const struct nv2a_pb_draw *d,
                                      const struct nv2a_pb_vsh *v);
static void amped_draw_capture_after(RenderTarget *rt);

/* Optional CPU wall-time attribution. Each bucket includes all code between
 * its markers, not only the named API; early exits leave a partial sample. */
enum { ADP_PRECHECK, ADP_SHADER, ADP_SURFACE, ADP_PROBES, ADP_STAGES,
       ADP_DIAGNOSTICS, ADP_PS_CONST, ADP_STATE, ADP_HDR, ADP_INDEX, ADP_DEPTH_SHADER,
       ADP_TEXTURE, ADP_RINGS, ADP_GATHER, ADP_DESCRIPTOR, ADP_ENCODER,
       ADP_PIPELINE, ADP_RECORD, ADP_N };
static struct { uint64_t ns[ADP_N], entered, completed; } s_amped_draw_prof;
static int amped_draw_prof_on(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("AMPED_DRAW_CPU_PROFILE");
        enabled = e && *e && strcmp(e, "0");
    }
    return enabled;
}
static void amped_draw_prof_flip(void)
{
    static uint64_t last;
    static const char *names[ADP_N] = {"precheck", "shader", "surface", "probes", "stages", "diagnostics", "ps_const", "state", "hdr", "index", "depth_shader", "texture", "rings", "gather", "descriptor", "encoder", "pipeline", "record"};
    uint64_t t0, elapsed;
    unsigned i;
    if (!amped_draw_prof_on() || !s_presents || s_presents - last < 300) return;
    /* Crude timer-read calibration: same backend clock, no subtraction from
     * samples. Pair duration includes loop overhead and cannot model stalls. */
    t0 = now_ns();
    for (i = 0; i < 512; i++) (void)now_ns();
    elapsed = now_ns() - t0;
    (fprintf)(stderr, "[AMPED_DRAW_CPU_PROFILE] presents=%llu frames=%llu entered=%llu completed=%llu clock_ns_per_read=%.1f ms/frame",
              (unsigned long long)s_presents, (unsigned long long)(s_presents - last),
              (unsigned long long)s_amped_draw_prof.entered, (unsigned long long)s_amped_draw_prof.completed, (double)elapsed / 513.0);
    for (i = 0; i < ADP_N; i++)
        (fprintf)(stderr, " %s=%.3f", names[i], (double)s_amped_draw_prof.ns[i] / 1e6 / (s_presents-last));
    (fprintf)(stderr, "\n");
    memset(&s_amped_draw_prof, 0, sizeof s_amped_draw_prof);
    last = s_presents;
}

/* Startup-scoped, opt-in Vulkan-only candidate. The optional counters are
 * separate so they need not perturb the primary timing comparison. */
static int s_gather_fast = -1, s_gather_fast_stats;
static uint64_t s_gather_fast_hits, s_gather_fast_misses, s_gather_fast_last;
static unsigned s_gather_fast_reports;
static int amped_gather_fast_on(void)
{
    if (s_gather_fast < 0) {
        const char *v = getenv("AMPED_GATHER_FAST");
        s_gather_fast = v && !strcmp(v, "1");
        v = getenv("AMPED_GATHER_FAST_STATS");
        s_gather_fast_stats = s_gather_fast && v && !strcmp(v, "1");
    }
    return s_gather_fast;
}
static void amped_gather_fast_flip(void)
{
    if (!s_gather_fast_stats || s_gather_fast_reports >= 50 ||
        s_presents - s_gather_fast_last < 300) return;
    (fprintf)(stderr, "[AMPED_GATHER_FAST] presents=%llu-%llu hits=%llu misses=%llu\n",
        (unsigned long long)s_gather_fast_last, (unsigned long long)s_presents,
        (unsigned long long)s_gather_fast_hits, (unsigned long long)s_gather_fast_misses);
    s_gather_fast_hits = s_gather_fast_misses = 0;
    s_gather_fast_last = s_presents;
    ++s_gather_fast_reports;
}

#if defined(AMPED_FAST_GATHER_VERIFY)
/* Intrusive opt-in comparison; guest memory is read twice and can change. */
static void amped_fast_verify(const struct nv2a_pb_draw *d, const int *slot, int nf4,
                              uint32_t lo, uint32_t count, const float (*inl)[4],
                              const uint8_t *mem, const float *actual)
{
    static int armed, done; static unsigned poll, checks, mismatches;
    static float *scratch; static size_t capacity;
    const char *path; FILE *f; size_t bytes;
    if (done) return;
    if (!armed) {
        if ((++poll & 255u) != 0) return;
        path = getenv("AMPED_FAST_VERIFY_ARM_FILE");
        if (!path || !*path || !(f = fopen(path, "rb"))) return;
        fclose(f); armed = 1;
        (fprintf)(stderr, "[AMPED_FAST_VERIFY] armed\n");
    }
    if (!count || count > 65536u) return;
    bytes = (size_t)count * (size_t)nf4 * 4u * sizeof(float);
    if (bytes > capacity) {
        float *grown = (float *)realloc(scratch, bytes);
        if (!grown) { (fprintf)(stderr, "[AMPED_FAST_VERIFY] allocation failed\n"); done=1; return; }
        scratch=grown; capacity=bytes;
    }
    nv2a_vtx_gather(d, slot, nf4, lo, count, inl, mem, scratch);
    if (memcmp(actual, scratch, bytes) && ++mismatches <= 5u)
        (fprintf)(stderr, "[AMPED_FAST_VERIFY_MISMATCH] count=%u lo=%u\n", count, lo);
    if (++checks == 3000u) {
        (fprintf)(stderr, "[AMPED_FAST_VERIFY] checked=%u mismatches=%u\n", checks, mismatches);
        free(scratch); scratch=NULL; capacity=0; done=1;
    }
}
#endif

#if defined(AMPED_SNOW_GATHER_TEST)
static int s_snow_stats;
static uint64_t s_snow_hits, s_snow_tries, s_snow_last;
static unsigned s_snow_reports;
static void amped_snow_gather_flip(void)
{
    if (!s_snow_stats || s_snow_reports >= 100 || s_presents - s_snow_last < 300) return;
    (fprintf)(stderr, "[AMPED_GATHER_SNOW_STATS] presents=%llu-%llu hits=%llu tries=%llu\n",
              (unsigned long long)s_snow_last, (unsigned long long)s_presents,
              (unsigned long long)s_snow_hits, (unsigned long long)s_snow_tries);
    s_snow_hits = s_snow_tries = 0; s_snow_last = s_presents; ++s_snow_reports;
}
#if defined(AMPED_SNOW_GATHER_VERIFY)
/* Intrusive, armed diagnostic: compare real data against the generic path. */
static void amped_snow_verify(const struct nv2a_pb_draw *d, const int *slot, int nf4,
                              uint32_t lo, uint32_t count, const float (*inl)[4],
                              const uint8_t *mem, const float *actual)
{
    static int armed, done; static unsigned poll, counts[3], mismatches[3];
    static float *scratch; static size_t capacity;
    const char *path; FILE *f; size_t bytes; unsigned shape;
    if (done) return;
    if (!armed) {
        if ((++poll & 255u) != 0) return;
        path = getenv("AMPED_SNOW_VERIFY_ARM_FILE");
        if (!path || !*path || !(f = fopen(path, "rb"))) return;
        fclose(f); armed = 1;
        (fprintf)(stderr, "[AMPED_SNOW_VERIFY] armed\n");
    }
    shape = nf4 == 3 && slot[1] == 2 ? 0u : nf4 == 4 ? 1u : nf4 == 3 && slot[1] == 1 ? 2u : 3u;
    if (shape > 2 || counts[shape] >= 3000u || count > 65536u) return;
    bytes = (size_t)count * (size_t)nf4 * 4u * sizeof(float);
    if (bytes > capacity) {
        float *grown = (float *)realloc(scratch, bytes);
        if (!grown) { (fprintf)(stderr, "[AMPED_SNOW_VERIFY] allocation failed\n"); done=1; return; }
        scratch = grown; capacity = bytes;
    }
    if (bytes) {
        nv2a_vtx_gather(d, slot, nf4, lo, count, inl, mem, scratch);
        if (memcmp(actual, scratch, bytes)) {
            if (++mismatches[shape] <= 5u)
                (fprintf)(stderr, "[AMPED_SNOW_VERIFY_MISMATCH] shape=%u count=%u lo=%u\n", shape + 3u, count, lo);
        }
    }
    if (++counts[shape] == 3000u)
        (fprintf)(stderr, "[AMPED_SNOW_VERIFY] shape=%u checked=%u mismatches=%u\n", shape + 3u, counts[shape], mismatches[shape]);
    if (counts[0] == 3000u && counts[1] == 3000u && counts[2] == 3000u) { free(scratch); scratch=NULL; capacity=0; done=1; }
}
#endif
#endif

#if defined(AMPED_TEXTURE_SAMPLE_TEST)
/* Low-frequency, opt-in CPU wall-time samples; not GPU execution time. */
static struct { uint64_t calls[3], samples[3], ns[3], last; } s_texture_sample;
static int amped_texture_sample_on(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *p = getenv("AMPED_TEXTURE_SAMPLE");
        enabled = p && !strcmp(p, "1");
    }
    return enabled;
}
static uint64_t amped_texture_sample_start(unsigned kind)
{
    if (!amped_texture_sample_on() || (++s_texture_sample.calls[kind] & 127u)) return 0;
    ++s_texture_sample.samples[kind];
    return now_ns();
}
static void amped_texture_sample_end(unsigned kind, uint64_t start)
{
    if (start) s_texture_sample.ns[kind] += now_ns() - start;
}
static VkSampler amped_sample_sampler(const Stage *t, unsigned scale, int add, int point)
{
    uint64_t start = amped_texture_sample_start(0);
    VkSampler out = sampler(t, scale, add, point);
    amped_texture_sample_end(0, start); return out;
}
static RenderTarget *amped_sample_rtt(const Stage *t, RenderTarget *rt, VkImageView *view,
                                      uint32_t *w, uint32_t *h)
{
    uint64_t start = amped_texture_sample_start(1);
    RenderTarget *out = rt_texture(t, rt, view, w, h);
    amped_texture_sample_end(1, start); return out;
}
static VkImageView amped_sample_tex(const Stage *t)
{
    uint64_t start = amped_texture_sample_start(2);
    VkImageView out = tex_bind(t);
    amped_texture_sample_end(2, start); return out;
}
static void amped_texture_sample_flip(void)
{
    unsigned i; uint64_t frames;
    if (!amped_texture_sample_on() || !s_presents || s_presents - s_texture_sample.last < 300) return;
    frames = s_presents - s_texture_sample.last;
    (fprintf)(stderr, "[AMPED_TEXTURE_SAMPLE] presents=%llu frames=%llu",
              (unsigned long long)s_presents, (unsigned long long)frames);
    for (i = 0; i < 3; ++i)
        (fprintf)(stderr, " kind%u_calls=%llu samples=%llu ns=%llu", i,
                  (unsigned long long)s_texture_sample.calls[i],
                  (unsigned long long)s_texture_sample.samples[i],
                  (unsigned long long)s_texture_sample.ns[i]);
    (fprintf)(stderr, "\n");
    memset(s_texture_sample.calls, 0, sizeof s_texture_sample.calls);
    memset(s_texture_sample.samples, 0, sizeof s_texture_sample.samples);
    memset(s_texture_sample.ns, 0, sizeof s_texture_sample.ns);
    s_texture_sample.last = s_presents;
}
#define AMPED_TEX_SAMPLER amped_sample_sampler
#define AMPED_TEX_RTT amped_sample_rtt
#define AMPED_TEX_BIND amped_sample_tex
#else
#define AMPED_TEX_SAMPLER sampler
#define AMPED_TEX_RTT rt_texture
#define AMPED_TEX_BIND tex_bind
#endif

/* A separate render pass will load the stored attachments via begin_pass.
 * Cut before preparing the next draw so no descriptor or ring allocation
 * for that draw has to survive the submit. */
static int split_long_batch(RenderTarget *rt)
{
    static int mode = -1;
    static uint64_t last_split = UINT64_MAX;
    if (mode < 0) {
        const char *option = recomp_env(RENV_VK_DRAW_SPLIT);
        mode = 0;
        if (option && batch_draws())
            mode = !strcmp(option, "2") ? 2 : !strcmp(option, "1");
    }
    if (!mode || last_split == s_presents || !s_pass || s_enc_rt != rt
            || rt == &s_depth_only_rt || rt->w < 640 || s_occ_q || s_occ_slot >= 0
            || s_sn.draws < batch_draws())
        return 1;
    /* Mode 2 targets the long batch containing a deferred report. */
    if (mode == 2 ? (!s_report_defer || now_ns() - s_report_defer_t < 4000000ull)
                  : now_ns() - s_batch_t0 < 2500000ull)
        return 1;
    last_split = s_presents;
    return flush(0, FL_DRAW_SPLIT);
}

#include "amped_visual_data.h"




static const struct { uint32_t width, height; const unsigned char *bytes; size_t size; } rail_materials[] = {
    {64, 64, rail_texture_bare, sizeof rail_texture_bare},
    {64, 64, rail_texture_red, sizeof rail_texture_red},
    {128, 256, rail_texture_deck, sizeof rail_texture_deck},
    {128, 64, rail_texture_trim, sizeof rail_texture_trim},
};
/* The stage must refer to the exact top mip in the guest GPU window. */
static int rail_material_matches(const Stage *t, unsigned material)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);
    if (material == 0 || material > sizeof rail_materials / sizeof *rail_materials)
        return 0;
    unsigned slot = material - 1;
    size_t n = rail_materials[slot].size;
    if (!t->valid || !t->mode || t->mode == 4 || t->color != 0x0c || t->dims != 2 || t->cube
            || t->width != rail_materials[slot].width || t->height != rail_materials[slot].height
            || t->offset < 0x80000000u
            || (uint64_t)t->offset - 0x80000000u + n > xbox_ContiguousAllocatedBytes())
        return 0;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    return !memcmp(mem + t->offset, rail_materials[slot].bytes, n);
}

static const int rail_mesh_slots[] = {0, 1, 2};












/* Optional host geometry. Keep the original draw as the fallback. */
typedef struct {
    const char *id;
    const char *option;
    unsigned material;
    uint32_t shader, source_index_count, index_count;
    const void *original_vertices, *original_indices, *vertices, *indices;
    size_t original_vertex_bytes, vertex_bytes, index_bytes;
    struct nvk_buffer buffer;
    int tried;
    unsigned matches;
} RailMesh;

static RailMesh rail_meshes[] = {
    {.id="bdfe78d915fa", .option=NULL, .material=1,
     .shader=0x3c45d5f5u, .source_index_count=705, .index_count=936,
     .original_vertices=mesh_0_original_vertices, .original_indices=mesh_0_original_indices,
     .vertices=mesh_0_vertices, .indices=mesh_0_indices,
     .original_vertex_bytes=sizeof mesh_0_original_vertices,
     .vertex_bytes=sizeof mesh_0_vertices, .index_bytes=sizeof mesh_0_indices},
    {.id="be045b402851", .option="AMPED_TEST_RAIL_POSTS", .material=2,
     .shader=0x3c45d5f5u, .source_index_count=132, .index_count=288,
     .original_vertices=mesh_1_original_vertices, .original_indices=mesh_1_original_indices,
     .vertices=mesh_1_vertices, .indices=mesh_1_indices,
     .original_vertex_bytes=sizeof mesh_1_original_vertices,
     .vertex_bytes=sizeof mesh_1_vertices, .index_bytes=sizeof mesh_1_indices},
    {.id="092ae60dabc6", .option="AMPED_TEST_FUNBOX_MESH", .material=4,
     .shader=0x3c45d5f5u, .source_index_count=1074, .index_count=1632,
     .original_vertices=mesh_2_original_vertices, .original_indices=mesh_2_original_indices,
     .vertices=mesh_2_vertices, .indices=mesh_2_indices,
     .original_vertex_bytes=sizeof mesh_2_original_vertices,
     .vertex_bytes=sizeof mesh_2_vertices, .index_bytes=sizeof mesh_2_indices},
};
static _Alignas(16) float spray_scratch[256 * 12];
static _Alignas(16) float rail_mesh_scratch[2640];
static uint32_t rail_mesh_count_mask(uint32_t count)
{
    switch (count) {
    case 32: return 0x2u;
    case 88: return 0x1u;
    case 220: return 0x4u;
    default: return 0;
    }
}


static int rail_mesh_initialized;
static uint32_t rail_enabled_meshes;

static void rail_mesh_cleanup(int idle)
{
    for (unsigned i = 0; i < sizeof rail_meshes / sizeof *rail_meshes; ++i) {
        RailMesh *mesh = &rail_meshes[i];
        if (mesh->matches)
            (fprintf)(stderr, "[AMPED_RAIL_MESH] %s total draws=%u\n", mesh->id, mesh->matches);
        if (idle)
            nvk_buffer_free(&mesh->buffer);
        else
            memset(&mesh->buffer, 0, sizeof mesh->buffer);
        mesh->matches = 0;
        mesh->tried = 0;
    }
}

static uint32_t rail_mesh_candidates(uint32_t shader, const int *slots, uint32_t nf4,
                                     uint32_t count, uint32_t nidx, const uint32_t *indices)
{
    if (!rail_mesh_initialized) {
        const char *value = getenv("AMPED_TEST_RAIL_MESH");
        if (!value || !strcmp(value, "1")) {
            for (unsigned i = 0; i < sizeof rail_meshes / sizeof *rail_meshes; ++i) {
                const char *option = rail_meshes[i].option;
                value = option ? getenv(option) : NULL;
                if (!value || !strcmp(value, "1"))
                    rail_enabled_meshes |= 1u << i;
            }
        }
        rail_mesh_initialized = 1;
    }
    uint32_t pending = rail_mesh_count_mask(count) & rail_enabled_meshes;
    if (!pending || nf4 != 3 || memcmp(slots, rail_mesh_slots, sizeof rail_mesh_slots))
        return 0;
    uint32_t matched = 0;
    while (pending) {
        unsigned i = (unsigned)__builtin_ctz(pending);
        pending &= pending - 1;
        const RailMesh *mesh = &rail_meshes[i];
        if (shader == mesh->shader && nidx == mesh->source_index_count
                && !memcmp(indices, mesh->original_indices, (size_t)nidx * sizeof *indices))
            matched |= 1u << i;
    }
    return matched;
}

static int rail_mesh_upload(RailMesh *mesh)
{
    if (!mesh->tried) {
        mesh->tried = 1;
        if (nvk_buffer_new(&mesh->buffer, mesh->vertex_bytes + mesh->index_bytes,
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && mesh->buffer.map) {
            memcpy(mesh->buffer.map, mesh->vertices, mesh->vertex_bytes);
            memcpy((uint8_t *)mesh->buffer.map + mesh->vertex_bytes, mesh->indices, mesh->index_bytes);
            nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
        } else {
            nvk_buffer_free(&mesh->buffer);
            (fprintf)(stderr, "[AMPED_RAIL_MESH] Vulkan buffer unavailable, using original\n");
        }
    }
    if (mesh->buffer.buf && ++mesh->matches == 1)
        (fprintf)(stderr, "[AMPED_RAIL_MESH] matched %s at flip=%llu source=%u new=%u triangles\n",
                mesh->id, (unsigned long long)s_presents, mesh->source_index_count / 3, mesh->index_count / 3);
    return mesh->buffer.buf != VK_NULL_HANDLE;
}

static RailMesh *rail_mesh_for_vertices(uint32_t pending, const float *vertices)
{
    while (pending) {
        RailMesh *mesh = &rail_meshes[(unsigned)__builtin_ctz(pending)];
        pending &= pending - 1;
        if (memcmp(vertices, mesh->original_vertices, mesh->original_vertex_bytes))
            continue;
        for (unsigned stage = 0; stage < 4; ++stage)
            if (rail_material_matches(&s_stage[stage], mesh->material) && rail_mesh_upload(mesh))
                return mesh;
    }
    return NULL;
}

#if defined(AMPED_ULTRAWIDE_TRIAL_V23)
/* Keep the guest HUD in its original culling volume. After it has emitted
 * the native draw, add the extra border width to the projection of each
 * corner group. Use one anchor per draw so glyph and mesh shapes stay rigid. */
static float amped_ultrawide_corner_offset(const struct nv2a_pb_draw *d,
        const struct nv2a_pb_vsh *v, uint32_t first_vertex)
{
    const int position[] = {0};
    float p[4];
    nv2a_vtx_gather(d, position, 1, first_vertex, 1, v->inl,
                    (const uint8_t *)xbox_GetMemoryOffset(), p);
    if (d->program) {
        /* The 4673ef5f HUD program transforms v0 by c96..99 and then
         * applies the Xbox viewport epilogue (c58 and c59). */
        float clip[4] = {0};
        for (unsigned axis = 0; axis < 4; ++axis)
            for (unsigned component = 0; component < 4; ++component)
                clip[axis] += p[component] * v->c[96 + axis][component];
        if (!(clip[3] > 0.0f))
            return 0.0f;
        /* The animated trick value uses its own mesh scale and font
         * atlases. Its glyphs are emitted separately and cross the corner
         * boundary together. Anchor the flight from its projected baseline
         * rather than snapping each glyph at the corner cutoff. */
        const Stage *font = &s_stage[0];
        if (font->valid && font->height == 256
                && ((font->width == 256 && font->color == 0x0e)
                    || (font->width == 512 && font->color == 0x0f))
                && fabsf(v->c[96][0] - 1.75f) < 0.01f && v->c[99][3] > 0.0f) {
            const float inv_w = 1.0f / v->c[99][3];
            const float x = v->c[96][3] * v->c[58][0] * inv_w + v->c[59][0];
            const float y = v->c[97][3] * v->c[58][1] * inv_w + v->c[59][1];
            if (x < 320.0f) {
                /* Start after the left-going number has cleared the centre.
                 * Each glyph then uses the same vertical progress so the
                 * flight keeps its spacing as it reaches the score tray. */
                const float t = fminf(1.0f, fmaxf(0.0f, (260.0f - y) / 170.0f));
                return -0.5f * t * t * (3.0f - 2.0f * t);
            }
        }
        p[0] = clip[0] * v->c[58][0] / clip[3] + v->c[59][0];
        p[1] = clip[1] * v->c[58][1] / clip[3] + v->c[59][1];
    }
    if (!(p[1] >= 0.0f && p[1] < 192.0f))
        return 0.0f;
    if (p[0] >= 0.0f && p[0] < 224.0f)
        return -0.25f;
    if (p[0] > 416.0f && p[0] <= 640.0f)
        return 0.25f;
    return 0.0f;
}
#endif

static void vk_on_draw(const struct nv2a_pb_draw *d)
{
    RailMesh *rail = NULL;
    static uint32_t *idx;
    static uint32_t idx_cap;
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    enum nv2a_topology topo;
    RenderTarget *rt;
    VkPipeline pso;
    VkShaderModule vmod, fmod;
    struct nv2a_vp_consts vc;
    VkPsConsts pc;
    VkDeviceSize vb_off = 0, ib_off = 0, uo[3] = {0, 0, 0}, vbytes;
    uint32_t lo = 0xFFFF, hi = 0, count, nidx, i, k, nf4 = 0;
    uint32_t dyn_off[3];
    int slot[NV2A_VS_MAX_INPUTS];
    float *vf;
    void *ip;
    int cull = 0, cull_all = 0, tries;
    float zbias = 0.0f, zb_applied = 0.0f;
    int zb_split = 0;                 /* BO-253: offset on the front faces only */
    VkDeviceSize uo_plain = 0;        /* the vertex constants without the offset */
    uint64_t rhash = 0;               /* BO-204 debug */
    const Stage *rstage = NULL;
    const struct nv2a_texrep_hdr_gain *hgain = NULL;
    int solo = 0;                     /* BO-203: stage 0 is a stage0_only HDR picture */
    int draw_capture = 0;
    int occ_ff = 0;
    uint32_t trial_shader = 0;
    int powder_fade = 0, spray_strip = 0;
    int use_s = v->stencil_enable && ((g->format >> 4) & 0xF) == 2;
    int use_z = v->depth_enable || use_s;
    VkImageView sview[4];
    VkImageView shadow_view[4] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t shadow_mask = 0;
    VkImageView pine = VK_NULL_HANDLE;
    int powder = 0;
    VkSampler   ssmp[4];
#if defined(AMPED_SETTINGS_EXPERIMENT)
    int amped_sampler_levels[4] = {0}, amped_sampler_fallbacks[4] = {0};
#endif
    VkDescriptorSet tset;
    const AmpedDrawEnv *draw_env = amped_draw_env();
    AmpedOccDraw *occ_draw = amped_occ_draw_snapshot(d, g, v);
    int adp = amped_draw_prof_on();
    uint64_t adp_t = adp ? now_ns() : 0;
#define ADP_STAMP(which) do { if (adp) { uint64_t t_ = now_ns(); s_amped_draw_prof.ns[which] += t_ - adp_t; adp_t = t_; } } while (0)
    if (adp) s_amped_draw_prof.entered++;

    amped_skin_reject(d, g, v, ASR_ENTRY);
    amped_vertex_match(d, g, v);

    if ((draw_env->enabled ? draw_env->depth_source : getenv("AMPED_DEPTH_SOURCE_TRACE") != NULL) &&
        v->zeta_offset == 0x00FD0600u) {
        static unsigned samples;
        if (samples++ < 24)
            (fprintf)(stderr, "[AMPED_DEPTH_SOURCE] draw indices=%u depth=%d mask=%d stencil=%d format=%08X color=%08X keep=%08X flip=%llu\n",
                      d->idx_count, v->depth_enable, v->depth_mask, v->stencil_enable,
                      g->format, g->color_offset, g->color_keep, (unsigned long long)s_presents);
    }

    /* Diagnostic: skip one successive draw per 600-frame window, so captures
     * can identify which batches contribute to the otherwise static frame. */
    if ((draw_env->enabled ? draw_env->draw_isolate : getenv("AMPED_DRAW_ISOLATE") != NULL) &&
        s_presents >= 3000 && s_presents < 6000) {
        static uint64_t frame = UINT64_MAX;
        static unsigned ordinal;
        if (frame != s_presents) { frame = s_presents; ordinal = 0; }
        ordinal++;
        if (ordinal == 2u + (unsigned)((s_presents - 3000) / 600))
            return;
    }

    if (!init()) {
        amped_skin_reject(d, g, v, ASR_INIT);
        return;
    }
    if (g->color_keep == 0xFFFFFFFFu && !(v->depth_enable && v->depth_mask) && !use_s
            && !s_occ_q) {
        amped_skin_reject(d, g, v, ASR_NO_WRITES);
        return;
    }
    if (!d->idx_count) {
        amped_skin_reject(d, g, v, ASR_EMPTY);
        s_draws_skipped++;
        return;
    }
    ADP_STAMP(ADP_PRECHECK);
    if (d->program) {
        VsEntry *e = vs_cache();
        s_draws_prog++;
        if (!e) {
            amped_skin_reject(d, g, v, ASR_VS);
            s_draws_skipped++;
            return;
        }
        vmod = e->mod;
        trial_shader = e->hash;
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (e->inputs & (1u << i))
                slot[nf4++] = (int)i;
    } else {
        const char *occ_ff_env = draw_env->enabled ? NULL : getenv("AMPED_OCC_FF_TRANSFORM");
        vmod = s_vs_pass;
        /* The measured proxy is a 24-index, six-quad float3 box. Limit
         * this experiment to that layout inside an active visibility query. */
        if ((draw_env->enabled ? draw_env->occ_ff : (occ_ff_env && strcmp(occ_ff_env, "1") == 0)) &&
            (v->mode & 3u) == 0 && s_occ_q && !d->inline_data &&
            d->prim == 8 && d->idx_count == 24 && d->attr &&
            d->attr[0].type == NV2A_VTX_FLOAT && d->attr[0].size == 3 &&
            d->attr[0].stride == 12) {
            static int attempted;
            if (!attempted) {
                VkShaderModule mod;
                attempted = 1;
                /* Compile outside the cache mutex: compilation can wait on
                 * prewarming, which also needs that mutex. */
                mod = module_from_glsl(NVK_STAGE_VERTEX, s_vs_occ_ff_glsl, "vs_occ_ff");
                if (mod) {
                    pthread_mutex_lock(&s_pc_mu);
                    s_vs_occ_ff = mod;
                    pthread_mutex_unlock(&s_pc_mu);
                } else {
                    (fprintf)(stderr, "[AMPED_OCC_FF] shader initialization failed; using existing pass-through path\n");
                }
            }
            if (s_vs_occ_ff) {
                static int announced;
                vmod = s_vs_occ_ff;
                occ_ff = 1;
                if (!announced++)
                    (fprintf)(stderr, "[AMPED_OCC_FF] experimental indexed proxy transform enabled\n");
            }
        }
        for (k = 0; k < VTX_F4; k++)
            slot[nf4++] = s_vtx_attr[k];
    }
    ADP_STAMP(ADP_SHADER);
    rt = surface();
    if (!rt && depth_only_wanted(0, g->color_offset, g->color_keep, 0, use_z))
        rt = depth_only_surface();
    if (!rt) {
        amped_skin_reject(d, g, v, ASR_NO_SURFACE);
        s_draws_skipped++;
        return;
    }
    if (!split_long_batch(rt))
        return;
    amped_skin_reject(d, g, v, ASR_ACCEPTED);
    ADP_STAMP(ADP_SURFACE);
    if (occ_draw) occ_draw->accepted = 1; /* passed the early surface checks */
    amped_skin_trace(d, rt, g, v);
#if defined(AMPED_SHADER_ABLATE_V23)
    if (amped_ui_shader_ablate(d, rt, v)) return;
#endif
    if (amped_mesh_probe(d, rt, g, v))
        return;
    ADP_STAMP(ADP_PROBES);
    build_stages();
#if defined(AMPED_UI_SURVEY_V23)
    amped_ui_survey(d, rt, g, v);
#endif
    draw_capture = amped_draw_capture_select(d, rt, v);
    if (draw_capture)
        amped_draw_capture_before(rt, d, v);
    ADP_STAMP(ADP_STAGES);
    /* Sample once when the selected depth target is read by a later pass,
     * after the depth-only draws. This does not bind it as a texture. */
    if ((draw_env->enabled ? draw_env->depth_readback : getenv("AMPED_DEPTH_READBACK") != NULL) && s_stage[1].mode == 2 &&
        s_stage[1].color == 0x2Eu) {
        for (int j = 0; j < DT_MAX; ++j) {
            DepthTarget *z = &s_dt[j];
            if (z->im.img && amped_depth_probe_match(z->zeta) &&
                v->zeta_offset != z->zeta &&
                nv2a_pb_dma_resolve(z->zeta) == s_stage[1].offset &&
                z->w == s_stage[1].width && z->h == s_stage[1].height) {
                amped_depth_probe(z, 0, 0.0f, 0);
                break;
            }
        }
    }
    if ((draw_env->enabled ? draw_env->draw_trace : getenv("AMPED_DRAW_TRACE") != NULL) && s_presents == 3000)
        (fprintf)(stderr, "[AMPED_DRAW] frame=%llu prim=%u indices=%u program=%d tex=%08X size=%ux%u valid=%d blend=%u depth=%d alpha_test=%d\n",
                  (unsigned long long)s_presents, d->prim, d->idx_count,
                  d->program, s_stage[0].offset, s_stage[0].width,
                  s_stage[0].height, s_stage[0].valid, g->blend_enable,
                  v->depth_enable, v->atest_enable);
    {
        const char *frame = draw_env->enabled ? NULL : getenv("AMPED_DRAW_TRACE_FRAME");
        if (draw_env->enabled ? (draw_env->draw_trace_frame_set && s_presents == draw_env->draw_trace_frame)
                              : (frame && s_presents == strtoull(frame, NULL, 10))) {
            const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
            static int depth_sampled;
            if (!depth_sampled && s_stage[1].valid && s_stage[1].color == 0x2Eu) {
                const uint32_t *tex_regs = nv2a_pb_tex_regs();
                depth_sampled = 1;
                (fprintf)(stderr, "[AMPED_SCENE_DEPTH] stage1=%08X raw_texture=%08X raw_format=%08X size=%ux%u pitch=%u raw_zeta=%08X current=%p\n",
                          s_stage[1].offset, tex_regs[16], tex_regs[17],
                          s_stage[1].width, s_stage[1].height, s_stage[1].pitch, v->zeta_offset, (void *)s_enc_dt);
                for (int k = 0; k < DT_MAX; ++k) {
                    const DepthTarget *z = &s_dt[k];
                    if (z->im.img)
                        (fprintf)(stderr, "[AMPED_SCENE_DEPTH] slot=%d entry=%p zeta=%08X size=%ux%u host=%ux%u fresh=%d last_flip=%llu\n",
                                  k, (const void *)z, z->zeta, z->w, z->h, z->hw, z->hh,
                                  z->fresh, (unsigned long long)z->pass_flip);
                }
            }
            (fprintf)(stderr, "[AMPED_SCENE_DRAW] frame=%llu prim=%u indices=%u program=%d blend=%u depth=%d alpha=%d rc=%08X fcw=%08X,%08X\n",
                      (unsigned long long)s_presents, d->prim, d->idx_count, d->program,
                      g->blend_enable, v->depth_enable, v->atest_enable, v->rc_ctl, v->rc_fcw0, v->rc_fcw1);
            for (int k = 0; k < 4; ++k) {
                const Stage *s = &s_stage[k];
                if (s->valid && s->offset && s->width && s->height)
                    (fprintf)(stderr, "[AMPED_SCENE_TEX] stage=%d mode=%d hash=%016llX fmt=%02X offset=%08X size=%ux%u pitch=%u pal=%08X pal_len=%u\n",
                              k, s->mode, (unsigned long long)nv2a_texrep_hash(mem + s->offset, s->color,
                              s->width, s->height, s->pitch), s->color, s->offset, s->width, s->height,
                              s->pitch, s->palette, s->pal_len);
            }
        }
    }
    ADP_STAMP(ADP_DIAGNOSTICS);
    nv2a_ps_consts_fill(v, s_stage, &pc.b);
    ADP_STAMP(ADP_PS_CONST);
    /* Diagnostic comparison only: see whether alpha testing hides a batch. */
    if ((draw_env->enabled ? draw_env->no_alpha : getenv("AMPED_NO_ALPHA_EXPERIMENT") != NULL) && s_presents >= 1600)
        pc.b.alpha_test_enable = 0;
    float host_bias = nv2a_host_lod_bias();   /* RECOMP_GFX_LOD_BIAS; 0 by default */
    /* BO-171: a cut-out draw (alpha test) takes no negative host bias: a
     * finer level than the pixel's own makes its edge shimmer, and the
     * levels nv2a_texmip makes keep the leaves without it. */
    if (host_bias < 0.0f && (nv2a_texmip_mode() & NV2A_TEXMIP_BIAS)
            && nv2a_texmip_cut_ref(v->atest_enable, v->atest_func, v->atest_ref))
        host_bias = 0.0f;
    for (k = 0; k < 4; k++) {
        const Stage *t = &s_stage[k];
        float b = t->levels > 1 && nv2a_tex_filter_mip(t->filter)
                ? nv2a_tex_lod_bias(t->filter) + host_bias : 0.0f;
        pc.tex_bias[k] = b > 15.99f ? 15.99f : b < -16.0f ? -16.0f : b;
    }
    {   /* Bump-env registers: methods 0x1B28..0x1B3C of each stage block. */
        const uint32_t *tr = nv2a_pb_tex_regs();
        for (k = 0; k < 4; k++) {
            const uint32_t *r = &tr[(0x40u * k + 0x28u) / 4];
            memcpy(pc.bump_mat[k], r, 16);
            memcpy(&pc.bump_lum[k][0], &r[4], 4);
            memcpy(&pc.bump_lum[k][1], &r[5], 4);
            pc.bump_lum[k][2] = pc.bump_lum[k][3] = 0.0f;
        }
    }
    /* BO-110: the colour bound of the HDR combiners (unread by SDR ones). */
    ADP_STAMP(ADP_STATE);
    hdr_draw(rt, pc.hdr);
    ADP_STAMP(ADP_HDR);
    nv2a_idx_range(d->idx, d->idx_count, &lo, &hi);
    count = hi - lo + 1;
    if (d->idx_count * 3u > idx_cap) {
        uint32_t *grown = (uint32_t *)realloc(idx, (size_t)d->idx_count * 12u);
        if (!grown) {
            s_draws_skipped++;
            return;
        }
        idx = grown;
        idx_cap = d->idx_count * 3u;
    }
    nidx = nv2a_prim_to_list(d->prim, d->idx, d->idx_count, lo, idx, &topo);
    if (!nidx) {
        s_draws_skipped++;
        return;
    }
    if (v->cull_enable) {
        if (v->cull_face == 0x405)      cull = 1;   /* BACK */
        else if (v->cull_face == 0x404) cull = 2;   /* FRONT */
        else if (v->cull_face == 0x408) cull_all = 1;
    }
    if (cull_all && topo == NV2A_TOPO_TRIANGLES) {
        s_draws_culled++;
        return;
    }
    nv2a_vp_consts_fill(v, g->format, rt->w, rt->h, &vc);
    temporal_world_jitter(&vc, rt, rt->dt);
#if defined(AMPED_ULTRAWIDE_TRIAL_V23)
    if (rt->w == 640 && rt->h == 480 && !s_occ_q) {
        const int hud_program = trial_shader == 0x4673ef5fu;
        /* The score bar also has small pre-transformed helper draws using
         * the same 512-square atlas. Keep their mask with their panel. */
        const int score_mask = !d->program && nidx == 6 && !v->depth_enable
                && !g->blend_enable && s_stage[0].valid && s_stage[0].color == 0x0e
                && s_stage[0].width == 512 && s_stage[0].height == 512;
        if (hud_program || score_mask) {
            extern int amped_ultrawide_trial_hud(uint32_t flip);
            if (amped_ultrawide_trial_hud(g->flips + 1u)) {
                if (hud_program) {
                    vc.c[0] *= 0.75f;
                    vc.c[4] *= 0.75f;
                }
                vc.c[4] += amped_ultrawide_corner_offset(d, v, lo + idx[0]);
            }
        }
    }
#endif
    ADP_STAMP(ADP_INDEX);

    /* Depth: the zeta surface's buffer, attached to this target's passes
     * from now on (a new pass if the open one lacks it). */
    if (use_z) {
        DepthTarget *dt = depth_target(rt->w, rt->h);
        if (dt && rt->dt != dt) {
            rt->dt = dt;
            if (s_enc_rt == rt)
                end_encoder();
        }
    }
    /* Allocate/refresh before selecting the fragment program: its shadow
     * mask must describe exactly the depth snapshots bound below. */
    if (amped_shadow_enabled() && v->shadow_depth_func_set && v->rc_set && (v->rc_ctl & 0xFF)) {
        for (k = 0; k < 4; ++k) {
            shadow_view[k] = amped_shadow_snapshot(&s_stage[k], v->zeta_offset);
            if (shadow_view[k]) shadow_mask |= 1u << k;
        }
    }
    if (amped_shadow_enabled()) {
        static unsigned missing_func, missing_source;
        for (k = 0; k < 4; ++k) {
            const Stage *t = &s_stage[k];
            if (!t->valid || t->color != 0x2Eu || t->mode != 2) continue;
            if (!v->shadow_depth_func_set && missing_func++ < 4)
                (fprintf)(stderr, "[AMPED_SHADOW] stage=%u compare function not written flip=%llu\n",
                          k, (unsigned long long)s_presents);
            else if (v->shadow_depth_func_set && !(shadow_mask & (1u << k)) && missing_source++ < 4)
                (fprintf)(stderr, "[AMPED_SHADOW] stage=%u compare=%u no eligible snapshot tex=%08X size=%ux%u zeta=%08X rc_set=%d rc_ctl=%08X flip=%llu\n",
                          k, v->shadow_depth_func, t->offset, t->width, t->height,
                          v->zeta_offset, v->rc_set, v->rc_ctl, (unsigned long long)s_presents);
        }
    }
    if (amped_pair_trace() && s_stage[1].valid && s_stage[1].color == 0x2Eu &&
        s_stage[1].mode == 2) {
        static uint64_t last_frame = UINT64_MAX;
        if (last_frame != s_presents) {
            last_frame = s_presents;
            (fprintf)(stderr, "[AMPED_PAIR] backend=%llu guest=%u consumer tex=%08X current_zeta=%08X mask=%x compare_set=%d compare=%u\n",
                      (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
                      s_stage[1].offset, v->zeta_offset, shadow_mask,
                      v->shadow_depth_func_set, v->shadow_depth_func);
        }
    }
    powder = !s_occ_q && !shadow_mask && trial_shader == 0x1cd0b088u
        && rt->w == 640 && rt->h == 480 && board_powder(d, g, v);
    if (s_preview.pines && !s_hdr && !shadow_mask && !s_occ_q && !use_s &&
            !g->color_keep && rt->w == 640 && rt->h == 480 &&
            (trial_shader == 0x3e9fbdbfu || trial_shader == 0xe420c140u ||
             (s_preview.rime && trial_shader == 0x1134fc64u && amped_hd_pack_loaded() &&
              ((nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK) >> NV2A_WORLD_LIGHT_SHIFT) >= NV2A_WORLD_LIGHT_HIGH)))
        pine = foliage_bind(v, g->flips);
    const int filter_shadow = s_preview.shadow && shadow_mask == 2 && v->shadow_depth_func == 4 &&
        trial_shader == 0x960fd6ceu && s_stage[1].offset == 0x80FD0600u &&
        s_stage[1].width == 640 && s_stage[1].height == 480 && !s_hdr && !nv2a_texrep_hdr() &&
        address_mode(s_stage[1].addr_u & 15) == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE &&
        address_mode(s_stage[1].addr_v & 15) == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    const int snow = s_preview.snow && alpine_camera_shader(trial_shader) && !s_hdr && !s_occ_q &&
        !use_s && !g->color_keep && rt->w == 640 && rt->h == 480 && amped_hd_pack_loaded() &&
        ((nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK) >> NV2A_WORLD_LIGHT_SHIFT) >= NV2A_WORLD_LIGHT_HIGH;
    fmod = fs_select(v, shadow_mask, powder, pine != VK_NULL_HANDLE, filter_shadow, snow, 0);
    if ((pine || filter_shadow || snow) && fmod == s_fs_basic) {
        pine = VK_NULL_HANDLE;
        fmod = fs_select(v, shadow_mask, powder, 0, 0, 0, 0);
        static int failed;
        if (!failed++) (fprintf)(stderr, "[VISUAL] shader fallback\n");
    } else if (pine || filter_shadow || (powder && s_preview.powder && amped_hd_pack_loaded())) {
        static unsigned seen;
        unsigned bit = pine ? (trial_shader == 0x1134fc64u ? 16u :
                               trial_shader == 0x3e9fbdbfu ? 1u : 2u) : filter_shadow ? 4u : 8u;
        if (!(seen & bit)) {
            seen |= bit;
            (fprintf)(stderr, "[VISUAL] %s shader=%08x\n",
                pine ? "pine" : filter_shadow ? "contact" : "powder", trial_shader);
        }
    }
    if (powder && fmod == s_fs_basic) {
        powder = 0;
        fmod = fs_select(v, shadow_mask, 0, 0, 0, 0, 0);
    }
    if (shadow_mask && fmod == s_fs_basic) {
        static int said;
        if (!said++) (fprintf)(stderr, "[AMPED_SHADOW] shader unavailable; using normal texture path\n");
        shadow_mask = 0;
        fmod = fs_select(v, 0, 0, 0, 0, 0, 0);
    } else if (shadow_mask) {
        static unsigned said;
        if (said++ < 4)
            (fprintf)(stderr, "[AMPED_SHADOW] bound mask=%x compare=%u flip=%llu\n",
                      shadow_mask, v->shadow_depth_func, (unsigned long long)s_presents);
    }
    if (powder) {
        /* Board spray is authored in guest pixels. Use the actual scene viewport
         * height, including temporal downsampling, to convert to raster pixels. */
        unsigned divisor = temporal_world_divisor(rt, rt->dt);
        unsigned spray_step = s_drs.policy.target ? drs_step(rt, rt->dt) : 16;
        vc.c[11] = (float)(rt->hh / divisor * spray_step / 16) / (float)rt->h; /* spare fog_param.w */
        vc.c[6] = C->props.limits.pointSizeRange[1];
        vc.c[7] = amped_hd_pack_loaded() ? 1.0f : 0.0f; /* vp_off.w is otherwise zero. */
        static uint64_t last = UINT64_MAX;
        if (last == UINT64_MAX || (s_presents - last >= 300 && XR_DIAG_ON())) {
            last = s_presents;
            (fprintf)(stderr, "[BOARD_POWDER] particle2 key=0f431568487ba487 indices=%u host=%ux%u flip=%llu\n",
                      nidx, rt->hw, rt->hh, (unsigned long long)s_presents);
        }
    }
    ADP_STAMP(ADP_DEPTH_SHADER);
    s_signed_on = fmod != s_fs_basic;   /* fs_basic has no signed channels */
    /* Textures before the pass: a self copy or a layout change is outside
     * one. */
    {
        int textured = 0;
        s_draw_2d = 0;
        s_tu_draw_3d = 0;
        if (nv2a_texup_algo()) {
            /* BO-245: the world's draws (a vertex program, the depth test). */
            s_tu_draw_3d = d->program && v->depth_enable;
            s_tu_3d += (unsigned)s_tu_draw_3d;
        }
        if (nv2a_texscale_factor() || ui_scale_log() || nv2a_texup_algo()) {
            const struct nv2a_pb_present *pr = nv2a_pb_present_state();
            struct nv2a_texscale_draw td2 = { d->program, v->depth_enable,
                                              v->depth_enable && v->depth_mask,
                                              rt->w, rt->h, pr->w, pr->h };
            s_draw_2d = nv2a_texscale_draw_is_2d(&td2);
        }
        for (k = 0; k < 4; k++) {
            const Stage *t = &s_stage[k];
            uint32_t sw, sh;
            sview[k] = s_black.view;
            ssmp[k] = AMPED_TEX_SAMPLER(t, 0, 0, (shadow_mask & (1u << k)) != 0);
#if defined(AMPED_SETTINGS_EXPERIMENT)
            amped_sampler_levels[k] = s_amped_sampler_actual;
            amped_sampler_fallbacks[k] = s_amped_sampler_fallback;
#endif
            if (!t->mode || t->mode == 4)
                continue;
            textured = 1;
            if (shadow_mask & (1u << k)) {
                sview[k] = shadow_view[k];
                if (!nv2a_tex_size_from_format(t->color)) {
                    pc.b.tex_scale[k][0] = 1.0f / (float)t->width;
                    pc.b.tex_scale[k][1] = 1.0f / (float)t->height;
                }
            } else if (k == 1 && pine) {
                sview[k] = pine;
            } else if (t->mode == 3 && t->cube && fmod != s_fs_basic) {   /* samplerCube */
                sview[k] = cube_bind(t);
            } else if ((t->mode == 3 || !stage_signed(t))
                       && AMPED_TEX_RTT(t, rt, &sview[k], &sw, &sh) != NULL) {
                if (!nv2a_tex_size_from_format(t->color)) {
                    pc.b.tex_scale[k][0] = 1.0f / (float)sw;
                    pc.b.tex_scale[k][1] = 1.0f / (float)sh;
                }
                s_rtt_binds++;
            } else {
                sview[k] = AMPED_TEX_BIND(t);
                if (s_preview.rime && k == 0 && pine && s_bind_bough &&
                    (s_bind_tu < 0 || (s_bind_bough >= 3 && !s_bind_tu)) &&
                    ((nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK) >> NV2A_WORLD_LIGHT_SHIFT) >= NV2A_WORLD_LIGHT_HIGH) {
                    static unsigned noted;
                    unsigned program = trial_shader == 0x1134fc64u ? 2 : trial_shader == 0xe420c140u ? 1 : 0;
                    unsigned bit = 1u << (4*program + s_bind_bough - 1);
                    pc.b.tex_scale[0][2] = s_bind_bough == 1 ? 1.f / t->width :
                                          s_bind_bough == 4 ? -2.f :
                                          (s_preview.frost_fade && s_bind_bough == 3 ? -1.f : 0.f);
                    pc.b.tex_scale[0][3] = 1.f / t->height;
                    if (!(noted & bit)) {
                        noted |= bit;
                        (fprintf)(stderr, "[VISUAL] rime active shape=%d shader=%08x fade=%d\n",
                                  (int)s_bind_bough, trial_shader, s_preview.frost_fade);
                    }
                }
                /* The translucent board wake writes depth even where it has
                 * faded away. Lighting would shade the air and snow as solid
                 * wedges. Keep depth testing and the ground tracks intact. */
                if (k == 0 && trial_shader == 0xe566d7d5u && d->prim == 5 &&
                    v->depth_enable && v->depth_mask && g->blend_enable && v->atest_enable &&
                    !s_occ_q && !use_s && !g->color_keep && rt->w == 640 && rt->h == 480 &&
                    t->color == 6 && t->width == 128 && t->height == 128 && t->levels == 1 &&
                    !t->cube && t->dims == 2 && (nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK)) {
                    unsigned hint = s_tc_hint[tc_hint_key(t)];
                    const TexEntry *entry = hint ? &s_tc[hint - 1] : NULL;
                    if (entry && tc_match(entry, t) && entry->im.view == sview[k]) {
                        const int wake = entry->hash == UINT64_C(0x342f8ef1487aeff3); /* fadediag */
                        const int spray = entry->hash == UINT64_C(0xb562248d1f7aeff3); /* spray7 */
                        powder_fade = wake || spray || entry->hash == UINT64_C(0x1ee72d7f317aeff3); /* splash01 */
                        spray_strip = spray && s_preview.powder && amped_hd_pack_loaded() && !s_hdr && !shadow_mask;
                        /* Only the resolved texture identifies the wake. Keep the
                         * original module if the optional variant is unavailable. */
                        if (wake && s_preview.powder && !s_hdr && !shadow_mask &&
                            t->mode == 1 && fmod != s_fs_basic && g->blend_sfactor == 0x302 &&
                            g->blend_dfactor == 0x303 && amped_hd_pack_loaded()) {
                            VkShaderModule soft = fs_select(v, 0, 0, 0, 0, 0, 1);
                            if (soft != s_fs_basic) fmod = soft;
                        }
                    }
                }
                if (snow && k == 2 && s_bind_snow && s_bind_tu < 0 && t->levels > 1) {
                    static int noted;
                    if (!noted) {
                        (fprintf)(stderr, "[VISUAL] snow surface stage=2 shader=%08x\n", trial_shader);
                        if (s_preview.drifts)
                            (fprintf)(stderr, "[VISUAL] wind relief active\n");
                        noted = 1;
                    }
                    unsigned divisor=temporal_world_divisor(rt,rt->dt);
                    snow_plane(v,&vc,pc.b.tex_scale,rt->hw/divisor,rt->hh/divisor);
                }
                /* Reduce shimmer at oblique angles on the HD snow and pine
                 * cutouts. Respect point-filtered surfaces and the HUD. */
                if (s_preview.mips && s_bind_tu < 0 && t->levels > 1 && !s_occ_q && !use_s &&
                        rt->w == 640 && rt->h == 480 && !g->color_keep &&
                        nv2a_tex_filter_mip(t->filter) == 2 && nv2a_tex_filter_linear(t->filter, 0)) {
                    const int tree = k == 0 && t->color == 0x0E &&
                        (trial_shader == 0x3e9fbdbfu || trial_shader == 0xe420c140u);
                    if (tree || s_bind_snow) {
                        static unsigned seen;
                        unsigned bit = tree ? 1u : 2u;
                        if (!(seen & bit)) {
                            seen |= bit;
                            (fprintf)(stderr, "[VISUAL] %s mip transition shader=%08x stage=%d bias=%.3f\n",
                                      tree ? "pine" : "snow", trial_shader, k, pc.tex_bias[k]);
                        }
                        pc.tex_bias[k] = fminf(15.99f, pc.tex_bias[k] + (tree ? 0.25f : 0.125f));
                    }
                }
                if (s_bind_scale || s_bind_tu) {
                    ssmp[k] = AMPED_TEX_SAMPLER(t, s_bind_scale, s_bind_tu, 0);
#if defined(AMPED_SETTINGS_EXPERIMENT)
                    amped_sampler_levels[k] = s_amped_sampler_actual;
                    amped_sampler_fallbacks[k] = s_amped_sampler_fallback;
#endif
                }
                if (zbias == 0.0f)
                    zbias = s_bind_zbias;
                if (!rhash) {
                    rhash = s_bind_rhash;
                    rstage = t;
                }
                if (!hgain)
                    hgain = s_bind_hgain;
                if (k == 0)
                    solo = s_bind_solo;
            }
        }
        if (textured)
            s_draws_tex++;
        /* BO-203: an HDR picture that stands alone (the sun's disc): the
         * other stages read transparent black, whatever the title bound. */
        if (solo && s_clear.view && nv2a_texrep_hdr())
            for (k = 1; k < 4; k++) {
                const Stage *t = &s_stage[k];
                if (t->mode && t->mode != 4 && !(t->mode == 3 && t->cube))
                    sview[k] = s_clear.view;
            }
    }
    /* BO-110: a registered light texture's gain, on its scene draws. */
    if (hgain && s_hdr && pc.hdr[0] > 1.0f) {
        int mode;
        float gain = hdr_gain_for(hgain, &mode);
        if (gain != 1.0f) {
            float k = powf(gain, 1.0f / 2.2f);
            if (mode == NV2A_HDR_GAIN_HI)
                pc.hdr[2] = k;
            else
                pc.hdr[1] = k;
            /* BO-195 P3: a lift fades with the texture's mip (a cut never does; not for
             * measuring probes). The fade queries stage 0's LOD whichever stage supplied the
             * gain: fine while every entry is a stage-0 sprite, a trap for P1 entries. */
            if (gain > 1.0f && !nv2a_texrep_hdr_probes())
                pc.hdr[3] = hdr_lodfade_span();
            s_hdr_gain_draws++;
        }
    }
    if (s_hdr)
        hdr_texlog(g);
    /* BO-176: a registered decal's depth offset, added to the constant part
     * of the title's own polygon offset (vp_scale.w), as Metal. */
    struct nv2a_vp_consts vc_plain;
    memset(&vc_plain, 0, sizeof vc_plain);
    if (zbias != 0.0f && use_z && nv2a_texrep_zbias_on(g->flips)) {
        zb_applied = zbias / nv2a_zmax(g->format);
        /* BO-253: with culling off, the offset only on the face the title
         * treats as front: this draw with the back faces culled, a second
         * one without the offset with the front faces culled (as Metal). */
        zb_split = cull == 0 && nv2a_texrep_zbias_facing(g->flips);
        if (zb_split)
            vc_plain = vc;
        vc.c[3] += zb_applied;
    }
    /* BO-204 debug: zbias_probe pushes one texture's draws back a flip. */
    if (rhash && v->depth_enable)
        vc.c[3] += nv2a_texrep_zprobe(g->flips, rhash, rstage->color, rstage->width,
                                      rstage->height) / nv2a_zmax(g->format);

    /* Rings: an overflow flushes (ending the pass and resetting every
     * ring), so on a flush the placement starts over. */
    ADP_STAMP(ADP_TEXTURE);
    vbytes = (VkDeviceSize)count * nf4 * 16u;
    if (vbytes < 16)
        vbytes = 16;
    for (tries = 0; tries < 2; tries++) {
        uint64_t fl = s_flushes;
        vf = (float *)ring_alloc(RING_VB, vbytes, 16, &vb_off);
        ip = vf ? ring_alloc(RING_IB, (VkDeviceSize)nidx * 4u, 16, &ib_off) : NULL;
        if (vf && ip && (d->program || occ_ff) && !ubo_place(0, v->c, VS_C_BYTES, &uo[0]))
            ip = NULL;
        if (vf && ip && !ubo_place(1, &vc, VP_C_BYTES, &uo[1]))
            ip = NULL;
        if (vf && ip && !ubo_place(2, &pc, PS_C_BYTES, &uo[2]))
            ip = NULL;
        if (vf && ip && zb_split && !ubo_place(1, &vc_plain, VP_C_BYTES, &uo_plain))
            ip = NULL;
        if (fl == s_flushes)
            break;
    }
    if (!vf || !ip) {
        s_draws_skipped++;
        return;
    }
    if (!d->program && !occ_ff)
        uo[0] = s_umemo.valid[0] ? s_umemo.off[0] : 0;
#if defined(AMPED_PROJECTION_CORRELATE_V23)
    { extern volatile uint32_t g_xbox_flip_count;
      extern void amped_projection_draw_constants_v23(const float *, unsigned, uint32_t, uint64_t, uint32_t, uint32_t);
      amped_projection_draw_constants_v23(&v->c[0][0], NV2A_VS_MAX_CONSTANTS,
                                          g_xbox_flip_count, s_presents, d->program, rt->offset); }
#endif
    ADP_STAMP(ADP_RINGS);
    /* The Vulkan upload ring can be write-combined. Match from CPU memory. */
    uint32_t rail_candidate = d->program && topo == NV2A_TOPO_TRIANGLES && rt->w == 640
            && rt->h == 480 && g->color_keep == 0 && !use_s && !s_occ_q
            && s_occ_slot < 0 && !zb_split && !g->blend_enable
            ? rail_mesh_candidates(trial_shader, slot, nf4, count, nidx, idx) : 0;
    float *temporal_gather = d->program ? temporal_gather_target(rt,rt->dt,v,(size_t)vbytes,trial_shader) : NULL;
    const int gather_spray = spray_strip && !rail_candidate && !temporal_gather &&
        nf4 == 3 && slot[0] == 0 && slot[1] == 1 && slot[2] == 2 &&
        count <= 256 && nidx <= 768 && nidx % 6 == 0 && vbytes <= sizeof spray_scratch;
    float *gathered = gather_spray ? spray_scratch : rail_candidate ? rail_mesh_scratch : temporal_gather ? temporal_gather : vf;
    {
        uint64_t gt0 = amped_gather_trace_begin(), gt1;
        int fast_match = amped_gather_fast_on() &&
            amped_gather_fast(d, slot, (int)nf4, lo, count,
                              (const uint8_t *)xbox_GetMemoryOffset(), gathered);
        int used_fast = fast_match;
#if defined(AMPED_FAST_GATHER_VERIFY)
        if (fast_match)
            amped_fast_verify(d, slot, (int)nf4, lo, count, v->inl,
                              (const uint8_t *)xbox_GetMemoryOffset(), gathered);
#endif
#if defined(AMPED_SNOW_GATHER_TEST)
        {
            static int snow_on = -1, snow_test_control;
            if (snow_on < 0) {
                const char *e = getenv("AMPED_GATHER_SNOW");
                snow_on = e && !strcmp(e, "1");
                e = getenv("AMPED_SNOW_GATHER_TEST_CONTROL");
                snow_test_control = e && !strcmp(e, "1");
                e = getenv("AMPED_GATHER_SNOW_STATS");
                s_snow_stats = (snow_on || snow_test_control) && e && !strcmp(e, "1");
                if (snow_on) (fprintf)(stderr, "[AMPED_GATHER_SNOW] diagnostic enabled\n");
            }
            if (!used_fast && (snow_test_control ? nv2a_host_snow_gather_test() : snow_on)) {
                used_fast = amped_gather_snow(d, slot, (int)nf4, lo, count,
                                              (const uint8_t *)xbox_GetMemoryOffset(), gathered);
                if (!used_fast)
                    used_fast = amped_gather_snow4(d, slot, (int)nf4, lo, count,
                                                   (const uint8_t *)xbox_GetMemoryOffset(), gathered);
                if (!used_fast)
                    used_fast = amped_gather_snowuv(d, slot, (int)nf4, lo, count,
                                                    (const uint8_t *)xbox_GetMemoryOffset(), gathered);
#if defined(AMPED_SNOW_GATHER_VERIFY)
                if (used_fast)
                    amped_snow_verify(d, slot, (int)nf4, lo, count, v->inl,
                                      (const uint8_t *)xbox_GetMemoryOffset(), gathered);
#endif
                if (s_snow_stats && s_snow_reports < 100) { ++s_snow_tries; s_snow_hits += used_fast != 0; }
            }
        }
#endif
        if (s_gather_fast_stats && s_gather_fast_reports < 50) {
            if (fast_match) ++s_gather_fast_hits; else ++s_gather_fast_misses;
        }
        if (!used_fast)
            nv2a_vtx_gather(d, slot, nf4, lo, count, v->inl,
                            (const uint8_t *)xbox_GetMemoryOffset(), gathered);
        gt1 = amped_gather_trace_split(gt0);
        if (gather_spray) {
            amped_unfold_spray(gathered, count, idx, nidx);
            memcpy(vf, gathered, (size_t)vbytes);
        } else if (rail_candidate) {
            rail = rail_mesh_for_vertices(rail_candidate, gathered);
            if (!rail)
                memcpy(vf, gathered, (size_t)vbytes);
        } else if (temporal_gather) memcpy(vf,gathered,(size_t)vbytes);
        memcpy(ip, idx, (size_t)nidx * 4u);
        amped_gather_trace_end(gt0, gt1, d, slot, nf4, count, nidx);
    }
    ADP_STAMP(ADP_GATHER);
    tset = texture_set(sview, ssmp);
    if (!tset) {
        s_draws_skipped++;
        return;
    }

    ADP_STAMP(ADP_DESCRIPTOR);
    if (!s_pass || s_enc_rt != rt)
        begin_encoder(rt, 0, NULL);
    ADP_STAMP(ADP_ENCODER);
    pso = pipeline(vmod, fmod, nf4, topo);
    if (!pso) {
        s_draws_skipped++;
        return;
    }
    ADP_STAMP(ADP_PIPELINE);
    {
        /* The draw's dynamic state, and what of it differs from what this
         * command buffer already has (every pipeline here leaves the same
         * states dynamic, so they outlive a bind and a pass): a title draws
         * hundreds of batches in a row with the same depth, stencil, cull
         * and viewport state, and each vkCmdSet* is a call into the driver. */
        DynState n;
        int z = s_enc_dt && use_z && v->depth_enable;
        /* Diagnostic comparison only: expose draws that might be depth-occluded. */
        if ((draw_env->enabled ? draw_env->no_depth : getenv("AMPED_NO_DEPTH_EXPERIMENT") != NULL) && s_presents >= 1600)
            z = 0;
        int st = s_enc_dt && use_s;
        VkRect2D sr;
        if (!draw_scissor(g, rt, &sr)) {
            s_draws_skipped++;
            return;
        }
        unsigned world_step = s_drs.policy.target ? drs_step(rt, s_enc_dt) : 16;
        if (world_step < 16) {
            unsigned x1 = sr.offset.x + sr.extent.width, y1 = sr.offset.y + sr.extent.height;
            sr.offset.x = sr.offset.x * (int)world_step / 16;
            sr.offset.y = sr.offset.y * (int)world_step / 16;
            sr.extent.width = (x1 * world_step + 15) / 16 - sr.offset.x;
            sr.extent.height = (y1 * world_step + 15) / 16 - sr.offset.y;
        }
        unsigned temporal_divisor = temporal_world_divisor(rt, s_enc_dt);
        if (temporal_divisor > 1) {
            int32_t x1 = sr.offset.x + (int32_t)sr.extent.width;
            int32_t y1 = sr.offset.y + (int32_t)sr.extent.height;
            sr.offset.x /= (int32_t)temporal_divisor;
            sr.offset.y /= (int32_t)temporal_divisor;
            sr.extent.width = (uint32_t)((x1 + temporal_divisor - 1) / temporal_divisor - sr.offset.x);
            sr.extent.height = (uint32_t)((y1 + temporal_divisor - 1) / temporal_divisor - sr.offset.y);
        }
        memset(&n, 0, sizeof n);
        n.pso = pso;
        /* Depth and stencil only with an attachment and when enabled; the
         * compare and op codes are in VkCompareOp / VkStencilOp order. */
        n.ztest = z ? VK_TRUE : VK_FALSE;
        n.zwrite = z && v->depth_mask && !powder_fade ? VK_TRUE : VK_FALSE;
        n.zcmp = z ? (VkCompareOp)nv2a_cmp_from_gl(v->depth_func) : VK_COMPARE_OP_ALWAYS;
        n.stest = st ? VK_TRUE : VK_FALSE;
        n.sop[0] = (VkStencilOp)nv2a_stencil_op_from_gl(v->stencil_op[0]);
        n.sop[1] = (VkStencilOp)nv2a_stencil_op_from_gl(v->stencil_op[2]);
        n.sop[2] = (VkStencilOp)nv2a_stencil_op_from_gl(v->stencil_op[1]);
        n.scmp = (VkCompareOp)(v->stencil_func & 7u);
        n.srmask = v->stencil_rmask & 0xFFu;
        n.swmask = v->stencil_wmask & 0xFFu;
        n.sref = st ? (v->stencil_ref & 0xFFu) : 0u;
        /* BO-10 polygon offset, as Metal: the constant part in the vertex
         * stage (vp_scale.w); the slope part per host pixel, so times
         * render.scale (xemu PR #2240). */
        n.slope = (s_enc_dt && use_z && v->poly_offset)
                ? v->poly_factor * (float)nv2a_host_render_scale_x2() * 0.5f : 0.0f;
        /* A negative height: D3D's y-up clip space onto rows from the top,
         * as Metal's viewport. */
        n.vw = rt->hw / temporal_divisor;
        n.vh = rt->hh / temporal_divisor;
        n.slope /= temporal_divisor;
        if (world_step < 16) {
            n.vw = s_drs.width;
            n.vh = s_drs.height;
            n.slope *= world_step / 16.f;
        }
        n.sr = sr;
        n.front = v->front_face != 0x900 ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                         : VK_FRONT_FACE_CLOCKWISE;
        n.cull = zb_split ? VK_CULL_MODE_BACK_BIT
               : cull == 1 ? VK_CULL_MODE_BACK_BIT
               : cull == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
        (void)nv2a_blend_constant(g->blend_enable, g->blend_sfactor,
                                  g->blend_dfactor, g->blend_color, n.bf, &(int){0});
        if (s_enc_dt && use_z)
            s_draws_z++;
#define DYN(cond) (!s_dyn_valid || (cond))
        if (DYN(n.pso != s_dyn.pso))
            vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
        if (DYN(n.ztest != s_dyn.ztest))
            vkCmdSetDepthTestEnable(s_cmd, n.ztest);
        if (DYN(n.zwrite != s_dyn.zwrite))
            vkCmdSetDepthWriteEnable(s_cmd, n.zwrite);
        if (DYN(n.zcmp != s_dyn.zcmp))
            vkCmdSetDepthCompareOp(s_cmd, n.zcmp);
        if (DYN(n.stest != s_dyn.stest))
            vkCmdSetStencilTestEnable(s_cmd, n.stest);
        if (DYN(memcmp(n.sop, s_dyn.sop, sizeof n.sop) || n.scmp != s_dyn.scmp))
            vkCmdSetStencilOp(s_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.sop[0], n.sop[1],
                              n.sop[2], n.scmp);
        if (DYN(n.srmask != s_dyn.srmask))
            vkCmdSetStencilCompareMask(s_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.srmask);
        if (DYN(n.swmask != s_dyn.swmask))
            vkCmdSetStencilWriteMask(s_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.swmask);
        if (DYN(n.sref != s_dyn.sref))
            vkCmdSetStencilReference(s_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, n.sref);
        if (DYN(memcmp(&n.slope, &s_dyn.slope, sizeof n.slope))) {
            vkCmdSetDepthBiasEnable(s_cmd, n.slope != 0.0f ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthBias(s_cmd, 0.0f, 0.0f, n.slope);
        }
        if (DYN(n.vw != s_dyn.vw || n.vh != s_dyn.vh)) {
            VkViewport vp;
            vp.x = 0.0f;
            vp.y = (float)n.vh;
            vp.width = (float)n.vw;
            vp.height = -(float)n.vh;
            vp.minDepth = 0.0f;
            vp.maxDepth = 1.0f;
            vkCmdSetViewport(s_cmd, 0, 1, &vp);
        }
        if (DYN(memcmp(&n.sr, &s_dyn.sr, sizeof n.sr)))
            vkCmdSetScissor(s_cmd, 0, 1, &n.sr);
        if (DYN(n.front != s_dyn.front))
            vkCmdSetFrontFace(s_cmd, n.front);
        if (DYN(n.cull != s_dyn.cull))
            vkCmdSetCullMode(s_cmd, n.cull);
        if (DYN(memcmp(n.bf, s_dyn.bf, sizeof n.bf)))
            vkCmdSetBlendConstants(s_cmd, n.bf);
#undef DYN
        s_dyn = n;
        s_dyn_valid = 1;
    }
    dyn_off[0] = (uint32_t)uo[0];
    dyn_off[1] = (uint32_t)uo[1];
    dyn_off[2] = (uint32_t)uo[2];
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 0, 1,
                            &s_set0, 3, dyn_off);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 1, 1,
                            &tset, 0, NULL);
    if (rail) {
        VkDeviceSize first = 0;
        vkCmdBindVertexBuffers(s_cmd, 0, 1, &rail->buffer.buf, &first);
        vkCmdBindIndexBuffer(s_cmd, rail->buffer.buf, rail->vertex_bytes, VK_INDEX_TYPE_UINT32);
    } else {
        vkCmdBindVertexBuffers(s_cmd, 0, 1, &s_ring[RING_VB].buf, &vb_off);
        vkCmdBindIndexBuffer(s_cmd, s_ring[RING_IB].buf, ib_off, VK_INDEX_TYPE_UINT32);
    }
#if defined(AMPED_SETTINGS_EXPERIMENT)
    {
        static int enabled = -1;
        static amped_sampler_draw_counts counts;
        if (enabled < 0) {
            const char *e = getenv("AMPED_SETTINGS_DRAW_SAMPLER_TRACE");
            enabled = e && !strcmp(e, "1");
        }
        if (enabled) {
            int active[4];
            for (int j = 0; j < 4; ++j)
                active[j] = s_stage[j].mode && s_stage[j].mode != 4;
            amped_sampler_draw_count(&counts, active, amped_sampler_levels, amped_sampler_fallbacks);
            if (amped_sampler_report_due(counts.draws))
                (fprintf)(stderr, "[AMPED_SAMPLER_DRAW] flip=%llu draws=%llu active_stages=%llu enhanced_draws=%llu enhanced_stages=%llu null_stages=%llu fallback_stages=%llu\n",
                    (unsigned long long)s_presents, (unsigned long long)counts.draws,
                    (unsigned long long)counts.active_stages, (unsigned long long)counts.enhanced_draws,
                    (unsigned long long)counts.enhanced_stages, (unsigned long long)counts.null_stages,
                    (unsigned long long)counts.fallback_stages);
        }
    }
#endif
    vkCmdDrawIndexed(s_cmd, rail ? rail->index_count : nidx, 1, 0, 0, 0);
    if (s_enc_dt && s_dyn.zwrite && (amped_shadow_enabled() || world_fx_on())) {
        s_enc_dt->amped_write_flip = s_presents + 1;
        ++s_enc_dt->amped_write_gen;
        amped_pair_write("draw", s_enc_dt);
        scene_depth_record(rt, s_enc_dt, nidx);
        temporal_motion_record(d, rt, s_enc_dt, &vc, gathered, nf4, slot, lo, count,
                               idx, nidx, topo, s_dyn.cull, s_dyn.front, trial_shader);
    }
    if (zb_split) {
        dyn_off[1] = (uint32_t)uo_plain;
        vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 0, 1,
                                &s_set0, 3, dyn_off);
        vkCmdSetCullMode(s_cmd, VK_CULL_MODE_FRONT_BIT);
        s_dyn.cull = VK_CULL_MODE_FRONT_BIT;
        vkCmdDrawIndexed(s_cmd, nidx, 1, 0, 0, 0);
    }
    s_draws++;
    s_sn.draws++;
    s_sn.d2 += s_draw_2d != 0;
    if (nidx > s_sn.max_idx)
        s_sn.max_idx = nidx;
    if (s_vf) {
        s_vf->draws++;
        s_vf->pass_draws++;
        if (rt->w >= 640)
            s_vf->d_main++;
        else if (rt->w == rt->h)
            s_vf->d_square++;
        else
            s_vf->d_other++;
    }
    rt->gen = ++s_rt_seq;
    amped_color_capture_draw(rt);
    if (draw_capture)
        amped_draw_capture_after(rt);
    ADP_STAMP(ADP_RECORD);
    if (adp) s_amped_draw_prof.completed++;
#undef ADP_STAMP
}

/* ---- flip ---------------------------------------------------------------------- */

static RenderTarget *present_target(uint32_t surface_offset)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    int i;

    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->im.img && surface_offset && rt->offset == surface_offset
                && (!p->offset || (rt->w >= p->w && rt->h >= p->h))) {
            rt->presented = 1;
            return rt;
        }
    }
    return NULL;
}

static void present_extent(const RenderTarget *rt, uint32_t *w, uint32_t *h)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    *w = rt->w;
    *h = rt->h;
    if (p->offset && p->offset == rt->offset && p->w && p->h) {
        if (p->w < *w) *w = p->w;
        if (p->h < *h) *h = p->h;
    }
}

static uint32_t s_shown_w, s_shown_h;

/* rt's host pixels read back: a copy into the readback buffer, a submit and
 * a wait. hw x hh BGRA8, tightly packed; valid until the next readback. The
 * ring positions survive the wait, since a draw may have placed its
 * vertices already (tex_bind runs inside on_draw). */
static struct nvk_buffer s_rb;

static uint8_t *s_rb_conv;     /* BO-110: a half-float target's pixels as BGRA8 */
static size_t   s_rb_conv_cap;

/* An image's level 0 (w x h, bpp bytes a texel) in s_rb.map, after a submit
 * and a wait; NULL when that failed. */
static const uint8_t *readback_raw(struct nvk_image *im, uint32_t w, uint32_t h, uint32_t bpp)
{
    VkDeviceSize need = (VkDeviceSize)w * h * bpp;
    VkDeviceSize pos[RING_N];
    VkBufferImageCopy bc;
    int k;

    if (s_rb.size < need) {
        if (!flush(1, FL_READBACK))
            return NULL;
        nvk_buffer_free(&s_rb);
        if (!nvk_buffer_new(&s_rb, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            return NULL;
    }
    end_encoder();
    ensure_cmd();
    nvk_image_to(s_cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&bc, 0, sizeof bc);
    bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bc.imageSubresource.layerCount = 1;
    bc.imageExtent.width = w;
    bc.imageExtent.height = h;
    bc.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(s_cmd, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s_rb.buf, 1, &bc);
    {
        /* The copy's writes visible to the host. */
        VkMemoryBarrier2 mb;
        VkDependencyInfo di;
        memset(&mb, 0, sizeof mb);
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        memset(&di, 0, sizeof di);
        di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(s_cmd, &di);
    }
    for (k = 0; k < RING_N; k++)
        pos[k] = s_ring_pos[k];
    if (!flush(1, FL_READBACK))
        return NULL;      /* the copy is not proven done: nothing to read */
    for (k = 0; k < RING_N; k++)
        s_ring_pos[k] = pos[k];
    return (const uint8_t *)s_rb.map;
}

struct amped_depth_stats {
    float min, max;
    uint32_t finite, nonfinite, outside, changed;
};

/* Kept separate so the depth-value accounting can be exercised without Vulkan. */
static struct amped_depth_stats amped_depth_summarize(const float *data, uint32_t n,
                                                       float baseline, int have_baseline)
{
    struct amped_depth_stats out = { 0 };
    for (uint32_t i = 0; i < n; ++i) {
        float z = data[i];
        if (!isfinite(z)) {
            ++out.nonfinite;
            continue;
        }
        if (!out.finite || z < out.min) out.min = z;
        if (!out.finite || z > out.max) out.max = z;
        ++out.finite;
        if (z < 0.0f || z > 1.0f) ++out.outside;
        if (have_baseline && fabsf(z - baseline) > 0.000001f) ++out.changed;
    }
    return out;
}

/* One clear and one later consumer sample for a selected zeta. This is a
 * synchronous diagnostic, never the game's texture sampling path. */
#include "nv2a_temporal_depth_sample.inc"
#include "nv2a_temporal_velocity_raster.inc"
#include "nv2a_temporal_skin_sample.inc"
#ifdef AMPED_TEMPORAL_SDK
#include "nv2a_temporal_sdk_scene.inc"
#include "nv2a_temporal_runtime.inc"
#endif
static void amped_depth_probe(DepthTarget *dt, int after_clear, float clear_value, int scene)
{
    struct nvk_buffer *rb = &s_amped_depth_rb;
    static unsigned seen;
    static float baseline;
    static int have_baseline;
    unsigned bit = after_clear ? 1u : 2u;
    uint64_t n;
    VkDeviceSize need, pos[RING_N];
    VkBufferImageCopy bc;
    VkMemoryBarrier2 mb;
    VkDependencyInfo di;
    struct amped_depth_stats stats;
    int k;

    if (!dt || (!scene && (!amped_depth_probe_match(dt->zeta) || (seen & bit))))
        return;
    if (!scene) seen |= bit;  /* Scene captures have their own bounded latch. */
    if (!dt->amped_readback || dt->im.format != VK_FORMAT_D32_SFLOAT_S8_UINT || dt->fresh) {
        (fprintf)(stderr, "[AMPED_DEPTH_PROBE] phase=%s zeta=%08X unavailable (readable=%d format=%d fresh=%d)\n",
                  after_clear ? "clear" : "sample", dt->zeta, dt->amped_readback,
                  (int)dt->im.format, dt->fresh);
        return;
    }
    n = (uint64_t)dt->hw * dt->hh;
    if (!n || n > (scene ? 2560u * 1920u : 4194304u)) {
        (fprintf)(stderr, "[AMPED_DEPTH_PROBE] phase=%s zeta=%08X skipped: extent %ux%u exceeds diagnostic bound\n",
                  after_clear ? "clear" : "sample", dt->zeta, dt->hw, dt->hh);
        return;
    }
    need = (VkDeviceSize)n * sizeof(float);
    if (rb->size < need) {
        if (!flush(1, FL_READBACK)) {
            (fprintf)(stderr, "[AMPED_DEPTH_PROBE] phase=%s initial GPU wait failed\n", after_clear ? "clear" : "sample");
            return;
        }
        nvk_buffer_free(rb);
        if (!nvk_buffer_new(rb, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || !rb->map) {
            (fprintf)(stderr, "[AMPED_DEPTH_PROBE] phase=%s readback buffer unavailable\n", after_clear ? "clear" : "sample");
            nvk_buffer_free(rb);
            return;
        }
        nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    }
    end_encoder();
    ensure_cmd();
    if (!s_cmd)
        return;
    nvk_image_to(s_cmd, &dt->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&bc, 0, sizeof bc);
    bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    bc.imageSubresource.layerCount = 1;
    bc.imageExtent.width = dt->hw;
    bc.imageExtent.height = dt->hh;
    bc.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(s_cmd, dt->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           rb->buf, 1, &bc);
    memset(&mb, 0, sizeof mb);
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    memset(&di, 0, sizeof di);
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(s_cmd, &di);
    for (k = 0; k < RING_N; ++k) pos[k] = s_ring_pos[k];
    uint64_t submit_errors = s_submit_errors;
    if (!flush(1, FL_READBACK) || (scene && (s_failed || s_submit_errors != submit_errors))) {
        (fprintf)(stderr, "[AMPED_DEPTH_PROBE] phase=%s copy/wait failed\n", after_clear ? "clear" : "sample");
        return;
    }
    for (k = 0; k < RING_N; ++k) s_ring_pos[k] = pos[k];
    if (after_clear) {
        baseline = clear_value;
        have_baseline = 1;
    }
    if (scene && !scene_depth_file(".f32", rb->map, (size_t)need))
        (fprintf)(stderr, "[AMPED_SCENE_DEPTH] failed to save D32 depth\n");
    stats = amped_depth_summarize((const float *)rb->map, (uint32_t)n, baseline, have_baseline);
    (fprintf)(stderr, "[AMPED_DEPTH_PROBE] phase=%s zeta=%08X host=%ux%u format=D32S8 flip=%llu clear=%g baseline=%d finite=%u nonfinite=%u outside=%u changed=%u min=%g max=%g\n",
              after_clear ? "clear" : "sample", dt->zeta, dt->hw, dt->hh,
              (unsigned long long)s_presents, (double)baseline, have_baseline,
              stats.finite, stats.nonfinite, stats.outside, stats.changed,
              (double)stats.min, (double)stats.max);
    if (seen == 3u)
        nvk_buffer_free(rb);
}

/* BO-110: RECOMP_DEBUG=hdr_dump=<prefix>: at each fb_dump_at flip, the
 * presented target (w x h host pixels from its corner) as
 * <prefix>flip_NNNNN.rgbaf (as Metal: a 16-byte header "HDR1", w, h, 1 when
 * half float, then 32-bit float RGBA), and with HDR on the flip pass run
 * into an image of its own as <prefix>flip_NNNNN.pq10 ("PQ10", w, h, 0,
 * then A2B10G10R10 words: what the window's slot gets, before AA,
 * sharpening, the scale and the overlay) with <prefix>flip_NNNNN.json (the
 * levels the pass was given). Headless or not. */
static struct nvk_image s_hd_img;
static void hdr_dump(RenderTarget *rt, uint32_t w, uint32_t h)
{
    const char *prefix = recomp_env(RENV_HDR_DUMP);
    uint32_t flip = nv2a_pb_gpu_state()->flips, hdr[4], y, x;
    int half = rt->im.format == RT_FORMAT_HDR;
    const uint8_t *px;
    char path[1100];
    FILE *f;

    static uint32_t watch_last, watch_n;
    int watched = 0;
    /* hdr_watch (as Metal): a flip that drew the watched texture, and the one after it */
    if (watch_n && flip == watch_last + 1u)
        watched = 1;
    if (s_hdr_watch_hit) {
        s_hdr_watch_hit = 0;
        if (watch_n < 60 && flip - watch_last >= 20) {
            watched = 1;
            watch_last = flip;
            watch_n++;
        }
    }
    if (!prefix || !*prefix || !w || !h || w > rt->hw || h > rt->hh
            || !(watched || nv2a_pb_dump_at_listed(flip)))
        return;
    px = readback_raw(&rt->im, rt->hw, rt->hh, half ? 8u : 4u);
    if (!px)
        return;
    snprintf(path, sizeof path, "%sflip_%05u.rgbaf", prefix, flip);
    if ((f = fopen(path, "wb")) != NULL) {
        float *out = (float *)malloc((size_t)w * 16u);
        memcpy(&hdr[0], "HDR1", 4);
        hdr[1] = w;
        hdr[2] = h;
        hdr[3] = (uint32_t)half;
        fwrite(hdr, 4, 4, f);
        for (y = 0; out && y < h; y++) {
            for (x = 0; x < w; x++) {
                size_t i = (size_t)y * rt->hw + x;
                if (half) {
                    const uint16_t *q = (const uint16_t *)px + i * 4u;
                    out[x * 4 + 0] = hdr_h2f(q[0]);
                    out[x * 4 + 1] = hdr_h2f(q[1]);
                    out[x * 4 + 2] = hdr_h2f(q[2]);
                    out[x * 4 + 3] = hdr_h2f(q[3]);
                } else {
                    const uint8_t *q = px + i * 4u;
                    out[x * 4 + 0] = q[2] / 255.0f;
                    out[x * 4 + 1] = q[1] / 255.0f;
                    out[x * 4 + 2] = q[0] / 255.0f;
                    out[x * 4 + 3] = q[3] / 255.0f;
                }
            }
            fwrite(out, 16, w, f);
        }
        free(out);
        fclose(f);
        fprintf(stderr, LOGP "hdr_dump: flip %u %ux%u %s -> %s\n", flip, w, h,
                half ? "half" : "bgra8", path);
    }
    if (!s_hdr)
        return;
    if (s_hd_img.img && (s_hd_img.w != w || s_hd_img.h != h)) {
        garbage_push(&s_hd_img, VK_NULL_HANDLE, NULL);
        memset(&s_hd_img, 0, sizeof s_hd_img);
    }
    if (!s_hd_img.img && !nvk_image_new(&s_hd_img, HDR_SLOT_FORMAT, w, h, 1,
                                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        memset(&s_hd_img, 0, sizeof s_hd_img);
        return;
    }
    if (!hdr_flip_pass(rt, &s_hd_img, w, h)
            || !(px = readback_raw(&s_hd_img, w, h, 4u)))
        return;
    snprintf(path, sizeof path, "%sflip_%05u.pq10", prefix, flip);
    if ((f = fopen(path, "wb")) != NULL) {
        memcpy(&hdr[0], "PQ10", 4);
        hdr[1] = w;
        hdr[2] = h;
        hdr[3] = 0;
        fwrite(hdr, 4, 4, f);
        fwrite(px, 4, (size_t)w * h, f);
        fclose(f);
    }
    snprintf(path, sizeof path, "%sflip_%05u.json", prefix, flip);
    if ((f = fopen(path, "w")) != NULL) {
        float pk, pw, hw, sh, hl;
        int srgb;
        nv2a_host_hdr_levels(&pk, &pw, &hw);
        nv2a_host_hdr_tone(&sh, &hl, &srgb);
        fprintf(f, "{\"flip\": %u, \"w\": %u, \"h\": %u, \"peak\": %.1f, \"paper\": %.1f,"
                " \"hud\": %.1f, \"shadows\": %.3f, \"highlights\": %.3f, \"decode\": \"%s\","
                " \"gains\": %d", flip, w, h, pk, pw, hw, sh, hl, srgb ? "srgb" : "2.2",
                hdr_gains_on());
        /* BO-195: hdr_gains_ab's state of this frame and the probe it marks */
        if (s_hg_abn)
            fprintf(f, ", \"gains_ab\": %u, \"ab\": %d, \"probe\": \"%016llx\"", s_hg_abn,
                    s_hg_ab, (unsigned long long)nv2a_texrep_hdr_probe_hash(s_hg_probe));
        if (s_hg_only_n)
            fprintf(f, ", \"only\": %d", s_hg_only_n);
        fprintf(f, "}\n");
        fclose(f);
    }
}

static const uint8_t *host_readback(RenderTarget *rt)
{
    int half = rt->im.format == RT_FORMAT_HDR;
    if (!readback_raw(&rt->im, rt->hw, rt->hh, half ? 8u : 4u))
        return NULL;
    if (half) {
        /* As a BGRA8 target would hold it: clamped to [0, 1], rounded. */
        size_t n = (size_t)rt->hw * rt->hh, i;
        const uint16_t *q = (const uint16_t *)s_rb.map;
        if (s_rb_conv_cap < n * 4u) {
            uint8_t *nb = (uint8_t *)realloc(s_rb_conv, n * 4u);
            if (!nb)
                return NULL;
            s_rb_conv = nb;
            s_rb_conv_cap = n * 4u;
        }
        for (i = 0; i < n; i++, q += 4) {
            uint8_t *o = s_rb_conv + i * 4u;
            int c;
            for (c = 0; c < 4; c++) {
                float f = hdr_h2f(q[c]);
                uint8_t b = !(f > 0.0f) ? 0 : f >= 1.0f ? 255 : (uint8_t)(f * 255.0f + 0.5f);
                o[c == 3 ? 3 : 2 - c] = b;
            }
        }
        return s_rb_conv;
    }
    return (const uint8_t *)s_rb.map;
}

/* Diagnostic: one synchronous capture of a written RT at its first matching
 * sampled use in the chosen backend frame, or at its final flip. Prefix is a user-provided path;
 * no file is opened and no GPU work occurs when the probe is disabled. */
static int s_amped_color_init, s_amped_color_enabled, s_amped_color_done;
static uint64_t s_amped_color_frame;
static unsigned s_amped_color_draws;
static RenderTarget *s_amped_color_draw_rt;
static VkImage s_amped_color_draw_image;
static uint64_t s_amped_color_draw_gen;
static uint32_t s_amped_color_draw_addr;
static const char *s_amped_color_prefix;

static void amped_color_capture_init(void)
{
    const char *frame, *prefix;
    char *end;
    unsigned long long value;
    if (s_amped_color_init) return;
    s_amped_color_init = 1;
    frame = getenv("AMPED_COLOR_CAPTURE_FRAME");
    prefix = getenv("AMPED_COLOR_CAPTURE_PREFIX");
    if (!frame || !*frame || !prefix || !*prefix) return;
    value = strtoull(frame, &end, 10);
    if (*frame < '0' || *frame > '9' || *end) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] invalid frame; disabled\n");
        return;
    }
    s_amped_color_frame = (uint64_t)value;
    s_amped_color_prefix = prefix;
    s_amped_color_enabled = 1;
}

static void amped_color_capture_draw(const RenderTarget *rt)
{
    amped_color_capture_init();
    if (s_amped_color_enabled && !s_amped_color_done && s_presents == s_amped_color_frame
            && rt->offset == 0x0270F800u) {
        ++s_amped_color_draws;
        s_amped_color_draw_rt = (RenderTarget *)rt;
        s_amped_color_draw_image = rt->im.img;
        s_amped_color_draw_gen = rt->gen;
        s_amped_color_draw_addr = rt->addr;
    }
}

static void amped_color_capture(RenderTarget *rt, const Stage *t, const RenderTarget *consumer)
{
    const uint8_t *pixels;
    uint8_t header[18] = {0}, *row;
    char path[1100];
    FILE *f;
    uint32_t x, y;
    int ok = 1, n;
    amped_color_capture_init();
    if (!s_amped_color_enabled || s_amped_color_done || s_presents != s_amped_color_frame
            || rt->offset != 0x0270F800u || !s_amped_color_draws
            || rt != s_amped_color_draw_rt || rt->im.img != s_amped_color_draw_image
            || rt->gen != s_amped_color_draw_gen || rt->addr != s_amped_color_draw_addr)
        return;
    s_amped_color_done = 1; /* bounded, including errors */
    (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] route=%s backend=%llu guest=%u source=%08X addr=%08X texture=%08X consumer=%08X stage=%d draws=%u guest_size=%ux%u host_size=%ux%u format=%d gen=%llu self=%d dirty=%d\n",
              t ? "sample" : "flip", (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips, rt->offset,
              rt->addr, t ? t->offset : 0, consumer ? consumer->offset : 0,
              t ? (int)(t - s_stage) : -1, s_amped_color_draws,
              rt->w, rt->h, rt->hw, rt->hh, (int)rt->im.format,
              (unsigned long long)rt->gen, rt == consumer, rt->dirty);
    if ((rt->im.format != RT_FORMAT && rt->im.format != RT_FORMAT_HDR)
            || !rt->hw || !rt->hh || rt->hw > 65535 || rt->hh > 65535) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] unsupported format or dimensions\n");
        return;
    }
    n = snprintf(path, sizeof path, "%sbackend_%llu_guest_%u.tga", s_amped_color_prefix,
                 (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips);
    if (n < 0 || (size_t)n >= sizeof path) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] output path too long\n");
        return;
    }
    pixels = host_readback(rt);
    if (!pixels) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] GPU readback failed\n");
        return;
    }
    row = (uint8_t *)malloc((size_t)rt->hw * 3u);
    if (!row) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] row allocation failed\n");
        return;
    }
    f = fopen(path, "wb");
    if (!f) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] cannot open %s\n", path);
        free(row);
        return;
    }
    header[2] = 2; /* uncompressed true color, top-left origin, 24-bit BGR */
    header[12] = (uint8_t)rt->hw; header[13] = (uint8_t)(rt->hw >> 8);
    header[14] = (uint8_t)rt->hh; header[15] = (uint8_t)(rt->hh >> 8);
    header[16] = 24; header[17] = 0x20;
    if (fwrite(header, 1, sizeof header, f) != sizeof header) ok = 0;
    for (y = 0; ok && y < rt->hh; ++y) {
        for (x = 0; x < rt->hw; ++x)
            memcpy(row + (size_t)x * 3u, pixels + ((size_t)y * rt->hw + x) * 4u, 3u);
        if (fwrite(row, 3u, rt->hw, f) != rt->hw) ok = 0;
    }
    if (fclose(f) != 0) ok = 0;
    free(row);
    (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] %s path=%s%s\n", ok ? "saved" : "write failed",
              path, rt->im.format == RT_FORMAT_HDR ? " (HDR clamped to BGRA8)" : "");
}

/* Selected draws' attachments immediately before and after command recording.
 * The pre-readback runs before texture/descriptor/ring preparation. The
 * post-readback runs after the complete draw, including the split-zbias draw.
 * Existing readback ends rendering, waits, and preserves live ring offsets;
 * ensure_cmd invalidates dynamic state on the next command buffer. */
static struct {
    int parsed, enabled, started, done;
    uint64_t frame, frame_last, ordinal_frame, selected_frame;
    uint32_t wanted_ord, wanted_ord_last, wanted_hash, ordinal, selected_ord, selected_hash;
    uint32_t wanted_count, completed;
    int frame_locked;
    uint32_t layout[3];
    int hash_set, layout_set, signature_set;
    struct nvk_capture_signature signature;
    const char *prefix;
    RenderTarget *rt;
    VkImage image;
    uint32_t addr;
} s_amped_draw_capture;

static int amped_parse_u32(const char *s, int base, uint32_t *out)
{
    unsigned long long n;
    char *end;
    if (!s || !*s || *s == '-' || *s == '+') return 0;
    errno = 0;
    n = strtoull(s, &end, base);
    if (errno || *end || n > UINT32_MAX) return 0;
    *out = (uint32_t)n;
    return 1;
}

static int amped_draw_capture_select(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                                     const struct nv2a_pb_vsh *v)
{
    uint32_t hash = 0, len;
    if (!s_amped_draw_capture.parsed) {
        const char *frame = getenv("AMPED_DRAW_CAPTURE_FRAME");
        const char *ord = getenv("AMPED_DRAW_CAPTURE_ORDINAL");
        const char *hash_text = getenv("AMPED_DRAW_CAPTURE_VS");
        const char *prefix = getenv("AMPED_DRAW_CAPTURE_PREFIX");
        const char *layout = getenv("AMPED_DRAW_CAPTURE_A0");
        const char *count = getenv("AMPED_DRAW_CAPTURE_COUNT");
        const char *signature = getenv("AMPED_DRAW_CAPTURE_SIGNATURE");
        s_amped_draw_capture.wanted_count = 1;
        s_amped_draw_capture.parsed = 1;
        if (frame && *frame && prefix && *prefix && (ord || hash_text || layout)) {
            if (!nvk_draw_probe_frames(frame, &s_amped_draw_capture.frame,
                                       &s_amped_draw_capture.frame_last) ||
                (ord && !nvk_draw_probe_range(ord, UINT32_MAX, &s_amped_draw_capture.wanted_ord,
                                              &s_amped_draw_capture.wanted_ord_last)) ||
                (hash_text && !amped_parse_u32(hash_text, 16, &s_amped_draw_capture.wanted_hash)) ||
                (layout && !nvk_draw_probe_layout(layout, s_amped_draw_capture.layout)) ||
                (signature && !nvk_capture_signature_parse(signature, &s_amped_draw_capture.signature)) ||
                (count && !nvk_draw_probe_count(count, &s_amped_draw_capture.wanted_count))) {
                (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] invalid selection; disabled\n");
            } else {
                s_amped_draw_capture.hash_set = hash_text != NULL;
                s_amped_draw_capture.layout_set = layout != NULL;
                s_amped_draw_capture.signature_set = signature != NULL;
                s_amped_draw_capture.ordinal_frame = UINT64_MAX;
                s_amped_draw_capture.prefix = prefix;
                s_amped_draw_capture.enabled = 1;
            }
        }
    }
    if (!s_amped_draw_capture.enabled || s_amped_draw_capture.done ||
        s_amped_draw_capture.started ||
        (s_amped_draw_capture.frame_locked && s_presents != s_amped_draw_capture.selected_frame) ||
        s_presents < s_amped_draw_capture.frame || s_presents > s_amped_draw_capture.frame_last
        || rt == &s_depth_only_rt)
        return 0;
    if (s_amped_draw_capture.ordinal_frame != s_presents) {
        s_amped_draw_capture.ordinal_frame = s_presents;
        s_amped_draw_capture.ordinal = 0;
    }
    ++s_amped_draw_capture.ordinal;
    if (!nvk_draw_probe_ordinal(s_amped_draw_capture.ordinal, s_amped_draw_capture.wanted_ord,
                                s_amped_draw_capture.wanted_ord_last)) return 0;
    if (d->program) hash = nv2a_vsh_program_hash(v, &len);
    if (s_amped_draw_capture.hash_set && hash != s_amped_draw_capture.wanted_hash) return 0;
    if (s_amped_draw_capture.layout_set &&
        (d->attr[0].type != s_amped_draw_capture.layout[0] ||
         d->attr[0].size != s_amped_draw_capture.layout[1] ||
         d->attr[0].stride != s_amped_draw_capture.layout[2])) return 0;
    if (s_amped_draw_capture.signature_set &&
        !nvk_capture_signature_match(&s_amped_draw_capture.signature, s_stage[0].valid,
              s_stage[0].width, s_stage[0].height, s_stage[0].color, d->idx_count,
              nv2a_pb_gpu_state()->blend_enable, v->atest_enable)) return 0;
    s_amped_draw_capture.selected_ord = s_amped_draw_capture.ordinal;
    s_amped_draw_capture.selected_hash = hash;
    return 1;
}

static int amped_draw_capture_file(RenderTarget *rt, const char *phase)
{
    const uint8_t *pixels;
    uint8_t header[18] = {0}, *row;
    char path[1100];
    FILE *f;
    uint32_t x, y;
    int n, ok = 1;
    if ((rt->im.format != RT_FORMAT && rt->im.format != RT_FORMAT_HDR) ||
        !rt->hw || !rt->hh || rt->hw > 65535 || rt->hh > 65535) {
        (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] %s unsupported format/size\n", phase);
        return 0;
    }
    n = snprintf(path, sizeof path, "%sbackend_%llu_ord_%u_%s.tga",
                 s_amped_draw_capture.prefix, (unsigned long long)s_presents,
                 s_amped_draw_capture.selected_ord, phase);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    pixels = host_readback(rt);
    if (!pixels) {
        (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] %s readback failed\n", phase);
        return 0;
    }
    row = (uint8_t *)malloc((size_t)rt->hw * 3u);
    if (!row) return 0;
    f = fopen(path, "wb");
    if (!f) { free(row); return 0; }
    header[2] = 2;
    header[12] = (uint8_t)rt->hw; header[13] = (uint8_t)(rt->hw >> 8);
    header[14] = (uint8_t)rt->hh; header[15] = (uint8_t)(rt->hh >> 8);
    header[16] = 24; header[17] = 0x20;
    if (fwrite(header, 1, sizeof header, f) != sizeof header) ok = 0;
    for (y = 0; ok && y < rt->hh; ++y) {
        for (x = 0; x < rt->hw; ++x)
            memcpy(row + (size_t)x * 3u, pixels + ((size_t)y * rt->hw + x) * 4u, 3u);
        if (fwrite(row, 3u, rt->hw, f) != rt->hw) ok = 0;
    }
    if (fclose(f) != 0) ok = 0;
    free(row);
    (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] %s %s path=%s%s\n", phase,
              ok ? "saved" : "write failed", path,
              rt->im.format == RT_FORMAT_HDR ? " (HDR clamped)" : "");
    return ok;
}

static void amped_draw_capture_before(RenderTarget *rt, const struct nv2a_pb_draw *d,
                                      const struct nv2a_pb_vsh *v)
{
    s_amped_draw_capture.frame_locked = 1;
    s_amped_draw_capture.selected_frame = s_presents;
    s_amped_draw_capture.rt = rt;
    s_amped_draw_capture.image = rt->im.img;
    s_amped_draw_capture.addr = rt->addr;
    (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] backend=%llu guest=%u ordinal=%u vs=%08X rt=%08X addr=%08X zeta=%08X indices=%u prim=%u host=%ux%u format=%d\n",
              (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
              s_amped_draw_capture.selected_ord, s_amped_draw_capture.selected_hash,
              rt->offset, rt->addr, v->zeta_offset, d->idx_count, d->prim,
              rt->hw, rt->hh, (int)rt->im.format);
    (fprintf)(stderr, "[AMPED_DRAW_CAPTURE_TEX] ordinal=%u valid=%d tex=%08X size=%ux%u fmt=%02X blend=%u alpha=%d\n",
              s_amped_draw_capture.selected_ord, s_stage[0].valid, s_stage[0].offset,
              s_stage[0].width, s_stage[0].height, s_stage[0].color, nv2a_pb_gpu_state()->blend_enable, v->atest_enable);
    amped_mesh_content(d, 0, s_amped_draw_capture.selected_ord);
#if defined(AMPED_HUD_SNAPSHOT_V23)
    { extern void amped_hud_snapshot_v23(const struct nv2a_pb_draw *, const struct nv2a_pb_vsh *, uint64_t, uint32_t);
      amped_hud_snapshot_v23(d, v, s_presents, s_amped_draw_capture.selected_ord); }
#endif
    s_amped_draw_capture.started = amped_draw_capture_file(rt, "before");
    if (!s_amped_draw_capture.started) s_amped_draw_capture.done = 1;
}

static void amped_draw_capture_after(RenderTarget *rt)
{
    if (!s_amped_draw_capture.started) return;
    s_amped_draw_capture.started = 0;
    if (rt != s_amped_draw_capture.rt || !rt->im.img ||
        rt->im.img != s_amped_draw_capture.image || rt->addr != s_amped_draw_capture.addr) {
        (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] target changed during draw; after skipped\n");
        s_amped_draw_capture.done = 1;
        return;
    }
    if (!amped_draw_capture_file(rt, "after")) {
        s_amped_draw_capture.done = 1;
        return;
    }
    ++s_amped_draw_capture.completed;
    if (s_amped_draw_capture.completed >= s_amped_draw_capture.wanted_count)
        s_amped_draw_capture.done = 1;
}

/* The host pixels (hw x hh) into the guest surface at addr: 32-bit as they
 * are, 16-bit as R5G6B5; a scaled target box-filtered to guest size. */
static void write_back_px(RenderTarget *rt, const uint8_t *px, uint32_t addr, uint32_t pitch)
{
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + addr;
    uint32_t bpp = pitch / rt->w, w = rt->w, n = rt->hw / rt->w, y, x;
    static uint32_t *row;
    static uint32_t row_cap;
    static uint8_t *frac;
    static size_t frac_cap;

    /* A fractional scale (1.5x): to guest size first, nearest, then as an
     * unscaled target. */
    if (rt->hw % rt->w != 0 || rt->hh != rt->h * n) {
        size_t need = (size_t)w * rt->h * 4u;
        if (frac_cap < need) {
            uint8_t *nf = (uint8_t *)realloc(frac, need);
            if (!nf)
                return;
            frac = nf;
            frac_cap = need;
        }
        nv2a_resample_nearest32(px, rt->hw * 4u, rt->hw, rt->hh, frac, w * 4u, w, rt->h);
        px = frac;
        n = 1;
    }

    if (rt_swz_ok(rt->swz, rt->w, rt->h) && (bpp == 4 || bpp == 2)) {
        /* Swizzled: linear first (box-filtered when scaled), then Z order. */
        uint32_t *lin = (uint32_t *)swz_staging((size_t)w * rt->h * 4u);
        uint32_t i;
        if (!lin)
            return;
        if (n == 1)
            memcpy(lin, px, (size_t)w * rt->h * 4u);
        else
            nv2a_downscale_box32(px, rt->hw * 4u, w, rt->h, n, (uint8_t *)lin, w * 4u);
        if (bpp == 2) {
            uint16_t *o = (uint16_t *)lin;   /* in place: each texel shrinks */
            for (i = 0; i < w * rt->h; i++) {
                uint32_t c = lin[i];
                o[i] = (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
            }
        }
        xbox_swizzle_rect(dst, lin, w, rt->h, bpp);
        s_writebacks++;
        return;
    }
    if (bpp >= 4) {
        if (n == 1)
            for (y = 0; y < rt->h; y++)
                memcpy(dst + (size_t)y * pitch, px + (size_t)y * w * 4u, (size_t)w * 4u);
        else
            nv2a_downscale_box32(px, rt->hw * 4u, w, rt->h, n, dst, pitch);
    } else if (bpp == 2) {
        if (row_cap < w) {
            uint32_t *nr = (uint32_t *)realloc(row, (size_t)w * 4);
            if (!nr)
                return;
            row = nr;
            row_cap = w;
        }
        for (y = 0; y < rt->h; y++) {
            uint16_t *o = (uint16_t *)(dst + (size_t)y * pitch);
            const uint32_t *in;
            if (n == 1) {
                in = (const uint32_t *)(px + (size_t)y * w * 4u);
            } else {
                nv2a_downscale_box32(px + (size_t)y * n * rt->hw * 4u, rt->hw * 4u, w, 1, n,
                                     (uint8_t *)row, w * 4u);
                in = row;
            }
            for (x = 0; x < w; x++) {
                uint32_t c = in[x];
                o[x] = (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0)
                                  | ((c >> 3) & 0x001F));
            }
        }
    } else {
        return;
    }
    s_writebacks++;
}

/* rt into guest memory now, if drawn since its last write-back (Metal's
 * rt_sync): a GPU wait. */
static void rt_sync(RenderTarget *rt, uint32_t pitch)
{
    const uint8_t *px;

    if (!rt->im.img || !rt->dirty || !pitch || pitch < rt->w * 2u)
        return;
    if ((px = host_readback(rt)) != NULL)
        write_back_px(rt, px, rt->addr, pitch);
    rt->dirty = 0;
    rt_own_reset(rt);
}

static void vk_sync_guest(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    RenderTarget *rt = NULL;
    uint32_t addr = nv2a_pb_dma_resolve(offset) & 0x07FFFFFFu;
    int i;

    if (s_failed)
        return;
    for (i = 0; i < RT_MAX && !rt; i++)
        if (s_rt[i].im.img && s_rt[i].offset == offset && s_rt[i].w >= w && s_rt[i].h >= h)
            rt = &s_rt[i];
    if (!rt) {
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *c = &s_rt[i];
            if (c->im.img && (c->addr & 0x07FFFFFFu) == addr
                    && (!rt || c->last_use > rt->last_use))
                rt = c;
        }
    }
    if (rt && !rt_drop_if_stale(rt, "sync"))
        rt_sync(rt, pitch);
}

/* For tests/nv2a_backend_smoke, the shapes of the Metal ones. */
uint64_t nv2a_pb_vulkan_writebacks(void) { return s_writebacks; }

int nv2a_pb_vulkan_shown(uint32_t offset, uint32_t *tw, uint32_t *th,
                         uint32_t *sw, uint32_t *sh)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].im.img && s_rt[i].offset == offset) {
            *tw = s_rt[i].w;
            *th = s_rt[i].h;
            *sw = s_shown_w;
            *sh = s_shown_h;
            return 1;
        }
    return 0;
}

const uint8_t *nv2a_pb_vulkan_host_pixels(uint32_t offset, uint32_t *hw, uint32_t *hh)
{
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->im.img && rt->offset == offset) {
            *hw = rt->hw;
            *hh = rt->hh;
            return host_readback(rt);
        }
    }
    return NULL;
}

/* ---- visibility tests: occlusion queries -------------------------------------
 *
 * Metal's scheme (see "Visibility tests" in nv2a_pb_metal.m) with Vulkan
 * queries in place of visibility-result slots: a query is begun inside a
 * render pass and must end in it, so a stretch that spans passes takes a slot
 * per pass; slots are reset from the host when taken (hostQueryReset) and
 * read once the submit they were recorded in is done. GET_REPORT submits the
 * open command buffer when the report counts in it, so the count can land
 * within the frame. vk_occ=sync waits at GET_REPORT; =fixed leaves reports
 * to the walker (every test visible). */
static OccQuery          s_qpool[OCC_POOL];
static OccQuery         *s_qfree;
static int               s_qmade;
static unsigned char     s_vis_used[VIS_SLOTS];
static int               s_vis_next;
static int               s_retire[VIS_SLOTS];
static uint64_t          s_retire_serial[VIS_SLOTS];
static int               s_nretire;
static struct nv2a_occ   s_occ;
static int               s_occ_mode = -1;
static uint64_t          s_occ_ovf, s_report_commits;

static int occ_mode(void)
{
    if (s_occ_mode < 0) {
        const char *e = recomp_env(RENV_VK_OCC);
        s_occ_mode = !e ? 0 : !strcasecmp(e, "sync") ? 1 : !strcasecmp(e, "fixed") ? 2 : 0;
    }
    return s_occ_mode;
}

/* Opt-in Amped query diagnostic. Value is the first backend present to log;
 * each record is bounded globally so a long-running title cannot flood logs. */
static int amped_occ_trace(uint32_t va)
{
    static int initialized, enabled;
    static uint64_t first;
    static uint32_t filter;
    static int has_filter;
    static unsigned lines;
    if (!initialized) {
        const char *e = getenv("AMPED_OCC_TRACE");
        const char *v = getenv("AMPED_OCC_TRACE_VA");
        initialized = 1;
        if (e && *e) {
            enabled = 1;
            first = strtoull(e, NULL, 0);
        }
        if (v && *v) {
            has_filter = 1;
            filter = (uint32_t)strtoul(v, NULL, 0) & 0x00ffffffu;
        }
    }
    return enabled && (!has_filter || (va && (va & 0x00ffffffu) == filter)) &&
           s_presents >= first && lines++ < 4000;
}

static uint32_t amped_occ_query_va(const OccQuery *q)
{
    int i, k;
    for (i = 0; i < s_occ.npend; i++)
        for (k = 0; k < s_occ.pend[i].n; k++)
            if (s_occ.pend[i].q[k] == q)
                return s_occ.pend[i].va;
    return 0; /* no owning report currently in the pending list */
}

static int vis_alloc(void)
{
    int i, k;
    for (k = 0; k < VIS_SLOTS; k++) {
        i = (s_vis_next + k) % VIS_SLOTS;
        if (!s_vis_used[i]) {
            s_vis_used[i] = 1;
            s_vis_next = (i + 1) % VIS_SLOTS;
            vkResetQueryPool(s_dev, s_vkq, (uint32_t)i, 1);
            return i;
        }
    }
    return -1;
}

static void occ_query_begin(void)
{
    OccQuery *q = s_occ_q;
    int i;
    if (!q || !s_pass || s_occ_slot >= 0)
        return;
    if (q->n >= OCC_QSLOTS || (i = vis_alloc()) < 0) {
        q->ovf = 1;
        s_occ_ovf++;
        return;
    }
    q->slot[q->n] = i;
    q->serial[q->n] = s_next_serial;
    q->n++;
    vkCmdBeginQuery(s_cmd, s_vkq, (uint32_t)i, s_qprecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    s_sn.occ++;
    s_occ_slot = i;
}

static void occ_pass_begin(void)
{
    occ_query_begin();
}

static void occ_pass_end(void)
{
    if (s_occ_slot >= 0 && s_pass)
        vkCmdEndQuery(s_cmd, s_vkq, (uint32_t)s_occ_slot);
    s_occ_slot = -1;
}

static uint64_t occ_now_us(void *ctx)
{
    (void)ctx;
    return now_ns() / 1000u;
}

static void *occ_get(void *ctx)
{
    OccQuery *q;
    (void)ctx;
    if (s_qfree) {
        q = s_qfree;
        s_qfree = q->next;
    } else if (s_qmade < OCC_POOL) {
        q = &s_qpool[s_qmade++];
    } else {
        return NULL;
    }
    q->n = 0;
    q->ovf = 0;
    q->amped_draws = 0;
    return q;
}

static void occ_put(void *ctx, void *qv)
{
    OccQuery *q = (OccQuery *)qv;
    uint64_t done = serial_done();
    int i;
    (void)ctx;
    if (!q)
        return;
    if (q == s_occ_q) {
        occ_pass_end();
        s_occ_q = NULL;
    }
    for (i = 0; i < q->n; i++) {
        if (q->serial[i] <= done) {
            s_vis_used[q->slot[i]] = 0;
        } else {
            s_retire[s_nretire] = q->slot[i];
            s_retire_serial[s_nretire++] = q->serial[i];
        }
    }
    q->n = 0;
    q->next = s_qfree;
    s_qfree = q;
}

static void occ_begin(void *ctx, void *qv)
{
    (void)ctx;
    occ_pass_end();
    s_occ_q = (OccQuery *)qv;
    occ_query_begin();
}

static void occ_end(void *ctx, void *qv)
{
    (void)ctx;
    if (s_occ_q == (OccQuery *)qv) {
        occ_pass_end();
        s_occ_q = NULL;
    }
}

static int occ_result(void *ctx, void *qv, int flush_gpu, uint64_t *count)
{
    OccQuery *q = (OccQuery *)qv;
    uint64_t sum = 0, done;
    int i;
    (void)ctx;
    for (i = 0; i < q->n; i++) {
        if (q->serial[i] == s_next_serial) {     /* not submitted yet */
            if (!flush_gpu)
                return 0;
            flush(0, FL_POLL);
        }
    }
    /* Submitted. With a cheap poll the counts are read once their submits
     * are done; without one the query pool itself says which are there. */
    if (poll_ok()) {
        done = serial_done();
        for (i = 0; i < q->n; i++)
            if (q->serial[i] > done)
                return 0;
    }
    for (i = 0; i < q->n; i++) {
        uint64_t v = 0;
        uint64_t t0 = s_vf ? now_ns() : 0;
        VkResult qr = vkGetQueryPoolResults(s_dev, s_vkq, (uint32_t)q->slot[i], 1, sizeof v,
                                            &v, sizeof v, VK_QUERY_RESULT_64_BIT);
        if (qr == VK_SUCCESS && amped_occ_trace(amped_occ_query_va(q)))
            (fprintf)(stderr, "[AMPED_OCC] slot flip=%llu va=%08X q=%p slot=%d serial=%llu raw=%llu precise=%d flush=%d\n",
                    (unsigned long long)s_presents, amped_occ_query_va(q), (void *)q,
                    q->slot[i], (unsigned long long)q->serial[i], (unsigned long long)v,
                    s_qprecise, flush_gpu);
        if (s_vf) {
            s_vf->qres++;
            s_vf->qres_ns += now_ns() - t0;
        }
        if (qr == VK_SUCCESS)
            sum += v;
        else
            return 0;
    }
    *count = q->ovf ? NV2A_OCC_VISIBLE : sum;
    if (amped_occ_trace(amped_occ_query_va(q)))
        (fprintf)(stderr, "[AMPED_OCC] result flip=%llu va=%08X q=%p slots=%d overflow=%d sum=%llu returned=%llu scale=%u scale_x2=%u\n",
                (unsigned long long)s_presents, amped_occ_query_va(q), (void *)q, q->n, q->ovf,
                (unsigned long long)sum, (unsigned long long)*count, s_occ.scale, s_occ.scale_x2);
    return 1;
}

static const struct nv2a_occ_ops s_occ_ops = {
    occ_get, occ_put, occ_begin, occ_end, occ_result, occ_now_us, NULL
};

static int occ_ready_on(void)
{
    if (occ_mode() == 2 || !init() || !s_vkq)
        return 0;
    if (!s_occ.ops) {
        nv2a_occ_init(&s_occ, &s_occ_ops, (uint8_t *)xbox_GetMemoryOffset());
        nv2a_occ_set_scale_x2(&s_occ, nv2a_host_render_scale_x2());
    }
    return 1;
}

static void vk_on_zpass(int enable)
{
    if (occ_ready_on())
        nv2a_occ_zpass(&s_occ, enable);
}

static void vk_on_zpass_clear(void)
{
    if (occ_ready_on())
        nv2a_occ_zpass_clear(&s_occ);
}

static int report_in_cmd(uint32_t va)
{
    const struct nv2a_occ_report *p;
    int k, i;
    if (!s_occ.npend || s_occ.pend[s_occ.npend - 1].va != va)
        return 0;
    p = &s_occ.pend[s_occ.npend - 1];
    for (k = 0; k < p->n; k++) {
        const OccQuery *q = (const OccQuery *)p->q[k];
        for (i = 0; i < q->n; i++)
            if (q->serial[i] == s_next_serial)
                return 1;
    }
    return 0;
}

static int vk_on_report(uint32_t va)
{
    int i;
    uint64_t late_before;
    if (!occ_ready_on())
        return 0;
    late_before = s_occ.late;
    if (amped_occ_trace(va))
        (fprintf)(stderr, "[AMPED_OCC] report flip=%llu va=%08X mode=%d precise=%d segments=%d overflow=%d enable=%d open=%d pass=%d draws=%llu scale=%u scale_x2=%u\n",
                (unsigned long long)s_presents, va, occ_mode(), s_qprecise, s_occ.nseg,
                s_occ.ovf, s_occ.en, s_occ.open, s_pass, (unsigned long long)s_draws,
                s_occ.scale, s_occ.scale_x2);
    for (i = 0; i < s_occ.nseg; i++) {
        const OccQuery *q = (const OccQuery *)s_occ.seg[i];
        unsigned j;
        if (amped_occ_trace(va))
            (fprintf)(stderr, "[AMPED_OCC] segment flip=%llu va=%08X q=%p slots=%d overflow=%d\n",
                    (unsigned long long)s_presents, va, (const void *)q, q->n, q->ovf);
        for (j = 0; j < q->amped_draws && j < AMPED_OCC_DRAWS; j++) {
            const AmpedOccDraw *s = &q->amped_draw[j];
            if (amped_occ_trace(va))
                (fprintf)(stderr, "[AMPED_OCC_DRAW] va=%08X q=%p draw=%u total=%u truncated=%d accepted_surface=%d prim=%u count=%u program=%u start=%u inline=%u bytes=%u attr0=%08X/%u/%u/%u indices=%u:%u,%u,%u,%u,%u,%u,%u,%u color=%08X zeta=%08X format=%08X pitch=%u keep=%08X clip=%u,%u,%u,%u depth=%d,%d,%08X cull=%d,%08X,%08X stencil=%d alpha=%d,%08X,%08X vp_off=%g,%g,%g,%g vp_scale=%g,%g,%g,%g\n",
                    va, (const void *)q, j, q->amped_draws, q->amped_draws > AMPED_OCC_DRAWS,
                    s->accepted, s->prim, s->count, s->program, s->start, s->inline_data, s->inline_bytes,
                    s->attr0.offset, s->attr0.type, s->attr0.size, s->attr0.stride,
                    s->nindices, s->indices[0], s->indices[1], s->indices[2], s->indices[3],
                    s->indices[4], s->indices[5], s->indices[6], s->indices[7],
                    s->color, s->zeta, s->format, s->pitch, s->keep,
                    s->clip_x, s->clip_y, s->clip_w, s->clip_h,
                    s->depth, s->depth_mask, s->depth_func, s->cull, s->cull_face, s->front_face,
                    s->stencil, s->alpha, s->atest_func, s->atest_ref,
                    s->vp_off[0], s->vp_off[1], s->vp_off[2], s->vp_off[3],
                    s->vp_scale[0], s->vp_scale[1], s->vp_scale[2], s->vp_scale[3]);
            if (s->vertices && amped_occ_trace(va)) {
                unsigned k;
                for (k = 0; k < 4; k++)
                    (fprintf)(stderr, "[AMPED_OCC_MATRIX] va=%08X q=%p draw=%u row=%u values=%g,%g,%g,%g\n",
                              va, (const void *)q, j, k, s->matrix[k][0], s->matrix[k][1], s->matrix[k][2], s->matrix[k][3]);
                for (k = 0; k < s->vertices; k++)
                    (fprintf)(stderr, "[AMPED_OCC_VERTEX] va=%08X q=%p draw=%u index=%u addr=%08X raw=%g,%g,%g w=%g projected_ok=%d projected=%g,%g,%g\n",
                              va, (const void *)q, j, s->vertex[k].index, s->vertex[k].address,
                              s->vertex[k].raw[0], s->vertex[k].raw[1], s->vertex[k].raw[2],
                              s->vertex[k].w, s->vertex[k].projected_ok,
                              s->vertex[k].projected[0], s->vertex[k].projected[1], s->vertex[k].projected[2]);
            }
        }
    }
    nv2a_occ_report(&s_occ, va, occ_mode() == 1);
    if (s_occ.late != late_before && amped_occ_trace(va))
        (fprintf)(stderr, "[AMPED_OCC] late flip=%llu va=%08X delta=%llu context=report\n",
                (unsigned long long)s_presents, va, (unsigned long long)(s_occ.late - late_before));
    if (occ_mode() == 0 && (s_cmd || s_up) && report_in_cmd(va)) {
        s_report_commits++;
        if (s_pass && batch_draws()) {
            /* vk_batch: the open pass is not ended for it; the counts go to
             * the GPU with the next submit, at the latest when the frame is
             * complete (or from on_poll, if the title seems to wait). */
            if (!s_report_defer) {
                s_report_defer = 1;
                s_report_defer_t = now_ns();
            }
        } else {
            flush(0, FL_REPORT);
        }
    }
    return 1;
}

static void vk_on_poll(void)
{
    uint64_t late_before;
    if (!s_occ.npend)
        return;
    /* A deferred report's counts are not asked for by ending the pass, unless
     * half a frame has gone and the title may be waiting for them. */
    if (s_report_defer && now_ns() - s_report_defer_t > 8000000ull)
        flush(0, FL_REPORT);
    late_before = s_occ.late;
    nv2a_occ_poll(&s_occ, !s_report_defer);
    if (s_occ.late != late_before && amped_occ_trace(0))
        (fprintf)(stderr, "[AMPED_OCC] late flip=%llu delta=%llu context=poll va=unknown\n",
                (unsigned long long)s_presents, (unsigned long long)(s_occ.late - late_before));
}

/* Retired slots whose submit is done are free again. */
static void occ_after_wait(void)
{
    uint64_t done = serial_done();
    int i = 0;
    while (i < s_nretire) {
        if (s_retire_serial[i] <= done) {
            s_vis_used[s_retire[i]] = 0;
            s_retire[i] = s_retire[--s_nretire];
            s_retire_serial[i] = s_retire_serial[s_nretire];
        } else {
            i++;
        }
    }
    if (s_occ.ops)
        nv2a_occ_poll(&s_occ, 0);
}

/* ---- frames ------------------------------------------------------------------- */

/* The flip's frame advance: the frame just recorded is submitted, and the
 * next one is reused once its last submit (s_frames flips back) is done. */
static void frame_advance(void)
{
    Frame *f;
    uint32_t k;
    uint64_t t0;

    if (s_failed)
        return;
    s_fi = (s_fi + 1) % s_frames;
    f = &s_fr[s_fi];
    if (f->fence_serial) {
        /* vk_poll=0: the frame's fence, signalled long ago as a rule; the
         * wait is the question and, when the GPU is behind, the answer.
         * Not done: the fence stays as it is (a pending fence must not be
         * reset) and so does everything of the frame's. */
        VkResult fr = VK_SUCCESS;
        int out;
        t0 = now_ns();
        out = nvk_wait_fence(NVK_WAIT_FRAME, "backend frame fence", f->fence, &fr);
        if (out != NVK_WAIT_OK) {
            char what[96];
            snprintf(what, sizeof what, "backend frame fence (serial %llu)",
                     (unsigned long long)f->fence_serial);
            wait_failed(out, fr, what);
            return;
        }
        serial_known(f->fence_serial);
        vkResetFences(s_dev, 1, &f->fence);
        f->fence_serial = 0;
        t0 = now_ns() - t0;
        if (t0 > 500000ull) {
            s_frame_waits++;
            s_frame_wait_ns += t0;
        }
        if (s_vf) {
            s_vf->waits++;
            s_vf->wait_ns += t0;
        }
    }
    if (f->serial && serial_done() < f->serial) {
        int ok;
        t0 = now_ns();
        ok = serial_wait(f->serial, NVK_WAIT_FRAME);
        s_frame_waits++;
        s_frame_wait_ns += now_ns() - t0;
        if (!ok)
            return;     /* its pools and rings may still be in use */
    }
    vkResetCommandPool(s_dev, f->pool, 0);
    f->used = 0;
    for (k = 0; k < f->ndps; k++)
        vkResetDescriptorPool(s_dev, f->dps[k], 0);
    if (s_hf_pool[s_fi])
        vkResetDescriptorPool(s_dev, s_hf_pool[s_fi], 0);
    f->dp_cur = 0;
    texture_set_memo_reset();
    s_tset_last = VK_NULL_HANDLE;
    rings_reset();
    garbage_collect();
    occ_after_wait();
}

/* ---- caches on disk ------------------------------------------------------------- */

/* BO-208. The driver's VkPipelineCache on disk, one file per driver:
 * vk_pipeline_<vendor>_<device>_<first 4 bytes of pipelineCacheUUID>[_t<hash of
 * TU_DEBUG>].bin. The bundled Turnip, a system driver and a custom package of
 * the same GPU report one vendor and device id and differ in the UUID; and
 * TU_DEBUG flags (vk_dyn.c: sysmem, nobin, noubwc) change what Turnip
 * compiles. Each keeps its own file, so switching drivers back and forth
 * throws nothing away. The file is our 32-byte header and the driver's data:
 * the driver checks its own header, this one catches what the driver would
 * only silently ignore, a truncated or bit-flipped file (CRC), and a file
 * of another driver build under the same name. */
#define PCB_MAGIC "XRVKPC02"
struct pcb_hdr {
    char     magic[8];
    uint32_t vendor, device, driver, len, crc, uuid;
};

static uint32_t crc32_buf(const void *p, size_t n)
{
    static uint32_t tab[256];
    const uint8_t *b = (const uint8_t *)p;
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    if (!tab[1]) {
        uint32_t k, j;
        for (k = 0; k < 256; k++) {
            uint32_t v = k;
            for (j = 0; j < 8; j++)
                v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            tab[k] = v;
        }
    }
    for (i = 0; i < n; i++)
        c = tab[(c ^ b[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

static uint32_t pcb_uuid4(void)
{
    uint32_t u;
    memcpy(&u, C->props.pipelineCacheUUID, 4);
    return u;
}

static void pcache_path(char *p, size_t n, int *ok)
{
    char dir[1024], tu[24] = "";
    const char *t = getenv("TU_DEBUG");
    if (t && *t)
        snprintf(tu, sizeof tu, "_t%08x",
                 (unsigned)nv2a_fnv64(t, strlen(t), NV2A_FNV64_INIT));
    *ok = nvk_cache_dir(dir, sizeof dir)
          && snprintf(p, n, "%s/vk_pipeline_%04X_%04X_%08x%s.bin", dir, C->props.vendorID,
                      C->props.deviceID, pcb_uuid4(), tu) < (int)n;
}

/* Blobs of drivers not used for 90 days, and the unheadered one of before
 * BO-208 (vk_pipeline_<vendor>_<device>.bin), are removed. */
static void pcache_prune(const char *keep)
{
    char dir[1024], p[1200];
    DIR *d;
    struct dirent *e;
    time_t now = time(NULL);
    if (!nvk_cache_dir(dir, sizeof dir) || !(d = opendir(dir)))
        return;
    while ((e = readdir(d)) != NULL) {
        struct stat st;
        size_t l = strlen(e->d_name);
        if (strncmp(e->d_name, "vk_pipeline_", 12) || l < 16 || strcmp(e->d_name + l - 4, ".bin")
                || snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p
                || !strcmp(p, keep) || stat(p, &st) != 0)
            continue;
        if (l == 12 + 9 + 4 || now - st.st_mtime > 90 * 24 * 3600) {
            remove(p);
            fprintf(stderr, LOGP "pipeline cache: removed %s (%s)\n", e->d_name,
                    l == 12 + 9 + 4 ? "the format before BO-208" : "not used for 90 days");
        }
    }
    closedir(d);
}

static int pcache_publish(const char *temporary, const char *path)
{
#if defined(_WIN32)
    return MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(temporary, path) == 0;
#endif
}

static void pcache_save_locked(void)
{
    char path[1100], tmp[1200];
    size_t n = 0;
    uint64_t pending = __atomic_load_n(&s_pso_since_save, __ATOMIC_RELAXED);
    void *data;
    FILE *f;
    int ok;

    if (!s_pcache || !pending)
        return;
    pcache_path(path, sizeof path, &ok);
    if (!ok || vkGetPipelineCacheData(s_dev, s_pcache, &n, NULL) != VK_SUCCESS || !n)
        return;
    data = malloc(n);
    if (!data)
        return;
    if (vkGetPipelineCacheData(s_dev, s_pcache, &n, data) == VK_SUCCESS) {
        struct pcb_hdr h;
        memset(&h, 0, sizeof h);
        memcpy(h.magic, PCB_MAGIC, 8);
        h.vendor = C->props.vendorID;
        h.device = C->props.deviceID;
        h.driver = C->props.driverVersion;
        h.len = (uint32_t)n;
        h.crc = crc32_buf(data, n);
        h.uuid = pcb_uuid4();
        /* Separate games can share a cache directory. Each publishes only its
         * own complete file, replacing the previous cache in one operation. */
        snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)getpid());
        if ((f = fopen(tmp, "wb")) != NULL) {
            int good = fwrite(&h, 1, sizeof h, f) == sizeof h && fwrite(data, 1, n, f) == n;
            if (fclose(f) == 0 && good && pcache_publish(tmp, path)) {
                /* New pipelines can be created while the snapshot is written. */
                __atomic_fetch_sub(&s_pso_since_save, pending, __ATOMIC_RELAXED);
                if (vk_trace())
                    fprintf(stderr, LOGP "pipeline cache: %zu bytes to %s\n", n, path);
            } else {
                remove(tmp);
            }
        }
    }
    free(data);
}

/* One save at a time: the flip's periodic one runs on a thread of its own,
 * the way out's (quiesce, atexit) waits for it. vkGetPipelineCacheData is
 * safe beside pipeline creation in the same cache (not created externally
 * synchronised). */
static pthread_mutex_t s_pcs_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_pcs_running;                /* a periodic save's thread (atomic) */

static void pcache_save(void)
{
    pthread_mutex_lock(&s_pcs_mu);
    pcache_save_locked();
    pthread_mutex_unlock(&s_pcs_mu);
}

static void *pcache_save_main(void *arg)
{
    (void)arg;
    pcache_save();
    __atomic_store_n(&s_pcs_running, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* The flip's save (BO-245): the cache file is written off the render
 * thread. On the Deck's SD card that fopen/fwrite/rename could wait tens of
 * ms behind other writes; the render thread now only starts the thread. */
static int s_quiesced;                   /* nvk_backend_quiesce saved the cache (below) */

static void pcache_save_async(void)
{
    pthread_t th;
    if (s_quiesced)
        return;                          /* the way out has saved it */
    if (__atomic_exchange_n(&s_pcs_running, 1, __ATOMIC_ACQ_REL))
        return;                          /* one is still writing: next time */
    if (pthread_create(&th, NULL, pcache_save_main, NULL) != 0) {
        __atomic_store_n(&s_pcs_running, 0, __ATOMIC_RELEASE);
        pcache_save();
        return;
    }
    pthread_detach(th);
}

static int s_blob_cold;                  /* pcache_load: the driver kept nothing */
static int s_pc_save;                    /* the pre-warm thread asks for a save (atomic) */
static int s_pc_stop;                    /* the way out: pre-warm stops (atomic) */
static int s_quiesced;                   /* nvk_backend_quiesce saved the cache */

static void at_exit_save(void)
{
    if (C && !s_failed && !s_quiesced)
        pcache_save();
}

/* The way out (nv2a_vk_core.h): the pre-warm thread stops at its next
 * pipeline and the pipeline cache is written now, while the device is
 * whole; atexit then has nothing more to do with it. */
int nvk_backend_quiesce(int timeout_ms)
{
    int waited = 0;
    __atomic_store_n(&s_pc_stop, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE) && waited < timeout_ms) {
        usleep(5000);
        waited += 5;
    }
    if (__atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE)) {
        XR_NOTICE(LOGP "teardown: the pipeline pre-warm still runs after %d ms\n", waited);
        return 0;
    }
    if (C && !s_failed && !s_quiesced) {
        uint64_t t0 = now_ns();
        pcache_save();
        XR_NOTICE(LOGP "teardown: pipeline cache written (%.1f ms)\n",
                (double)(now_ns() - t0) / 1e6);
    }
    s_quiesced = 1;
    return 1;
}


static VkPipelineCache pcache_load(void)
{
    char path[1100];
    VkPipelineCacheCreateInfo ci;
    VkPipelineCache pc = VK_NULL_HANDLE;
    void *data = NULL, *payload = NULL;
    size_t n = 0, fsz = 0;
    const char *why = NULL;
    FILE *f;
    int ok;

    pcache_path(path, sizeof path, &ok);
    if (ok && (f = fopen(path, "rb")) != NULL) {
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            if (sz > 0 && fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)sz)) != NULL) {
                fsz = fread(data, 1, (size_t)sz, f);
                if (fsz != (size_t)sz) {
                    free(data);
                    data = NULL;
                    why = "unreadable";
                }
            }
        }
        fclose(f);
        if (data) {
            struct pcb_hdr h;
            if (fsz < sizeof h) {
                why = "truncated";
            } else {
                memcpy(&h, data, sizeof h);
                if (memcmp(h.magic, PCB_MAGIC, 8) != 0)
                    why = "not one of ours (the format before BO-208)";
                else if (h.len != fsz - sizeof h)
                    why = "truncated";
                else if (crc32_buf((char *)data + sizeof h, h.len) != h.crc)
                    why = "damaged (CRC)";
                else if (h.vendor != C->props.vendorID || h.device != C->props.deviceID
                         || h.driver != C->props.driverVersion || h.uuid != pcb_uuid4())
                    why = "of another driver build";
                else {
                    payload = (char *)data + sizeof h;
                    n = h.len;
                }
            }
        }
        if (why) {
            /* Another process may already have replaced the file we read.
             * Start empty and let our next successful save publish normally. */
            fprintf(stderr, LOGP "pipeline cache: %s is %s: starting empty\n", path, why);
        }
    }
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = n;
    ci.pInitialData = n ? payload : NULL;
    /* The driver validates its own header (vendor, device, cache UUID) and
     * starts empty when it does not match. */
    if (vkCreatePipelineCache(s_dev, &ci, NULL, &pc) != VK_SUCCESS) {
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        vkCreatePipelineCache(s_dev, &ci, NULL, &pc);
        n = 0;
    }
    free(data);
    {
        /* What the driver kept of the file (it drops one of another driver). */
        size_t kept = 0;
        vkGetPipelineCacheData(s_dev, pc, &kept, NULL);
        s_blob_cold = kept < 64;
        fprintf(stderr, LOGP "pipeline cache: %s (%zu bytes, %zu kept by the driver)\n",
                n ? path : "empty", n, kept);
    }
    if (ok)
        pcache_prune(path);
    return pc;
}

/* ---- the key list and the pre-warm thread ---------------------------------------- */

static int      s_pc_rescan;            /* asked for while one ran */
static uint64_t s_pc_warm[3], s_pc_warm_ns;
static char     s_pc_path[1100], s_pc_ver[256];
static int      s_pc_cold;              /* BO-208: a first build: the manifest brought keys or the driver's cache was empty */
static uint64_t s_pc_hold_ns = 3000000000ull;   /* how long the title may be held for the first pre-warm */

/* Appends a key the ack thread just built. */
static nv2a_pcache *s_gapf;             /* BO-208: gaps.bin: what the render thread had to build */
static void pc_put_(uint32_t type, const void *data, uint32_t len, int gap)
{
    pthread_mutex_lock(&s_pcf_mu);
    int added = s_pcf ? nv2a_pcache_put(s_pcf, type, data, len) : 0;
    if (s_pcf && added < 0) {
        static int said;
        if (!said++)
            XR_ERROR( LOGP "pcache: cannot append; the key list is not written\n");
    }
    if (gap && added > 0 && s_gapf) {
        /* A key the lists lacked when the title needed it: the field's gap in
         * the manifest. A vertex program as its hash only (the microcode is
         * the title's); pcache_keys.py manifest takes the file as it is. */
        if (type == PC_VS) {
            uint64_t h = nv2a_fnv64(data, len, NV2A_FNV64_INIT);
            nv2a_pcache_put(s_gapf, NV2A_PC_MANIFEST_VS, &h, 8);
        } else {
            nv2a_pcache_put(s_gapf, type, data, len);
        }
    }
    pthread_mutex_unlock(&s_pcf_mu);
}

/* The render thread's builds: a gap if the lists had it not. */
static void pc_put(uint32_t type, const void *data, uint32_t len)
{
    pc_put_(type, data, len, 1);
}

/* The seeds of a pre-build: not gaps. */
static void pc_seed(uint32_t type, const void *data, uint32_t len)
{
    pc_put_(type, data, len, 0);
}

/* A module of the tables by its key id, or VK_NULL_HANDLE. s_pc_mu held. */
static VkShaderModule module_by_kid(uint64_t kid, int fragment)
{
    int i;
    if (!fragment) {
        if (kid == PC_VS_PASS)
            return s_vs_pass;
        if (kid == PC_VS_OCC_FF)
            return s_vs_occ_ff;
        for (i = 0; i < VS_MAX; i++)
            if (s_vs[i].used && !s_vs[i].bad && s_vs[i].kid == kid)
                return s_vs[i].mod;
    } else {
        if (kid == PC_FS_BASIC)
            return s_fs_basic;
        for (i = 0; i < s_fs_n; i++)
            if (!s_fs[i].bad && s_fs[i].kid == kid)
                return s_fs[i].mod;
    }
    return VK_NULL_HANDLE;
}

/* BO-208. Builds every key of the list into the ack thread's own tables:
 * first the shaders the list's pipelines use, then the pipelines, then the
 * other shaders (keys seeded from the title's executable or the shipped
 * manifest that nothing drew yet: nobody waits for those), so the ack thread
 * finds them built. With the SPIR-V cache and the driver's pipeline cache
 * warm this is a few lookups; after a driver update, a changed shader
 * generator or a new manifest it is the compiling the ack thread would
 * otherwise do mid-game.
 *
 * Two rounds. Round 0 builds the variant the targets are in now (SDR, or
 * HDR with HDR on) on several threads, and is what the title is held for
 * ("Preparing graphics N of M"). Round 1 builds the other variant, when the
 * display or the system can do HDR at all (pc_hdr_reachable), on one
 * low-priority thread after the game has started, so that switching HDR in
 * the settings later waits for nothing. What the other settings change (the
 * AA modes, sharpening, render scale) is the presenter's and is built at its
 * first frame (fb_present_*.c); the title's own pipelines have one sample
 * and no resolution in their keys. */
typedef struct {
    nv2a_pcache *pc;
    size_t       n;
    uint64_t    *need;
    size_t       nneed;
    int          want_sdr, want_hdr, pass;
    size_t       next;                  /* the next record to take (atomic) */
    uint64_t     nb[3];                 /* built (atomic) */
    uint32_t     done;                  /* records handled (atomic) */
    uint32_t     total;
    int          report;                /* round 0: tell the window */
    int          cold;
} PcJob;

/* The other variant can be reached: the display or the OS can do HDR (the
 * toolkit's nv2a_host_hdr_potential: BO-207 sets it on Windows too) or HDR
 * is on, or a pre-build was told so. */
static int pc_hdr_reachable(void)
{
    const char *ph = recomp_env(RENV_PCACHE_HDR);
    return __atomic_load_n(&s_hdr, __ATOMIC_ACQUIRE) || nv2a_host_hdr_potential() > 1.0f
           || (ph && (*ph == '1' || *ph == '2'));     /* 2: a test of the background round */
}

/* One record of the list for the job's pass, as the single thread did.
 * `parsed` and `glsl` are the calling thread's. */
static void pc_warm_item(PcJob *J, size_t i, NV2AVshProgram *parsed, char *glsl)
{
    nv2a_pcache *pc = J->pc;
    uint64_t *need = J->need;
    size_t nneed = J->nneed, q;
    int pass = J->pass, want_sdr = J->want_sdr, want_hdr = J->want_hdr, v, handled = 0;
    const void *d;
    uint32_t type, len;

    if (!nv2a_pcache_get(pc, i, &type, &d, &len))
        return;
    if (pass == 0 && type == PC_VS) {
        uint64_t kid = vs_kid(d, len);
        for (q = 0; q < nneed && need[q] != kid; q++)
            ;
        if (q == nneed)
            return;                     /* pass 2 */
    }
    if (pass == 0 && (type == PC_FS || type == PC_FS_HDR)) {
        /* Needed when a pipeline names it in either variant. */
        uint64_t k0 = fs_kid(d, len, 0), k1 = fs_kid(d, len, 1);
        for (q = 0; q < nneed && need[q] != k0 && need[q] != k1; q++)
            ;
        if (q == nneed)
            return;                     /* pass 2 */
    }
    if (pass != 1 && type == PC_VS && len >= 16 && len % 16 == 0
            && len <= NV2A_VSH_SLOTS * 16u) {
        uint32_t hash = 2166136261u, k;
        uint16_t inputs = 0;
        VkShaderModule mod;
        VsEntry *e;
        handled = 1;
        for (k = 0; k < len / 4u; k++)      /* nv2a_vsh_program_hash */
            hash = (hash ^ ((const uint32_t *)d)[k]) * 16777619u;
        if (!hash)
            hash = 1;
        pthread_mutex_lock(&s_pc_mu);
        e = vs_find(hash);
        pthread_mutex_unlock(&s_pc_mu);
        if (e || !(mod = vs_build((const uint32_t *)d, (int)(len / 16u), hash, &inputs, parsed,
                                  glsl, 1)))
            goto out;
        pthread_mutex_lock(&s_pc_mu);
        if (vs_find(hash) || !vs_take(hash, vs_kid(d, len), mod, inputs))
            e = NULL;                   /* the ack thread was first, or the table is full */
        else
            e = s_vs, __atomic_fetch_add(&J->nb[PC_VS], 1, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&s_pc_mu);
        if (!e)
            vkDestroyShaderModule(s_dev, mod, NULL);
    } else if (pass != 1 && (type == PC_FS || type == PC_FS_HDR)
               && len == sizeof(NV2ACombinerState)) {
        handled = 1;
        for (v = type == PC_FS_HDR; v < 2; v++) {
            NV2ACombinerState st;
            VkShaderModule mod;
            uint32_t hash;
            FsEntry *e;
            if (!(v ? want_hdr : want_sdr))
                continue;
            memcpy(&st, d, sizeof st);
            hash = fnv(&st, sizeof st);
            if (v)
                hash ^= 0x48445200u;    /* as fs_select */
            pthread_mutex_lock(&s_pc_mu);
            e = fs_find(hash, &st, v);
            pthread_mutex_unlock(&s_pc_mu);
            if (e || !(mod = fs_build(&st, hash, glsl, 1, v)))
                continue;
            pthread_mutex_lock(&s_pc_mu);
            if (fs_find(hash, &st, v) || !fs_take(hash, &st, mod, v))
                e = NULL;
            else
                e = s_fs, __atomic_fetch_add(&J->nb[PC_FS], 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&s_pc_mu);
            if (!e)
                vkDestroyShaderModule(s_dev, mod, NULL);
        }
    } else if (pass == 1 && type == PC_PSO && len == sizeof(PsoDisk)) {
        handled = 1;
        for (v = 0; v < 3; v++) {
            PsoDisk dk;
            PsoKey k;
            VkPipeline p;
            uint32_t at;
            int found, full;
            memcpy(&dk, d, sizeof dk);
            if (dk.depth & 2u) {
                /* A half-float target's, recorded so. */
                if (v || !want_hdr)
                    continue;
            } else if (!v) {
                /* SDR's, or (its fs an HDR variant) an 8-bit
                 * target's with HDR on, recorded so. */
                if (!want_sdr && !want_hdr)
                    continue;
            } else {
                /* BO-110: the same pipeline with the HDR variant of
                 * its combiners, on a half-float target (v 1) or an
                 * 8-bit one (v 2: the small 2D targets, rt_format). */
                if (!want_hdr)
                    continue;
                if (v == 1)
                    dk.depth |= 2u;
                if (dk.fs != PC_FS_BASIC)
                    dk.fs = fs_kid_hdr_of(dk.fs);
                else if (v == 2)
                    continue;           /* fs_basic on 8-bit: the SDR record itself */
            }
            memset(&k, 0, sizeof k);
            pthread_mutex_lock(&s_pc_mu);
            k.vs = (uint64_t)(uintptr_t)module_by_kid(dk.vs, 0);
            k.fs = (uint64_t)(uintptr_t)module_by_kid(dk.fs, 1);
            k.nf4 = dk.nf4;
            k.topo = dk.topo;
            k.depth = dk.depth;
            k.wmask = dk.wmask;
            memcpy(k.blend, dk.blend, sizeof k.blend);
            found = 1;
            full = 0;
            if (k.vs && k.fs && dk.nf4 <= NV2A_VS_MAX_INPUTS) {
                (void)pso_slot(&k, &found);
                full = s_pso_n + 1 >= PSO_CAP * 3 / 4;
            }
            pthread_mutex_unlock(&s_pc_mu);
            if (found || full || !(p = pipeline_new(&k, 1)))
                continue;
            pthread_mutex_lock(&s_pc_mu);
            at = pso_slot(&k, &found);
            if (!found) {
                s_pso[at].k = k;
                s_pso[at].p = p;
                s_pso[at].used = 1;
                s_pso_n++;
                __atomic_fetch_add(&J->nb[PC_PSO], 1, __ATOMIC_RELAXED);
            }
            pthread_mutex_unlock(&s_pc_mu);
            if (found)                  /* the ack thread was first */
                vkDestroyPipeline(s_dev, p, NULL);
        }
    }
out:
    if (handled && J->report) {
        uint32_t dn = __atomic_add_fetch(&J->done, 1, __ATOMIC_RELAXED);
        nv2a_pcache_stat_hold(dn > J->total ? J->total : dn, J->total, J->cold);
    }
}

/* One of the threads of a pass: takes records until none are left. */
static void *pc_worker(void *arg)
{
    PcJob *J = (PcJob *)arg;
    NV2AVshProgram *parsed = (NV2AVshProgram *)malloc(sizeof *parsed);
    char *glsl = (char *)malloc(65536);
    if (parsed && glsl) {
        size_t i;
        while ((i = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED)) < J->n
               && !__atomic_load_n(&s_pc_stop, __ATOMIC_ACQUIRE))
            pc_warm_item(J, i, parsed, glsl);
    }
    free(parsed);
    free(glsl);
    return NULL;
}

/* A pass over the list on `threads` threads (this one is one of them). */
static void pc_run_pass(PcJob *J, int threads)
{
    pthread_t th[8];
    int t, started = 0;
    J->next = 0;
    if (threads > 8)
        threads = 8;
    for (t = 1; t < threads; t++)
        if (pthread_create(&th[started], NULL, pc_worker, J) == 0)
            started++;
    pc_worker(J);
    for (t = 0; t < started; t++)
        pthread_join(th[t], NULL);
}

static int pc_thread_count(void)
{
    long e = recomp_env_int(RENV_PCACHE_THREADS, 0);
    int n = nv2a_pcache_cpu_count() - 2;
    if (e > 0)
        return e > 8 ? 8 : (int)e;
    return n < 1 ? 1 : n > 4 ? 4 : n;
}

static void *pc_prewarm(void *arg)
{
    (void)arg;
    do {
        nv2a_pcache *pc;
        size_t n, i, nneed;
        uint64_t t0 = now_ns(), nb[3] = {0, 0, 0}, *need;
        uint32_t listed[3] = {0, 0, 0};
        int pass, hdr, round, rounds;
        PcJob J;

        __atomic_store_n(&s_pc_rescan, 0, __ATOMIC_RELEASE);
        /* The list as it is on disk now (a pre-build may have appended to it
         * since the last pass). The ack thread's puts wait for the reopen. */
        pthread_mutex_lock(&s_pcf_mu);
        if (s_pcf) {
            char msg[256];
            nv2a_pcache_close(s_pcf);
            s_pcf = nv2a_pcache_open(s_pc_path, s_pc_ver, msg, sizeof msg);
        }
        pc = s_pcf;
        pthread_mutex_unlock(&s_pcf_mu);
        nvk_glsl_reload();
        n = nv2a_pcache_count(pc);
        for (i = 0; i < n; i++) {
            const void *d;
            uint32_t type, len;
            if (nv2a_pcache_get(pc, i, &type, &d, &len) && type <= PC_FS_HDR)
                listed[type == PC_FS_HDR ? PC_FS : type]++;
        }
        nv2a_pcache_stat_open(s_pc_path, listed);
        /* The shader ids the list's pipelines name. */
        need = (uint64_t *)malloc((listed[PC_PSO] ? listed[PC_PSO] : 1) * 2 * sizeof *need);
        nneed = 0;
        for (i = 0; need && i < n; i++) {
            const void *d;
            uint32_t type, len;
            if (nv2a_pcache_get(pc, i, &type, &d, &len) && type == PC_PSO
                    && len == sizeof(PsoDisk) && nneed + 2 <= (size_t)listed[PC_PSO] * 2) {
                memcpy(&need[nneed], d, 16);            /* PsoDisk's vs, fs */
                nneed += 2;
            }
        }
        memset(&J, 0, sizeof J);
        J.pc = pc;
        J.n = n;
        J.need = need;
        J.nneed = nneed;
        J.total = listed[0] + listed[1] + listed[2];
        J.cold = s_pc_cold;
        /* BO-110, BO-208: the variants. Round 0: SDR while the targets are
         * SDR; HDR while they are half float (the HDR variant of every SDR
         * key is derived), and beside SDR in a pre-build that was told the
         * display can show HDR (RECOMP_PCACHE_HDR=1). Round 1, when HDR can
         * be reached at all: the other one. */
        hdr = __atomic_load_n(&s_hdr, __ATOMIC_ACQUIRE);
        {
            const char *ph = recomp_env(RENV_PCACHE_HDR);
            J.want_hdr = hdr || (ph && *ph == '1');
            J.want_sdr = !hdr;
        }
        /* Round 1 is decided after round 0: the presenter publishes the
         * display's HDR potential (Windows: BO-207) when its swapchain is
         * made, which can be after this thread started. */
        rounds = need && !(J.want_hdr && J.want_sdr) ? 2 : 1;
        for (round = 0; round < rounds && need; round++) {
            if (round) {
                if (!pc_hdr_reachable()) {
                    rounds = 1;
                    break;
                }
                nv2a_pcache_lower_priority();
                J.want_sdr = hdr;
                J.want_hdr = !hdr;
                J.report = 0;
                memset(J.nb, 0, sizeof J.nb);
                fprintf(stderr, LOGP "pcache: building the %s variants in the background"
                        " at %.2f s\n", hdr ? "SDR" : "HDR", (double)(now_ns() - s_t0_ns) / 1e9);
            } else {
                J.report = __atomic_load_n(&s_pc_warm_urgent, __ATOMIC_ACQUIRE);
            }
            for (pass = 0; pass < 3 && !__atomic_load_n(&s_pc_stop, __ATOMIC_ACQUIRE); pass++) {
                if (pass == 2 && !round)    /* the pipelines are in: nobody waits now */
                    __atomic_store_n(&s_pc_warm_urgent, 0, __ATOMIC_RELEASE);
                J.pass = pass;
                pc_run_pass(&J, round ? 1 : pc_thread_count());
            }
            for (i = 0; i < 3; i++)
                nb[i] += J.nb[i];
            if (!round && J.report)
                nv2a_pcache_stat_hold(J.total, J.total, J.cold);
            if (!round) {
                nv2a_pcache_stat_warm_ms((uint32_t)((now_ns() - t0) / 1000000ull));
                fprintf(stderr, LOGP "pcache: pre-warmed %llu vs, %llu fs, %llu pipelines of %u/%u/%u"
                        " on disk in %.0f ms on %d threads (done at %.2f s)\n",
                        (unsigned long long)nb[PC_VS], (unsigned long long)nb[PC_FS],
                        (unsigned long long)nb[PC_PSO], listed[0], listed[1], listed[2],
                        (double)(now_ns() - t0) / 1e6, pc_thread_count(),
                        (double)(now_ns() - s_t0_ns) / 1e9);
                __atomic_store_n(&s_pc_warm_urgent, 0, __ATOMIC_RELEASE);
                /* The title's variant is in: the pipeline cache goes to disk
                 * now, not after the background round. */
                __atomic_store_n(&s_pc_save, 1, __ATOMIC_RELEASE);
            }
        }
        free(need);
        for (i = 0; i < 3; i++)
            s_pc_warm[i] += nb[i];
        s_pc_warm_ns += now_ns() - t0;
        if (rounds > 1)
            fprintf(stderr, LOGP "pcache: both variants built: %llu vs, %llu fs, %llu pipelines"
                    " in all (done at %.2f s)\n", (unsigned long long)nb[PC_VS],
                    (unsigned long long)nb[PC_FS], (unsigned long long)nb[PC_PSO],
                    (double)(now_ns() - s_t0_ns) / 1e9);
    } while (__atomic_load_n(&s_pc_rescan, __ATOMIC_ACQUIRE)
             && !__atomic_load_n(&s_pc_stop, __ATOMIC_ACQUIRE));
    __atomic_store_n(&s_pc_warm_urgent, 0, __ATOMIC_RELEASE);
    nv2a_pcache_stat_warming(0);
    __atomic_store_n(&s_pc_warming, 0, __ATOMIC_RELEASE);
    /* What a pre-build made is on disk for the next start. */
    __atomic_store_n(&s_pc_save, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Starts the pre-warm thread, or has the one running go round again.
 * `first`: the one the backend starts with, whose pipelines the ack thread
 * may wait for (pc_wait_more): 3 s, or on a cold start (the manifest brought
 * keys, or the driver's cache was empty) as long as the build takes, to a
 * cap. */
static void pc_warm_begin(int first)
{
    pthread_t th;
    __atomic_store_n(&s_pc_rescan, 1, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&s_pc_warming, 1, __ATOMIC_ACQ_REL))
        return;
    nv2a_pcache_stat_warming(1);
    if (first) {
        s_pc_hold_t0 = now_ns();
        __atomic_store_n(&s_pc_wait_until, now_ns() + s_pc_hold_ns, __ATOMIC_RELEASE);
        __atomic_store_n(&s_pc_warm_urgent, 1, __ATOMIC_RELEASE);
    }
    if (pthread_create(&th, NULL, pc_prewarm, NULL) == 0) {
        pthread_detach(th);
    } else {
        __atomic_store_n(&s_pc_warm_urgent, 0, __ATOMIC_RELEASE);
        nv2a_pcache_stat_warming(0);
        __atomic_store_n(&s_pc_warming, 0, __ATOMIC_RELEASE);
    }
}

/* nv2a_pcache_rescan: the list gained keys (a pre-build in another process). */
static void pc_warm_start(void)
{
    pc_warm_begin(0);
}

static void pc_start(void)
{
    const char *tr = recomp_env(RENV_PCACHE_TRACE);
    char dir[1024], msg[256];

    if (tr) {
        s_pc_trace = 1;
        if (strcmp(tr, "1") != 0) {
            if ((s_pc_csv = fopen(tr, "w")) != NULL)
                fprintf(s_pc_csv, "flip,t_ms,interval_ms,ack_compiles,ack_compile_ms\n");
            else
                XR_ERROR( LOGP "pcache: cannot write %s\n", tr);
        }
    }
    if (!nvk_cache_dir(dir, sizeof dir)) {
        fprintf(stderr, LOGP "pcache: no disk cache (render.shader_cache)\n");
        return;
    }
    snprintf(s_pc_path, sizeof s_pc_path, "%s/vk_pipelines.bin", dir);
    /* What the keys mean, not the build (nv2a_pcache.h): a rebuild keeps
     * the list. Raise the number when a key changes meaning at its size. */
    snprintf(s_pc_ver, sizeof s_pc_ver, "vk pipelines 1; PsoDisk %zu; NV2ACombinerState %zu;"
             " vsh slots %d", sizeof(PsoDisk), sizeof(NV2ACombinerState),
             (int)NV2A_VSH_SLOTS);
    s_pcf = nv2a_pcache_open(s_pc_path, s_pc_ver, msg, sizeof msg);
    fprintf(stderr, LOGP "pcache: %s: %s\n", s_pc_path, msg);
    if (!s_pcf)
        return;
    {
        uint32_t none[3] = {0, 0, 0};
        nv2a_pcache_stat_open(s_pc_path, none);
    }
    {
        char gp[1100], gv[300], gm[128];
        snprintf(gp, sizeof gp, "%s/gaps_vulkan.bin", dir);
        snprintf(gv, sizeof gv, "%s; gaps", s_pc_ver);
        s_gapf = nv2a_pcache_open(gp, gv, gm, sizeof gm);
    }
    nv2a_pcache_set_rescan(pc_warm_start);
    nv2a_pcache_set_seed(pc_seed);
    {
        /* BO-208: the shipped manifest's keys join the list; a first build
         * (it brought keys, or the driver's cache is empty) holds the title
         * for its pipelines behind "Preparing graphics N/M". */
        nv2a_pcache_manifest_stat ms;
        uint32_t added = nv2a_pcache_manifest_apply(s_pcf, "vulkan", s_pc_ver, &ms);
        long hold = recomp_env_int(RENV_PCACHE_HOLD_S, 180);
        s_pc_cap_ns = (uint64_t)(hold < 3 ? 3 : hold) * 1000000000ull;
        s_pc_cold = (added > 0 || s_blob_cold) && (added > 64 || nv2a_pcache_count(s_pcf) > 64);
        s_pc_hold_ns = s_pc_cold ? (uint64_t)(hold < 3 ? 3 : hold) * 1000000000ull
                                 : 3000000000ull;
        fprintf(stderr, LOGP "pcache: %s start (%u keys new from the manifest, driver cache %s),"
                " the title may be held up to %llu s\n", s_pc_cold ? "cold" : "warm", added,
                s_blob_cold ? "empty" : "kept", (unsigned long long)(s_pc_hold_ns / 1000000000ull));
    }
    if (nv2a_pcache_count(s_pcf) || s_pc_cold)
        pc_warm_begin(1);
}

/* At every flip: the CSV line. */
static void pc_flip(uint64_t flip)
{
    static uint64_t last;
    uint64_t t, n, ns;
    if (!s_pc_csv)
        return;
    t = now_ns();
    pthread_mutex_lock(&s_pc_mu);
    n = s_cs.rt_flip_n;
    ns = s_cs.rt_flip_ns;
    s_cs.rt_flip_n = s_cs.rt_flip_ns = 0;
    pthread_mutex_unlock(&s_pc_mu);
    fprintf(s_pc_csv, "%llu,%.3f,%.3f,%llu,%.3f\n", (unsigned long long)flip,
            (double)(t - s_t0_ns) / 1e6, last ? (double)(t - last) / 1e6 : 0.0,
            (unsigned long long)n, (double)ns / 1e6);
    if ((flip % 60) == 0)
        fflush(s_pc_csv);
    last = t;
}

/* The present log's pipeline-cache line (the Metal backend's, field for field). */
static void pc_log(uint64_t presents)
{
    int i, nv = 0;
    pthread_mutex_lock(&s_pc_mu);
    for (i = 0; i < VS_MAX; i++)
        nv += s_vs[i].used;
    fprintf(stderr, LOGP "pcache at present #%llu: cached %d vs, %d fs, %u pipelines;"
            " ack-thread compiles %llu vs + %llu fs + %llu pipelines in %.1f ms (max %.1f,"
            " %llu in the first 10 s); pre-warm %llu + %llu + %llu in %.1f ms (%s);"
            " start-up waits %llu, %.1f ms\n",
            (unsigned long long)presents, nv, s_fs_n, s_pso_n,
            (unsigned long long)s_cs.n[0][PC_VS], (unsigned long long)s_cs.n[0][PC_FS],
            (unsigned long long)s_cs.n[0][PC_PSO],
            (double)(s_cs.ns[0][0] + s_cs.ns[0][1] + s_cs.ns[0][2]) / 1e6, s_cs.rt_max_ms,
            (unsigned long long)s_cs.rt_10s,
            (unsigned long long)s_cs.n[1][PC_VS], (unsigned long long)s_cs.n[1][PC_FS],
            (unsigned long long)s_cs.n[1][PC_PSO],
            (double)(s_cs.ns[1][0] + s_cs.ns[1][1] + s_cs.ns[1][2]) / 1e6,
            __atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE) ? "running" : "done",
            (unsigned long long)s_pc_waits, (double)s_pc_wait_ns / 1e6);
    pthread_mutex_unlock(&s_pc_mu);
}

/* ---- init ---------------------------------------------------------------------- */

static int init(void)
{
    static int tried;
    char err[256] = "";
    VkSemaphoreTypeCreateInfo st;
    VkSemaphoreCreateInfo sci;
    VkDescriptorSetLayoutBinding b0[3], b1[4];
    VkDescriptorSetLayoutCreateInfo dl;
    VkPipelineLayoutCreateInfo pl;
    int i;

    if (tried)
        return !s_failed;
    tried = 1;
    s_failed = 1;

    {   /* BO-110: HDR asked for (graphics.hdr where the display can, or
         * RECOMP_DEBUG=hdr), A/B and the scene bound for tests. */
        const char *e = recomp_env(RENV_HDR), *a = recomp_env(RENV_HDR_AB),
                   *h = recomp_env(RENV_HDR_HI);
        int dbg = e && *e && strcmp(e, "0") != 0;
        s_hdr_ab = dbg && a ? atoi(a) : 0;
        if (h && atof(h) >= 1.0)
            s_hdr_hi = (float)atof(h);
        s_hdr = dbg || nv2a_host_hdr_active();
        nv2a_texrep_set_hdr(s_hdr);     /* BO-203: the title's HDR pictures */
        if (s_hdr)
            fprintf(stderr, LOGP "HDR (BO-110): half-float targets, scene bound %.1f%s\n",
                    s_hdr_hi, s_hdr_ab ? ", A/B" : "");
    }
    s_win = xbox_FramebufferWindowVulkan();
    C = nvk_core_get();
    if (!C)
        C = nvk_core_init(NULL, 0, NULL, NULL, err, sizeof err);
    if (!C) {
        fprintf(stderr, LOGP "no Vulkan device: %s\n", err);
        return 0;
    }
    if (!s_win && C->surface) {
        /* The window made the device but takes no slots (readback). */
        s_win = 0;
    }
    s_preview.edges = preview_flag("AMPED_TEST_FSR_EDGES");
    const unsigned groups = amped_alpine_groups();
    const int slopes = (groups & ALPINE_SLOPES) != 0;
    s_preview.pines = slopes || preview_flag("AMPED_TEST_PINE_LIGHT");
    s_preview.rime = s_preview.pines && alpine_option(ALPINE_SLOPES,"AMPED_TEST_ALPINE_RIME");
    s_preview.treeline = s_preview.rime && alpine_option(ALPINE_SLOPES,"AMPED_TEST_ALPINE_TREELINE");
    s_preview.shutter = alpine_option(ALPINE_MATERIALS,"AMPED_TEST_ALPINE_SHUTTER");
    s_preview.frost_fade = s_preview.treeline && alpine_option(ALPINE_SLOPES,"AMPED_TEST_ALPINE_FROST_FADE");
    s_preview.snow_pine = s_preview.frost_fade && alpine_option(ALPINE_SLOPES,"AMPED_TEST_ALPINE_SNOW_PINE");
    s_preview.mips = slopes || preview_flag("AMPED_TEST_SLOPE_MIPS");
    s_preview.snow = alpine_option(ALPINE_SLOPES,"AMPED_TEST_ALPINE_SNOW");
    s_preview.drifts = s_preview.snow && alpine_option(ALPINE_MATERIALS,"AMPED_TEST_ALPINE_DRIFTS");
    s_preview.shadow = slopes || preview_flag("AMPED_TEST_CONTACT");
    s_preview.powder = (groups & ALPINE_MATERIALS) || preview_flag("AMPED_TEST_POWDER_RIM");
    s_preview.sampler = preview_flag("AMPED_TEST_SAMPLER_CACHE");
    s_dev = C->dev;
    drs_init();
    if (s_drs.policy.target) tq_init();
    s_max_dim = C->props.limits.maxImageDimension2D;
    if (s_max_dim > 16384u)
        s_max_dim = 16384u;
    s_ubo_align = C->props.limits.minUniformBufferOffsetAlignment;
    if (s_ubo_align < 16)
        s_ubo_align = 16;
    {
        const char *e = recomp_env(RENV_VK_FRAMES);
        s_frames = (e && atoi(e) == 1) ? 1 : FRAMES_MAX;
    }

    memset(&st, 0, sizeof st);
    st.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    st.initialValue = 0;
    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    sci.pNext = &st;
    if (vkCreateSemaphore(s_dev, &sci, NULL, &s_timeline) != VK_SUCCESS) {
        XR_ERROR( LOGP "timeline semaphore failed\n");
        return 0;
    }
    for (i = 0; i < s_frames; i++) {
        VkCommandPoolCreateInfo cp;
        memset(&cp, 0, sizeof cp);
        cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cp.queueFamilyIndex = C->qfam;
        if (!poll_ok()) {
            VkFenceCreateInfo fci;
            memset(&fci, 0, sizeof fci);
            fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (vkCreateFence(s_dev, &fci, NULL, &s_fr[i].fence) != VK_SUCCESS)
                s_fr[i].fence = VK_NULL_HANDLE;
        }
        if (vkCreateCommandPool(s_dev, &cp, NULL, &s_fr[i].pool) != VK_SUCCESS) {
            XR_ERROR( LOGP "command pool failed\n");
            return 0;
        }
    }

    /* Rings, per frame: vertices as Metal's (16 MB), indices for the
     * largest batch the walker accepts, uniforms for some thousands of
     * draws, staging for a frame's uploads. */
    s_ring_size[RING_VB] = 16u << 20;
    s_ring_size[RING_IB] = (VkDeviceSize)NV_MAX_INDICES * 3u * 4u;
    s_ring_size[RING_UB] = 16u << 20;
    s_ring_size[RING_UP] = 48u << 20;
    {
        static const VkBufferUsageFlags use[RING_N] = {
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        };
        for (i = 0; i < RING_N; i++)
            if (!nvk_buffer_new(&s_ring[i], s_ring_size[i] * s_frames, use[i],
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                i == RING_UP ? 0 : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                XR_ERROR( LOGP "ring buffer %d failed\n", i);
                return 0;
            }
    }

    /* Set 0: the three constant blocks, dynamic offsets into the uniform
     * ring. Set 1: four combined image samplers. */
    memset(b0, 0, sizeof b0);
    for (i = 0; i < 3; i++) {
        b0[i].binding = (uint32_t)i;
        b0[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        b0[i].descriptorCount = 1;
        b0[i].stageFlags = i == 2 ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    }
    memset(b1, 0, sizeof b1);
    for (i = 0; i < 4; i++) {
        b1[i].binding = (uint32_t)i;
        b1[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b1[i].descriptorCount = 1;
        b1[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    memset(&dl, 0, sizeof dl);
    dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl.bindingCount = 3;
    dl.pBindings = b0;
    if (vkCreateDescriptorSetLayout(s_dev, &dl, NULL, &s_dsl[0]) != VK_SUCCESS)
        return 0;
    dl.bindingCount = 4;
    dl.pBindings = b1;
    if (vkCreateDescriptorSetLayout(s_dev, &dl, NULL, &s_dsl[1]) != VK_SUCCESS)
        return 0;
    memset(&pl, 0, sizeof pl);
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 2;
    pl.pSetLayouts = s_dsl;
    if (vkCreatePipelineLayout(s_dev, &pl, NULL, &s_playout) != VK_SUCCESS)
        return 0;
    {
        VkDescriptorPoolSize ps;
        VkDescriptorPoolCreateInfo pi;
        VkDescriptorSetAllocateInfo ai;
        VkDescriptorBufferInfo bi[3];
        VkWriteDescriptorSet w[3];
        static const uint32_t range[3] = { VS_C_BYTES, sizeof(struct nv2a_vp_consts),
                                           sizeof(VkPsConsts) };
        ps.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        ps.descriptorCount = 3;
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pi.maxSets = 1;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        if (vkCreateDescriptorPool(s_dev, &pi, NULL, &s_set0_pool) != VK_SUCCESS)
            return 0;
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = s_set0_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &s_dsl[0];
        if (vkAllocateDescriptorSets(s_dev, &ai, &s_set0) != VK_SUCCESS)
            return 0;
        for (i = 0; i < 3; i++) {
            bi[i].buffer = s_ring[RING_UB].buf;
            bi[i].offset = 0;
            bi[i].range = range[i];
            memset(&w[i], 0, sizeof w[i]);
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = s_set0;
            w[i].dstBinding = (uint32_t)i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w[i].pBufferInfo = &bi[i];
        }
        vkUpdateDescriptorSets(s_dev, 3, w, 0, NULL);
    }
    {
        /* Occlusion queries, reset from the host (hostQueryReset). */
        VkPhysicalDeviceFeatures f;
        VkPhysicalDeviceVulkan12Features f12;
        VkPhysicalDeviceFeatures2 f2;
        memset(&f12, 0, sizeof f12);
        f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        memset(&f2, 0, sizeof f2);
        f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2.pNext = &f12;
        vkGetPhysicalDeviceFeatures2(C->phys, &f2);
        f = f2.features;
        s_qprecise = f.occlusionQueryPrecise ? 1 : 0;
        if (f12.hostQueryReset) {
            VkQueryPoolCreateInfo qi;
            memset(&qi, 0, sizeof qi);
            qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qi.queryType = VK_QUERY_TYPE_OCCLUSION;
            qi.queryCount = VIS_SLOTS;
            if (vkCreateQueryPool(s_dev, &qi, NULL, &s_vkq) != VK_SUCCESS)
                s_vkq = VK_NULL_HANDLE;
        }
    }
    s_pso = calloc(PSO_CAP, sizeof *s_pso);
    s_fs = (FsEntry *)calloc(FS_MAX, sizeof *s_fs);
    if (!s_pso || !s_fs)
        return 0;
    s_pcache = pcache_load();
    s_vs_pass = module_from_glsl(NVK_STAGE_VERTEX, s_vs_pass_glsl, "vs_pass");
    s_fs_basic = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_basic_glsl, "fs_basic");
    if (!s_vs_pass || !s_fs_basic) {
        XR_ERROR( LOGP "base shaders failed\n");
        return 0;
    }
    pc_start();
    if (!solid_texture(&s_black, 0xFF000000u) || !solid_texture(&s_magenta, NV2A_TEX_MAGENTA)
            || !solid_texture(&s_clear, 0x00000000u)) {
        XR_ERROR( LOGP "base textures failed\n");
        return 0;
    }
    atexit(at_exit_save);
    fprintf(stderr, LOGP "backend up on %s: %d frames in flight, present %s, write-back %s,"
            " occlusion %s%s, GPU progress %s\n", C->name, s_frames,
            s_win ? "window slots" : C->surface ? "texture readback" : "headless",
            wb_always() ? "every flip" : "on demand",
            s_vkq ? "queries" : "fixed", s_qprecise ? " (precise)" : "",
            poll_ok() ? "polled (timeline semaphore)" : "from a fence per frame (vk_poll=0)");
    s_failed = 0;
#if !defined(__ANDROID__)
    {
        /* BO-245: graphics.texture_upscale where the device writes the
         * formats it needs from compute and blits between them (every
         * desktop driver; Android stays off, no measurement there). */
        VkFormatProperties f8, f16, fb;
        vkGetPhysicalDeviceFormatProperties(C->phys, VK_FORMAT_R8G8B8A8_UNORM, &f8);
        vkGetPhysicalDeviceFormatProperties(C->phys, VK_FORMAT_R16G16B16A16_SFLOAT, &f16);
        vkGetPhysicalDeviceFormatProperties(C->phys, RT_FORMAT, &fb);
        nv2a_texup_set_supported(
            (f8.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)
            && (f8.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)
            && (f16.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)
            && (fb.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)
            && (fb.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT));
    }
#endif
    /* graphics.ui_scale switched on in the overlay: the loaded 2D textures
     * are prepared while the title is held (scale_prepare_loaded). */
    xbox_HostPauseIdleFn(scale_prepare_loaded);
    return 1;
}

/* ---- flip ----------------------------------------------------------------------- */

static void flip_log(uint32_t surface_offset, RenderTarget *rt)
{
    static int on = -1;
    static uint64_t p_draws, p_prog, p_skip, p_cull, p_clears, p_tex, p_up,
                    p_chg, p_re, p_fl, p_occ, p_vis, p_late, p_super, p_sync, p_ovf;
    if (on < 0)
        on = recomp_env(RENV_FLIP_LOG) != NULL;
    if (!on)
        return;
    fprintf(stderr, "[VULKAN] flip %llu batches %llu prog %llu skipped %llu"
            " culled %llu clears %llu tex %llu uploads %llu changed %llu rehash %llu"
            " flushes %llu occ %llu (visible %llu, pending %d, late %llu, superseded %llu,"
            " sync %llu us, slot overflow %llu) present 0x%08X walker 0x%08X shown %ux%u\n",
            (unsigned long long)s_presents,
            (unsigned long long)(s_draws - p_draws),
            (unsigned long long)(s_draws_prog - p_prog),
            (unsigned long long)(s_draws_skipped - p_skip),
            (unsigned long long)(s_draws_culled - p_cull),
            (unsigned long long)(s_clears - p_clears),
            (unsigned long long)(s_draws_tex - p_tex),
            (unsigned long long)(s_tex_uploads - p_up),
            (unsigned long long)(s_tex_changed - p_chg),
            (unsigned long long)(s_tex_rehash - p_re),
            (unsigned long long)(s_flushes - p_fl),
            (unsigned long long)(s_occ.reports - p_occ),
            (unsigned long long)(s_occ.vis - p_vis), s_occ.npend,
            (unsigned long long)(s_occ.late - p_late),
            (unsigned long long)(s_occ.super - p_super),
            (unsigned long long)(s_occ.sync_us - p_sync),
            (unsigned long long)(s_occ_ovf - p_ovf),
            rt ? rt->offset : 0, surface_offset, rt ? s_shown_w : 0, rt ? s_shown_h : 0);
    p_occ = s_occ.reports; p_vis = s_occ.vis; p_late = s_occ.late;
    p_super = s_occ.super; p_sync = s_occ.sync_us; p_ovf = s_occ_ovf;
    p_draws = s_draws; p_prog = s_draws_prog; p_skip = s_draws_skipped;
    p_cull = s_draws_culled; p_clears = s_clears; p_tex = s_draws_tex;
    p_up = s_tex_uploads; p_chg = s_tex_changed; p_re = s_tex_rehash;
    p_fl = s_flushes;
}

/* vk_frame: the file and the timestamp pool, at the first flip. */
static void vf_open(void)
{
    static int tried;
    const char *path;
    if (tried)
        return;
    tried = 1;
    path = recomp_env(RENV_VK_FRAME);
    if (!path || !*path || !strcmp(path, "0") || !strcmp(path, "1"))
        return;
    s_vf_out = fopen(path, "w");
    if (!s_vf_out) {
        fprintf(stderr, LOGP "vk_frame: cannot write %s\n", path);
        return;
    }
    if (C->timestamp_bits && C->props.limits.timestampPeriod > 0.0f) {
        VkQueryPoolCreateInfo qi;
        memset(&qi, 0, sizeof qi);
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = VF_RING * 2 * VF_TS;
        if (vkCreateQueryPool(s_dev, &qi, NULL, &s_vf_qp) != VK_SUCCESS)
            s_vf_qp = VK_NULL_HANDLE;
        else
            vkResetQueryPool(s_dev, s_vf_qp, 0, VF_RING * 2 * VF_TS);
    }
    fprintf(s_vf_out, "present,flip,t_ms,draws,passes,p_clear,p_load,p_resumed,p_empty,"
            "p_maxdraws,rt_switch,zload,zresumed,s_flip,s_ready,s_report,s_poll,s_ring,"
            "s_sampler,s_readback,s_batch,submit_ms,submit_max_ms,qlock_ms,polls,poll_ms,"
            "poll_max_ms,waits,wait_ms,qres,qres_ms,endpass_ms,f_total,f_back,f_copy,"
            "f_submit,f_pub,f_adv,ready_done,g_n,g_first_ms,g_last_ms,g_active_ms,"
            "d_main,d_square,d_other,g_first_tick,g_last_tick,g_expected_pairs,s_draw_split\n");
    path = recomp_env(RENV_VK_BATCH_TRACE);
    if (s_vf_qp && path && *path && strcmp(path, "1"))
        s_batch_out = fopen(path, "w");
    if (s_batch_out)
        fprintf(s_batch_out, "present,flip,batch,reason,draws,commands,record_ns,flush_ns,"
                "submit_ns,submit_end_ns,lock_ns,deferred_report_ns,record_cpu_ns,"
                "flush_cpu_ns,record_wait_ns,gpu_begin,gpu_end\n");
    memset(s_vfr, 0, sizeof s_vfr);
    s_vf = &s_vfr[0];
    fprintf(stderr, LOGP "vk_frame: one line per flip into %s (GPU timestamps %s)\n", path,
            s_vf_qp ? "on" : "not available");
}

/* The frame just presented is closed; the one VF_LAG flips back is written
 * with its GPU times, and the next slot is made ready. */
static void vf_flip(void)
{
    static uint64_t g0;
    VkFrameRec *done = s_vf, *w;
    int idx = (int)(s_vf - s_vfr), wi = (idx + VF_RING - VF_LAG) % VF_RING, k;
    int ni = (idx + 1) % VF_RING;

    done->present = s_presents;
    done->flip = nv2a_pb_gpu_state()->flips;
    done->t_ns = now_ns();
    w = &s_vfr[wi];
    if (w->t_ns) {
        uint64_t ts[2 * VF_TS][2], first_tick = 0, last_tick = 0;
        double per = (double)C->props.limits.timestampPeriod * 1e-6, first = 0, last = 0,
               act = 0;
        uint32_t n = 0;
        memset(ts, 0, sizeof ts);
        if (s_vf_qp && w->nts
                && vkGetQueryPoolResults(s_dev, s_vf_qp, (uint32_t)(wi * 2 * VF_TS), 2 * w->nts,
                                         sizeof ts, ts, sizeof ts[0], VK_QUERY_RESULT_64_BIT
                                         | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) >= 0) {
            for (k = 0; k < (int)w->nts; k++) {
                if (!ts[2 * k][1] || !ts[2 * k + 1][1])
                    continue;
                if (!g0)
                    g0 = ts[2 * k][0];
                if (!n) {
                    first_tick = ts[2 * k][0];
                    first = (double)(int64_t)(ts[2 * k][0] - g0) * per;
                }
                last_tick = ts[2 * k + 1][0];
                last = (double)(int64_t)(ts[2 * k + 1][0] - g0) * per;
                act += (double)(int64_t)(ts[2 * k + 1][0] - ts[2 * k][0]) * per;
                n++;
                if (s_batch_out && w->batch[k].submit) {
                    const VkBatchRec *b = &w->batch[k];
                    fprintf(s_batch_out, "%llu,%u,%d,%s,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                            (unsigned long long)w->present, w->flip, k, s_flush_reason[b->reason],
                            b->draws, b->commands, (unsigned long long)b->record,
                            (unsigned long long)b->flush, (unsigned long long)b->submit,
                            (unsigned long long)b->submit_end, (unsigned long long)b->lock,
                            (unsigned long long)b->report_deferred, (unsigned long long)b->record_cpu,
                            (unsigned long long)b->flush_cpu, (unsigned long long)b->record_wait,
                            (unsigned long long)ts[2 * k][0], (unsigned long long)ts[2 * k + 1][0]);
                }
            }
        }
        fprintf(s_vf_out, "%llu,%u,%.3f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,"
                "%.3f,%.3f,%.3f,%u,%.3f,%.3f,%u,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
                "%.3f,%u,%u,%.3f,%.3f,%.3f,%u,%u,%u,%llu,%llu,%u,%u\n",
                (unsigned long long)w->present, w->flip, w->t_ns / 1e6, w->draws, w->passes,
                w->p_clear, w->p_load, w->p_resumed, w->p_empty, w->p_maxdraws, w->rt_switch,
                w->zload, w->zresumed, w->sub[FL_FLIP], w->sub[FL_READY], w->sub[FL_REPORT],
                w->sub[FL_POLL], w->sub[FL_RING], w->sub[FL_SAMPLER], w->sub[FL_READBACK],
                w->sub[FL_BATCH],
                w->submit_ns / 1e6, w->submit_max_ns / 1e6, w->qlock_ns / 1e6, w->polls,
                w->poll_ns / 1e6, w->poll_max_ns / 1e6, w->waits, w->wait_ns / 1e6, w->qres,
                w->qres_ns / 1e6, w->endpass_ns / 1e6, w->f_total / 1e6, w->f_back / 1e6,
                w->f_copy / 1e6, w->f_submit / 1e6, w->f_pub / 1e6, w->f_adv / 1e6,
                w->ready_done, n, first, last, act, w->d_main, w->d_square, w->d_other,
                (unsigned long long)first_tick, (unsigned long long)last_tick, w->nts,
                w->sub[FL_DRAW_SPLIT]);
        if ((w->present & 63) == 0) {
            fflush(s_vf_out);
            if (s_batch_out)
                fflush(s_batch_out);
        }
    }
    s_vf = &s_vfr[ni];
    memset(s_vf, 0, sizeof *s_vf);
    if (s_vf_qp)
        vkResetQueryPool(s_dev, s_vf_qp, (uint32_t)(ni * 2 * VF_TS), 2 * VF_TS);
    s_vf_last_rt = NULL;
}

/* BO-110: at every flip the stream tag goes back to UI (a frame without the
 * title's scene marks -- menus, movies, loading -- is all at the HUD's
 * white); HDR follows the setting (or hdr_ab): every target is dropped
 * (written back first when the guest may read it) and made again in the
 * other format from the next draw on, as at a start. */
static int s_hdr_said_switch;   /* log the present after a switch */

static void hdr_flip(void)
{
    uint32_t flip = nv2a_pb_gpu_state()->flips;
    int want, i, nkeep = 0;
    static int dbg = -1;
    static RenderTarget keep[RT_MAX];

    nv2a_pb_stream_tag_set(0);
    if (dbg < 0) {
        const char *e = recomp_env(RENV_HDR);
        dbg = e && *e && strcmp(e, "0") != 0;
    }
    if ((flip % 600u) == 0 && s_hdr)
        fprintf(stderr, LOGP "HDR: flip %u; draws %llu UI-bound, %llu scene-bound (%llu with a"
                " texture's gain), %llu flip maps\n",
                flip, (unsigned long long)s_hdr_draws[0], (unsigned long long)s_hdr_draws[1],
                (unsigned long long)s_hdr_gain_draws, (unsigned long long)s_hdr_maps);
    want = s_hdr_ab ? ((flip / (uint32_t)s_hdr_ab) & 1u) == 0 : (dbg || nv2a_host_hdr_active());
    nv2a_texrep_flip(flip);             /* BO-203, hdr_image_ab */
    if (want == s_hdr)
        return;
    end_encoder();
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->im.img)
            continue;
        if (rt->presented)
            keep[nkeep++] = *rt;
        rt_free(rt);
    }
    for (i = 0; i < CUBE_MAX; i++) {
        if (s_cube[i].im.img)
            garbage_push(&s_cube[i].im, VK_NULL_HANDLE, NULL);
        memset(&s_cube[i], 0, sizeof s_cube[i]);
    }
    if (s_self.img) {
        garbage_push(&s_self, VK_NULL_HANDLE, NULL);
        memset(&s_self, 0, sizeof s_self);
    }
    __atomic_store_n(&s_hdr, want, __ATOMIC_RELEASE);
    nv2a_texrep_set_hdr(want);          /* BO-203: textures with an HDR picture upload again */
    s_dyn_valid = 0;
    s_tset_last = VK_NULL_HANDLE;
    texture_set_memo_reset();
    /* The targets a flip has shown come back at once, in the new format,
     * at their old size, from the bytes rt_free wrote back. Left to the next
     * draw, one is made at that draw's clip: Burnout 3's loading and menu
     * screens draw 640x448+16, so a 640x464 target that present_target never
     * takes for the 640x480 frame, and every flip went out as guest bytes
     * (the CPU path, stale pixels, 15 fps under HDR) until a full clear. */
    for (i = 0; i < nkeep; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt_make(rt, keep[i].offset, keep[i].w, keep[i].h, keep[i].pitch, keep[i].swz))
            rt->presented = 1;
    }
    s_hdr_said_switch = !s_hdr_ab || flip < 4000u;
    if (s_pcf) {
        /* The key list's shaders and pipelines in the other variant, in the
         * background; switching on, the draws wait for its pipelines as at
         * a start (at most 3 s, "Preparing shaders" on the screen; the
         * switch is made in the paused settings overlay). */
        nv2a_pcache_stat_hdr(want);
        pc_warm_begin(want);
    }
    if (!s_hdr_ab || flip < 4000u)
        fprintf(stderr, LOGP "HDR%s: flip %u, HDR %s\n", s_hdr_ab ? " A/B" : "", flip,
                want ? "on" : "off");
}

/* RECOMP_TRACE=vk_prof: on_flip's cost every 300 flips. */
static struct { uint64_t n, flip, wait, wb, blit, waits; } s_pa;

static void vk_on_flip(uint32_t surface_offset, uint32_t pitch)
{
    static int prof = -1;
    RenderTarget *rt = NULL;
    uint32_t addr = surface_offset ? nv2a_pb_dma_resolve(surface_offset) : 0;
    const uint8_t *hpx = NULL;
    uint64_t t_flip0 = 0, t;
    int always = wb_always(), win = 0, layer = 0, pair_published = 0;
    uint32_t cw = 0, ch = 0, hcw = 0, hch = 0;

    amped_draw_prof_flip();
    if (s_tex_hash_memo_stats && s_presents && s_presents % 300u == 0) {
        (fprintf)(stderr, "[AMPED_TEXTURE_HASH_MEMO_STATS] presents=%llu reused=%llu checks=%llu bytes=%u\n",
                  (unsigned long long)s_presents, (unsigned long long)s_tex_hash_memo_reuses,
                  (unsigned long long)s_tex_hash_memo_calls, s_tex_hash_memo.capacity);
        s_tex_hash_memo_calls = s_tex_hash_memo_reuses = 0;
    }
    if (s_tset_memo_stats && s_presents && s_presents % 300u == 0) {
        (fprintf)(stderr, "[AMPED_TEXTURE_SET_CACHE_STATS] presents=%llu reused=%llu allocations=%llu\n",
                  (unsigned long long)s_presents, (unsigned long long)s_tset_memo_hits,
                  (unsigned long long)s_tset_memo_allocations);
        s_tset_memo_hits = s_tset_memo_allocations = 0;
    }
#if defined(AMPED_TEXTURE_DETAIL_TEST)
    amped_tex_detail_flip();
#endif
#if defined(AMPED_TEXTURE_SAMPLE_TEST)
    amped_texture_sample_flip();
#endif
    amped_gather_trace_flip(s_presents);
    amped_gather_fast_flip();
#if defined(AMPED_SNOW_GATHER_TEST)
    amped_snow_gather_flip();
#endif

    if (prof < 0)
        prof = recomp_env(RENV_VK_PROF) != NULL;
    if (prof)
        t_flip0 = now_ns();
    if (init()) {
        int wb;
        uint64_t vt0 = 0, vt1 = 0, vt2 = 0, vt3 = 0, vt4 = 0;
        vf_open();
        if (s_vf) {
            /* Is the GPU done with what the frame has submitted so far? */
            vt0 = now_ns();
            s_vf->ready_done = s_done_serial >= s_next_serial - 1;
        }
        rt = present_target(surface_offset);
        if (s_drs.source) {
            /* No pre-HUD boundary: present a complete frame and stop scaling. */
            ++s_drs.misses;
            drs_resolve(rt);
            s_drs.source = VK_NULL_HANDLE;
            s_drs.policy.target = 0;
            (fprintf)(stderr, "[DRS] missing scene boundary, returning to native\n");
        }
        scene_depth_arm();
        if (s_amped_color_enabled && !s_amped_color_done && s_presents == s_amped_color_frame
                && s_amped_color_draws) {
            int i;
            for (i = 0; i < RT_MAX; ++i) {
                RenderTarget *candidate = &s_rt[i];
                if (candidate == s_amped_color_draw_rt && candidate->im.img
                        && candidate->im.img == s_amped_color_draw_image
                        && candidate->offset == 0x0270F800u
                        && candidate->addr == s_amped_color_draw_addr
                        && candidate->gen == s_amped_color_draw_gen) {
                    (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] flip presented=%08X\n", surface_offset);
                    amped_color_capture(candidate, NULL, rt);
                    break;
                }
            }
            if (!s_amped_color_done)
                (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] flip target missing, changed or reused; no capture\n");
        }
        if (s_hdr_said_switch) {
            /* The first present after an HDR switch: on the GPU path still. */
            s_hdr_said_switch = 0;
            fprintf(stderr, LOGP "HDR: present after the switch: surface 0x%08X (%s)\n",
                    surface_offset, rt ? "drawn here" : "guest bytes");
        }
        if (rt != s_hdr_prt[0]) {
            s_hdr_prt[1] = s_hdr_prt[0];
            s_hdr_prt[0] = rt;
        }
        if (rt) {
            present_extent(rt, &cw, &ch);
            hcw = (uint32_t)((uint64_t)cw * rt->hw / rt->w);
            hch = (uint32_t)((uint64_t)ch * rt->hh / rt->h);
            s_shown_w = cw;
            s_shown_h = ch;
        }
        win = rt && xbox_FramebufferWindowRunning();
        layer = win && s_win;
        wb = rt && addr && pitch && pitch >= rt->w * 2u && always;
        if (layer) {
            /* The frame into the window's back slot on the GPU, in this
             * frame's command buffer; published once submitted, so the
             * main thread's present that shows it comes after it on the
             * queue. */
            struct nvk_image *slot;
            t = prof ? now_ns() : 0;
            if (s_vf)
                vt1 = now_ns();
            slot = (struct nvk_image *)xbox_FramebufferWindowBackTexture(hcw, hch);
            if (s_vf)
                vt2 = now_ns();
            if (slot && slot->format != (s_hdr ? HDR_SLOT_FORMAT : rt->im.format)) {
                static int said;   /* BO-110: the slots follow at the next present */
                if (said++ < 4)
                    fprintf(stderr, LOGP "HDR: window slot format differs; frame not shown\n");
                slot = NULL;
            }
            if (slot && s_hdr) {
                /* BO-110: mapped for the display into the 10-bit slot. */
                if (hdr_flip_pass(rt, slot, hcw, hch)) {
                    if (s_vf)
                        vt3 = now_ns();
                    s_flush_fence = !(rt && wb);
                    flush(0, FL_FLIP);
                    if (s_vf)
                        vt4 = now_ns();
                    xbox_FramebufferWindowPublishTexture();
                    pair_published = 1;
                    if (s_vf) {
                        s_vf->f_back = vt2 - vt1;
                        s_vf->f_copy = vt3 - vt2;
                        s_vf->f_submit = vt4 - vt3;
                        s_vf->f_pub = now_ns() - vt4;
                    }
                }
                slot = NULL;
            }
            if (slot) {
                VkImageCopy ic;
                end_encoder();
                ensure_cmd();
                nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                /* GENERAL to GENERAL: after the last present that read it. */
                nvk_image_barrier(s_cmd, slot->img, VK_IMAGE_ASPECT_COLOR_BIT,
                                  slot->layout == VK_IMAGE_LAYOUT_UNDEFINED
                                  ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                                  VK_IMAGE_LAYOUT_GENERAL);
                slot->layout = VK_IMAGE_LAYOUT_GENERAL;
                memset(&ic, 0, sizeof ic);
                ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ic.srcSubresource.layerCount = 1;
                ic.dstSubresource = ic.srcSubresource;
                ic.extent.width = hcw;
                ic.extent.height = hch;
                ic.extent.depth = 1;
                vkCmdCopyImage(s_cmd, rt->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               slot->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
                if (s_vf)
                    vt3 = now_ns();
                /* The frame's last submit, unless a readback follows. */
                s_flush_fence = !(rt && wb);
                flush(0, FL_FLIP);
                if (s_vf)
                    vt4 = now_ns();
                xbox_FramebufferWindowPublishTexture();
                pair_published = 1;
                if (s_vf) {
                    s_vf->f_back = vt2 - vt1;
                    s_vf->f_copy = vt3 - vt2;
                    s_vf->f_submit = vt4 - vt3;
                    s_vf->f_pub = now_ns() - vt4;
                }
            }
            if (prof)
                s_pa.blit += now_ns() - t;
        }
        if (rt && (wb || (win && !layer)))
            hpx = host_readback(rt);
        if (wb && hpx) {
            t = prof ? now_ns() : 0;
            write_back_px(rt, hpx, addr, pitch);
            rt->dirty = 0;
            if (addr == rt->addr && pitch == rt->pitch)
                rt_own_reset(rt);
            if (prof)
                s_pa.wb += now_ns() - t;
        }
        /* BO-110: RECOMP_DEBUG=hdr_dump, at fb_dump_at flips (after the
         * write-back: it reads back through the same buffer). */
        if (rt && hcw && hch)
            hdr_dump(rt, hcw, hch);
        /* Submit the frame and move on: the GPU runs it while the next
         * one is recorded. */
        s_flush_fence = 1;
        flush(0, FL_FLIP);
        t = prof ? now_ns() : 0;
        {
            uint64_t w0 = s_frame_waits;
            uint64_t va = s_vf ? now_ns() : 0;
            frame_advance();
            if (s_vf) {
                uint64_t vn = now_ns();
                s_vf->f_adv = vn - va;
                s_vf->f_total = vn - vt0;
                vf_flip();
            }
            texup_flip();   /* BO-245: chunks behind the frame, swaps budgeted */
            if (prof) {
                s_pa.wait += now_ns() - t;
                s_pa.waits += s_frame_waits - w0;
            }
        }
        if (((s_presents % 600) == 599 && __atomic_load_n(&s_pso_since_save, __ATOMIC_RELAXED))
                || __atomic_exchange_n(&s_pc_save, 0, __ATOMIC_ACQ_REL))
            pcache_save_async();
    }
    if (!s_failed) {
        hdr_flip();
        hdr_gains_flip(nv2a_pb_gpu_state()->flips);
    }
    if (s_pc_trace)
        tex_upload_log();
    if (amped_pair_trace())
        (fprintf)(stderr, "[AMPED_PAIR] backend=%llu guest=%u window_publish=%d layer=%d surface=%08X\n",
                  (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
                  pair_published, layer, surface_offset);
    if (s_amped_skin_trace.enabled && s_presents == s_amped_skin_trace.frame)
        (fprintf)(stderr, "[AMPED_SKIN] frame=%llu matching=%u logged=%u cap=512 color_draws=%u depth_draws=%u\n",
                  (unsigned long long)s_presents, s_amped_skin_trace.matches, s_amped_skin_trace.printed,
                  s_amped_skin_trace.color_ord, s_amped_skin_trace.depth_ord);
    if (s_amped_skin_reject.enabled &&
        (!s_amped_skin_reject.first || s_amped_skin_reject.locked) &&
        s_presents == s_amped_skin_reject.frame)
        (fprintf)(stderr, "[AMPED_SKIN_REJECT] frame=%llu totals entry=%u init=%u no_writes=%u empty=%u vs_cache=%u no_surface=%u accepted=%u (detail cap 16 per outcome)\n",
                  (unsigned long long)s_presents,
                  s_amped_skin_reject.counts[ASR_ENTRY], s_amped_skin_reject.counts[ASR_INIT],
                  s_amped_skin_reject.counts[ASR_NO_WRITES], s_amped_skin_reject.counts[ASR_EMPTY],
                  s_amped_skin_reject.counts[ASR_VS], s_amped_skin_reject.counts[ASR_NO_SURFACE],
                  s_amped_skin_reject.counts[ASR_ACCEPTED]);
    if (s_amped_vertex_match.enabled &&
        (!s_amped_vertex_match.first || s_amped_vertex_match.locked) &&
        s_presents == s_amped_vertex_match.frame)
        (fprintf)(stderr, "[AMPED_VERTEX_MATCH] summary backend=%llu guest=%u depth_draws=%u depth_eligible=%u depth_sampled=%u depth_unique=%u color_draws=%u color_before_depth=%u color_eligible=%u color_sampled=%u no_vertices=%u overlap0=%u overlap1=%u overlap2=%u candidates=%u logged=%u bad_index=%u bad_address=%u nonfinite=%u depth_full=%u (draw cap=4096, evenly spaced index slots cap=512, exact float3; misses inconclusive, matches not identity)\n",
                  (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips,
                  s_amped_vertex_match.depth_draws, s_amped_vertex_match.depth_eligible,
                  s_amped_vertex_match.depth_sampled, s_amped_vertex_match.depth_count,
                  s_amped_vertex_match.color_draws, s_amped_vertex_match.early_color,
                  s_amped_vertex_match.color_eligible, s_amped_vertex_match.color_sampled,
                  s_amped_vertex_match.color_no_vertices, s_amped_vertex_match.color_overlap0,
                  s_amped_vertex_match.color_overlap1, s_amped_vertex_match.color_overlap2,
                  s_amped_vertex_match.matches,
                  s_amped_vertex_match.logged < AVM_LOG_CAP ? s_amped_vertex_match.logged : AVM_LOG_CAP,
                  s_amped_vertex_match.bad_index, s_amped_vertex_match.bad_address,
                  s_amped_vertex_match.nonfinite, s_amped_vertex_match.depth_full);
    if (s_amped_draw_capture.enabled &&
        ((s_amped_draw_capture.frame_locked && s_presents == s_amped_draw_capture.selected_frame) ||
         (!s_amped_draw_capture.frame_locked && s_presents == s_amped_draw_capture.frame_last))) {
        if (s_amped_draw_capture.started)
            (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] selected draw did not complete; no after image\n");
        (fprintf)(stderr, "[AMPED_DRAW_CAPTURE] frame=%llu completed=%u requested=%u color_ordinals=%u\n",
                  (unsigned long long)s_presents, s_amped_draw_capture.completed,
                  s_amped_draw_capture.wanted_count, s_amped_draw_capture.ordinal);
        s_amped_draw_capture.done = 1;
    }
    if (s_amped_color_enabled && !s_amped_color_done && s_presents == s_amped_color_frame) {
        (fprintf)(stderr, "[AMPED_COLOR_CAPTURE] no eligible sampled source backend=%llu draws=%u\n",
                  (unsigned long long)s_presents, s_amped_color_draws);
        s_amped_color_done = 1;
    }
    s_presents++;
    if (getenv("AMPED_FRAME_TRACE") && (s_presents % 600) == 0)
        (fprintf)(stderr, "[AMPED_FRAME] present=%llu clears=%llu draws=%llu uploads=%llu surface=%08X rt=%d\n",
                  (unsigned long long)s_presents, (unsigned long long)s_clears,
                  (unsigned long long)s_draws, (unsigned long long)s_tex_uploads,
                  surface_offset, rt != NULL);
    if (getenv("AMPED_STATE_TRACE") && (s_presents % 1200) == 0) {
        uintptr_t mem = (uintptr_t)xbox_GetMemoryOffset();
        uint32_t state = *(const volatile uint32_t *)(mem + 0x18F7C8u);
        if ((state >= 0x10000u && state < 0x03FFD000u) ||
            (state >= 0x80000000u && state < 0x83FFD000u)) {
            uint32_t obj = *(const volatile uint32_t *)(mem + state + 0x14u);
            uint32_t title = *(const volatile uint32_t *)(mem + 0x18DEA0u);
            uint32_t title_state = UINT32_MAX;
            uint32_t vt = 0, method = 0;
            if ((title >= 0x10000u && title < 0x03FFFF50u) ||
                (title >= 0x80000000u && title < 0x83FFFF50u))
                title_state = *(const volatile uint32_t *)(mem + title + 0xA8u);
            if ((obj >= 0x10000u && obj < 0x03FFFFFCu) ||
                (obj >= 0x80000000u && obj < 0x83FFFFFCu))
                vt = *(const volatile uint32_t *)(mem + obj);
            if ((vt >= 0x10000u && vt < 0x03FFFFB0u) ||
                (vt >= 0x80000000u && vt < 0x83FFFFB0u))
                method = *(const volatile uint32_t *)(mem + vt + 0x48u);
            (fprintf)(stderr, "[AMPED_STATE] present=%llu ptr=%08X mode=%08X render=%08X first=%08X aux=%08X obj=%08X,%08X,%08X update=%08X\n",
                      (unsigned long long)s_presents, state,
                      *(const volatile uint32_t *)(mem + state + 0x29F0u),
                      *(const volatile uint32_t *)(mem + state + 0x2A70u),
                      *(const volatile uint32_t *)(mem + state + 0x2A80u),
                      *(const volatile uint32_t *)(mem + state + 0x2A98u),
                      *(const volatile uint32_t *)(mem + state + 0x10u),
                      *(const volatile uint32_t *)(mem + state + 0x14u),
                      *(const volatile uint32_t *)(mem + state + 0x18u),
                      *(const volatile uint32_t *)(mem + state + 0x1300u));
            (fprintf)(stderr, "[AMPED_OBJECT] obj=%08X vtable=%08X draw=%08X\n", obj, vt, method);
            (fprintf)(stderr, "[AMPED_TITLE] obj=%08X state=%08X\n", title, title_state);
        }
    }
#if defined(__ANDROID__)
    if (s_presents == 120 && !s_failed) {
        /* A driver on trial (the app's GpuDriver) has drawn two seconds of
         * frames: it stays. */
        const char *trial = getenv("RECOMP_ANDROID_DRIVER_TRIAL");
        if (trial && *trial && remove(trial) == 0)
            fprintf(stderr, LOGP "the chosen driver has shown its first frames: kept\n");
    }
#endif
    pc_flip(s_presents);
    flip_log(surface_offset, rt);
    if (s_presents == 1 || (s_presents % 300) == 0)
        pc_log(s_presents);
    if (s_presents == 1 || (s_presents % 300) == 0) {
        uint64_t sh = 0, sc = 0;
        nvk_glsl_stats(&sh, &sc);
        fprintf(stderr, LOGP "present #%llu: surface 0x%08X (%s), %llu clears,"
                " %llu draws (%llu vertex-program), %llu skipped, %llu culled,"
                " %llu texture uploads, %llu rehashes, %llu write-backs (%s),"
                " %llu decode syncs, %llu stale drops, %llu grows, %llu partial clears;"
                " shaders %llu vs + %llu fs (SPIR-V: %llu cached, %llu compiled),"
                " %llu pipelines, %llu compile errors;"
                " %llu z-clears, %llu depth draws, %llu rt binds (%llu self copies);"
                " %llu submits, %llu at GET_REPORT, %llu frame waits (%.2f ms avg)\n",
                (unsigned long long)s_presents, surface_offset,
                rt ? "drawn here" : "guest bytes",
                (unsigned long long)s_clears, (unsigned long long)s_draws,
                (unsigned long long)s_draws_prog, (unsigned long long)s_draws_skipped,
                (unsigned long long)s_draws_culled,
                (unsigned long long)s_tex_uploads, (unsigned long long)s_tex_rehash,
                (unsigned long long)s_writebacks, always ? "always" : "lazy",
                (unsigned long long)s_decode_syncs, (unsigned long long)s_stale_drops,
                (unsigned long long)s_grows, (unsigned long long)s_partial_clears,
                (unsigned long long)s_vs_compiled, (unsigned long long)s_fs_compiled,
                (unsigned long long)sh, (unsigned long long)sc,
                (unsigned long long)s_pso_created, (unsigned long long)s_compile_errors,
                (unsigned long long)s_zclears, (unsigned long long)s_draws_z,
                (unsigned long long)s_rtt_binds, (unsigned long long)s_self_copies,
                (unsigned long long)s_flushes, (unsigned long long)s_report_commits,
                (unsigned long long)s_frame_waits,
                s_frame_waits ? (double)s_frame_wait_ns / (double)s_frame_waits / 1e6 : 0.0);
    }
    if (prof) {
        s_pa.flip += now_ns() - t_flip0;
        if (++s_pa.n == 300) {
            double n = (double)s_pa.n;
            fprintf(stderr, LOGP "prof %llu flips: on_flip %.3f ms = frame wait %.3f"
                    " (%llu waits) + write-back %.3f + slot copy %.3f (+rest);"
                    " %llu write-backs, %llu decode syncs total\n",
                    (unsigned long long)s_presents, s_pa.flip / n / 1e6, s_pa.wait / n / 1e6,
                    (unsigned long long)s_pa.waits, s_pa.wb / n / 1e6, s_pa.blit / n / 1e6,
                    (unsigned long long)s_writebacks, (unsigned long long)s_decode_syncs);
            memset(&s_pa, 0, sizeof s_pa);
        }
    }
    if (!pitch || !addr || layer)
        return;
    xbox_FramebufferWindowSet(addr, pitch);
    /* Readback mode (no Vulkan window): the frame's part of the host
     * pixels, read back above. A surface never drawn here goes as the CPU
     * path presents it. */
    if (rt && hpx && win) {
        xbox_FramebufferWindowPresentPixels(hpx, hcw, hch, rt->hw * 4u, 4u);
        return;
    }
    xbox_FramebufferWindowPresent(addr, pitch);
}

/* FLIP_STALL reached: submit what the frame has recorded so the GPU draws it
 * while the executor holds for the vblank (BO-74, as Metal's
 * metal_on_flip_ready); on_flip then adds only the slot copy. */
static void vk_on_flip_ready(void)
{
    if (!s_failed && (s_cmd || s_up))
        flush(0, FL_READY);
}

/* ---- registration ---------------------------------------------------------- */

static const struct nv2a_pb_backend s_vk_backend = {
    vk_on_clear,
    vk_on_zclear,
    vk_on_draw,
    vk_on_flip,
    vk_on_zpass,
    vk_on_zpass_clear,
    vk_on_report,
    vk_on_poll,
    1,                  /* writes_back: dumps read guest memory, after sync_guest */
    vk_sync_guest,
    vk_on_flip_ready,
};

const struct nv2a_pb_backend *nv2a_pb_vulkan_backend(void)
{
    (void)init();
    return &s_vk_backend;
}

/* RECOMP_PB_BACKEND=vulkan routes the executor here. Called once from the
 * executor's first method, on the ack thread. */
void nv2a_pb_vulkan_register_from_env(void)
{
    const char *b = recomp_env(RENV_PB_BACKEND);
    if (b && (!strcasecmp(b, "vulkan") || !strcasecmp(b, "vk"))) {
        const struct nv2a_pb_backend *vb = nv2a_pb_vulkan_backend();
        if (s_failed) {
            fprintf(stderr, LOGP "RECOMP_PB_BACKEND=vulkan: no device, staying on"
                    " the CPU rasteriser\n");
            return;
        }
        nv2a_pb_set_backend(vb);
        fprintf(stderr, LOGP "RECOMP_PB_BACKEND=vulkan: executor draws through Vulkan\n");
    }
}
