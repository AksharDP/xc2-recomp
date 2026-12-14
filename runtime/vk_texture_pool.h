#pragma once
#include "vk.h"

static inline VkResult vk_texture_pool_error(VkResult r) {
    return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY ||
           r == VK_ERROR_TOO_MANY_OBJECTS || r == VK_ERROR_FEATURE_NOT_PRESENT ? VK_NOT_READY : r;
}

// Called under tex_lock. VK_NOT_READY asks the caller to use its usual VMA path.
// Query the actual image so this also works without Vulkan 1.3 maintenance4.
static inline VkResult vk_texture_pool_image(VkCtx *c, const VkImageCreateInfo *ci,
                                             VkImage *out, VmaAllocation *allocation) {
    if (!c->texture_block || ci->tiling != VK_IMAGE_TILING_OPTIMAL) return VK_NOT_READY;
    VkImage image;
    VkResult r = vkCreateImage(c->device, ci, NULL, &image);
    if (r != VK_SUCCESS) return vk_texture_pool_error(r);
    VkImageMemoryRequirementsInfo2 query = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                                            .image = image};
    VkMemoryDedicatedRequirements dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 info = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated};
    vkGetImageMemoryRequirements2(c->device, &query, &info);
    const VkMemoryRequirements *req = &info.memoryRequirements;
    VmaAllocationCreateInfo ai = {.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    if (dedicated.requiresDedicatedAllocation || dedicated.prefersDedicatedAllocation ||
        req->size >= c->texture_block / 4) {
        ai.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    } else {
        if (!c->texture_pool) {
            VmaAllocationCreateInfo local = {.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
            r = vmaFindMemoryTypeIndex(c->vma, req->memoryTypeBits, &local, &c->texture_type);
            if (r != VK_SUCCESS) goto fallback;
            VmaPoolCreateInfo pi = {.memoryTypeIndex = c->texture_type, .blockSize = c->texture_block};
            VmaPool pool;
            r = vmaCreatePool(c->vma, &pi, &pool);
            if (r != VK_SUCCESS) goto fallback;
            c->texture_pool = pool;
        }
        // A custom pool fixes the memory type. VMA does not select it again.
        if (!(req->memoryTypeBits & (1u << c->texture_type))) {
            r = VK_NOT_READY;
            goto fallback;
        }
        ai.pool = c->texture_pool;
    }
    VmaAllocation a;
    r = vmaAllocateMemoryForImage(c->vma, image, &ai, &a, NULL);
    if (r != VK_SUCCESS) goto fallback;
    r = vmaBindImageMemory(c->vma, a, image);
    if (r != VK_SUCCESS) {
        vkDestroyImage(c->device, image, NULL);
        vmaFreeMemory(c->vma, a);
        return vk_texture_pool_error(r);
    }
    *out = image;
    *allocation = a;
    return VK_SUCCESS;

fallback:
    vkDestroyImage(c->device, image, NULL);
    return vk_texture_pool_error(r);
}
