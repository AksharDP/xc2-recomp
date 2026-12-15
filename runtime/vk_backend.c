// The Vulkan graphics back end: gfx_vulkan_backend wires the memory and
// texture layer (vk_memory.c, vk_texture.c), submission and fences (vk_sync.c) and the present. Every entry starts the
// device on first use.
//
// Present: the game texture is resolved on the calling thread and its blit is handed to a present thread, so
// nvnQueuePresentTexture returns at once (section 5). Queue order does the rest: the submissions that wrote the texture
// are already on gfx_queue, and every call that may write or free GPU state the blit reads (submit, finish, pool and
// texture teardown, texel writes) first waits until the queued blit was submitted (vk_present_drain).
//
// Back-edge pacing: the present thread submits the blit at once, then holds the host present (vkQueuePresentKHR) until
// the frame's display time from the pacer (nvn_api_obj.c), so present-to-present intervals stay even whatever the
// replay took. The blit is already on the queue, so the wait blocks no submission.
//
// Asynchronous replay (XC2_REPLAY_ASYNC; by default on where the VRAM mirrors take submit-time copies, vk_replay_async):
// nvnQueueSubmitCommands and nvnQueuePresentTexture only queue; what the GPU reads from guest memory is copied in the
// submit call first (vk_be_submit). Each item gets its timeline value at enqueue (vk_sync_reserve), in queue
// order; the replay thread runs the synchronous submit and present bodies in that order, so every value is signalled
// by the submission it was handed out for. With XC2_FRAME_BOUND=1 (the default) the game runs at most one frame ahead:
// queueing present N waits until the replay thread handled present N-1. With 0 the release items count too, the bound
// stops holding after the first release, and the game may run ahead by flight_bound (XC2_FLIGHT_MAX) and the queue.
// Calls that read or free GPU state that queued work may use drain the queue first
// (replay_drain), each cause counted.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_sl.h"
#include "platform/platform.h"

#define WEAK __attribute__((weak))

// XC2_STOP_FRAME=<n> (diagnostic): the process ends once frame n is the one being built, so a run stops at the frame a
// check needs instead of after a fixed time. A dump of frame n needs the frames after it, whose copies are written then:
// give the stop a few frames of margin past the dump frame.
static void stop_at_frame(uint64_t presented) {
    static uint64_t stop;   // 0: not read yet; ~0: off
    if (!stop) {
        const char *e = cfg_get("XC2_STOP_FRAME");
        stop = e && *e ? strtoull(e, NULL, 10) : 0;
        if (!stop) stop = ~0ull;
    }
    if (stop != ~0ull && presented + 1 >= stop) gfx_exit_saved("XC2_STOP_FRAME reached");
}

typedef struct { VkImage image; VkFormat format; int w, h, has_crop, crop[4]; uint64_t frame, at, queued, value, seq, sl_frame; VkFsrFrame fsr; } PresentJob;

static PlatMutex pl = PLAT_MUTEX_INIT;
static PlatCond pcv = PLAT_COND_INIT;   // job queued, job taken, job submitted
static PresentJob job;
static int pending, busy, present_thread;
// Presents are numbered in the order present_image takes them (p_seq, under pl; a skipped present takes a number too).
// blit_seq is the newest number whose blit the present thread has submitted: the game's image of that present may be
// written again from then on (vk_present_wait_blit).
static uint64_t p_seq, blit_seq;

// Sleeps to just before at (plat_sleep_until: abstime deadline, then a short spin tail): the plain timer alone
// wakes up to ~0.5 ms late, yielding through the last millisecond deschedules under load, and a relative sleep
// would add a full interval if this thread is descheduled between the clock read and the sleep.
static void wait_until(uint64_t at) {
    if (plat_now_ns() < at) plat_sleep_until(at);
}

// The two presents of a frame with a generated picture (the built-in frame generation; both blits are submitted): the
// generated one at the frame's display time, once the GPU has drawn it, and the game's once it is drawn (timeline value
// f) and half the smoothed time between generated pictures has passed. Returns when the second one was due.
static uint64_t last_gen;   // when the last generated picture went out, 0: the last frame had none
static void present_pair(const PresentJob *j, uint64_t f) {
    static double interval;
    vk_present_wait_drawn();
    wait_until(j->at);
    uint64_t now = kern_now_ns();
    double dt = last_gen ? (double)(now - last_gen) : 0;
    if (dt > 0 && dt < 1e8) interval = interval > 0 ? interval + (dt - interval) * 0.1 : dt;
    last_gen = now;
    vk_present_flip();
    vk_sync_fence_wait_at(f, 1000000000ull, "present_pair");
    wait_until(now + (uint64_t)(interval / 2));
    uint64_t t = kern_now_ns();
    vk_present_flip();
    if (rt_trace & RT_TRACE_PRESENT)
        rt_log("present: frame %llu generated, interval %.3f ms, the game's picture %.3f ms after it",
               (unsigned long long)j->frame, dt / 1e6, (t - now) / 1e6);
}

static void pace_dlssg(const PresentJob *frame, int native, int steady, int adaptive) {
    static uint64_t last_slot, deadline, last_frame, last_value;
    const uint64_t period = 16666667;
    const uint64_t lead = adaptive ? period / 3 : native ? 7000000 : 8000000;
    uint64_t max_wait = native ? 3500000 : 4000000;
    uint64_t gap = frame->at - last_slot;
    int skipped = adaptive && last_frame && frame->frame != last_frame + 1;
    last_slot = frame->at;
    last_frame = frame->frame;
    if (skipped || gap < 13000000 || gap > 21000000 || !gfx_window_focused() || !vk_sl_dlssg_pace_ready() ||
        strcmp(cfg_value("XC2_FPS_LIMIT"), "60")) {
        deadline = 0;
        last_value = 0;
        return;
    }
    uint64_t previous = last_value;
    last_value = adaptive ? frame->value : 0;
    uint64_t target = frame->at + lead;
    if (deadline) {
        uint64_t next = deadline + period;
        uint64_t correction = (target > next ? target - next : next - target) / 8;
        if (steady && correction > 80000) correction = 80000;
        target = target > next ? next + correction : next - correction;
    }
    deadline = target;
    uint64_t now = plat_now_ns();
    if (target <= now) {
        if (steady) deadline = now - target > 3500000 ? 0 : now;
        return;
    }
    if (adaptive && previous && frame->value > previous && vk_sync_fence_done() < previous) max_wait = 500000;
    if (target > now + max_wait) target = now + max_wait;
    if (!steady) {
        wait_until(target);
        return;
    }
    const uint64_t spin = 150000;
    if (target - now > spin) wait_until(target - spin);
    while (plat_now_ns() < target) plat_pause();
}

