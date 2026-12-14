// Submission, fences and the completion thread of the Vulkan back end.
// One timeline semaphore (VkCtx.timeline) orders everything: each submission records its command handles into a
// primary command buffer (vk_exec_record) and signals the next timeline value, which is the NVN fence value
// the front end hands to syncs. The completion thread waits on the timeline and, in submit order, runs the CPU side
// effects queued for each value (event writes, counter reports, sync state), then frees the memory and texture objects whose users
// completed. A value counts as done only after its side effects ran, so a guest woken by fence_wait sees them.
//
// The submission shape (one timeline value per submission, signalled at ALL_COMMANDS, vkWaitSemaphores for waits, a
// failed wait treated as a lost device) follows LAS Recomp runtime/nvn/vulkan/exec.c:39-110, 355-397
// (https://github.com/peiikai/LASRecomp @ da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai).
// Side effects written after GPU completion, as MacNativeGames does: games/totk/third_party/d2r_gfx/gfx/nvn/hle_nvn.c:7-9
// (https://github.com/ly05010419/MacNativeGames @ b75be8cfa704df3701e86130c8ced268e79d6b11, MIT, Copyright (c) 2026
// jhaizhou; origin d2r-mobile).
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "platform/platform.h"

#define WEAK __attribute__((weak))

typedef struct { uint64_t fence; void (*fn)(void *); void *arg; } Pending;
typedef struct { VkCommandBuffer cb; uint64_t fence; } CmdSlot;   // reusable once the timeline reached fence

static PlatMutex start_lock = PLAT_MUTEX_INIT;
static int started;
static PlatThread *completion_thread;

// Submissions: one at a time, so timeline values are signalled in the order they are handed out.
static PlatMutex sub_lock = PLAT_MUTEX_INIT;
static VkCommandPool cmd_pool;
static CmdSlot *slots;
static int nslots;
static int cur_slot;          // the slot vk_sync_submit records into now (an index: take_slot may move slots)
static uint64_t cur_fence;    // the value of the submission being recorded

// Shared with the completion thread (st_lock).
static PlatMutex st_lock = PLAT_MUTEX_INIT;
static PlatCond cv_work = PLAT_COND_INIT;   // a submission, a callback or stop
static PlatCond cv_done = PLAT_COND_INIT;   // done advanced
static uint64_t issued, done;     // newest submitted value; newest value whose side effects ran
static uint64_t reserved;         // asynchronous replay: newest value handed out before its submission (>= issued)
static int stop;
static Pending *queue;            // side effects in the order they were added
static int qhead, qn, qcap;
enum { FENCE_HISTORY = 256 };
typedef struct {
    uint64_t value, frame, issued_ns, observed_ns, published_ns;
    uint64_t record_ns, recorded_ns, queue_ns, locked_ns, returned_ns;
} FenceTiming;
static FenceTiming fence_history[FENCE_HISTORY];
static int trace_fences, ws_on;

// ---- GPU time (XC2_TRACE=perf): each submission part (vk_sync_split) writes a timestamp when it starts and when it
// ends, into a ring of query pairs. The completion thread reads a pair once the part's value is reached and adds the
// part's interval to the busy time, counting overlap with the previous part once. Off (one log line) when the queue
// family has no timestamp bits or the period is 0. Upload batches (vk_memory.c) are not timed.
#define TS_PAIRS 1024
static VkQueryPool ts_pool;
static int ts_state;                       // 0 not set up, 1 on, -1 off
static double ts_period;                   // ns per tick
static uint64_t ts_mask;                   // valid bits of a timestamp
static uint32_t ts_next;                   // submitting thread (sub_lock): next pair
static volatile uint8_t ts_busy[TS_PAIRS]; // written until the completion thread read the pair
static int ts_cur = -1;                    // the pair of the part being recorded, -1 untimed
static uint64_t ts_last_end;               // completion thread: end of the latest part read (ticks)
static volatile int64_t ts_busy_ns, ts_parts, ts_missed;
// The frame the parts recorded now belong to: present_image (vk_backend.c) moves it on in submission order, so each
// part is charged to the present it precedes, whenever its timestamps are read (vk_sync_frame_mark, perf_gpu_part).
static volatile uint64_t ts_frame = 1;
static uint64_t ts_read_frame;   // completion thread: the frame of the latest part read
// On the first submission that wants timing (perf_gpu_timing: XC2_TRACE=perf or the full performance overlay).
static void ts_setup(VkCtx *c) {
    ts_state = -1;
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq ? nq : 1, sizeof *qp);
    if (!qp) return;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &nq, qp);
    uint32_t bits = c->gfx_family < nq ? qp[c->gfx_family].timestampValidBits : 0;
    free(qp);
    float period = c->props.limits.timestampPeriod;
    if (!bits || period <= 0) {
        rt_log("vk: no GPU timestamps on this queue (valid bits %u, period %.3f ns): the perf line shows no GPU time", bits, period);
        return;
    }
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                .queryCount = 2 * TS_PAIRS};
    VkResult r = vkCreateQueryPool(c->device, &qi, NULL, &ts_pool);
    if (r != VK_SUCCESS) {
        rt_log("vk: timestamp query pool failed (%d): the perf line shows no GPU time", (int)r);
        return;
    }
    ts_period = period;
    ts_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    ts_state = 1;
}

