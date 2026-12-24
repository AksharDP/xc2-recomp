// Adapted from MacNativeGames games/totk/runtime/loader.c (lines 456-477) and services.c (lines 219-235) @ b75be8cf
// (MIT, Copyright (c) 2026 MacNativeGames contributors) and LAS Recomp runtime/main.c (lines 16-35, 141-159) @
// da35b83 (MIT, Copyright (c) 2026 Peiikai).
// The boot driver: the guest main thread runs the game's own nn::init::Start
// with host callbacks, the last of which runs DT_INIT of main, subsdk0 and sdk; Start then calls nnMain.
// --boot checks a checkpoint on the way and ends at the first nvnBootstrapLoader call:
//   SetFocusHandlingMode   SDK 3.5.0 (XC2) calls it from sdk's nn::oe::InitializeApplet, not from nnMain, so XC2 has
//                          no main-relative checkpoint (CHECKPOINT_RET 0); every module's constructor flag must read 2
//   nvnBootstrapLoader     called from main+0x708b40 in the graphics bring-up; logs the run statistics, exits 0
// XC2's SDK 3.5.0 Start takes two callbacks (loader_ready, module_inits); 1.4.3's takes three and adds module_finis.
// With --seconds S the run continues past that call; rt_frame_presented ends it once the world clock passed S.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_output.h"
#include "cfg.h"
#include "cheats.h"
#include "dbgcon.h"
#include "fnhook.h"
#include "modcode.h"
#include "fs.h"
#include "gfx.h"
#include "kernel.h"
#include "mods.h"
#include "nvn_api.h"
#include "png.h"
#include "vk.h"
#include "platform/platform.h"

#define SYM_INIT_START "_ZN2nn4init5StartEmmPFvvES2_"
#define START_CALLBACKS 2                // SDK 3.5.0: (loader_ready, module_inits); no module_finis callback
// main: return addresses of nnMain's SetFocusHandlingMode call (1.2.1 from this port's analysis of main; 1.4.3 from
// MacNativeGames' scripts/verify_boot.py) and of the first nvnBootstrapLoader call, per game version.
// XC2 3.0.1: nnMain never calls SetFocusHandlingMode (sdk's nn::oe::InitializeApplet does), so it has no checkpoint;
// its only BL to nvnBootstrapLoader is at main+0x708b40 and returns to main+0x708b44.
#define CHECKPOINT_RET 0ull
#define NVN_RET 0x708b44ull
#define CTOR_DONE 2                      // a module's constructor flag after its DT_INIT ran the init_array

// The init_array sizes the boot check expects (MacNativeGames' boot check does the same): XC2 3.0.1's DT_INIT_ARRAYSZ
// of main/subsdk0/sdk, 1600, 368 and 824 bytes.
typedef struct { const char *name; uint64_t entries; } InitCount;
static const InitCount expected_inits[] = {{"main", 200}, {"subsdk0", 46}, {"sdk", 103}};

static volatile int32_t inits_done, checkpoint_seen;
uint64_t rt_guest_start_ns;

static const RtLoaded *module_named(const char *name) {
    for (int i = 0; i < ldr_count(); i++)
        if (!strcmp(ldr_module(i)->name, name)) return ldr_module(i);
    rt_fatal("boot: module %s is not loaded", name);
}

static uint32_t ctor_state(const RtLoaded *m) { return LD32(m->ctor_flag); }

static const char *caller(const Cpu *c, char *buf, int n) { return ldr_describe(c->x[30] - 4, buf, n); }

// main.npdm META: the main thread's priority (+0xE), core (+0xF) and stack size (+0x1C). kernel.c builds the main
// thread with the 1.2.1 values; a different npdm means a different game build.
static void check_npdm(void) {
    size_t n;
    uint8_t *npdm = ldr_read_verified(rt_config()->exefs, "main.npdm", &n);
    if (n < 0x80 || memcmp(npdm, "META", 4)) rt_fatal("boot: main.npdm has no META header");
    uint32_t stack;
    memcpy(&stack, npdm + 0x1C, 4);
    int prio = npdm[0xE], core = npdm[0xF];
    free(npdm);
    if (prio != 44 || core != 0 || stack != 0x100000)
        rt_fatal("boot: main.npdm asks for priority %d, core %d, stack %#x; kernel.c builds 44, 0, 0x100000", prio,
                 core, stack);
}

// ---- the three callbacks of nn::init::Start (rtld's job on hardware)
static void cb_loader_ready(Cpu *c) {
    (void)c;
    rt_log("boot: rtld callback: modules linked");
}

