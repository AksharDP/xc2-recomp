// clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iruntime tests/frame_guard_timing.c -o /tmp/guard
#include <assert.h>
#include "host.h"
#undef VW  // nvn_api_obj.c uses this name for a texture view
#include "../runtime/nvn_api_obj.c"

static uint64_t now = 1, elapsed, done;
static int waits, reached, snapshot;

uint64_t kern_now_ns(void) { return now; }
uint64_t perf_begin(void) { return now; }
void perf_end(int kind, uint64_t start) {
    assert(kind == PERF_FENCE);
    elapsed += now - start;
}

// Like vk_sync_fence_wait, the backend accounts for the wait even on timeout.
static int wait_for_frame(uint64_t value, uint64_t timeout) {
    assert(value == 7 && timeout == 200000000);
    ++waits;
    uint64_t start = perf_begin();
    now += reached ? 12000000 : timeout;
    perf_end(PERF_FENCE, start);
    return reached;
}
static uint64_t completed(void) { return done; }
const GfxBackend *gfx_backend(void) {
    static const GfxBackend backend = {.fence_done = completed, .fence_wait = wait_for_frame};
    return &backend;
}
const RtConfig *rt_config(void) {
    static const RtConfig config = {.gpu = "vulkan"};
    return &config;
}
const char *cfg_value(const char *name) { return "auto"; }
int nvn_reads_snapshot(void) { return snapshot; }
int kern_core_away(void) { return 0; }
void kern_core_back(int *away) {}
void rt_log(const char *fmt, ...) {}
void plat_yield(void) { abort(); }
void plat_sleep_ms(uint32_t ms) { abort(); }
void gfx_present_wait_blit(uint64_t seq) { abort(); }

static void acquire(int expected_waits, uint64_t expected_ns) {
    win_t window = {0};
    int index = -1;
    Cpu c = {0};
    c.x[0] = (uintptr_t)&window;
    c.x[2] = (uintptr_t)&index;
    waits = elapsed = 0;
    nvn_impl_nvnWindowAcquireTexture(&c);
    assert(index == 0 && waits == expected_waits);
    assert(elapsed == expected_ns);
}

int main(void) {
    acquire(0, 0);
    frame_fence = 7;
    reached = 1;
    acquire(1, 12000000);
    reached = 0;
    acquire(1, 200000000);
    done = 7;
    acquire(0, 0);
    done = 0;
    snapshot = 1;
    acquire(0, 0);
    return 0;
}
