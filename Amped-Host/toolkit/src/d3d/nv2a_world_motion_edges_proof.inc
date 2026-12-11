/* Tiny, explicit offscreen GPU conformance fixture. Never normal gameplay. */
static int world_motion_edges_proof(void)
{
    static int done,checked,enabled;
    if(!checked){checked=1;enabled=getenv("AMPED_TEST_MOTION_EDGES_PROOF")!=NULL;}
    if(done || !enabled || !s_scene_probe_prefix || s_world_fx.count!=10)return 1;
    done=1;
    enum{PW=128,PH=96,PN=PW*PH};
    struct nvk_image images[9]={0};struct nvk_buffer uploads[6]={0},readback[3]={0};
    WorldMotionEdges proof={0};int ok=0,submitted=0;
    const VkFormat formats[]={VK_FORMAT_R32G32B32A32_SFLOAT,VK_FORMAT_R32_SFLOAT,VK_FORMAT_R32G32_SFLOAT,
        VK_FORMAT_R8_UINT,VK_FORMAT_R8_UNORM,VK_FORMAT_R16G16B16A16_SFLOAT,VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_FORMAT_R32_SFLOAT,VK_FORMAT_R16G16B16A16_SFLOAT};
    const unsigned strides[]={16,4,8,1,1,8};
    for(unsigned i=0;i<9;++i){
        VkImageUsageFlags usage=i<5?VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT:
            VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if(!nvk_image_new(&images[i],formats[i],i==7?1:PW,i==7?1:PH,1,usage,VK_IMAGE_ASPECT_COLOR_BIT))goto finish;
        if(i<6 &&(!nvk_buffer_new(&uploads[i],PN*strides[i],VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,VK_MEMORY_PROPERTY_HOST_CACHED_BIT)||!uploads[i].map))goto finish;
    }
    for(unsigned y=0;y<PH;++y)for(unsigned x=0;x<PW;++x){
        unsigned p=y*PW+x;int rider=x>=48&&x<80&&y>=30&&y<66,occluder=x>=80&&x<84&&y>=20&&y<76;
        float c[4]={.2f,.2f,.2f,1};uint16_t half[4]={0x3266,0x3266,0x3266,0x3c00};
        float z=10,velocity[2]={0,0};uint8_t confidence=1,reactive=0;
        if(rider){c[0]=1;c[1]=c[2]=0;half[0]=0x3c00;half[1]=half[2]=0;z=3;velocity[0]=24;confidence=2;
            if(y<36)reactive=255;if(y>=62)confidence=3;}
        if(occluder){c[0]=c[2]=0;c[1]=1;half[0]=half[2]=0;half[1]=0x3c00;z=2;}
        if(x>=42&&x<47&&y>=44&&y<48)confidence=0;
        memcpy((char*)uploads[0].map+p*16,c,16);
        ((float*)uploads[1].map)[p]=(100.f/99.9f)-(10.f/99.9f)/z;
        memcpy((char*)uploads[2].map+p*8,velocity,8);
        ((uint8_t*)uploads[3].map)[p]=confidence;((uint8_t*)uploads[4].map)[p]=reactive;
        memcpy((char*)uploads[5].map+p*8,half,8);
    }
    for(unsigned i=0;i<9;++i){
        nvk_image_to(s_cmd,&images[i],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if(i==7){
            VkClearColorValue focus={.float32={1.f,0,0,0}};
            VkImageSubresourceRange range={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
            vkCmdClearColorImage(s_cmd,images[i].img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&focus,1,&range);
            continue;
        }
        VkBufferImageCopy copy={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={PW,PH,1}};
        vkCmdCopyBufferToImage(s_cmd,uploads[i<6?i:5].buf,images[i].img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
    }
    WorldFxParams pc={.inverse_z={0,1,-9.99f,10},.texel_jitter={1.f/PW,1.f/PH,0,0},.lens={.5f,1,0,32},.mode={0,32,0,1}};
    if(!world_motion_edges_dispatch(&proof,0,&images[0],&images[1],&images[2],&images[3],&images[4],&images[5],&images[7],&pc))goto finish;
    pc.mode[3]=0; /* A camera-cut/invalid-history frame must remain untouched. */
    if(!world_motion_edges_dispatch(&proof,1,&images[0],&images[1],&images[2],&images[3],&images[4],&images[6],&images[7],&pc))goto finish;
    pc.mode[3]=5; /* A defocused rider must not add sharp colour after DoF. */
    if(!world_motion_edges_dispatch(&proof,1,&images[0],&images[1],&images[2],&images[3],&images[4],&images[8],&images[7],&pc))goto finish;
    for(unsigned i=0;i<3;++i){
        if(!nvk_buffer_new(&readback[i],PN*8,VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,VK_MEMORY_PROPERTY_HOST_CACHED_BIT)||!readback[i].map)goto finish;
        struct nvk_image *output=&images[i==2?8:5+i];
        nvk_image_to(s_cmd,output,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={PW,PH,1}};
        vkCmdCopyImageToBuffer(s_cmd,output->img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback[i].buf,1,&copy);
    }
    VkMemoryBarrier2 memory={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,.srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,.dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dependency={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&memory};
    vkCmdPipelineBarrier2(s_cmd,&dependency);
    VkDeviceSize saved[RING_N];memcpy(saved,s_ring_pos,sizeof saved);
    if(!flush(1,FL_READBACK)||s_failed)goto finish;
    submitted=1;memcpy(s_ring_pos,saved,sizeof saved);
    ok=scene_depth_file(".edges.synthetic.f16",readback[0].map,PN*8)
        &&scene_depth_file(".edges.cut.f16",readback[1].map,PN*8)
        &&scene_depth_file(".edges.defocused.f16",readback[2].map,PN*8)
        &&scene_depth_file(".edges.baseline.f16",uploads[5].map,PN*8);
    (fprintf)(stderr,"[WORLD_MOTION_EDGES_PROOF] captured=%d 128x96 velocity=24 shutter=0.5; excludes timing\n",ok);
finish:
    if(!submitted){
        /* Any recorded use must finish before temporary resources are freed. */
        VkDeviceSize saved_finish[RING_N];memcpy(saved_finish,s_ring_pos,sizeof saved_finish);
        flush(1,FL_READBACK);memcpy(s_ring_pos,saved_finish,sizeof saved_finish);
    }
    world_motion_edges_cleanup(&proof);
    for(unsigned i=0;i<9;++i)nvk_image_free(&images[i]);
    for(unsigned i=0;i<6;++i)nvk_buffer_free(&uploads[i]);
    for(unsigned i=0;i<3;++i)nvk_buffer_free(&readback[i]);
    ensure_cmd();return ok;
}
