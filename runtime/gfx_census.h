#pragma once
#include <stddef.h>
#include "gfx.h"

// These probes sample vertex/fragment pairs and standalone compute jobs. A geometry
// job needs graphics metadata and a topology, so it must never enter the compute list.
static inline int gfx_census_probe_stage(const char *s, size_t n) {
    if (n != 2 || s[1] != 's') return -1;
    switch (s[0]) {
    case 'v': return GFX_STAGE_VS;
    case 'p': return GFX_STAGE_FS;
    case 'c': return GFX_STAGE_CS;
    default: return -1;
    }
}
