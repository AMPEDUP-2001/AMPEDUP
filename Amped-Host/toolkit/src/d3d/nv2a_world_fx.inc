/* Optional world-only effects. Runs after reconstruction (when selected),
 * before the game's HUD depth clear. No CPU readback or vendor runtime is
 * required. Descriptor sets share the producer's two retired frame slots. */
static struct {
    TemporalFastPass pass;
    struct nvk_image ping[2], focus, reference;
    VkDescriptorPool pools[2];
    VkDescriptorSet sets[2][3];
    VkImageView bound_input[2][3], bound_output[2][3];
    uint64_t binding_updates, binding_reuses;
    uint64_t frame, count;
    unsigned levels;
    float pan_limit;
    struct nvk_temporal_camera_parameters focus_camera;
    int ready, failed, focus_have, edge_reference_ready, edge_snapshot_done, edge_failure_reported;
} s_world_fx;

/* Private A/B switch: 1=bindings, 2=required DoF levels, 4=adaptive motion
 * samples. No change to player settings, image resources or slot retirement. */
static unsigned world_fx_optimizations(void)
{
    static int value=-1;
    if (value<0) {
        const char *text=getenv("AMPED_TEST_WORLD_FX_OPT");char *end=NULL;
        unsigned long parsed=text?strtoul(text,&end,10):7;
        value=text && (!*text || *end || parsed>7)?7:(int)parsed;
    }
    return (unsigned)value;
}

#include "nv2a_world_dof.inc"
#include "nv2a_world_motion_edges.inc"
#include "nv2a_world_motion_edges_proof.inc"
#include "nv2a_world_rider_focus.inc"
#include "nv2a_world_rider_focus_proof.inc"

static void world_fx_cleanup(void)
{
    world_dof_cleanup();
    world_rider_focus_cleanup(&s_world_rider_focus);
    world_motion_edges_cleanup(&s_world_motion_edges);
    temporal_fast_pass_free(&s_world_fx.pass);
    for (unsigned i=0;i<2;++i) {
        nvk_image_free(&s_world_fx.ping[i]);
        if (s_world_fx.pools[i]) vkDestroyDescriptorPool(s_dev,s_world_fx.pools[i],NULL);
    }
    nvk_image_free(&s_world_fx.focus);
    nvk_image_free(&s_world_fx.reference);
    memset(&s_world_fx,0,sizeof s_world_fx);
}

