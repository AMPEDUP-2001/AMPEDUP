/* Conservative exterior rider coverage. TileMax/NeighborMax search only the
 * trusted skin mask; this is not complete background-hole reconstruction.
 * Final pass reads/writes its OWN baseline pixel through one storage image.
 * All neighbour gathers read immutable source colour/depth/motion instead. */
typedef struct {
    TemporalFastPass tile, neighbor, spread;
    struct nvk_image maximum, dilated;
    VkDescriptorPool pools[2];
    VkDescriptorSet sets[2][3];
    VkImageView bound[2][3][8];
    uint32_t width,height,tile_size;
    uint64_t frames;
    int ready,failed;
} WorldMotionEdges;
static WorldMotionEdges s_world_motion_edges;

static void world_motion_edges_cleanup(WorldMotionEdges *state)
{
    temporal_fast_pass_free(&state->tile);temporal_fast_pass_free(&state->neighbor);temporal_fast_pass_free(&state->spread);
    for (unsigned i=0;i<2;++i) if(state->pools[i])vkDestroyDescriptorPool(s_dev,state->pools[i],NULL);
    nvk_image_free(&state->maximum);nvk_image_free(&state->dilated);memset(state,0,sizeof *state);
}
static int world_motion_edges_on(void)
{
    static int value=-1;
    if(value<0){const char *flag=getenv("AMPED_TEST_MOTION_EDGES");value=flag&&!strcmp(flag,"1");}
    return value;
}
#define WORLD_EDGE_PARAMS "layout(push_constant) uniform Params{vec4 inverseZ;vec4 texelJitter;vec4 lens;uvec4 mode;}pc;\n"
static int world_motion_edges_init(WorldMotionEdges *state,uint32_t width,uint32_t height,uint32_t tile_size)
{
    static const char tile_shader[]=
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(binding=0) uniform sampler2D motionIn;layout(binding=1) uniform usampler2D confidenceIn;\n"
        "layout(binding=2) uniform sampler2D reactiveIn;layout(rg16f,binding=3) writeonly uniform image2D maximum;\n"
        WORLD_EDGE_PARAMS
        "shared vec2 candidates[64];\n"
        "void main(){uint lane=gl_LocalInvocationIndex;ivec2 outputSize=ivec2(pc.mode.z>>16,pc.mode.z&65535u);\n"
        "ivec2 origin=ivec2(gl_WorkGroupID.xy)*int(pc.mode.x);vec2 best=vec2(0);\n"
        "for(uint y=gl_LocalInvocationID.y;y<pc.mode.x;y+=8u)for(uint x=gl_LocalInvocationID.x;x<pc.mode.x;x+=8u){\n"
        "ivec2 p=origin+ivec2(x,y);if(any(greaterThanEqual(p,outputSize)))continue;\n"
        "vec2 uv=clamp((vec2(p)+0.5)/vec2(outputSize)+pc.texelJitter.zw,vec2(0),vec2(1));\n"
        "if(textureLod(confidenceIn,uv,0).r!=2u||textureLod(reactiveIn,uv,0).r>0.1)continue;\n"
        "vec2 v=textureLod(motionIn,uv,0).xy*pc.texelJitter.xy*vec2(outputSize)*pc.lens.x;\n"
        "vec2 physical=v/vec2(pc.lens.y,1);v*=min(1.0,pc.lens.w/max(length(physical),0.001));\n"
        "if(!any(isnan(v))&&!any(isinf(v))&&dot(v,v)>dot(best,best))best=v;}\n"
        "candidates[lane]=best;barrier();for(uint step=32u;step>0u;step>>=1u){\n"
        "if(lane<step){vec2 other=candidates[lane+step];if(dot(other,other)>dot(candidates[lane],candidates[lane]))candidates[lane]=other;}barrier();}\n"
        "if(lane==0u)imageStore(maximum,ivec2(gl_WorkGroupID.xy),vec4(candidates[0],0,0));}\n";
    static const char neighbor_shader[]=
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(binding=0) uniform sampler2D maximum;layout(rg16f,binding=1) writeonly uniform image2D dilated;\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy),size=imageSize(dilated);if(any(greaterThanEqual(p,size)))return;\n"
        "vec2 best=texelFetch(maximum,p,0).xy;for(int y=-1;y<=1;y++)for(int x=-1;x<=1;x++){\n"
        "vec2 v=texelFetch(maximum,clamp(p+ivec2(x,y),ivec2(0),size-1),0).xy;\n"
        "if(dot(v,v)>dot(best,best)*1.001)best=v;}imageStore(dilated,p,vec4(best,0,0));}\n";
    static const char spread_shader[]=
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(binding=0) uniform sampler2D colorIn;layout(binding=1) uniform sampler2D depthIn;\n"
        "layout(binding=2) uniform sampler2D motionIn;layout(binding=3) uniform usampler2D confidenceIn;\n"
        "layout(binding=4) uniform sampler2D reactiveIn;layout(binding=5) uniform sampler2D dilated;\n"
        "layout(rgba16f,binding=6) uniform image2D baseline;\n"
        "layout(r32f,binding=7) readonly uniform image2D focusState;\n"
        WORLD_EDGE_PARAMS
        "vec2 depthUV(vec2 uv){return clamp(uv+pc.texelJitter.zw,vec2(0),vec2(1));}\n"
        "float distanceAt(vec2 uv){float z=textureLod(depthIn,depthUV(uv),0).r;float d=pc.inverseZ.z*z+pc.inverseZ.w;\n"
        "return abs(d)>1e-12?clamp(abs((pc.inverseZ.x*z+pc.inverseZ.y)/d),0.001,1e7):1e7;}\n"
        "vec4 riderColorAt(vec2 uv){ivec2 size=textureSize(colorIn,0);vec2 position=uv*vec2(size)-0.5,f=fract(position);ivec2 first=ivec2(floor(position));vec4 sum=vec4(0);\n"
        "for(int y=0;y<2;y++)for(int x=0;x<2;x++){ivec2 p=clamp(first+ivec2(x,y),ivec2(0),size-1);vec2 q=(vec2(p)+0.5)/vec2(size);\n"
        "if(textureLod(confidenceIn,depthUV(q),0).r!=2u||textureLod(reactiveIn,depthUV(q),0).r>0.1)continue;\n"
        "float w=(x==0?1.0-f.x:f.x)*(y==0?1.0-f.y:f.y);sum+=vec4(texelFetch(colorIn,p,0).rgb,1)*w;}return sum;}\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy),size=imageSize(baseline);if(any(greaterThanEqual(p,size)))return;\n"
        "if((pc.mode.w&1u)==0u)return;vec2 dominant=texelFetch(dilated,p/int(pc.mode.x),0).xy;\n"
        "float extent=length(dominant);if(extent<0.5)return;vec2 uv=(vec2(p)+0.5)/vec2(size),duv=depthUV(uv);\n"
        "if(textureLod(confidenceIn,duv,0).r!=1u||textureLod(reactiveIn,duv,0).r>0.1)return;\n"
        "float z=distanceAt(uv),coverage=0.0;vec3 color=vec3(0);\n"
        "uint count=min(pc.mode.y,max(8u,uint(ceil(extent/0.75))));\n"
        "for(uint i=0u;i<count;i++){float t=(float(i)+0.5)/float(count)-0.5;vec2 q=uv+dominant*t/vec2(size);\n"
        "if(any(lessThan(q,vec2(0)))||any(greaterThan(q,vec2(1))))continue;vec2 qdepth=depthUV(q);\n"
        "if(textureLod(confidenceIn,qdepth,0).r!=2u||textureLod(reactiveIn,qdepth,0).r>0.1)continue;\n"
        "float objectZ=distanceAt(q),visible=smoothstep(0.0,0.02,(z-objectZ)/max(z,0.001));if(visible<=0.0)continue;\n"
        "if((pc.mode.w&4u)!=0u){float focus=max(imageLoad(focusState,ivec2(0)).r,0.001);visible*=1.0-smoothstep(1.45,1.55,objectZ/focus);if(visible<=0.0)continue;}\n"
        "vec2 v=textureLod(motionIn,qdepth,0).xy*pc.texelJitter.xy*vec2(size)*pc.lens.x;\n"
        "vec2 physical=v/vec2(pc.lens.y,1);float speed=length(physical);v*=min(1.0,pc.lens.w/max(speed,0.001));\n"
        "physical=v/vec2(pc.lens.y,1);speed=length(physical);if(speed<0.5)continue;\n"
        "vec2 offset=(uv-q)*vec2(size)/vec2(pc.lens.y,1);float along=dot(offset,physical)/max(dot(physical,physical),0.001);\n"
        "float crossDistance=length(offset-physical*along);float support=1.0-smoothstep(0.5,1.25,crossDistance);\n"
        "support*=1.0-smoothstep(0.5-0.5/speed,0.5+0.5/speed,abs(along));support*=visible;\n"
        "vec4 riderSample=riderColorAt(q);if(riderSample.a<=1e-5)continue;color+=riderSample.rgb/riderSample.a*support;coverage+=support;}\n"
        "if(coverage>1e-5){vec4 base=imageLoad(baseline,p);float alpha=clamp(coverage/float(count),0.0,1.0);\n"
        "imageStore(baseline,p,vec4(mix(base.rgb,color/coverage,alpha),base.a));}}\n";
    if(state->ready)return state->width==width&&state->height==height&&state->tile_size==tile_size;
    if(state->failed)return 0;
    state->width=width;state->height=height;state->tile_size=tile_size;
    const VkDescriptorType tile_types[]={VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    const VkDescriptorType neighbor_types[]={VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    const VkDescriptorType spread_types[]={VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    if(!temporal_fast_layout(&state->tile,tile_types,4,sizeof(WorldFxParams),VK_SHADER_STAGE_COMPUTE_BIT)
        ||!temporal_fast_compute(&state->tile,tile_shader,"AMPEDUP trusted rider TileMax")
        ||!temporal_fast_layout(&state->neighbor,neighbor_types,2,sizeof(WorldFxParams),VK_SHADER_STAGE_COMPUTE_BIT)
        ||!temporal_fast_compute(&state->neighbor,neighbor_shader,"AMPEDUP trusted rider NeighborMax")
        ||!temporal_fast_layout(&state->spread,spread_types,8,sizeof(WorldFxParams),VK_SHADER_STAGE_COMPUTE_BIT)
        ||!temporal_fast_compute(&state->spread,spread_shader,"AMPEDUP exterior rider motion coverage"))goto fail;
    const VkImageUsageFlags usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
    if(!nvk_image_new(&state->maximum,VK_FORMAT_R16G16_SFLOAT,(width+tile_size-1)/tile_size,(height+tile_size-1)/tile_size,1,usage,VK_IMAGE_ASPECT_COLOR_BIT)
        ||!nvk_image_new(&state->dilated,VK_FORMAT_R16G16_SFLOAT,state->maximum.w,state->maximum.h,1,usage,VK_IMAGE_ASPECT_COLOR_BIT))goto fail;
    for(unsigned i=0;i<2;++i){
        VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,10},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,4}};
        VkDescriptorPoolCreateInfo pool={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=3,.poolSizeCount=2,.pPoolSizes=sizes};
        if(vkCreateDescriptorPool(s_dev,&pool,NULL,&state->pools[i])!=VK_SUCCESS)goto fail;
        VkDescriptorSetLayout layouts[]={state->tile.set_layout,state->neighbor.set_layout,state->spread.set_layout};
        VkDescriptorSetAllocateInfo alloc={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=state->pools[i],.descriptorSetCount=3,.pSetLayouts=layouts};
        if(vkAllocateDescriptorSets(s_dev,&alloc,state->sets[i])!=VK_SUCCESS)goto fail;
    }
    state->ready=1;
    (fprintf)(stderr,"[WORLD_MOTION_EDGES] ready %ux%u tiles=%ux%u tile_size=%u; in-place exterior coverage\n",width,height,state->maximum.w,state->maximum.h,tile_size);
    return 1;
