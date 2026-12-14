/* Far-field DoF: a premultiplied defocus layer, progressively filtered, then
 * continuously interpolated per-pixel. Unlike a sparse variable-radius disk,
 * the filter footprint does not change its sample pattern with camera depth. */
enum { WORLD_DOF_LEVELS=6 };
typedef struct {
    float inverse_z[4], texel_jitter[4], lens[4];
    uint32_t mode[4];
} WorldFxParams;
static struct {
    TemporalFastPass filter, composite;
    struct nvk_image levels[WORLD_DOF_LEVELS];
    VkDescriptorPool pools[2];
    VkDescriptorSet sets[2][WORLD_DOF_LEVELS+1];
    VkImageView bound_input[2][WORLD_DOF_LEVELS+1], bound_output[2][WORLD_DOF_LEVELS+1];
    unsigned bound_levels[2];
    uint64_t binding_updates, binding_reuses, frames, dispatches;
    int ready, failed;
} s_world_dof;

static void world_dof_cleanup(void)
{
    temporal_fast_pass_free(&s_world_dof.filter);
    temporal_fast_pass_free(&s_world_dof.composite);
    for (unsigned i=0;i<WORLD_DOF_LEVELS;++i) nvk_image_free(&s_world_dof.levels[i]);
    for (unsigned i=0;i<2;++i) if (s_world_dof.pools[i]) vkDestroyDescriptorPool(s_dev,s_world_dof.pools[i],NULL);
    memset(&s_world_dof,0,sizeof s_world_dof);
}

#define WORLD_DOF_GLSL_PARAMS \
    "layout(push_constant) uniform Params{vec4 inverseZ;vec4 texelJitter;vec4 lens;uvec4 mode;}pc;\n" \
    "float distanceAt(vec2 uv){float z=textureLod(depthIn,clamp(uv+pc.texelJitter.zw,vec2(0),vec2(1)),0).r;" \
    "float d=pc.inverseZ.z*z+pc.inverseZ.w;return abs(d)>1e-12?clamp(abs((pc.inverseZ.x*z+pc.inverseZ.y)/d),0.001,1e7):1e7;}\n" \
    "float defocus(vec2 uv){float f=max(imageLoad(focusState,ivec2(0)).r,0.001);" \
    "return smoothstep(0.0,1.0,1.0-1.5*f/max(distanceAt(uv),0.001));}\n"

