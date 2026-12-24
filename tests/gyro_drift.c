// cc -std=c11 tests/gyro_drift.c -lm -o gyro-drift
#include "../runtime/gyro_drift.h"
#include <assert.h>
#include <stdio.h>

static const double down[] = {0, 0, -1};
static uint64_t now;

static int sample(GyroDrift *d, unsigned pad, const double a[3], double g[3]) {
    now += 4000000;
    return gyro_correct(d, pad, now, a, g);
}

static void learn(GyroDrift *d, unsigned pad) {
    for (int i = 0; i < 750; ++i) {
        double noise = i % 2 ? 0.004 : -0.004;
        double g[] = {0.02 + noise, -0.01, 0.04};
        sample(d, pad, down, g);
        if (i < 180) assert(g[2] == 0.04);
        if (i == 749) {
            assert(d->settled);
            assert(fabs(g[0] - noise) < 0.0001 && fabs(g[1]) < 0.0001 && fabs(g[2]) < 0.0001);
        }
    }
}

int main(void) {
    GyroDrift d = {0};
    for (int mode = 0; mode < 5; ++mode) {
        for (int i = 0; i < 1000; ++i) {
            double a[] = {0, 0, -1}, g[] = {0, 0, 0.02};
            if (mode == 0) g[2] = 0.2;
            if (mode == 1) g[1] = i % 2 ? 0.03 : -0.03;
            if (mode == 2) a[0] = i % 2 ? 0.02 : -0.02;
            if (mode == 3) a[2] = 0;
            if (mode == 4) a[2] = -1.4;
            double before[3];
            memcpy(before, g, sizeof g);
            sample(&d, mode + 1, a, g);
            assert(!memcmp(before, g, sizeof g) && !d.settled);
        }
    }
    learn(&d, 6);
    double saved = d.bias[2];
    for (int i = 0; i < 500; ++i) {
        double turn[] = {0.02, -0.01, 0.40};
        sample(&d, 6, down, turn);
        assert(fabs(turn[2] - 0.36) < 0.0001 && d.bias[2] == saved);
    }
    double slow[] = {0.02, -0.01, 0.041};
    sample(&d, 6, down, slow);
    assert(fabs(slow[2] - 0.001) < 0.0001);
    double replaced[] = {0, 0, -0.03};
    sample(&d, 7, down, replaced);
    assert(!d.settled && replaced[2] == -0.03);
    learn(&d, 7);
    now += 250000000;
    sample(&d, 7, down, replaced);
    assert(!d.settled && replaced[2] == -0.03);
    double invalid[] = {0, NAN, 0};
    assert(!sample(&d, 7, down, invalid));
    assert(!d.count && isfinite(d.bias[1]));
    learn(&d, 7);
    puts("Gyro drift checks passed");
}
