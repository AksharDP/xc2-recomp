// Physical-memory guard for optional VMA allocations (vk_headroom.c headroom_main).
#pragma once
#include <math.h>
#include <stdint.h>

static inline int vk_headroom_system_room(float used_mb, float total_mb, uint64_t block) {
    // Unknown or inconsistent readings cannot justify speculative allocation.
    if (!isfinite(used_mb) || !isfinite(total_mb) || used_mb < 0 || total_mb <= 0 || used_mb > total_mb) return 0;
    double reserve_mb = total_mb * 0.20;
    if (reserve_mb < 1024.0) reserve_mb = 1024.0;
    // Leave two blocks for actual demand as well as physical RAM for the OS.
    return (double)total_mb - used_mb >= reserve_mb + (double)block / 1048576.0 * 2.0;
}
