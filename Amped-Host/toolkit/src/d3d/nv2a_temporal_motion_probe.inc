/* Bounded developer capture for establishing real draw correspondence and
 * camera/object transforms. This does not produce an SDK velocity texture. */
#include "nv2a_temporal_math.h"
#include "../video/temporal_upscale.h"
static float s_temporal_jitter[2]; /* Applied image-space render pixels. */
static uint64_t s_temporal_jitter_frame = UINT64_MAX;
static struct {
    double current[16], previous[16];
    uint64_t frame;
    int have, previous_valid;
} s_temporal_camera;
/* The terrain disappears in upward replay views. These course-specific
 * world draws share its camera. Keep the candidate until the HUD boundary
 * so a later terrain draw always wins. Never reuse a previous-frame view. */
static struct {
    double matrix[16];
    uint64_t frame_plus_one;
} s_alpine_camera;
static uint64_t s_temporal_world_frame = UINT64_MAX;
static uint32_t s_temporal_render_w, s_temporal_render_h;
static unsigned s_temporal_world_scale = 1;
static int s_temporal_can_jitter;
static float s_temporal_frame_ms = 1000.f / 60.f;
static uint64_t s_temporal_frame_time;
static uint64_t s_temporal_hook_ns[2]; /* projection hook, draw correspondence */
static uint64_t s_temporal_record_ns[4], s_temporal_snapshot_bytes;
static float *s_temporal_gather_cpu;
static size_t s_temporal_gather_capacity;
#ifdef AMPED_TEMPORAL_SDK
static int world_rider_focus_on(void)
{
    static int value=-1;
    if(value<0){const char *v=getenv("AMPED_TEST_RIDER_FOCUS");value=!v||!strcmp(v,"1");}
    return value;
}
static int temporal_world_skin_needed(void)
{
    unsigned effects=nv2a_host_world_fx();
    return (effects&3u)||((effects&NV2A_WORLD_DOF_MASK)&&world_rider_focus_on());
}
#endif
static int temporal_fast_on(void)
{
    static int checked, enabled;
    if (!checked) { checked = 1; enabled = getenv("AMPED_TEST_TEMPORAL_FAST") != NULL; }
    return enabled || world_fx_on();
}
/* Four clocks per world draw used to run even with profiling disabled. */
static int temporal_profile_hooks(void)
{
    static int profile = -1;
    if (profile < 0) profile = preview_flag("AMPED_TEST_TEMPORAL_CPU_TIMING");
    return profile && s_scene_probe_armed && temporal_fast_on();
}
static int temporal_continuous_on(void)
{
    static int checked, enabled;
    if (!checked) { checked = 1; enabled = getenv("AMPED_TEST_TEMPORAL_FRAMES") != NULL || getenv("AMPED_TEMPORAL_PLAY") != NULL; }
    return enabled || world_fx_on();
}
static int temporal_light_hooks_on(void)
{
    static int checked, enabled;
    if (!checked) { checked = 1; enabled = getenv("AMPED_TEST_TEMPORAL_LIGHT_HOOKS") != NULL; }
    return (enabled || world_fx_on()) && temporal_fast_on() && temporal_continuous_on();
}
static uint64_t s_temporal_light_reused, s_temporal_light_verified;
static uint64_t s_temporal_light_mismatches, s_temporal_light_skipped;
/* Reuse the identity selected by vs_cache for this exact draw. No extra cache
 * keyed by a mutable guest address is introduced. Verification is intrusive
 * and deliberately excluded from performance measurements. */
