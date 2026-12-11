#include "temporal_upscale.h"

#include <math.h>
#include <string.h>

static int same_extent(xr_tu_extent a, xr_tu_extent b)
{
    return a.w == b.w && a.h == b.h;
}

static int matrix_present(const float *m)
{
    int i, nonzero = 0;
    for (i = 0; i < 16; ++i) {
        if (!isfinite(m[i]))
            return 0;
        nonzero |= m[i] != 0.0f;
    }
    return nonzero;
}

static int same_frame_metadata(const xr_tu_frame *a, const xr_tu_frame *b)
{
    int i;
    if (a->inputs != b->inputs || a->jitter_x != b->jitter_x || a->jitter_y != b->jitter_y
        || a->delta_ms != b->delta_ms || a->pre_exposure != b->pre_exposure)
        return 0;
    for (i = 0; i < 16; ++i)
        if (a->view_to_clip[i] != b->view_to_clip[i]
            || a->clip_to_view[i] != b->clip_to_view[i]
            || a->clip_to_previous_clip[i] != b->clip_to_previous_clip[i]
            || a->previous_clip_to_clip[i] != b->previous_clip_to_clip[i])
            return 0;
    return 1;
}

uint32_t xr_tu_frame_issues(const xr_tu_frame *f)
{
    uint32_t issues;
    if (!f)
        return XR_TU_BAD_ARGUMENT;
    issues = XR_TU_REQUIRED_INPUTS & ~f->inputs;
    if (!f->render.w || !f->render.h || !f->output.w || !f->output.h
        || f->output.w < f->render.w || f->output.h < f->render.h)
        issues |= XR_TU_BAD_EXTENT;
    if (f->inputs & XR_TU_COLOR) {
        if (!same_extent(f->color.size, f->render))
            issues |= XR_TU_BAD_COLOR_EXTENT;
        if (f->color.epoch != f->epoch || f->color.frame != f->frame)
            issues |= XR_TU_STALE_COLOR;
    }
    if (f->inputs & XR_TU_DEPTH) {
        if (!same_extent(f->depth.size, f->render))
            issues |= XR_TU_BAD_DEPTH_EXTENT;
        if (f->depth.epoch != f->epoch || f->depth.frame != f->frame)
            issues |= XR_TU_STALE_DEPTH;
    }
    if (f->inputs & XR_TU_MOTION) {
        if (!same_extent(f->motion.size, f->render))
            issues |= XR_TU_BAD_MOTION_EXTENT;
        if (f->motion.epoch != f->epoch || f->motion.frame != f->frame)
            issues |= XR_TU_STALE_MOTION;
        if (f->motion_space != XR_TU_RENDER_PIXELS_PREVIOUS_MINUS_CURRENT)
            issues |= XR_TU_BAD_MOTION_SPACE;
    }
    if ((f->inputs & XR_TU_JITTER) &&
        (!isfinite(f->jitter_x) || !isfinite(f->jitter_y)
         || fabsf(f->jitter_x) > 0.5f || fabsf(f->jitter_y) > 0.5f))
        issues |= XR_TU_BAD_JITTER;
    if (f->inputs & XR_TU_CAMERA) {
        if (!isfinite(f->near_plane) || f->near_plane <= 0.0f
            || !isfinite(f->far_plane)
            || (f->infinite_far ? f->far_plane != 0.0f : f->far_plane <= f->near_plane)
            || !isfinite(f->fov_y) || f->fov_y <= 0.0f || f->fov_y >= 3.14159265f
            || (f->infinite_far != 0 && f->infinite_far != 1)
            || (f->inverted_depth != 0 && f->inverted_depth != 1)
            || !matrix_present(f->view_to_clip) || !matrix_present(f->clip_to_view)
            || !matrix_present(f->clip_to_previous_clip)
            || !matrix_present(f->previous_clip_to_clip))
            issues |= XR_TU_BAD_CAMERA;
    }
    if ((f->inputs & XR_TU_FRAME_TIME) && (!isfinite(f->delta_ms) || f->delta_ms <= 0.0f))
        issues |= XR_TU_BAD_FRAME_TIME;
    if ((f->inputs & XR_TU_EXPOSURE) &&
        (!isfinite(f->pre_exposure) || f->pre_exposure <= 0.0f))
        issues |= XR_TU_BAD_EXPOSURE;
    if (f->encoding != XR_TU_LINEAR_SDR && f->encoding != XR_TU_LINEAR_HDR)
        issues |= XR_TU_BAD_ENCODING;
    if (f->content != XR_TU_GAMEPLAY)
        issues |= XR_TU_NOT_GAMEPLAY;
    if (!f->epoch || !f->config)
        issues |= XR_TU_BAD_IDENTITY;
    return issues;
}

