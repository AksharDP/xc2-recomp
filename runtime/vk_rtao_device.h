// Optional ray-query features for FSR ambient occlusion. The caller reserves three extra extension slots.
#pragma once
#include <vulkan/vulkan.h>
#include <string.h>

static int rtao_extensions(const VkExtensionProperties *ep, uint32_t n) {
    int accel = 0, query = 0, deferred = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const char *name = ep[i].extensionName;
        accel |= !strcmp(name, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        query |= !strcmp(name, VK_KHR_RAY_QUERY_EXTENSION_NAME);
        deferred |= !strcmp(name, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    }
    return accel && query && deferred;
}

static VkResult rtao_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo *base, VkPhysicalDeviceFeatures2 *features,
                                   const char **ext, int try_ray, VkDevice *device, int *enabled) {
    uint32_t n_ext = base->enabledExtensionCount;
    // Query separately so an optional extension cannot truncate the pipeline library feature chain.
    VkPhysicalDeviceRayQueryFeaturesKHR rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &rq};
    void *previous = features->pNext;
    *enabled = 0;
    if (try_ray) {
        VkPhysicalDeviceFeatures2 ray = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &as};
        vkGetPhysicalDeviceFeatures2(phys, &ray);
        if (as.accelerationStructure && rq.rayQuery) {
            as = (VkPhysicalDeviceAccelerationStructureFeaturesKHR){
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
                .pNext = &rq, .accelerationStructure = VK_TRUE};
            rq.pNext = previous;
            features->pNext = &as;
            ext[n_ext++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
            ext[n_ext++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
            ext[n_ext++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
            *enabled = 1;
        }
    }
    if (*enabled) {
        VkDeviceCreateInfo di = *base;
        di.enabledExtensionCount = n_ext;
        VkResult r = vkCreateDevice(phys, &di, NULL, device);
        features->pNext = previous;
        if (r == VK_SUCCESS) return r;
        rt_log("vk: device creation with ray queries failed (%d), retrying without", (int)r);
        *enabled = 0;
    }
    return vkCreateDevice(phys, base, NULL, device);
}
