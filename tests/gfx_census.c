// clang -Iruntime tests/gfx_census.c -o census-test
#include "gfx_census.h"
#include <assert.h>

int main(void) {
    assert(gfx_census_probe_stage("vs", 2) == GFX_STAGE_VS);
    assert(gfx_census_probe_stage("ps", 2) == GFX_STAGE_FS);
    assert(gfx_census_probe_stage("cs", 2) == GFX_STAGE_CS);
    assert(gfx_census_probe_stage("gs", 2) < 0);
    assert(gfx_census_probe_stage("xs", 2) < 0);
    assert(gfx_census_probe_stage("", 0) < 0);
    assert(gfx_census_probe_stage("v", 1) < 0);
    assert(gfx_census_probe_stage("csx", 3) < 0);
}
