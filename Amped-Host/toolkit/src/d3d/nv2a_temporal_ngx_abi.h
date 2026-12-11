#ifndef NVK_TEMPORAL_NGX_ABI_H
#define NVK_TEMPORAL_NGX_ABI_H
#include "nv2a_temporal_sdk.h"
#include <wchar.h>
#define NVK_TEMPORAL_NGX_ABI_VERSION 1u
struct nvk_ngx_extensions { uint32_t count; char names[32][VK_MAX_EXTENSION_NAME_SIZE]; };
typedef uint32_t (*nvk_ngx_extensions_fn)(VkInstance,VkPhysicalDevice,const wchar_t *,const wchar_t *,struct nvk_ngx_extensions *);
typedef uint32_t (*nvk_ngx_init_fn)(VkInstance,VkPhysicalDevice,VkDevice,PFN_vkGetInstanceProcAddr,
    PFN_vkGetDeviceProcAddr,const wchar_t *,const wchar_t *,uint32_t);
typedef uint32_t (*nvk_ngx_dispatch_fn)(const struct nvk_temporal_dispatch *);
typedef uint32_t (*nvk_ngx_shutdown_fn)(void);
#endif