static uint32_t temporal_hook_shader(const struct nv2a_pb_vsh *v, uint32_t selected)
{
    if (!temporal_light_hooks_on()) return nv2a_vsh_program_hash(v, NULL);
    static int checked, verify;
    if (!checked) { checked = 1; verify = getenv("AMPED_TEST_TEMPORAL_VERIFY_HOOKS") != NULL; }
    ++s_temporal_light_reused;
    if (verify) {
        uint32_t actual = nv2a_vsh_program_hash(v, NULL);
        ++s_temporal_light_verified;
        /* vs_cache normalizes a zero hash to one. Neither identifies a
         * supported terrain/skinning shader, so it remains ineligible. */
        if ((actual ? actual : 1u) != selected) {
            ++s_temporal_light_mismatches;
            return actual;
        }
    }
    return selected;
}
/* Verified retail variants: the projected-shadow forms preserve every
 * original instruction and append six UV-only instructions (c186..189/oT3).
 * Keep the original program for pose replay; never strip its shadow code. */
static int temporal_skin_shader(uint32_t shader)
{
    return shader == 0x936700A6u || shader == 0xD51E7E1Fu
        || shader == 0x2D6A3A79u || shader == 0x4EEBAD84u;
}
/* Never read a skeletal snapshot back from the write-combined Vulkan upload
 * ring. Gather ONCE into cached CPU memory, upload those exact bytes, and retain
 * the CPU copy for correspondence. Normal rendering does not allocate this. */
static float *temporal_gather_target(const RenderTarget *rt, const DepthTarget *depth,
                                      const struct nv2a_pb_vsh *v, size_t bytes, uint32_t selected_shader)
{
    if (!temporal_fast_on() || !temporal_continuous_on() || !s_scene_probe_armed
        || !depth || depth->zeta != 0x0061C000u || rt->w != 640 || rt->h != 480
        || !bytes || bytes > 8192u*16u*16u) return NULL;
#ifdef AMPED_TEMPORAL_SDK
    if ((!nvk_temporal_sdk_ready() && (!world_fx_on() || !temporal_world_skin_needed())) || !nvk_temporal_sdk_gameplay((uint32_t)s_presents,NULL)) return NULL;
#else
    return NULL;
#endif
    uint32_t shader = temporal_hook_shader(v, selected_shader);
    if (!temporal_skin_shader(shader)) return NULL;
    if (s_temporal_gather_capacity < bytes) {
        float *grown = realloc(s_temporal_gather_cpu,bytes);
        if (!grown) return NULL;
        s_temporal_gather_cpu=grown;s_temporal_gather_capacity=bytes;
    }
    return s_temporal_gather_cpu;
}
static int temporal_input_divisor(void)
{
#ifdef AMPED_TEMPORAL_SDK
    if (!nvk_temporal_sdk_ready()) return 1;
#endif
    static int value;
    if (!value) {
        const char *native_aa = getenv("AMPED_TEST_TEMPORAL_NATIVE_AA");
        value = native_aa && !strcmp(native_aa, "1") ? 1
              : getenv("AMPED_TEST_TEMPORAL_HALF_INPUT") ? 2 : 1;
    }
    return value;
}
static int temporal_world_active(const RenderTarget *rt, const DepthTarget *depth)
{
#ifdef AMPED_TEMPORAL_SDK
    return temporal_continuous_on() && (nvk_temporal_sdk_ready() || world_fx_on()) && s_scene_probe_armed
        && (!temporal_fast_on() || nvk_temporal_sdk_gameplay((uint32_t)s_presents, NULL))
        && (!s_scene_probe_done || world_fx_on()) && s_scene_last_capture != s_presents + 1 && depth
        && depth->zeta == 0x0061C000u && rt->w == 640 && rt->h == 480
        && rt->hw >= 640 && rt->hh >= 480 && rt->hw <= 3840 && rt->hh <= 2880
        && (rt->offset == 0x00874000u || rt->offset == 0x00748000u);
#else
    return 0;
#endif
}
static unsigned temporal_world_divisor(const RenderTarget *rt, const DepthTarget *depth)
{
    if (!temporal_world_active(rt, depth)) return 1;
    if (s_temporal_world_frame != s_presents) {
        uint64_t stamp = now_ns();
        s_temporal_frame_ms = s_temporal_frame_time ? (float)((stamp - s_temporal_frame_time) / 1e6) : 1000.f / 60.f;
        s_temporal_frame_time = stamp;
        s_temporal_world_frame = s_presents;
        s_temporal_can_jitter = s_temporal_camera.have && s_temporal_camera.frame + 1 == s_presents;
        s_temporal_world_scale = s_temporal_can_jitter && getenv("AMPED_TEST_TEMPORAL_NATIVE_INPUT") ? temporal_input_divisor() : 1;
        s_temporal_render_w = rt->hw / s_temporal_world_scale;
        s_temporal_render_h = rt->hh / s_temporal_world_scale;
    }
    return s_temporal_world_scale;
}
static void temporal_world_jitter_impl(struct nv2a_vp_consts *viewport, const RenderTarget *rt, const DepthTarget *depth)
{
    if (s_temporal_jitter_frame != s_presents) {
        s_temporal_jitter_frame = s_presents;
        s_temporal_jitter[0] = s_temporal_jitter[1] = 0;
    }
    if (!temporal_world_active(rt, depth)) return;
    unsigned divisor = temporal_world_divisor(rt, depth);
#ifdef AMPED_TEMPORAL_SDK
    if (!nvk_temporal_sdk_ready()) return; /* Native FX has no temporal jitter. */
#endif
    if (!s_temporal_can_jitter) return; /* Keep the bootstrap frame native and stable. */
    if (!xr_tu_jitter(s_presents, 8u * temporal_input_divisor() * temporal_input_divisor(),
                      &s_temporal_jitter[0], &s_temporal_jitter[1])) return;
    s_temporal_jitter[0] *= (float)temporal_input_divisor() / divisor;
    s_temporal_jitter[1] *= (float)temporal_input_divisor() / divisor;
    viewport->c[4] += 2.f * s_temporal_jitter[0] / s_temporal_render_w;
    viewport->c[5] -= 2.f * s_temporal_jitter[1] / s_temporal_render_h;
}
static void temporal_world_jitter(struct nv2a_vp_consts *viewport, const RenderTarget *rt, const DepthTarget *depth)
{
    uint64_t start = temporal_profile_hooks() ? now_ns() : 0;
    temporal_world_jitter_impl(viewport,rt,depth);
    if (start) s_temporal_hook_ns[0] += now_ns()-start;
}
static struct {
    struct nvk_image depth;
    struct nvk_image velocity;
    struct nvk_buffer vectors;
    uint64_t frame;
} s_temporal_camera_gpu;

