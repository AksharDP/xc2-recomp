#include <stdarg.h>
// Include the implementation so static helpers follow the production code.
#include "../runtime/vk_memory.c"
int callcap_level;
unsigned rt_trace;
volatile int vk_capture_on;
_Noreturn void fixture_unexpected(void) {
    fputs("unexpected external service\n", stderr);
    exit(91);
}
void vk_texture_jobs_wait(void) {}
static VkCtx ctx;
static VkBuffer in_flight;
// The fake queue retains uses until QueueWaitIdle, even after host recording ends.
static int waits, copies, destroys;
static int thaws;
static const uint8_t *thaw_guest;
VkCtx *vk_ctx(void) { return &ctx; }
_Noreturn void rt_fatal(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    exit(90);
}
void rt_log(const char *fmt, ...) { (void)fmt; }
// Recording finishes before finalization, as required by the backend drain.
// The fixture is single-threaded; GPU progress is modeled independently below.
void plat_mutex_lock(PlatMutex *p) { (void)p; }
void plat_mutex_unlock(PlatMutex *p) { (void)p; }
void plat_mutex_lock_shared(PlatMutex *p) { (void)p; }
void plat_mutex_unlock_shared(PlatMutex *p) { (void)p; }
void plat_rmutex_lock(PlatRMutex *p) { (void)p; }
void plat_rmutex_unlock(PlatRMutex *p) { (void)p; }
void plat_mutex_init(PlatMutex *p) { (void)p; }
void plat_once(PlatOnce *o, void (*fn)(void *), void *a) {
    if (!o->state) {
        o->state = 1;
        fn(a);
    }
}
uint64_t vk_sync_fence_done(void) { return 0; }
uint64_t vk_sync_issued(void) { return 1; }
int vk_sync_fence_wait(uint64_t x, uint64_t y) {
    (void)x;
    (void)y;
    return 1;
}
void vk_texture_range_gone(uint64_t a, uint64_t b, VmaAllocation c) {
    (void)a;
    (void)b;
    (void)c;
}
void mem_thaw(uint64_t a, uint64_t b) {
    (void)a;
    (void)b;
    thaws++;
    if (thaw_guest)
        for (int i = 0; i < 129; i++)
            if (thaw_guest[i] != 0xa5) {
                fputs("write-back stored before thawing\n", stderr);
                exit(45);
            }
}
void vk_queue_lock(void) {}
void vk_queue_unlock(void) {}
void vk_completion_add(uint64_t f, void (*cb)(void *), void *a) {
    (void)f;
    (void)cb;
    (void)a;
}
VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n,
                                           const VkBufferCopy *r) {
    (void)cb;
    (void)src;
    (void)n;
    (void)r;
    copies++;
    in_flight = dst;
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue q) {
    (void)q;
    waits++;
    in_flight = VK_NULL_HANDLE;
    return VK_SUCCESS;
}
void vmaDestroyBuffer(VmaAllocator a, VkBuffer b, VmaAllocation c) {
    (void)a;
    (void)c;
    destroys++;
    if (b == in_flight) {
        fprintf(stderr, "destroyed in-flight capture destination\n");
        exit(42);
    }
}
VkResult vmaInvalidateAllocation(VmaAllocator a, VmaAllocation b, VkDeviceSize c, VkDeviceSize d) {
    (void)a; (void)b; (void)c; (void)d;
    return VK_SUCCESS;
}
static int mirror_writeback(int changed) {
    _Alignas(4096) uint8_t guest[129], before[129] = {0}, after[129] = {0}, expected[129];
    memset(guest, 0xa5, sizeof guest);
    memcpy(expected, guest, sizeof guest);
    // One fully changed vector, one partial vector and the tail byte.
    int count = 0;
    if (changed)
        for (int i = 0; i < 129; i++)
            if (i < 16 || i == 32 || i == 128) after[i] = expected[i] = 1, count++;
    WbJob *j = calloc(1, sizeof *j);
    if (!j) return 92;
    j->bufs = calloc(2, sizeof *j->bufs);
    j->before = calloc(2, sizeof *j->before);
    j->after = calloc(1, sizeof *j->after);
    if (!j->bufs || !j->before || !j->after) return 92;
    uint64_t lo = (uintptr_t)guest;
    j->nbufs = 2, j->nbefore = 2, j->nafter = 1, j->fence = 7;
    j->bufs[0] = (WbBuf){.map = before, .buf = (VkBuffer)(uintptr_t)1};
    j->bufs[1] = (WbBuf){.map = after, .buf = (VkBuffer)(uintptr_t)2};
    // Out of order to exercise runtime/vk_memory.c wb_done's sorting and piece offsets too.
    j->before[0] = (WbPiece){lo+64,lo+129,64,0};
    j->before[1] = (WbPiece){lo,lo+64,0,0};
    j->after[0] = (WbPiece){lo,lo+129,0,1};
    thaw_guest = guest;
    wb_done(j);
    if (memcmp(guest,expected,sizeof guest) || thaws != changed || destroys != 2 ||
        m_wb_changed != count || m_wb_kept != 129-count || m_wb_redo != 1 ||
        nwredo != 1 || wredo[0].fence != 7) {
        fputs("mirror write-back corrupted CPU bytes, thaw timing or accounting\n", stderr);
        return 46;
    }
    free(wredo);
    return 0;
}
static int compact;
int cfg_compact(void) { return compact; }

