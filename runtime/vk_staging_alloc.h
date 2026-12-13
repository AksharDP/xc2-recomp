#pragma once
#include "vk_mem_alloc.h"

// A small transfer can fail when growing the fixed-size staging pool would require
// another entire block. VMA's default allocator can reuse space in another block,
// try a different host-visible memory type or allocate a smaller block.
static inline VkResult staging_alloc(VmaAllocator vma, const VkBufferCreateInfo *buffer,
                                     VmaAllocationCreateInfo request, VkBuffer *out,
                                     VmaAllocation *allocation, VmaAllocationInfo *info) {
    VkResult result = vmaCreateBuffer(vma, buffer, &request, out, allocation, info);
    if (!request.pool || (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY))
        return result;
    request.pool = NULL;
    return vmaCreateBuffer(vma, buffer, &request, out, allocation, info);
}
