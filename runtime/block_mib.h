#pragma once
#include <stdlib.h>

// The menu and allocator must agree on the stored integer preference.
// Zero selects the setting's default policy, including for invalid input.
static inline int block_mib(const char *value) {
    if (!value) return 0;
    char *end;
    long n = strtol(value, &end, 10);
    return !*end && n > 0 && n <= 1024 ? (int)n : 0;
}
