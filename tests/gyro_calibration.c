// cc -std=c11 tests/gyro_calibration.c -lm -o gyro-calibration
#include "../runtime/gyro_calibration.h"
#include <assert.h>

static int measure(int failure, double bias[3]) {
    GyroMeasure m = {0};
    for (unsigned i = 1; i <= 375; ++i) {
        double a[] = {0, 0, -1}, g[] = {0.14, -0.02, 0.003};
        if (i <= 125) g[0] = 2; // Button press.
        if (failure == 1 && i == 300) g[2] = 0.1;
        if (failure == 2 && i == 300) a[0] = 0.1;
        if (failure == 3) g[1] = NAN;
        if (failure == 4) a[2] = 0;
        if (failure == 5) g[1] = -0.5;
        uint64_t now = i * 4000000ull;
        if (failure == 6 && i == 374) now += 250000000;
        int status = gyro_measure(&m, a, g, now, bias);
        if (status) {
            assert(status < 0 || i == 375);
            return status;
        }
    }
    return 0;
}

int main(void) {
    double bias[3] = {0}, copy[3];
    assert(measure(0, bias) == 1);
    GyroMeasure slow = {0};
    for (unsigned i = 1; i <= 75; ++i) {
        double a[] = {0, 0, -1}, g[] = {0.14, -0.02, 0.003};
        assert(gyro_measure(&slow, a, g, i * 20000000ull, bias) == (i == 75));
    }
    assert(slow.count == 50);
    memcpy(copy, bias, sizeof copy);
    for (int i = 1; i <= 6; ++i) {
        assert(measure(i, bias) == -1);
        assert(!memcmp(copy, bias, sizeof copy));
    }
    char record[64];
    gyro_encode(record, UINT64_MAX, bias);
    assert(!strcmp(record, "ffffffffffffffff:140000:-20000:3000"));
    assert(!gyro_decode(record, 1, bias));
    assert(!gyro_decode(NULL, 1, bias));
    assert(!gyro_decode("ffffffffffffffff:1:2:", UINT64_MAX, bias));
    assert(!gyro_decode("ffffffffffffffff:1:2:300001", UINT64_MAX, bias));
    assert(!gyro_decode("ffffffffffffffff:1:2:3x", UINT64_MAX, bias));
    assert(!memcmp(copy, bias, sizeof copy));
    assert(gyro_decode(record, UINT64_MAX, bias));
    assert(bias[0] == 0.14 && bias[1] == -0.02 && bias[2] == 0.003);
    puts("Gyro measurement and saved offset checks passed");
}