static void present_main(void *arg) {
    (void)arg;
    flight_thread_self(0, "vk present");
    if (cfg_bool("XC2_TIMER_1MS")) plat_timer_1ms();   // as main (main.c): the opt-out keeps the default timer resolution for comparison runs
    plat_thread_priority(PLAT_PRIO_ABOVE_NORMAL);   // the slot wait must not lose its CPU to guest/replay work (skipped without RLIMIT_NICE/CAP_SYS_NICE on Linux)
    uint64_t last = 0, last_queued = 0;
    const char *pace = cfg_get("XC2_DLSS_FG_PACE");
    int steady = pace && !strcmp(pace, "steady");
    int adaptive = pace && !strcmp(pace, "adaptive");
    int native_pace = steady || adaptive || (pace && !strcmp(pace, "native"));
    int paced = native_pace || (pace && !strcmp(pace, "1"));
    plat_mutex_lock(&pl);
    for (;;) {
        while (!pending) plat_cond_wait(&pcv, &pl);
        PresentJob j = job;
        pending = 0;
        busy = 1;
        plat_cond_broadcast(&pcv);
        plat_mutex_unlock(&pl);
        if (flight_on) vk_thumbs_frame(j.frame);
        vk_fsr3_frame_show(&j.fsr);
        vk_sl_set_present_frame(j.sl_frame);
        uint64_t ready_ns = rt_trace & RT_TRACE_PRESENT ? plat_now_ns() : 0;
        if (paced) pace_dlssg(&j, native_pace, steady, adaptive);
        uint64_t blit_ns = rt_trace & RT_TRACE_PRESENT ? plat_now_ns() : 0;
        int pair = vk_present_blit_pair(j.image, VK_IMAGE_LAYOUT_GENERAL, j.format, j.w, j.h, j.has_crop ? j.crop : NULL);
        plat_mutex_lock(&pl);
        blit_seq = j.seq;   // the game's image of this present is free to write once its blit is queued
        plat_cond_broadcast(&pcv);
        plat_mutex_unlock(&pl);
        uint64_t f = vk_sync_submit(NULL, 0);   // a timeline value after the blit: deferred destruction waits for the blit too
        if (j.value && f != j.value)
            rt_fatal("vk: the present of frame %llu signalled %llu, queued as %llu", (unsigned long long)j.frame,
                     (unsigned long long)f, (unsigned long long)j.value);
        plat_mutex_lock(&pl);
        busy = 0;
        plat_cond_broadcast(&pcv);
        plat_mutex_unlock(&pl);
        uint64_t t0 = kern_now_ns();
        if (pair) {
            present_pair(&j, f);
        } else {
            if (!vk_fg_active() && !vk_sl_dlssg_active()) wait_until(j.at);
            last_gen = 0;   // the next generated picture starts the spacing anew
        }
        uint64_t t1 = kern_now_ns();
        if (!pair) vk_present_flip();
        // XC2_TRACE=present: one line per present: the host present's interval, the interval of the game's present
        // calls (when the host present went out before back-edge pacing), the wait and how far past its target it went
        if (rt_trace & RT_TRACE_PRESENT)
            rt_log("present: frame %llu interval %.3f ms, game %.3f ms, waited %.3f ms, %.3f ms past target, "
                   "slot %llu queued %llu ready %llu blit %llu",
                   (unsigned long long)j.frame, last ? (t1 - last) / 1e6 : 0.0,
                   last_queued ? (j.queued - last_queued) / 1e6 : 0.0, (t1 - t0) / 1e6,
                   j.at && t1 > j.at ? (t1 - j.at) / 1e6 : 0.0, (unsigned long long)j.at,
                   (unsigned long long)j.queued, (unsigned long long)ready_ns, (unsigned long long)blit_ns);
        last = t1;
        last_queued = j.queued;
        vk_pipeline_autosave();   // starts the autosave thread once
        plat_mutex_lock(&pl);
    }
    return;
}

void vk_present_drain(void) {
    uint64_t p0 = perf_begin();
    plat_mutex_lock(&pl);
    while (pending || busy) plat_cond_wait(&pcv, &pl);
    plat_mutex_unlock(&pl);
    perf_end(PERF_DRAIN, p0);
}

// Waits until the present thread has submitted the blit of present number seq (see p_seq), so the game image that
// present showed can be written again: the next submission that writes it is queued after the blit.
void gfx_present_wait_blit(uint64_t seq) {
    plat_mutex_lock(&pl);
    while (blit_seq < seq) plat_cond_wait(&pcv, &pl);
    plat_mutex_unlock(&pl);
}

