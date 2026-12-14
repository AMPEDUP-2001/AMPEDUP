#include "nv2a_temporal_math.h"
#include <stdio.h>

static unsigned failures, checks;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "%d: %s\n", __LINE__, #x); } } while (0)

int main(void)
{
    /* A still camera leaves object blur alone. A fast pan shortens only the
     * cap, then restores it in real time independently of refresh rate. */
    const float dt=1000.f/60.f;
    CHECK(nvk_world_pan_limit(1.,dt,0)==.04f);
    CHECK(nvk_world_pan_limit(1.00001,dt,.04f)==.04f);
    CHECK(nvk_world_pan_limit(.97,dt,0)==.016f);
    CHECK(nvk_world_pan_limit(NAN,dt,.02f)==.04f);
    CHECK(nvk_world_pan_limit(.95,NAN,.02f)==.04f);
    CHECK(nvk_world_pan_limit(.95,0,.02f)==.04f);
    CHECK(nvk_world_pan_limit(.95,100,.02f)==.04f);
    float normal=nvk_world_pan_limit(cos(.07),dt,0);
    CHECK(normal>.016f && normal<.04f);
    CHECK(fabsf(normal-nvk_world_pan_limit(cos(.14),2*dt,0))<.0001f);
    CHECK(fabsf(normal-nvk_world_pan_limit(cos(.035),dt*.5f,0))<.0001f);
    float recovery=.016f;
    for (unsigned i=1;i<=4;++i) {
        recovery=nvk_world_pan_limit(1.,dt,recovery);
        CHECK(fabsf(recovery-(.016f+i*.006f))<.000001f);
    }
    CHECK(nvk_world_pan_limit(1.,dt,recovery)==.04f);
    CHECK(fabsf(nvk_world_pan_limit(1.,2*dt,.016f)-.028f)<.000001f);
    CHECK(nvk_world_pan_limit(.9,dt,.032f)==.016f);
    CHECK(nvk_world_pan_limit(1.,dt,.016f)<nvk_world_pan_limit(1.,dt,0));
    /* A translated, rotated, off-axis camera, including homogeneous rescaling. */
    const double right[3] = {0.8,0,-0.6}, up[3] = {0,1,0}, forward[3] = {0.6,0,0.8};
    const double eye[3] = {12,-3,42};
    const double near_plane = 0.2, far_plane = 800;
    double a = far_plane/(far_plane-near_plane), b = -a*near_plane;
    double perspective[16] = {1.3,0,0,0, 0,1.7,0,0, .01,-.02,a,1, 0,0,b,0};
    double view[16] = {0}, composed[16], scaled[16];
    view[15] = 1;
    for (unsigned i = 0; i < 3; ++i) {
        view[i*4] = right[i]; view[i*4+1] = up[i]; view[i*4+2] = forward[i];
        view[12] -= right[i]*eye[i]; view[13] -= up[i]*eye[i]; view[14] -= forward[i]*eye[i];
    }
    nvk_temporal_multiply(perspective, view, composed);
    for (unsigned sample = 0; sample < 3; ++sample) {
        double scale_factor = sample == 0 ? 1 : sample == 1 ? 3.25 : .125;
        for (unsigned i = 0; i < 16; ++i)
            scaled[i] = composed[i]*scale_factor*(i%4 == 1 ? -1 : 1);
        struct nvk_temporal_camera_parameters metadata;
        CHECK(nvk_temporal_decompose_camera(scaled, &metadata));
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(fabs(metadata.position[i]-eye[i]) < 1e-9);
            CHECK(fabs(metadata.right[i]-right[i]) < 1e-9);
            CHECK(fabs(metadata.up[i]-up[i]) < 1e-9);
            CHECK(fabs(metadata.forward[i]-forward[i]) < 1e-9);
        }
        for (unsigned i = 0; i < 16; ++i) CHECK(fabs(metadata.projection[i]-perspective[i]) < 1e-9);
        CHECK(fabs(metadata.near_plane-near_plane) < 1e-9);
        CHECK(fabs(metadata.far_plane-far_plane) < 1e-6);
        CHECK(fabs(metadata.aspect-1.7/1.3) < 1e-9);
    }
    struct nvk_temporal_camera_parameters invalid_metadata;
    struct nvk_temporal_camera_parameters steady={.forward={0,0,1}}, moved=steady;
    CHECK(!nvk_world_fx_camera_cut(&steady,&moved));
    moved.position[0]=1;CHECK(!nvk_world_fx_camera_cut(&steady,&moved));
    moved.position[0]=26;CHECK(nvk_world_fx_camera_cut(&steady,&moved));
    moved=steady;moved.forward[0]=.8;moved.forward[2]=.6;
    CHECK(nvk_world_fx_camera_cut(&steady,&moved));
    moved=steady;moved.forward[2]=NAN;CHECK(nvk_world_fx_camera_cut(&steady,&moved));
    struct nvk_temporal_camera_parameters anchor = {.near_plane=.1,.far_plane=1500,.fov=1.48,.aspect=1.33};
    struct nvk_temporal_camera_parameters noise = anchor;
    noise.near_plane += .0003; noise.far_plane -= 3;
    CHECK(nvk_temporal_projection_close(&anchor,&noise));
    noise.near_plane = .101;
    CHECK(!nvk_temporal_projection_close(&anchor,&noise));
    noise = anchor; noise.far_plane = 1520;
    CHECK(!nvk_temporal_projection_close(&anchor,&noise));
    noise = anchor; noise.fov += .001;
    CHECK(!nvk_temporal_projection_close(&anchor,&noise));
    noise = anchor; noise.projection[8] = .01;
    CHECK(!nvk_temporal_projection_close(&anchor,&noise));
    scaled[0] = NAN;
    CHECK(!nvk_temporal_decompose_camera(scaled, &invalid_metadata));
    memset(scaled, 0, sizeof scaled);
    CHECK(!nvk_temporal_decompose_camera(scaled, &invalid_metadata));
    double identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    double result[16], inverse[16], current[16], previous[16], transform[16], motion[2];
    const float scale[4] = {320, -240, 16777215, 0};
    const float offset[4] = {320.53125f, 240.53125f, 0, 0};
    const float host[8] = {2.0f/640, -2.0f/480, 1.0f/16777215, 0, -1, 1, 0, 0};
    float projection[16] = {1,0,0,0, 0,1,0,0, 0,0,1000.0f/999.9f,-100.0f/999.9f, 0,0,1,0};
    CHECK(nvk_temporal_inverse(identity, inverse));
    for (unsigned i = 0; i < 16; ++i) CHECK(inverse[i] == identity[i]);
    CHECK(nvk_temporal_camera_clip(projection, scale, offset, host, 1, previous));
    CHECK(previous[0] > 0.99999 && previous[5] < -0.99999);
    CHECK(fabs(previous[8] - 0.00166015625) < 1e-6); /* preserve guest pixel centre */
    CHECK(fabs(previous[9] - 0.0022135416667) < 1e-6);
    projection[3] = -1; /* camera moved +1 on X */
    CHECK(nvk_temporal_camera_clip(projection, scale, offset, host, 1, current));
    CHECK(nvk_temporal_inverse(current, inverse));
    nvk_temporal_multiply(previous, inverse, transform);
    nvk_temporal_multiply(current, inverse, result);
    for (unsigned i = 0; i < 16; ++i) CHECK(fabs(result[i] - identity[i]) < 1e-9);
    double depth = projection[10] + projection[11] / 10.0;
    double x = (1 + previous[8]) * 1280 - 0.5;
    double y = (1 + previous[9]) * 960 - 0.5;
    CHECK(nvk_temporal_camera_motion(transform, 2560, 1920, x, y, depth, 0, 0, motion));
    CHECK(fabs(motion[0] - 128) < 0.001 && fabs(motion[1]) < 0.001);
    projection[3] = 0;
    projection[7] = -1; /* camera moved +1 on camera Y; image Y runs down */
    CHECK(nvk_temporal_camera_clip(projection, scale, offset, host, 1, current));
    CHECK(nvk_temporal_inverse(current, inverse));
    nvk_temporal_multiply(previous, inverse, transform);
    CHECK(nvk_temporal_camera_motion(transform, 2560, 1920, x, y, depth, 0, 0, motion));
    CHECK(fabs(motion[0]) < 0.001 && fabs(motion[1] + 96) < 0.001);
    float positive_host[8];
    memcpy(positive_host, host, sizeof host);
    positive_host[1] = -positive_host[1]; positive_host[5] = -positive_host[5];
    CHECK(nvk_temporal_camera_clip(projection, scale, offset, positive_host, 0, result));
    for (unsigned i = 0; i < 16; ++i) CHECK(result[i] == current[i]);
    CHECK(nvk_temporal_camera_motion(identity, 2560, 1920, x, y, depth, 0.25, -0.125, motion));
    CHECK(fabs(motion[0]) < 1e-9 && fabs(motion[1]) < 1e-9);
    CHECK(!nvk_temporal_camera_motion(identity, 0, 1920, x, y, depth, 0, 0, motion));
    CHECK(!nvk_temporal_camera_motion(identity, 2560, 1920, x, y, NAN, 0, 0, motion));
    CHECK(!nvk_temporal_camera_motion(identity, 2560, 1920, x, y, 1.1, 0, 0, motion));
    identity[15] = -1;
    CHECK(!nvk_temporal_camera_motion(identity, 2560, 1920, x, y, depth, 0, 0, motion));
    memset(result, 0, sizeof result);
    CHECK(!nvk_temporal_inverse(result, inverse));
    for (unsigned i = 0; i < 16; ++i) CHECK(inverse[i] == 0);
    result[0] = NAN;
    CHECK(!nvk_temporal_inverse(result, inverse));
    projection[0] = NAN;
    CHECK(!nvk_temporal_camera_clip(projection, scale, offset, host, 1, current));
    printf("temporal_camera: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
