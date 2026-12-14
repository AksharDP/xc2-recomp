#pragma once
#include <stdint.h>

// The failing allocator may hold guest locks. Let each renderer owner reclaim
// memory on its own thread, without acquiring renderer locks on the caller.
enum { TRIM_TEXTURES = 1, TRIM_HEADROOM = 2 };
extern uint32_t mem_trim_pending;

static inline void mem_request_trim(void) {
    __atomic_store_n(&mem_trim_pending, TRIM_TEXTURES | TRIM_HEADROOM, __ATOMIC_RELEASE);
}

static inline int mem_take_trim(uint32_t bit) {
    if (!(__atomic_load_n(&mem_trim_pending, __ATOMIC_ACQUIRE) & bit)) return 0;
    return (__atomic_fetch_and(&mem_trim_pending, ~bit, __ATOMIC_ACQ_REL) & bit) != 0;
}
