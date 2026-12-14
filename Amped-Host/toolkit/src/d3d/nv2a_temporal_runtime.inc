/* GPU-resident experiment. The bounded proof remains the diagnostic oracle.
 * One queue owns all image transitions. Two upload/descriptor slots are reused
 * only after their accepted submit serial finishes; there are no readbacks. */
enum { TF_ZCOPY, TF_COLOR, TF_DEPTH, TF_MOTION, TF_REACTIVE, TF_CONFIDENCE, TF_OUTPUT, TF_ENCODED, TF_IMAGES };
typedef struct {
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkShaderModule modules[2];
    VkPipeline pipeline;
} TemporalFastPass;
typedef struct {
    VkDescriptorPool pool;
    VkDescriptorSet sets[3];
    struct nvk_buffer indices, sun;
    uint64_t serial;
    VkQueryPool queries;
    int query_pending;
} TemporalFastSlot;
static struct {
    struct nvk_image image[TF_IMAGES];
    TemporalFastPass pack, replay, encode, resolve;
    VkPipeline sun;
    TemporalFastSlot slot[2];
    struct nvk_buffer debug[6]; /* explicit one-shot validation only */
    struct nvk_buffer resolve_debug[2];
    unsigned resolve_oracles;
    VkSampler nearest, linear;
    uint32_t rw, rh, ow, oh;
    xr_tu_history history;
    uint64_t frames, fallbacks, resets;
    uint64_t cpu_ns[6]; /* slot wait, input pack, poses, SDK record, submit, total */
    double gpu_ns[5], timestamp_ns;
    uint64_t gpu_samples;
    uint32_t timestamp_bits;
    int ready, pipelines_ready;
} s_temporal_fast;

static void world_fx_cleanup(void);
static void alpine_cleanup(void);
static int world_rider_focus_on(void);
static struct nvk_image *world_fx_dispatch(TemporalFastSlot *slot, struct nvk_image *source,
    const struct nvk_temporal_dispatch *camera, unsigned levels, int motion_valid, int reset, int rider_available);

static int temporal_direct_resolve_on(void)
{
    static int checked, enabled;
    if (!checked) {
        const char *flag = getenv("AMPED_TEST_TEMPORAL_DIRECT_RESOLVE");
        enabled = flag && !strcmp(flag,"1"); checked = 1;
    }
    return enabled;
}

static void temporal_fast_gpu_sample(TemporalFastSlot *slot)
{
    if (!slot->queries || !slot->query_pending) return;
    uint64_t times[6];
    if (vkGetQueryPoolResults(s_dev,slot->queries,0,6,sizeof times,times,sizeof(uint64_t),VK_QUERY_RESULT_64_BIT)==VK_SUCCESS) {
        uint64_t mask = s_temporal_fast.timestamp_bits == 64 ? UINT64_MAX : ((1ull<<s_temporal_fast.timestamp_bits)-1);
        for (unsigned i=0;i<5;++i) s_temporal_fast.gpu_ns[i] += ((times[i+1]-times[i])&mask)*s_temporal_fast.timestamp_ns;
        ++s_temporal_fast.gpu_samples;
        /* Explicit GPU-timing mode only. Report native FX too, whose normal
         * Windows process exit does not invoke vendor-context cleanup. */
        if (s_temporal_fast.gpu_samples%120==0)
            (fprintf)(stderr,"[WORLD_FX_GPU] samples=%llu pack_ms=%.6f poses_ms=%.6f sdk_ms=%.6f effects_encode_ms=%.6f resolve_ms=%.6f\n",
                (unsigned long long)s_temporal_fast.gpu_samples,
                s_temporal_fast.gpu_ns[0]/(1e6*s_temporal_fast.gpu_samples),s_temporal_fast.gpu_ns[1]/(1e6*s_temporal_fast.gpu_samples),
                s_temporal_fast.gpu_ns[2]/(1e6*s_temporal_fast.gpu_samples),s_temporal_fast.gpu_ns[3]/(1e6*s_temporal_fast.gpu_samples),
                s_temporal_fast.gpu_ns[4]/(1e6*s_temporal_fast.gpu_samples));
    }
    slot->query_pending=0;
}
static void temporal_fast_gpu_stamp(TemporalFastSlot *slot, unsigned index)
{
    if (slot->queries) vkCmdWriteTimestamp(s_cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,slot->queries,index);
}

