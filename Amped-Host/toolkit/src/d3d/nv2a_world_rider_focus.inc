/* Autofocus from owned, GPU-evaluated rider geometry, not screen-region depth.
 * One reduction over the largest validated matched rider component.
 * Index-weighted geometric mean of positive view depths; occlusion/background
 * cannot replace the target. Missing tracking holds focus; a cut without a
 * target leaves the scene sharp until a fresh rider target is acquired. */
typedef struct {
    TemporalFastPass pass;
    struct nvk_image tracking;
    struct nvk_buffer dummy;
    VkDescriptorPool pool;
    VkDescriptorSet sets[2];
    VkBuffer bound_pose[2],bound_index[2];
    VkImageView bound_focus[2];
    uint64_t bound_generation[2];
    WorldFxParams last_params;
    const TemporalSkinRecord *last_mesh;
    struct nvk_buffer *last_pose;
    uint64_t frames,last_frame;
    int ready,failed,last_selected,last_available;
} WorldRiderFocus;
static WorldRiderFocus s_world_rider_focus;
static void world_rider_focus_cleanup(WorldRiderFocus *state)
{
    temporal_fast_pass_free(&state->pass);
    if(state->pool)vkDestroyDescriptorPool(s_dev,state->pool,NULL);
    nvk_image_free(&state->tracking);nvk_buffer_free(&state->dummy);memset(state,0,sizeof *state);
}
static int world_rider_focus_init(WorldRiderFocus *state)
{
    static const char shader[]=
        "#version 450\nlayout(local_size_x=64) in;\n"
        "struct Pose{vec4 currentRaw;vec4 previousRaw;vec4 currentClip;vec4 previousClip;};\n"
        "layout(std430,binding=0) readonly buffer Poses{Pose poses[];};\n"
        "layout(std430,binding=1) readonly buffer Indices{uint indices[];};\n"
        "layout(r32f,binding=2) uniform image2D focusState;\n"
        "layout(rgba32f,binding=3) uniform image2D trackingState;\n"
        "layout(push_constant) uniform Params{vec4 inverseZ;vec4 texelJitter;vec4 lens;uvec4 mode;}pc;\n"
        "shared vec4 partial[64];\n"
        "void main(){uint lane=gl_LocalInvocationIndex;vec4 sum=vec4(0);\n"
        "for(uint i=lane;i<pc.mode.y;i+=64u){uint vertex=indices[pc.mode.x+i];if(vertex>=pc.mode.z)continue;\n"
        "vec4 clip=poses[vertex].currentClip;if(any(isnan(clip))||any(isinf(clip))||clip.w<=1e-8)continue;\n"
        "float z=clip.z/clip.w;if(z<0.0||z>1.0)continue;float denominator=pc.inverseZ.z*z+pc.inverseZ.w;\n"
        "if(abs(denominator)<1e-12)continue;float distance=abs((pc.inverseZ.x*z+pc.inverseZ.y)/denominator);\n"
        "if(isnan(distance)||isinf(distance)||distance<=0.05||distance>=pc.lens.w)continue;\n"
        "vec2 uv=clip.xy/clip.w*vec2(0.5,-0.5)+0.5;sum+=vec4(log(distance),1,uv);}\n"
        "partial[lane]=sum;barrier();for(uint step=32u;step>0u;step>>=1u){\n"
        "if(lane<step)partial[lane]+=partial[lane+step];barrier();}if(lane!=0u)return;sum=partial[0];\n"
        "vec4 previous=pc.mode.w!=0u?vec4(0):imageLoad(trackingState,ivec2(0));bool locked=previous.y!=0.0;\n"
        "float old=locked?max(imageLoad(focusState,ivec2(0)).r,0.05):pc.lens.w,focus=old;vec4 result;\n"
        "if(sum.y>0.0){float target=exp(sum.x/sum.y);focus=target;\n"
        "if(locked){float delta=log2(target/old);if(abs(delta)<0.035)delta=0.0;\n"
        "focus=old*exp2(clamp(delta*pc.lens.z,-pc.lens.x*2.0,pc.lens.x*2.0));}\n"
        "result=vec4(target,sum.y,sum.zw/sum.y);}\n"
        "else result=locked?vec4(previous.x,-1,previous.zw):vec4(0);\n"
        "imageStore(focusState,ivec2(0),vec4(focus));imageStore(trackingState,ivec2(0),result);\n"
        "imageStore(trackingState,ivec2(1,0),vec4(old,pc.lens.x,pc.lens.z,locked?1:0));}\n";
    if(state->ready)return 1;if(state->failed)return 0;
    const VkDescriptorType types[]={VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    if(!temporal_fast_layout(&state->pass,types,4,sizeof(WorldFxParams),VK_SHADER_STAGE_COMPUTE_BIT)
        ||!temporal_fast_compute(&state->pass,shader,"AMPEDUP rider geometry autofocus"))goto fail;
    if(!nvk_image_new(&state->tracking,VK_FORMAT_R32G32B32A32_SFLOAT,2,1,1,
        VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT)
        ||!nvk_buffer_new(&state->dummy,64,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,0)||!state->dummy.map)goto fail;
    memset(state->dummy.map,0,64);
    VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,4},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,4}};
    VkDescriptorPoolCreateInfo pool={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=2,.poolSizeCount=2,.pPoolSizes=sizes};
    if(vkCreateDescriptorPool(s_dev,&pool,NULL,&state->pool)!=VK_SUCCESS)goto fail;
    VkDescriptorSetLayout layouts[]={state->pass.set_layout,state->pass.set_layout};
    VkDescriptorSetAllocateInfo alloc={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=state->pool,.descriptorSetCount=2,.pSetLayouts=layouts};
    if(vkAllocateDescriptorSets(s_dev,&alloc,state->sets)!=VK_SUCCESS)goto fail;
    state->ready=1;state->last_selected=-1;return 1;