typedef struct { uint32_t pair; uint64_t frame; } TsRead;

void vk_sync_frame_mark(uint64_t frame) { __atomic_store_n(&ts_frame, frame + 1, __ATOMIC_RELAXED); }

static void ts_read_cb(void *arg) {   // completion thread, in submission order
    TsRead *t = arg;
    VkCtx *c = vk_ctx();
    // Parts are read in submission order: the first part of a later frame means every part of the earlier ones is read.
    if (t->frame > ts_read_frame) {
        perf_gpu_frame_done(t->frame - 1);
        ts_read_frame = t->frame;
    }
    uint64_t v[2];
    if (vkGetQueryPoolResults(c->device, ts_pool, 2 * t->pair, 2, sizeof v, v, sizeof v[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        uint64_t s = v[0] & ts_mask, e = v[1] & ts_mask;
        if (e >= s) {
            uint64_t from = s > ts_last_end ? s : ts_last_end;
            if (e > from) {
                int64_t ns = (int64_t)((double)(e - from) * ts_period);
                plat_add64(&ts_busy_ns, ns);
                perf_gpu_busy((uint64_t)ns);
                perf_gpu_part(t->frame, (uint64_t)ns);
            }
            if (e > ts_last_end) ts_last_end = e;
            plat_inc64(&ts_parts);
        } else plat_inc64(&ts_missed);   // the counter wrapped
    } else plat_inc64(&ts_missed);
    __atomic_store_n(&ts_busy[t->pair], 0, __ATOMIC_RELEASE);
    free(t);
}

// At the start of a command buffer (sub_lock held): the pair it times, -1 untimed.
static int ts_open(VkCommandBuffer cb) {
    if (ts_state != 1 || !perf_gpu_timing()) {
        if (ts_state || !perf_gpu_timing()) return -1;
        ts_setup(vk_ctx());   // the overlay turned full: timestamps from now on
        if (ts_state != 1) return -1;
    }
    uint32_t p = ts_next % TS_PAIRS;
    if (__atomic_load_n(&ts_busy[p], __ATOMIC_ACQUIRE)) { plat_inc64(&ts_missed); return -1; }
    ts_next++;
    ts_busy[p] = 1;
    vkCmdResetQueryPool(cb, ts_pool, 2 * p, 2);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ts_pool, 2 * p);
    return (int)p;
}

// At its end, before vkEndCommandBuffer; fence: the value whose completion covers it.
static void ts_close(VkCommandBuffer cb, int pair, uint64_t fence) {
    if (pair < 0) return;
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, 2 * (uint32_t)pair + 1);
    TsRead *t = malloc(sizeof *t);
    if (!t) rt_fatal("vk: out of memory");
    t->pair = (uint32_t)pair;
    t->frame = __atomic_load_n(&ts_frame, __ATOMIC_RELAXED);
    vk_completion_add(fence, ts_read_cb, t);
}

// The pair of the part being recorded.
static void ts_begin(VkCommandBuffer cb) { ts_cur = ts_open(cb); }

static void ts_end(VkCommandBuffer cb, uint64_t fence) {
    ts_close(cb, ts_cur, fence);
    ts_cur = -1;
}

// An empty submission records no command buffer: its pair is never written.
static void ts_drop(void) {
    if (ts_cur < 0) return;
    __atomic_store_n(&ts_busy[ts_cur], 0, __ATOMIC_RELEASE);
    ts_cur = -1;
}

