// Code patch sets (recomp/patches.py, gen.py --patches). The generator lifts both the original and the replacement
// instructions of every patched site, and rt_patch_on[set] picks one when the site runs, so a set is switched at start
// without touching code, and also while the game runs (rt_patch_switch: the frame-limit setting of the menu). The sets,
// their environment switches and defaults, and the patch page come from the generated patches.h; without it (C
// generated without --patches) there are no sets and every site runs the original.
//
// The patch page is the first 4 KiB page after main's image, inside the module window memory.c reserved: replacement
// code reaches it with one adrp, as MacNativeGames' data page after main (games/totk/runtime/game_patches.c). Its
// layout belongs to the sets that use it (frame_rate.c: +0 the 30 Hz ratio, +4 the frame step in seconds, +8 the
// step in 60 Hz ticks).
//
// Contested sites: a site two or more mods' ExeFS patch sets patch, which only a mod library has (tools/mod_code.py
// contested_sites). There each of those sets tests one byte, rt_patch_pick[site], instead of its switch; rt_patch_picks
// fills it from the sets that are on and the ranks mods.c gave them (the Mods tab's position), so the order decides
// which mod's code runs there, as it decides their files and data writes. After totk-pc-recomp runtime/patches.c
// (winner, repick, rt_patch_rank), MIT, Copyright (c) 2026 Valiantsin Dzerakh.
// Probe modes never call rt_patches_init: every set stays off.
#include "cfg.h"
#include "platform/platform.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "modcode_abi.h"

#if __has_include("patches.h")
#include "patches.h"
#endif
#ifndef RT_PATCH_COUNT
#define RT_PATCH_COUNT 0
#endif

// The switches of the build's sets, then those of the mods' code (modcode.c), which is made at game start and has sets
// the build lacks.
enum { PATCH_MAX = 4096, PICK_SITES_MAX = 65536 };   // tools/mod_code.py MAX_SETS
_Static_assert(RT_PATCH_COUNT < PATCH_MAX, "patch sets");
uint8_t rt_patch_on[PATCH_MAX];   // read by the generated C at every patched site
uint8_t rt_patch_pick[PICK_SITES_MAX];   // read by a mod library's C at every contested site
static const ModSet *added;   // the sets after the build's
static int total = RT_PATCH_COUNT;
static const ModPick *picks;   // the library's contested sites
static int npicks;
static uint16_t rank[PATCH_MAX];   // rank + 1; 0 unranked (below every ranked set)

// The place in p's sets of the one that runs: on, the lowest rank; a tie (two patch files of one mod) to the earlier
// one, the file order an uncontested site keeps (TotK Recomp gives it to the later one); -1 when none is on.
static int winner(const ModPick *p) {
    int best = -1;
    unsigned best_key = 0;
    for (int j = 0; j < p->nsets; j++) {
        int s = p->sets[j];
        if (s >= total || !rt_patch_on[s]) continue;
        unsigned key = rank[s] ? rank[s] : 0x10000u;
        if (best < 0 || key < best_key) best = j, best_key = key;
    }
    return best;
}

// The picks of the contested sites set has a place in (every site for -1).
static void repick(int set) {
    for (int i = 0; i < npicks; i++) {
        int has = set < 0;
        for (int j = 0; !has && j < picks[i].nsets; j++) has = picks[i].sets[j] == set;
        if (has) __atomic_store_n(&rt_patch_pick[i], (uint8_t)(winner(&picks[i]) + 1), __ATOMIC_RELAXED);
    }
}

#if RT_PATCH_COUNT
static const struct { const char *name, *env; int on; } sets[] = {
#define X(i, n, e, d) {#n, e, d},
    RT_PATCH_SETS(X)
#undef X
};
static void *page;
#endif

