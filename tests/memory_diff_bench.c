// Synthetic comparison benchmark; see docs/memory-writeback-performance.md.
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include "memory_diff.h"
static volatile size_t sink;
__attribute__((noinline)) static size_t baseline(uint8_t *dst, const uint8_t *src, const uint8_t *snap, size_t size) {
    size_t diff = 0;
    for (size_t k = 0; k < size;) {
        if (k + 8 <= size && !memcmp(src + k, snap + k, 8)) { k += 8; continue; }
        if (src[k] == snap[k]) { k++; continue; }
        size_t j = k;
        while (j < size && src[j] != snap[j]) j++;
        memcpy(dst + k, src + k, j - k);
        diff += j - k;
        k = j;
    }
    return diff;
}
__attribute__((noinline)) static size_t candidate(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n) {
    return memory_copy_changed(d, a, b, n);
}
typedef size_t (*Fn)(uint8_t *, const uint8_t *, const uint8_t *, size_t);
static double run(Fn fn, uint8_t *d, uint8_t *a, uint8_t *b, size_t n) {
    clock_t start = clock();
    for (int i = 0; i < 100; i++) sink += fn(d, a, b, n);
    return 1000.0 * (clock() - start) / CLOCKS_PER_SEC;
}
int main(void) {
    size_t n = 4 << 20;
    uint8_t *a = malloc(n), *b = malloc(n), *d = malloc(n);
    if (!a || !b || !d) return 2;
    for (int mode = 0; mode < 5; mode++) {
        memset(a, 0, n); memset(b, 0, n); memset(d, 7, n);
        for (size_t i = 0; i < n; i++)
            if ((mode == 1 && i % 4096 == 0) || (mode == 2 && i % 64 < 10) ||
                (mode == 3 && i % 2 == 0) || mode == 4) a[i] = 1;
        for (int round = 0; round < 4; round++) {
            double base, cand;
            if (round & 1) cand = run(candidate,d,a,b,n), base = run(baseline,d,a,b,n);
            else base = run(baseline,d,a,b,n), cand = run(candidate,d,a,b,n);
            printf("%d %d %.3f %.3f\n",mode,round,base,cand);
        }
    }
    free(a); free(b); free(d);
}