static StageArena *arena_of_size(uint64_t size) {
    StageArena *a = calloc(1, sizeof *a);
    if (!a) exit(90);
    a->buf = (VkBuffer)a;
    a->size = size;
    return a;
}

static int stage_cache(int constrained) {
    compact = constrained;
    const uint64_t mib = 1ull << 20;
    for (int i = 0; i < 16; ++i) stage_done(arena_of_size(8 * mib));
    uint64_t retained = 0;
    for (StageArena *a = stage_free; a; a = a->next) retained += a->size;
    fprintf(stderr, "idle mirror staging: %llu MiB\n", (unsigned long long)(retained / mib));
    if (retained != (compact ? 16 : 128) * mib || stage_nfree + destroys != 16) return 51;
    StageArena *active = stage_get(7 * mib);
    if (!active || active->size != 8 * mib) return 52;
    in_flight = active->buf;
    stage_done(arena_of_size(8 * mib));
    int count = stage_nfree, dropped = destroys;
    stage_done(arena_of_size(64 * mib));
    if (count != (compact ? 2 : 16) || stage_nfree != count || destroys != dropped + 1) return 53;
    in_flight = VK_NULL_HANDLE;
    stage_done(active);
    if (stage_nfree != count || destroys != dropped + 2) return 54;
    while (stage_nfree) free(stage_get(1));
    if (compact) {
        stage_done(arena_of_size(64 * mib));
        if (stage_nfree || destroys != dropped + 3) return 55;
        stage_done(arena_of_size(16 * mib));
        if (stage_nfree != 1) return 56;
        free(stage_get(1));
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    if (!strcmp(argv[1], "compact-cache")) return stage_cache(1);
    if (!strcmp(argv[1], "desktop-cache")) return stage_cache(0);
    if (!strcmp(argv[1], "mirror-changed")) return mirror_writeback(1);
    if (!strcmp(argv[1], "mirror-unchanged")) return mirror_writeback(0);
    int staged = !strcmp(argv[1], "staged");
    int live = !strcmp(argv[1], "live");
    _Alignas(4096) uint8_t guest[4096] = {0}, shadow[4096] = {0};
    uint8_t arena[32] = {0};
    memset(guest, 0x5a, sizeof guest);
    pool_t key = {.mem = guest, .size = sizeof guest};
    PoolRec *r = calloc(1, sizeof *r);
    r->key = &key;
    r->kind = POOL_IMPORT;
    r->lo = (uintptr_t)guest;
    r->size = sizeof guest;
    r->import_lo = r->lo;
    r->import_hi = r->lo + r->size;
    r->smap = shadow;
    r->salloc = (VmaAllocation)(uintptr_t)3;
    r->buf = (VkBuffer)(uintptr_t)2;
    index_put(r);
    s_live_n = 1;
    s_live_bytes = sizeof guest;
    // This models a capture of an unrelated pool, with no call to resolve_locked.
    if (staged || live) {
        StageArena st = {.buf = (VkBuffer)(uintptr_t)1, .map = arena, .size = 32};
        CRange range = {r, 0, 32, live ? CAP_LIVE : 0};
        MCap cap = {.shadow = 1, .st = &st, .c = &range, .n = 1};
        apply_shadow((VkCommandBuffer)(uintptr_t)4, &cap, 1);
        if (live && memcmp(guest, shadow, 32)) {
            fputs("live capture did not copy the CPU bytes\n", stderr);
            return 44;
        }
    }
    // The backend has drained recording/submission before entering the finalizer.
    // Its hidden copy can still be in flight on the fake GPU.
    vk_pool_fini(&key);
    if (destroys != 1 || waits != staged || copies != staged) {
        fprintf(stderr, "wrong counts %d %d %d\n", destroys, waits, copies);
        return 43;
    }
    return 0;
}