static int world_fx_pipelines(void)
{
    static const char shader[] =
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(binding=0) uniform sampler2D colorIn;layout(binding=1) uniform sampler2D depthIn;\n"
        "layout(binding=2) uniform sampler2D motionIn;layout(binding=3) uniform sampler2D reactiveIn;\n"
        "layout(binding=4) uniform usampler2D confidenceIn;\n"
        "layout(r32f,binding=5) uniform image2D focusState;\n"
        "layout(rgba16f,binding=6) writeonly uniform image2D colorOut;\n"
        "layout(push_constant) uniform Params{vec4 inverseZ;vec4 texelJitter;vec4 lens;uvec4 mode;}pc;\n"
        "vec2 depthUV(vec2 uv){return clamp(uv+pc.texelJitter.zw,vec2(0),vec2(1));}\n"
        "float distanceAt(vec2 uv){float z=textureLod(depthIn,depthUV(uv),0).r;\n"
        " float d=pc.inverseZ.z*z+pc.inverseZ.w;return abs(d)>1e-12?clamp(abs((pc.inverseZ.x*z+pc.inverseZ.y)/d),0.001,1e7):1e7;}\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy);\n"
        " if(pc.mode.x==0u){if(any(notEqual(p,ivec2(0))))return;\n"
        "  float values[25];int n=0;for(int i=0;i<25;i++){float v=distanceAt(vec2(0.46+0.02*float(i%5),0.53+0.03*float(i/5)));\n"
        "   if(v>0.05&&v<120.0)values[n++]=v;}\n"
        "  for(int i=1;i<n;i++){float v=values[i];int j=i-1;while(j>=0&&values[j]>v){values[j+1]=values[j];j--;}values[j+1]=v;}\n"
        "  float old=pc.mode.z!=0u?8.0:max(imageLoad(focusState,ivec2(0)).r,0.05);\n"
        "  float target=n>=5?values[n/2]:old,focus=target;if(pc.mode.z==0u){float delta=log2(target/old);\n"
        "   if(abs(delta)<0.035)delta=0.0;float step=clamp(delta*pc.lens.z,-pc.lens.x*2.0,pc.lens.x*2.0);\n"
        "   focus=old*exp2(step);}imageStore(focusState,ivec2(0),vec4(focus));return;}\n"
        " ivec2 size=imageSize(colorOut);if(any(greaterThanEqual(p,size)))return;\n"
        " vec2 uv=(vec2(p)+0.5)/vec2(size);vec4 base=textureLod(colorIn,uv,0);\n"
        " float z=distanceAt(uv);vec3 sum=base.rgb;float weights=1.0;\n"
        " if(pc.mode.x==1u){\n"
        "  vec2 duv=depthUV(uv);uint valid=textureLod(confidenceIn,duv,0).r;\n"
        "  if((pc.mode.w&1u)==0u||valid==0u||valid==3u||textureLod(reactiveIn,duv,0).r>0.1){imageStore(colorOut,p,base);return;}\n"
        "  vec2 velocity=textureLod(motionIn,duv,0).xy*pc.texelJitter.xy*pc.lens.x;\n"
        "  vec2 physical=velocity*vec2(float(size.x)/pc.lens.y,float(size.y));\n"
        "  velocity*=min(1.0,pc.lens.w/max(length(physical),0.001));\n"
        "  if(length(velocity*vec2(size))<0.5){imageStore(colorOut,p,base);return;}\n"
        "  uint count=(pc.mode.w&2u)!=0u?min(pc.mode.y,max(4u,uint(ceil(length(velocity*vec2(size))/0.75)))):pc.mode.y;\n"
        "  float tapWeight=float(pc.mode.y)/float(count);\n"
        "  for(uint i=0u;i<count;i++){float t=(float(i)+0.5)/float(count)-0.5;\n"
        "   vec2 q=uv+velocity*t;if(any(lessThan(q,vec2(0)))||any(greaterThan(q,vec2(1))))continue;\n"
        "   uint other=textureLod(confidenceIn,depthUV(q),0).r;if(other!=valid)continue;\n"
        "   float dz=abs(distanceAt(q)-z)/max(z,0.001);float w=1.0-smoothstep(0.025,0.10,dz);\n"
        "   if(textureLod(reactiveIn,depthUV(q),0).r>0.1)continue;\n"
        "   sum+=textureLod(colorIn,q,0).rgb*w*tapWeight;weights+=w*tapWeight;}\n"
        /* Rigid boots and headgear share a scenery shader. Only guard a
         * close, depth-matched neighbour of the visible tracked silhouette.
         * Gate on relative contrast loss so nearby snow doesn't acquire a
         * sharp copy of the board's outline. Work in linear light.
         * Scale the cross by depth and correct for anamorphic pixels. */
        "  if((pc.mode.w&8u)!=0u && valid==1u && z<18.0){\n"
        "    vec3 luma=vec3(.2126,.7152,.0722);\n"
        "    float orig=dot(base.rgb,luma),blur=dot(sum,luma)/weights;\n"
        "    float loss=abs(blur-orig)/max(.025,orig+blur);\n"
        "    if(loss>.14){\n"
        "      float radius=clamp(0.105/z,0.005,0.045);\n"
        "      vec2 span=vec2(radius*pc.lens.y*float(size.y)/float(size.x),radius);\n"
        "      for(int j=0;j<4;++j){vec2 d=j<2?vec2(0,span.y):vec2(span.x,0);\n"
        "        vec2 q=uv+((j&1)==0?d:-d);\n"
        "        if(textureLod(confidenceIn,depthUV(q),0).r==2u && abs(distanceAt(q)-z)<0.24){sum=mix(sum,base.rgb*weights,smoothstep(.14,.46,loss));break;}}\n"
        "    }\n"
        "  }\n"
        " }else{\n"
        "  float focus=max(imageLoad(focusState,ivec2(0)).r,0.001);\n"
        "  float coc=smoothstep(0.0,0.75,1.0-focus*1.6/max(z,0.001));\n"
        "  float radius=coc*pc.lens.w;if(radius<0.5){imageStore(colorOut,p,base);return;}\n"
        "  for(uint i=0u;i<pc.mode.y;i++){float r=sqrt((float(i)+0.5)/float(pc.mode.y))*radius;\n"
        "   float a=float(i)*2.39996323;vec2 q=uv+vec2(cos(a)*pc.lens.y,sin(a))*r/vec2(size);\n"
        "   if(any(lessThan(q,vec2(0)))||any(greaterThan(q,vec2(1))))continue;\n"
        "   float other=distanceAt(q);float w=smoothstep(1.2,1.6,other/focus);\n"
        "   w*=1.0-smoothstep(0.05,0.25,max(z-other,0.0)/max(z,0.001));\n"
        "   sum+=textureLod(colorIn,q,0).rgb*w;weights+=w;}\n"
        " }imageStore(colorOut,p,vec4(sum/weights,base.a));}\n";
    if (s_world_fx.pass.pipeline) return 1;
    const VkDescriptorType types[]={VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    if (!temporal_fast_layout(&s_world_fx.pass,types,7,64,VK_SHADER_STAGE_COMPUTE_BIT)
        || !temporal_fast_compute(&s_world_fx.pass,shader,"AMPEDUP world motion blur and depth of field")) return 0;
    return 1;
}

static int world_fx_init(void)
{
    if (s_world_fx.ready) return 1;
    if (s_world_fx.failed) return 0;
    if (!world_fx_pipelines()) goto fail;
    const VkImageUsageFlags usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    for (unsigned i=0;i<2;++i)
        if (!nvk_image_new(&s_world_fx.ping[i],VK_FORMAT_R16G16B16A16_SFLOAT,
            s_temporal_fast.ow,s_temporal_fast.oh,1,usage,VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    if (!nvk_image_new(&s_world_fx.focus,VK_FORMAT_R32_SFLOAT,1,1,1,
        VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT)) goto fail;
    for (unsigned i=0;i<2;++i) {
        VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,15},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,6}};
        VkDescriptorPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=3,.poolSizeCount=2,.pPoolSizes=sizes};
        if (vkCreateDescriptorPool(s_dev,&pi,NULL,&s_world_fx.pools[i])!=VK_SUCCESS) goto fail;
        VkDescriptorSetLayout layouts[]={s_world_fx.pass.set_layout,s_world_fx.pass.set_layout,s_world_fx.pass.set_layout};
        VkDescriptorSetAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=s_world_fx.pools[i],.descriptorSetCount=3,.pSetLayouts=layouts};
        if (vkAllocateDescriptorSets(s_dev,&ai,s_world_fx.sets[i])!=VK_SUCCESS) goto fail;
    }
    s_world_fx.ready=1;
    (fprintf)(stderr,"[WORLD_FX] ready %ux%u linear HDR intermediates, pre-HUD, GPU-only\n",s_temporal_fast.ow,s_temporal_fast.oh);
    return 1;