// DT_INIT registers the module with musl (__nnmusl_init_dso) and runs its init_array; the constructor flag reads 2
// afterwards (MacNativeGames loader.c:458-462).
static void cb_module_inits(Cpu *c) {
    if (plat_cas32(&inits_done, 0, 0)) rt_fatal("boot: module constructors requested twice");
    for (unsigned k = 0; k < sizeof expected_inits / sizeof *expected_inits; k++) {
        const RtLoaded *m = module_named(expected_inits[k].name);
        uint64_t entries = m->init_array_size / 8;
        if (!m->init) rt_fatal("boot: %s has no DT_INIT", m->name);
        rt_log("boot: ENTER %s DT_INIT (%llu init_array entries)", m->name, (unsigned long long)entries);
        rt_call(c, m->init, 0);
        uint32_t state = ctor_state(m);
        rt_logf("boot: DT_INIT %s state=%u (%llu)\n", m->name, state, (unsigned long long)entries);
        if (state != CTOR_DONE) rt_fatal("boot: %s DT_INIT left its constructor flag at %u, not 2", m->name, state);
        if (entries != expected_inits[k].entries)
            rt_fatal("boot: %s has %llu init_array entries, this game version has %llu", m->name, (unsigned long long)entries,
                     (unsigned long long)expected_inits[k].entries);
    }
    plat_xchg32(&inits_done, 1);
}

// SDK 3.5.0's Start has no finalizer callback: module DT_FINI never runs, so there is nothing to report here.

// ---- checkpoints (host.h)
static void stats_line(void) {
    RtStats s = rt_stats();
    rt_logf("boot: passed (%llu SVCs, %llu threads, %llu host calls)\n", (unsigned long long)s.svcs,
           (unsigned long long)s.threads, (unsigned long long)s.host_calls);
}

void rt_boot_event(const char *what, Cpu *c, const char *detail) {
    char at[128];
    const RtLoaded *main_mod = module_named("main");
    uint64_t ret = c->x[30];
    caller(c, at, sizeof at);
    if (!strcmp(what, "checkpoint")) {
        if (ret != main_mod->base + CHECKPOINT_RET)
            rt_fatal("boot: checkpoint %s reached from %s, expected main+%#llx", detail, at,
                     (unsigned long long)CHECKPOINT_RET);
        if (!plat_cas32(&inits_done, 0, 0)) rt_fatal("boot: checkpoint %s before DT_INIT", detail);
        for (int i = 0; i < ldr_count(); i++)
            if (ctor_state(ldr_module(i)) != CTOR_DONE)
                rt_fatal("boot: checkpoint %s: %s constructor flag reads %u", detail, ldr_module(i)->name,
                         ctor_state(ldr_module(i)));
        plat_xchg32(&checkpoint_seen, 1);
        rt_logf("boot: checkpoint %s from main+%#llx\n", detail, (unsigned long long)(ret - main_mod->base));
        return;
    }
    if (!strcmp(what, "nvn")) {
        if (ret != main_mod->base + NVN_RET)
            rt_fatal("boot: first NVN call %s(\"%s\") from %s, expected main+%#llx", "nvnBootstrapLoader", detail, at,
                     (unsigned long long)NVN_RET);
        if (CHECKPOINT_RET && !plat_cas32(&checkpoint_seen, 0, 0))
            rt_fatal("boot: first NVN call before the SetFocusHandlingMode checkpoint");
        rt_logf("boot: first NVN call nvnBootstrapLoader(\"%s\") from main+%#llx\n", detail,
               (unsigned long long)(ret - main_mod->base));
        if (rt_config()->seconds) return;   // --seconds: the run goes on into the world
        if (rt_trace & RT_TRACE_HOSTCALL) hostfn_report();
        stats_line();
        fflush(stdout);
        fflush(stderr);
        plat_exit(0);   // other guest threads are still running; nothing of theirs needs an orderly end
    }
    rt_fatal("boot: unknown boot event %s (%s) from %s", what, detail ? detail : "", at);
}

// ---- --seconds S
// The shot is only read by tools, so it keeps the fast stored blocks (png.c, compress 0). rt_write_png (declared in
// vk.h) is shared with the XC2_DUMP frame dump (vk_dump.c) and the replay captures (replay_rec.c), which stop here on
// a failure; the screenshots take png_save, which logs one and goes on.
void rt_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t n = 0;
    uint8_t *png = png_encode(rgba, w, h, 4, 0, &n);
    if (!png) rt_fatal("boot: out of memory for the shot");
    if (!plat_file_write(path, png, n)) rt_fatal("boot: cannot write %s", path);
    free(png);
}

