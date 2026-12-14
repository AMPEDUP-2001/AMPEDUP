/* Project-owned NGX adapter; the official signed NVIDIA runtime is unmodified.
 * Its documented Init GIPA/GDPA callbacks scope this synchronization workaround
 * to NGX dispatch. No global Vulkan interception or validation filtering. */
#include "nv2a_temporal_ngx_abi.h"
#include <nvsdk_ngx_helpers_vk.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr const char *project_id="469ef561-5cdc-493e-80f0-d8ab0c37575f";
PFN_vkGetInstanceProcAddr native_gipa;
PFN_vkGetDeviceProcAddr native_gdpa;
PFN_vkCmdClearColorImage native_clear;
PFN_vkCmdPipelineBarrier2 native_barrier;
VkDevice device;
NVSDK_NGX_Parameter *parameters;
NVSDK_NGX_Handle *feature;
bool initialized,protect_clears;
uint32_t render_w,render_h,output_w,output_h;
uint64_t clear_calls,protected_calls,dispatches;

uint32_t checked(NVSDK_NGX_Result result,const char *stage) {
    if(NVSDK_NGX_FAILED(result)) std::fprintf(stderr,"[DLSS_NGX] %s error=0x%08X\n",stage,unsigned(result));
    return NVSDK_NGX_FAILED(result)?uint32_t(result):0;
}
void barrier(VkCommandBuffer cmd,VkPipelineStageFlags2 source,VkAccessFlags2 read,
             VkPipelineStageFlags2 destination,VkAccessFlags2 write) {
    VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    memory.srcStageMask=source;memory.srcAccessMask=read;
    memory.dstStageMask=destination;memory.dstAccessMask=write;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount=1;dependency.pMemoryBarriers=&memory;
    native_barrier(cmd,&dependency);
}
VKAPI_ATTR void VKAPI_CALL synchronized_clear(VkCommandBuffer cmd,VkImage image,VkImageLayout layout,
    const VkClearColorValue *value,uint32_t count,const VkImageSubresourceRange *ranges) {
    ++clear_calls;
    if(protect_clears) {
        barrier(cmd,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        ++protected_calls;
    }
    native_clear(cmd,image,layout,value,count,ranges);
    if(protect_clears) barrier(cmd,VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice d,const char *name) {
    if(!std::strcmp(name,"vkCmdClearColorImage"))return reinterpret_cast<PFN_vkVoidFunction>(synchronized_clear);
    if(!std::strcmp(name,"vkGetDeviceProcAddr"))return reinterpret_cast<PFN_vkVoidFunction>(device_proc);
    return native_gdpa(d,name);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance i,const char *name) {
    if(!std::strcmp(name,"vkGetDeviceProcAddr"))return reinterpret_cast<PFN_vkVoidFunction>(device_proc);
    if(!std::strcmp(name,"vkCmdClearColorImage"))return reinterpret_cast<PFN_vkVoidFunction>(synchronized_clear);
    return native_gipa(i,name);
}
NVSDK_NGX_Resource_VK resource(const nvk_image *image,bool write=false) {
    return NVSDK_NGX_Create_ImageView_Resource_VK(image->view,image->img,
        {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1},image->format,image->w,image->h,write);
}
}
extern "C" __declspec(dllexport) uint32_t amped_ngx_abi_version() { return NVK_TEMPORAL_NGX_ABI_VERSION; }
extern "C" __declspec(dllexport) uint32_t amped_ngx_extensions(VkInstance instance,VkPhysicalDevice physical,
    const wchar_t *runtime_directory,const wchar_t *data_directory,nvk_ngx_extensions *out) {
    if(!out||!runtime_directory)return 1;
    *out={};
    NVSDK_NGX_FeatureCommonInfo common{};common.PathListInfo={&runtime_directory,1};
    NVSDK_NGX_FeatureDiscoveryInfo discovery{};discovery.SDKVersion=NVSDK_NGX_Version_API;
    discovery.FeatureID=NVSDK_NGX_Feature_SuperSampling;
    discovery.Identifier.IdentifierType=NVSDK_NGX_Application_Identifier_Type_Project_Id;
    discovery.Identifier.v.ProjectDesc={project_id,NVSDK_NGX_ENGINE_TYPE_CUSTOM,"AMPEDUP-0.9-experimental"};
    discovery.FeatureInfo=&common;
    discovery.ApplicationDataPath=data_directory;
    std::fprintf(stderr,"[DLSS_NGX] querying %s extensions instance=%p physical=%p\n",physical?"device":"instance",instance,physical);
    uint32_t count=0;VkExtensionProperties *required=nullptr;
    auto result=physical?NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance,physical,&discovery,&count,&required)
        :NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&discovery,&count,&required);
    if(auto error=checked(result,"extensions"))return error;
    std::fprintf(stderr,"[DLSS_NGX] extension count=%u\n",count);
    if(count>32||(!required&&count))return 2;
    out->count=count;
    for(unsigned i=0;i<count;++i)std::memcpy(out->names[i],required[i].extensionName,VK_MAX_EXTENSION_NAME_SIZE);
    return 0;
}
extern "C" __declspec(dllexport) uint32_t amped_ngx_init(VkInstance instance,VkPhysicalDevice physical,VkDevice d,
    PFN_vkGetInstanceProcAddr gipa,PFN_vkGetDeviceProcAddr gdpa,const wchar_t *runtime_directory,
    const wchar_t *data_directory,uint32_t protect) {
    if(initialized||!gipa||!gdpa||!d||!runtime_directory||!data_directory)return 1;
    native_gipa=gipa;native_gdpa=gdpa;device=d;protect_clears=protect!=0;
    native_clear=reinterpret_cast<PFN_vkCmdClearColorImage>(gdpa(d,"vkCmdClearColorImage"));
    native_barrier=reinterpret_cast<PFN_vkCmdPipelineBarrier2>(gdpa(d,"vkCmdPipelineBarrier2"));
    if(!native_clear||!native_barrier)return 2;
    NVSDK_NGX_FeatureCommonInfo common{};common.PathListInfo={&runtime_directory,1};
    auto result=NVSDK_NGX_VULKAN_Init_with_ProjectID(project_id,NVSDK_NGX_ENGINE_TYPE_CUSTOM,
        "AMPEDUP-0.9-experimental",data_directory,instance,physical,d,instance_proc,device_proc,&common);
    if(auto error=checked(result,"init"))return error;
    initialized=true;
    result=NVSDK_NGX_VULKAN_GetCapabilityParameters(&parameters);
    if(auto error=checked(result,"capabilities"))return error;
    int available=0;parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available,&available);
    if(!available)return 3;
    std::fprintf(stderr,"[DLSS_NGX] device ready protect_clears=%u\n",protect);
    return 0;
}
static uint32_t prepare(VkCommandBuffer cmd,uint32_t rw,uint32_t rh,uint32_t ow,uint32_t oh) {
    if(!initialized||!parameters||!cmd||!rw||!rh||!ow||!oh)return 1;
    if(!feature) {
        /* Official SDK render-preset hints, independent of render resolution.
         * Keep SDK choice unchanged unless this isolated trial requests one.
         * Driver/user overrides can still take precedence over these hints. */
        const char *requested=std::getenv("AMPED_TEST_DLSS_RENDER_PRESET");
        unsigned preset=NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
        if(requested&&std::strcmp(requested,"default")) {
            if(!std::strcmp(requested,"K"))preset=NVSDK_NGX_DLSS_Hint_Render_Preset_K;
            else if(!std::strcmp(requested,"M"))preset=NVSDK_NGX_DLSS_Hint_Render_Preset_M;
            else { std::fprintf(stderr,"[DLSS_NGX] invalid render preset (expected default/K/M)\n");return 3; }
            parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,preset);
            parameters->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,preset);
        }
        std::fprintf(stderr,"[DLSS_NGX] requested_render_preset=%s (SDK hint, user override may take precedence)\n",
            requested?requested:"default");
        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth=rw;create.Feature.InHeight=rh;
        create.Feature.InTargetWidth=ow;create.Feature.InTargetHeight=oh;
        create.Feature.InPerfQualityValue=rw==ow?NVSDK_NGX_PerfQuality_Value_DLAA:NVSDK_NGX_PerfQuality_Value_MaxPerf;
        create.InFeatureCreateFlags=NVSDK_NGX_DLSS_Feature_Flags_MVLowRes|NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if(auto error=checked(NGX_VULKAN_CREATE_DLSS_EXT1(device,cmd,1,1,&feature,parameters,&create),"create"))return error;
        std::fprintf(stderr,"[DLSS_NGX] created mode=%s input=%ux%u output=%ux%u\n",
            create.Feature.InPerfQualityValue==NVSDK_NGX_PerfQuality_Value_DLAA?"DLAA":"Performance",
            rw,rh,ow,oh);
        render_w=rw;render_h=rh;output_w=ow;output_h=oh;
    }
    return render_w==rw&&render_h==rh&&output_w==ow&&output_h==oh?0:2;
}
/* Optional extension. The ordinary dispatch still works with a v1 host. */
extern "C" __declspec(dllexport) uint32_t amped_ngx_prepare_dlaa(VkCommandBuffer cmd,uint32_t w,uint32_t h) {
    return prepare(cmd,w,h,w,h);
}
extern "C" __declspec(dllexport) uint32_t amped_ngx_dispatch(const nvk_temporal_dispatch *p) {
    if(!p||!p->color||!p->output)return 1;
    if(auto error=prepare(p->cmd,p->color->w,p->color->h,p->output->w,p->output->h))return error;
    auto color=resource(p->color),depth=resource(p->depth),motion=resource(p->motion),output=resource(p->output,true);
    NVSDK_NGX_VK_DLSS_Eval_Params evaluate{};
    evaluate.Feature.pInColor=&color;evaluate.Feature.pInOutput=&output;
    evaluate.pInDepth=&depth;evaluate.pInMotionVectors=&motion;
    evaluate.InJitterOffsetX=p->jitter[0];evaluate.InJitterOffsetY=p->jitter[1];
    evaluate.InMVScaleX=evaluate.InMVScaleY=1;
    evaluate.InRenderSubrectDimensions={render_w,render_h};evaluate.InReset=p->reset;
    evaluate.InPreExposure=evaluate.InExposureScale=1;evaluate.InFrameTimeDeltaInMsec=p->frame_ms;
    auto result=NGX_VULKAN_EVALUATE_DLSS_EXT(p->cmd,feature,parameters,&evaluate);
    barrier(p->cmd,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT);
    if(dispatches++<4)std::fprintf(stderr,"[DLSS_NGX] dispatch frame=%llu result=0x%08X\n",p->frame,unsigned(result));
    return checked(result,"evaluate");
}
extern "C" __declspec(dllexport) uint32_t amped_ngx_shutdown() {
    if(feature){NVSDK_NGX_VULKAN_ReleaseFeature(feature);feature=nullptr;}
    if(parameters){NVSDK_NGX_VULKAN_DestroyParameters(parameters);parameters=nullptr;}
    if(initialized){NVSDK_NGX_VULKAN_Shutdown1(device);initialized=false;}
    std::fprintf(stderr,"[DLSS_NGX] shutdown dispatches=%llu clear_calls=%llu protected=%llu\n",dispatches,clear_calls,protected_calls);
    return 0;
}
