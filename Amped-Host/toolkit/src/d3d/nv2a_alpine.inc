/* Native lighting does not require the temporal SDK's color history, poses,
 * reactive masks, linear encode/decode or motion targets. Both paths use
 * identical current-frame shading before the HUD. */
#define ALPINE_PUSH_GLSL \
    "layout(push_constant) uniform Params{mat4 reprojection;vec4 sizeJitter;uint edges;uint light;uvec2 basis;vec4 planeDepth;vec4 ray;}pc;\n"

static struct {
    TemporalFastPass pass;
    VkPipeline sun;
    struct nvk_buffer disc[2];
    struct nvk_image z, out;
    VkSampler point;
    VkDescriptorPool pool;
    VkDescriptorSet set[2];
    uint64_t serial[2], frames;
    int ready;
} s_alpine;
/* Keep the standard path free of solar resources, even when it uses DLAA.
 * The body deliberately omits #version so we can prepend both directives. */
static int alpine_plumes(void)
{
    static int enabled=-1;
    if (enabled < 0) enabled=alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_SUN") && alpine_option(ALPINE_MATERIALS,"AMPED_TEST_ALPINE_PLUMES");
    return enabled;
}

static int alpine_clouds(void)
{
    static int enabled=-1;
    if (enabled < 0) enabled=alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_SUN") && alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_CLOUDS");
    return enabled;
}

static int alpine_compile(TemporalFastPass *pass,const char *body,const char *name,int binding)
{
    int optics=binding && alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_OPTICS");
    const char *extra=optics ? "#define ALPINE_OPTICS 1\n" : "";
    int sheen=binding && alpine_option(ALPINE_MATERIALS,"AMPED_TEST_ALPINE_SHEEN");
    const char *reflect=sheen ? "#define ALPINE_SHEEN 1\n" : "";
    /* Late weather uses the first pass only for moving powder on the slope.
     * Keep foreground flakes in the unjittered resolve and draw them once. */
    int plumes=binding && alpine_plumes();
    int resolved=plumes && binding==7 && alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_LATE");
    const char *wind= !plumes ? "" : resolved ? "#define ALPINE_PLUMES 2\n" : "#define ALPINE_PLUMES 1\n";
    const int bank=binding && alpine_clouds();
    const char *clouds=bank ? "#define ALPINE_CLOUDS 1\n" : "";
    extern unsigned amped_daylight_active(void);
    const unsigned pack=amped_daylight_active();
    char daylight[96]={0};
    if (pack) snprintf(daylight,sizeof daylight,"#define DAYLIGHT_STRENGTH %u\n#define DAYLIGHT_WARMTH %u\n",pack>>8,pack&255);
    const size_t size=strlen(body)+strlen(extra)+strlen(reflect)+strlen(wind)+strlen(clouds)+strlen(daylight)+80;
    char *source=malloc(size);
    if (!source) return 0;
    if (binding) snprintf(source,size,"#version 450\n#define SUN_BINDING %d\n%s%s%s%s%s%s",binding,extra,reflect,wind,clouds,daylight,body);
    else snprintf(source,size,"#version 450\n%s%s",daylight,body);
    int ok=temporal_fast_compute(pass,source,name);
    free(source);
    if (ok && pack) (fprintf)(stderr,"[DAYLIGHT] compiled %s\n",name);
    if (ok && optics) (fprintf)(stderr,"[ALPINE] ice halo enabled for %s\n",name);
    if (ok && bank) (fprintf)(stderr,"[ALPINE] cloud bank enabled for %s\n",name);
    if (ok && plumes) (fprintf)(stderr,"[ALPINE] spindrift enabled for %s resolved=%d\n",name,resolved);
    if (ok && sheen) (fprintf)(stderr,"[ALPINE] directional sheen enabled for %s\n",name);
    return ok;
}
#define ALPINE_DISC_GLSL \
    "#ifdef SUN_BINDING\nlayout(std430,set=0,binding=SUN_BINDING) readonly buffer Disc {vec4 sun;};\n#endif\n"