static void gpu_stats(PerfGpu *g) {
    g->have_gpu = ts_state == 1;
    g->gpu_ns = (uint64_t)plat_xchg64(&ts_busy_ns, 0);
    g->gpu_parts = (uint64_t)plat_xchg64(&ts_parts, 0);
    g->gpu_missed = (uint64_t)plat_xchg64(&ts_missed, 0);
    g->have_vram = vk_mem_vram(&g->vram_used, &g->vram_budget, &g->vram_exact);
}

// Weak stand-in for vk_exec.c's replay: only empty recordings ({OP_BEGIN, OP_END}) can be submitted.
WEAK int vk_exec_record(VkCommandBuffer cb, const uint64_t *handles, int n, uint64_t fence) {
    (void)cb, (void)fence;
    for (int i = 0; i < n; i++) {
        const op_hdr *h = handles[i] ? nvn_op_first(handles[i]) : NULL;
        if (!h || h->op != OP_BEGIN || h->size < sizeof *h || nvn_op_next(h)->op != OP_END)
            rt_fatal("vk: op replay is not linked");
    }
    return 0;
}

static uint64_t completed_timeline(VkCtx *ctx, uint64_t want) {
    uint64_t submitted = __atomic_load_n(&issued, __ATOMIC_ACQUIRE);
    if (submitted <= want) return want;
    uint64_t counter = 0;
    VkResult result = vkGetSemaphoreCounterValue(ctx->device, ctx->timeline, &counter);
    if (result != VK_SUCCESS) {
        vk_device_fault_report(result);
        if (result == VK_ERROR_DEVICE_LOST) rt_fatal("vk: timeline device lost (%d)", (int)result);
        return want;
    }
    if (counter > submitted) return submitted;
    return counter > want ? counter : want;
}

static int timeline_wait_ok(VkResult result, uint64_t want, unsigned *timeouts) {
    if (result == VK_SUCCESS) {
        *timeouts = 0;
        return 1;
    }
    if (result == VK_TIMEOUT) {
        if (++*timeouts >= 300)
            rt_fatal("vk: timeline stalled at target %llu for %u consecutive 100 ms waits",
                     (unsigned long long)want, *timeouts);
        return 0;
    }
    vk_device_fault_report(result);
    rt_fatal("vk: vkWaitSemaphores failed (%d), target %llu", (int)result, (unsigned long long)want);
}

static void completion_main(void *arg) {
    VkCtx *c = arg;
    unsigned timeouts = 0;
    plat_mutex_lock(&st_lock);
    for (;;) {
        while (!stop && done == issued && !(qn && queue[qhead].fence <= done))
            plat_cond_wait(&cv_work, &st_lock);
        if (stop) break;
        uint64_t reached = done, observed_ns = 0;
        if (issued > done) {
            uint64_t want = done + 1;
            plat_mutex_unlock(&st_lock);
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &c->timeline, .pValues = &want};
            VkResult r = vkWaitSemaphores(c->device, &wi, 100000000ull);   // 100 ms: stop is checked between waits
            if (timeline_wait_ok(r, want, &timeouts)) {
                reached = completed_timeline(c, want);
                if (trace_fences) observed_ns = kern_now_ns();
            }
            plat_mutex_lock(&st_lock);
            if (reached > issued) reached = issued;
        }
        while (qn && queue[qhead].fence <= reached) {
            Pending p = queue[qhead++];
            qn--;
            plat_mutex_unlock(&st_lock);
            p.fn(p.arg);
            plat_mutex_lock(&st_lock);
        }
        if (reached > done) {
            if (trace_fences) {
                uint64_t published_ns = kern_now_ns();
                uint64_t count = reached - done;
                if (count > FENCE_HISTORY) count = FENCE_HISTORY;
                for (uint64_t offset = 0; offset < count; ++offset) {
                    FenceTiming *entry = &fence_history[(reached - offset) % FENCE_HISTORY];
                    if (entry->value == reached - offset) {
                        entry->observed_ns = observed_ns;
                        entry->published_ns = published_ns;
                    }
                }
            }
            __atomic_store_n(&done, reached, __ATOMIC_RELEASE);   // publish first: vk_mem_collect reads vk_sync_fence_done, so collecting before this left the newest batch for a later pass
            plat_cond_broadcast(&cv_done);
            plat_mutex_unlock(&st_lock);
            vk_mem_collect();
            plat_mutex_lock(&st_lock);
        }
    }
    plat_mutex_unlock(&st_lock);
    return;
}