// The present after the frame count: resolves the image and hands the blit to the present thread. queued: when the game
// presented; value: the timeline value queued for this present (asynchronous replay), 0 for the next one (synchronous).
static void present_image(const tex_t *t, const int crop[4], uint64_t at_ns, uint64_t queued, uint64_t frame,
                          uint64_t value) {
    static volatile int32_t n_skipped;
    vk_sync_frame_mark(frame);   // the frame's GPU time (flight recorder): what was submitted up to here
    vk_exec_frame_log(t, frame);
    vk_mem_census(frame);
    if (vk_dump_armed) vk_dump_present(frame);
    __atomic_store_n(&gfx_counters.validation_errors, (uint64_t)vk_validation_errors_total(), __ATOMIC_RELAXED);
    const VkTexImage *img = vk_texture_get(t);
    if (!img || !(img->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        if (plat_inc32(&n_skipped) <= 8)
            rt_log("vk: present of texture %p (format %#x) skipped: no colour image", (const void *)t, t ? t->d.format : 0);
        vk_present_drain();   // the blits of the presents before this one are submitted (blit_seq then counts this one)
        if (value) {   // the queued value is still signalled, in order
            uint64_t f = vk_sync_submit(NULL, 0);
            if (f != value) rt_fatal("vk: skipped present signalled %llu, queued as %llu", (unsigned long long)f, (unsigned long long)value);
        }
        plat_mutex_lock(&pl);
        blit_seq = ++p_seq;
        plat_cond_broadcast(&pcv);
        plat_mutex_unlock(&pl);
        return;
    }
    PresentJob j = {.image = img->image, .format = img->format, .w = (int)img->width, .h = (int)img->height, .frame = frame,
                    .at = at_ns, .queued = queued, .value = value, .sl_frame = vk_sl_replay_frame()};
    vk_fsr3_frame_take(&j.fsr);   // this frame's depth, motion and HUD-less scene, for frame generation at the present
    if (j.fsr.valid && j.fsr.fresh && j.fsr.sl_frame_id) j.sl_frame = j.fsr.sl_frame_id;
    if (crop) {
        j.has_crop = 1;
        for (int i = 0; i < 4; i++) j.crop[i] = crop[i];
    }
    vk_upload_flush(0);   // an upload vk_texture_get just recorded goes before the blit
    plat_mutex_lock(&pl);
    if (!present_thread) {
        if (!plat_thread_spawn(present_main, NULL, "vk present", 0)) rt_fatal("vk: cannot start the present thread");
        present_thread = 1;
    }
    while (pending) plat_cond_wait(&pcv, &pl);   // one present in waiting at most
    j.seq = ++p_seq;
    job = j;
    pending = 1;
    plat_cond_broadcast(&pcv);
    plat_mutex_unlock(&pl);
    if (rdoc_active()) { vk_present_drain(); rdoc_after_present(frame); }
}

// ---- Asynchronous replay
enum { RI_SUBMIT, RI_PRESENT, RI_RELEASE };
typedef struct {
    int kind, n, has_crop, crop[4];
    uint64_t value, submit_no, at, queued, sl_frame;
    uint64_t *h;
    void *mcap, *ucap;  // RI_SUBMIT: the submit-time captures (vk_mem_capture, vk_usnap_capture)
    const void **progs; // RI_SUBMIT: the programs its replay may read (vk_usnap_programs, a copy); nprogs -1: any
    int nprogs;
    const tex_t *tex;   // RI_RELEASE, RI_PRESENT: a copy the item owns (the game may reuse the object's memory)
} ReplayItem;
#define RQ_CAP 1024   // a frame queues 1 submit and 1 present, and up to a few hundred releases
enum { DR_POOL_FINI, DR_MAP_VIRTUAL, DR_TEX_RELEASE, DR_PROG_RELEASE, DR_PROG_COPY, DR_FINISH, DR_READ_TEXELS,
       DR_WRITE_TEXELS, DR_GUEST_READ, DR_FRAME, DR_FULL, DR_CHECK, DR_N };
static const char *const dr_name[DR_N] = {
    "pool_fini", "map_virtual", "texture_release (queued)", "program_release", "program_release (copied)", "finish",
    "read_texels (writer fence)", "write_texels", "guest_read (writer fence)", "frame bound", "queue full",
    "check drain"};

static PlatMutex rl = PLAT_MUTEX_INIT;
static PlatCond rcv = PLAT_COND_INIT;   // item queued, item taken, item done
static ReplayItem rq[RQ_CAP];
static int rq_head, rq_n, r_busy, r_started;
static uint64_t r_presents_queued, r_presents_done, r_submit_done, game_frames;
static ReplayItem r_cur;   // the item the replay thread runs while r_busy (its programs for vk_be_program_release)
static void prog_copies_drop(uint64_t done);
// Under rl: calls, calls that waited and the time waited per cause, since the last replay_log line and over the run.
static uint64_t dr_calls[DR_N], dr_waits[DR_N], dr_ns[DR_N], dr_tcalls[DR_N], dr_twaits[DR_N], dr_tns[DR_N];
static uint64_t pc_copy_ns, pc_copy_calls, pc_tcopy_ns, pc_tcopy_calls;   // prog_copy build time (added under rl), window and run
static uint32_t pc_drop_gen;   // rl: bumped before copies are freed, so resolve-cache entries cannot outlive them
static uint64_t rs_calls, rs_hits, rs_tcalls, rs_thits;   // vk_prog_resolve calls/hits, window and run (atomics)
// XC2_REPLAY_CHECK: ReadTexels compared with a read after a full drain (under rl): checked, differing, differing
// although no submission recorded a write to the texture in between, differing with the queue idle at the first read.
static uint64_t ck_reads, ck_diff, ck_diff_unexplained, ck_diff_idle;

// On by default where every buffer the GPU reads is a submit-time copy (vk_mem_snapshots: the VRAM mirrors with staged
// captures): Goldmouth on an RTX 4070 Laptop, 75 fps on the submitting thread, 99 on the replay thread. Elsewhere the
// frame guard waits for the GPU each frame, and the replay thread only adds latency (63 fps there with the guard), so
// it stays off unless XC2_REPLAY_ASYNC is set.
int vk_replay_async(void) {
    static int on = -1;
    if (on < 0) {
        vk_sync_start();   // the memory mode is chosen with the device
        int set = cfg_is_set("XC2_REPLAY_ASYNC"), snap = vk_mem_snapshots();
        on = set ? cfg_bool("XC2_REPLAY_ASYNC") : snap;
        rt_log("vk: replay %s (XC2_REPLAY_ASYNC=%d%s)",
               on ? (cfg_bool("XC2_FRAME_BOUND") ? "on its own thread, at most one frame behind the game"
                                                  : "on its own thread, the frame bound off (XC2_FRAME_BOUND=0)")
                  : "on the submitting thread", on,
               set ? "" : snap ? ", auto: submit-time copies" : ", auto: the GPU reads guest memory live");
    }
    return on;
}

// The back end under the recorder's wrapper (replay_rec.c), or b itself.
const GfxBackend *rec_unwrap(const GfxBackend *b);

// The front end's view (nvn_api_core.c, nvn_api_cmd.c): replay is asynchronous only on this back end. gfx_backend() is
// the recorder's wrapper, so the check looks through it to the back end the calls go to.
int gfx_replay_async(void) { return rec_unwrap(gfx_backend()) == &gfx_vulkan_backend && vk_replay_async(); }

// The newest submit number (nvn_submit_count) whose replay is done: recording copies it used may be freed.
uint64_t gfx_replayed_submits(void) {
    if (!gfx_replay_async()) return nvn_submit_count();
    plat_mutex_lock_shared(&rl);
    uint64_t v = r_submit_done;
    plat_mutex_unlock_shared(&rl);
    return v;
}

static uint64_t submit_sync(const uint64_t *handles, int n, uint64_t sl_frame) {
    vk_sync_start();
    vk_present_drain();
    vk_texture_new_submit();
    // The simulation may already be on the next frame. Use the frame ID saved at submission for markers.
    vk_sl_set_replay_frame(sl_frame);
    vk_sl_marker(VK_SL_MARKER_RENDER_START, sl_frame);
    uint64_t f = vk_sync_submit(handles, n);
    vk_sl_marker(VK_SL_MARKER_RENDER_END, sl_frame);
    return f;
}

// XC2_WAIT_SITES=1 (diagnostics): the replay thread's busy time, by item kind, logged every 2 s.
static void replay_busy(int kind, uint64_t t0, uint64_t t1) {
    static int on = -1;
    static uint64_t since, ns[3], n[3];
    if (on < 0) on = getenv("XC2_WAIT_SITES") && !strcmp(getenv("XC2_WAIT_SITES"), "1");
    if (!on) return;
    int k = kind == RI_SUBMIT ? 0 : kind == RI_RELEASE ? 1 : 2;
    ns[k] += t1 - t0, n[k]++;
    if (!since) since = t0;
    if (t1 - since > 2000000000ull) {
        double span = (double)(t1 - since);
        rt_log("vk: replay thread busy %.0f%% in %.1f s: submits %llu (%.0f%%, %.2f ms each), releases %llu (%.0f%%), "
               "presents %llu (%.0f%%, %.2f ms each)", 100.0 * (ns[0] + ns[1] + ns[2]) / span, span / 1e9,
               (unsigned long long)n[0], 100.0 * ns[0] / span, n[0] ? ns[0] / 1e6 / n[0] : 0.0,
               (unsigned long long)n[1], 100.0 * ns[1] / span, (unsigned long long)n[2], 100.0 * ns[2] / span,
               n[2] ? ns[2] / 1e6 / n[2] : 0.0);
        memset(ns, 0, sizeof ns), memset(n, 0, sizeof n);
        since = t1;
    }
}

// XC2_FRAME_BOUND (settings table, cfg.c): 1 counts only presents toward the frame bound in vk_be_present, so the game
// queues present N once the replay thread has handled present N-1. 0 counts every item replay_main finishes that is not
// a submit, texture releases too: each release then loosens the bound by one present for good, so after the first
// release the bound never waits again, and only flight_bound (XC2_FLIGHT_MAX) and the replay queue hold the game back.
static int frame_bound_on(void) {
    static int v = -1;
    if (v < 0) {
        v = cfg_bool("XC2_FRAME_BOUND");
        rt_log("vk: frame bound: %s (XC2_FRAME_BOUND=%d)",
               v ? "one present behind the replay" : "releases count as presents", v);
    }
    return v;
}

static void replay_main(void *arg) {
    (void)arg;
    perf_replay_thread();
    flight_thread_self(0, "vk replay");
    const char *priority = cfg_get("XC2_DLSS_FG_REPLAY");
    if (priority && !strcmp(priority, "1")) plat_thread_priority(PLAT_PRIO_ABOVE_NORMAL);
    plat_mutex_lock(&rl);
    for (;;) {
        while (!rq_n) plat_cond_wait(&rcv, &rl);
        uint64_t busy0 = kern_now_ns();
        ReplayItem it = rq[rq_head];
        rq_head = (rq_head + 1) % RQ_CAP;
        rq_n--;
        r_busy = 1;
        r_cur = it;
        plat_cond_broadcast(&rcv);
        plat_mutex_unlock(&rl);
        if (it.kind == RI_SUBMIT) {
            if (it.n) vk_exec_captures(it.mcap, it.ucap);
            uint64_t f = submit_sync(it.h, it.n, it.sl_frame);
            if (f != it.value)
                rt_fatal("vk: replayed submission signalled %llu, queued as %llu", (unsigned long long)f,
                         (unsigned long long)it.value);
            free(it.h);
        } else if (it.kind == RI_RELEASE) {
            vk_present_drain();
            vk_texture_release(it.tex);
            free((void *)it.tex);
        } else {
            uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
            vk_capture_frame(frame);
            stop_at_frame(frame);
            vk_sl_set_replay_frame(it.sl_frame);
            present_image(it.tex, it.has_crop ? it.crop : NULL, it.at, it.queued, frame, it.value);
            free((void *)it.tex);
        }
        replay_busy(it.kind, busy0, kern_now_ns());
        plat_mutex_lock(&rl);
        if (it.kind == RI_SUBMIT) r_submit_done = it.submit_no, prog_copies_drop(r_submit_done);
        else if (it.kind == RI_PRESENT || !frame_bound_on()) r_presents_done++;
        r_busy = 0;
        free(it.progs);   // under rl: vk_be_program_release reads r_cur's list under it
        r_cur = (ReplayItem){0};
        plat_cond_broadcast(&rcv);
    }
    return;
}

static void wait_counted(int why, uint64_t t0) {   // rl held
    uint64_t d = kern_now_ns() - t0;
    dr_waits[why]++, dr_twaits[why]++;
    dr_ns[why] += d, dr_tns[why] += d;
    perf_end(PERF_DRAIN, t0);
    perf_why(why == DR_FRAME ? PERF_WHY_FRAME : why == DR_FULL ? PERF_WHY_FULL : PERF_WHY_OTHER, d);
}

// A guest thread waiting for the replay gives its virtual core up, as around any blocking host wait (NVN_BLOCKING):
// guest_read (memcpy, pool invalidate), pool and texture finalize run without it, and a drain lasts up to a replay.
// Called and returning with rl held; rl is not held while the core is taken back.
static int core_away_unlocked(void) {
    plat_mutex_unlock(&rl);
    int away = kern_core_away();
    plat_mutex_lock(&rl);
    return away;
}
static void core_back_unlocked(int *away) {
    if (!*away) return;
    plat_mutex_unlock(&rl);
    kern_core_back(away);
    plat_mutex_lock(&rl);
}

// Queues an item (waits while the queue is full) and returns its value, reserved under rl so values follow queue order.
static uint64_t replay_enqueue(ReplayItem *it) {
    plat_mutex_lock(&rl);
    if (!r_started) {
        if (!plat_thread_spawn(replay_main, NULL, "vk replay", 0)) rt_fatal("vk: cannot start the replay thread");
        r_started = 1;
    }
    // rl is dropped while the core is taken back, and another thread may fill the queue again meanwhile: check again.
    while (rq_n == RQ_CAP) {
        uint64_t p0 = perf_begin();
        dr_calls[DR_FULL]++, dr_tcalls[DR_FULL]++;
        int away = core_away_unlocked();
        while (rq_n == RQ_CAP) plat_cond_wait(&rcv, &rl);
        wait_counted(DR_FULL, p0);
        core_back_unlocked(&away);
    }
    it->value = it->kind == RI_RELEASE ? 0 : vk_sync_reserve();   // a release signals nothing
    rq[(rq_head + rq_n) % RQ_CAP] = *it;
    rq_n++;
    plat_cond_broadcast(&rcv);
    plat_mutex_unlock(&rl);
    return it->value;
}

// Returns once every queued item was replayed and submitted. Back-end entries only: the replay thread never calls them.
static void replay_drain(int why) {
    if (!gfx_replay_async()) return;
    plat_mutex_lock(&rl);
    dr_calls[why]++, dr_tcalls[why]++;
    if (rq_n || r_busy) {
        uint64_t p0 = perf_begin();
        int away = core_away_unlocked();
        while (rq_n || r_busy) plat_cond_wait(&rcv, &rl);
        wait_counted(why, p0);
        core_back_unlocked(&away);
    }
    plat_mutex_unlock(&rl);
}

// What made the game wait for the replay: since the last line (every 1800 game frames), or over the run (at exit).
static void replay_log(uint64_t frame, int total) {
    char buf[1024];
    int k = 0;
    plat_mutex_lock(&rl);
    const uint64_t *c = total ? dr_tcalls : dr_calls, *w = total ? dr_twaits : dr_waits, *t = total ? dr_tns : dr_ns;
    for (int i = 0; i < DR_N && k < (int)sizeof buf - 96; i++)
        if (c[i] || w[i])
            k += snprintf(buf + k, sizeof buf - (size_t)k, "%s %s %llu calls, %llu waited %.1f ms", k ? ";" : "", dr_name[i],
                          (unsigned long long)c[i], (unsigned long long)w[i], t[i] / 1e6);
    if ((total ? pc_tcopy_calls : pc_copy_calls) && k < (int)sizeof buf - 96)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "%sprogram copies %llu, %.1f ms building", k ? "; " : "",
                      (unsigned long long)(total ? pc_tcopy_calls : pc_copy_calls),
                      (total ? pc_tcopy_ns : pc_copy_ns) / 1e6);
    pc_copy_ns = pc_copy_calls = 0;
    if ((total ? rs_tcalls : rs_calls) && k < (int)sizeof buf - 96)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "%sprog resolves %llu, %llu cached", k ? ";" : "",
                      (unsigned long long)(total ? rs_tcalls : rs_calls), (unsigned long long)(total ? rs_thits : rs_hits));
    __atomic_store_n(&rs_calls, 0, __ATOMIC_RELAXED), __atomic_store_n(&rs_hits, 0, __ATOMIC_RELAXED);
    if (ck_reads && k < (int)sizeof buf - 128)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "; check (run): %llu reads, %llu differ, %llu without a recorded write, %llu with the queue idle",
                      (unsigned long long)ck_reads, (unsigned long long)ck_diff, (unsigned long long)ck_diff_unexplained,
                      (unsigned long long)ck_diff_idle);
    memset(dr_calls, 0, sizeof dr_calls);
    memset(dr_waits, 0, sizeof dr_waits);
    memset(dr_ns, 0, sizeof dr_ns);
    plat_mutex_unlock(&rl);
    rt_log("vk: replay queue %s frame %llu:%s", total ? "over the run to" : "at", (unsigned long long)frame,
           k ? buf : " no waits");
}

