/* CPU-side input contract shared by future DLSS/FSR adapters.
 * No SDK, Vulkan calls, resource ownership or enabled upscaler lives here. */
#ifndef XR_TEMPORAL_UPSCALE_H
#define XR_TEMPORAL_UPSCALE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { uint32_t w, h; } xr_tu_extent;
/* Resource provenance copied with each GPU binding, never inferred from the
 * current presenter frame. GPU image/view/layout/fence ownership stays with
 * the future Vulkan producer until the consuming submission completes. */
typedef struct {
    uint64_t epoch, frame;
    xr_tu_extent size;
} xr_tu_image_info;

enum xr_tu_content { XR_TU_UNKNOWN, XR_TU_GAMEPLAY, XR_TU_MENU, XR_TU_MOVIE };
enum xr_tu_encoding { XR_TU_COLOR_UNKNOWN, XR_TU_LINEAR_SDR, XR_TU_LINEAR_HDR };
enum xr_tu_motion { XR_TU_MOTION_UNKNOWN, XR_TU_RENDER_PIXELS_PREVIOUS_MINUS_CURRENT };

enum xr_tu_input {
    XR_TU_COLOR      = 1u << 0,
    XR_TU_SCENE      = 1u << 1, /* before guest HUD; not a composited framebuffer */
    XR_TU_DEPTH      = 1u << 2,
    XR_TU_MOTION     = 1u << 3,
    XR_TU_JITTER     = 1u << 4,
    XR_TU_CAMERA     = 1u << 5,
    XR_TU_FRAME_TIME = 1u << 6,
    XR_TU_EXPOSURE   = 1u << 7
};
#define XR_TU_REQUIRED_INPUTS 0xffu

enum xr_tu_issue {
    XR_TU_MISSING_COLOR      = 1u << 0,
    XR_TU_MISSING_SCENE      = 1u << 1,
    XR_TU_MISSING_DEPTH      = 1u << 2,
    XR_TU_MISSING_MOTION     = 1u << 3,
    XR_TU_MISSING_JITTER     = 1u << 4,
    XR_TU_MISSING_CAMERA     = 1u << 5,
    XR_TU_MISSING_FRAME_TIME = 1u << 6,
    XR_TU_MISSING_EXPOSURE   = 1u << 7,
    XR_TU_BAD_EXTENT         = 1u << 8,
    XR_TU_BAD_DEPTH_EXTENT   = 1u << 9,
    XR_TU_BAD_MOTION_EXTENT  = 1u << 10,
    XR_TU_BAD_MOTION_SPACE   = 1u << 11,
    XR_TU_BAD_JITTER         = 1u << 12,
    XR_TU_BAD_CAMERA         = 1u << 13,
    XR_TU_BAD_FRAME_TIME     = 1u << 14,
    XR_TU_BAD_EXPOSURE       = 1u << 15,
    XR_TU_BAD_ENCODING       = 1u << 16,
    XR_TU_NOT_GAMEPLAY       = 1u << 17,
    XR_TU_BAD_IDENTITY       = 1u << 18,
    XR_TU_BAD_ARGUMENT       = 1u << 19,
    XR_TU_BAD_COLOR_EXTENT   = 1u << 20,
    XR_TU_STALE_COLOR        = 1u << 21,
    XR_TU_STALE_DEPTH        = 1u << 22,
    XR_TU_STALE_MOTION       = 1u << 23,
    XR_TU_CHANGED_FRAME      = 1u << 24 /* immutable metadata changed on a redraw */
};

enum xr_tu_reset {
    XR_TU_RESET_INITIAL     = 1u << 0,
    XR_TU_RESET_EXPLICIT    = 1u << 1, /* cut, load, replay seek, bypass, etc. */
    XR_TU_RESET_STREAM      = 1u << 2,
    XR_TU_RESET_CONFIG      = 1u << 3,
    XR_TU_RESET_EXTENT      = 1u << 4,
    XR_TU_RESET_DEPTH_COLOR = 1u << 5,
    XR_TU_RESET_FRAME_GAP   = 1u << 6,
    XR_TU_RESET_TIME_GAP    = 1u << 7,
    XR_TU_RESET_FAILURE     = 1u << 8
};