void vk_sync_start(void) {
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&start_lock);
    if (!started) {
        if (!vk_init()) rt_fatal("vk: no usable Vulkan device (see the vk: lines above; XC2_GPU=null runs without a GPU)");
        VkCtx *c = vk_ctx();
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &cmd_pool) != VK_SUCCESS) rt_fatal("vk: submission command pool");
        if (!ts_state && perf_gpu_timing()) ts_setup(c);
        perf_gpu_stats = gpu_stats;
        uint64_t now = 0;
        VkResult counter_result = vkGetSemaphoreCounterValue(c->device, c->timeline, &now);
        if (counter_result != VK_SUCCESS) {
            vk_device_fault_report(counter_result);
            rt_fatal("vk: initial timeline query failed (%d)", (int)counter_result);
        }
        if (issued > now) {   // a new device after vk_shutdown: values keep increasing for the front end
            VkSemaphoreSignalInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = c->timeline,
                                        .value = issued};
            if (vkSignalSemaphore(c->device, &si) != VK_SUCCESS) rt_fatal("vk: timeline restart at %llu", (unsigned long long)issued);
            now = issued;
        }
        const char *trace = getenv("XC2_FENCE_TRACE");
        const char *sites = getenv("XC2_WAIT_SITES");
        plat_mutex_lock(&st_lock);
        trace_fences = trace && !strcmp(trace, "1");
        ws_on = sites && !strcmp(sites, "1");
        if (trace_fences) memset(fence_history, 0, sizeof fence_history);
        issued = done = now;
        if (reserved < now) reserved = now;
        stop = 0;
        plat_mutex_unlock(&st_lock);
        vk_mem_note_submit(now);
        completion_thread = plat_thread_new(completion_main, c, "vk completion");
        if (!completion_thread) rt_fatal("vk: cannot start the completion thread");
        __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
        vk_astc_mode();   // decides XC2_ASTC and builds the ASTC decoder now, not at the first ASTC upload
    }
    plat_mutex_unlock(&start_lock);
}

// The index of a command buffer the GPU no longer uses, claimed for value `fence`. Called with sub_lock held; may move
// slots[].
static int claim_slot(VkCtx *c, uint64_t fence) {
    (void)c;
    uint64_t gpu = __atomic_load_n(&done, __ATOMIC_ACQUIRE);   // completion-processed: never ahead of the GPU counter, so a slot at or below it is certainly free
    for (int i = 0; i < nslots; i++)
        if (slots[i].fence <= gpu) {
            slots[i].fence = fence;
            return i;
        }
    CmdSlot *n = realloc(slots, sizeof *n * (size_t)(nslots + 1));
    if (!n) rt_fatal("vk: out of memory (command buffers)");
    slots = n;
    CmdSlot *s = &slots[nslots];
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vkAllocateCommandBuffers(c->device, &ai, &s->cb) != VK_SUCCESS) rt_fatal("vk: command buffer allocation");
    s->fence = fence;
    return nslots++;
}

static CmdSlot *take_slot(VkCtx *c, uint64_t fence) {
    cur_slot = claim_slot(c, fence);
    return &slots[cur_slot];
}

static void recording_check(VkResult result, const char *stage) {
    if (result == VK_SUCCESS) return;
    vk_device_fault_report(result);
    rt_fatal("vk: %s failed (%d)", stage, (int)result);
}

// The copies the replay's first accesses to VRAM mirrors queued (vk_memory.c), in a command buffer of their own that is
// submitted right before the part that needs them and timed like a part; VK_NULL_HANDLE when there are none. After the
// part was recorded, sub_lock held; may move slots[].
// First brings the shadow storage up to date with the CPU's writes, which needs no command buffer.
static VkCommandBuffer prologue(VkCtx *c, uint64_t fence) {
    vk_mem_shadow_sync();   // shadow storage: the CPU's writes go in before the part is submitted
    if (!vk_mem_mirror_pending()) return VK_NULL_HANDLE;
    int i = claim_slot(c, fence);   // before reading slots: the claim may move it
    VkCommandBuffer cb = slots[i].cb;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    recording_check(vkBeginCommandBuffer(cb, &bi), "begin mirror prologue");
    int pair = ts_open(cb);
    vk_mem_mirror_prologue(cb, fence);
    ts_close(cb, pair, fence);
    recording_check(vkEndCommandBuffer(cb), "end mirror prologue");
    return cb;
}

