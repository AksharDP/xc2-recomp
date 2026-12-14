// Drive the production pool selection and cleanup paths without a driver.
#include <assert.h>
#include <stdio.h>
#include "../runtime/vk_texture_pool.h"
#include "../runtime/block_mib.h"

static VkCtx c;
static VkImageCreateInfo ci = {.tiling = VK_IMAGE_TILING_OPTIMAL};
static VkMemoryRequirements req = {.size = 4096, .memoryTypeBits = 4};
static int required, preferred, creates, destroys, frees, pools, pooled, separate;
static VkResult create_rc, pool_rc, alloc_rc, bind_rc;

VKAPI_ATTR VkResult VKAPI_CALL vkCreateImage(VkDevice dev, const VkImageCreateInfo *info,
                                             const VkAllocationCallbacks *cb, VkImage *image) {
    assert(info == &ci && !cb);
    if (create_rc) return create_rc;
    ++creates;
    *image = (VkImage)1;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyImage(VkDevice dev, VkImage image, const VkAllocationCallbacks *cb) {
    assert(image == (VkImage)1 && !cb);
    ++destroys;
}
VKAPI_ATTR void VKAPI_CALL vkGetImageMemoryRequirements2(VkDevice dev, const VkImageMemoryRequirementsInfo2 *query,
                                                         VkMemoryRequirements2 *info) {
    assert(query->image == (VkImage)1);
    VkMemoryDedicatedRequirements *d = info->pNext;
    assert(d->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    d->requiresDedicatedAllocation = required;
    d->prefersDedicatedAllocation = preferred;
    info->memoryRequirements = req;
}
VkResult vmaFindMemoryTypeIndex(VmaAllocator vma, uint32_t bits, const VmaAllocationCreateInfo *ai, uint32_t *type) {
    assert(ai->requiredFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!(bits & 4)) return VK_ERROR_FEATURE_NOT_PRESENT;
    *type = 2;
    return VK_SUCCESS;
}
VkResult vmaCreatePool(VmaAllocator vma, const VmaPoolCreateInfo *pi, VmaPool *pool) {
    assert(pi->memoryTypeIndex == 2 && pi->blockSize == c.texture_block);
    if (pool_rc) return pool_rc;
    ++pools;
    *pool = (VmaPool)2;
    return VK_SUCCESS;
}
VkResult vmaAllocateMemoryForImage(VmaAllocator vma, VkImage image, const VmaAllocationCreateInfo *ai,
                                   VmaAllocation *a, VmaAllocationInfo *info) {
    if (alloc_rc) return alloc_rc;
    if (ai->pool) {
        assert(ai->pool == (VmaPool)2 && !ai->flags && (req.memoryTypeBits & 4));
        ++pooled;
    } else {
        assert(ai->flags == VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
        ++separate;
    }
    *a = (VmaAllocation)3;
    return VK_SUCCESS;
}
VkResult vmaBindImageMemory(VmaAllocator vma, VmaAllocation a, VkImage image) {
    assert(a == (VmaAllocation)3 && image == (VkImage)1);
    return bind_rc;
}
void vmaFreeMemory(VmaAllocator vma, VmaAllocation a) {
    assert(a == (VmaAllocation)3 && destroys == creates);
    ++frees;
}
static void check(VkResult expected) {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation a = NULL;
    int before = frees;
    VkResult result = vk_texture_pool_image(&c, &ci, &image, &a);
    assert(result == expected);
    if (result == VK_SUCCESS) {
        assert(image && a && destroys + 1 == creates && frees == before);
        vkDestroyImage(c.device, image, NULL);
        vmaFreeMemory(c.vma, a);
    } else {
        assert(!image && !a && frees == before + !!bind_rc);
    }
    assert(creates == destroys && frees == pooled + separate);
}
int main(void) {
    assert(!block_mib(NULL) && !block_mib("") && !block_mib("0") && !block_mib("-1"));
    assert(!block_mib("1025") && !block_mib("1.5") && !block_mib("1e2") && !block_mib("64x"));
    assert(block_mib("1") == 1 && block_mib("73") == 73 && block_mib("1024") == 1024);
    check(VK_NOT_READY);
    c.texture_block = 16ull << 20;
    ci.tiling = VK_IMAGE_TILING_LINEAR;
    check(VK_NOT_READY);
    assert(!creates);
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    create_rc = VK_ERROR_DEVICE_LOST;
    check(VK_ERROR_DEVICE_LOST);
    create_rc = VK_SUCCESS;
    required = 1;
    check(VK_SUCCESS);
    required = 0;
    preferred = 1;
    check(VK_SUCCESS);
    preferred = 0;
    req.size = c.texture_block / 4;
    check(VK_SUCCESS);
    assert(separate == 3 && !pools);
    --req.size;
    req.memoryTypeBits = 1;
    check(VK_NOT_READY);
    req.memoryTypeBits = 4;
    pool_rc = VK_ERROR_OUT_OF_HOST_MEMORY;
    check(VK_NOT_READY);
    pool_rc = VK_SUCCESS;
    check(VK_SUCCESS);
    check(VK_SUCCESS);
    assert(pooled == 2 && pools == 1);
    req.memoryTypeBits = 1;
    check(VK_NOT_READY);
    req.memoryTypeBits = 4;
    alloc_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    check(VK_NOT_READY);
    alloc_rc = VK_ERROR_DEVICE_LOST;
    check(VK_ERROR_DEVICE_LOST);
    alloc_rc = VK_SUCCESS;
    bind_rc = VK_ERROR_DEVICE_LOST;
    check(VK_ERROR_DEVICE_LOST);
    bind_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    check(VK_NOT_READY);
    puts("texture pool selection, reuse, fallback and cleanup passed");
}
