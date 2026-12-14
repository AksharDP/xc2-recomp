// The allocator and worker lock are scripted. Use the production retry and
// release paths so this also covers disabled headroom and a busy worker.
#include <assert.h>
#include <stdio.h>
#include "../runtime/vk_texture.c"
#include "../runtime/vk_headroom.c"

uint32_t mem_trim_pending;
static VkCtx ctx;
static VkImageCreateInfo request;
static unsigned attempts, frees, collections;
static VkResult first, second;

int plat_mutex_trylock(PlatMutex *m) {
    assert(H.inited && m == &H.lock);
    if (m->p) return 0;
    m->p = m;
    return 1;
}
void plat_mutex_unlock(PlatMutex *m) {
    assert(m == &H.lock && m->p == m);
    m->p = NULL;
}
void vmaFreeMemory(VmaAllocator vma, VmaAllocation a) {
    assert(vma == ctx.vma && H.lock.p == &H.lock);
    assert(a == (VmaAllocation)&H.anchor[0] || a == (VmaAllocation)&H.anchor[63]);
    ++frees;
}
void vk_mem_collect(void) {
    assert(attempts == 1 && H.lock.p != &H.lock);
    ++collections;
}
VkResult vmaCreateImage(VmaAllocator vma, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai,
                        VkImage *image, VmaAllocation *allocation, VmaAllocationInfo *info) {
    assert(vma == ctx.vma && ci == &request && ai->usage == VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
    assert(!info && attempts == collections);
    VkResult r = attempts++ ? second : first;
    if (r == VK_SUCCESS) {
        *image = (VkImage)&request;
        *allocation = (VmaAllocation)&ctx;
    }
    return r;
}

static void check_image(VkResult initial, VkResult retry, unsigned expected) {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = NULL;
    attempts = collections = mem_trim_pending = 0;
    first = initial;
    second = retry;
    VkResult r = allocate_texture_image(&ctx, &request, &image, &alloc);
    assert(r == (expected == 2 ? retry : initial));
    assert(attempts == expected && collections == expected - 1);
    assert(mem_trim_pending == (expected == 2 ? TRIM_TEXTURES | TRIM_HEADROOM : 0));
    if (r == VK_SUCCESS) assert(image == (VkImage)&request && alloc == (VmaAllocation)&ctx);
}

int main(void) {
    ctx.vma = (VmaAllocator)&ctx;
    check_image(VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS, 2);
    H.inited = 1;
    H.anchor[0] = (VmaAllocation)&H.anchor[0];
    H.anchor[63] = (VmaAllocation)&H.anchor[63];
    check_image(VK_SUCCESS, VK_ERROR_DEVICE_LOST, 1);
    check_image(VK_ERROR_FORMAT_NOT_SUPPORTED, VK_SUCCESS, 1);
    check_image(VK_ERROR_DEVICE_LOST, VK_SUCCESS, 1);
    H.lock.p = &ctx;
    check_image(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, 2);
    assert(!frees && H.lock.p == &ctx);
    H.lock.p = NULL;
    check_image(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS, 2);
    assert(frees == 2 && !H.anchor[0] && !H.anchor[63] && !H.lock.p);
    check_image(VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_DEVICE_LOST, 2);
    assert(frees == 2);
    puts("image pressure: release, disabled and busy worker, retry limits and error propagation passed");
}
