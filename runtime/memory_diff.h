// Copy only bytes changed by the GPU since the before image was captured. The
// destination can contain newer CPU writes in every unchanged byte.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <emmintrin.h>

static inline size_t memory_copy_changed(uint8_t *dst, const uint8_t *after,
                                         const uint8_t *before, size_t size) {
    size_t changed = 0;
    size_t k = 0;
    // SSE2 is part of the x86-64 baseline, including the v2 build. Compare a
    // whole vector, but store only lanes that changed: a read/merge/full store
    // could overwrite a concurrent CPU write to an unchanged destination byte.
    for (; size - k >= 16; k += 16) {
        __m128i a = _mm_loadu_si128((const __m128i *)(after + k));
        __m128i b = _mm_loadu_si128((const __m128i *)(before + k));
        unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(a, b)) ^ 0xffffu;
        if (mask == 0xffffu) {
            _mm_storeu_si128((__m128i *)(dst + k), a);
            changed += 16;
        } else {
            while (mask) {
                unsigned bit = (unsigned)__builtin_ctz(mask);
                dst[k + bit] = after[k + bit];
                mask &= mask - 1;
                changed++;
            }
        }
    }
    for (; k < size; k++)
        if (after[k] != before[k]) dst[k] = after[k], changed++;
    return changed;
}
