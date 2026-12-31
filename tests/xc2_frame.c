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

static void check_output_sizes(void) {
    const unsigned presets[][2] = {{426, 240}, {512, 288}, {640, 360}, {768, 432}, {854, 480},
                                   {960, 540}, {1024, 576}, {1152, 648}, {1280, 720}, {7680, 4320}};
    for (unsigned i = 0; i < sizeof presets / sizeof *presets; i++) {
        char value[32];
        unsigned w = 0, h = 0;
        snprintf(value, sizeof value, "%ux%u", presets[i][0], presets[i][1]);
        assert(xc2_frame_size(value, &w, &h));
        assert(w == presets[i][0] && h == presets[i][1]);
    }
    const char *invalid[] = {NULL, "", "425x240", "426x239", "0x0", "800x", "640x360x", "7681x4320",
                             "7680x4321", "4294967722x240", "426x4294967536"};
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; i++) {
        unsigned w = 1280, h = 720;
        assert(!xc2_frame_size(invalid[i], &w, &h));
        assert(w == 1280 && h == 720);
    }
}

static void check_ui_widths(void) {
    // Within a row of 16:9 the interface keeps its full 1280; other shapes follow the frame.
    const unsigned sizes[][3] = {{426, 240, 1280}, {568, 320, 1280}, {852, 480, 1280}, {512, 288, 1280}, {854, 480, 1281},
                                 {1280, 720, 1280}, {3040, 1710, 1280}, {1280, 800, 1152}, {640, 480, 960},
                                 {2560, 1080, 1707}, {3840, 1080, 2560}};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++)
        assert(xc2_frame_ui_width(sizes[i][0], sizes[i][1]) == sizes[i][2]);
}

int main(void) {
    check_output_sizes();
    check_ui_widths();
    check(426, 240, 200, 852, 480);
    check(640, 360, 150, 960, 540);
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
    for (unsigned w = 426; w <= 7680; w += 26)
        for (unsigned h = 240; h <= 4320 && w * h <= max_pixels; h += 14)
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