VkCommandBuffer vk_sync_split(void) {
    VkCtx *c = vk_ctx();
    VkCommandBuffer cb = slots[cur_slot].cb;
    ts_end(cb, cur_fence);
    if (!rec_end_cb(cb, 0, 0)) recording_check(vkEndCommandBuffer(cb), "end replay part");
    vk_upload_flush(0);   // the uploads this part asked for precede it in queue order
    VkCommandBuffer pro = prologue(c, cur_fence);
    VkCommandBufferSubmitInfo cbi[2] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = pro},
                                        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb}};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = pro ? 2 : 1,
                        .pCommandBufferInfos = pro ? cbi : cbi + 1};
    vk_queue_lock();
    VkResult r = vkQueueSubmit2(c->gfx_queue, 1, &si, VK_NULL_HANDLE);
    vk_queue_unlock();
    if (r != VK_SUCCESS) {
        vk_device_fault_report(r);
        rt_fatal("vk: vkQueueSubmit2 of a part of value %llu failed (%d)", (unsigned long long)cur_fence, (int)r);
    }
    vk_mem_note_submit(cur_fence);   // objects destroyed from here on may be in use by the part just submitted
    CmdSlot *s = take_slot(c, cur_fence);   // the submitted part keeps its slot until the value is reached
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    recording_check(vkBeginCommandBuffer(s->cb, &bi), "begin replay part");
    vk_crumb(s->cb, VK_CRUMB_SUBMIT, cur_fence);
    ts_begin(s->cb);
    rec_begin(s->cb);
    return s->cb;
}

// Asynchronous replay (vk_backend.c): the value the next queued submission or present will signal. Values are handed
// out in queue order and the replay thread submits them in that order, so each vk_sync_submit gets exactly its value.
uint64_t vk_sync_reserve(void) {
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    if (reserved < issued) reserved = issued;
    uint64_t v = ++reserved;
    plat_mutex_unlock(&st_lock);
    return v;
}

uint64_t vk_sync_submit(const uint64_t *handles, int n) {
    vk_sync_start();
    VkCtx *c = vk_ctx();
    plat_mutex_lock(&sub_lock);
    uint64_t record_ns = trace_fences ? kern_now_ns() : 0;
    vk_mem_dirty_submit();   // XC2_TRACE=perf: what a mirror would upload before this submit
    uint64_t fence = __atomic_load_n(&issued, __ATOMIC_ACQUIRE) + 1;
    cur_fence = fence;
    CmdSlot *s = take_slot(c, fence);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    uint64_t t0 = perf_begin();
    recording_check(vkBeginCommandBuffer(s->cb, &bi), "begin replay");
    vk_crumb(s->cb, VK_CRUMB_SUBMIT, fence);
    ts_begin(s->cb);
    rec_begin(s->cb);
    int recorded = vk_exec_record(s->cb, handles, n, fence);
    s = &slots[cur_slot];   // the last part (vk_sync_split)
    if (recorded) ts_end(s->cb, fence);
    else ts_drop();
    // The recorder is done with the part: the end-of-submission crumb, then the end, by the recorder when it records.
    if (!rec_end_cb(s->cb, VK_CRUMB_SUBMIT_END, fence)) recording_check(vkEndCommandBuffer(s->cb), "end replay");
    uint64_t recorded_ns = trace_fences ? kern_now_ns() : 0;
    perf_replay(t0);
    // After the recording: the uploads it asked for (and every earlier one) precede it in queue order.
    vk_upload_flush(0);
    VkCommandBuffer pro = prologue(c, fence);
    s = &slots[cur_slot];
    VkCommandBufferSubmitInfo cbi[2] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = pro},
                                        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->cb}};
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = c->timeline,
                                 .value = fence, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .commandBufferInfoCount = (pro ? 1u : 0u) + (recorded ? 1u : 0u),
                        .pCommandBufferInfos = pro ? cbi : cbi + 1, .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &sig};
    uint64_t queue_ns = trace_fences ? kern_now_ns() : 0;
    vk_queue_lock();
    uint64_t locked_ns = trace_fences ? kern_now_ns() : 0;
    VkResult r = vkQueueSubmit2(c->gfx_queue, 1, &si, VK_NULL_HANDLE);
    uint64_t returned_ns = trace_fences ? kern_now_ns() : 0;
    vk_queue_unlock();
    if (r != VK_SUCCESS) {
        vk_device_fault_report(r);
        rt_fatal("vk: vkQueueSubmit2 of value %llu failed (%d)", (unsigned long long)fence, (int)r);
    }
    s->fence = recorded ? fence : 0;
    vk_mem_note_submit(fence);
    plat_mutex_lock(&st_lock);
    if (trace_fences) {
        fence_history[fence % FENCE_HISTORY] = (FenceTiming){
            .value = fence, .frame = __atomic_load_n(&ts_frame, __ATOMIC_RELAXED), .issued_ns = kern_now_ns(),
            .record_ns = record_ns, .recorded_ns = recorded_ns, .queue_ns = queue_ns,
            .locked_ns = locked_ns, .returned_ns = returned_ns};
    }
    __atomic_store_n(&issued, fence, __ATOMIC_RELEASE);
    plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
    static unsigned subs;
    if (++subs % 4096 == 0) rec_stats_log();
    plat_mutex_unlock(&sub_lock);
    return fence;
}

