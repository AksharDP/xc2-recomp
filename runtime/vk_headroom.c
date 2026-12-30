// VRAM headroom: the next VMA block of a memory type is allocated on a background thread, not on the render thread.
//
// VMA places an allocation in an existing block of its memory type and allocates a new block (vkAllocateMemory, 32 to
// 256 MiB) only when none has room. On the render thread that took 8-19 ms per block, several times in the first
// minute of play while VRAM grows (textures from create_tex, mirrors). A new VkDeviceMemory made by any other thread
// (VMA's pfnAllocate callback) wakes this thread for its memory type, which it then checks every 500 ms. A check
// allocates half a default block of that type (the largest size VMA still places in blocks, not in dedicated memory).
// When a block has that much room the allocation lands there and is freed at once. When none has, VMA allocates a new
// block here, and the allocation stays as that block's anchor: VMA deletes an empty block at the next free of its
// type (VmaBlockVector::Free, "we have another empty block"), so a spare block left empty lasted until the next
// texture went. The previous anchor is freed then, which gives its half block to the render thread, so at most half
// a block per memory type is held back.
// Under VRAM pressure no headroom is kept: the spare block counts against the budget that decides whether a pool gets
// its VRAM mirror (vk_memory.c), so while use plus two blocks passes 85% of the budget the anchor goes and nothing new
// is allocated.
// Physical RAM is checked as well: leave at least 1 GiB or 20% of total RAM, plus two blocks for actual demand.
// Unknown memory readings release anchors too. All types share the same background check's available-memory budget.
// On a discrete GPU, host-visible memory types get no headroom. Their blocks hold the staging and uniform arenas, which fit one 256 MiB
// block of system memory; the anchor's half block pushed them into a second one, and from that block on every
// write-watch reset of the process cost about six times as much (15 to 90 us a query on an RTX 4070 Laptop, about 1.5
// ms a frame on the presenting thread). That block is not the cause in a standalone test, so the mechanism is not known.
// XC2_VRAM_HEADROOM=0 turns it off.

#include "cfg.h"
#include "host.h"
#include "memory_pressure.h"
#include "vk.h"
#include "vk_headroom_policy.h"
#include "platform/platform.h"

#define HR_PERIOD_MS 500
#define HR_SMALL_HEAP (1ull << 30)   // VMA_SMALL_HEAP_MAX_SIZE: smaller heaps use blocks of a heap eighth

static struct {
    int on, stop;
    PlatMutex lock;             // held around each top-up; vk_headroom_stop takes it before the allocator goes
    int started, inited;        // inited: lock and ev exist (made once: an event handle is not released by a re-init)
    PlatThread *thread;         // joined by vk_headroom_stop, so a later start cannot overlap the old thread
    PlatEvent ev;               // auto-reset: another thread allocated, or stop
    volatile uint32_t tid;      // the headroom thread's id
    volatile int64_t types;    // memory types a thread other than this one allocated device memory of
    volatile int64_t made;     // blocks this thread brought in
    volatile int64_t other;    // device memory of 32 MiB or more other threads allocated (VMA blocks, large dedicated)
    VmaAllocation anchor[64]; // per memory type: the half block that keeps the newest spare block from being deleted
} H;

static void VKAPI_PTR on_allocate(VmaAllocator a, uint32_t type, VkDeviceMemory m, VkDeviceSize size, void *user) {
    (void)a, (void)m, (void)size, (void)user;
    if (!H.on || type >= 64) return;
    if (plat_thread_id() == H.tid) {
        plat_inc64(&H.made);
        return;
    }
    if (size >= 32ull << 20) plat_inc64(&H.other);
    plat_or64(&H.types, (int64_t)(1ull << type));
    plat_event_set(&H.ev);
}

const VmaDeviceMemoryCallbacks *vk_headroom_callbacks(void) {
    static const VmaDeviceMemoryCallbacks cb = {.pfnAllocate = on_allocate};
    H.on = !cfg_get("XC2_VRAM_HEADROOM") || cfg_bool("XC2_VRAM_HEADROOM");
    return H.on ? &cb : NULL;
}

static VkDeviceSize block_size(const VkCtx *c, uint32_t type) {
    VkDeviceSize heap = c->mem_props.memoryHeaps[c->mem_props.memoryTypes[type].heapIndex].size;
    if (heap <= HR_SMALL_HEAP) return heap / 8;
    return c->vma_block ? c->vma_block : 256ull << 20;
}

static int room(const VkCtx *c, uint32_t type, VkDeviceSize block) {
    VmaBudget b[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, b);
    const VmaBudget *h = &b[c->mem_props.memoryTypes[type].heapIndex];
    return h->budget && h->usage + 2 * block <= h->budget / 100 * 85;
}

static void drop_anchor(const VkCtx *c, uint32_t type) {
    if (H.anchor[type]) vmaFreeMemory(c->vma, H.anchor[type]);
    H.anchor[type] = NULL;
}