static int world_dof_pipelines(void)
{
    static const char filter_shader[]=
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(binding=0) uniform sampler2D colorIn;layout(binding=1) uniform sampler2D depthIn;\n"
        "layout(r32f,binding=2) readonly uniform image2D focusState;\n"
        "layout(rgba16f,binding=3) writeonly uniform image2D filtered;\n"
        WORLD_DOF_GLSL_PARAMS
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy),size=imageSize(filtered);if(any(greaterThanEqual(p,size)))return;\n"
        "vec2 uv=(vec2(p)+0.5)/vec2(size),texel=1.0/vec2(textureSize(colorIn,0));vec4 c=vec4(0);\n"
        "if(pc.mode.x==0u){for(int y=0;y<2;y++)for(int x=0;x<2;x++){\n"
        "vec2 q=uv+(vec2(x,y)-0.5)*texel;float a=defocus(q);c+=vec4(textureLod(colorIn,q,0).rgb*a,a)*0.25;}}\n"
        "else{vec2 t=texel*vec2(pc.lens.y,1);c=textureLod(colorIn,uv,0)*0.125;\n"
        "for(int y=-1;y<=1;y++)for(int x=-1;x<=1;x++){if(x==0&&y==0)continue;\n"
        "float w=(x!=0&&y!=0)?0.03125:0.0625;c+=textureLod(colorIn,uv+vec2(x,y)*t*2.0,0)*w;}\n"
        "for(int y=-1;y<=1;y+=2)for(int x=-1;x<=1;x+=2)c+=textureLod(colorIn,uv+vec2(x,y)*t,0)*0.125;}\n"
        "imageStore(filtered,p,c);}\n";
    static const char composite_shader[]=
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(binding=0) uniform sampler2D colorIn;layout(binding=1) uniform sampler2D depthIn;\n"
        "layout(binding=2) uniform sampler2D blurred[6];\n"
        "layout(r32f,binding=3) readonly uniform image2D focusState;\n"
        "layout(rgba16f,binding=4) writeonly uniform image2D result;\n"
        WORLD_DOF_GLSL_PARAMS
        /* Constant descriptor indices: no descriptor-indexing features required. */
        "vec4 levelAt(int i,vec2 uv){if(i==0)return textureLod(blurred[0],uv,0);if(i==1)return textureLod(blurred[1],uv,0);\n"
        "if(i==2)return textureLod(blurred[2],uv,0);if(i==3)return textureLod(blurred[3],uv,0);\n"
        "if(i==4)return textureLod(blurred[4],uv,0);return textureLod(blurred[5],uv,0);}\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy),size=imageSize(result);if(any(greaterThanEqual(p,size)))return;\n"
        "vec2 uv=(vec2(p)+0.5)/vec2(size);vec4 base=textureLod(colorIn,uv,0);float radius=defocus(uv)*pc.lens.w;\n"
        "if(radius<=0.01){imageStore(result,p,base);return;}\n"
        "int last=int(pc.mode.y)-1;float lod=clamp(log2(max(radius*0.35,1.0)),0.0,float(last));int lo=int(floor(lod)),hi=min(lo+1,last);\n"
        "vec4 layer=mix(levelAt(lo,uv),levelAt(hi,uv),fract(lod));\n"
        "vec3 c=layer.a>1e-5?layer.rgb/layer.a:base.rgb;\n"
        "float blend=smoothstep(0.0,2.857143,radius)*smoothstep(0.0,0.02,layer.a);\n"
        "imageStore(result,p,vec4(mix(base.rgb,c,blend),base.a));}\n";
    if (s_world_dof.composite.pipeline) return 1;
    const VkDescriptorType types[]={VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    if (!temporal_fast_layout(&s_world_dof.filter,types,4,sizeof(WorldFxParams),VK_SHADER_STAGE_COMPUTE_BIT)
        || !temporal_fast_compute(&s_world_dof.filter,filter_shader,"AMPEDUP depth-of-field far-layer pyramid")) return 0;
    VkDescriptorSetLayoutBinding bindings[5]={
        {0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL},
        {1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL},
        {2,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,WORLD_DOF_LEVELS,VK_SHADER_STAGE_COMPUTE_BIT,NULL},
        {3,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL},
        {4,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL}};
    VkDescriptorSetLayoutCreateInfo si={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=5,.pBindings=bindings};
    if (vkCreateDescriptorSetLayout(s_dev,&si,NULL,&s_world_dof.composite.set_layout)!=VK_SUCCESS) return 0;
    VkPushConstantRange range={VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(WorldFxParams)};
    VkPipelineLayoutCreateInfo pi={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,
        .pSetLayouts=&s_world_dof.composite.set_layout,.pushConstantRangeCount=1,.pPushConstantRanges=&range};
    if (vkCreatePipelineLayout(s_dev,&pi,NULL,&s_world_dof.composite.layout)!=VK_SUCCESS
        || !temporal_fast_compute(&s_world_dof.composite,composite_shader,"AMPEDUP continuous depth-of-field composite")) return 0;
    return 1;
}

static int world_dof_init(void)
{
    if (s_world_dof.ready) return 1;
    if (s_world_dof.failed) return 0;
    if (!world_dof_pipelines()) goto fail;
    uint32_t w=s_temporal_fast.ow,h=s_temporal_fast.oh;
    for (unsigned i=0;i<WORLD_DOF_LEVELS;++i) {
        w=(w+1)/2;h=(h+1)/2;
        if (!nvk_image_new(&s_world_dof.levels[i],VK_FORMAT_R16G16B16A16_SFLOAT,w,h,1,
            VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    }
    for (unsigned i=0;i<2;++i) {
        VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,20},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,14}};
        VkDescriptorPoolCreateInfo pool={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=WORLD_DOF_LEVELS+1,
            .poolSizeCount=2,.pPoolSizes=sizes};
        if (vkCreateDescriptorPool(s_dev,&pool,NULL,&s_world_dof.pools[i])!=VK_SUCCESS) goto fail;
        VkDescriptorSetLayout layouts[WORLD_DOF_LEVELS+1];
        for (unsigned j=0;j<WORLD_DOF_LEVELS;++j) layouts[j]=s_world_dof.filter.set_layout;
        layouts[WORLD_DOF_LEVELS]=s_world_dof.composite.set_layout;
        VkDescriptorSetAllocateInfo alloc={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=s_world_dof.pools[i],
            .descriptorSetCount=WORLD_DOF_LEVELS+1,.pSetLayouts=layouts};
        if (vkAllocateDescriptorSets(s_dev,&alloc,s_world_dof.sets[i])!=VK_SUCCESS) goto fail;
    }
    s_world_dof.ready=1;
    (fprintf)(stderr,"[WORLD_DOF] filtered far-layer pyramid, continuous blur widths; six levels, GPU-only\n");
    return 1;