// The run total, once: the game exits through prof_write (boot.c _exit, the window close), probes through
// vk_backend_shutdown.
void gfx_exit_log(void) {
    static int32_t done;
    if (gfx_replay_async() && r_started && !plat_xchg32(&done, 1)) replay_log(game_frames, 1);
}

static void vk_be_present(const tex_t *t, const int crop[4], uint64_t at_ns) {
    vk_sync_start();
    if (!gfx_replay_async()) {
        uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
        vk_capture_frame(frame);
        stop_at_frame(frame);
        perf_present(frame);   // before vk_exec_frame_log, which resets the frame's exec counts the flight recorder reads
        vk_sl_set_replay_frame(vk_sl_current_frame());
        present_image(t, crop, at_ns, kern_now_ns(), frame, 0);
        return;
    }
    // Frame bound: the replay thread handled the previous present before this one is queued.
    plat_mutex_lock(&rl);
    dr_calls[DR_FRAME]++, dr_tcalls[DR_FRAME]++;
    if (r_presents_done < r_presents_queued) {
        uint64_t p0 = perf_begin();
        while (r_presents_done < r_presents_queued) plat_cond_wait(&rcv, &rl);
        wait_counted(DR_FRAME, p0);
    }
    r_presents_queued++;
    plat_mutex_unlock(&rl);
    uint64_t frame = ++game_frames;
    perf_present(frame);
    if (frame % 1800 == 0) replay_log(frame, 0);
    // A copy, as a release takes: the game may reuse the texture object's memory before the replay presents it. The texture
    // table keys on the descriptor's fields and keeps its own copy of the descriptor (vk_texture.c make_key, entry_of), so the
    // present names the image the game presented, and the replay frees the copy after the present.
    tex_t *copy = malloc(sizeof *copy);
    if (!copy) rt_fatal("vk: out of memory (replay queue)");
    memcpy(copy, t, sizeof *copy);
    ReplayItem it = {.kind = RI_PRESENT, .tex = copy, .at = at_ns, .queued = kern_now_ns(),
                     .sl_frame = vk_sl_current_frame()};
    if (crop) {
        it.has_crop = 1;
        for (int i = 0; i < 4; i++) it.crop[i] = crop[i];
    }
    replay_enqueue(&it);
}

