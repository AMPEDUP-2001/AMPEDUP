/* FSR 3.1.4 adapter. Build against the pinned MIT-licensed external SDK, with
 * its GLSL luma-history format corrected to match its actual RGBA16 allocation.
 * This DLL owns context/scratch memory; the host owns all external Vulkan images. */
#include "nv2a_temporal_fsr3_abi.h"
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
FfxFsr3UpscalerContext context;
FfxFsr3UpscalerContextDescription description;
VkDeviceContext device_context;
void *scratch;
bool created;
PFN_vkGetDeviceProcAddr native_get_proc;
PFN_vkVoidFunction VKAPI_PTR device_proc(VkDevice device, const char *name)
{
    auto result = native_get_proc(device, name);
    // The old backend requests a KHR spelling even on a Vulkan 1.3 device.
    // Its promoted core alias is legal without enabling the older extension.
    if (!result && !std::strcmp(name, "vkGetBufferMemoryRequirements2KHR"))
        result = native_get_proc(device, "vkGetBufferMemoryRequirements2");
    return result;
}
void message(FfxMsgType type, const wchar_t *text) {
    std::fprintf(stderr, "[FSR3_OPEN] type=%u: %ls\n", unsigned(type), text ? text : L"(empty)");
}
FfxResource resource(const nvk_image *image, const wchar_t *name, FfxResourceStates state) {
    if (!image || !image->img) return {};
    VkImageCreateInfo ci{};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = image->format;
    ci.extent = {image->w, image->h, 1}; ci.mipLevels = image->levels; ci.arrayLayers = 1;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (state == FFX_RESOURCE_STATE_UNORDERED_ACCESS ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    return ffxGetResourceVK(reinterpret_cast<void *>(image->img), ffxGetImageResourceDescriptionVK(image->img, ci), name, state);
}
}
extern "C" __declspec(dllexport) uint32_t amped_fsr3_create(VkDevice device, VkPhysicalDevice physical,
    PFN_vkGetDeviceProcAddr get_proc, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, nvk_fsr3_shared_desc *shared)
{
    if (created || scratch || !device || !physical || !get_proc || !rw || !rh || !ow || !oh || !shared) return 1;
    std::memset(&context, 0, sizeof context); description = {};
    native_get_proc = get_proc;
    device_context = {device, physical, device_proc};
    std::fprintf(stderr, "[FSR3_OPEN] querying scratch size\n");
    size_t size = ffxGetScratchMemorySizeVK(physical, 1);
    std::fprintf(stderr, "[FSR3_OPEN] scratch=%zu interface=%zu description=%zu\n", size, sizeof(FfxInterface), sizeof description);
    scratch = std::calloc(1, size);
    if (!scratch) return 2;
    auto result = ffxGetInterfaceVK(&description.backendInterface, ffxGetDeviceVK(&device_context), scratch, size, 1);
    std::fprintf(stderr, "[FSR3_OPEN] interface=%u\n", unsigned(result));
    if (result != FFX_OK) { std::free(scratch); scratch = nullptr; return uint32_t(result); }
    description.flags = FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE | FFX_FSR3UPSCALER_ENABLE_DEBUG_CHECKING;
    description.maxRenderSize = {rw, rh}; description.maxUpscaleSize = {ow, oh}; description.fpMessage = message;
    result = ffxFsr3UpscalerContextCreate(&context, &description);
    std::fprintf(stderr, "[FSR3_OPEN] context=%u\n", unsigned(result));
    if (result != FFX_OK) { std::free(scratch); scratch = nullptr; return uint32_t(result); }
    created = true;
    FfxFsr3UpscalerSharedResourceDescriptions required{};
    result = ffxFsr3UpscalerGetSharedResourceDescriptions(&context, &required);
    if (result != FFX_OK) return uint32_t(result);
    const FfxResourceDescription rows[] = {required.dilatedDepth.resourceDescription,
        required.dilatedMotionVectors.resourceDescription, required.reconstructedPrevNearestDepth.resourceDescription};
    const FfxSurfaceFormat expected[] = {FFX_SURFACE_FORMAT_R32_FLOAT, FFX_SURFACE_FORMAT_R16G16_FLOAT, FFX_SURFACE_FORMAT_R32_UINT};
    const VkFormat formats[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_UINT};
    for (unsigned i = 0; i < 3; ++i) {
        if (rows[i].format != expected[i] || rows[i].type != FFX_RESOURCE_TYPE_TEXTURE2D) return 3;
        shared->format[i] = formats[i]; shared->width[i] = rows[i].width; shared->height[i] = rows[i].height;
    }
    return 0;
}
extern "C" __declspec(dllexport) uint32_t amped_fsr3_dispatch(const nvk_temporal_dispatch *p, const nvk_image *shared)
{
    if (!created || !p || !shared) return 1;
    FfxFsr3UpscalerDispatchDescription d{};
    d.commandList = ffxGetCommandListVK(p->cmd);
    d.color = resource(p->color, L"Scene color", FFX_RESOURCE_STATE_COMPUTE_READ);
    d.depth = resource(p->depth, L"Scene depth", FFX_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = resource(p->motion, L"Scene motion", FFX_RESOURCE_STATE_COMPUTE_READ);
    d.reactive = resource(p->reactive, L"Reactive", FFX_RESOURCE_STATE_COMPUTE_READ);
    d.output = resource(p->output, L"Reconstructed world", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    d.dilatedDepth = resource(&shared[0], L"Dilated depth", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    d.dilatedMotionVectors = resource(&shared[1], L"Dilated motion", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    d.reconstructedPrevNearestDepth = resource(&shared[2], L"Previous depth", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    d.jitterOffset = {p->jitter[0], p->jitter[1]}; d.motionVectorScale = {1, 1};
    d.renderSize = {p->color->w, p->color->h}; d.upscaleSize = {p->output->w, p->output->h};
    d.frameTimeDelta = p->frame_ms; d.preExposure = 1; d.reset = p->reset != 0;
    d.cameraNear = p->camera_near; d.cameraFar = p->camera_far; d.cameraFovAngleVertical = p->camera_fov;
    d.viewSpaceToMetersFactor = 1;
    return uint32_t(ffxFsr3UpscalerContextDispatch(&context, &d));
}
extern "C" __declspec(dllexport) uint32_t amped_fsr3_destroy()
{
    auto result = created ? ffxFsr3UpscalerContextDestroy(&context) : FFX_OK;
    created = false; std::free(scratch); scratch = nullptr;
    return uint32_t(result);
}