fail:
    world_dof_cleanup();s_world_dof.failed=1;
    (fprintf)(stderr,"[WORLD_DOF] initialization failed; retaining unblurred scene\n");
    return 0;
}
#undef WORLD_DOF_GLSL_PARAMS

static int world_dof_dispatch(unsigned slot,struct nvk_image *source,struct nvk_image *dest,const WorldFxParams *params,unsigned optimizations)
{
    if (!world_dof_init()) return 0;
    const unsigned active=(optimizations&2u)?(unsigned)fminf(WORLD_DOF_LEVELS,
        ceilf(fmaxf(log2f(fmaxf(params->lens[3]*.35f,1.f)),0.f))+1.f):WORLD_DOF_LEVELS;
    VkMemoryBarrier2 focus_ready={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.srcAccessMask=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.dstAccessMask=VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    VkDependencyInfo focus_dependency={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&focus_ready};
    vkCmdPipelineBarrier2(s_cmd,&focus_dependency);
    for (unsigned step=0;step<active+1;++step) {
        const unsigned i=step==active?WORLD_DOF_LEVELS:step;
        const int composite=i==WORLD_DOF_LEVELS;
        struct nvk_image *input=composite||i==0?source:&s_world_dof.levels[i-1];
        struct nvk_image *output=composite?dest:&s_world_dof.levels[i];
        TemporalFastPass *pass=composite?&s_world_dof.composite:&s_world_dof.filter;
        nvk_image_to(s_cmd,input,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        nvk_image_to(s_cmd,output,VK_IMAGE_LAYOUT_GENERAL);
        if (!(optimizations&1u) || s_world_dof.bound_input[slot][i]!=input->view
            || s_world_dof.bound_output[slot][i]!=output->view || (composite && s_world_dof.bound_levels[slot]!=active)) {
        VkDescriptorImageInfo infos[10];VkWriteDescriptorSet writes[5];
        infos[0]=(VkDescriptorImageInfo){s_temporal_fast.linear,input->view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        infos[1]=(VkDescriptorImageInfo){s_temporal_fast.nearest,s_temporal_fast.image[TF_DEPTH].view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        unsigned focus=composite?8:2, out=composite?9:3;
        if (composite) for (unsigned j=0;j<WORLD_DOF_LEVELS;++j)
            infos[2+j]=(VkDescriptorImageInfo){s_temporal_fast.linear,s_world_dof.levels[j<active?j:active-1].view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        infos[focus]=(VkDescriptorImageInfo){VK_NULL_HANDLE,s_world_fx.focus.view,VK_IMAGE_LAYOUT_GENERAL};
        infos[out]=(VkDescriptorImageInfo){VK_NULL_HANDLE,output->view,VK_IMAGE_LAYOUT_GENERAL};
        unsigned n=composite?5:4;
        for (unsigned j=0;j<n;++j) {
            unsigned index=composite?(j<3?j:j==3?8:9):j;
            int sampled=composite?j<3:j<2;
            writes[j]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=s_world_dof.sets[slot][i],
                .dstBinding=j,.descriptorCount=composite&&j==2?WORLD_DOF_LEVELS:1,
                .descriptorType=sampled?VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,.pImageInfo=&infos[index]};
        }
        vkUpdateDescriptorSets(s_dev,n,writes,0,NULL);
        s_world_dof.bound_input[slot][i]=input->view;s_world_dof.bound_output[slot][i]=output->view;
        if (composite) s_world_dof.bound_levels[slot]=active;
        ++s_world_dof.binding_updates;
        } else ++s_world_dof.binding_reuses;
        WorldFxParams pc=*params;pc.mode[0]=i!=0;pc.mode[1]=active;
        vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pass->pipeline);
        vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pass->layout,0,1,&s_world_dof.sets[slot][i],0,NULL);
        vkCmdPushConstants(s_cmd,pass->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof pc,&pc);
        vkCmdDispatch(s_cmd,(output->w+7)/8,(output->h+7)/8,1);
        nvk_image_to(s_cmd,output,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        ++s_world_dof.dispatches;
    }
    if (++s_world_dof.frames%120==0 && XR_DIAG_ON())
        (fprintf)(stderr,"[WORLD_DOF_OPT] levels=%u dispatches=%llu bindings_updated=%llu reused=%llu\n",active,
            (unsigned long long)s_world_dof.dispatches,(unsigned long long)s_world_dof.binding_updates,
            (unsigned long long)s_world_dof.binding_reuses);
    return 1;
}
