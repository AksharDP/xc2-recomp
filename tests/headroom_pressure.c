#include <assert.h>
#include <stdio.h>
#include "../runtime/vk_headroom.c"
#include "../runtime/vk_block.h"

uint32_t mem_trim_pending;
static uint64_t ms;
static unsigned freed;
uint64_t plat_now_ns(void) { return ms * 1000000; }
void vmaFreeMemory(VmaAllocator allocator, VmaAllocation allocation) {
    assert(allocation && allocator);
    ++freed;
}

int main(void) {
    static VkCtx ctx;
    ctx.mem_props.memoryHeaps[0].size = 4ull << 30;
    assert(!vk_large_heap_block(NULL, 0) && !vk_large_heap_block("0", 0));
    assert(block_size(&ctx, 0) == (256ull << 20));
    assert(vk_large_heap_block("0", 1) == VK_COMPACT_BLOCK_BYTES);
    assert(vk_large_heap_block("-1", 1) == VK_COMPACT_BLOCK_BYTES);
    assert(!vk_large_heap_block("1025", 0) && !vk_large_heap_block("64x", 0));
    assert(!vk_large_heap_block("4294967360", 0));
    assert(!block_mib(NULL) && !block_mib("") && !block_mib("0") && !block_mib("-1"));
    assert(!block_mib("1025") && !block_mib("1.5") && !block_mib("1e2"));
    assert(vk_large_heap_block("1e2", 1) == VK_COMPACT_BLOCK_BYTES);
    for (int i = 1; i <= 1024; ++i) {
        char text[12];
        snprintf(text, sizeof text, "%d", i);
        assert(block_mib(text) == i);
        assert(vk_large_heap_block(text, 1) == (VkDeviceSize)i << 20);
    }
    assert(vk_large_heap_block("1024", 0) == (1024ull << 20));
    ctx.vma_block = vk_large_heap_block("64", 1);
    assert(block_size(&ctx, 0) == (64ull << 20));
    ctx.mem_props.memoryHeaps[0].size = 1ull << 30;
    assert(block_size(&ctx, 0) == (128ull << 20));
    ctx.vma = (VmaAllocator)&ctx;
    uint64_t resume = 0;
    H.anchor[0] = (VmaAllocation)&H.anchor[0];
    H.anchor[63] = (VmaAllocation)&H.anchor[63];
    assert(!pressure_pause(&ctx, &resume) && !freed);
    mem_request_trim();
    mem_request_trim();
    assert(pressure_pause(&ctx, &resume) && freed == 2 && !H.anchor[0] && !H.anchor[63]);
    assert(mem_take_trim(TRIM_TEXTURES));
    ms = 4999;
    assert(pressure_pause(&ctx, &resume));
    mem_request_trim();
    assert(pressure_pause(&ctx, &resume) && freed == 2);
    ms = 5000;
    assert(pressure_pause(&ctx, &resume));
    ms = 9999;
    assert(!pressure_pause(&ctx, &resume) && !resume);
    puts("headroom pressure: coalescing, release, cooldown and resume passed");
}
