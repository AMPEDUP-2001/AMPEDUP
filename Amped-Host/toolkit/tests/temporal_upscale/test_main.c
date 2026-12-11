/* CPU-only contract/history tests. No Vulkan loader, SDK or GPU is touched. */
#include "temporal_upscale.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    ++failures; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
} } while (0)

static xr_tu_frame frame(uint64_t id)
{
    xr_tu_frame f = {0};
    int i;
    f.epoch = f.config = 1;
    f.frame = id;
    f.render = (xr_tu_extent){1280, 720};
    f.color = f.depth = f.motion = (xr_tu_image_info){f.epoch, f.frame, f.render};
    f.output = (xr_tu_extent){1920, 1080};
    f.inputs = XR_TU_REQUIRED_INPUTS;
    f.content = XR_TU_GAMEPLAY;
    f.encoding = XR_TU_LINEAR_SDR;
    f.motion_space = XR_TU_RENDER_PIXELS_PREVIOUS_MINUS_CURRENT;
    f.near_plane = 0.1f;
    f.far_plane = 10000.0f;
    f.fov_y = 1.0f;
    f.delta_ms = 1000.0f / 60.0f;
    f.pre_exposure = 1.0f;
    for (i = 0; i < 16; i += 5) {
        f.view_to_clip[i] = f.clip_to_view[i] = 1.0f;
        f.clip_to_previous_clip[i] = f.previous_clip_to_clip[i] = 1.0f;
    }
    return f;
}

static void readiness(void)
{
    xr_tu_frame f = frame(0), bad;
    unsigned bit;
    CHECK(xr_tu_frame_issues(&f) == 0);
    CHECK(xr_tu_frame_issues(NULL) == XR_TU_BAD_ARGUMENT);
    for (bit = 1; bit <= XR_TU_EXPOSURE; bit <<= 1) {
        bad = f; bad.inputs &= ~bit;
        CHECK(xr_tu_frame_issues(&bad) == bit);
    }
#define BAD(field, value, issue) do { bad = f; bad.field = (value); \
    CHECK((xr_tu_frame_issues(&bad) & (issue)) != 0); } while (0)
    BAD(render.w, 0, XR_TU_BAD_EXTENT);
    BAD(output.h, 1, XR_TU_BAD_EXTENT);
    BAD(color.size.w, 1, XR_TU_BAD_COLOR_EXTENT);
    BAD(depth.size.w, 1, XR_TU_BAD_DEPTH_EXTENT);
    BAD(motion.size.h, 1, XR_TU_BAD_MOTION_EXTENT);
    BAD(color.frame, 9, XR_TU_STALE_COLOR);
    BAD(depth.frame, 9, XR_TU_STALE_DEPTH);
    BAD(motion.epoch, 2, XR_TU_STALE_MOTION);
    BAD(motion_space, XR_TU_MOTION_UNKNOWN, XR_TU_BAD_MOTION_SPACE);
    BAD(jitter_x, NAN, XR_TU_BAD_JITTER);
    BAD(jitter_y, INFINITY, XR_TU_BAD_JITTER);
    BAD(jitter_x, 0.51f, XR_TU_BAD_JITTER);
    BAD(near_plane, 0.0f, XR_TU_BAD_CAMERA);
    BAD(near_plane, NAN, XR_TU_BAD_CAMERA);
    BAD(far_plane, 0.01f, XR_TU_BAD_CAMERA);
    BAD(fov_y, 3.2f, XR_TU_BAD_CAMERA);
    BAD(inverted_depth, 2, XR_TU_BAD_CAMERA);
    BAD(infinite_far, 2, XR_TU_BAD_CAMERA);
    BAD(view_to_clip[0], INFINITY, XR_TU_BAD_CAMERA);
    BAD(clip_to_view[3], NAN, XR_TU_BAD_CAMERA);
    BAD(clip_to_previous_clip[15], NAN, XR_TU_BAD_CAMERA);
    BAD(previous_clip_to_clip[0], INFINITY, XR_TU_BAD_CAMERA);
    BAD(delta_ms, 0.0f, XR_TU_BAD_FRAME_TIME);
    BAD(delta_ms, NAN, XR_TU_BAD_FRAME_TIME);
    BAD(pre_exposure, -1.0f, XR_TU_BAD_EXPOSURE);
    BAD(pre_exposure, INFINITY, XR_TU_BAD_EXPOSURE);
    BAD(encoding, XR_TU_COLOR_UNKNOWN, XR_TU_BAD_ENCODING);
    BAD(content, XR_TU_MENU, XR_TU_NOT_GAMEPLAY);
    BAD(content, XR_TU_MOVIE, XR_TU_NOT_GAMEPLAY);
    BAD(epoch, 0, XR_TU_BAD_IDENTITY);
    BAD(config, 0, XR_TU_BAD_IDENTITY);