fail:
    world_rider_focus_cleanup(state);state->failed=1;
    (fprintf)(stderr,"[RIDER_FOCUS] initialization failed; legacy autofocus retained\n");return 0;
}
static int world_rider_focus_record(WorldRiderFocus *state,unsigned slot,struct nvk_buffer *poses,
    struct nvk_buffer *indices,struct nvk_image *focus,const WorldFxParams *pc)
{
    if(!world_rider_focus_init(state))return 0;
    nvk_image_to(s_cmd,focus,VK_IMAGE_LAYOUT_GENERAL);nvk_image_to(s_cmd,&state->tracking,VK_IMAGE_LAYOUT_GENERAL);
    VkMemoryBarrier2 memory={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_HOST_BIT|VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask=VK_ACCESS_2_HOST_WRITE_BIT|VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT|VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask=VK_ACCESS_2_SHADER_STORAGE_READ_BIT|VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    VkDependencyInfo dependency={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&memory};
    vkCmdPipelineBarrier2(s_cmd,&dependency);
    if(state->bound_pose[slot]!=poses->buf||state->bound_index[slot]!=indices->buf||state->bound_focus[slot]!=focus->view
        ||state->bound_generation[slot]!=s_temporal_skin_gpu_created){
        VkDescriptorBufferInfo buffers[]={{poses->buf,0,VK_WHOLE_SIZE},{indices->buf,0,VK_WHOLE_SIZE}};
        VkDescriptorImageInfo images[]={{VK_NULL_HANDLE,focus->view,VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE,state->tracking.view,VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[4];
        for(unsigned i=0;i<4;++i)writes[i]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet=state->sets[slot],.dstBinding=i,.descriptorCount=1,
            .descriptorType=i<2?VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pBufferInfo=i<2?&buffers[i]:NULL,.pImageInfo=i>=2?&images[i-2]:NULL};
        vkUpdateDescriptorSets(s_dev,4,writes,0,NULL);
        state->bound_pose[slot]=poses->buf;state->bound_index[slot]=indices->buf;state->bound_focus[slot]=focus->view;
        state->bound_generation[slot]=s_temporal_skin_gpu_created;
    }
    vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,state->pass.pipeline);
    vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,state->pass.layout,0,1,&state->sets[slot],0,NULL);
    vkCmdPushConstants(s_cmd,state->pass.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof *pc,pc);
    vkCmdDispatch(s_cmd,1,1,1);
    return 1;
}
static int world_rider_focus_dispatch(TemporalFastSlot *slot,const struct nvk_temporal_dispatch *camera,
    const WorldFxParams *params,int available)
{
    WorldRiderFocus *state=&s_world_rider_focus;unsigned slot_index=(unsigned)(slot-s_temporal_fast.slot);
    if(!world_rider_focus_init(state))return 0;
    available=available&&s_temporal_skin_prepared[slot_index]==s_presents;
    static int checked;static unsigned drop_first,drop_last;
    if(!checked){checked=1;const char *drop=getenv("AMPED_TEST_RIDER_FOCUS_DROP");
        if(drop&&sscanf(drop,"%u:%u",&drop_first,&drop_last)!=2)drop_first=drop_last=0;}
    unsigned effect_frame=(unsigned)(s_world_fx.count+1);
    if(drop_first&&effect_frame>=drop_first&&effect_frame<=drop_last)available=0;
    int selected=-1;uint32_t offset=0,selected_offset=0;
    if(available)for(unsigned i=0;i<s_temporal_skin.count;++i){
        const TemporalSkinRecord *mesh=&s_temporal_skin.current[i];
        if(selected<0||mesh->index_count>s_temporal_skin.current[selected].index_count){selected=(int)i;selected_offset=offset;}
        offset+=mesh->index_count;
    }
    WorldFxParams pc=*params;pc.mode[0]=selected_offset;pc.mode[1]=pc.mode[2]=0;pc.mode[3]=params->mode[2];
    pc.lens[3]=camera->camera_far;
    struct nvk_buffer *pose=&state->dummy,*indices=&state->dummy;
    state->last_mesh=NULL;state->last_pose=NULL;
    if(selected>=0){
        const TemporalSkinRecord *mesh=&s_temporal_skin.current[selected];
        pose=&s_temporal_skin_gpu[slot_index][selected].buffers[5];indices=&slot->indices;
        if(!pose->buf||pose->size<(VkDeviceSize)mesh->vertex_count*64)return 0;
        pc.mode[1]=mesh->index_count;pc.mode[2]=mesh->vertex_count;
        state->last_mesh=mesh;state->last_pose=pose;
    }
    if(!world_rider_focus_record(state,slot_index,pose,indices,&s_world_fx.focus,&pc))return 0;
    state->last_params=pc;state->last_frame=s_presents;
    if(++state->frames<=3||(state->frames%120==0 && XR_DIAG_ON())||pc.mode[3]||selected!=state->last_selected)
        (fprintf)(stderr,"[RIDER_FOCUS] frame=%llu effect=%u mesh=%d indices=%u vertices=%u reset=%u available=%d; GPU-only\n",
            (unsigned long long)s_presents,effect_frame,selected,pc.mode[1],pc.mode[2],pc.mode[3],selected>=0);
    state->last_selected=selected;state->last_available=selected>=0;return 1;
}
