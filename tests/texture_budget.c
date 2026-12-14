// Run the released-list policy with controlled Vulkan budget and allocation data.
#include <assert.h>
#include <stdio.h>
#include "../runtime/vk_texture.c"

static VkCtx context;
static uint64_t usage, capacity;
static unsigned queries, invalidated, retired, allocation_queries;
static int mib, compact, low;
unsigned rt_trace;
static uint64_t clock_ns;
uint64_t plat_now_ns(void) { assert(rt_trace & RT_TRACE_PERF); return clock_ns; }

VkCtx *vk_ctx(void) { return &context; }
int cfg_int(const char *key) { assert(!strcmp(key, "XC2_TEX_RELEASED_MIB")); return mib; }
int cfg_bool(const char *key) { assert(!strcmp(key, "XC2_LOW_TEXTURE_CACHE")); return low; }
int cfg_compact(void) { return compact; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void plat_mutex_lock(PlatMutex *m) { (void)m; abort(); }
void plat_mutex_unlock(PlatMutex *m) { (void)m; abort(); }
int vk_mem_vram(uint64_t *used, uint64_t *budget, int *exact) {
    ++queries;
    *used = usage;
    *budget = capacity;
    *exact = 1;
    return capacity != 0;
}
void vmaGetAllocationInfo(VmaAllocator vma, VmaAllocation a, VmaAllocationInfo *info) {
    (void)vma;
    ++allocation_queries;
    info->memoryType = (uintptr_t)a == 6 ? 1 : 0;
    info->size = 4096;
}
static uintptr_t expected_image(unsigned index) {
    // Image 8 is covered by a later write. The rest stay in release order.
    return index < 2 ? 8 - index : 7 + index;
}
void vk_exec_image_gone(VkImage image) {
    assert((uintptr_t)image == expected_image(invalidated++));
}
void vk_defer_image(VkImage image, VmaAllocation a) {
    assert((uintptr_t)image == expected_image(retired++) && a);
}
static void add(uintptr_t i) {
    Tex *e = calloc(1, sizeof *e);
    assert(e);
    e->key.addr = 4096 * i;
    e->pub.addr = e->key.addr;
    e->t.L.size = 4096;
    e->pub.image = (VkImage)i;
    e->released = 1;
    e->alloc = i == 1 ? NULL : (VmaAllocation)i;
    e->pub.mirrored = i != 2;
    e->pub.gpu_owned = i == 3;
    e->gpu_dirty = i == 4;
    e->wr_fence = i == 5;
    rel_append(e);
    ++nreleased;
    nvn_hm_put(&by_key, &e->key, e);
    nvn_hm_put(&by_addr, &e->key.addr, e);
}

int main(void) {
    assert(released_target() == 0);
    low = 1;
    assert(released_target() == 64ull << 20);
    compact = 1;
    assert(released_target() == 1ull << 20);
    mib = 256;
    assert(released_target() == 256ull << 20);
    mib = 65537;
    assert(released_target() == 1ull << 20);

    context.mem_props.memoryTypes[1].heapIndex = 1;
    context.mem_props.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    submit_epoch = 8;
    for (uintptr_t i = 1; i <= 40; ++i) add(i);
    sweep_budget(90);
    submit_epoch = 15;
    sweep_budget(90);
    submit_epoch = 16;
    sweep_budget(0);
    sweep_budget(101);
    assert(!queries);
    sweep_budget(90);
    capacity = 10000000;
    usage = 9000000;
    sweep_budget(90);
    assert(queries == 2 && !retired);
    assert(!allocation_queries);
    // Repeated byte scans and pressure sweeps share allocation metadata.
    for (unsigned pass = 0; pass < 100; ++pass) {
        uint64_t bytes = 0;
        for (Tex *e = rel_head; e; e = e->rel_next)
            bytes += released_cpu_backed_bytes(&context, e);
        assert(bytes == 35 * 4096);
    }
    assert(allocation_queries == 35);
    rel_tail->wr_fence = 1;
    assert(!released_cpu_backed_bytes(&context, rel_tail));
    rel_tail->wr_fence = 0;
    rel_tail->gpu_dirty = 1;
    assert(!released_cpu_backed_bytes(&context, rel_tail));
    rel_tail->gpu_dirty = 0;
    uint64_t addr = 8 * 4096;
    Tex *target = nvn_hm_get(&by_addr, &addr);
    Tex writer = {0};
    Tex *owners[] = {&writer};
    owned = owners;
    nowned = 1;
    writer.pub.addr = addr - 128;
    max_owned = writer.t.L.size = 4096 + 128;
    assert(!covered_since_release(target));
    ++gpu_writes;
    assert(!covered_since_release(target));  // unrelated write
    writer.gpu_seq = gpu_writes;
    writer.t.L.size--;
    assert(!covered_since_release(target));  // one byte short
    writer.t.L.size++;
    writer.released = 1;
    assert(!covered_since_release(target));
    writer.released = 0;
    assert(covered_since_release(target));
    usage += 4097;
    rt_trace = RT_TRACE_PERF;
    sweep_budget(90);
    assert(retired == 2 && nreleased == 38);
    assert(evicted == 2 && replaced == 0);
    report_evictions();
    assert(!evicted);
    TexKey key = {.addr = 7 * 4096};
    clock_ns = 9999999999ull;
    trace_eviction(&key, 0);
    trace_eviction(&key, 0);
    assert(recreated_soon == 1 && !recreated_later);
    key.addr = 8 * 4096;
    clock_ns++;
    trace_eviction(&key, 0);
    assert(recreated_soon == 1 && recreated_later == 1);
    report_evictions();
    assert(!recreated_soon && !recreated_later);
    TexKey other = key;
    size_t slots = sizeof evictions / sizeof *evictions;
    uint64_t bucket = nvn_hm_hash(&key, sizeof key) % slots;
    do {
        other.addr += 4096;
        assert(other.addr < (1ull << 32));
    } while (nvn_hm_hash(&other, sizeof other) % slots != bucket);
    trace_eviction(&key, 1);
    trace_eviction(&other, 1);
    trace_eviction(&key, 0);
    assert(replaced == 1 && !recreated_soon);
    trace_eviction(&other, 0);
    assert(recreated_soon == 1);
    report_evictions();
    rt_trace = 0;
    add(41);
    // Cover even the protected and non-local entries. The two passes must
    // still leave those alone and retire at most 32 eligible images in total.
    writer.pub.addr = 4096;
    max_owned = writer.t.L.size = 41 * 4096;
    writer.gpu_seq = ++gpu_writes;
    usage = capacity;
    sweep_budget(90);
    assert(retired == 34 && nreleased == 7);
    sweep_budget(90);
    assert(retired == 34);
    submit_epoch += 8;
    sweep_budget(90);
    assert(retired == 35 && invalidated == retired && nreleased == 6);
    assert(allocation_queries == 36);
    owned = NULL;
    nowned = 0;
    max_owned = 0;
    assert(by_key.n == 6 && by_addr.n == 6);
    while (rel_head) {
        Tex *e = rel_head;
        assert((uintptr_t)e->pub.image <= 6);
        rel_unlink(e);
        free(e);
    }
    free(by_key.keys);
    free(by_key.vals);
    free(by_addr.keys);
    free(by_addr.vals);
    puts("texture budget: targets, cadence, thresholds, age, protected entries and bounded eviction passed");
}
