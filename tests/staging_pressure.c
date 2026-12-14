// Headless Linux Vulkan regression. Link with runtime/vk_vma.cpp, libvulkan and libstdc++.
// Limit a private staging pool to one block so the test needs no actual system memory pressure.
#include "vk_staging_alloc.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

int main(void) {
    VkInstance instance;
    VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    CHECK(vkCreateInstance(&ic, NULL, &instance) == VK_SUCCESS);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    VkResult result = vkEnumeratePhysicalDevices(instance, &count, &physical);
    CHECK((result == VK_SUCCESS || result == VK_INCOMPLETE) && count);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    puts(props.deviceName);
    float priority = 1;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                     .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &queue};
    VkDevice device;
    CHECK(vkCreateDevice(physical, &dc, NULL, &device) == VK_SUCCESS);
    VmaAllocatorCreateInfo ac = {.instance = instance, .physicalDevice = physical, .device = device};
    VmaAllocator vma;
    CHECK(vmaCreateAllocator(&ac, &vma) == VK_SUCCESS);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 32768,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo request = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaPoolCreateInfo pi = {.blockSize = 65536, .maxBlockCount = 1};
    CHECK(vmaFindMemoryTypeIndexForBufferInfo(vma, &bi, &request, &pi.memoryTypeIndex) == VK_SUCCESS);
    VmaPool pool;
    CHECK(vmaCreatePool(vma, &pi, &pool) == VK_SUCCESS);
    request.pool = pool;
    VkBuffer buffers[3];
    VmaAllocation allocations[3];
    VmaAllocationInfo info;
    for (int i = 0; i < 3; ++i) {
        if (i == 2) {
            CHECK(vmaCreateBuffer(vma, &bi, &request, &buffers[i], &allocations[i], &info)
                  == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        }
        CHECK(staging_alloc(vma, &bi, request, &buffers[i], &allocations[i], &info) == VK_SUCCESS);
        CHECK(info.pMappedData && request.pool == pool);
        memset(info.pMappedData, i, bi.size);
        CHECK(vmaFlushAllocation(vma, allocations[i], 0, bi.size) == VK_SUCCESS);
    }
    VmaStatistics stats;
    vmaGetPoolStatistics(vma, pool, &stats);
    CHECK(stats.allocationCount == 2 && stats.blockCount == 1);
    for (int i = 0; i < 3; ++i) vmaDestroyBuffer(vma, buffers[i], allocations[i]);
    vmaDestroyPool(vma, pool);
    vmaDestroyAllocator(vma);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    puts("staging: private pool full, mapped fallback succeeded");
}