void xr_tu_history_init(xr_tu_history *h)
{
    if (h) {
        memset(h, 0, sizeof *h);
        h->pending_reset = XR_TU_RESET_INITIAL;
    }
}

void xr_tu_history_reset(xr_tu_history *h, uint32_t reason)
{
    if (h) {
        h->valid = 0;
        h->pending_reset |= reason ? reason : XR_TU_RESET_EXPLICIT;
        ++h->revision;
    }
}

void xr_tu_prepare(const xr_tu_history *h, const xr_tu_frame *f, xr_tu_plan *p)
{
    const xr_tu_frame *last;
    if (!p)
        return;
    memset(p, 0, sizeof *p);
    p->issues = xr_tu_frame_issues(f);
    if (!h)
        p->issues |= XR_TU_BAD_ARGUMENT;
    if (f)
        p->frame = *f;
    if (!h || p->issues)
        return;
    p->revision = h->revision;
    p->reset = h->pending_reset;
    if (f->reset && (!h->valid || f->epoch != h->last.epoch || f->frame != h->last.frame))
        p->reset |= XR_TU_RESET_EXPLICIT;
    last = &h->last;
    if (!h->valid) {
        p->reset |= XR_TU_RESET_INITIAL;
    } else {
        if (f->epoch != last->epoch)
            p->reset |= XR_TU_RESET_STREAM;
        if (f->config != last->config)
            p->reset |= XR_TU_RESET_CONFIG;
        if (!same_extent(f->render, last->render) || !same_extent(f->output, last->output))
            p->reset |= XR_TU_RESET_EXTENT;
        if (f->encoding != last->encoding || f->inverted_depth != last->inverted_depth
            || f->infinite_far != last->infinite_far || f->near_plane != last->near_plane
            || f->far_plane != last->far_plane || f->fov_y != last->fov_y)
            p->reset |= XR_TU_RESET_DEPTH_COLOR;
        if (f->frame == last->frame && !p->reset) {
            if (!same_frame_metadata(f, last)) {
                p->issues |= XR_TU_CHANGED_FRAME;
                return;
            }
            p->action = XR_TU_REUSE;
            return;
        }
        if (last->frame == UINT64_MAX || f->frame != last->frame + 1)
            p->reset |= XR_TU_RESET_FRAME_GAP;
    }
    if (f->delta_ms > 250.0f)
        p->reset |= XR_TU_RESET_TIME_GAP;
    p->action = XR_TU_DISPATCH;
}

int xr_tu_complete(xr_tu_history *h, const xr_tu_plan *p, int success)
{
    if (!h || !p || p->action != XR_TU_DISPATCH || p->issues
        || p->revision != h->revision || xr_tu_frame_issues(&p->frame))
        return 0;
    if (!success) {
        xr_tu_history_reset(h, XR_TU_RESET_FAILURE);
        return 1;
    }
    h->last = p->frame;
    h->pending_reset = 0;
    h->valid = 1;
    ++h->revision;
    return 1;
}

static float halton(uint32_t n, uint32_t base)
{
    float sum = 0.0f, fraction = 1.0f;
    while (n) {
        fraction /= (float)base;
        sum += fraction * (float)(n % base);
        n /= base;
    }
    return sum;
}

int xr_tu_jitter(uint64_t index, uint32_t phases, float *x, float *y)
{
    uint32_t sample;
    if (x) *x = 0.0f;
    if (y) *y = 0.0f;
    if (!x || !y || !phases || phases > 1024)
        return 0;
    sample = (uint32_t)(index % phases) + 1;
    *x = halton(sample, 2) - 0.5f;
    *y = halton(sample, 3) - 0.5f;
    return 1;
}

int xr_tu_audit_observe(xr_tu_audit *a, const xr_tu_frame *f)
{
    uint32_t issues;
    int changed;
    if (!a || !f)
        return 0;
    issues = xr_tu_frame_issues(f);
    changed = !a->seen || a->issues != issues || !same_extent(a->render, f->render)
              || !same_extent(a->output, f->output);
    ++a->observations;
    if (!a->seen || a->epoch != f->epoch || a->frame != f->frame)
        ++a->new_frames;
    else
        ++a->repeats;
    a->seen = 1;
    a->epoch = f->epoch;
    a->frame = f->frame;
    a->render = f->render;
    a->output = f->output;
    a->issues = issues;
    return changed;
}