static VkDeviceSize top_up(const VkCtx *c, uint32_t type, float used_mb, float total_mb) {
    VkDeviceSize block = block_size(c, type);
    if (!vk_headroom_system_room(used_mb, total_mb, block) || !room(c, type, block)) {
        drop_anchor(c, type);
        return 0;
    }
    VkMemoryRequirements req = {.size = block / 2, .alignment = 256, .memoryTypeBits = 1u << type};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_UNKNOWN};
    VmaAllocation a;
    int64_t before = H.made;
    if (vmaAllocateMemory(c->vma, &req, &ai, &a, NULL) != VK_SUCCESS) return 0;
    if (H.made == before) {   // there was room
        vmaFreeMemory(c->vma, a);
        return 0;
    }
    drop_anchor(c, type);
    H.anchor[type] = a;
    static volatile int32_t logged;
    if (plat_inc32(&logged) <= 32)
        rt_log("vk: headroom: a %.0f MiB block of memory type %u allocated ahead (%lld so far; %lld allocations of 32 MiB "
               "or more on other threads)", (double)block / 1048576.0, type, (long long)H.made, (long long)H.other);
    return block;
}

// Called only by the worker under H.lock. Don't immediately replace released
// blocks on the next wakeup, even if the GPU budget still looks healthy.
static int pressure_pause(const VkCtx *c, uint64_t *resume_at) {
    if (mem_take_trim(TRIM_HEADROOM)) {
        for (uint32_t t = 0; t < 64; ++t) drop_anchor(c, t);
        *resume_at = plat_now_ms() + 5000;
    }
    if (*resume_at && plat_now_ms() < *resume_at) return 1;
    *resume_at = 0;
    return 0;
}

static void headroom_main(void *arg) {
    (void)arg;
    __atomic_store_n(&H.tid, plat_thread_id(), __ATOMIC_RELEASE);
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    uint64_t watch = 0;   // memory types seen so far
    uint64_t resume_at = 0;
    for (;;) {
        if (watch) plat_event_wait_ns(&H.ev, (uint64_t)HR_PERIOD_MS * 1000000u);
        else plat_event_wait(&H.ev);
        watch |= (uint64_t)plat_xchg64(&H.types, 0);
        plat_mutex_lock(&H.lock);
        const VkCtx *c = H.stop ? NULL : vk_ctx();
        if (c && pressure_pause(c, &resume_at)) c = NULL;
        // Once per background check, never per draw. The GPU's heap budget can
        // exceed spare physical RAM, especially when an integrated GPU shares it.
        float used_mb = -1, total_mb = -1, proc_mb;
        if (c) plat_mem_info(&used_mb, &total_mb, &proc_mb);
        // Host-visible types are left out only on a discrete GPU: on an integrated one (the Steam Deck, Intel) nearly
        // every type is host-visible, and its render-thread allocations would wait for new blocks again; not measured there.
        int skip_hv = c && c->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        for (uint32_t t = 0; c && t < c->mem_props.memoryTypeCount && t < 64; t++)
            if (watch >> t & 1 && !(skip_hv && c->mem_props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
                // Charge a newly allocated block against this check's reading,
                // so several types cannot all spend the same available memory.
                used_mb += (float)(top_up(c, t, used_mb, total_mb) / 1048576.0);
        int stop = H.stop;
        if (stop && (c = vk_ctx()))
            for (uint32_t t = 0; t < 64; t++) drop_anchor(c, t);
        plat_mutex_unlock(&H.lock);
        if (stop) return;
    }
}

// Before the allocator is destroyed: waits for a running top-up, frees the anchors, and the thread allocates no more.
// The thread is joined, so a start after this one gets a thread of its own.
void vk_headroom_stop(void) {
    if (!H.started) return;
    plat_mutex_lock(&H.lock);
    H.stop = 1;
    const VkCtx *c = vk_ctx();
    for (uint32_t t = 0; c && t < 64; t++) drop_anchor(c, t);
    plat_mutex_unlock(&H.lock);
    plat_event_set(&H.ev);
    plat_thread_join(H.thread);
    H.thread = NULL;
    H.started = 0;
}

// The worker may still be allocating. Don't wait behind it or consume its trim
// request here: it must still observe the request and pause its next top-up.
void vk_headroom_try_release(const VkCtx *c) {
    if (!H.inited || !plat_mutex_trylock(&H.lock)) return;
    for (uint32_t t = 0; t < 64; ++t) drop_anchor(c, t);
    plat_mutex_unlock(&H.lock);
}

void vk_headroom_start(void) {
    if (!H.on || H.started) return;
    if (!H.inited) {
        plat_mutex_init(&H.lock);
        plat_event_init(&H.ev, 0, 0);
        H.inited = 1;
    }
    H.stop = 0;
    H.tid = 0;
    H.types = 0;
    H.thread = plat_thread_new(headroom_main, NULL, "vk headroom");
    if (!H.thread) {
        H.on = 0;
        rt_log("vk: headroom: no thread, new VMA blocks stay on the allocating thread");
        return;
    }
    H.started = 1;
    rt_log("vk: headroom: the next VMA block of each memory type in use is allocated on a background thread "
           "(XC2_VRAM_HEADROOM=0 turns it off)");
}
