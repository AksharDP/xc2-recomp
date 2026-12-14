#pragma once
#include <stdlib.h>
#include "vk.h"

// Choose once at device creation so the headroom worker and allocator agree
// until restart, including when the user edits the setting during play.
static inline VkDeviceSize vk_large_heap_block(const char *value, int compact) {
    if (value) {
        char *end;
        long mib = strtol(value, &end, 10);
        if (!*end && mib > 0 && mib <= 1024) return (VkDeviceSize)mib << 20;
    }
    return compact ? VK_COMPACT_BLOCK_BYTES : 0;
}