static void temporal_motion_gpu_cleanup(int idle)
{
    if (idle) {
        nvk_image_free(&s_temporal_camera_gpu.depth);
        nvk_image_free(&s_temporal_camera_gpu.velocity);
        nvk_buffer_free(&s_temporal_camera_gpu.vectors);
    }
    memset(&s_temporal_camera_gpu, 0, sizeof s_temporal_camera_gpu);
}

static int alpine_camera_shader(uint32_t shader)
{
    /* Matched every overlapping terrain view on the Snow Summit and
     * Brighton test routes. Sky draws can have a translated origin. */
    return shader == 0x960FD6CEu || shader == 0x23B55A11u;
}
static int temporal_camera_pending(const RenderTarget *rt, const DepthTarget *dt, uint32_t shader)
{
    return (shader == 0xE420C140u || shader == 0xFD2A819Bu
            || (alpine_camera_shader(shader) && s_alpine_camera.frame_plus_one != s_presents+1
                && (nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK))) && dt->zeta == 0x0061C000u
        && (rt->offset == 0x00874000u || rt->offset == 0x00748000u)
        && !(s_temporal_camera.have && s_temporal_camera.frame == s_presents);
}
static void temporal_camera_commit(const double matrix[16])
{
    s_temporal_camera.previous_valid = s_temporal_camera.have && s_temporal_camera.frame + 1 == s_presents;
    if (s_temporal_camera.previous_valid)
        memcpy(s_temporal_camera.previous, s_temporal_camera.current, sizeof s_temporal_camera.previous);
    memcpy(s_temporal_camera.current, matrix, sizeof s_temporal_camera.current);
    s_temporal_camera.frame = s_presents;
    s_temporal_camera.have = 1;
}
static void temporal_camera_track(const struct nv2a_pb_vsh *v, const RenderTarget *rt,
                                   const DepthTarget *dt, uint32_t shader,
                                   const struct nv2a_vp_consts *viewport)
{
    if (!viewport || !temporal_camera_pending(rt, dt, shader)) return;
    double matrix[16], inverse[16];
    if (!nvk_temporal_camera_clip(&v->c[96][0], v->c[58], v->c[59], viewport->c, 1, matrix)
        || !nvk_temporal_inverse(matrix, inverse)) return;
    if (alpine_camera_shader(shader)) {
        memcpy(s_alpine_camera.matrix, matrix, sizeof matrix);
        s_alpine_camera.frame_plus_one = s_presents+1;
        return;
    }
    temporal_camera_commit(matrix);
}
typedef struct {
    uint32_t frame, color, depth, shader, start, primitive, indices, inline_data;
    uint32_t offsets[16], strides[16], formats[16], index_hash, vertex_ids[3];
    float constants[192][4];
    float vertices[3][16][4];
    float projected[3][4];
} TemporalMotionRecord;