static void temporal_fast_pass_free(TemporalFastPass *p)
{
    if (p->pipeline) vkDestroyPipeline(s_dev, p->pipeline, NULL);
    for (unsigned i = 0; i < 2; ++i) if (p->modules[i]) vkDestroyShaderModule(s_dev, p->modules[i], NULL);
    if (p->layout) vkDestroyPipelineLayout(s_dev, p->layout, NULL);
    if (p->set_layout) vkDestroyDescriptorSetLayout(s_dev, p->set_layout, NULL);
    memset(p, 0, sizeof *p);
}
static void temporal_fast_gpu_cleanup(int idle)
{
    if (!idle) return;
    world_fx_cleanup();
    alpine_cleanup();
    for (unsigned i=0;i<2;++i) temporal_fast_gpu_sample(&s_temporal_fast.slot[i]);
    if (s_temporal_fast.sun) vkDestroyPipeline(s_dev,s_temporal_fast.sun,NULL);
    temporal_fast_pass_free(&s_temporal_fast.pack);
    temporal_fast_pass_free(&s_temporal_fast.replay);
    temporal_fast_pass_free(&s_temporal_fast.encode);
    temporal_fast_pass_free(&s_temporal_fast.resolve);
    for (unsigned i = 0; i < 2; ++i) {
        if (s_temporal_fast.slot[i].pool) vkDestroyDescriptorPool(s_dev, s_temporal_fast.slot[i].pool, NULL);
        if (s_temporal_fast.slot[i].queries) vkDestroyQueryPool(s_dev,s_temporal_fast.slot[i].queries,NULL);
        nvk_buffer_free(&s_temporal_fast.slot[i].indices);
        nvk_buffer_free(&s_temporal_fast.slot[i].sun);
    }
    for (unsigned i = 0; i < TF_IMAGES; ++i) nvk_image_free(&s_temporal_fast.image[i]);
    for (unsigned i = 0; i < 6; ++i) nvk_buffer_free(&s_temporal_fast.debug[i]);
    for (unsigned i = 0; i < 2; ++i) nvk_buffer_free(&s_temporal_fast.resolve_debug[i]);
    if (s_temporal_fast.nearest) vkDestroySampler(s_dev, s_temporal_fast.nearest, NULL);
    if (s_temporal_fast.linear) vkDestroySampler(s_dev, s_temporal_fast.linear, NULL);
    if (s_temporal_fast.ready)
        (fprintf)(stderr, "[TEMPORAL_FAST] submitted=%llu spatial_fallbacks=%llu resets=%llu; GPU resident, no readbacks\n",
                  (unsigned long long)s_temporal_fast.frames, (unsigned long long)s_temporal_fast.fallbacks,
                  (unsigned long long)s_temporal_fast.resets);
    if (s_temporal_fast.frames)
        (fprintf)(stderr,"[TEMPORAL_FAST_CPU] mean_ms wait=%.4f pack=%.4f poses=%.4f sdk=%.4f submit=%.4f total=%.4f\n",
            s_temporal_fast.cpu_ns[0]/(1e6*s_temporal_fast.frames),s_temporal_fast.cpu_ns[1]/(1e6*s_temporal_fast.frames),
            s_temporal_fast.cpu_ns[2]/(1e6*s_temporal_fast.frames),s_temporal_fast.cpu_ns[3]/(1e6*s_temporal_fast.frames),
            s_temporal_fast.cpu_ns[4]/(1e6*s_temporal_fast.frames),s_temporal_fast.cpu_ns[5]/(1e6*s_temporal_fast.frames));
    if (s_temporal_fast.frames && s_temporal_hook_ns[0])
        (fprintf)(stderr,"[TEMPORAL_FAST_HOOKS] mean_ms projection=%.4f correspondence=%.4f\n",
            s_temporal_hook_ns[0]/(1e6*s_temporal_fast.frames),s_temporal_hook_ns[1]/(1e6*s_temporal_fast.frames));
    if (s_temporal_fast.frames && s_temporal_hook_ns[1])
        (fprintf)(stderr,"[TEMPORAL_FAST_RECORD] mean_ms guards=%.4f hash=%.4f camera=%.4f snapshot=%.4f snapshot_MiB=%.4f\n",
            s_temporal_record_ns[0]/(1e6*s_temporal_fast.frames),s_temporal_record_ns[1]/(1e6*s_temporal_fast.frames),
            s_temporal_record_ns[2]/(1e6*s_temporal_fast.frames),s_temporal_record_ns[3]/(1e6*s_temporal_fast.frames),
            s_temporal_snapshot_bytes/(1048576.0*s_temporal_fast.frames));
    if (s_temporal_fast.gpu_samples)
        (fprintf)(stderr,"[TEMPORAL_FAST_GPU] samples=%llu mean_ms pack=%.4f poses=%.4f sdk=%.4f encode=%.4f resolve=%.4f\n",
            (unsigned long long)s_temporal_fast.gpu_samples,s_temporal_fast.gpu_ns[0]/(1e6*s_temporal_fast.gpu_samples),
            s_temporal_fast.gpu_ns[1]/(1e6*s_temporal_fast.gpu_samples),s_temporal_fast.gpu_ns[2]/(1e6*s_temporal_fast.gpu_samples),
            s_temporal_fast.gpu_ns[3]/(1e6*s_temporal_fast.gpu_samples),s_temporal_fast.gpu_ns[4]/(1e6*s_temporal_fast.gpu_samples));
    memset(&s_temporal_fast, 0, sizeof s_temporal_fast);
}
static int temporal_fast_layout(TemporalFastPass *p, const VkDescriptorType *types, uint32_t n,
                                 uint32_t push_bytes, VkShaderStageFlags stages)
{
    VkDescriptorSetLayoutBinding bindings[8] = {0};
    if (n > 8) return 0;
    for (unsigned i = 0; i < n; ++i) bindings[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = n, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(s_dev, &si, NULL, &p->set_layout) != VK_SUCCESS) return 0;
    VkPushConstantRange range = {stages, 0, push_bytes};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &p->set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    return vkCreatePipelineLayout(s_dev, &li, NULL, &p->layout) == VK_SUCCESS;
}
static int temporal_fast_compute(TemporalFastPass *p, const char *shader, const char *name)
{
    p->modules[0] = module_from_glsl(NVK_STAGE_COMPUTE, shader, name);
    if (!p->modules[0]) return 0;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = p->modules[0], .pName = "main"}, .layout = p->layout};
    return vkCreateComputePipelines(s_dev, VK_NULL_HANDLE, 1, &ci, NULL, &p->pipeline) == VK_SUCCESS;
}
/* FSR consumes a reactive mask. Limit the extra history rejection to moving
 * depth silhouettes. On uniform surfaces valid history remains untouched.
 * Use the same rule for the world and for visible skinned rider fragments. */
#define AMPED_EDGE_MASK_GLSL \
    "float edgeMask(ivec2 p,float z,vec2 velocity){\n" \
    " if((pc.edges&1u)==0u)return 0.0;\n" \
    " ivec2 last=textureSize(sourceDepth,0)-1;\n" \
    " vec4 d=vec4(texelFetch(sourceDepth,max(p-ivec2(1,0),ivec2(0)),0).r,\n" \
    "             texelFetch(sourceDepth,min(p+ivec2(1,0),last),0).r,\n" \
    "             texelFetch(sourceDepth,max(p-ivec2(0,1),ivec2(0)),0).r,\n" \
    "             texelFetch(sourceDepth,min(p+ivec2(0,1),last),0).r);\n" \
    " vec4 gap=abs(d-z)/max(1.0-min(d,vec4(z)),vec4(0.000002));\n" \
    " float discontinuity=max(max(gap.x,gap.y),max(gap.z,gap.w));\n" \
    " return 0.30*smoothstep(0.12,0.5,discontinuity)*smoothstep(0.5,3.0,length(velocity));}\n"

typedef struct {
    float matrix[16], size_jitter[4];
    uint32_t edges, light, basis[2];
    float plane_depth[4], ray[4];
} TemporalPackParams;
_Static_assert(sizeof(TemporalPackParams) == 128, "Vulkan push constant layout");
#include "nv2a_alpine.inc"

/* Shader layouts and pipelines have no dependency on the current render size.
 * Keep framebuffer-sized allocations lazy, even for an early pipeline warmup. */
