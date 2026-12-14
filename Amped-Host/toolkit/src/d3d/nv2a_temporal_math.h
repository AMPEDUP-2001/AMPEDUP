/* CPU reference for NV2A -> Vulkan clip coordinates and temporal reprojection.
 * Matrix storage here is column-major; source NV2A constants are four rows.
 * Double intermediates matter: the camera matrices include large translations
 * and nearly equal depth rows. No camera or resource identity is inferred. */
#ifndef NV2A_TEMPORAL_MATH_H
#define NV2A_TEMPORAL_MATH_H
#include <math.h>
#include <stdint.h>
#include <string.h>

static inline void nvk_temporal_multiply(const double a[16], const double b[16], double out[16])
{
    double r[16] = {0};
    for (unsigned col = 0; col < 4; ++col)
        for (unsigned row = 0; row < 4; ++row)
            for (unsigned k = 0; k < 4; ++k)
                r[col * 4 + row] += a[k * 4 + row] * b[col * 4 + k];
    memcpy(out, r, sizeof r);
}

static inline int nvk_temporal_inverse(const double matrix[16], double out[16])
{
    double augmented[4][8];
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 8; ++col) {
            double v = col < 4 ? matrix[col * 4 + row] : (col - 4 == row ? 1.0 : 0.0);
            if (!isfinite(v)) { memset(out, 0, 16 * sizeof *out); return 0; }
            augmented[row][col] = v;
        }
    memset(out, 0, 16 * sizeof *out);
    for (unsigned col = 0; col < 4; ++col) {
        unsigned pivot = col;
        for (unsigned row = col + 1; row < 4; ++row)
            if (fabs(augmented[row][col]) > fabs(augmented[pivot][col])) pivot = row;
        if (fabs(augmented[pivot][col]) < 1e-14) return 0;
        for (unsigned j = 0; j < 8; ++j) {
            double swap = augmented[pivot][j];
            augmented[pivot][j] = augmented[col][j];
            augmented[col][j] = swap;
        }
        double divisor = augmented[col][col];
        for (unsigned j = 0; j < 8; ++j) augmented[col][j] /= divisor;
        for (unsigned row = 0; row < 4; ++row) {
            if (row == col) continue;
            double factor = augmented[row][col];
            for (unsigned j = 0; j < 8; ++j) augmented[row][j] -= factor * augmented[col][j];
        }
    }
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 4; ++col) {
            double v = augmented[row][4 + col];
            if (!isfinite(v)) { memset(out, 0, 16 * sizeof *out); return 0; }
            out[col * 4 + row] = v;
        }
    return 1;
}

/* Decompose a conventional left-handed perspective camera with image +Y down.
 * Preserve off-axis pixel-centre terms and remove any common matrix scale.
 * Reject non-perspective/non-rigid cameras instead of inventing SDK metadata. */
struct nvk_temporal_camera_parameters {
    double position[3], right[3], up[3], forward[3];
    double projection[16], inverse_projection[16];
    double near_plane, far_plane, fov, aspect;
};
/* A camera teleport or a >37 degree single-frame turn should never become
 * a long blur streak. World units here match the recovered 0.1..1500 camera. */
static inline int nvk_world_fx_camera_cut(const struct nvk_temporal_camera_parameters *a,
                                         const struct nvk_temporal_camera_parameters *b)
{
    double distance2=0, cosine=0;
    for (unsigned i=0;i<3;++i) {
        double d=a->position[i]-b->position[i];
        distance2+=d*d;cosine+=a->forward[i]*b->forward[i];
    }
    return !isfinite(distance2) || !isfinite(cosine) || distance2>625 || cosine<.8;
}
/* Optional pan limiter. Use the squared chord as a cheap approximation to
 * angular speed, normalized to a 60 Hz frame. Start reducing the longest
 * streaks at 90 degrees/s and reach the minimum at 360 degrees/s. Allow
 * four 60 Hz frames to return from a whip pan to the normal height cap. */