#include "amped_temporal_vertices.h"

typedef struct {
    TemporalMotionRecord row;
    struct nv2a_vp_consts viewport;
    uint32_t program[NV2A_VSH_SLOTS][4], length;
    float *vertices;
    TemporalVertexStore *store;
    uint32_t *indices;
    uint32_t first_vertex, vertex_count, index_count, topology, cull, front;
} TemporalSkinRecord;
static struct {
    TemporalSkinRecord current[16], previous[16];
    unsigned count, previous_count;
    uint64_t frame;
    int have, overflow, previous_overflow;
} s_temporal_skin;

static void temporal_skin_release(TemporalSkinRecord *records, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        temporal_vertices_drop(records[i].store);
        records[i].store = NULL;
        free(records[i].indices);
        records[i].vertices = NULL;
        records[i].indices = NULL;
    }
}

static void temporal_skin_cleanup(void)
{
    if (s_temporal_light_reused)
        (fprintf)(stderr, "[TEMPORAL_LIGHT_HOOKS] reused=%llu verified=%llu mismatches=%llu skipped=%llu\n",
            (unsigned long long)s_temporal_light_reused, (unsigned long long)s_temporal_light_verified,
            (unsigned long long)s_temporal_light_mismatches, (unsigned long long)s_temporal_light_skipped);
    free(s_temporal_gather_cpu);s_temporal_gather_cpu=NULL;s_temporal_gather_capacity=0;
    temporal_skin_release(s_temporal_skin.current, s_temporal_skin.count);
    temporal_skin_release(s_temporal_skin.previous, s_temporal_skin.previous_count);
    memset(&s_temporal_skin, 0, sizeof s_temporal_skin);
}

static int temporal_skin_same(const TemporalMotionRecord *a, const TemporalMotionRecord *b)
{
    return a->shader == b->shader && a->indices == b->indices
        && a->primitive == b->primitive && a->index_hash == b->index_hash
        && !memcmp(a->offsets, b->offsets, sizeof a->offsets)
        && !memcmp(a->strides, b->strides, sizeof a->strides)
        && !memcmp(a->formats, b->formats, sizeof a->formats)
        && !memcmp(a->vertex_ids, b->vertex_ids, sizeof a->vertex_ids);
}