// vk_pipeline.c drops a released program's pipelines here.
WEAK void vk_program_release(const prog_t *p) { (void)p; }

static int vk_be_pool_init(pool_t *p) { vk_sync_start(); return vk_pool_init(p); }
// Submit-time captures (vk_be_submit) name the mirrored pools' records: a pool is finalized with the capture lock held,
// after the queued submissions have used their captures, so none is taken or queued with a record that goes.
static PlatMutex cap_lock = PLAT_MUTEX_INIT;
static uint64_t last_capture_fence;

static void vk_be_pool_fini(pool_t *p) {
    vk_sync_start();
    plat_mutex_lock(&cap_lock);
    replay_drain(DR_POOL_FINI);
    vk_present_drain();
    vk_pool_fini(p);
    plat_mutex_unlock(&cap_lock);
}
static int vk_be_pool_map_virtual(pool_t *v, int n, const void *requests) {
    vk_sync_start();
    replay_drain(DR_MAP_VIRTUAL);
    vk_present_drain();
    return vk_pool_map_virtual(v, n, requests);
}
static void vk_be_texture_register(int id, const tex_t *t, const view_t *v) { vk_sync_start(); vk_texture_register(id, t, v); }
static void vk_be_sampler_register(int id, const samp_par *s) { vk_sync_start(); vk_sampler_register(id, s); }
// Asynchronous: the release is queued behind the submissions before it, so their replay still resolves the texture's
// slots to its image (a released slot follows another live texture at the storage), and the ones after it see it
// released, the order of the synchronous replay. vk_texture_release reads only the object's key fields: a copy.
static void vk_be_texture_release(const tex_t *t) {
    vk_sync_start();
    if (!gfx_replay_async()) {
        vk_present_drain();
        vk_sync_texture_release(t);
        return;
    }
    if (!t || !t->mem) return;
    tex_t *copy = malloc(sizeof *copy);
    if (!copy) rt_fatal("vk: out of memory (replay queue)");
    *copy = *t;
    ReplayItem it = {.kind = RI_RELEASE, .tex = copy};
    plat_mutex_lock(&rl);
    dr_calls[DR_TEX_RELEASE]++, dr_tcalls[DR_TEX_RELEASE]++;
    plat_mutex_unlock(&rl);
    replay_enqueue(&it);
}
// rl held: the replay of submission item q may read program p.
static int item_reads(const ReplayItem *q, const prog_t *p) {
    if (q->kind != RI_SUBMIT) return 0;
    if (q->nprogs < 0) return 1;
    int a = 0, b = q->nprogs;   // sorted by address
    while (a < b) {
        int k = (a + b) / 2;
        if ((uintptr_t)q->progs[k] < (uintptr_t)p) a = k + 1;
        else b = k;
    }
    return a < q->nprogs && q->progs[a] == (const void *)p;
}

// ---- programs released while queued submissions may read them
// Copies of released programs (VkProgCopy), under rl; pc_n is also read without it as a fast check by the replay.
// pc_gen counts the copies made, pc_acked the last count the replay saw between two ops (vk_prog_between_ops).
#define PROG_CTL 0x880   // the control section (gfx_shader.c hashes all of it)
static VkProgCopy **pc;
static int pc_n, pc_cap;
static uint32_t pc_gen, pc_acked;