fail:
    world_motion_edges_cleanup(state);state->failed=1;
    (fprintf)(stderr,"[WORLD_MOTION_EDGES] initialization failed; baseline blur retained\n");return 0;
}
#undef WORLD_EDGE_PARAMS

static int world_motion_edges_dispatch(WorldMotionEdges *state,unsigned slot,struct nvk_image *color,struct nvk_image *depth,
    struct nvk_image *motion,struct nvk_image *confidence,struct nvk_image *reactive,struct nvk_image *baseline,struct nvk_image *focus,const WorldFxParams *params)
{
    if(!(params->mode[3]&1u))return 1;
    unsigned tile_size=16;
    while(tile_size<128 && tile_size<params->lens[3]*fmaxf(params->lens[1],1.f)*.5f)tile_size*=2;
    if(!world_motion_edges_init(state,baseline->w,baseline->h,tile_size))return 0;
    WorldFxParams pc=*params;pc.mode[0]=tile_size;pc.mode[2]=(baseline->w<<16)|baseline->h;
    for(unsigned pass=0;pass<3;++pass){
        TemporalFastPass *pipeline=pass==0?&state->tile:pass==1?&state->neighbor:&state->spread;
        struct nvk_image *resources[8];unsigned n=pass==0?4:pass==1?2:8;
        if(pass==0){resources[0]=motion;resources[1]=confidence;resources[2]=reactive;resources[3]=&state->maximum;}
        else if(pass==1){resources[0]=&state->maximum;resources[1]=&state->dilated;}
        else{resources[0]=color;resources[1]=depth;resources[2]=motion;resources[3]=confidence;resources[4]=reactive;resources[5]=&state->dilated;resources[6]=baseline;resources[7]=focus;}
        int changed=0;for(unsigned i=0;i<n;++i){int sampled=pass==2?i<6:i<n-1;changed|=state->bound[slot][pass][i]!=resources[i]->view;nvk_image_to(s_cmd,resources[i],sampled?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL);}
        if(changed){
            VkDescriptorImageInfo infos[8];VkWriteDescriptorSet writes[8];
            for(unsigned i=0;i<n;++i){int sampled=pass==2?i<6:i<n-1;
                infos[i]=(VkDescriptorImageInfo){sampled?(pass==2&&i==0?s_temporal_fast.linear:s_temporal_fast.nearest):VK_NULL_HANDLE,
                    resources[i]->view,sampled?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL};
                writes[i]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=state->sets[slot][pass],.dstBinding=i,.descriptorCount=1,
                    .descriptorType=sampled?VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,.pImageInfo=&infos[i]};
                state->bound[slot][pass][i]=resources[i]->view;
            }
            vkUpdateDescriptorSets(s_dev,n,writes,0,NULL);
        }
        vkCmdBindPipeline(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline->pipeline);
        vkCmdBindDescriptorSets(s_cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline->layout,0,1,&state->sets[slot][pass],0,NULL);
        vkCmdPushConstants(s_cmd,pipeline->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof pc,&pc);
        if(pass==0)vkCmdDispatch(s_cmd,state->maximum.w,state->maximum.h,1);
        else{struct nvk_image *out=pass==2?baseline:resources[n-1];vkCmdDispatch(s_cmd,(out->w+7)/8,(out->h+7)/8,1);}
        nvk_image_to(s_cmd,pass==2?baseline:resources[n-1],VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if(++state->frames<=3 || state->frames%120==0)
        (fprintf)(stderr,"[WORLD_MOTION_EDGES] submitted=%llu quality_samples=%u\n",(unsigned long long)state->frames,params->mode[1]);
    return 1;
}