#undef BAD
    bad = f; memset(bad.view_to_clip, 0, sizeof bad.view_to_clip);
    CHECK(xr_tu_frame_issues(&bad) & XR_TU_BAD_CAMERA);
    f.infinite_far = f.inverted_depth = 1; f.far_plane = 0.0f;
    CHECK(xr_tu_frame_issues(&f) == 0);
    f.far_plane = INFINITY;
    CHECK(xr_tu_frame_issues(&f) & XR_TU_BAD_CAMERA);
    f = frame(0); f.output = f.render; /* Native AA is allowed. */
    CHECK(xr_tu_frame_issues(&f) == 0);
}

static void history(void)
{
    xr_tu_history h;
    xr_tu_plan p, stale;
    xr_tu_frame f = frame(0);
    xr_tu_history_init(&h);
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_DISPATCH && (p.reset & XR_TU_RESET_INITIAL));
    CHECK(!h.valid && h.revision == 0); /* prepare never commits */
    stale = p;
    CHECK(xr_tu_complete(&h, &p, 1) && h.valid);
    CHECK(!xr_tu_complete(&h, &stale, 1));
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_REUSE && !p.reset);
    CHECK(!xr_tu_complete(&h, &p, 1));
    f.jitter_x = 0.25f;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_FALLBACK && (p.issues & XR_TU_CHANGED_FRAME));
    f = frame(0); f.clip_to_previous_clip[12] = 0.1f;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_FALLBACK && (p.issues & XR_TU_CHANGED_FRAME));
    f = frame(0); f.delta_ms = 8.0f;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_FALLBACK && (p.issues & XR_TU_CHANGED_FRAME));
    f = frame(f.frame + 1);
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_DISPATCH && !p.reset);
    stale = p;
    CHECK(xr_tu_complete(&h, &p, 0));
    CHECK(!h.valid && (h.pending_reset & XR_TU_RESET_FAILURE));
    CHECK(!xr_tu_complete(&h, &stale, 1));
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_DISPATCH && (p.reset & XR_TU_RESET_FAILURE));
    CHECK(xr_tu_complete(&h, &p, 1));
    f = frame(f.frame + 2);
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_FRAME_GAP);
    CHECK(xr_tu_complete(&h, &p, 1));
    f = frame(f.frame + 1); f.reset = 1;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_EXPLICIT);
    CHECK(xr_tu_complete(&h, &p, 1));
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_REUSE); /* cut reset consumed once per guest frame */
    xr_tu_history_reset(&h, XR_TU_RESET_EXPLICIT); /* e.g. output was freed */
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_DISPATCH && (p.reset & XR_TU_RESET_EXPLICIT));
    stale = p;
    xr_tu_history_reset(&h, XR_TU_RESET_CONFIG);
    CHECK(!xr_tu_complete(&h, &stale, 1));
    xr_tu_prepare(&h, &f, &p);
    CHECK(xr_tu_complete(&h, &p, 1));
    f = frame(f.frame + 1);
    f.content = XR_TU_MOVIE;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_FALLBACK && (p.issues & XR_TU_NOT_GAMEPLAY));
    CHECK(!xr_tu_complete(&h, &p, 1));
    xr_tu_history_reset(&h, XR_TU_RESET_EXPLICIT);
    f = frame(10);
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.action == XR_TU_DISPATCH && p.reset);
    CHECK(xr_tu_complete(&h, &p, 1));
    f = frame(9); /* rewind */
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_FRAME_GAP);
    f = frame(11); ++f.epoch;
    f.color.epoch = f.depth.epoch = f.motion.epoch = f.epoch;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_STREAM);
    f = frame(11); ++f.config;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_CONFIG);
    f = frame(11); f.output.w = 2560;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_EXTENT);
    f = frame(11); f.render = (xr_tu_extent){960, 540};
    f.color.size = f.depth.size = f.motion.size = f.render;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_EXTENT);
    f = frame(11); f.inverted_depth = 1;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_DEPTH_COLOR);
    f = frame(11); f.encoding = XR_TU_LINEAR_HDR;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_DEPTH_COLOR);
    f = frame(11); f.delta_ms = 500.0f;
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_TIME_GAP);
    f = frame(UINT64_MAX);
    xr_tu_prepare(&h, &f, &p); CHECK(xr_tu_complete(&h, &p, 1));
    f = frame(0);
    xr_tu_prepare(&h, &f, &p);
    CHECK(p.reset & XR_TU_RESET_FRAME_GAP);
    xr_tu_prepare(NULL, &f, &p);
    CHECK(p.action == XR_TU_FALLBACK && (p.issues & XR_TU_BAD_ARGUMENT));
    xr_tu_prepare(&h, NULL, &p);
    CHECK(p.action == XR_TU_FALLBACK && (p.issues & XR_TU_BAD_ARGUMENT));
    xr_tu_prepare(&h, &f, NULL);
    CHECK(!xr_tu_complete(NULL, &p, 1));
    CHECK(!xr_tu_complete(&h, NULL, 1));
    xr_tu_history_init(NULL); xr_tu_history_reset(NULL, 0);
}