static inline float nvk_world_pan_limit(double cosine, float ms, float previous)
{
    if (!isfinite(cosine) || !isfinite(ms) || ms <= 0.f || ms >= 100.f) return .04f;
    float rate = (1000.f / 60.f) / fmaxf(1.f, ms);
    float t = ((float)(1. - cosine) * rate * rate - .0003427f) / .0051354f;
    t = fminf(1.f, fmaxf(0.f, t));
    float limit = .04f - .024f * t*t*(3.f - 2.f*t);
    if (previous > 0.f)
        limit = fminf(limit, fmaxf(.016f, previous) + .00036f * ms);
    return fmaxf(.016f, limit);
}
static inline int nvk_temporal_decompose_camera(const double m[16],
                                               struct nvk_temporal_camera_parameters *out)
{
    struct nvk_temporal_camera_parameters c = {0};
    for (unsigned i = 0; i < 16; ++i) if (!isfinite(m[i])) return 0;
    double n = sqrt(m[3]*m[3] + m[7]*m[7] + m[11]*m[11]);
    if (n < 1e-8) return 0;
    double ox = 0, oy = 0, a = 0;
    for (unsigned i = 0; i < 3; ++i) {
        c.forward[i] = m[i*4+3]/n;
        ox += m[i*4]*c.forward[i]; oy += m[i*4+1]*c.forward[i];
        a += m[i*4+2]*c.forward[i]/n;
    }
    double fx = 0, fy = 0;
    for (unsigned i = 0; i < 3; ++i) {
        c.right[i] = m[i*4] - ox*c.forward[i];
        c.up[i] = -(m[i*4+1] - oy*c.forward[i]);
        fx += c.right[i]*c.right[i]; fy += c.up[i]*c.up[i];
    }
    fx = sqrt(fx); fy = sqrt(fy);
    if (fx < 1e-8 || fy < 1e-8 || fabs(a) < 1e-8 || fabs(a-1) < 1e-12) return 0;
    double orthogonal = 0;
    for (unsigned i = 0; i < 3; ++i) {
        c.right[i] /= fx; c.up[i] /= fy;
        orthogonal += c.right[i]*c.up[i];
        if (fabs(m[i*4+2]/n - a*c.forward[i]) > 1e-5) return 0;
    }
    if (fabs(orthogonal) > 1e-5) return 0;
    double b = (m[14] - a*m[15])/n;
    c.near_plane = -b/a; c.far_plane = -b/(a-1);
    c.fov = 2*atan(n/fy); c.aspect = fy/fx;
    if (!(c.near_plane > 0 && c.far_plane > c.near_plane)) return 0;
    double eye_matrix[16] = {m[0],m[1],m[3],0, m[4],m[5],m[7],0,
                            m[8],m[9],m[11],0, m[12],m[13],m[15],1};
    double eye_inverse[16];
    if (!nvk_temporal_inverse(eye_matrix, eye_inverse)) return 0;
    for (unsigned i = 0; i < 3; ++i) c.position[i] = eye_inverse[12+i];
    c.projection[0] = fx/n; c.projection[5] = fy/n;
    c.projection[8] = ox/n; c.projection[9] = -oy/n;
    c.projection[10] = a; c.projection[11] = 1; c.projection[14] = b;
    if (!nvk_temporal_inverse(c.projection, c.inverse_projection)) return 0;
    *out = c;
    return 1;
}

/* A composed FP32 world camera loses precision when recovering near/far by
 * subtracting its translated depth rows. Anchor only projection metadata, not
 * camera motion, within a bounded neighbourhood of the ORIGINAL anchor. This
 * must not accumulate tolerance by following the previous noisy sample. */
static inline int nvk_temporal_projection_close(const struct nvk_temporal_camera_parameters *a,
                                                 const struct nvk_temporal_camera_parameters *b)
{
    return fabs(a->near_plane-b->near_plane) <= a->near_plane*.005
        && fabs(a->far_plane-b->far_plane) <= a->far_plane*.005
        && fabs(a->fov-b->fov) <= 1e-5 && fabs(a->aspect-b->aspect) <= 1e-5
        && fabs(a->projection[8]-b->projection[8]) <= 1e-6
        && fabs(a->projection[9]-b->projection[9]) <= 1e-6;
}

/* Apply BOTH the guest viewport epilogue and host screen-to-clip constants.
 * This includes NV2A's fractional pixel centre. Return image-space clip (+Y
 * down): a negative Vulkan viewport height flips the shader's clip Y again.
 * host[0..3] is vp_scale, host[4..7] is vp_off (nv2a_vp_consts.c).
 * Source matrix must be the verified camera transform, not an arbitrary draw. */
static inline int nvk_temporal_camera_clip(const float rows[16], const float scale[4],
                                          const float offset[4], const float host[8],
                                          int negative_viewport_height, double out[16])
{
    for (unsigned col = 0; col < 4; ++col) {
        for (unsigned row = 0; row < 3; ++row) {
            double factor = (double)scale[row] * host[row];
            double bias = (double)offset[row] * host[row] + (row == 2 ? host[3] : host[4 + row]);
            double value = factor * rows[row * 4 + col] + bias * rows[12 + col];
            if (!isfinite(value)) { memset(out, 0, 16 * sizeof *out); return 0; }
            out[col * 4 + row] = value;
        }
        if (!isfinite(rows[12 + col])) { memset(out, 0, 16 * sizeof *out); return 0; }
        out[col * 4 + 3] = rows[12 + col];
        if (negative_viewport_height) out[col * 4 + 1] = -out[col * 4 + 1];
    }
    return 1;
}

/* Reference camera-only motion: previous minus current, render pixels, +Y down.
 * The supplied matrix must map unjittered Vulkan clip -> previous Vulkan clip.
 * Pixel x/y denote integer pixel coordinates; sample at their centres. Remove
 * the current applied jitter before reprojection; the output excludes jitter.
 * This is insufficient for animated/moving geometry and is NOT an SDK gate. */
static inline int nvk_temporal_camera_motion(const double clip_to_previous[16],
                                            uint32_t width, uint32_t height,
                                            double x, double y, double depth,
                                            double jitter_x, double jitter_y,
                                            double motion[2])
{
    double current[4], previous[4] = {0};
    motion[0] = motion[1] = 0;
    if (!width || !height || !isfinite(x) || !isfinite(y) || !isfinite(depth)
        || depth < 0 || depth > 1 || !isfinite(jitter_x) || !isfinite(jitter_y)) return 0;
    current[0] = 2 * (x + 0.5 - jitter_x) / width - 1;
    current[1] = 2 * (y + 0.5 - jitter_y) / height - 1;
    current[2] = depth;
    current[3] = 1;
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 4; ++col)
            previous[row] += clip_to_previous[col * 4 + row] * current[col];
    if (!isfinite(previous[3]) || previous[3] <= 1e-8) return 0;
    motion[0] = (previous[0] / previous[3] - current[0]) * width * 0.5;
    motion[1] = (previous[1] / previous[3] - current[1]) * height * 0.5;
    if (!isfinite(motion[0]) || !isfinite(motion[1])) { motion[0] = motion[1] = 0; return 0; }
    return 1;
}
#endif