// No lock held: a copy of p's control sections and code, NULL when it cannot be made (the caller waits as
// before). The caller owns p (it releases it after), and the replay only reads p meanwhile, so building the copy
// needs no lock; registration under rl (prog_register) publishes it atomically with the need rescanned there.
static VkProgCopy *prog_build(const prog_t *p) {
    uint32_t n = p->nstage < 6 ? p->nstage : 6, len[6] = {0};
    size_t total = sizeof(VkProgCopy);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *c = p->sd[i].control;
        if (!c || !p->sd[i].data) continue;
        memcpy(&len[i], c + 0x704, 4);
        if (len[i] > (64u << 20)) return NULL;   // not a code length
        total += PROG_CTL + len[i];
    }
    VkProgCopy *k = malloc(total);
    if (!k) return NULL;
    memset(k, 0, sizeof *k);
    k->p = *p, k->p.magic = VK_PROG_COPY_MAGIC, k->orig = p;
    uint8_t *m = (uint8_t *)(k + 1);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *c = p->sd[i].control;
        if (!c || !p->sd[i].data) continue;
        memcpy(m, c, PROG_CTL), k->p.sd[i].control = m, m += PROG_CTL;
        memcpy(m, (const void *)(uintptr_t)p->sd[i].data, len[i]), k->code[i] = m, m += len[i];
    }
    return k;
}

// rl held: publishes k as the copy the submissions up to need bind. 0 when the copy list cannot grow.
static int prog_register(VkProgCopy *k, uint64_t need) {
    if (pc_n == pc_cap) {
        int cap = pc_cap ? pc_cap * 2 : 16;
        VkProgCopy **q = realloc(pc, sizeof *q * (size_t)cap);
        if (!q) return 0;
        pc = q, pc_cap = cap;
    }
    k->need = need;
    pc[pc_n] = k;
    __atomic_store_n(&pc_n, pc_n + 1, __ATOMIC_RELEASE);
    return 1;
}

// rl held: the newest submission that may read p, queued or running; *running when the running one does.
static uint64_t prog_need(const prog_t *p, int *running) {
    uint64_t need = 0;
    for (int i = 0; i < rq_n; i++) {
        const ReplayItem *q = &rq[(rq_head + i) % RQ_CAP];
        if (item_reads(q, p) && q->submit_no > need) need = q->submit_no;
    }
    *running = r_busy && item_reads(&r_cur, p);
    if (*running && r_cur.submit_no > need) need = r_cur.submit_no;
    return need;
}

