// The motion thread owns this estimate. No calibration data is saved to disk.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

enum { GYRO_WINDOW = 64 };
typedef struct {
    uint32_t device;
    uint64_t last;
    unsigned count, next;
    double samples[GYRO_WINDOW][6];  // acceleration in G, then angular velocity in rad/s
    double bias[3], rest, learning;
    int settled;
} GyroDrift;

// Require stable readings along all six axes for a full window (about 256 ms at 250 Hz).
static inline int gyro_stationary(const GyroDrift *d, double delta[3], double *peak) {
    double sum[6] = {0};
    for (int axis = 0; axis < 6; ++axis) {
        double lo = d->samples[0][axis], hi = lo;
        for (int i = 0; i < GYRO_WINDOW; ++i) {
            double x = d->samples[i][axis];
            if (x < lo) lo = x;
            if (x > hi) hi = x;
            sum[axis] += x;
        }
        if (hi - lo >= (axis < 3 ? 0.03 : 0.04)) return 0;
    }
    double gravity = 0;
    *peak = 0;
    for (int i = 0; i < 3; ++i) {
        double a = sum[i] / GYRO_WINDOW;
        gravity += a * a;
        delta[i] = sum[i + 3] / GYRO_WINDOW - d->bias[i];
        if (fabs(delta[i]) > *peak) *peak = fabs(delta[i]);
    }
    return gravity > 0.75 * 0.75 && gravity < 1.25 * 1.25 && *peak < (d->settled ? 0.05 : 0.1);
}

// Return zero for a missing device or invalid data so it never poisons the fused orientation.
static inline int gyro_correct(GyroDrift *d, uint32_t device, uint64_t now, const double acc[3], double rate[3]) {
    if (device != d->device || now <= d->last || now - d->last > 200000000ull) {
        memset(d, 0, sizeof *d);
        d->device = device;
    }
    double dt = d->last ? (now - d->last) * 1e-9 : 0;
    d->last = now;
    if (!device) return 0;
    if (dt > 0.05) d->count = 0;
    for (int i = 0; i < 3; ++i) {
        if (!isfinite(acc[i]) || !isfinite(rate[i])) {
            d->count = 0;
            d->rest = d->learning = 0;
            return 0;
        }
        d->samples[d->next][i] = acc[i];
        d->samples[d->next][i + 3] = rate[i];
    }
    d->next = (d->next + 1) % GYRO_WINDOW;
    if (d->count < GYRO_WINDOW) ++d->count;
    double delta[3], peak;
    if (d->count < GYRO_WINDOW || !gyro_stationary(d, delta, &peak)) {
        d->rest = d->learning = 0;
    } else if ((d->rest += dt) >= 0.5) {
        // Acquire quickly on a table, then follow temperature changes slowly.
        double weight = dt / (d->settled ? 30.0 : 0.25);
        for (int i = 0; i < 3; ++i) {
            double b = d->bias[i] + weight * delta[i];
            d->bias[i] = b < -0.3 ? -0.3 : b > 0.3 ? 0.3 : b;
        }
        d->learning += dt;
        if (d->learning >= 1.5 && peak < 0.01) d->settled = 1;
    }
    for (int i = 0; i < 3; ++i) rate[i] -= d->bias[i];
    return 1;
}
