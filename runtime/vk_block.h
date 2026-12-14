#pragma once
#include "block_mib.h"
#include "vk.h"

// Choose once at device creation so the headroom worker and allocator agree
// until restart, including when the user edits the setting during play.
static inline VkDeviceSize vk_large_heap_block(const char *value, int compact) {
    int mib = block_mib(value);
    if (mib) return (VkDeviceSize)mib << 20;
    return compact ? VK_COMPACT_BLOCK_BYTES : 0;
}