// rl held, replay thread: the copies no submission from done + 1 on can bind. The replay rebinds at the start of every
// submission (vk_exec_record), so a copy whose submissions all ended is no longer bound.
static void prog_copies_drop(uint64_t done) {
    int any = 0;
    for (int i = 0; i < pc_n; i++) any |= pc[i]->need < done;
    if (any) __atomic_store_n(&pc_drop_gen, __atomic_load_n(&pc_drop_gen, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
    int k = 0;
    for (int i = 0; i < pc_n; i++) {
        if (pc[i]->need < done) free(pc[i]);
        else pc[k++] = pc[i];
    }
    if (k != pc_n) __atomic_store_n(&pc_n, k, __ATOMIC_RELEASE);
}

// Per-thread resolve cache: the scans below run per bind op and take rl shared, exactly during the streaming
// bursts when copies exist. An entry is valid only for the (pc_gen, drop_gen, submit_no) it was computed
// under, re-read after the check: a drop bumps drop_gen before freeing, and a copy a submission at s can
// bind has need >= s, so it cannot be dropped while that submission records. A registration racing a hit
// is picked up by vk_prog_between_ops' pc_gen re-resolve, as with the locked scan.
typedef struct { const prog_t *in, *out; uint32_t pc_gen, drop_gen; uint64_t submit_no; int valid; } ResolveHit;
static _Thread_local ResolveHit resolve_cache[256];

const prog_t *vk_prog_resolve(const prog_t *p) {
    if (!p || !__atomic_load_n(&pc_n, __ATOMIC_ACQUIRE)) return p;
    __atomic_add_fetch(&rs_calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rs_tcalls, 1, __ATOMIC_RELAXED);
    uint32_t g1 = __atomic_load_n(&pc_gen, __ATOMIC_ACQUIRE), d1 = __atomic_load_n(&pc_drop_gen, __ATOMIC_ACQUIRE);
    uint64_t s = r_cur.submit_no;
    ResolveHit *h = &resolve_cache[((uintptr_t)p * 0x9E3779B97F4A7C15ull >> 56) & 255];
    if (h->valid && h->in == p && h->pc_gen == g1 && h->drop_gen == d1 && h->submit_no == s &&
        __atomic_load_n(&pc_drop_gen, __ATOMIC_ACQUIRE) == d1 && __atomic_load_n(&pc_gen, __ATOMIC_ACQUIRE) == g1) {
        __atomic_add_fetch(&rs_hits, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&rs_thits, 1, __ATOMIC_RELAXED);
        return h->out;
    }
    plat_mutex_lock_shared(&rl);
    const prog_t *orig = p, *best = NULL;
    for (int i = 0; i < pc_n; i++)
        if (&pc[i]->p == p) orig = pc[i]->orig;   // carried over from an earlier submission: resolved again
    uint64_t need = UINT64_MAX;
    for (int i = 0; i < pc_n; i++)
        if (pc[i]->orig == orig && pc[i]->need >= s && pc[i]->need < need) best = &pc[i]->p, need = pc[i]->need;
    plat_mutex_unlock_shared(&rl);
    const prog_t *out = best ? best : orig;
    // Tag with the generations the scan ran under (g1, d1), not fresh ones: a registration between the
    // unlock and here bumped pc_gen, and tagging its new value would validate a result computed without it.
    *h = (ResolveHit){p, out, g1, d1, s, 1};
    return out;
}

void vk_prog_between_ops(const prog_t **bound) {
    static uint32_t seen;   // replay thread only
    uint32_t g = __atomic_load_n(&pc_gen, __ATOMIC_ACQUIRE);
    if (g == seen) return;
    seen = g;
    *bound = vk_prog_resolve(*bound);
    plat_mutex_lock(&rl);
    pc_acked = g;
    plat_cond_broadcast(&rcv);
    plat_mutex_unlock(&rl);
}

// Finalize and SetShaders on a program: the replay reads a bound program's control blocks and code from guest memory
// (vk_exec_draw.c find_stage, shader_for), which the game may free or reuse once the call returns. Asynchronous: when
// a queued submission may read p (it binds p, or starts with p bound: vk_usnap_programs), the call copies p, its
// control sections and its code (prog_copy), and the replay of those submissions binds the copy (vk_prog_resolve). It
// then waits only while the replay runs an op of a submission that reads p, which may hold p itself, until that op
// ends. Waiting until those submissions were replayed took 4 to 5 ms a time, about every sixth frame in battles and
// cutscenes, and put nearly all of those frames over 15 ms. XC2_PROG_COPY=0 waits so, as when a copy cannot be made.
static void vk_be_program_release(const prog_t *p) {
    if (gfx_replay_async()) {
        static int copy_on = -1;
        if (copy_on < 0) copy_on = cfg_bool("XC2_PROG_COPY");
        plat_mutex_lock(&rl);
        int running;
        uint64_t need = prog_need(p, &running), done = r_submit_done;
        plat_mutex_unlock(&rl);
        VkProgCopy *k = NULL;
        uint64_t copy_ns = 0;
        if (need > done && copy_on) {   // built without rl: the scan above only sizes it, registration rescans
            uint64_t copy0 = kern_now_ns();
            k = prog_build(p);
            copy_ns = kern_now_ns() - copy0;
        }
        int copied = 0;
        if (k) {
            plat_mutex_lock(&rl);
            pc_copy_ns += copy_ns, pc_copy_calls++, pc_tcopy_ns += copy_ns, pc_tcopy_calls++;
            need = prog_need(p, &running);
            if (need > r_submit_done && prog_register(k, need)) {
                copied = 1;
                dr_calls[DR_PROG_COPY]++, dr_tcalls[DR_PROG_COPY]++;
                uint32_t g = pc_gen + 1;   // written under rl only
                __atomic_store_n(&pc_gen, g, __ATOMIC_RELEASE);
                if (running) {   // until the replay is between two ops of that submission, or past it
                    uint64_t run_no = r_cur.submit_no, p0 = perf_begin();
                    int away = core_away_unlocked();
                    while (r_busy && r_cur.kind == RI_SUBMIT && r_cur.submit_no == run_no &&
                           (int32_t)(pc_acked - g) < 0)
                        plat_cond_wait(&rcv, &rl);
                    wait_counted(DR_PROG_COPY, p0);
                    core_back_unlocked(&away);
                }
            }
            plat_mutex_unlock(&rl);
            if (!copied) free(k);   // the replay passed every submission reading p while the copy was built
        }
        if (!copied) {
            plat_mutex_lock(&rl);
            need = prog_need(p, &running);   // the queue may have grown while a copy was being built without rl
            dr_calls[DR_PROG_RELEASE]++, dr_tcalls[DR_PROG_RELEASE]++;
            if (need > r_submit_done) {
                uint64_t p0 = perf_begin();
                int away = core_away_unlocked();
                while (r_submit_done < need) plat_cond_wait(&rcv, &rl);
                wait_counted(DR_PROG_RELEASE, p0);
                core_back_unlocked(&away);
            }
            plat_mutex_unlock(&rl);
        }
    }
    vk_program_release(p);
}
// A submission's submit-time captures (its uniform arenas, the mirror staging) live until its fence completes, and
// a GPU that falls behind lets them pile up: a paused game kept submitting while the menu was open, and issue 27
// held 888 MiB in 222 arenas that way. Past XC2_FLIGHT_MAX values queued or in flight (a value per submission and per
// present) the submitting thread waits for the oldest, which bounds the backlog without the per-frame GPU wait the
// frame guard would add in the steady state. 0 turns it off.
#define FLIGHT_MAX_DEFAULT 6   // values: a frame queues one submit and one present, so this is about three frames
static void flight_bound(void) {
    static int max = -1;
    if (max < 0) {
        const char *e = cfg_get("XC2_FLIGHT_MAX");
        max = e && *e ? atoi(e) : FLIGHT_MAX_DEFAULT;
    }
    if (max <= 0) return;
    uint64_t ahead = vk_sync_reserved(), done = vk_sync_fence_done();
    if (ahead > done + (uint64_t)max) vk_sync_fence_wait_at(ahead - (uint64_t)max, UINT64_MAX, "flight_bound");
}

static void wait_capture_writeback(void) {
    if (last_capture_fence > vk_sync_fence_done() &&
        !vk_sync_fence_wait_at(last_capture_fence, 200000000ull, "capture_writeback")) {
        static int warned;
        if (!warned) rt_log("vk: mirror write-back pending after 200 ms, keeping in-flight ranges protected");
        warned = 1;
    }
}

static uint64_t finish_capture_submit(uint64_t submitted, int guard) {
    if (guard == 2) wait_capture_writeback();
    if (guard) last_capture_fence = submitted;
    plat_mutex_unlock(&cap_lock);
    flight_bound();
    return submitted;
}

// Everything the GPU reads from guest memory for a submission is copied here, in the game's submit call (the mirrors'
// written pages, the uniform ranges it binds: vk_mem_capture, vk_usnap_capture), under the capture lock so captures
// follow queue order, and handed to the replay with it: the game rewrites vertex, storage and uniform data for its next
// frame with no fence, while the replay may record this one up to a frame later. Asynchronous: the handles
// (nvn_submit_prepare_async ran under the front end's submit lock) are copied and queued; the value returned is the one
// the replay will signal.
static uint64_t vk_be_submit(const uint64_t *handles, int n) {
    vk_sync_start();
    plat_mutex_lock(&cap_lock);
    static int guard = -1;
    if (guard < 0) guard = cfg_int("XC2_MIRROR_WRITEBACK_GUARD");
    int capture_guard = n > 0 && vk_mirror_on && vk_mem_snapshots() ? guard : 0;
    if (capture_guard == 1) wait_capture_writeback();
    void *mcap = n ? vk_mem_capture() : NULL;
    void *ucap = n ? vk_usnap_capture(mcap, handles, n) : NULL;
    if (!gfx_replay_async()) {
        if (n) vk_exec_captures(mcap, ucap);
        return finish_capture_submit(submit_sync(handles, n, vk_sl_current_frame()), capture_guard);
    }
    ReplayItem it = {.kind = RI_SUBMIT, .n = n, .submit_no = nvn_submit_count(), .mcap = mcap, .ucap = ucap,
                     .sl_frame = vk_sl_current_frame()};
    if (n) {   // copied before the queue: the replay frees the capture
        const void *const *pl;
        it.nprogs = vk_usnap_programs(ucap, &pl);
        if (it.nprogs > 0) {
            if (!(it.progs = malloc(sizeof *it.progs * (size_t)it.nprogs))) rt_fatal("vk: out of memory (replay queue)");
            memcpy(it.progs, pl, sizeof *it.progs * (size_t)it.nprogs);
        }
    }
    if (n > 0) {
        it.h = malloc(sizeof *it.h * (size_t)n);
        if (!it.h) rt_fatal("vk: out of memory (replay queue)");
        memcpy(it.h, handles, sizeof *it.h * (size_t)n);
    }
    return finish_capture_submit(replay_enqueue(&it), capture_guard);
}
static void vk_be_finish(void) { vk_sync_start(); replay_drain(DR_FINISH); vk_present_drain(); vk_sync_finish(); }
static int replay_check(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("XC2_REPLAY_CHECK");
        on = e && strcmp(e, "0");
        if (on) rt_log("vk: XC2_REPLAY_CHECK: every ReadTexels is read again after a full replay drain and compared");
    }
    return on;
}

// ReadTexels with the replay queued: waits for the newest submission recorded to write the texture (replayed and
// completed), not for the whole queue. The readback copy goes through the upload batch on the same queue, after every
// submission the replay has submitted. Submissions still queued or being recorded run after the copy, as on hardware
// when the GPU has not reached them yet: the game only sees their texels after waiting on a sync, and every sync
// value covers replay and GPU, so a read the game synchronised sees them. XC2_REPLAY_CHECK compares with a full drain.
static void vk_be_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row,
                              uint64_t img) {
    vk_sync_start();
    if (!gfx_replay_async()) {
        vk_read_texels(t, v, r, dst, row, img);
        return;
    }
    uint64_t f = vk_texture_last_write(t);
    plat_mutex_lock(&rl);
    dr_calls[DR_READ_TEXELS]++, dr_tcalls[DR_READ_TEXELS]++;
    int idle = !rq_n && !r_busy;
    plat_mutex_unlock(&rl);
    if (f && vk_sync_fence_done() < f) {
        uint64_t t0 = kern_now_ns();
        vk_sync_fence_wait_at(f, UINT64_MAX, "read_texels");
        uint64_t d = kern_now_ns() - t0;
        plat_mutex_lock(&rl);
        dr_waits[DR_READ_TEXELS]++, dr_twaits[DR_READ_TEXELS]++;
        dr_ns[DR_READ_TEXELS] += d, dr_tns[DR_READ_TEXELS] += d;
        plat_mutex_unlock(&rl);
    }
    vk_read_texels(t, v, r, dst, row, img);
    if (!replay_check()) return;
    size_t n = vk_texture_texel_span(t, v, r, row, img);
    uint8_t *again = n ? malloc(n) : NULL;
    if (!again) return;
    memcpy(again, dst, n);   // bytes between the rows stay the caller's
    uint64_t f0 = vk_texture_last_write(t);
    replay_drain(DR_CHECK);
    uint64_t f1 = vk_texture_last_write(t);
    vk_read_texels(t, v, r, again, row, img);
    int differ = memcmp(again, dst, n) != 0;
    static volatile int32_t n_logged;
    if (differ && plat_inc32(&n_logged) <= 40) {
        size_t at = 0;
        while (at < n && again[at] == dst[at]) at++;
        rt_log("vk: replay check: ReadTexels of %p (format %#x, %dx%dx%d at %d,%d,%d) differs at byte %zu of %zu; writer "
               "fence %llu at the read, %llu after the drain, done %llu; queue %s at the read",
               (void *)t->mem, t->d.format, r->width, r->height, r->depth, r->xoffset, r->yoffset, r->zoffset, at, n,
               (unsigned long long)f0, (unsigned long long)f1, (unsigned long long)vk_sync_fence_done(), idle ? "idle" : "busy");
    }
    plat_mutex_lock(&rl);
    ck_reads++;
    if (differ) {
        ck_diff++;
        if (f1 == f0) ck_diff_unexplained++;
        if (idle) ck_diff_idle++;
    }
    plat_mutex_unlock(&rl);
    free(again);
}
static void vk_be_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row,
                               uint64_t img) {
    vk_sync_start();
    replay_drain(DR_WRITE_TEXELS);
    vk_present_drain();
    vk_write_texels(t, v, r, src, row, img);
}
static void vk_be_guest_written(uint64_t addr, uint64_t size) { vk_sync_start(); vk_guest_written(addr, size); }
// A CPU read of GPU-written mirrored storage (memcpy, pool invalidate). With the replay queued it waits for the newest
// submission recorded to write the textures there, not for the whole queue: the write-back copy then runs after their
// renders, and clears gpu_dirty only for content that is on the queue. Submissions not replayed yet render after the
// copy, as on hardware when the GPU has not reached them; they mark the texture dirty again for a later read.
static void vk_be_guest_read(uint64_t addr, uint64_t size) {
    if (!vk_texture_cpu_stale(addr, size)) return;
    vk_sync_start();
    if (gfx_replay_async()) {
        uint64_t f = vk_texture_dirty_fence(addr, size);
        plat_mutex_lock(&rl);
        dr_calls[DR_GUEST_READ]++, dr_tcalls[DR_GUEST_READ]++;
        plat_mutex_unlock(&rl);
        if (f && vk_sync_fence_done() < f) {
            uint64_t t0 = kern_now_ns();
            NVN_BLOCKING();
            vk_sync_fence_wait_at(f, UINT64_MAX, "guest_read");
            uint64_t d = kern_now_ns() - t0;
            plat_mutex_lock(&rl);
            dr_waits[DR_GUEST_READ]++, dr_twaits[DR_GUEST_READ]++;
            dr_ns[DR_GUEST_READ] += d, dr_tns[DR_GUEST_READ] += d;
            plat_mutex_unlock(&rl);
        }
    }
    vk_present_drain();
    vk_texture_write_back(addr, size);
}
// After a fence wait: the value is done, so its replay is too; a later submission the replay records meanwhile marks
// its targets with a later fence, which write_back_small leaves alone. No drain.
static void vk_be_cpu_synced(uint64_t fence) {
    if (!vk_texture_small_dirty()) return;
    vk_sync_start();
    vk_present_drain();
    vk_texture_write_back_small(fence);
}

