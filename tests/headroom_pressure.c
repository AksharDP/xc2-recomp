#include <assert.h>
#include <stdio.h>
#include "../runtime/vk_headroom.c"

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
