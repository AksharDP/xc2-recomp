// Exercise the production CPU snapshot allocator. Count its live malloc bytes,
// including rounded capacity and the production header, without a Vulkan device.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static size_t fixture_live_bytes, fixture_live_blocks, fixture_allocations;
static int fail_next;
typedef union { max_align_t alignment; size_t bytes; } Allocation;
static void *counted_malloc(size_t n) {
    if (fail_next) { fail_next = 0; return NULL; }
    Allocation *p = malloc(sizeof *p + n);
    if (!p) return NULL;
    p->bytes = n;
    fixture_live_bytes += n;
    fixture_live_blocks++;
    fixture_allocations++;
    return p + 1;
}
static void counted_free(void *p) {
    if (!p) return;
    Allocation *a = (Allocation *)p - 1;
    fixture_live_bytes -= a->bytes;
    fixture_live_blocks--;
    free(a);
}
#define malloc counted_malloc
#define free counted_free
#include "../runtime/vk_memory.c"
#undef malloc
#undef free

_Noreturn void fixture_unexpected(void) { exit(91); }
int callcap_level;
unsigned rt_trace;
volatile int vk_capture_on;
static VkCtx fixture_context;
VkCtx *vk_ctx(void) { return &fixture_context; }
void vk_queue_lock(void) {}
void vk_queue_unlock(void) {}
VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice device) { (void)device; return VK_SUCCESS; }
// No timeline here: nothing has completed. vk_mem_shutdown's collect_locked reads it after it marks every dead
// resource done (tl 0), so 0 still frees them.
uint64_t vk_sync_fence_done(void) { return 0; }
void vk_texture_shutdown(void) {}
void plat_rmutex_lock(PlatRMutex *p) { (void)p; }
void plat_rmutex_unlock(PlatRMutex *p) { (void)p; }
void plat_once(PlatOnce *o, void (*fn)(void *), void *arg) { (void)fn; (void)arg; o->state = 1; }
_Noreturn void rt_fatal(const char *format, ...) { (void)format; exit(90); }
void rt_log(const char *format, ...) { (void)format; }
// These tests run serially; production retains the same cache mutex as before.
void plat_mutex_lock(PlatMutex *p) { (void)p; }
void plat_mutex_unlock(PlatMutex *p) { (void)p; }
static void check(int ok, const char *message) {
    if (!ok) {
        fprintf(stderr, "%s (live=%zu bytes, %zu blocks, fixture_allocations=%zu)\n",
                message, fixture_live_bytes, fixture_live_blocks, fixture_allocations);
        exit(42);
    }
}
static uint8_t *take(size_t n, int tag) {
    uint8_t *p = snap_alloc(n);
    check(p != NULL, "snapshot allocation failed");
    memset(p, tag, n);
    return p;
}
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const size_t mib = 1u << 20;
    uint8_t *p[80];
    if (!strcmp(argv[1], "gpu-pool")) {
        uint64_t addresses[] = {RT_GPU_VA_BASE, RT_GPU_VA_BASE + RT_GPU_VA_SIZE - 4096};
        for (int i = 0; i < 2; ++i) {
            uint64_t addr = addresses[i];
            uint32_t old = pool_chunk_of(addr), low = pool_chunk_of(0);
            pool_gen_bump_range(addr, addr + 4096);
            check(pool_chunk_of(addr) != old, "GPU-only pool retained a stale resolve generation");
            check(pool_chunk_of(0) == low, "GPU-only pool invalidated unrelated low memory");
        }
    } else if (!strcmp(argv[1], "burst")) {
        for (int i = 0; i < 24; i++) p[i] = take(mib, i);
        for (int i = 0; i < 24; i++) snap_release(p[i]);
        check(fixture_live_bytes <= 16 * mib, "idle byte budget exceeded");
    } else if (!strcmp(argv[1], "small")) {
        for (int i = 0; i < 80; i++) p[i] = take(16, i);
        for (int i = 0; i < 80; i++) snap_release(p[i]);
        check(fixture_live_blocks <= 32, "idle block count exceeded");
    } else if (!strcmp(argv[1], "oversized")) {
        snap_release(take(16 * mib + 1, 7));
        check(fixture_live_bytes == 0, "oversized idle buffer retained");
    } else if (!strcmp(argv[1], "mixed")) {
        for (int i = 0; i < 80; i++) p[i] = take(1u << (4 + i % 17), i);
        for (int i = 0; i < 80; i++) snap_release(p[i]);
        check(fixture_live_bytes <= 16 * mib && fixture_live_blocks <= 32, "mixed cache exceeds budget");
    } else if (!strcmp(argv[1], "reuse")) {
        p[0] = take(mib, 1);
        snap_release(p[0]);
        for (int i = 0; i < 100; i++) {
            p[1] = take(mib, 2);
            check(p[1] == p[0], "warm block was not reused");
            snap_release(p[1]);
        }
        check(fixture_allocations == 1, "warm reuse allocates again");
    } else if (!strcmp(argv[1], "active")) {
        // A cache budget must never discard or reject snapshots still in use.
        for (int i = 0; i < 24; i++) p[i] = take(mib, i);
        for (int i = 0; i < 24; i++)
            check(p[i][0] == i && p[i][mib - 1] == i, "active snapshot changed");
        check(fixture_live_bytes > 16 * mib, "active snapshots were limited");
    } else if (!strcmp(argv[1], "drain")) {
        snap_release(take(mib, 5));
        SRange pending = {.snap = take(mib, 7)};
        spend = &pending;
        nspend = 1;
        vk_mem_shutdown();
        check(fixture_live_bytes == 0 && fixture_live_blocks == 0, "shutdown retained idle or pending snapshots");
#ifdef SNAP_CACHE_BYTES
        snap_clear();
        check(fixture_live_bytes == 0 && fixture_live_blocks == 0, "cache not drained");
        snap_clear();
        snap_release(take(mib, 6));
        check(fixture_live_bytes == mib + 16, "cache cannot be reused after drain");
        snap_clear();
        check(fixture_live_bytes == 0, "second drain leaked");
#endif
    } else if (!strcmp(argv[1], "invalid")) {
        check(snap_alloc(UINT64_MAX) == NULL, "unrepresentable size accepted");
    } else if (!strcmp(argv[1], "boundary")) {
        snap_release(take(16 * mib, 8));
        check(fixture_live_bytes == 0, "rounded capacity plus header exceeds byte budget");
    } else if (!strcmp(argv[1], "checkout")) {
        for (int i = 0; i < 15; i++) p[i] = take(mib, i);
        for (int i = 0; i < 15; i++) snap_release(p[i]);
        p[0] = take(mib, 4);
        p[1] = take(mib / 2, 5);
        snap_release(p[1]);
        snap_release(p[0]);
        check(fixture_live_blocks == 16 && fixture_live_bytes == 15 * mib + mib / 2 + 16 * 16,
              "checked-out bytes did not make room for another class");
    } else if (!strcmp(argv[1], "failure")) {
        snap_release(take(16, 9));
        fail_next = 1;
        check(snap_alloc(mib) == NULL, "malloc failure was not propagated");
        p[0] = take(16, 10);
        check(fixture_allocations == 1, "failed allocation changed the existing cache");
        snap_release(p[0]);
    } else return 2;
    printf("%s: retained %zu bytes in %zu blocks, %zu malloc calls\n",
           argv[1], fixture_live_bytes, fixture_live_blocks, fixture_allocations);
    return 0;
}