static int temporal_fast_pipelines(int solar)
{
    static const char pack_shader[] =
        "layout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D sourceColor;layout(set=0,binding=1) uniform sampler2D sourceDepth;\n"
        "layout(rgba16f,set=0,binding=2) writeonly uniform image2D colorOut;\n"
        "layout(r32f,set=0,binding=3) writeonly uniform image2D depthOut;\n"
        "layout(rg16f,set=0,binding=4) writeonly uniform image2D motionOut;\n"
        "layout(r8,set=0,binding=5) writeonly uniform image2D reactiveOut;\n"
        "layout(r8ui,set=0,binding=6) writeonly uniform uimage2D confidenceOut;\n"
        ALPINE_DISC_GLSL
        ALPINE_PUSH_GLSL
        AMPED_EDGE_MASK_GLSL
#include "nv2a_alpine_glsl.inc"
        "vec3 linearize(vec3 c){return mix(c/12.92,pow((c+0.055)/1.055,vec3(2.4)),greaterThan(c,vec3(0.04045)));}\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy);ivec2 size=imageSize(colorOut);\n"
        " if(any(greaterThanEqual(p,size)))return;float z=texelFetch(sourceDepth,p,0).r;\n"
        " vec2 current=(vec2(p)+0.5-pc.sizeJitter.zw)/vec2(size)*2.0-1.0;\n"
        " vec4 previous=pc.reprojection*vec4(current,z,1);\n"
        " bool valid=previous.w>1e-8&&!any(isnan(previous))&&!any(isinf(previous));\n"
        " vec2 motion=valid?(previous.xy/previous.w-current)*vec2(size)*0.5:vec2(0);\n"
        " valid=valid&&!any(isnan(motion))&&!any(isinf(motion))&&all(lessThanEqual(abs(motion),vec2(size)));\n"
        " vec4 c=texelFetch(sourceColor,p,0);if(pc.light!=0u)c.rgb=alpine(p,z,c.rgb);\n"
        " imageStore(colorOut,p,vec4(linearize(c.rgb),c.a));\n"
        " imageStore(depthOut,p,vec4(z));imageStore(motionOut,p,vec4(valid?motion:vec2(0),0,0));\n"
        " imageStore(reactiveOut,p,vec4(valid?edgeMask(p,z,motion):0.9));imageStore(confidenceOut,p,uvec4(valid?1u:0u));}\n";
    static const char replay_vs[] =
        "#version 450\nlayout(location=0) in vec4 currentClip;layout(location=1) in vec4 previousClip;\n"
        "layout(location=0) out vec4 current;layout(location=1) out vec4 previous;\n"
        "void main(){gl_Position=currentClip;current=currentClip;previous=previousClip;}\n";
    static const char replay_fs[] =
        "#version 450\nlayout(location=0) in vec4 current;layout(location=1) in vec4 previous;\n"
        "layout(set=0,binding=0) uniform sampler2D sourceDepth;\n"
        "layout(push_constant) uniform Params{mat4 reprojection;vec4 sizeJitter;uint edges;}pc;\n"
        AMPED_EDGE_MASK_GLSL
        "layout(location=0) out vec2 motionOut;layout(location=1) out uint confidenceOut;layout(location=2) out float reactiveOut;\n"
        "void main(){ivec2 p=ivec2(gl_FragCoord.xy);float z=texelFetch(sourceDepth,p,0).r;\n"
        " if(abs(gl_FragCoord.z-z)>1.1920929e-7||current.w<=1e-8)discard;\n"
        " bool valid=previous.w>1e-8&&!any(isnan(previous))&&!any(isinf(previous));\n"
        " vec2 motion=valid?(previous.xy/previous.w-current.xy/current.w)*pc.sizeJitter.xy*vec2(0.5,-0.5):vec2(0);\n"
        " valid=valid&&!any(isnan(motion))&&!any(isinf(motion))&&all(lessThanEqual(abs(motion),pc.sizeJitter.xy));\n"
        " motionOut=valid?motion:vec2(0);confidenceOut=valid?2u:3u;reactiveOut=valid?edgeMask(p,z,motion):0.9;}\n";
#undef AMPED_EDGE_MASK_GLSL
    static const char encode_shader[] =
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D reconstructed;layout(set=0,binding=1) uniform sampler2D original;\n"
        "layout(rgba8,set=0,binding=2) writeonly uniform image2D encoded;\n"
#include "amped_weather_resolve.inc"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy),size=imageSize(encoded);\n"
        " if(any(greaterThanEqual(p,size)))return;vec2 uv=(vec2(p)+0.5)/vec2(size)+pc.sizeJitter.zw/pc.sizeJitter.xy;\n"
        " vec4 base=textureLod(original,uv,0);vec3 c=(pc.edges&1u)!=0u?base.rgb:texelFetch(reconstructed,p,0).rgb;\n"
        " c=max(c,vec3(0));vec3 s=mix(c*12.92,1.055*pow(c,vec3(1.0/2.4))-0.055,greaterThan(c,vec3(0.0031308)));\n"
        " imageStore(encoded,p,vec4(weather(clamp(s,0.0,1.0),(vec2(p)+.5)/vec2(size),vec2(size)),base.a));}\n";
    static const char resolve_vs[] =
        "#version 450\nvoid main(){vec2 p=vec2((gl_VertexIndex<<1)&2,gl_VertexIndex&2);"
        "gl_Position=vec4(p*2.0-1.0,0,1);}\n";
    static const char resolve_fs[] =
        "#version 450\nlayout(set=0,binding=0) uniform sampler2D reconstructed;"
        "layout(set=0,binding=1) uniform sampler2D original;\n"
        "layout(location=0) out vec4 result;"
#include "amped_weather_resolve.inc"
        "void main(){ivec2 p=ivec2(gl_FragCoord.xy);vec2 size=vec2(textureSize(reconstructed,0));\n"
        " vec2 uv=(vec2(p)+0.5)/size+pc.sizeJitter.zw/pc.sizeJitter.xy;\n"
        " vec4 base=textureLod(original,uv,0);vec3 c=(pc.edges&1u)!=0u?base.rgb:texelFetch(reconstructed,p,0).rgb;\n"
        " c=max(c,vec3(0));vec3 s=mix(c*12.92,1.055*pow(c,vec3(1.0/2.4))-0.055,greaterThan(c,vec3(0.0031308)));\n"
        " result=vec4(weather(clamp(s,0.0,1.0),(vec2(p)+.5)/vec2(size),vec2(size)),base.a);}\n";
    const VkDescriptorType pack_types[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    const VkDescriptorType replay_types[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    const VkDescriptorType encode_types[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    if (!temporal_fast_layout(&s_temporal_fast.pack, pack_types, 7+solar, sizeof(TemporalPackParams), VK_SHADER_STAGE_COMPUTE_BIT)
        || !alpine_compile(&s_temporal_fast.pack, pack_shader, "temporal resident input pack",solar ? 7 : 0)
        || !temporal_fast_layout(&s_temporal_fast.replay, replay_types, 1, sizeof(TemporalPackParams), VK_SHADER_STAGE_FRAGMENT_BIT)
        || !temporal_fast_layout(&s_temporal_fast.encode, encode_types, 4, sizeof(TemporalPackParams),
            VK_SHADER_STAGE_COMPUTE_BIT | (temporal_direct_resolve_on() ? VK_SHADER_STAGE_FRAGMENT_BIT : 0))
        || !temporal_fast_compute(&s_temporal_fast.encode, encode_shader, "temporal resident output")) return 0;
    TemporalFastPass *p = &s_temporal_fast.replay;
    p->modules[0] = module_from_glsl(NVK_STAGE_VERTEX, replay_vs, "temporal resident rider VS");
    p->modules[1] = module_from_glsl(NVK_STAGE_FRAGMENT, replay_fs, "temporal resident rider FS");
    if (!p->modules[0] || !p->modules[1]) return 0;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = p->modules[0], .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = p->modules[1], .pName = "main"}};
    VkVertexInputBindingDescription vb = {0, 64, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[2] = {{0,0,VK_FORMAT_R32G32B32A32_SFLOAT,32}, {1,0,VK_FORMAT_R32G32B32A32_SFLOAT,48}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb, .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo ra = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blends[3] = {{.colorWriteMask=15}, {.colorWriteMask=15}, {.colorWriteMask=15}};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 3, .pAttachments = blends};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 4, .pDynamicStates = dyn};
    VkFormat targets[3] = {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8_UINT, VK_FORMAT_R8_UNORM};
    VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 3, .pColorAttachmentFormats = targets};
    VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
        .pRasterizationState = &ra, .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = p->layout};
    if (vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &gi, NULL, &p->pipeline) != VK_SUCCESS) return 0;
    if (temporal_direct_resolve_on()) {
        TemporalFastPass *resolve=&s_temporal_fast.resolve;
        resolve->modules[0]=module_from_glsl(NVK_STAGE_VERTEX,resolve_vs,"temporal direct resolve VS");
        resolve->modules[1]=module_from_glsl(NVK_STAGE_FRAGMENT,resolve_fs,"temporal direct resolve FS");
        if (!resolve->modules[0] || !resolve->modules[1]) return 0;
        stages[0].module=resolve->modules[0]; stages[1].module=resolve->modules[1];
        VkPipelineVertexInputStateCreateInfo empty={.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState single={.colorWriteMask=15};
        VkPipelineColorBlendStateCreateInfo blend={.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount=1,.pAttachments=&single};
        VkFormat format=VK_FORMAT_B8G8R8A8_UNORM;
        VkPipelineRenderingCreateInfo target={.sType=VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount=1,.pColorAttachmentFormats=&format};
        gi.pNext=&target;gi.pVertexInputState=&empty;gi.pColorBlendState=&blend;
        gi.layout=s_temporal_fast.encode.layout;
        if (vkCreateGraphicsPipelines(s_dev,VK_NULL_HANDLE,1,&gi,NULL,&resolve->pipeline)!=VK_SUCCESS) return 0;
        (fprintf)(stderr,"[TEMPORAL_RESOLVE] direct color-attachment output; no intermediate encode/blit\n");
    }
    s_temporal_fast.sun=alpine_sun_pipeline(s_temporal_fast.pack.layout,0);
    s_temporal_fast.pipelines_ready=1;
    return 1;
}