static uint8_t *shot_pixels(const tex_t *t) {
    uint32_t w = t->d.width, h = t->d.height;
    uint8_t *px = malloc(4ull * w * h);
    if (!px) rt_fatal("boot: out of memory for the shot");
    view_t view;
    memset(&view, 0, sizeof view);
    NVNcopyRegion r = {.width = (int)w, .height = (int)h, .depth = 1};
    if (gfx_replay_async()) gfx_backend()->finish();   // the presented frame may still be queued for the replay
    gfx_backend()->read_texels(t, &view, &r, px, 4ull * w, 4ull * w * h);
    return px;
}

// Convert in place. Series shots are opaque, while --shot preserves the target's alpha.
static void full_shot(const tex_t *t, const char *path, int bgra, int opaque) {
    uint32_t w = t->d.width, h = t->d.height;
    uint8_t *px = shot_pixels(t);
    if (bgra || opaque) {
        for (uint64_t i = 0; i < 4ull * w * h; i += 4) {
            if (opaque) px[i + 3] = 255;
            if (!bgra) continue;
            uint8_t x = px[i];
            px[i] = px[i + 2];
            px[i + 2] = x;
        }
    }
    rt_write_png(path, px, w, h);
    free(px);
}

static void save_shot(const tex_t *t, const char *path) {
    int fmt = t->d.format;
    int bgra = fmt == NVN_FORMAT_BGRA8 || fmt == NVN_FORMAT_BGRA8_SRGB;
    if (!bgra && fmt != NVN_FORMAT_RGBA8 && fmt != NVN_FORMAT_RGBA8_SRGB)
        rt_fatal("boot: --shot supports 8-bit RGBA and BGRA targets, the presented texture has NVN format %#x", fmt);
    full_shot(t, path, bgra, 0);
    rt_logf("boot: shot %s (%ux%u)\n", path, (unsigned)t->d.width, (unsigned)t->d.height);
}

// XC2_SHOTS=lo-hi:step [XC2_SHOTS_DIR=dir]: every step-th present in [lo, hi] saved as <dir>/f<n>.png (n the
// present), box-filtered to 480x270; XC2_SHOTS=w<lo>-<hi>:<step> takes them by world-clock seconds instead, the first
// present at or after each step (full size with XC2_SHOTS_FULL=1), for finding short glitches. Pipeline builds stay asynchronous, so the
// pictures show what a player sees.
static void series_shot(const tex_t *t, uint64_t n) {
    static int parsed;
    static unsigned long long lo, hi, step, next;
    static const char *dir;
    static int full, world;
    if (!parsed) {
        full = cfg_get("XC2_SHOTS_FULL") != NULL;
        const char *e = cfg_get("XC2_SHOTS");
        double wl, wh, ws;
        // The clock is signed microseconds. Reject unordered or unrepresentable times and steps that truncate to zero.
        if (e && e[0] == 'w' && sscanf(e + 1, "%lf-%lf:%lf", &wl, &wh, &ws) == 3 &&
            wl >= 0 && wh >= wl && wh * 1e6 < 0x1p63 && ws * 1e6 >= 1 && ws * 1e6 < 0x1p63)
            world = 1, lo = (unsigned long long)(wl * 1e6), hi = (unsigned long long)(wh * 1e6),
            step = (unsigned long long)(ws * 1e6), next = lo;
        else if (!e || sscanf(e, "%llu-%llu:%llu", &lo, &hi, &step) != 3 || !step) hi = 0;
        dir = cfg_get("XC2_SHOTS_DIR") ? cfg_get("XC2_SHOTS_DIR") : ".";
        if (hi) plat_file_mkdir_p(dir);
        parsed = 1;
    }
    if (world) {   // the first present at or after each step of the world clock
        int64_t w = frame_step_world_us();
        if (w < 0 || (unsigned long long)w < next || next > hi) return;
        // Advance to the next grid point in one jump. Both w and step fit in signed 64 bits, so this sum fits unsigned.
        next = (unsigned long long)w + (step - ((unsigned long long)w - next) % step);
    } else if (!step || n < lo || n > hi || (n - lo) % step) {
        return;
    }
    int fmt = t->d.format;
    int bgra = fmt == NVN_FORMAT_BGRA8 || fmt == NVN_FORMAT_BGRA8_SRGB;
    if (!bgra && fmt != NVN_FORMAT_RGBA8 && fmt != NVN_FORMAT_RGBA8_SRGB) return;
    char path[PLAT_PATH_MAX];
    snprintf(path, sizeof path, "%s/f%05llu.png", dir, (unsigned long long)n);
    if (full) {
        full_shot(t, path, bgra, 1);
        return;
    }
    uint32_t w = t->d.width, h = t->d.height, ow = 480, oh = 270;
    uint8_t *px = shot_pixels(t), *out = malloc(4ull * ow * oh);
    if (!out) rt_fatal("boot: out of memory for a XC2_SHOTS frame");
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            uint32_t x0 = x * w / ow, x1 = (x + 1) * w / ow, y0 = y * h / oh, y1 = (y + 1) * h / oh;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            uint32_t sum[4] = {0}, k = 0;
            for (uint32_t sy = y0; sy < y1; sy++)
                for (uint32_t sx = x0; sx < x1; sx++, k++)
                    for (int c = 0; c < 4; c++) sum[c] += px[4ull * (sy * (uint64_t)w + sx) + (uint32_t)c];
            uint8_t *o = out + 4ull * (y * ow + x);
            for (int c = 0; c < 4; c++) o[c] = (uint8_t)(sum[bgra && c != 3 ? 2 - c : c] / k);
            o[3] = 255;
        }
    rt_write_png(path, out, ow, oh);
    free(out);
    free(px);
}