/* One small storage buffer for each already-retired descriptor slot. */
static int alpine_sun_slot(struct nvk_buffer *b,VkDescriptorSet set,unsigned binding)
{
    if (!nvk_buffer_new(b,16,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,0)) return 0;
    VkDescriptorBufferInfo info={b->buf,0,16};
    VkWriteDescriptorSet write={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,
        .dstBinding=binding,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&info};
    vkUpdateDescriptorSets(s_dev,1,&write,0,NULL);
    return 1;
}
static VkPipeline alpine_sun_pipeline(VkPipelineLayout layout,int native)
{
    if (!alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_SUN")) return VK_NULL_HANDLE;
    static const char common[] =
        "layout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D sourceColor;layout(set=0,binding=1) uniform sampler2D sourceDepth;\n"
        "layout(std430,set=0,binding=SUN_BINDING) writeonly buffer Disc {vec4 sun;};\n"
        ALPINE_PUSH_GLSL
#include "amped_sun_glsl.inc"
    ;
    char shader[sizeof common+64];
    snprintf(shader,sizeof shader,"#version 450\n#define SUN_BINDING %d\n%s",native?3:7,common);
    TemporalFastPass build={.layout=layout};
    int ok=temporal_fast_compute(&build,shader,"alpine sky disc");
    if (build.modules[0]) vkDestroyShaderModule(s_dev,build.modules[0],NULL);
    return ok ? build.pipeline : VK_NULL_HANDLE;
}
static void alpine_sun_dispatch(VkPipeline sun,TemporalFastPass *pass,VkDescriptorSet set,
                                struct nvk_buffer *buf,TemporalPackParams *pc)
{
    if (!sun || (pc->light&3u)!=3u) return;
    pc->light |= 32u;
    vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,sun);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pass->layout,0,1,&set,0,NULL);
    vkCmdPushConstants(s_cmd,pass->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof *pc,pc);
    vkCmdDispatch(s_cmd,1,1,1);
    VkBufferMemoryBarrier2 b={.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.srcAccessMask=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.dstAccessMask=VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=buf->buf,.offset=0,.size=16};
    VkDependencyInfo di={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.bufferMemoryBarrierCount=1,.pBufferMemoryBarriers=&b};
    vkCmdPipelineBarrier2(s_cmd,&di);
    static int noted;
    if (!noted) {
        noted=1;
        (fprintf)(stderr,"[ALPINE] solar scattering active\n");
    }
}