static int temporal_fast_init(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, VkFormat depth_format)
{
    if (s_temporal_fast.ready)
        return rw == s_temporal_fast.rw && rh == s_temporal_fast.rh && ow == s_temporal_fast.ow && oh == s_temporal_fast.oh;
    s_temporal_fast.rw = rw; s_temporal_fast.rh = rh; s_temporal_fast.ow = ow; s_temporal_fast.oh = oh;
    VkFormat formats[TF_IMAGES] = {depth_format, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT,
        VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
    for (unsigned i = 0; i < TF_IMAGES; ++i) {
        if (i == TF_ZCOPY && depth_format == VK_FORMAT_UNDEFINED) continue;
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (i == TF_ZCOPY) usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (i == TF_MOTION || i == TF_REACTIVE || i == TF_CONFIDENCE) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (!nvk_image_new(&s_temporal_fast.image[i], formats[i], i >= TF_OUTPUT ? ow : rw, i >= TF_OUTPUT ? oh : rh, 1,
                           usage, i == TF_ZCOPY ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
    }
    s_temporal_fast.image[TF_ZCOPY].aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (nvk_core_get()->validation)
        for (unsigned i=0;i<TF_IMAGES;++i)
            (fprintf)(stderr,"[TEMPORAL_FAST_IMAGE] index=%u image=0x%llX\n",i,
                (unsigned long long)(uintptr_t)s_temporal_fast.image[i].img);
    VkSamplerCreateInfo sampler = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (vkCreateSampler(s_dev, &sampler, NULL, &s_temporal_fast.nearest) != VK_SUCCESS) return 0;
    sampler.minFilter = sampler.magFilter = VK_FILTER_LINEAR;
    if (vkCreateSampler(s_dev, &sampler, NULL, &s_temporal_fast.linear) != VK_SUCCESS) return 0;
    const int solar=alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_SUN");
    if (!s_temporal_fast.pipelines_ready && !temporal_fast_pipelines(solar)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        TemporalFastSlot *slot = &s_temporal_fast.slot[i];
        VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,6}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,6}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1}};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 3, .poolSizeCount = 2+solar, .pPoolSizes = sizes};
        if (vkCreateDescriptorPool(s_dev, &pi, NULL, &slot->pool) != VK_SUCCESS) return 0;
        VkDescriptorSetLayout layouts[] = {s_temporal_fast.pack.set_layout, s_temporal_fast.replay.set_layout, s_temporal_fast.encode.set_layout};
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = slot->pool, .descriptorSetCount = 3, .pSetLayouts = layouts};
        if (vkAllocateDescriptorSets(s_dev, &ai, slot->sets) != VK_SUCCESS
            || (solar && !alpine_sun_slot(&slot->sun,slot->sets[0],7))
            || !nvk_buffer_new(&slot->indices, 16u*65536u*4u, VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                              |(world_rider_focus_on()?VK_BUFFER_USAGE_STORAGE_BUFFER_BIT:0),
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
            || !slot->indices.map) return 0;
    }
    if (getenv("AMPED_TEST_TEMPORAL_GPU_TIMING")) {
        const struct nvk_core *core=nvk_core_get();
        VkPhysicalDeviceProperties props;vkGetPhysicalDeviceProperties(core->phys,&props);
        uint32_t count=0;vkGetPhysicalDeviceQueueFamilyProperties(core->phys,&count,NULL);
        VkQueueFamilyProperties *families=calloc(count,sizeof *families);
        if (families) {
            vkGetPhysicalDeviceQueueFamilyProperties(core->phys,&count,families);
            if (core->qfam<count) s_temporal_fast.timestamp_bits=families[core->qfam].timestampValidBits;
            free(families);
        }
        s_temporal_fast.timestamp_ns=props.limits.timestampPeriod;
        if (s_temporal_fast.timestamp_bits && s_temporal_fast.timestamp_bits<=64 && s_temporal_fast.timestamp_ns>0)
            for (unsigned i=0;i<2;++i) {
                VkQueryPoolCreateInfo qi={.sType=VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,.queryType=VK_QUERY_TYPE_TIMESTAMP,.queryCount=6};
                if (vkCreateQueryPool(s_dev,&qi,NULL,&s_temporal_fast.slot[i].queries)!=VK_SUCCESS) return 0;
            }
    }
    xr_tu_history_init(&s_temporal_fast.history);
    s_temporal_fast.ready = 1;
    nvk_temporal_sdk_set_cleanup(temporal_private_gpu_cleanup);
    nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    return 1;
}

/* A single explicitly requested snapshot is the numerical oracle for the
 * resident producer. It is never part of a pacing run or the normal runtime. */
static int temporal_fast_debug(uint64_t frame, unsigned meshes)
{
    if (!getenv("AMPED_TEST_TEMPORAL_FAST_SNAPSHOT") || s_temporal_fast.frames != 10) return 1;
    const unsigned indices[6] = {TF_DEPTH,TF_MOTION,TF_CONFIDENCE,TF_REACTIVE,TF_COLOR,TF_OUTPUT};
    const unsigned bytes[6] = {4,4,1,1,8,8};
    const char *names[6] = {".fast.depth.f32",".fast.motion.f16",".fast.confidence.u8",
                           ".fast.reactive.u8",".fast.color.f16",".fast.output.f16"};
    ensure_cmd();
    if (!s_cmd) return 0;
    for (unsigned i = 0; i < 6; ++i) {
        struct nvk_image *image = &s_temporal_fast.image[indices[i]];
        if (!nvk_buffer_new(&s_temporal_fast.debug[i],(VkDeviceSize)image->w*image->h*bytes[i],VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
            || !s_temporal_fast.debug[i].map) return 0;
        VkImageLayout layout = image->layout;
        nvk_image_to(s_cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={image->w,image->h,1}};
        vkCmdCopyImageToBuffer(s_cmd,image->img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,s_temporal_fast.debug[i].buf,1,&copy);
        nvk_image_to(s_cmd,image,layout);
    }
    VkMemoryBarrier2 barrier={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,.srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dependency={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&barrier};
    vkCmdPipelineBarrier2(s_cmd,&dependency);
    VkDeviceSize saved[RING_N];memcpy(saved,s_ring_pos,sizeof saved);
    uint64_t errors=s_submit_errors;
    if (!flush(1,FL_READBACK) || s_failed || errors!=s_submit_errors) return 0;
    memcpy(s_ring_pos,saved,sizeof saved);
    int ok=1;
    for (unsigned i=0;i<6;++i) {
        ok &= scene_depth_file(names[i],s_temporal_fast.debug[i].map,(size_t)s_temporal_fast.debug[i].size);
        nvk_buffer_free(&s_temporal_fast.debug[i]);
    }
    char metadata[4096]; int used=snprintf(metadata,sizeof metadata,
        "{\"frame\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"meshes\":%u,\"jitter\":[%.9g,%.9g],\"clip_to_previous\":[",
        (unsigned long long)frame,s_temporal_fast.rw,s_temporal_fast.rh,s_temporal_fast.ow,s_temporal_fast.oh,
        meshes,s_temporal_jitter[0],s_temporal_jitter[1]);
    double inverse[16],matrix[16];
    if (!nvk_temporal_inverse(s_temporal_camera.current,inverse)) return 0;
    nvk_temporal_multiply(s_temporal_camera.previous,inverse,matrix);
    for (unsigned i=0;i<16;++i) used+=snprintf(metadata+used,sizeof metadata-(size_t)used,"%s%.17g",i?",":"",matrix[i]);
    used+=snprintf(metadata+used,sizeof metadata-(size_t)used,"]}");
    ok &= scene_depth_file(".fast.json",metadata,(size_t)used);
    (fprintf)(stderr,"[TEMPORAL_FAST] one-shot GPU validation snapshot=%d frame=%llu; excludes timing comparisons\n",ok,(unsigned long long)frame);
    return ok;
}

static void temporal_encode_reference(TemporalFastSlot *slot, const void *parameters)
{
    struct nvk_image *encoded=&s_temporal_fast.image[TF_ENCODED];
    nvk_image_to(s_cmd,encoded,VK_IMAGE_LAYOUT_GENERAL);
    vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_temporal_fast.encode.pipeline);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_temporal_fast.encode.layout,0,1,&slot->sets[2],0,NULL);
    vkCmdPushConstants(s_cmd,s_temporal_fast.encode.layout,VK_SHADER_STAGE_COMPUTE_BIT
        | (temporal_direct_resolve_on()?VK_SHADER_STAGE_FRAGMENT_BIT:0),0,sizeof(TemporalPackParams),parameters);
    vkCmdDispatch(s_cmd,(encoded->w+7)/8,(encoded->h+7)/8,1);
}

