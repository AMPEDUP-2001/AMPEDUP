/* Isolate vendor context initialization from the game and its renderer. */
#include "nv2a_temporal_fsr3_abi.h"
#include <windows.h>
#include <cstdio>
int main(int argc, char **argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc != 2) return 2;
    HMODULE dll = LoadLibraryExA(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll) { std::printf("load=%lu\n", GetLastError()); return 3; }
    auto create = reinterpret_cast<nvk_fsr3_create_fn>(GetProcAddress(dll,"amped_fsr3_create"));
    auto destroy = reinterpret_cast<nvk_fsr3_destroy_fn>(GetProcAddress(dll,"amped_fsr3_destroy"));
    if (!create || !destroy) return 4;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ci.pApplicationInfo = &app;
    VkInstance instance;
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS) return 5;
    VkPhysicalDevice physical[16]; uint32_t count = 16;
    if (vkEnumeratePhysicalDevices(instance, &count, physical) != VK_SUCCESS || !count) return 6;
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical[0], &properties);
    std::fprintf(stderr, "[PROBE] device=%s\n", properties.deviceName);
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.pNext = &f13;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &f12;
    vkGetPhysicalDeviceFeatures2(physical[0], &f2);
    VkQueueFamilyProperties queues[32]; uint32_t nq = 32, family = UINT32_MAX;
    vkGetPhysicalDeviceQueueFamilyProperties(physical[0], &nq, queues);
    for (uint32_t i = 0; i < nq; ++i) if (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    if (family == UINT32_MAX) return 7;
    float priority = 1;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = family; q.queueCount = 1; q.pQueuePriorities = &priority;
    VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; d.pNext = &f2; d.queueCreateInfoCount = 1; d.pQueueCreateInfos = &q;
    VkDevice device;
    if (vkCreateDevice(physical[0], &d, nullptr, &device) != VK_SUCCESS) return 8;
    nvk_fsr3_shared_desc shared{};
    std::fprintf(stderr, "[PROBE] creating open FSR3 context\n");
    auto result = create(device, physical[0], vkGetDeviceProcAddr, 1280, 960, 2560, 1920, &shared);
    std::printf("create=%u destroy=%u\n", result, destroy());
    vkDeviceWaitIdle(device);
    vkDestroyDevice(device, nullptr); vkDestroyInstance(instance, nullptr);
    FreeLibrary(dll);
    return result ? 9 : 0;
}
