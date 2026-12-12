// The jiggle-bone guard (issue 229): XC2_JIGGLE_GUARD=1 (default) puts a particle system of the game's hair, cloth and
// jiggle-bone solver back on its animated pose when it has run away, before its positions overflow.
//
// The solver (skdlib, main+0x888854 steps every system; main+0x88b87c is one system's step) integrates each system's
// particles with a damped Verlet step (main+0x88d668), pulls them toward their animated targets and then turns the bones
// toward them (main+0x88f9ec), which takes the angle between two normalised vectors with the clamp-then-acos helper
// main+0x16e6d4. When the bone a chain hangs from jumps (a pose that snaps during a Blade special), the chain is flung
// out; it mostly settles, but now and then it grows by about 1.7 times a step until the floats overflow. The NaN that
// follows reaches the helper, whose check (mm_math.h:546, fabs(r) < 1.001) fails, and the game stops on its own
// assertion. Reported and reproduced above 60 fps only; at 30 fps the same chains were flung (up to about 10 units) and
// settled. The
// likely reason is that the growth is per step, so at 90 or 120 steps a second the overflow comes before the game clears
// the effect.
//
// The guard observes the integrator's entry (x0 the system): a particle whose position is not finite or lies more than
// RUNAWAY units from its animated target puts every particle of the system on its target, at rest. Legitimate motion
// stays far below that (the largest swing seen settle was about 10 units, on chains a few tenths of a unit long).
// A system (x0): +0x10 its particles, 0xb0 bytes each, +0x18 their count. A particle: +0x00 position, +0x20 previous
// position, +0x50 the integrator's result, +0x60 the force for this step, +0x70 the animated target (xyz floats).
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "fnhook.h"
#include "host.h"
#include "platform/platform.h"

#define F_INTEGRATE 0x700088d668ull
#define RUNAWAY 100.0f
#define PARTICLE 0xb0

static volatile int32_t resets;

static int finite3(const float *v) { return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]); }

static void guard(Cpu *c) {
    uint64_t s = c->x[0];
    uint32_t n = *(const uint32_t *)(uintptr_t)(s + 0x18);
    uint8_t *base = (uint8_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(s + 0x10);
    if (!n || !base) return;
    uint32_t i = 0;
    for (; i < n; i++) {
        const float *p = (const float *)(base + (size_t)i * PARTICLE), *t = p + 0x70 / 4;
        float dx = p[0] - t[0], dy = p[1] - t[1], dz = p[2] - t[2];
        if (!finite3(p) || !finite3(p + 0x20 / 4) || !(dx * dx + dy * dy + dz * dz <= RUNAWAY * RUNAWAY)) break;
    }
    if (i == n) return;
    for (uint32_t k = 0; k < n; k++) {
        uint8_t *p = base + (size_t)k * PARTICLE;
        float t[3];
        memcpy(t, p + 0x70, sizeof t);
        if (!finite3(t)) continue;   // nothing sane to put it on; the game's own check decides
        memcpy(p + 0x00, t, sizeof t), memcpy(p + 0x20, t, sizeof t), memcpy(p + 0x50, t, sizeof t);
        memset(p + 0x60, 0, 12);
    }
    if (__atomic_add_fetch(&resets, 1, __ATOMIC_RELAXED) <= 5)
        rt_log("jiggle guard: particle system %#llx ran away (particle %u of %u); put back on its pose",
               (unsigned long long)s, i, n);
}

void jiggle_guard_init(void) {
    const char *e = cfg_get("XC2_JIGGLE_GUARD");
    if (e && !strcmp(e, "0")) return;
    static const uint32_t words[2] = {0xfc180fea, 0x6d0123e9};   // the integrator's first instructions in XC2 3.0.1
    if (!plat_mem_readable(F_INTEGRATE, 8) || memcmp((const void *)(uintptr_t)F_INTEGRATE, words, 8)) {
        rt_log("jiggle guard: off, main+%#llx is not XC2 3.0.1's integrator", F_INTEGRATE - 0x7000000000ull);
        return;
    }
    fnhook_observe(F_INTEGRATE, guard);
    rt_log("jiggle guard: on (XC2_JIGGLE_GUARD=0 turns it off)");
}
