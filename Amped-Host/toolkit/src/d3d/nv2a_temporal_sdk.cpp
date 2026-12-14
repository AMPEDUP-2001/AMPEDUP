/* Isolated opt-in research integration. SDK binaries are loaded explicitly from
 * a caller-selected directory, never downloaded or enabled by the game. */
#include "nv2a_temporal_sdk.h"
#include "nv2a_temporal_fsr3_abi.h"
#include "nv2a_temporal_ngx_abi.h"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <sl.h>
#include <sl_dlss.h>
#include <sl_helpers_vk.h>
#include <ffx_api.h>
#include <vk/ffx_api_vk.h>
#include <ffx_upscale.h>

namespace {
enum Provider { Off, Fsr, Dlss };
Provider provider;
bool checked, live, sl_initialized;
HMODULE library;
wchar_t directory[1024];
sl::FeatureRequirements requirements;
const nvk_core *device;
PFun_slShutdown *sl_shutdown;
PFun_slGetFeatureFunction *sl_function;
PFun_slGetNewFrameToken *sl_frame;
PFun_slSetConstants *sl_constants;
PFun_slEvaluateFeature *sl_evaluate;
PFun_slDLSSSetOptions *sl_options;
ffxContext fsr_context;
ffxCreateBackendVKDesc fsr_backend;
ffxCreateContextDescUpscale fsr_create_desc;
PfnFfxCreateContext fsr_create;
PfnFfxDestroyContext fsr_destroy;
PfnFfxDispatch fsr_dispatch;
PfnFfxQuery fsr_query;
uint32_t render_w, render_h, output_w, output_h;
uint64_t dispatches;
void (*producer_cleanup)(int idle);
int (*gameplay_query)(uint32_t frame, uint64_t *epoch);
bool fsr_open, fsr_open_created;
nvk_fsr3_create_fn fsr_open_create;
nvk_fsr3_dispatch_fn fsr_open_dispatch;
nvk_fsr3_destroy_fn fsr_open_destroy;
nvk_image fsr_shared[3];
bool ngx_direct,ngx_initialized;
VkInstance instance_handle;
wchar_t ngx_directory[1024],ngx_data_directory[1024];
nvk_ngx_extensions_fn ngx_extensions;
nvk_ngx_init_fn ngx_init;
nvk_ngx_dispatch_fn ngx_dispatch;
nvk_ngx_shutdown_fn ngx_shutdown;
nvk_ngx_extensions ngx_instance_extensions,ngx_device_extensions;
VkInstance trace_instance;
VkDebugUtilsMessengerEXT trace_messenger;
VKAPI_ATTR VkBool32 VKAPI_CALL trace_sync(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *data, void *) {
    static unsigned reports;
    if (!(severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        || !data || !data->pMessageIdName || !std::strstr(data->pMessageIdName,"SYNC-HAZARD") || reports++ >= 4) return VK_FALSE;
    (std::fprintf)(stderr,"[TEMPORAL_SYNC_STACK] %s: %s\n",data->pMessageIdName,data->pMessage);
    void *frames[48];USHORT count=CaptureStackBackTrace(0,48,frames,nullptr);
    for (unsigned i=0;i<count;++i) {
        HMODULE module=nullptr;char path[MAX_PATH]={0};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCSTR>(frames[i]),&module)) {
            GetModuleFileNameA(module,path,MAX_PATH);
            const char *base=std::strrchr(path,'\\');base=base?base+1:path;
            (std::fprintf)(stderr,"[TEMPORAL_SYNC_STACK] #%u %s+0x%llX\n",i,base,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i])-reinterpret_cast<uintptr_t>(module)));
        }
    }
    return VK_FALSE; // Observe only. Never suppress validation or alter commands.
}
void sdk_exit() {
    // The Windows host retains its device until process exit. Explicitly close
    // vendor contexts BEFORE Windows detaches the validation/driver DLLs. Bounded
    // diagnostic sequences have completed and the normal quit parks the guest.
    if (!library || !device || !device->dev) return;
    nvk_queue_lock();
    VkResult result = vkDeviceWaitIdle(device->dev);
    nvk_temporal_sdk_shutdown(result == VK_SUCCESS);
    nvk_queue_unlock();
}
void fsr_message(uint32_t type, const wchar_t *message) {
    (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR message type=%u: %ls\n", type, message ? message : L"(empty)");
}

template<class T> T symbol(const char *name) {
    return reinterpret_cast<T>(GetProcAddress(library, name));
}
void disable(const char *why) {
    (std::fprintf)(stderr, "[TEMPORAL_SDK] disabled: %s; native rendering retained\n", why);
    provider = Off; live = false;
}
bool has(const VkExtensionProperties *available, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i)
        if (!std::strcmp(available[i].extensionName, name)) return true;
    return false;
}
bool add(const char *name, const VkExtensionProperties *available, uint32_t count,
         const char **names, uint32_t *used, uint32_t capacity) {
    for (uint32_t i = 0; i < *used; ++i) if (!std::strcmp(names[i], name)) return true;
    if (*used >= capacity || !has(available, count, name)) return false;
    names[(*used)++] = name;
    return true;
}
bool load(const char *variable, const wchar_t *filename) {
    const char *path = std::getenv(variable);
    if (!path || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, directory, 1024)) return false;
    // Relative DLL paths could accidentally select untrusted working-directory files.
    if (!((directory[0] && directory[1] == L':' && (directory[2] == L'\\' || directory[2] == L'/'))
          || (directory[0] == L'\\' && directory[1] == L'\\'))) return false;
    wchar_t file[1200];
    if (std::swprintf(file, 1200, L"%ls/%ls", directory, filename) < 0) return false;
    library = LoadLibraryExW(file, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    return library != nullptr;
}
void boot() {
    if (checked) return;
    checked = true;
    const char *mode = std::getenv("AMPED_TEST_UPSCALER");
    if (!mode) return;
    if (!std::strcmp(mode, "fsr")) {
        if (std::getenv("AMPED_TEST_FSR_OPEN_DIRECTORY")) {
            if (!load("AMPED_TEST_FSR_OPEN_DIRECTORY", L"ampedup_fsr3_vk.dll")) { disable("open FSR3 adapter unavailable"); return; }
            fsr_open_create = symbol<nvk_fsr3_create_fn>("amped_fsr3_create");
            fsr_open_dispatch = symbol<nvk_fsr3_dispatch_fn>("amped_fsr3_dispatch");
            fsr_open_destroy = symbol<nvk_fsr3_destroy_fn>("amped_fsr3_destroy");
            if (!fsr_open_create || !fsr_open_dispatch || !fsr_open_destroy) { disable("open FSR3 API unavailable"); return; }
            fsr_open = true; provider = Fsr; return;
        }
        if (!load("AMPED_TEST_FSR_DIRECTORY", L"amd_fidelityfx_loader_vk.dll")) { disable("FSR loader unavailable"); return; }
        fsr_create = symbol<PfnFfxCreateContext>("ffxCreateContext");
        fsr_destroy = symbol<PfnFfxDestroyContext>("ffxDestroyContext");
        fsr_dispatch = symbol<PfnFfxDispatch>("ffxDispatch");
        fsr_query = symbol<PfnFfxQuery>("ffxQuery");
        if (!fsr_create || !fsr_destroy || !fsr_dispatch) { disable("FSR API unavailable"); return; }
        provider = Fsr;
    } else if (!std::strcmp(mode, "dlss")) {
        if(std::getenv("AMPED_TEST_DLSS_NGX_DIRECTORY")) {
            if(!load("AMPED_TEST_DLSS_NGX_DIRECTORY",L"ampedup_ngx_vk.dll")) {disable("NGX adapter unavailable");return;}
            auto abi=symbol<uint32_t(*)(void)>("amped_ngx_abi_version");
            if(!abi||abi()!=NVK_TEMPORAL_NGX_ABI_VERSION) {disable("NGX adapter ABI mismatch");return;}
            ngx_extensions=symbol<nvk_ngx_extensions_fn>("amped_ngx_extensions");
            ngx_init=symbol<nvk_ngx_init_fn>("amped_ngx_init");
            ngx_dispatch=symbol<nvk_ngx_dispatch_fn>("amped_ngx_dispatch");
            ngx_shutdown=symbol<nvk_ngx_shutdown_fn>("amped_ngx_shutdown");
            const char *runtime=std::getenv("AMPED_TEST_DLSS_DIRECTORY"),*data=std::getenv("AMPED_TEST_NGX_DATA_DIRECTORY");
            if(!ngx_extensions||!ngx_init||!ngx_dispatch||!ngx_shutdown||!runtime||!data
                ||!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,runtime,-1,ngx_directory,1024)
                ||!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,data,-1,ngx_data_directory,1024)
                ||(!CreateDirectoryW(ngx_data_directory,nullptr)&&GetLastError()!=ERROR_ALREADY_EXISTS)) {
                disable("NGX adapter configuration invalid");return;
            }
            provider=Dlss;ngx_direct=true;return;
        }
        if (!load("AMPED_TEST_DLSS_DIRECTORY", L"sl.interposer.dll")) { disable("Streamline loader unavailable"); return; }
        auto init = symbol<PFun_slInit *>("slInit");
        auto get_requirements = symbol<PFun_slGetFeatureRequirements *>("slGetFeatureRequirements");
        sl_shutdown = symbol<PFun_slShutdown *>("slShutdown");
        sl_function = symbol<PFun_slGetFeatureFunction *>("slGetFeatureFunction");
        sl_frame = symbol<PFun_slGetNewFrameToken *>("slGetNewFrameToken");
        sl_constants = symbol<PFun_slSetConstants *>("slSetConstants");
        sl_evaluate = symbol<PFun_slEvaluateFeature *>("slEvaluateFeature");
        if (!init || !get_requirements || !sl_shutdown || !sl_function || !sl_frame || !sl_constants || !sl_evaluate) {
            disable("Streamline API unavailable"); return;
        }
        static const sl::Feature feature = sl::kFeatureDLSS;
        static const wchar_t *paths[] = {directory};
        sl::Preferences p{};
        p.pathsToPlugins = paths; p.numPathsToPlugins = 1;
        p.featuresToLoad = &feature; p.numFeaturesToLoad = 1;
        p.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        p.engine = sl::EngineType::eCustom;
        p.engineVersion = "AMPEDUP-0.9-experimental";
        p.projectId = "469ef561-5cdc-493e-80f0-d8ab0c37575f";
        p.renderAPI = sl::RenderAPI::eVulkan;
        auto result = init(p, sl::kSDKVersion);
        (std::fprintf)(stderr, "[TEMPORAL_SDK] slInit=%u\n", unsigned(result));
        if (result != sl::Result::eOk) { disable("Streamline init failed"); return; }
        sl_initialized = true;
        if (get_requirements(feature, requirements) != sl::Result::eOk
            || requirements.vkNumInstanceExtensions > 32 || requirements.vkNumDeviceExtensions > 32
            || requirements.vkNumFeatures12 > 32 || requirements.vkNumFeatures13 != 0
            || requirements.vkNumGraphicsQueuesRequired || requirements.vkNumComputeQueuesRequired) {
            disable("unsupported Streamline requirements"); return;
        }
        provider = Dlss;
    }
}
FfxApiResource fsr_resource(const nvk_image *image, uint32_t state) {
    if (!image) return {};
    VkImageCreateInfo ci{};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = image->format;
    ci.extent = {image->w, image->h, 1}; ci.mipLevels = image->levels; ci.arrayLayers = 1;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    return ffxApiGetResourceVK(reinterpret_cast<void *>(image->img), ffxApiGetImageResourceDescriptionVK(image->img, ci, 0), state);
}
sl::Resource sl_resource(const nvk_image *image, VkImageUsageFlags usage) {
    sl::Resource r(sl::ResourceType::eTex2d, reinterpret_cast<void *>(image->img),
                   reinterpret_cast<void *>(image->mem), reinterpret_cast<void *>(image->view), uint32_t(image->layout));
    r.width = image->w; r.height = image->h; r.nativeFormat = uint32_t(image->format);
    r.mipLevels = image->levels; r.arrayLayers = 1;
    r.flags = 0;
    r.usage = usage;
    return r;
}
}

