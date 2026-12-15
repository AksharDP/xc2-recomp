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

// Ray queries are optional on both discrete and integrated GPUs. Use the same Vulkan
// capability test for Radeon and other vendors. Never promote a software device over a GPU.
static int rtao_features(VkPhysicalDevice phys) {
    VkPhysicalDeviceRayQueryFeaturesKHR rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &rq};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &as};
    VkPhysicalDeviceFeatures2 ray = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(phys, &ray);
    return f12.bufferDeviceAddress && as.accelerationStructure && rq.rayQuery;
}

static int rtao_score(VkPhysicalDeviceType type, int prefer, int capable) {
    int bonus = prefer && capable ? 2 : 0;
    if (type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return 3 + bonus;
    if (type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) return 2 + bonus;
    return 1;
}

static VkResult rtao_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo *base, VkPhysicalDeviceFeatures2 *features,
                                   const char **ext, int try_ray, VkDevice *device, int *enabled, PFN_vkCreateDevice create_device) {
    uint32_t n_ext = base->enabledExtensionCount;
    *enabled = 0;
    if (try_ray && rtao_features(phys)) {
        void *previous = features->pNext;
        VkPhysicalDeviceRayQueryFeaturesKHR rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
                                                  .pNext = previous, .rayQuery = VK_TRUE};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
            .pNext = &rq, .accelerationStructure = VK_TRUE};
        features->pNext = &as;
        ext[n_ext++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
        *enabled = 1;
        VkDeviceCreateInfo di = *base;
        di.enabledExtensionCount = n_ext;
        VkResult r = create_device(phys, &di, NULL, device);
        features->pNext = previous;
        if (r == VK_SUCCESS) return r;
        rt_log("vk: device creation with ray queries failed (%d), retrying without", (int)r);
        *enabled = 0;
    }
    return create_device(phys, base, NULL, device);
}
