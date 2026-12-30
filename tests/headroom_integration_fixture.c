// Exercise runtime/vk_headroom.c top_up with synthetic allocator budgets.
#include <stdio.h>
#include <string.h>
#include "../runtime/vk_headroom.c"
static int allocs, frees, new_block = 1, fail;
static VkDeviceSize expected_block = 256ull << 20;
static uint64_t gpu_budget = 8ull << 30, gpu_usage;
void rt_log(const char *fmt, ...) { (void)fmt; }
void vmaGetHeapBudgets(VmaAllocator a, VmaBudget *b) {
    (void)a;
    memset(b,0,sizeof(*b)*VK_MAX_MEMORY_HEAPS);
    b[0].budget = gpu_budget; b[0].usage = gpu_usage;
}
VkResult vmaAllocateMemory(VmaAllocator a, const VkMemoryRequirements *r,
                           const VmaAllocationCreateInfo *i, VmaAllocation *out, VmaAllocationInfo *info) {
    (void)a; (void)i; (void)info;
    if (r->size != expected_block / 2 ||
        r->memoryTypeBits != 1 || r->alignment != 256) return VK_ERROR_UNKNOWN;
    allocs++;
    if (fail) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (new_block) H.made++;
    *out = (VmaAllocation)(uintptr_t)(allocs+10);
    return VK_SUCCESS;
}
void vmaFreeMemory(VmaAllocator a, VmaAllocation p) { (void)a; (void)p; frees++; }
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d\n",__LINE__); return 1; } } while(0)
int main(void) {
    VkCtx c = {0}; c.mem_props.memoryHeaps[0].size = 8ull<<30;
    H.anchor[0] = (VmaAllocation)(uintptr_t)1;
    CHECK(!top_up(&c,0,3000,4096));
    CHECK(!allocs && frees==1 && !H.anchor[0]);
    CHECK(top_up(&c,0,2000,4096)==256ull<<20);
    CHECK(allocs==1 && H.anchor[0]);
    VmaAllocation kept=H.anchor[0];
    new_block=0;
    CHECK(!top_up(&c,0,2000,4096));
    CHECK(allocs==2 && frees==2 && H.anchor[0]==kept);
    fail=1;
    CHECK(!top_up(&c,0,2000,4096));
    CHECK(allocs==3 && frees==2 && H.anchor[0]==kept);
    CHECK(!top_up(&c,0,-1,4096));
    CHECK(allocs==3 && frees==3 && !H.anchor[0]);
    gpu_usage=8ull<<30;
    CHECK(!top_up(&c,0,0,16384));
    CHECK(allocs==3);
    gpu_usage=0;
    c.vma_block = expected_block = VK_COMPACT_BLOCK_BYTES;
    fail=0;
    new_block=1;
    CHECK(top_up(&c,0,2000,4096)==VK_COMPACT_BLOCK_BYTES);
    CHECK(allocs==4 && H.anchor[0]);
    CHECK(!top_up(&c,0,3072,4096));
    CHECK(allocs==4 && frees==4 && !H.anchor[0]);
    c.vma_block = expected_block = 73ull << 20;
    CHECK(top_up(&c,0,2000,4096)==expected_block);
    CHECK(allocs==5 && H.anchor[0]);
    drop_anchor(&c,0);
    CHECK(frees==5 && !H.anchor[0]);
    return 0;
}
