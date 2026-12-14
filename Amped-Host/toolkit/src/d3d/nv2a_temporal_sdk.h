/* Optional experimental vendor bridge. No SDK types cross the C boundary. */
#ifndef NV2A_TEMPORAL_SDK_H
#define NV2A_TEMPORAL_SDK_H
#include "nv2a_vk_core.h"
#ifdef __cplusplus
extern "C" {
#endif
int nvk_temporal_sdk_requested(void);
void nvk_temporal_sdk_instance(const VkExtensionProperties *, uint32_t,
                               const char **, uint32_t *, uint32_t);
void nvk_temporal_sdk_instance_ready(VkInstance);
void nvk_temporal_sdk_features(VkPhysicalDevice, const VkExtensionProperties *, uint32_t,
    const VkPhysicalDeviceFeatures2 *, const VkPhysicalDeviceVulkan12Features *, const VkPhysicalDeviceVulkan13Features *,
    VkPhysicalDeviceFeatures2 *, VkPhysicalDeviceVulkan12Features *, VkPhysicalDeviceVulkan13Features *,
    const char **, uint32_t *, uint32_t);
int nvk_temporal_sdk_device(const struct nvk_core *);
int nvk_temporal_sdk_ready(void);
void nvk_temporal_sdk_prepare_dlaa(VkCommandBuffer, uint32_t, uint32_t);
int nvk_temporal_sdk_fsr_active(void);
void nvk_temporal_sdk_disable(const char *reason);
/* Title-owned menu/scene state, sampled once per original game frame. */
void nvk_temporal_sdk_set_gameplay_query(int (*query)(uint32_t frame, uint64_t *epoch));
int nvk_temporal_sdk_gameplay(uint32_t frame, uint64_t *epoch);
void nvk_temporal_sdk_shutdown(int idle);
/* Optional producer-owned resources, destroyed only after proven device idle. */
void nvk_temporal_sdk_set_cleanup(void (*cleanup)(int idle));
struct nvk_temporal_dispatch {
    VkCommandBuffer cmd;
    const struct nvk_image *color, *depth, *motion, *reactive, *output;
    uint64_t frame;
    float jitter[2], frame_ms, camera_near, camera_far, camera_fov, camera_aspect;
    float projection[16], inverse_projection[16];
    float clip_to_previous[16], previous_to_clip[16];
    int reset;
    float camera_position[3], camera_right[3], camera_up[3], camera_forward[3];
    VkImageUsageFlags color_usage, depth_usage, motion_usage, output_usage;
};
/* Requires all images GPU-resident and alive through completion. Records only;
 * caller submits and fences resources, and invalidates host graphics state. */
int nvk_temporal_sdk_dispatch(const struct nvk_temporal_dispatch *);
#ifdef __cplusplus
}
#endif
#endif