static int vk_be_fence_wait(uint64_t value, uint64_t timeout_ns) {
    return vk_sync_fence_wait_at(value, timeout_ns, "nvn");
}

const GfxBackend gfx_vulkan_backend = {
    .name = "vulkan",
    .pool_init = vk_be_pool_init,
    .pool_fini = vk_be_pool_fini,
    .pool_map_virtual = vk_be_pool_map_virtual,
    .texture_register = vk_be_texture_register,
    .sampler_register = vk_be_sampler_register,
    .texture_release = vk_be_texture_release,
    .program_release = vk_be_program_release,
    .submit = vk_be_submit,
    .fence_wait = vk_be_fence_wait,
    .fence_done = vk_sync_fence_done,
    .present = vk_be_present,
    .finish = vk_be_finish,
    .read_texels = vk_be_read_texels,
    .write_texels = vk_be_write_texels,
    .guest_written = vk_be_guest_written,
    .guest_read = vk_be_guest_read,
    .cpu_synced = vk_be_cpu_synced,
};

void vk_backend_shutdown(void) {
    replay_drain(DR_FINISH);
    gfx_exit_log();
    vk_present_drain();
    vk_sync_shutdown();
    last_capture_fence = 0;
    vk_mem_shutdown();
    vk_shutdown();
}