// XC2_HANG_DUMP=<seconds> (default 30, 0 off): when no frame was presented for that long, crash_hang_report logs
// every guest thread's wait and call chain and writes them to logs/hang-<time>.txt with the log's last lines, once per
// stall. Started by the first present, so loading before it does not count.
// XC2_STATE_DUMP=<seconds>: the same dump three times, that long after the first present and 0.3 s apart, stall or
// not (what the threads wait for in a frame that runs slow).
static volatile int64_t g_last_present_ms;

static void state_watch(void *arg) {
    plat_sleep_ms((uint32_t)(uintptr_t)arg * 1000);
    for (int i = 0; i < 3; i++) {
        rt_log("state dump %d", i);
        kern_hang_dump();
        plat_sleep_ms(300);
    }
}

static void hang_watch(void *arg) {
    int64_t limit = (int64_t)(uintptr_t)arg * 1000, dumped = 0;
    for (;;) {
        plat_sleep_ms(1000);
        int64_t last = plat_cas64(&g_last_present_ms, 0, 0), now = (int64_t)plat_now_ms();
        if (now - last < limit || last == dumped) continue;
        dumped = last;
        crash_hang_report((now - last) / 1000);
    }
}

static void hang_note_present(void) {
    static volatile int32_t started;
    plat_xchg64(&g_last_present_ms, (int64_t)plat_now_ms());
    if (started || plat_xchg32(&started, 1)) return;
    const char *e = cfg_get("XC2_HANG_DUMP");
    long s = e && *e ? strtol(e, NULL, 10) : 30;
    if (s > 0) plat_thread_detach(plat_thread_new(hang_watch, (void *)(uintptr_t)s, "hang_watch"));
    e = cfg_get("XC2_STATE_DUMP");
    s = e ? strtol(e, NULL, 10) : 0;
    if (s > 0) plat_thread_detach(plat_thread_new(state_watch, (void *)(uintptr_t)s, "state_watch"));
    e = cfg_get("XC2_PC_SAMPLE");
    s = e ? strtol(e, NULL, 10) : 0;
    if (s > 0) kern_pc_sample_start((uint32_t)s);
}

