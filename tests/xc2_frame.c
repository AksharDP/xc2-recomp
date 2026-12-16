// clang -std=c11 tests/xc2_frame.c -o xc2_frame
#include <assert.h>
#include <stdio.h>
#include "../runtime/xc2_frame.h"

// 1080 MiB maximum growth, 232 MiB per extra 720p frame of graphics targets.
static const unsigned max_pixels = 1280u * 720 * (232 + 1080) / 232;

static void check(unsigned w, unsigned h, unsigned pct, unsigned want_w, unsigned want_h) {
    xc2_supersample(&w, &h, pct, max_pixels);
    if (w != want_w || h != want_h) fprintf(stderr, "got %ux%u, expected %ux%u\n", w, h, want_w, want_h);
    assert(w == want_w && h == want_h);
}

int main(void) {
    check(1280, 720, 125, 1600, 900);
    check(1280, 720, 150, 1920, 1080);
    check(1280, 720, 200, 2560, 1440);
    check(1920, 1080, 200, 3040, 1710);
    check(3040, 1710, 200, 3040, 1710);
    check(2560, 1080, 150, 3456, 1458);
    check(7680, 360, 200, 7680, 360);
    check(640, 4320, 200, 640, 4320);
    check(1366, 768, 150, 1366, 768);   // no larger even multiple at this scale
    unsigned cases = 0;
    for (unsigned w = 640; w <= 7680; w += 26)
        for (unsigned h = 360; h <= 4320 && w * h <= max_pixels; h += 14)
            for (unsigned pct = 125; pct <= 200; pct += 25) {
                unsigned a = w, b = h;
                xc2_supersample(&a, &b, pct, max_pixels);
                assert(a % 2 == 0 && b % 2 == 0 && a * h == w * b);
                assert(a >= w && b >= h && a * 100 <= w * pct && b * 100 <= h * pct);
                assert(a <= 7680 && b <= 4320 && a * b <= max_pixels);
                // The next even multiple must exceed at least one limit.
                unsigned g = xc2_frame_gcd(w, h);
                unsigned next_w = a + 2 * (w / g), next_h = b + 2 * (h / g);
                assert(next_w * 100 > w * pct || next_w > 7680 || next_h > 4320 ||
                       next_w * next_h > max_pixels);
                cases++;
            }
    printf("XC2 frame limits passed for %u cases\n", cases);
}