static void temporal_skin_record(const TemporalMotionRecord *row, const struct nv2a_pb_vsh *v,
                                  const struct nv2a_vp_consts *viewport, uint32_t length,
                                  const float *vertices, unsigned nf4, const int *slots,
                                  uint32_t first, uint32_t count, const uint32_t *indices,
                                  uint32_t index_count, uint32_t topology, uint32_t cull, uint32_t front)
{
    if (!temporal_skin_shader(row->shader)
        || row->depth != 0x0061C000u || row->inline_data || !viewport
        || !length || length > NV2A_VSH_SLOTS - v->start) return;
    if (!s_temporal_skin.have || s_temporal_skin.frame != s_presents) {
        int consecutive = s_temporal_skin.have && s_temporal_skin.frame + 1 == s_presents;
        temporal_skin_release(s_temporal_skin.previous, s_temporal_skin.previous_count);
        if (!consecutive) temporal_skin_release(s_temporal_skin.current, s_temporal_skin.count);
        s_temporal_skin.previous_count = consecutive ? s_temporal_skin.count : 0;
        s_temporal_skin.previous_overflow = consecutive ? s_temporal_skin.overflow : 0;
        memcpy(s_temporal_skin.previous, s_temporal_skin.current,
               s_temporal_skin.previous_count * sizeof s_temporal_skin.current[0]);
        memset(s_temporal_skin.current, 0, sizeof s_temporal_skin.current);
        s_temporal_skin.count = 0;
        s_temporal_skin.overflow = 0;
        s_temporal_skin.frame = s_presents;
        s_temporal_skin.have = 1;
    }
    if (s_temporal_skin.count >= 16) { s_temporal_skin.overflow = 1; return; }
    if (!vertices || !nf4 || nf4 > 16 || !slots || !indices || !index_count
        || index_count > 65536 || !count || count > 8192) { s_temporal_skin.overflow = 1; return; }
    for (uint32_t i = 0; i < index_count; ++i) if (indices[i] >= count) { s_temporal_skin.overflow = 1; return; }
    TemporalSkinRecord *capture = &s_temporal_skin.current[s_temporal_skin.count];
    static int reuse = -1;
    if (reuse < 0) reuse = preview_flag("AMPED_TEST_POSE_REUSE");
    const int cache = reuse && temporal_fast_on();
    capture->indices = malloc((size_t)index_count * sizeof(uint32_t));
    if (!capture->indices) { s_temporal_skin.overflow = 1; return; }
    static uint64_t serial;
    TemporalVertexStore *old = s_temporal_skin.count < s_temporal_skin.previous_count ?
        s_temporal_skin.previous[s_temporal_skin.count].store : NULL;
    capture->store=temporal_vertices_make(old,cache ? &serial : NULL,count,nf4,slots,v->inl,vertices);
    if (!capture->store) {
        free(capture->indices); capture->indices=NULL;
        s_temporal_skin.overflow=1; return;
    }
    if (capture->store != old)
        s_temporal_snapshot_bytes += (size_t)count*(64+capture->store->nf4*4)*sizeof(float);
    capture->vertices=capture->store->expanded;
    ++s_temporal_skin.count;
    capture->row = *row;
    capture->viewport = *viewport;
    capture->length = length;
    memcpy(capture->program, v->prog, sizeof capture->program);
    capture->first_vertex = first;
    capture->vertex_count = count;
    capture->index_count = index_count;
    capture->topology = topology;
    capture->cull = cull; capture->front = front;
    memcpy(capture->indices, indices, (size_t)index_count * sizeof(uint32_t));
    /* Reference samples must describe the actual gathered render inputs,
     * rather than a second read of guest memory that may already be reused.
     * CPU interpretation is an intrusive proof, not part of continuous output. */
    if (!temporal_fast_on()) for (unsigned i = 0; i < 3; ++i) {
        uint32_t vertex = capture->row.vertex_ids[i] - first;
        if (vertex >= count) { s_temporal_skin.overflow = 1; return; }
        memcpy(capture->row.vertices[i], capture->vertices + (size_t)vertex * 64,
               sizeof capture->row.vertices[i]);
        float constants[192][4]; Nv2aVshOut evaluated;
        memcpy(constants, capture->row.constants, sizeof constants);
        nv2a_vsh_run(capture->program, capture->row.start, constants, 0,
                     capture->row.vertices[i], &evaluated);
        if (!evaluated.ok) { s_temporal_skin.overflow = 1; return; }
        memcpy(capture->row.projected[i], evaluated.o[NV2A_VSH_O_POS], sizeof capture->row.projected[i]);
    }
}