void rt_patches_init(void) {
#if RT_PATCH_COUNT
    if (!plat_mem_commit(RT_PATCH_PAGE, 0x1000))
        rt_fatal("patches: cannot commit the patch page at %#llx", RT_PATCH_PAGE);
    page = (void *)(uintptr_t)RT_PATCH_PAGE;
    char list[512];
    size_t n = 0;
    list[0] = 0;
    for (int i = 0; i < RT_PATCH_COUNT; i++) {
        const char *e = cfg_get(sets[i].env);
        // a set with a row in the settings table takes its default from there; the generated default serves the rest
        rt_patch_on[i] = (uint8_t)(cfg_meta(sets[i].env) ? cfg_bool(sets[i].env) : e && *e ? strcmp(e, "0") != 0 : sets[i].on);
        n += (size_t)snprintf(list + n, sizeof list - n, "%s%s %s", i ? ", " : "", sets[i].name,
                              rt_patch_on[i] ? "on" : "off");
        if (n >= sizeof list) n = sizeof list - 1;
    }
    rt_log("patches: %s (page %#llx)", list, RT_PATCH_PAGE);
#endif
}

int rt_patches_add(int first, const ModSet *s, int n, const ModPick *p, int np) {
    if (first != RT_PATCH_COUNT || total != RT_PATCH_COUNT || n < 0 || n > PATCH_MAX - RT_PATCH_COUNT || np < 0 ||
        np > PICK_SITES_MAX)
        return 0;
    for (int i = 0; i < np; i++)   // a set the library does not have would read past the switches
        for (int j = 0; j < p[i].nsets; j++)
            if (p[i].sets[j] >= first + n) return 0;
    added = s;
    for (int i = 0; i < n; i++) {
        const char *e = cfg_get(s[i].env);
        rt_patch_on[first + i] = (uint8_t)(e && *e ? strcmp(e, "0") != 0 : s[i].on);
    }
    total = first + n;
    picks = p;
    npicks = np;
    repick(-1);
    return 1;
}

void rt_patch_rank(int set, int r) {
    if (set >= 0 && set < total) rank[set] = (uint16_t)(r < 0 ? 1 : r > 0xFFFE ? 0xFFFF : r + 1);
}

void rt_patch_picks(void) { repick(-1); }
int rt_patch_pick_count(void) { return npicks; }

int rt_patch_pick_site(int i, const char **module, uint32_t *offset, const uint16_t **sets) {
    if (i < 0 || i >= npicks) return 0;
    *module = picks[i].module;
    *offset = picks[i].offset;
    *sets = picks[i].sets;
    return picks[i].nsets;
}

int rt_patch_pick_winner(int i) {
    return i >= 0 && i < npicks ? (int)__atomic_load_n(&rt_patch_pick[i], __ATOMIC_RELAXED) - 1 : -1;
}

int rt_patch_set(const char *name) {
#if RT_PATCH_COUNT
    for (int i = 0; i < RT_PATCH_COUNT; i++)
        if (!strcmp(sets[i].name, name)) return i;
#endif
    for (int i = RT_PATCH_COUNT; i < total; i++)
        if (!strcmp(added[i - RT_PATCH_COUNT].name, name)) return i;
    return -1;
}

int rt_patch_enabled(int set) { return set >= 0 && set < total && rt_patch_on[set]; }

void rt_patch_disable(int set) {
    if (set >= 0 && set < total) rt_patch_on[set] = 0;
    repick(set);
}

// A held set stays off: a mod's ExeFS patch replaces it (mods.c mods_exefs_switch), and the port's own switches made
// later at start (resolution.c res_init and the like) must not turn it back on, or its sites, earlier in the patch file,
// would win over the mod's at the addresses both patch.
static uint8_t held[PATCH_MAX];

void rt_patch_hold(int set) {
    if (set < 0 || set >= total) return;
    held[set] = 1;
    __atomic_store_n(&rt_patch_on[set], 0, __ATOMIC_RELAXED);
    repick(set);
}

int rt_patch_held(int set) { return set >= 0 && set < total && held[set]; }

void rt_patch_switch(int set, int on) {
    if (set < 0 || set >= total || (on && held[set])) return;
    __atomic_store_n(&rt_patch_on[set], (uint8_t)(on != 0), __ATOMIC_RELAXED);
    repick(set);
}

void *rt_patch_page(void) {
#if RT_PATCH_COUNT
    return page;
#else
    return NULL;
#endif
}