// A release can evict images and views referenced by recorded, unsubmitted draws.
// Hold the submit lock until defer can see the timeline value of those draws.
void vk_sync_texture_release(const tex_t *t) {
    plat_mutex_lock(&sub_lock);
    vk_texture_release(t);
    plat_mutex_unlock(&sub_lock);
}

void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {
    plat_mutex_lock(&st_lock);
    if (qhead + qn == qcap) {
        if (qhead) {
            memmove(queue, queue + qhead, sizeof *queue * (size_t)qn);
            qhead = 0;
        } else {
            int cap = qcap ? qcap * 2 : 256;
            Pending *q = realloc(queue, sizeof *q * (size_t)cap);
            if (!q) rt_fatal("vk: out of memory (completion queue)");
            queue = q, qcap = cap;
        }
    }
    queue[qhead + qn++] = (Pending){fence, fn, arg};
    // The completion thread sleeps only while nothing is issued beyond done: a callback for a later value (the replay's,
    // for the submission it records: counter reports, freed resources) becomes due through the submit, which wakes it.
    if (fence <= done) plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
}

// XC2_WAIT_SITES=1 (diagnostics): time spent in fence waits by caller (return address), logged every 2 s of waiting
// threads' time; map the addresses with nm on the binary.
#define WS_N 16
static struct { void *ra; uint64_t n, ns; } wsite[WS_N];
static PlatMutex ws_lock = PLAT_MUTEX_INIT;
static uint64_t ws_t0;

static void wait_site(void *ra, uint64_t ns) {
    plat_mutex_lock(&ws_lock);
    int i = 0;
    while (i < WS_N && wsite[i].ra && wsite[i].ra != ra) i++;
    if (i < WS_N) wsite[i].ra = ra, wsite[i].n++, wsite[i].ns += ns;
    uint64_t now = kern_now_ns();
    if (!ws_t0) ws_t0 = now;
    if (now - ws_t0 > 2000000000ull) {
        for (int j = 0; j < WS_N && wsite[j].ra; j++)
            rt_log("vk: fence waits from %p: %llu waits, %.1f ms in %.1f s", wsite[j].ra,   // as nm prints it (no PIE)
                   (unsigned long long)wsite[j].n, wsite[j].ns / 1e6, (now - ws_t0) / 1e9);
        memset(wsite, 0, sizeof wsite);
        ws_t0 = now;
    }
    plat_mutex_unlock(&ws_lock);
}