fail:
    world_fx_cleanup();s_world_fx.failed=1;
    (fprintf)(stderr,"[WORLD_FX] initialization failed; retaining unblurred scene\n");
    return 0;
}

/* Explicit numerical/visual proof only. Normal play never reads the GPU back. */
static int world_fx_snapshot(struct nvk_image *before, struct nvk_image *after)
{
    if (!getenv("AMPED_TEST_WORLD_FX_SNAPSHOT") || !s_scene_probe_prefix) return 1;
    static unsigned capture_frame;
    if(!capture_frame){const char *v=getenv("AMPED_TEST_WORLD_FX_SNAPSHOT_FRAME");char *end=NULL;
        unsigned long parsed=v?strtoul(v,&end,10):360;
        capture_frame=v&&(!*v||*end||parsed<1||parsed>3600)?360:(unsigned)parsed;}
    if(getenv("AMPED_TEST_MOTION_EDGES_REFERENCE")){
        if(!s_world_fx.edge_reference_ready || s_world_fx.edge_snapshot_done)return 1;
    }else if(s_world_fx.count!=capture_frame)return 1;
    struct nvk_image *images[8]={before,after,&s_temporal_fast.image[TF_DEPTH],
        &s_temporal_fast.image[TF_MOTION],&s_world_fx.focus,&s_temporal_fast.image[TF_CONFIDENCE]};
    unsigned bytes[8]={8,8,4,4,4,1};
    const char *names[8]={".fx.before.f16",".fx.after.f16",".fx.depth.f32",".fx.motion.f16",".fx.focus.f32",".fx.confidence.u8"};
    struct nvk_buffer buffers[8]={0},pose_readback={0};unsigned image_count=6;
    if(s_world_fx.reference.img){images[image_count]=&s_world_fx.reference;bytes[image_count]=8;names[image_count++]=".fx.reference.f16";}
    int tracked=world_rider_focus_on()&&s_world_rider_focus.ready&&s_world_rider_focus.last_frame==s_presents;
    if(tracked){images[image_count]=&s_world_rider_focus.tracking;bytes[image_count]=16;names[image_count++]=".fx.rider-focus.f32";}
    int ok=0,pending=0,completed=0;VkDeviceSize saved[RING_N];memcpy(saved,s_ring_pos,sizeof saved);
    for (unsigned i=0;i<image_count;++i) {
        if (!nvk_buffer_new(&buffers[i],(VkDeviceSize)images[i]->w*images[i]->h*bytes[i],VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
            || !buffers[i].map) goto done;
        VkImageLayout layout=images[i]->layout;
        nvk_image_to(s_cmd,images[i],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={images[i]->w,images[i]->h,1}};
        vkCmdCopyImageToBuffer(s_cmd,images[i]->img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,buffers[i].buf,1,&copy);
        pending=1;
        nvk_image_to(s_cmd,images[i],layout);
    }
    if(tracked&&s_world_rider_focus.last_pose){
        VkDeviceSize size=(VkDeviceSize)s_world_rider_focus.last_mesh->vertex_count*64;
        if(!nvk_buffer_new(&pose_readback,size,VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,0)||!pose_readback.map)goto done;
        VkMemoryBarrier2 source={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,.srcStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,.dstStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,.dstAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT};
        VkDependencyInfo source_info={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&source};
        vkCmdPipelineBarrier2(s_cmd,&source_info);
        PFN_vkCmdCopyBuffer copy_buffer=(PFN_vkCmdCopyBuffer)vkGetDeviceProcAddr(s_dev,"vkCmdCopyBuffer");
        if(!copy_buffer)goto done;
        VkBufferCopy copy={0,0,size};copy_buffer(s_cmd,s_world_rider_focus.last_pose->buf,pose_readback.buf,1,&copy);
    }
    VkMemoryBarrier2 memory={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,.srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,.dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&memory};
    vkCmdPipelineBarrier2(s_cmd,&di);
    if (!flush(1,FL_READBACK) || s_failed) goto done;
    completed=1;
    memcpy(s_ring_pos,saved,sizeof saved);
    ok=1;
    for (unsigned i=0;i<image_count;++i) ok&=scene_depth_file(names[i],buffers[i].map,(size_t)buffers[i].size);
    if(tracked){
        const WorldFxParams *pc=&s_world_rider_focus.last_params;
        const TemporalSkinRecord *mesh=s_world_rider_focus.last_mesh;
        char rider[1024];int length=snprintf(rider,sizeof rider,
            "{\"frame\":%llu,\"effect_frame\":%llu,\"mesh\":%d,\"shader\":%u,\"indices\":%u,\"vertices\":%u,\"reset\":%u,\"dt\":%.9g,\"alpha\":%.9g,\"far\":%.9g,\"inverse_z\":[%.9g,%.9g,%.9g,%.9g],\"vertex_stride\":64,\"current_clip_offset\":32}",
            (unsigned long long)s_presents,(unsigned long long)s_world_fx.count,s_world_rider_focus.last_selected,
            mesh?mesh->row.shader:0,pc->mode[1],pc->mode[2],pc->mode[3],pc->lens[0],pc->lens[2],pc->lens[3],
            pc->inverse_z[0],pc->inverse_z[1],pc->inverse_z[2],pc->inverse_z[3]);
        if(length<=0||(size_t)length>=sizeof rider)ok=0;else ok&=scene_depth_file(".rider-focus.json",rider,(size_t)length);
        if(mesh){ok&=scene_depth_file(".rider-focus.poses.f32",pose_readback.map,(size_t)pose_readback.size);
            ok&=scene_depth_file(".rider-focus.indices.u32",mesh->indices,(size_t)mesh->index_count*4);}
    }
    char json[512];
    int n=snprintf(json,sizeof json,"{\"frame\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"motion_blur\":%u,\"dof\":%u,\"dof_unit\":\"percent\",\"optimization_mask\":%u}",
        (unsigned long long)s_presents,s_temporal_fast.rw,s_temporal_fast.rh,s_temporal_fast.ow,s_temporal_fast.oh,
        s_world_fx.levels&3u,(s_world_fx.levels&NV2A_WORLD_DOF_MASK)>>NV2A_WORLD_DOF_SHIFT,world_fx_optimizations());
    if (n>0&&(size_t)n<sizeof json) ok&=scene_depth_file(".fx.json",json,(size_t)n);else ok=0;
    (fprintf)(stderr,"[WORLD_FX_SNAPSHOT] captured=%d frame=%llu; excludes timing comparisons\n",ok,(unsigned long long)s_presents);
    if(ok)s_world_fx.edge_snapshot_done=1;
done:
    if(pending&&!completed){flush(1,FL_READBACK);memcpy(s_ring_pos,saved,sizeof saved);}
    for (unsigned i=0;i<image_count;++i) nvk_buffer_free(&buffers[i]);
    nvk_buffer_free(&pose_readback);
    ensure_cmd(); /* The explicit readback flush retired the old command buffer. */
    return ok;
}

static void world_fx_pass(unsigned slot,unsigned set,struct nvk_image *input,struct nvk_image *dest,const WorldFxParams *pc)
{
    nvk_image_to(s_cmd,input,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    nvk_image_to(s_cmd,dest,VK_IMAGE_LAYOUT_GENERAL);
    VkMemoryBarrier2 memory={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.srcAccessMask=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT|VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.dstAccessMask=VK_ACCESS_2_SHADER_STORAGE_READ_BIT|VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    VkDependencyInfo dependency={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&memory};
    vkCmdPipelineBarrier2(s_cmd,&dependency);
    if (!(world_fx_optimizations()&1u) || s_world_fx.bound_input[slot][set]!=input->view || s_world_fx.bound_output[slot][set]!=dest->view) {
        struct nvk_image *resources[]={input,&s_temporal_fast.image[TF_DEPTH],&s_temporal_fast.image[TF_MOTION],
            &s_temporal_fast.image[TF_REACTIVE],&s_temporal_fast.image[TF_CONFIDENCE],&s_world_fx.focus,dest};
        VkDescriptorImageInfo infos[7];VkWriteDescriptorSet writes[7];
        for (unsigned i=0;i<7;++i) {
            infos[i]=(VkDescriptorImageInfo){i<5?(i==0?s_temporal_fast.linear:s_temporal_fast.nearest):VK_NULL_HANDLE,
                resources[i]->view,i<5?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL};
            writes[i]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=s_world_fx.sets[slot][set],
                .dstBinding=i,.descriptorCount=1,.descriptorType=i<5?VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,.pImageInfo=&infos[i]};
        }
        vkUpdateDescriptorSets(s_dev,7,writes,0,NULL);
        s_world_fx.bound_input[slot][set]=input->view;s_world_fx.bound_output[slot][set]=dest->view;
        ++s_world_fx.binding_updates;
    } else ++s_world_fx.binding_reuses;
    vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_world_fx.pass.pipeline);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,s_world_fx.pass.layout,0,1,&s_world_fx.sets[slot][set],0,NULL);
    vkCmdPushConstants(s_cmd,s_world_fx.pass.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof *pc,pc);
    vkCmdDispatch(s_cmd,pc->mode[0]==0?1:(dest->w+7)/8,pc->mode[0]==0?1:(dest->h+7)/8,1);
}