static void temporal_resolve_direct(RenderTarget *rt, TemporalFastSlot *slot, const void *parameters)
{
    nvk_image_to(s_cmd,&rt->im,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color={.sType=VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView=rt->im.view,.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE,.storeOp=VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo rendering={.sType=VK_STRUCTURE_TYPE_RENDERING_INFO,.renderArea={{0,0},{rt->hw,rt->hh}},
        .layerCount=1,.colorAttachmentCount=1,.pColorAttachments=&color};
    vkCmdBeginRendering(s_cmd,&rendering);
    VkViewport viewport={0,(float)rt->hh,(float)rt->hw,-(float)rt->hh,0,1};
    VkRect2D scissor={{0,0},{rt->hw,rt->hh}};
    vkCmdSetViewport(s_cmd,0,1,&viewport);vkCmdSetScissor(s_cmd,0,1,&scissor);
    vkCmdSetCullMode(s_cmd,VK_CULL_MODE_NONE);vkCmdSetFrontFace(s_cmd,VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,s_temporal_fast.resolve.pipeline);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,s_temporal_fast.encode.layout,0,1,&slot->sets[2],0,NULL);
    vkCmdPushConstants(s_cmd,s_temporal_fast.encode.layout,VK_SHADER_STAGE_COMPUTE_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(TemporalPackParams),parameters);
    vkCmdDraw(s_cmd,3,1,0,0);
    vkCmdEndRendering(s_cmd);
}

/* Explicit intrusive oracle: both paths consume the SAME SDK/colour buffers,
 * mode and jitter in one frame. It never runs in timing or normal gameplay.
 * A real spatial fallback is checked independently when it first occurs. */
static int temporal_resolve_oracle(RenderTarget *rt, TemporalFastSlot *slot,
                                    const void *parameters, int reconstructed)
{
    unsigned bit=reconstructed?1u:2u;
    if (!getenv("AMPED_TEST_TEMPORAL_RESOLVE_ORACLE") || (s_temporal_fast.resolve_oracles&bit)
        || (reconstructed && s_temporal_fast.frames<10)) return 1;
    struct nvk_image *images[2]={&s_temporal_fast.image[TF_ENCODED],&rt->im};
    for (unsigned i=0;i<2;++i)
        if (!nvk_buffer_new(&s_temporal_fast.resolve_debug[i],(VkDeviceSize)rt->hw*rt->hh*4,
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || !s_temporal_fast.resolve_debug[i].map) return 0;
    temporal_encode_reference(slot,parameters);
    for (unsigned i=0;i<2;++i) {
        VkImageLayout layout=images[i]->layout;
        nvk_image_to(s_cmd,images[i],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={rt->hw,rt->hh,1}};
        vkCmdCopyImageToBuffer(s_cmd,images[i]->img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            s_temporal_fast.resolve_debug[i].buf,1,&copy);
        nvk_image_to(s_cmd,images[i],layout);
    }
    VkMemoryBarrier2 host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,.srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dependency={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&host};
    vkCmdPipelineBarrier2(s_cmd,&dependency);
    VkDeviceSize saved[RING_N];memcpy(saved,s_ring_pos,sizeof saved);
    uint64_t errors=s_submit_errors;
    if (!flush(1,FL_READBACK) || s_failed || errors!=s_submit_errors) return 0;
    memcpy(s_ring_pos,saved,sizeof saved);
    const char *kind=reconstructed?"reconstructed":"spatial";
    char name[96];int ok=1;
    for (unsigned i=0;i<2;++i) {
        snprintf(name,sizeof name,".resolve.%s.%s",kind,i?"direct.bgra8":"reference.rgba8");
        ok &= scene_depth_file(name,s_temporal_fast.resolve_debug[i].map,(size_t)s_temporal_fast.resolve_debug[i].size);
        nvk_buffer_free(&s_temporal_fast.resolve_debug[i]);
    }
    char metadata[256];int n=snprintf(metadata,sizeof metadata,
        "{\"frame\":%llu,\"width\":%u,\"height\":%u,\"reconstructed\":%d,\"jitter\":[%.9g,%.9g]}",
        (unsigned long long)s_presents,rt->hw,rt->hh,reconstructed,s_temporal_jitter[0],s_temporal_jitter[1]);
    snprintf(name,sizeof name,".resolve.%s.json",kind);
    if (n<0 || (size_t)n>=sizeof metadata) return 0;
    ok &= scene_depth_file(name,metadata,(size_t)n);
    s_temporal_fast.resolve_oracles|=bit;
    (fprintf)(stderr,"[TEMPORAL_RESOLVE_ORACLE] mode=%s captured=%d frame=%llu; excludes timing comparisons\n",
        kind,ok,(unsigned long long)s_presents);
    return ok;
}

#include "nv2a_world_fx.inc"

/* Only local programs already present when the cache was opened. Generate the
 * same six-binding compute pipelines as temporal_skin_evaluate. No poses,
 * buffers, history or dispatch. Missing programs follow the normal path. */
static unsigned temporal_prime_poses(void)
{
    if (!temporal_skin_cache_on()) return 0;
    struct PoseSource { uint32_t words[NV2A_VSH_SLOTS*4], key, length; } poses[4];
    unsigned count=0, prepared=0;
    /* pc_prewarm can close and reopen the manifest. Copy while locked and
     * release the mutex before calling the compiler or the Vulkan driver. */
    pthread_mutex_lock(&s_pcf_mu);
    const size_t total=nv2a_pcache_count(s_pcf);
    for (size_t i=0; i<total && count<4; ++i) {
        uint32_t type, bytes;
        const void *data;
        if (!nv2a_pcache_get(s_pcf,i,&type,&data,&bytes) || type!=PC_VS ||
            !bytes || bytes%16 || bytes>sizeof poses[0].words) continue;
        uint32_t *words=poses[count].words;
        memcpy(words,data,bytes);
        uint32_t key=2166136261u;
        for (unsigned j=0; j<bytes/4; ++j) key=(key^words[j])*16777619u;
        if (!temporal_skin_shader(key)) continue;
        unsigned j=0;
        while (j<count && poses[j].key!=key) ++j;
        if (j<count) continue;
        poses[count].key=key;
        poses[count++].length=bytes/16;
    }
    pthread_mutex_unlock(&s_pcf_mu);
    for (unsigned i=0; i<count; ++i) {
        NV2AVshProgram parsed;
        char source[65536];
        d3d8_vsh_parse(poses[i].words,(int)poses[i].length,&parsed);
        if (d3d8_vsh_generate_motion_glsl(&parsed,source,sizeof source)<=0) continue;
        const VkDescriptorType types[]={VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        TemporalFastPass trial={0};
        int ok=temporal_fast_layout(&trial,types,6,sizeof(uint32_t),VK_SHADER_STAGE_COMPUTE_BIT)
            && temporal_fast_compute(&trial,source,"temporal rider poses");
        temporal_fast_pass_free(&trial);
        prepared+=ok;
    }
    return prepared;
}

static void temporal_prime_pipelines(void)
{
    if (!nvk_temporal_sdk_ready() || nvk_temporal_sdk_fsr_active() ||
        !preview_flag("AMPED_TEST_ALPINE_PRECOMPILE") || !preview_flag("AMPED_TEST_ALPINE_PRIME") ||
        !preview_flag("AMPED_TEST_TEMPORAL_NATIVE_AA") || s_temporal_fast.pipelines_ready) return;
    uint64_t start=now_ns();
    unsigned fx=nv2a_host_world_fx();
    unsigned poses=0;
    int ok=temporal_fast_pipelines(alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_SUN"));
    if (ok && (fx & (3u|NV2A_WORLD_DOF_MASK))) ok=world_fx_pipelines();
    if (ok && (fx & NV2A_WORLD_DOF_MASK)) {
        ok=world_dof_pipelines();
        if (ok && world_rider_focus_on()) ok=world_rider_focus_init(&s_world_rider_focus);
    }
    if (ok) {
        poses=temporal_prime_poses();
        nvk_temporal_sdk_set_cleanup(temporal_private_gpu_cleanup);
        nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    } else {
        /* No producer dispatch or postprocessing work has been recorded yet. */
        temporal_fast_gpu_cleanup(1);
    }
    (fprintf)(stderr,"[PIPELINE_PREPARE] ready=%d fx=%u time_ms=%.3f poses=%u\n",
                    ok,fx,(now_ns()-start)*1e-6,poses);
}

static int temporal_fast_scene(RenderTarget *rt, DepthTarget *dt)
{
    uint64_t epoch = 0;
    uint32_t rw = rt->hw / temporal_input_divisor(), rh = rt->hh / temporal_input_divisor();
    unsigned slot_index = (unsigned)(s_presents % 2);
    const int sdk = nvk_temporal_sdk_ready();
    const unsigned fx = nv2a_host_world_fx();
    if (!sdk && !fx) return 1;
    if (!(nvk_core_get()->queue_flags & VK_QUEUE_COMPUTE_BIT)) return 1;
    if (!nvk_temporal_sdk_gameplay((uint32_t)s_presents, &epoch)) {
        xr_tu_history_reset(&s_temporal_fast.history,XR_TU_RESET_EXPLICIT);return 1;
    }
    int alternate_view = 0;
    if ((fx & NV2A_WORLD_LIGHT_MASK) && (!s_temporal_camera.have || s_temporal_camera.frame != s_presents)
        && s_alpine_camera.frame_plus_one == s_presents+1) {
        struct nvk_temporal_camera_parameters view;
        if (nvk_temporal_decompose_camera(s_alpine_camera.matrix, &view)) {
            temporal_camera_commit(s_alpine_camera.matrix);
            alternate_view = 1;
        }
    }
    if (fx & NV2A_WORLD_LIGHT_MASK) {
        static int audit = -1;
        if (audit < 0) audit = preview_flag("AMPED_TEST_ALPINE_CAMERA");
        if (audit) {
            static uint64_t last_frame;
            static unsigned calls, missing, alternate;
            ++calls;
            if (!s_temporal_camera.have || s_temporal_camera.frame != s_presents) ++missing;
            else if (alternate_view) ++alternate;
            if (calls%120 == 0 || last_frame+1 != s_presents)
                (fprintf)(stderr,"[ALPINE_CAMERA] frame=%llu calls=%u missing=%u alternate=%u gap=%llu\n",
                    (unsigned long long)s_presents,calls,missing,alternate,
                    (unsigned long long)(last_frame ? s_presents-last_frame-1 : 0));
            last_frame=s_presents;
        }
    }
    if (!sdk && (fx & NV2A_WORLD_LIGHT_MASK) && !(fx & ~NV2A_WORLD_LIGHT_MASK)
        && !alpine_reference() && rw == rt->hw && rh == rt->hh && rt->im.format == RT_FORMAT)
        return alpine_native(rt, dt, fx);
    /* A reduced input (e.g. FSR) needs a view clamped to its own extent.
     * Only share native-size depth. The copy path remains available after
     * live changes, attachment replacement or unsupported format usage. */
    int direct_depth = dt->alpine_depth && rw == dt->hw && rh == dt->hh;
    if (!temporal_fast_init(rw, rh, rt->hw, rt->hh, direct_depth ? VK_FORMAT_UNDEFINED : dt->im.format)) {
        nvk_temporal_sdk_disable("GPU producer initialization/extent unsupported");
        return 0;
    }
    if (!s_temporal_camera.previous_valid || s_temporal_camera.frame != s_presents) return 1;
    if (s_temporal_render_w != rw || s_temporal_render_h != rh) return 0;
    uint64_t cpu_start=now_ns(),stamp=cpu_start;
    TemporalFastSlot *slot = &s_temporal_fast.slot[slot_index];
    if (slot->serial && !serial_wait(slot->serial, NVK_WAIT_FRAME)) return 0;
    temporal_fast_gpu_sample(slot);
    uint64_t stage=now_ns();s_temporal_fast.cpu_ns[0]+=stage-stamp;stamp=stage;
    struct nvk_image *image = s_temporal_fast.image;
    if (!direct_depth && !image[TF_ZCOPY].img) {
        if (!nvk_image_new(&image[TF_ZCOPY],dt->im.format,rw,rh,1,
                VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,VK_IMAGE_ASPECT_DEPTH_BIT)) return 0;
        image[TF_ZCOPY].aspect=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (!s_temporal_fast.frames && (fx & NV2A_WORLD_LIGHT_MASK))
        (fprintf)(stderr,"[ALPINE] temporal depth=%s depth_scratch_bytes=%llu\n",
            direct_depth?"shared":"copy",(unsigned long long)image[TF_ZCOPY].bytes);
    struct nvk_temporal_dispatch dispatch = {0};
    int camera_valid = temporal_sdk_camera_parameters(&dispatch);
    TemporalPackParams parameters = {0};
    parameters.edges = s_preview.edges && nvk_temporal_sdk_fsr_active();
    if (camera_valid && (fx & NV2A_WORLD_LIGHT_MASK)) {
        alpine_parameters(&parameters, &dispatch, fx);
        if (s_temporal_fast.frames < 2)
            (fprintf)(stderr,"[ALPINE] level=%u size=%ux%u ray=%.3f,%.3f up=%.3f,%.3f,%.3f\n",
                parameters.light&3u,rw,rh,parameters.ray[0],parameters.ray[1],
                dispatch.camera_up[0],dispatch.camera_up[1],dispatch.camera_up[2]);
    }
    /* Flakes move independently of the underlying surfaces. For the temporal
     * path, composite them on the unjittered ray after reconstruction. */
    TemporalPackParams encode=parameters;
    if (parameters.light&64u) {
        static int late=-1;
        if(late<0) {
            late=alpine_option(ALPINE_LIGHT,"AMPED_TEST_ALPINE_LATE");
            if(late) (fprintf)(stderr,"[ALPINE] post-reconstruction flurries\n");
        }
        if(!late) encode.light&=~64u;
        else if(!alpine_plumes()) parameters.light&=~64u;
        /* Otherwise pack needs the weather bit for spindrift, and its
         * ALPINE_PLUMES=2 variant omits the foreground flake call. */
    }
    if ((parameters.edges&1u) && !s_temporal_fast.frames)
        (fprintf)(stderr, "[VISUAL] FSR depth edge mask %ux%u\n", rw, rh);
    if (camera_valid) {
        for (unsigned i = 0; i < 16; ++i) {
            float sign = ((i%4)==1 ? -1.f : 1.f) * ((i/4)==1 ? -1.f : 1.f);
            parameters.matrix[i] = dispatch.clip_to_previous[i] * sign;
        }
    } else for (unsigned i = 0; i < 4; ++i) parameters.matrix[i*5] = 1;
    parameters.size_jitter[0] = (float)rw; parameters.size_jitter[1] = (float)rh;
    parameters.size_jitter[2] = s_temporal_jitter[0]; parameters.size_jitter[3] = s_temporal_jitter[1];
    VkDescriptorImageInfo infos[12]; VkWriteDescriptorSet writes[12];
    struct nvk_image *resources[12] = {&rt->im,&image[TF_ZCOPY],&image[TF_COLOR],&image[TF_DEPTH],&image[TF_MOTION],
        &image[TF_REACTIVE],&image[TF_CONFIDENCE],&image[TF_ZCOPY],&image[TF_OUTPUT],&image[TF_COLOR],&image[TF_ENCODED],&image[TF_DEPTH]};
    for (unsigned i = 0; i < 12; ++i) {
        unsigned set_index = i < 7 ? 0 : i == 7 ? 1 : 2;
        unsigned binding = i < 7 ? i : i == 7 ? 0 : i-8;
        int sampled = i < 2 || i == 7 || i == 8 || i == 9 || i == 11;
        infos[i] = (VkDescriptorImageInfo){sampled ? (i == 9 ? s_temporal_fast.linear : s_temporal_fast.nearest) : VK_NULL_HANDLE,
            direct_depth && resources[i]==&image[TF_ZCOPY] ? dt->alpine_depth : resources[i]->view,
            sampled ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot->sets[set_index],
            .dstBinding = binding, .descriptorCount = 1, .descriptorType = sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &infos[i]};
    }
    vkUpdateDescriptorSets(s_dev, 12, writes, 0, NULL);
    const TemporalSkinRecord *current[16], *previous[16];
    unsigned matches = temporal_skin_match_all(current, previous);
    int poses_valid = !s_temporal_skin.overflow && !s_temporal_skin.previous_overflow
        && (s_temporal_skin.frame != s_presents || matches == s_temporal_skin.count);
    uint32_t index_offsets[16], index_count = 0;
    for (unsigned i = 0; i < matches; ++i) {
        if (current[i]->topology != NV2A_TOPO_TRIANGLES || current[i]->index_count > 16u*65536u-index_count) { poses_valid = 0; break; }
        index_offsets[i] = index_count;
        memcpy((uint32_t *)slot->indices.map + index_count, current[i]->indices, (size_t)current[i]->index_count*4);
        index_count += current[i]->index_count;
    }
    end_encoder(); ensure_cmd();
    if (!s_cmd) return 0;
    if (slot->queries) vkCmdResetQueryPool(s_cmd,slot->queries,0,6);
    temporal_fast_gpu_stamp(slot,0);
    VkImageLayout color_layout = rt->im.layout, depth_layout = dt->im.layout;
    if (direct_depth) {
        nvk_image_to(s_cmd,&dt->im,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        nvk_image_to(s_cmd, &dt->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd, &image[TF_ZCOPY], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy copy = {.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1}, .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1}, .extent={rw,rh,1}};
        vkCmdCopyImage(s_cmd, dt->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image[TF_ZCOPY].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        nvk_image_to(s_cmd, &dt->im, depth_layout);
        nvk_image_to(s_cmd, &image[TF_ZCOPY], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    for (unsigned i = TF_COLOR; i <= TF_CONFIDENCE; ++i) nvk_image_to(s_cmd, &image[i], VK_IMAGE_LAYOUT_GENERAL);
    alpine_sun_dispatch(s_temporal_fast.sun,&s_temporal_fast.pack,slot->sets[0],&slot->sun,&parameters);
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_temporal_fast.pack.pipeline);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_temporal_fast.pack.layout,0,1,&slot->sets[0],0,NULL);
    vkCmdPushConstants(s_cmd,s_temporal_fast.pack.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof parameters,&parameters);
    vkCmdDispatch(s_cmd,(rw+7)/8,(rh+7)/8,1);
    temporal_fast_gpu_stamp(slot,1);
    stage=now_ns();s_temporal_fast.cpu_ns[1]+=stage-stamp;stamp=stage;
    if (poses_valid) for (unsigned i = 0; i < matches; ++i)
        if (!temporal_skin_evaluate(current[i], previous[i], 0)) { poses_valid = 0; break; }
    if (poses_valid && matches) {
        VkMemoryBarrier2 ready = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.srcAccessMask=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask=VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,.dstAccessMask=VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT};
        VkDependencyInfo di = {.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&ready};
        vkCmdPipelineBarrier2(s_cmd,&di);
        const unsigned targets[] = {TF_MOTION,TF_CONFIDENCE,TF_REACTIVE};
        VkRenderingAttachmentInfo attachments[3] = {0};
        for (unsigned i = 0; i < 3; ++i) {
            nvk_image_to(s_cmd,&image[targets[i]],VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            attachments[i]=(VkRenderingAttachmentInfo){.sType=VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView=image[targets[i]].view,.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp=VK_ATTACHMENT_LOAD_OP_LOAD,.storeOp=VK_ATTACHMENT_STORE_OP_STORE};
        }
        VkRenderingInfo ri={.sType=VK_STRUCTURE_TYPE_RENDERING_INFO,.renderArea={{0,0},{rw,rh}},.layerCount=1,
            .colorAttachmentCount=3,.pColorAttachments=attachments};
        vkCmdBeginRendering(s_cmd,&ri);
        VkViewport vp={0,(float)rh,(float)rw,-(float)rh,0,1};VkRect2D scissor={{0,0},{rw,rh}};
        vkCmdSetViewport(s_cmd,0,1,&vp);vkCmdSetScissor(s_cmd,0,1,&scissor);
        vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,s_temporal_fast.replay.pipeline);
        vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,s_temporal_fast.replay.layout,0,1,&slot->sets[1],0,NULL);
        vkCmdPushConstants(s_cmd,s_temporal_fast.replay.layout,VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof parameters,&parameters);
        for (unsigned i=0;i<matches;++i) {
            ptrdiff_t mesh=current[i]-s_temporal_skin.current;
            VkBuffer poses=s_temporal_skin_gpu[slot_index][mesh].buffers[5].buf;VkDeviceSize offset=0;
            vkCmdSetCullMode(s_cmd,current[i]->cull);vkCmdSetFrontFace(s_cmd,current[i]->front);
            vkCmdBindVertexBuffers(s_cmd,0,1,&poses,&offset);
            vkCmdBindIndexBuffer(s_cmd,slot->indices.buf,(VkDeviceSize)index_offsets[i]*4,VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(s_cmd,current[i]->index_count,1,0,0,0);
        }
        vkCmdEndRendering(s_cmd);
    }
    if (direct_depth) nvk_image_to(s_cmd,&dt->im,depth_layout);
    for (unsigned i=TF_COLOR;i<=TF_CONFIDENCE;++i) nvk_image_to(s_cmd,&image[i],VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    temporal_fast_gpu_stamp(slot,2);
    stage=now_ns();s_temporal_fast.cpu_ns[2]+=stage-stamp;stamp=stage;
    nvk_image_to(s_cmd,&image[TF_OUTPUT],VK_IMAGE_LAYOUT_GENERAL);
    dispatch.cmd=s_cmd;dispatch.color=&image[TF_COLOR];dispatch.depth=&image[TF_DEPTH];dispatch.motion=&image[TF_MOTION];
    dispatch.reactive=&image[TF_REACTIVE];dispatch.output=&image[TF_OUTPUT];dispatch.frame=s_presents;
    dispatch.frame_ms=s_temporal_frame_ms;dispatch.jitter[0]=s_temporal_jitter[0];dispatch.jitter[1]=s_temporal_jitter[1];
    dispatch.color_usage=dispatch.depth_usage=dispatch.output_usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT
        |VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    dispatch.motion_usage=dispatch.color_usage|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    /* Lighting is baked into the input color. Never blend an old color
     * history into a new lighting level after a live settings change. */
    xr_tu_frame frame={.epoch=epoch,.frame=s_presents,.config=1u | (fx & NV2A_WORLD_LIGHT_MASK),.render={rw,rh},.output={rt->hw,rt->hh},
        .inputs=XR_TU_REQUIRED_INPUTS,.content=XR_TU_GAMEPLAY,.encoding=XR_TU_LINEAR_SDR,
        .motion_space=XR_TU_RENDER_PIXELS_PREVIOUS_MINUS_CURRENT,.jitter_x=s_temporal_jitter[0],.jitter_y=s_temporal_jitter[1],
        .near_plane=dispatch.camera_near,.far_plane=dispatch.camera_far,.fov_y=dispatch.camera_fov,.delta_ms=s_temporal_frame_ms,.pre_exposure=1};
    frame.color=frame.depth=frame.motion=(xr_tu_image_info){epoch,s_presents,{rw,rh}};
    memcpy(frame.view_to_clip,dispatch.projection,sizeof frame.view_to_clip);memcpy(frame.clip_to_view,dispatch.inverse_projection,sizeof frame.clip_to_view);
    memcpy(frame.clip_to_previous_clip,dispatch.clip_to_previous,sizeof frame.clip_to_previous_clip);
    memcpy(frame.previous_clip_to_clip,dispatch.previous_to_clip,sizeof frame.previous_clip_to_clip);
    if (!camera_valid || !poses_valid) frame.inputs &= ~(XR_TU_CAMERA | XR_TU_MOTION);
    xr_tu_plan plan;xr_tu_prepare(&s_temporal_fast.history,&frame,&plan);
    if (s_temporal_fast.frames < 4)
        (fprintf)(stderr,"[TEMPORAL_FAST_CAMERA] near=%.9g far=%.9g fov=%.9g previous_near=%.9g previous_far=%.9g previous_fov=%.9g\n",
            frame.near_plane,frame.far_plane,frame.fov_y,s_temporal_fast.history.last.near_plane,
            s_temporal_fast.history.last.far_plane,s_temporal_fast.history.last.fov_y);
    dispatch.reset=plan.reset!=0;
    int reconstructed=sdk && plan.action==XR_TU_REUSE;
    if (sdk && plan.action==XR_TU_DISPATCH) {
        VkClearColorValue clear={.float32={0,0,0,1}};
        VkImageSubresourceRange range={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        nvk_image_to(s_cmd,&image[TF_OUTPUT],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(s_cmd,image[TF_OUTPUT].img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&clear,1,&range);
        nvk_image_to(s_cmd,&image[TF_OUTPUT],VK_IMAGE_LAYOUT_GENERAL);
        reconstructed=nvk_temporal_sdk_dispatch(&dispatch);
    }
    if (sdk && !reconstructed) ++s_temporal_fast.fallbacks;
    temporal_fast_gpu_stamp(slot,3);
    stage=now_ns();s_temporal_fast.cpu_ns[3]+=stage-stamp;stamp=stage;
    if (reconstructed && plan.action==XR_TU_DISPATCH && dispatch.reset) ++s_temporal_fast.resets;
    nvk_image_to(s_cmd,&image[TF_OUTPUT],VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    encode.edges=(encode.edges&~1u)|(reconstructed?0u:1u);
    if ((fx & ~NV2A_WORLD_LIGHT_MASK) && camera_valid) {
        struct nvk_image *source = &image[reconstructed ? TF_OUTPUT : TF_COLOR];
        struct nvk_image *processed = world_fx_dispatch(slot, source, &dispatch, fx,
            poses_valid && !plan.reset && s_temporal_frame_ms > 0 && s_temporal_frame_ms < 100, plan.reset != 0,
            poses_valid && matches && matches==s_temporal_skin.count && s_temporal_skin.frame==s_presents);
        if (processed) {
            VkDescriptorImageInfo info = {s_temporal_fast.linear, processed->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet write = {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=slot->sets[2],
                .dstBinding=0,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.pImageInfo=&info};
            vkUpdateDescriptorSets(s_dev,1,&write,0,NULL);
            encode.edges &= ~1u;
        }
    }
    if (temporal_direct_resolve_on()) temporal_resolve_direct(rt,slot,&encode);
    else temporal_encode_reference(slot,&encode);
    temporal_fast_gpu_stamp(slot,4);
    if (!temporal_direct_resolve_on()) {
        nvk_image_to(s_cmd,&image[TF_ENCODED],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd,&rt->im,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit={.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.srcOffsets={{0,0,0},{(int32_t)rt->hw,(int32_t)rt->hh,1}},
            .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.dstOffsets={{0,0,0},{(int32_t)rt->hw,(int32_t)rt->hh,1}}};
        vkCmdBlitImage(s_cmd,image[TF_ENCODED].img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,rt->im.img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&blit,VK_FILTER_NEAREST);
    }
    nvk_image_to(s_cmd,&rt->im,color_layout);rt->gen=++s_rt_seq;s_dyn_valid=0;s_tset_last=VK_NULL_HANDLE;
    temporal_fast_gpu_stamp(slot,5);
    if (temporal_direct_resolve_on() && !temporal_resolve_oracle(rt,slot,&encode,reconstructed)) return 0;
    uint64_t errors=s_submit_errors;
    if (!flush(0,FL_BATCH) || s_failed || errors!=s_submit_errors) {
        xr_tu_history_reset(&s_temporal_fast.history,XR_TU_RESET_FAILURE);return 0;
    }
    stage=now_ns();s_temporal_fast.cpu_ns[4]+=stage-stamp;s_temporal_fast.cpu_ns[5]+=stage-cpu_start;
    if (!temporal_fast_debug(s_presents,matches)) {
        nvk_temporal_sdk_disable("GPU validation snapshot failed");return 0;
    }
    slot->serial=s_next_serial-1;s_temporal_skin_retire[slot_index]=slot->serial;
    slot->query_pending=slot->queries!=VK_NULL_HANDLE;
    if (!sdk || plan.action==XR_TU_DISPATCH) xr_tu_complete(&s_temporal_fast.history,&plan,sdk ? reconstructed : camera_valid && poses_valid);
    else if (plan.action==XR_TU_FALLBACK) xr_tu_history_reset(&s_temporal_fast.history,XR_TU_RESET_EXPLICIT);
    ++s_temporal_fast.frames;
    if (s_temporal_fast.frames<=4 || (s_temporal_fast.frames%120==0 && XR_DIAG_ON()) || (sdk && !reconstructed) || (reconstructed && dispatch.reset))
        (fprintf)(stderr,"[TEMPORAL_FAST] frame=%llu render=%ux%u output=%ux%u meshes=%u reconstructed=%d reset=0x%X issues=0x%X; no readbacks\n",
            (unsigned long long)s_presents,rw,rh,rt->hw,rt->hh,matches,reconstructed,plan.reset,plan.issues);
    return 1;
}