static FILE *s_temporal_motion_file;
static uint64_t s_temporal_motion_first;
static unsigned s_temporal_motion_records;
static int s_temporal_motion_finished;

static void temporal_motion_record_impl(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                                    const DepthTarget *dt, const struct nv2a_vp_consts *viewport,
                                    const float *vertices, unsigned nf4, const int *slots,
                                    uint32_t first, uint32_t count, const uint32_t *indices,
                                    uint32_t index_count, uint32_t topology, uint32_t cull, uint32_t front,
                                    uint32_t selected_shader)
{
    static int checked, enabled;
    static uint32_t dumped[128];
    static unsigned dumped_count;
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t len = 0;
    char path[1024];
    uint64_t stamp = temporal_profile_hooks() ? now_ns() : 0, stage;
    if (!checked) {
        const char *flag = getenv("AMPED_TEST_MOTION_CAPTURE");
        enabled = flag && !strcmp(flag, "1");
        checked = 1;
    }
    int continuous = temporal_continuous_on();
    if ((!enabled && !world_fx_on()) || (!continuous && s_temporal_motion_finished) || !s_scene_probe_armed
        || (!s_scene_probe_prefix && !s_temporal_play && !world_fx_on()) || !d || !rt || !dt || !d->program || !d->attr
        || !d->idx || !d->idx_count || rt->w != 640 || rt->h != 480)
        return;
#ifdef AMPED_TEMPORAL_SDK
    if (temporal_fast_on() && ((!nvk_temporal_sdk_ready() && !world_fx_on())
        || !nvk_temporal_sdk_gameplay((uint32_t)s_presents, NULL))) return;
#endif
    if (stamp) { stage=now_ns();s_temporal_record_ns[0]+=stage-stamp;stamp=stage; }
    int light = temporal_light_hooks_on();
    if (light) {
        uint32_t shader = temporal_hook_shader(v, selected_shader);
        if (!temporal_skin_shader(shader) && !temporal_camera_pending(rt, dt, shader)) {
            ++s_temporal_light_skipped;
            return;
        }
    }
    TemporalMotionRecord row = {0};
    row.shader = nv2a_vsh_program_hash(v, &len);
    if (stamp) { stage=now_ns();s_temporal_record_ns[1]+=stage-stamp;stamp=stage; }
    struct nv2a_vp_consts unjittered;
    if (!light || temporal_camera_pending(rt, dt, row.shader)) {
        nv2a_vp_consts_fill(v, nv2a_pb_gpu_state()->format, rt->w, rt->h, &unjittered);
        temporal_camera_track(v, rt, dt, row.shader, continuous ? &unjittered : viewport);
    }
    if (stamp) { stage=now_ns();s_temporal_record_ns[2]+=stage-stamp;stamp=stage; }
    if (continuous && !temporal_skin_shader(row.shader)) return;
#ifdef AMPED_TEMPORAL_SDK
    if (world_fx_on() && !nvk_temporal_sdk_ready() && !temporal_world_skin_needed()) return;
#endif
    if (!continuous && !s_temporal_motion_file) {
        int n = snprintf(path, sizeof path, "%s.motion.bin", s_scene_probe_prefix);
        if (n < 0 || (size_t)n >= sizeof path) return;
        s_temporal_motion_file = fopen(path, "wb");
        if (!s_temporal_motion_file) { s_temporal_motion_finished = 1; return; }
        uint32_t header[2] = {0x31564d54u, sizeof row}; /* TMV1, native LE record bytes */
        if (fwrite(header, sizeof header, 1, s_temporal_motion_file) != 1) goto failed;
        s_temporal_motion_first = s_presents;
    }
    if (!continuous && (s_presents >= s_temporal_motion_first + 3 || s_temporal_motion_records >= 10000)) {
        fclose(s_temporal_motion_file);
        s_temporal_motion_file = NULL;
        s_temporal_motion_finished = 1;
        (fprintf)(stderr, "[TEMPORAL_MOTION_PROBE] first=%llu records=%u completed; CPU shader samples only\n",
                  (unsigned long long)s_temporal_motion_first, s_temporal_motion_records);
        return;
    }
    row.frame = (uint32_t)s_presents;
    row.color = rt->offset;
    row.depth = dt->zeta;
    row.start = v->start;
    row.primitive = d->prim;
    row.indices = d->idx_count;
    row.inline_data = d->inline_data;
    row.index_hash = 2166136261u;
    for (unsigned i = 0; i < d->idx_count; ++i)
        row.index_hash = (row.index_hash ^ d->idx[i]) * 16777619u;
    for (unsigned i = 0; i < 16; ++i) {
        row.offsets[i] = d->attr[i].offset;
        row.strides[i] = d->attr[i].stride;
        row.formats[i] = d->attr[i].type | d->attr[i].size << 8;
    }
    memcpy(row.constants, v->c, sizeof row.constants);
    row.vertex_ids[0] = d->idx[0];
    row.vertex_ids[1] = d->idx[d->idx_count / 2];
    row.vertex_ids[2] = d->idx[d->idx_count - 1];
    if (!temporal_fast_on()) for (unsigned i = 0; i < 3; ++i) {
        int slots[16];
        Nv2aVshOut output;
        float constants[192][4];
        for (int j = 0; j < 16; ++j) slots[j] = j;
        nv2a_vtx_gather(d, slots, 16, row.vertex_ids[i], 1, v->inl,
                         (const uint8_t *)xbox_GetMemoryOffset(), &row.vertices[i][0][0]);
        memcpy(constants, v->c, sizeof constants);
        nv2a_vsh_run(v->prog, v->start, constants, 0, row.vertices[i], &output);
        if (!output.ok) goto failed;
        memcpy(row.projected[i], output.o[NV2A_VSH_O_POS], sizeof row.projected[i]);
    }
    temporal_skin_record(&row, v, viewport, len, vertices, nf4, slots,
                          first, count, indices, index_count, topology, cull, front);
    if (stamp) s_temporal_record_ns[3]+=now_ns()-stamp;
    if (continuous) return;
    if (fwrite(&row, sizeof row, 1, s_temporal_motion_file) != 1) goto failed;
    ++s_temporal_motion_records;
    unsigned found = 0;
    for (unsigned i = 0; i < dumped_count; ++i) found |= dumped[i] == row.shader;
    if (!found && dumped_count < 128) {
        dumped[dumped_count++] = row.shader;
        int n = snprintf(path, sizeof path, "%s.shader-%08X.txt", s_scene_probe_prefix, row.shader);
        if (n > 0 && (size_t)n < sizeof path) {
            FILE *file = fopen(path, "w");
            if (file) {
                char text[512];
                for (uint32_t i = 0; i < len && v->start + i < NV2A_VSH_SLOTS; ++i)
                    fprintf(file, "%s\n", nv2a_vsh_disasm(v->prog[v->start + i], text, sizeof text));
                fclose(file);
            }
        }
    }
    return;
failed:
    if (s_temporal_motion_file) fclose(s_temporal_motion_file);
    s_temporal_motion_file = NULL;
    s_temporal_motion_finished = 1;
    (fprintf)(stderr, "[TEMPORAL_MOTION_PROBE] failed; data is incomplete\n");
}

static void temporal_motion_record(const struct nv2a_pb_draw *d, const RenderTarget *rt,
                                    const DepthTarget *dt, const struct nv2a_vp_consts *viewport,
                                    const float *vertices, unsigned nf4, const int *slots,
                                    uint32_t first, uint32_t count, const uint32_t *indices,
                                    uint32_t index_count, uint32_t topology, uint32_t cull, uint32_t front,
                                    uint32_t selected_shader)
{
    uint64_t start = temporal_profile_hooks() ? now_ns() : 0;
    temporal_motion_record_impl(d,rt,dt,viewport,vertices,nf4,slots,first,count,indices,index_count,topology,cull,front,selected_shader);
    if (start) s_temporal_hook_ns[1] += now_ns()-start;
}