static void jitter_and_audit(void)
{
    xr_tu_frame f = {0};
    xr_tu_audit a = {0};
    float x, y, rx, ry;
    unsigned i;
    CHECK(xr_tu_jitter(0, 8, &x, &y));
    CHECK(x == 0.0f && fabsf(y + 1.0f / 6.0f) < 0.000001f);
    for (i = 0; i < 1024; ++i) {
        CHECK(xr_tu_jitter(i, 1024, &x, &y));
        CHECK(isfinite(x) && isfinite(y) && x >= -0.5f && x <= 0.5f
              && y >= -0.5f && y <= 0.5f);
        CHECK(xr_tu_jitter(i + 1024, 1024, &rx, &ry));
        CHECK(rx == x && ry == y);
    }
    CHECK(xr_tu_jitter(UINT64_MAX, 8, &x, &y));
    CHECK(!xr_tu_jitter(0, 0, &x, &y) && x == 0 && y == 0);
    CHECK(!xr_tu_jitter(0, 1025, &x, &y));
    CHECK(!xr_tu_jitter(0, 8, NULL, &y));
    CHECK(!xr_tu_jitter(0, 8, &x, NULL));
    f.epoch = f.config = 1;
    f.render = (xr_tu_extent){640, 480};
    f.output = (xr_tu_extent){1280, 960};
    f.inputs = XR_TU_COLOR;
    f.color = (xr_tu_image_info){f.epoch, f.frame, f.render};
    CHECK(xr_tu_audit_observe(&a, &f));
    CHECK(a.issues & XR_TU_MISSING_SCENE);
    CHECK(a.issues & XR_TU_MISSING_DEPTH);
    CHECK(a.issues & XR_TU_MISSING_MOTION);
    CHECK(a.issues & XR_TU_MISSING_JITTER);
    CHECK(!xr_tu_audit_observe(&a, &f));
    CHECK(a.observations == 2 && a.new_frames == 1 && a.repeats == 1);
    ++f.frame;
    f.color.frame = f.frame;
    CHECK(!xr_tu_audit_observe(&a, &f));
    CHECK(a.new_frames == 2 && a.repeats == 1);
    f.output.w = 1920;
    CHECK(xr_tu_audit_observe(&a, &f));
    CHECK(a.new_frames == 2 && a.repeats == 2);
    ++f.epoch;
    f.color.epoch = f.epoch;
    CHECK(!xr_tu_audit_observe(&a, &f) && a.new_frames == 3);
    f = frame(3);
    CHECK(xr_tu_audit_observe(&a, &f) && !a.issues);
    CHECK(!xr_tu_audit_observe(NULL, &f));
    CHECK(!xr_tu_audit_observe(&a, NULL));
}

int main(void)
{
    readiness(); history(); jitter_and_audit();
    printf("temporal_upscale: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
