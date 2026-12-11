/* Tiny explicit GPU conformance fixture; never part of ordinary play/timing. */
static int world_rider_focus_proof(void)
{
    static int checked,enabled,done;
    if(!checked){checked=1;enabled=getenv("AMPED_TEST_RIDER_FOCUS_PROOF")!=NULL;}
    if(!enabled||done||s_world_fx.count!=10||!s_scene_probe_prefix)return 1;
    done=1;enum{STEPS=10};WorldRiderFocus state={0};
    struct nvk_image focus={0};struct nvk_buffer poses={0},indices={0},readback={0};
    int ok=0,pending=0;float results[STEPS][9];VkDeviceSize saved[RING_N];
    if(!nvk_image_new(&focus,VK_FORMAT_R32_SFLOAT,1,1,1,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT)
        ||!nvk_buffer_new(&poses,3*64,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,0)
        ||!nvk_buffer_new(&indices,12,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,0)
        ||!nvk_buffer_new(&readback,48,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,0)
        ||!poses.map||!indices.map||!readback.map)goto finish;
    uint32_t ids[]={0,1,2};memcpy(indices.map,ids,sizeof ids);
    WorldFxParams pc={.inverse_z={0,1,-9.99f,10},.lens={1.f/60,1,0,100},.mode={0,3,3,1}};
    pc.lens[2]=1.f-expf(-(1.f/60)/.45f);
    for(unsigned step=0;step<STEPS;++step){
        float distance=step==0?3.f:step>=6?12.f:6.f;
        float u=step==0?.15f:step==8?1.2f:.83f,v=step==0?.25f:step==8?-.4f:.78f;
        memset(poses.map,0,3*64);
        for(unsigned i=0;i<3;++i){
            float *clip=(float*)poses.map+i*16+8;
            clip[0]=2*u-1;clip[1]=1-2*v;clip[2]=(100.f/99.9f)-(10.f/99.9f)/distance;clip[3]=1;
            if(step==5)clip[3]=-1;
            if(step==7)clip[0]=NAN;
            if(step==9)clip[2]=-1;
        }
        pc.mode[1]=(step==2||step==3)?0:3;pc.mode[3]=step==0||step==3||step==6;
        memcpy(saved,s_ring_pos,sizeof saved);pending=1;
        if(!world_rider_focus_record(&state,step%2,&poses,&indices,&focus,&pc))goto finish;
        VkMemoryBarrier2 reuse={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask=VK_PIPELINE_STAGE_2_HOST_BIT|VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask=VK_ACCESS_2_HOST_READ_BIT|VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,.dstAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo reuse_info={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&reuse};
        vkCmdPipelineBarrier2(s_cmd,&reuse_info);
        for(unsigned i=0;i<2;++i){
            struct nvk_image *image=i?&state.tracking:&focus;nvk_image_to(s_cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy copy={.bufferOffset=i?16:0,.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={image->w,image->h,1}};
            vkCmdCopyImageToBuffer(s_cmd,image->img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.buf,1,&copy);
            nvk_image_to(s_cmd,image,VK_IMAGE_LAYOUT_GENERAL);
        }
        VkMemoryBarrier2 host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,.srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,.dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT};
        VkDependencyInfo dep={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&host};vkCmdPipelineBarrier2(s_cmd,&dep);
        if(!flush(1,FL_READBACK)||s_failed)goto finish;
        pending=0;memcpy(s_ring_pos,saved,sizeof saved);
        memcpy(results[step],readback.map,4);memcpy(results[step]+1,(char*)readback.map+16,32);ensure_cmd();
    }
    ok=scene_depth_file(".rider-focus.proof.f32",results,sizeof results);
finish:
    if(pending){flush(1,FL_READBACK);memcpy(s_ring_pos,saved,sizeof saved);}
    world_rider_focus_cleanup(&state);nvk_image_free(&focus);
    nvk_buffer_free(&poses);nvk_buffer_free(&indices);nvk_buffer_free(&readback);ensure_cmd();
    (fprintf)(stderr,"[RIDER_FOCUS_PROOF] captured=%d steps=10; explicit readbacks, excludes timing\n",ok);return ok;
}
