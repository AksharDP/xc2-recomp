// Manual calibration uses raw Switch-frame samples, before automatic drift correction.
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned count;
    uint64_t start, last;
    double sum[3], low[6], high[6];
} GyroMeasure;

// Ignore the button press for half a second, then average a second of fresh reports.
// Leave the previous correction intact if the controller moves or sampling stalls.
static inline int gyro_measure(GyroMeasure *m, const double acc[3], const double rate[3],
                               uint64_t now, double result[3]) {
    if (now < m->last || now - m->last > 200000000ull || now - m->start > 5000000000ull) return -1;
    m->last = now;
    if (now - m->start <= 500000000ull) return 0;
    ++m->count;
    double gravity = 0;
    for (int i = 0; i < 6; ++i) {
        double x = i < 3 ? acc[i] : rate[i - 3];
        if (!isfinite(x)) return -1;
        if (m->count == 1 || x < m->low[i]) m->low[i] = x;
        if (m->count == 1 || x > m->high[i]) m->high[i] = x;
        if (m->high[i] - m->low[i] > (i < 3 ? 0.06 : 0.08)) return -1;
        if (i < 3) gravity += x * x;
        else m->sum[i - 3] += x;
    }
    if (gravity < 0.75 * 0.75 || gravity > 1.25 * 1.25) return -1;
    if (now - m->start < 1500000000ull || m->count < 32) return 0;
    for (int i = 0; i < 3; ++i) if (fabs(m->sum[i]) > m->count * 0.3) return -1;
    for (int i = 0; i < 3; ++i) result[i] = m->sum[i] / m->count;
    return 1;
}

// A single setting prevents a save between axes. Integer microradians/s are locale independent.
static inline void gyro_encode(char record[64], uint64_t key, const double bias[3]) {
    snprintf(record, 64, "%016llx:%ld:%ld:%ld", (unsigned long long)key,
             lround(bias[0] * 1e6), lround(bias[1] * 1e6), lround(bias[2] * 1e6));
}

static inline int gyro_decode(const char *record, uint64_t key, double bias[3]) {
    char prefix[18];
    snprintf(prefix, sizeof prefix, "%016llx:", (unsigned long long)key);
    if (!record || strncmp(record, prefix, 17)) return 0;
    const char *p = record + 17;
    double values[3];
    for (int i = 0; i < 3; ++i) {
        char *end;
        long n = strtol(p, &end, 10);
        if (end == p || n < -300000 || n > 300000 || *end != (i == 2 ? 0 : ':')) return 0;
        values[i] = n / 1e6;
        if (i < 2) p = end + 1;
    }
    memcpy(bias, values, sizeof values);
    return 1;
}