extern "C" int nvk_temporal_sdk_requested(void) { boot(); return provider != Off; }
extern "C" int nvk_temporal_sdk_fsr_active(void) { return live && provider == Fsr; }
extern "C" int nvk_temporal_sdk_ready(void) { return live; }
extern "C" void nvk_temporal_sdk_prepare_dlaa(VkCommandBuffer cmd,uint32_t w,uint32_t h) {
    if (!live || !ngx_direct || !cmd || !w || !h) return;
    const char *native=std::getenv("AMPED_TEST_TEMPORAL_NATIVE_AA");
    const char *early=std::getenv("AMPED_TEST_ALPINE_PRIME");
    if(!native || std::strcmp(native,"1") || !early || std::strcmp(early,"1")) return;
    auto prepare=symbol<uint32_t(*)(VkCommandBuffer,uint32_t,uint32_t)>("amped_ngx_prepare_dlaa");
    if(!prepare) return;
    auto result=prepare(cmd,w,h);
    (std::fprintf)(stderr,"[DLAA_PREPARE] result=%u size=%ux%u\n",result,w,h);
}
extern "C" void nvk_temporal_sdk_disable(const char *reason) { disable(reason ? reason : "producer unavailable"); }
extern "C" void nvk_temporal_sdk_set_gameplay_query(int (*query)(uint32_t, uint64_t *)) { gameplay_query = query; }
extern "C" int nvk_temporal_sdk_gameplay(uint32_t frame, uint64_t *epoch) {
    if (!gameplay_query) { if (epoch) *epoch = 0; return 0; }
    return gameplay_query(frame, epoch);
}
extern "C" void nvk_temporal_sdk_set_cleanup(void (*cleanup)(int)) { producer_cleanup = cleanup; }
extern "C" void nvk_temporal_sdk_instance(const VkExtensionProperties *available, uint32_t count,
                                           const char **names, uint32_t *used, uint32_t capacity) {
    boot();
    if (provider != Dlss) return;
    if (std::getenv("AMPED_TEST_TEMPORAL_SYNC_STACK"))
        add(VK_EXT_DEBUG_UTILS_EXTENSION_NAME,available,count,names,used,capacity);
    if(ngx_direct) {
        auto &ext=ngx_instance_extensions;
        if(ngx_extensions(VK_NULL_HANDLE,VK_NULL_HANDLE,ngx_directory,ngx_data_directory,&ext)) {disable("NGX instance requirements unavailable");return;}
        for(unsigned i=0;i<ext.count;++i)
            if(!add(ext.names[i],available,count,names,used,capacity)) {disable("NGX instance extension absent");return;}
        return;
    }
    const uint32_t start = *used;
    for (uint32_t i = 0; i < requirements.vkNumInstanceExtensions; ++i)
        if (!add(requirements.vkInstanceExtensions[i], available, count, names, used, capacity)) {
            *used = start; disable("missing DLSS instance extension"); return;
        }
}
extern "C" void nvk_temporal_sdk_instance_ready(VkInstance instance) {
    instance_handle=instance;
    if (provider!=Dlss || !std::getenv("AMPED_TEST_TEMPORAL_SYNC_STACK")) return;
    auto create=reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance,"vkCreateDebugUtilsMessengerEXT"));
    if (!create) return;
    VkDebugUtilsMessengerCreateInfoEXT info{};info.sType=VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    info.messageSeverity=VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType=VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;info.pfnUserCallback=trace_sync;
    if (create(instance,&info,nullptr,&trace_messenger)==VK_SUCCESS) trace_instance=instance;
}
extern "C" void nvk_temporal_sdk_features(VkPhysicalDevice physical, const VkExtensionProperties *available, uint32_t count,
    const VkPhysicalDeviceFeatures2 *have, const VkPhysicalDeviceVulkan12Features *have12,
    const VkPhysicalDeviceVulkan13Features *have13,
    VkPhysicalDeviceFeatures2 *features, VkPhysicalDeviceVulkan12Features *features12, VkPhysicalDeviceVulkan13Features *features13,
    const char **names, uint32_t *used, uint32_t capacity) {
    if (provider == Off) return;
    if (provider == Dlss) {
        if (!have13->privateData) { disable("DLSS Vulkan privateData unavailable"); return; }
        features13->privateData = VK_TRUE;
        const uint32_t start = *used;
        if(ngx_direct) {
            auto &ext=ngx_device_extensions;
            if(ngx_extensions(instance_handle,physical,ngx_directory,ngx_data_directory,&ext)) {disable("NGX device requirements unavailable");return;}
            for(unsigned i=0;i<ext.count;++i) {
                if(!std::strcmp(ext.names[i],VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME))continue;
                if(!add(ext.names[i],available,count,names,used,capacity)) {*used=start;disable("NGX device extension absent");return;}
            }
        }
        for (uint32_t i = 0; i < requirements.vkNumDeviceExtensions; ++i) {
            const char *name = requirements.vkDeviceExtensions[i];
            // Same alternative resolution as Streamline's Vulkan wrapper.
            // KHR/core bufferDeviceAddress and EXT must not coexist (VUID 03328).
            if (!std::strcmp(name, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) continue;
            if (!add(name, available, count, names, used, capacity)) {
                *used = start; disable("missing DLSS device extension"); return;
            }
        }
        for (uint32_t i = 0; i < requirements.vkNumFeatures12; ++i) {
            const char *name = requirements.vkFeatures12[i];
            if (!std::strcmp(name, "timelineSemaphore") && have12->timelineSemaphore) continue;
            if (!std::strcmp(name, "descriptorIndexing") && have12->descriptorIndexing) continue;
            if (!std::strcmp(name, "bufferDeviceAddress") && have12->bufferDeviceAddress) continue;
            *used = start; disable("missing or unknown DLSS feature"); return;
        }
        features12->descriptorIndexing = have12->descriptorIndexing;
        features12->bufferDeviceAddress = have12->bufferDeviceAddress;
    }
    features->features.shaderStorageImageExtendedFormats = have->features.shaderStorageImageExtendedFormats;
    features->features.shaderStorageImageReadWithoutFormat = have->features.shaderStorageImageReadWithoutFormat;
    features->features.shaderStorageImageWriteWithoutFormat = have->features.shaderStorageImageWriteWithoutFormat;
    features->features.shaderInt16 = have->features.shaderInt16;
    // The FSR runtime selects available permutations. No unsupported feature is requested.
    features12->shaderFloat16 = have12->shaderFloat16;
    if (provider == Fsr && !fsr_open && has(available, count, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
        VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR supported{};
        supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
        VkPhysicalDeviceFeatures2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; query.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(physical, &query);
        if (supported.computeDerivativeGroupLinear && add(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME,
                                                         available, count, names, used, capacity)) {
            static VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR enabled{};
            enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
            enabled.computeDerivativeGroupLinear = VK_TRUE;
            enabled.pNext = features->pNext; features->pNext = &enabled;
        }
    }
}
extern "C" int nvk_temporal_sdk_device(const nvk_core *core) {
    device = core;
    if (provider == Off) return 0;
    std::atexit(sdk_exit);
    if(ngx_direct) {
        const char *protection=std::getenv("AMPED_TEST_NGX_CLEAR_BARRIERS");
        uint32_t result=ngx_init(core->inst,core->phys,core->dev,vkGetInstanceProcAddr,vkGetDeviceProcAddr,
            ngx_directory,ngx_data_directory,protection&&!std::strcmp(protection,"0")?0u:1u);
        // Shutdown also owns partially initialized capability/context state.
        ngx_initialized=true;
        if(result) {ngx_shutdown();ngx_initialized=false;disable("NGX Vulkan initialization failed");return 0;}
    } else if (provider == Dlss) {
        auto set = symbol<PFun_slSetVulkanInfo *>("slSetVulkanInfo");
        auto supported = symbol<PFun_slIsFeatureSupported *>("slIsFeatureSupported");
        sl::VulkanInfo info{};
        info.instance = core->inst; info.device = core->dev; info.physicalDevice = core->phys;
        info.graphicsQueueFamily = info.computeQueueFamily = core->qfam;
        if (!set || !supported) { disable("Streamline Vulkan entry points absent"); return 0; }
        auto result = set(info);
        (std::fprintf)(stderr, "[TEMPORAL_SDK] slSetVulkanInfo=%u\n", unsigned(result));
        sl::AdapterInfo adapter{}; adapter.vkPhysicalDevice = core->phys;
        if (result != sl::Result::eOk || supported(sl::kFeatureDLSS, adapter) != sl::Result::eOk
            || sl_function(sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void *&>(sl_options)) != sl::Result::eOk) {
            disable("DLSS unavailable on selected device"); return 0;
        }
    }
    live = true;
    (std::fprintf)(stderr, "[TEMPORAL_SDK] %s device ready: %s; no dispatch yet\n", provider == Fsr ? "FSR" : "DLSS", core->name);
    return 1;
}
extern "C" void nvk_temporal_sdk_shutdown(int idle) {
    if (!idle) return; // Do not free resources that may be in flight.
    if (producer_cleanup) {
        auto cleanup = producer_cleanup; producer_cleanup = nullptr;
        cleanup(1);
    }
    if (fsr_open_created) {
        (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR open destroy=%u\n", fsr_open_destroy());
        fsr_open_created = false;
    }
    for (auto &image : fsr_shared) nvk_image_free(&image);
    if (fsr_context) (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR destroy=%u\n", fsr_destroy(&fsr_context, nullptr));
    if (sl_initialized) {
        (std::fprintf)(stderr, "[TEMPORAL_SDK] slShutdown=%u\n", unsigned(sl_shutdown()));
        sl_initialized = false;
    }
    if(ngx_initialized) {ngx_shutdown();ngx_initialized=false;}
    if (trace_messenger && trace_instance) {
        auto destroy=reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(trace_instance,"vkDestroyDebugUtilsMessengerEXT"));
        if (destroy) destroy(trace_instance,trace_messenger,nullptr);
        trace_messenger=VK_NULL_HANDLE;trace_instance=VK_NULL_HANDLE;
    }
    if (library) { FreeLibrary(library); library = nullptr; }
    live = false; provider = Off;
}
extern "C" int nvk_temporal_sdk_dispatch(const nvk_temporal_dispatch *p) {
    if (!live || !p || !p->cmd || !p->color || !p->depth || !p->motion || !p->output) return 0;
    if(ngx_direct)return ngx_dispatch(p)==0;
    if (provider == Fsr && fsr_open) {
        if (fsr_open_created && (render_w != p->color->w || render_h != p->color->h
                                || output_w != p->output->w || output_h != p->output->h)) return 0;
        if (!fsr_open_created) {
            nvk_fsr3_shared_desc shared{};
            uint32_t result = fsr_open_create(device->dev, device->phys, vkGetDeviceProcAddr,
                p->color->w, p->color->h, p->output->w, p->output->h, &shared);
            (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR open 3.1.4 create=%u input=%ux%u output=%ux%u\n",
                          result, p->color->w, p->color->h, p->output->w, p->output->h);
            bool success = result == 0;
            for (unsigned i = 0; success && i < 3; ++i)
                success = nvk_image_new(&fsr_shared[i], shared.format[i], shared.width[i], shared.height[i], 1,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT) != 0;
            if (!success) {
                fsr_open_destroy();
                for (auto &image : fsr_shared) nvk_image_free(&image);
                live = false; return 0;
            }
            fsr_open_created = true;
            render_w = p->color->w; render_h = p->color->h; output_w = p->output->w; output_h = p->output->h;
        }
        for (auto &image : fsr_shared) nvk_image_to(p->cmd, &image, VK_IMAGE_LAYOUT_GENERAL);
        uint32_t result = fsr_open_dispatch(p, fsr_shared);
        if (dispatches++ < 4 || result)
            (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR open dispatch frame=%llu result=%u\n", (unsigned long long)p->frame, result);
        return result == 0;
    }
    if (provider == Fsr) {
        if (fsr_context && (render_w != p->color->w || render_h != p->color->h
                           || output_w != p->output->w || output_h != p->output->h)) {
            // Resizing needs an explicit idle/recreate path, never destroy in flight.
            (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR extent changed; dispatch rejected\n"); return 0;
        }
        if (!fsr_context) {
            auto &backend = fsr_backend;
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
            backend.deviceContext = {device->dev, device->phys, vkGetDeviceProcAddr};
            auto &create = fsr_create_desc;
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
            create.header.pNext = &backend.header;
            create.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
            create.fpMessage = fsr_message;
            create.maxRenderSize = {p->color->w, p->color->h};
            create.maxUpscaleSize = {p->output->w, p->output->h};
            auto result = fsr_create(&fsr_context, &create.header, nullptr);
            (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR create=%u input=%ux%u output=%ux%u\n", result,
                         p->color->w, p->color->h, p->output->w, p->output->h);
            if (result != FFX_API_RETURN_OK) { fsr_context = nullptr; live = false; return 0; }
            if (fsr_query) {
                ffxQueryGetProviderVersion version{};
                version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
                if (fsr_query(&fsr_context, &version.header) == FFX_API_RETURN_OK)
                    (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR provider: %s\n", version.versionName ? version.versionName : "unknown");
            }
            render_w = p->color->w; render_h = p->color->h; output_w = p->output->w; output_h = p->output->h;
        }
        ffxDispatchDescUpscale d{};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        d.commandList = p->cmd;
        d.color = fsr_resource(p->color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.depth = fsr_resource(p->depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.motionVectors = fsr_resource(p->motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.reactive = fsr_resource(p->reactive, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.output = fsr_resource(p->output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        d.jitterOffset = {p->jitter[0], p->jitter[1]}; d.motionVectorScale = {1, 1};
        d.renderSize = {p->color->w, p->color->h}; d.upscaleSize = {p->output->w, p->output->h};
        d.frameTimeDelta = p->frame_ms; d.preExposure = 1; d.reset = p->reset;
        d.cameraNear = p->camera_near; d.cameraFar = p->camera_far; d.cameraFovAngleVertical = p->camera_fov;
        d.viewSpaceToMetersFactor = 1;
        auto result = fsr_dispatch(&fsr_context, &d.header);
        if (dispatches++ < 4 || result != FFX_API_RETURN_OK)
            (std::fprintf)(stderr, "[TEMPORAL_SDK] FSR dispatch frame=%llu result=%u\n", (unsigned long long)p->frame, result);
        return result == FFX_API_RETURN_OK;
    }
    sl::DLSSOptions options{};
    options.mode = (p->color->w == p->output->w && p->color->h == p->output->h) ? sl::DLSSMode::eDLAA : sl::DLSSMode::eMaxPerformance;
    options.outputWidth = p->output->w; options.outputHeight = p->output->h;
    options.colorBuffersHDR = sl::Boolean::eFalse; options.useAutoExposure = sl::Boolean::eTrue;
    auto result = sl_options(sl::ViewportHandle(0), options);
    sl::FrameToken *token = nullptr;
    uint32_t frame = uint32_t(p->frame);
    if (result == sl::Result::eOk) result = sl_frame(token, &frame);
    if (result != sl::Result::eOk || !token) return 0;
    sl::Constants c{};
    // Flat column-major column-vector matrices are their transposed row-vector
    // counterparts. Copying these values therefore performs the semantic transpose.
    std::memcpy(&c.cameraViewToClip, p->projection, sizeof p->projection);
    std::memcpy(&c.clipToCameraView, p->inverse_projection, sizeof p->inverse_projection);
    std::memcpy(&c.clipToPrevClip, p->clip_to_previous, sizeof p->clip_to_previous);
    std::memcpy(&c.prevClipToClip, p->previous_to_clip, sizeof p->previous_to_clip);
    std::memset(&c.clipToLensClip, 0, sizeof c.clipToLensClip);
    reinterpret_cast<float *>(&c.clipToLensClip)[0] = 1;
    reinterpret_cast<float *>(&c.clipToLensClip)[5] = 1;
    reinterpret_cast<float *>(&c.clipToLensClip)[10] = 1;
    reinterpret_cast<float *>(&c.clipToLensClip)[15] = 1;
    c.jitterOffset = {p->jitter[0], p->jitter[1]};
    c.mvecScale = {1.f/p->color->w, 1.f/p->color->h};
    c.cameraPinholeOffset = {0, 0};
    c.cameraPos = {p->camera_position[0],p->camera_position[1],p->camera_position[2]};
    c.cameraUp = {p->camera_up[0],p->camera_up[1],p->camera_up[2]};
    c.cameraRight = {p->camera_right[0],p->camera_right[1],p->camera_right[2]};
    c.cameraFwd = {p->camera_forward[0],p->camera_forward[1],p->camera_forward[2]};
    c.cameraNear = p->camera_near; c.cameraFar = p->camera_far;
    c.cameraFOV = p->camera_fov; c.cameraAspectRatio = p->camera_aspect;
    c.depthInverted = sl::Boolean::eFalse; c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse; c.reset = p->reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse; c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    result = sl_constants(c, *token, sl::ViewportHandle(0));
    auto color = sl_resource(p->color,p->color_usage), depth = sl_resource(p->depth,p->depth_usage);
    auto motion = sl_resource(p->motion,p->motion_usage), output = sl_resource(p->output,p->output_usage);
    sl::ResourceTag tags[] = {
        {&color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate},
        {&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate},
        {&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate},
        {&output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate}};
    sl::ViewportHandle viewport(0);
    const sl::BaseStructure *inputs[] = {&viewport, &tags[0], &tags[1], &tags[2], &tags[3]};
    if (result == sl::Result::eOk) result = sl_evaluate(sl::kFeatureDLSS, *token, inputs, 5, reinterpret_cast<sl::CommandBuffer *>(p->cmd));
    if (result == sl::Result::eOk) {
        // DLSS also records clears of private scratch buffers. Per-image output
        // transitions do not order those writes against the next frame's
        // vkCmdFillBuffer. Publish the entire SDK batch without a host/GPU wait.
        VkMemoryBarrier2 memory{};memory.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        memory.srcStageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.srcAccessMask=VK_ACCESS_2_MEMORY_WRITE_BIT;
        memory.dstStageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memory.dstAccessMask=VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dependency{};dependency.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount=1;dependency.pMemoryBarriers=&memory;
        vkCmdPipelineBarrier2(p->cmd,&dependency);
    }
    if (dispatches++ < 4 || result != sl::Result::eOk)
        (std::fprintf)(stderr, "[TEMPORAL_SDK] DLSS dispatch frame=%llu result=%u\n", (unsigned long long)p->frame, unsigned(result));
    return result == sl::Result::eOk;
}