static int alpine_reference(void)
{
    static int reference = -1;
    if (reference < 0) reference = preview_flag("AMPED_TEST_ALPINE_REFERENCE");
    return reference;
}
static uint32_t alpine_pair(float x, float y)
{
    return (uint16_t)lroundf(32767.f*x) | ((uint32_t)(uint16_t)lroundf(32767.f*y)<<16);
}
static void alpine_parameters(TemporalPackParams *p, const struct nvk_temporal_dispatch *d, unsigned fx)
{
    static int flags = -1;
    if (flags < 0) flags = (preview_flag("AMPED_TEST_ALPINE_SPLIT") ? 4 : 0)
                        | (alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_WEATHER") ? 8 : 0);
    unsigned level=(fx & NV2A_WORLD_LIGHT_MASK)>>NV2A_WORLD_LIGHT_SHIFT;
    /* In Twilight the two sky flags are both set. */
    const int cycle=level==NV2A_WORLD_LIGHT_TWILIGHT;
    const int aurora=cycle || level==NV2A_WORLD_LIGHT_AURORA || level==NV2A_WORLD_LIGHT_AURORA_SNOW;
    const int golden=cycle || level==NV2A_WORLD_LIGHT_GOLDEN || level==NV2A_WORLD_LIGHT_GOLDEN_SNOW;
    const int snow=cycle || level==NV2A_WORLD_LIGHT_FLURRIES || level==NV2A_WORLD_LIGHT_GOLDEN_SNOW
                || level==NV2A_WORLD_LIGHT_AURORA_SNOW;
    p->light=(level>NV2A_WORLD_LIGHT_HIGH ? NV2A_WORLD_LIGHT_HIGH : level)
           | (unsigned)flags | (snow?64u:0u) | (golden?128u:0u);
    /* edges bit 0 belongs to FSR or the resolve fallback. Bit 1 selects
     * the night sky independently of the signed altitude in light. */
    if (aurora) {
        static int logged;
        p->edges|=2u;
        if(!logged){(fprintf)(stderr,"[ALPINE] aurora active\n");logged=1;}
    }
    if (golden) {
        static int logged;
        if (!logged) {
            (fprintf)(stderr,"[ALPINE] golden hour active\n");
            logged=1;
        }
    }
    if (snow || aurora || (level>=NV2A_WORLD_LIGHT_HIGH && alpine_clouds())) {
        /* Stay inside the guaranteed 128-byte push constant block. Retain the
         * two low flags. Give the cycle its own gameplay clock so a switch
         * from a steady preset cannot skip ahead. Time stops in menus. */
        static uint64_t previous, last_ns, clocks[2];
        static int previous_cycle=-1;
        uint64_t prior_elapsed=clocks[cycle], elapsed=prior_elapsed;
        uint64_t stamp=now_ns();
        static int snow_logged;
        if (snow && !snow_logged) { (fprintf)(stderr,"[ALPINE] world-space snow active\n"); snow_logged=1; }
        if (previous_cycle==cycle && previous==s_presents && last_ns && stamp>last_ns && stamp-last_ns<150000000)
            elapsed+=stamp-last_ns;
        clocks[cycle]=elapsed;
        if(cycle) {
            static int audit=-1;
            if(audit<0) audit=preview_flag("AMPED_TEST_ALPINE_CAMERA");
            if(audit && previous_cycle==cycle && previous && previous<s_presents)
                (fprintf)(stderr,"[ALPINE_CLOCK] before_ns=%llu after_ns=%llu real_ns=%llu\n",
                          (unsigned long long)prior_elapsed,(unsigned long long)elapsed,
                          (unsigned long long)(stamp-last_ns));
            if(previous_cycle!=cycle || (audit && (previous!=s_presents || s_presents%120==0)))
                (fprintf)(stderr,"[ALPINE] twilight frame=%llu time_ms=%llu gap=%llu\n",
                          (unsigned long long)s_presents,(unsigned long long)(elapsed/1000000u),
                          (unsigned long long)(previous && previous<s_presents?s_presents-previous:0));
        }
        previous_cycle=cycle; last_ns=stamp; previous=s_presents+1;
        p->edges|=(uint32_t)(elapsed/1000000u)<<2;
    }
    if (snow) {
        float y=d->camera_position[1];
        if (isfinite(y) && fabsf(y)<8191.f) {
            p->light|=(uint32_t)lroundf(y*1024.f)<<8;
        } else p->light&=~64u;
    }
    const float *inv = d->inverse_projection;
    /* Perspective projection always has inverse Z numerator (0,1).
     * Reuse those two words for a world-space cloud projection origin. */
    p->plane_depth[0]=d->camera_position[0]+0.44f*d->camera_position[1];
    p->plane_depth[1]=d->camera_position[2]-0.29f*d->camera_position[1];
    const float *r=d->camera_right, *u=d->camera_up, *f=d->camera_forward;
    /* Image +Y is down, so cross(right, -up) has the opposite sign. */
    if ((r[1]*u[2]-r[2]*u[1])*f[0]+(r[2]*u[0]-r[0]*u[2])*f[1]
        +(r[0]*u[1]-r[1]*u[0])*f[2] > 0.0f) p->light |= 16u;
    p->plane_depth[2]=inv[11]; p->plane_depth[3]=inv[15];
    p->ray[1]=2.0f*tanf(d->camera_fov*0.5f);
    p->ray[0]=p->ray[1]*d->camera_aspect;
    /* Camera basis in image coordinates, +Y down. */
    p->basis[0]=alpine_pair(d->camera_right[0],-d->camera_up[0]);
    p->basis[1]=alpine_pair(d->camera_right[1],-d->camera_up[1]);
    p->ray[2]=d->camera_forward[0]; p->ray[3]=d->camera_forward[1];
}
static void alpine_cleanup(void)
{
    if (s_alpine.pool) vkDestroyDescriptorPool(s_dev,s_alpine.pool,NULL);
    if (s_alpine.point) vkDestroySampler(s_dev,s_alpine.point,NULL);
    if (s_alpine.sun) vkDestroyPipeline(s_dev,s_alpine.sun,NULL);
    for (unsigned i=0;i<2;++i) nvk_buffer_free(&s_alpine.disc[i]);
    temporal_fast_pass_free(&s_alpine.pass);
    nvk_image_free(&s_alpine.z);
    nvk_image_free(&s_alpine.out);
    memset(&s_alpine,0,sizeof s_alpine);
}
static int alpine_init(uint32_t w, uint32_t h)
{
    const int solar=alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_SUN");
    static const char shader[] =
        "layout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D sourceColor;layout(set=0,binding=1) uniform sampler2D sourceDepth;\n"
        "layout(rgba8,set=0,binding=2) writeonly uniform image2D colorOut;\n"
        ALPINE_DISC_GLSL
        ALPINE_PUSH_GLSL
#include "nv2a_alpine_glsl.inc"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy);if(any(greaterThanEqual(p,imageSize(colorOut))))return;\n"
        "vec4 c=texelFetch(sourceColor,p,0);float z=texelFetch(sourceDepth,p,0).r;\n"
        "imageStore(colorOut,p,vec4(alpine(p,z,c.rgb).bgr,c.a));}\n";
    const VkDescriptorType types[]={VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    if (!temporal_fast_layout(&s_alpine.pass,types,3+solar,sizeof(TemporalPackParams),VK_SHADER_STAGE_COMPUTE_BIT)
        || !alpine_compile(&s_alpine.pass,shader,"alpine native lighting",solar ? 3 : 0)
        || !nvk_image_new(&s_alpine.out,VK_FORMAT_R8G8B8A8_UNORM,w,h,1,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    VkSamplerCreateInfo si={.sType=VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter=VK_FILTER_NEAREST,.minFilter=VK_FILTER_NEAREST,
        .addressModeU=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,.addressModeV=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkDescriptorPoolSize sizes[]={{types[0],4},{types[2],2},{types[3],2}};
    VkDescriptorPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=2,.poolSizeCount=2+solar,.pPoolSizes=sizes};
    if (vkCreateSampler(s_dev,&si,NULL,&s_alpine.point)!=VK_SUCCESS ||
        vkCreateDescriptorPool(s_dev,&pi,NULL,&s_alpine.pool)!=VK_SUCCESS) return 0;
    VkDescriptorSetLayout layouts[]={s_alpine.pass.set_layout,s_alpine.pass.set_layout};
    VkDescriptorSetAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool=s_alpine.pool,.descriptorSetCount=2,.pSetLayouts=layouts};
    if (vkAllocateDescriptorSets(s_dev,&ai,s_alpine.set)!=VK_SUCCESS) return 0;
    s_alpine.sun=alpine_sun_pipeline(s_alpine.pass.layout,1);
    if (solar) for (unsigned i=0;i<2;++i) if (!alpine_sun_slot(&s_alpine.disc[i],s_alpine.set[i],3)) return 0;
    nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    return 1;
}
static int alpine_native(RenderTarget *rt,DepthTarget *dt,unsigned fx)
{
    const uint32_t w=rt->hw,h=rt->hh;
    if (!s_temporal_camera.have || s_temporal_camera.frame!=s_presents ||
        !dt->amped_readback || w!=dt->hw || h!=dt->hh) return 1;
    struct nvk_temporal_camera_parameters camera;
    if (!nvk_temporal_decompose_camera(s_temporal_camera.current,&camera)) return 1;
    if (!s_alpine.ready) {
        if (!alpine_init(w,h)) {
            alpine_cleanup();
            s_alpine.ready=-1;
            (fprintf)(stderr,"[ALPINE] lighting unavailable, leaving native scene unchanged\n");
        } else s_alpine.ready=1;
    }
    if (s_alpine.ready<0 || w!=s_alpine.out.w || h!=s_alpine.out.h) return 1;
    if (!dt->alpine_depth && !s_alpine.z.img) {
        if (!nvk_image_new(&s_alpine.z,dt->im.format,w,h,1,VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_ASPECT_DEPTH_BIT)) {
            s_alpine.ready=-1;
            (fprintf)(stderr,"[ALPINE] no depth scratch available, leaving native scene unchanged\n");
            return 1;
        }
        s_alpine.z.aspect=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (!dt->alpine_depth && dt->im.format!=s_alpine.z.format) return 1;
    struct nvk_temporal_dispatch d={0};
    d.camera_fov=(float)camera.fov; d.camera_aspect=(float)camera.aspect;
    for (unsigned i=0;i<16;++i) d.inverse_projection[i]=(float)camera.inverse_projection[i];
    for (unsigned i=0;i<3;++i) {
        d.camera_position[i]=(float)camera.position[i];
        d.camera_right[i]=(float)camera.right[i]; d.camera_up[i]=(float)camera.up[i];
        d.camera_forward[i]=(float)camera.forward[i];
    }
    TemporalPackParams pc={0};
    pc.size_jitter[0]=(float)w; pc.size_jitter[1]=(float)h;
    alpine_parameters(&pc,&d,fx);
    unsigned slot=(unsigned)(s_alpine.frames&1u);
    if (s_alpine.serial[slot] && !serial_wait(s_alpine.serial[slot],NVK_WAIT_FRAME)) return 0;
    VkDescriptorImageInfo infos[]={
        {s_alpine.point,rt->im.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {s_alpine.point,dt->alpine_depth ? dt->alpine_depth : s_alpine.z.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE,s_alpine.out.view,VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[3];
    for (unsigned i=0;i<3;++i) writes[i]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet=s_alpine.set[slot],.dstBinding=i,.descriptorCount=1,.pImageInfo=&infos[i],
        .descriptorType=i<2?VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    vkUpdateDescriptorSets(s_dev,3,writes,0,NULL);
    end_encoder(); ensure_cmd();
    if (!s_cmd) return 0;
    VkImageLayout cl=rt->im.layout,dl=dt->im.layout;
    VkImageCopy copy={.srcSubresource={VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1},
        .dstSubresource={VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1},.extent={w,h,1}};
    if (dt->alpine_depth) {
        nvk_image_to(s_cmd,&dt->im,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        nvk_image_to(s_cmd,&dt->im,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd,&s_alpine.z,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyImage(s_cmd,dt->im.img,dt->im.layout,s_alpine.z.img,s_alpine.z.layout,1,&copy);
        nvk_image_to(s_cmd,&dt->im,dl);
        nvk_image_to(s_cmd,&s_alpine.z,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    nvk_image_to(s_cmd,&rt->im,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    nvk_image_to(s_cmd,&s_alpine.out,VK_IMAGE_LAYOUT_GENERAL);
    alpine_sun_dispatch(s_alpine.sun,&s_alpine.pass,s_alpine.set[slot],&s_alpine.disc[slot],&pc);
    vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_alpine.pass.pipeline);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_alpine.pass.layout,0,1,&s_alpine.set[slot],0,NULL);
    vkCmdPushConstants(s_cmd,s_alpine.pass.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof pc,&pc);
    vkCmdDispatch(s_cmd,(w+7)/8,(h+7)/8,1);
    if (dt->alpine_depth) nvk_image_to(s_cmd,&dt->im,dl);
    /* Byte-compatible RGBA storage to BGRA target, already swizzled in shader. */
    nvk_image_to(s_cmd,&s_alpine.out,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_to(s_cmd,&rt->im,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    copy.srcSubresource.aspectMask=copy.dstSubresource.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;
    vkCmdCopyImage(s_cmd,s_alpine.out.img,s_alpine.out.layout,rt->im.img,rt->im.layout,1,&copy);
    nvk_image_to(s_cmd,&rt->im,cl);
    rt->gen=++s_rt_seq; s_dyn_valid=0; s_tset_last=VK_NULL_HANDLE;
    uint64_t errors=s_submit_errors;
    if (!flush(0,FL_BATCH) || s_failed || errors!=s_submit_errors) return 0;
    s_alpine.serial[slot]=s_next_serial-1;
    if (!s_alpine.frames++)
        (fprintf)(stderr,"[ALPINE] native level=%u size=%ux%u depth=%s scratch_bytes=%llu\n",
            pc.light&3u,w,h,dt->alpine_depth?"shared":"copy",
            (unsigned long long)(s_alpine.z.bytes+s_alpine.out.bytes));
    return 1;
}