// A --seconds run ends at the first present after the world clock (game time since the first present,
// frame_step_world_us) passed S seconds, so a run covers the same game time at any frame rate; any other frame is
// counted by the back end only.
void rt_frame_presented(const tex_t *t, uint64_t n) {
    const RtConfig *cfg = rt_config();
    hang_note_present();
    crash_note_frame(n);
    series_shot(t, n);
    char shot[PLAT_PATH_MAX];
    if (dbgcon_frame(n, shot, sizeof shot)) {   // the debug console's shot command; save_shot stops on other formats
        int fmt = t->d.format;
        if (fmt == NVN_FORMAT_BGRA8 || fmt == NVN_FORMAT_BGRA8_SRGB || fmt == NVN_FORMAT_RGBA8 || fmt == NVN_FORMAT_RGBA8_SRGB)
            save_shot(t, shot);
        else
            rt_log("debug console: no shot, the presented texture has NVN format %#x", fmt);
    }
    int64_t w = cfg->seconds ? frame_step_world_us() : -1;
    if (w < 0 || (double)w < cfg->seconds * 1e6) return;
    if (cfg->shot) save_shot(t, cfg->shot);
    GfxStats g = gfx_stats();
    rt_logf("boot: window presents accepted so far %llu\n", (unsigned long long)gfx_window_accepted_presents());
    rt_logf("boot: frames %llu presented by guest (nvn calls %llu, distinct %llu, unimplemented %llu, validation errors %llu, "
           "shader failures %llu, draws skipped %llu, culled %llu)\n", (unsigned long long)g.frames,
           (unsigned long long)g.nvn_calls, (unsigned long long)g.nvn_distinct, (unsigned long long)g.unimplemented,
           (unsigned long long)g.validation_errors, (unsigned long long)g.shader_failures,
           (unsigned long long)g.draws_skipped, (unsigned long long)g.draws_culled);
    stats_line();
    fflush(stdout);
    fflush(stderr);
    fs_save_flush();
    gfx_screenshot_drain();   // a Capture press (or a scripted CAPTURE) just before the deadline still gets its file
    vk_pipeline_save();   // no-op without the Vulkan back end
    prof_write();
    fflush(stderr);
    plat_exit(0);
}

// ---- steps 9-14
static uint64_t cb_addr[2];

static void guest_main(Cpu *c) {
    uint32_t handle = kern_main_thread(&c);
    uint64_t start = ldr_symbol(SYM_INIT_START);
    if (!start) rt_fatal("boot: %s is not exported", SYM_INIT_START);
    char d[128];
    rt_log("boot: ENTER nn::init::Start at %s, main thread %#x", ldr_describe(start, d, sizeof d), handle);
    // nn::init::Start(main thread handle, arguments region, loader_ready, module_inits)
    rt_call(c, start, START_CALLBACKS + 2, (uint64_t)handle, (uint64_t)0, cb_addr[0], cb_addr[1]);
    rt_fatal("boot: nn::init::Start returned");
}

static void prewarm_main(void *arg) {
    (void)arg;
    vk_pipeline_prewarm();
    const char *prep = cfg_get("XC2_TEST_PREPARE_SHADERS");   // Task 2.3 test hook; Task 2.6 builds the preparation
    if (prep && !strcmp(prep, "1")) {
        int cpus = (int)plat_cpu_count();
        gfx_shader_prepare_recorded(cpus, cpus / 2 > 16 ? 16 : cpus / 2 < 1 ? 1 : cpus / 2);
    }
    return;
}

void rt_boot(void) {
    check_npdm();
    audio_select_speakers();
    modcode_prepare();   // before anything reads the mods' files
    if (!rt_config()->shot) vk_pipeline_async_enable();   // a --shot image must not depend on build timing
    // Shaders and pipelines recorded in earlier runs are made ready while the modules load; the guest waits for them.
    PlatThread *warm = plat_thread_new(prewarm_main, NULL, "prewarm");
    ldr_load(rt_config()->exefs);
    rt_patches_init();
    modcode_load();
    mods_exefs_switch();   // after the patch sets' settings: an enabled mod's ExeFS patches on
    cheats_init();         // a cheat's set follows its setting
    modcode_hook();
    dbgcon_init();   // XC2_DEBUG_CONSOLE: its hook
    jiggle_guard_init();
    int sites = fnhook_install();   // every hook is named; no guest thread runs yet
    if (sites) rt_log("fnhook: %d sites written", sites);
    frame_step_init();
    res_init();   // runs a mod's patched code to read its frame size (resolution.c mod_frame_size)
    vk_fsr3_jitter_init();
    cb_addr[0] = hostfn_register("<rtld loader_ready>", cb_loader_ready);
    cb_addr[1] = hostfn_register("<rtld module_inits>", cb_module_inits);
    hostfn_seal();
    uint64_t held = plat_now_ms();
    if (warm) plat_thread_join(warm);
    else vk_pipeline_prewarm();
    held = plat_now_ms() - held;
    rt_log("boot: guest starts %llu ms after process start (%llu ms of it waiting for the prewarm)",
           (unsigned long long)(plat_process_uptime_ns() / 1000000), (unsigned long long)held);
    rt_guest_start_ns = kern_now_ns();
    kern_run_on_guest_main(guest_main);
    rt_fatal("boot: the guest main thread ended");
}