static struct nvk_image *world_fx_dispatch(TemporalFastSlot *slot, struct nvk_image *source,
    const struct nvk_temporal_dispatch *camera, unsigned levels, int motion_valid, int reset, int rider_available)
{
    if (!world_fx_init()) return NULL;
    if (!world_motion_edges_proof()) return NULL;
    if (world_rider_focus_on()&&!world_rider_focus_proof())return NULL;
    unsigned mb=levels&3u,dof=(levels&NV2A_WORLD_DOF_MASK)>>NV2A_WORLD_DOF_SHIFT,slot_index=(unsigned)(slot-s_temporal_fast.slot);
    reset|=s_world_fx.count==0 || s_world_fx.frame+1!=s_presents || s_world_fx.levels!=levels;
    struct nvk_temporal_camera_parameters previous_camera,current_camera;
    if (!nvk_temporal_decompose_camera(s_temporal_camera.previous,&previous_camera)
        || !nvk_temporal_decompose_camera(s_temporal_camera.current,&current_camera)) return NULL;
    if (nvk_world_fx_camera_cut(&current_camera,&previous_camera)) reset=1;
    motion_valid&=!reset;
    float streak_limit=.04f;
    if (s_preview.shutter && motion_valid && mb &&
        ((levels & NV2A_WORLD_LIGHT_MASK) >> NV2A_WORLD_LIGHT_SHIFT) >= NV2A_WORLD_LIGHT_HIGH) {
        double cosine=0;
        for (unsigned i=0;i<3;i++) cosine+=current_camera.forward[i]*previous_camera.forward[i];
        streak_limit=nvk_world_pan_limit(cosine,s_temporal_frame_ms,s_world_fx.pan_limit);
        static int noted;
        if (!noted && streak_limit<.035f) {
            noted=1;
            (fprintf)(stderr,"[VISUAL] adaptive pan limit active frame=%llu limit=%.4f\n",
                (unsigned long long)s_presents,streak_limit);
        }
    }
    s_world_fx.pan_limit=streak_limit;
    int focus_reset=!s_world_fx.focus_have;
    if (!focus_reset && nvk_world_fx_camera_cut(&current_camera,&s_world_fx.focus_camera)) focus_reset=1;
    WorldFxParams pc={0};
    pc.inverse_z[0]=camera->inverse_projection[10];pc.inverse_z[1]=camera->inverse_projection[14];
    pc.inverse_z[2]=camera->inverse_projection[11];pc.inverse_z[3]=camera->inverse_projection[15];
    pc.texel_jitter[0]=1.f/s_temporal_fast.rw;pc.texel_jitter[1]=1.f/s_temporal_fast.rh;
    pc.texel_jitter[2]=s_temporal_jitter[0]/s_temporal_fast.rw;pc.texel_jitter[3]=s_temporal_jitter[1]/s_temporal_fast.rh;
    /* Correct anamorphic render pixels to circular screen-space lens kernels. */
    pc.lens[1]=((float)s_temporal_fast.ow/s_temporal_fast.oh)/fmaxf(camera->camera_aspect,1.f);
    pc.lens[2]=1.f-expf(-fminf(s_temporal_frame_ms,50.f)/450.f);
    nvk_image_to(s_cmd,&s_world_fx.focus,VK_IMAGE_LAYOUT_GENERAL);
    struct nvk_image *result=source;
    WorldFxParams motion_parameters={0};
    for (unsigned pass=0;pass<3;++pass) {
        if ((pass==0&&!dof)||(pass==1&&!mb)||(pass==2&&!dof)) continue;
        struct nvk_image *dest=&s_world_fx.ping[pass==2?1:0];
        struct nvk_image *input=result;
        static const float shutters[]={0,.20f,.35f,.50f};
        static const uint32_t samples[]={0,8,16,32};
        unsigned dof_quality=dof<=30?1u:dof<=60?2u:3u; /* Diagnostic disk-reference taps only. */
        pc.mode[0]=pass;pc.mode[1]=samples[pass==1?mb:dof_quality];pc.mode[2]=pass==0?focus_reset:reset;
        pc.mode[3]=(motion_valid?1u:0u)|((world_fx_optimizations()&4u)?2u:0u);
        if (pass==1 && rider_available && s_preview.shutter && (levels & NV2A_WORLD_LIGHT_MASK))
            pc.mode[3]|=8u;
        pc.lens[0]=pass==0?fminf(s_temporal_frame_ms,50.f)/1000.f:shutters[mb]*fminf(4.f,16.666667f/fmaxf(s_temporal_frame_ms,4.f));
        pc.lens[3]=pass==1?s_temporal_fast.oh*streak_limit:((float)dof/5.f)*s_temporal_fast.oh/1080.f;
        if(pass==0&&world_rider_focus_on()&&world_rider_focus_dispatch(slot,camera,&pc,rider_available))continue;
        if (pass==2) {
            if (!world_dof_dispatch(slot_index,input,dest,&pc,world_fx_optimizations())) return NULL;
            result=dest;
            if (getenv("AMPED_TEST_DOF_OPT_REFERENCE") && getenv("AMPED_TEST_WORLD_FX_SNAPSHOT")
                && s_scene_probe_prefix && s_world_fx.count==359) {
                /* The oracle may rewrite these same descriptor sets only
                 * after the explicitly intrusive, completed GPU wait. */
                VkDeviceSize saved[RING_N];memcpy(saved,s_ring_pos,sizeof saved);
                if (!flush(1,FL_READBACK) || s_failed) return NULL;
                memcpy(s_ring_pos,saved,sizeof saved);ensure_cmd();if (!s_cmd) return NULL;
                if (!s_world_fx.reference.img && !nvk_image_new(&s_world_fx.reference,VK_FORMAT_R16G16B16A16_SFLOAT,
                    s_temporal_fast.ow,s_temporal_fast.oh,1,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT)) return NULL;
                if (!world_dof_dispatch(slot_index,input,&s_world_fx.reference,&pc,0)) return NULL;
                continue;
            }
            /* An explicitly requested, offscreen, same-input legacy reference.
             * No extra reference allocation or dispatch in ordinary play. */
            if (!getenv("AMPED_TEST_DOF_REFERENCE") || !getenv("AMPED_TEST_WORLD_FX_SNAPSHOT")
                || !s_scene_probe_prefix || s_world_fx.count!=359) continue;
            if (!s_world_fx.reference.img && !nvk_image_new(&s_world_fx.reference,VK_FORMAT_R16G16B16A16_SFLOAT,
                s_temporal_fast.ow,s_temporal_fast.oh,1,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT)) return NULL;
            dest=&s_world_fx.reference;
        }
        if (pass==1 && getenv("AMPED_TEST_MOTION_REFERENCE") && getenv("AMPED_TEST_WORLD_FX_SNAPSHOT")
            && s_scene_probe_prefix && s_world_fx.count==359) {
            if (!s_world_fx.reference.img && !nvk_image_new(&s_world_fx.reference,VK_FORMAT_R16G16B16A16_SFLOAT,
                s_temporal_fast.ow,s_temporal_fast.oh,1,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT)) return NULL;
            WorldFxParams reference=pc;reference.mode[3]&=1u;
            world_fx_pass(slot_index,2,input,&s_world_fx.reference,&reference);
        }
        world_fx_pass(slot_index,pass,input,dest,&pc);
        if (pass==1) {
            motion_parameters=pc;
            nvk_image_to(s_cmd,dest,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            result=dest;
        }
    }
    /* Composite in-focus foreground coverage after far-field DoF. Applying it
     * earlier would blur the rider streak with the destination background's
     * CoC. The original source is immutable; only result's own pixel is edited. */
    motion_parameters.mode[3]|=dof?4u:0u;
    if(world_motion_edges_on() && (motion_parameters.mode[3]&1u) && s_temporal_skin.frame==s_presents && s_temporal_skin.count){
        if(getenv("AMPED_TEST_MOTION_EDGES_REFERENCE") && getenv("AMPED_TEST_WORLD_FX_SNAPSHOT")
            &&s_scene_probe_prefix&&s_world_fx.count>=359&&!s_world_fx.edge_reference_ready){
            if(!s_world_fx.reference.img&&!nvk_image_new(&s_world_fx.reference,VK_FORMAT_R16G16B16A16_SFLOAT,
                result->w,result->h,1,VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT))return NULL;
            nvk_image_to(s_cmd,result,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            nvk_image_to(s_cmd,&s_world_fx.reference,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy copy={.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.extent={result->w,result->h,1}};
            vkCmdCopyImage(s_cmd,result->img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,s_world_fx.reference.img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
            s_world_fx.edge_reference_ready=1;
        }
        if(!world_motion_edges_dispatch(&s_world_motion_edges,slot_index,source,&s_temporal_fast.image[TF_DEPTH],
            &s_temporal_fast.image[TF_MOTION],&s_temporal_fast.image[TF_CONFIDENCE],&s_temporal_fast.image[TF_REACTIVE],result,&s_world_fx.focus,&motion_parameters))
            if(!s_world_fx.edge_failure_reported++)(fprintf)(stderr,"[WORLD_MOTION_EDGES] dispatch failed; baseline retained\n");
    }

    if (dof) { s_world_fx.focus_camera=current_camera;s_world_fx.focus_have=1; }
    s_world_fx.frame=s_presents;s_world_fx.levels=levels;++s_world_fx.count;
    if (!world_fx_snapshot(source,result))
        (fprintf)(stderr,"[WORLD_FX_SNAPSHOT] failed; diagnostic capture only\n");
    if (s_world_fx.count<=3 || (s_world_fx.count%120==0 && XR_DIAG_ON()) || reset)
        (fprintf)(stderr,"[WORLD_FX] frame=%llu motion_blur=%u dof=%u velocity_valid=%d reset=%d native=%d\n",
            (unsigned long long)s_presents,mb,dof,motion_valid,reset,!nvk_temporal_sdk_ready());
    if (s_world_fx.count%120==0 && XR_DIAG_ON())
        (fprintf)(stderr,"[WORLD_FX_OPT] mask=%u bindings_updated=%llu reused=%llu\n",world_fx_optimizations(),
            (unsigned long long)s_world_fx.binding_updates,(unsigned long long)s_world_fx.binding_reuses);
    return result;
}