/* A producer asserts the inputs bits ONLY after matching actual GPU resources
 * and metadata to this frame. This descriptor does not replace GPU bindings.
 * epoch identifies a scene/stream lifetime, config a provider/context lifetime;
 * both must be nonzero. frame may be zero. Repeated presents keep the same ID
 * and immutable metadata; the consumer must not invent a fresh frame for them.
 *
 * First shared contract: depth and unjittered motion at render resolution;
 * motion is previous minus current in render pixels, +X right, +Y down.
 * Jitter is the actual projection offset in render pixels, +Y down. An adapter
 * converts signs/scales to its SDK. Linear colour precedes spatial AA and HUD.
 * All camera distances use one unit, fov_y is radians. Infinite far depth uses
 * infinite_far=1, far_plane=0; inverted_depth is independent of that choice.
 * Camera matrices are unjittered, column-major, operating on column vectors.
 * clip_to_previous_clip includes camera motion only; object motion belongs in
 * the velocity image. These structural checks cannot prove captured inputs
 * are semantically correct: the producer still needs debug-view validation.
 * pre_exposure is positive (1 when disabled). delta_ms is game-frame time,
 * not the time between repeated host presents. */
typedef struct {
    uint64_t epoch, frame, config;
    xr_tu_extent render, output;
    xr_tu_image_info color, depth, motion;
    uint32_t inputs;
    enum xr_tu_content content;
    enum xr_tu_encoding encoding;
    enum xr_tu_motion motion_space;
    float jitter_x, jitter_y;
    float near_plane, far_plane, fov_y;
    float view_to_clip[16], clip_to_view[16];
    float clip_to_previous_clip[16], previous_clip_to_clip[16];
    float delta_ms, pre_exposure;
    int inverted_depth, infinite_far;
    int reset; /* explicit producer discontinuity */
} xr_tu_frame;

enum xr_tu_action { XR_TU_FALLBACK, XR_TU_DISPATCH, XR_TU_REUSE };
typedef struct {
    xr_tu_frame last;
    uint64_t revision;
    uint32_t pending_reset;
    int valid;
} xr_tu_history;

typedef struct {
    xr_tu_frame frame;
    uint64_t revision;
    uint32_t issues, reset;
    enum xr_tu_action action;
} xr_tu_plan;

uint32_t xr_tu_frame_issues(const xr_tu_frame *frame);
void xr_tu_history_init(xr_tu_history *history);
/* Main/render consumer thread only. Invalidate when bypassing temporal output,
 * destroying/replacing its resources, or losing the device. */
void xr_tu_history_reset(xr_tu_history *history, uint32_t reason);
/* Preparing never advances history. A REUSE is legal only while the caller
 * still owns the successfully reconstructed output. Missing output -> reset. */
void xr_tu_prepare(const xr_tu_history *history, const xr_tu_frame *frame,
                   xr_tu_plan *plan);
/* Complete only DISPATCH plans, after successful SDK recording AND queue
 * submission with resources retained until completion. Failure invalidates
 * history. A device/submission failure after acceptance must call reset too.
 * Stale/double completion is rejected. Returns 1 when accepted, 0 otherwise. */
int xr_tu_complete(xr_tu_history *history, const xr_tu_plan *plan, int success);
/* Halton pixel offsets for an SDK-approved phase count; no projection changes
 * are made here. Caller must publish the offset actually used by the renderer. */
int xr_tu_jitter(uint64_t index, uint32_t phases, float *x, float *y);

/* Opt-in readiness audit: counts producer identities independently of pacing's
 * new_frame flag. No temporal history is committed by this observer. */
typedef struct {
    uint64_t observations, new_frames, repeats;
    uint64_t epoch, frame;
    xr_tu_extent render, output;
    uint32_t issues;
    int seen;
} xr_tu_audit;
/* Returns 1 on first observation or when dimensions/readiness change. */
int xr_tu_audit_observe(xr_tu_audit *audit, const xr_tu_frame *frame);

#ifdef __cplusplus
}
#endif
#endif