static int fence_wait_impl(uint64_t value, uint64_t timeout_ns, const char *site, void *caller) {
    uint64_t begin = perf_begin();
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    uint64_t entered = trace_fences ? kern_now_ns() : 0;
    uint64_t issued_at_entry = issued, done_at_entry = done;
    int ok;
    if (value > issued && value > reserved) {
        ok = 0;   // never submitted nor queued: never reached (as in the null back end)
    } else {
        uint64_t t0 = kern_now_ns();
        while (done < value) {
            if (timeout_ns < (1ull << 62)) {
                uint64_t el = kern_now_ns() - t0;
                if (el >= timeout_ns) break;
                plat_cond_wait_ns(&cv_done, &st_lock, timeout_ns - el);
            } else {
                plat_cond_wait(&cv_done, &st_lock);
            }
        }
        ok = done >= value;
    }
    FenceTiming timing = {0};
    if (trace_fences && fence_history[value % FENCE_HISTORY].value == value)
        timing = fence_history[value % FENCE_HISTORY];
    plat_mutex_unlock(&st_lock);
    uint64_t end = trace_fences ? kern_now_ns() : 0;
    perf_end(PERF_FENCE, begin);
    perf_gpu_wait(begin);
    if (ws_on) wait_site(caller, kern_now_ns() - begin);
    if (trace_fences && (!ok || end - begin >= 100000)) {
        rt_log("vk: fence trace %s %u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %d %llu %llu %llu %llu %llu",
               site, (unsigned)plat_thread_id(), (unsigned long long)value, (unsigned long long)timing.frame,
               (unsigned long long)begin, (unsigned long long)entered, (unsigned long long)timing.issued_ns,
               (unsigned long long)timing.observed_ns, (unsigned long long)timing.published_ns,
               (unsigned long long)end, (unsigned long long)issued_at_entry, (unsigned long long)done_at_entry, ok,
               (unsigned long long)timing.record_ns, (unsigned long long)timing.recorded_ns,
               (unsigned long long)timing.queue_ns, (unsigned long long)timing.locked_ns,
               (unsigned long long)timing.returned_ns);
    }
    return ok;
}

int vk_sync_fence_wait_at(uint64_t value, uint64_t timeout_ns, const char *site) {
    return fence_wait_impl(value, timeout_ns, site, __builtin_return_address(0));
}

int vk_sync_fence_wait(uint64_t value, uint64_t timeout_ns) {
    return fence_wait_impl(value, timeout_ns, "other", __builtin_return_address(0));
}

uint64_t vk_sync_fence_done(void) { return __atomic_load_n(&done, __ATOMIC_ACQUIRE); }

uint64_t vk_sync_issued(void) { return __atomic_load_n(&issued, __ATOMIC_ACQUIRE); }

uint64_t vk_sync_reserved(void) {
    uint64_t v = __atomic_load_n(&reserved, __ATOMIC_ACQUIRE), issued_now = __atomic_load_n(&issued, __ATOMIC_ACQUIRE);
    return v > issued_now ? v : issued_now;   // the synchronous path never reserves: issued leads
}

void vk_sync_finish(void) {
    vk_sync_start();
    vk_sync_fence_wait_at(__atomic_load_n(&issued, __ATOMIC_ACQUIRE), UINT64_MAX, "finish");
    vk_upload_flush(1);
}

void vk_sync_shutdown(void) {
    plat_mutex_lock(&start_lock);
    if (started) {
        vk_sync_finish();
        plat_mutex_lock(&st_lock);
        stop = 1;
        plat_cond_broadcast(&cv_work);
        plat_mutex_unlock(&st_lock);
        plat_thread_join(completion_thread);
        completion_thread = NULL;
        // The callbacks still queued run now, in order, while the device and the command pool exist. Their values were
        // issued but not reached, or never submitted; each owns a staging block, a view or an inline buffer that would
        // otherwise leak, and none of them waits on the GPU, which vk_sync_finish has already idled.
        plat_mutex_lock(&st_lock);
        int nleft = qn;
        Pending *left = NULL;
        if (nleft) {
            if (!(left = malloc(sizeof *left * (size_t)nleft))) rt_fatal("vk: out of memory (completion queue)");
            memcpy(left, queue + qhead, sizeof *left * (size_t)nleft);
        }
        qhead = qn = 0;
        plat_mutex_unlock(&st_lock);
        for (int i = 0; i < nleft; i++) left[i].fn(left[i].arg);
        free(left);
        plat_mutex_lock(&sub_lock);
        VkCtx *c = vk_ctx();
        if (c && cmd_pool) vkDestroyCommandPool(c->device, cmd_pool, NULL);
        perf_gpu_stats = NULL;
        if (c && ts_pool) vkDestroyQueryPool(c->device, ts_pool, NULL);
        ts_pool = VK_NULL_HANDLE;
        ts_state = 0;
        ts_last_end = 0;
        memset((void *)ts_busy, 0, sizeof ts_busy);
        cmd_pool = VK_NULL_HANDLE;
        free(slots);
        slots = NULL;
        nslots = 0;
        plat_mutex_unlock(&sub_lock);
        __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&start_lock);
}
