/* Project-owned C ABI between the host and a separately built open FSR backend.
 * Vendor C++ objects and allocator ownership stay entirely inside that DLL. */
#ifndef NV2A_TEMPORAL_FSR3_ABI_H
#define NV2A_TEMPORAL_FSR3_ABI_H
#include "nv2a_temporal_sdk.h"
struct nvk_fsr3_shared_desc { VkFormat format[3]; uint32_t width[3], height[3]; };
typedef uint32_t (*nvk_fsr3_create_fn)(VkDevice, VkPhysicalDevice, PFN_vkGetDeviceProcAddr,
                                      uint32_t, uint32_t, uint32_t, uint32_t, struct nvk_fsr3_shared_desc *);
typedef uint32_t (*nvk_fsr3_dispatch_fn)(const struct nvk_temporal_dispatch *, const struct nvk_image *);
typedef uint32_t (*nvk_fsr3_destroy_fn)(void);
#endif
