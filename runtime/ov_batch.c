// The game's batch queue (XC2 3.0.1) in native code. The game's main thread runs its character and effect stages through
// one queue object: a stage pushes 256-byte work items into a ring, starts the queue (main+0x8699f0) and at once waits for
// it (main+0x869a58), about 112 times a frame. The guest's start wakes both worker threads and its wait blocks until both
// have looked at the ring, whatever it holds: in the scenes measured most batches were empty and the others held one or two
// items, and the wait was a quarter of the main thread's time.
//
// The patch set "xc2batch" (recomp/patches-v301.txt) sends the start to batch_start below, which does the whole batch:
// - an empty ring returns at once;
// - the main thread runs items itself, and a worker that can run beside it is woken only when there is an item it does not take first;
// - it waits for the workers it woke, then leaves the queue's ring pointer 0, with which the guest's wait returns at once.
// Every place that starts the queue waits for it in its next instructions, so nothing on the main thread ran beside a
// batch that now runs after it. The items may run on the main thread: their handlers use no thread-local storage and no
// thread identity (the mutexes they lock aside), and two workers already ran a batch's items in any order.
//
// XC2_BATCH_NATIVE=0 keeps the guest's start (the patch set switch); XC2_BATCH_HELP=0 only skips the empty batches and
// wakes and waits for both workers as the guest does; XC2_BATCH_HELP=ab does all of what the guest does in the A blocks of
// XC2_AB, empty batches included, and helps in the B blocks; XC2_BATCH_STATS=1 logs what the batches held.
#include <stdint.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "patches.h"
#endif

#ifdef RT_PATCH_PAGE

#define HOST_BATCH_START (RT_PATCH_PAGE + 0xfc0)
#define GUEST_EVENT_SET 0x7000698cd4ull    // (event, 1): signals the game's event
#define GUEST_EVENT_WAIT 0x7000698d20ull   // (event, 0): waits for it without a limit; the event clears itself
#define GUEST_SPIN_LOCK 0x7000698d68ull    // (word): takes the queue's spin lock; sleeps when it is held for long

// The queue object
#define Q_THREAD(i) (0x8 + 8 * (i))        // worker i's thread, 0 when the queue has none
#define Q_WORK(i) (0x20 + 0x60 * (i))      // the event worker i waits on for a batch
#define Q_LOCK 0x140
#define Q_DONE(i) (0x148 + 0x60 * (i))     // the event worker i sets once it found the ring empty
#define Q_RING 0x278                       // the ring of the running batch
#define Q_WORKERS 3
// The first worker is pinned to the main thread's virtual core and outranks it: woken while the main thread runs items, it
// only took the core away from it, twice a batch (14 % of the main thread's time). The workers from here on may run on any
// core.
#define Q_BESIDE 1
// The ring
#define R_ITEMS 0x0
#define R_COUNT 0x8
#define R_HEAD 0x10
#define R_CAP 0x18
#define R_HANDLERS 0x30                    // guest functions, by the item's type
#define ITEM_SIZE 0x100
#define ITEM_TYPE 0xc

#define LOCK_SPINS 2000                    // then the guest's own lock, which can sleep

#define U64(a) (*(volatile uint64_t *)(uintptr_t)(a))
#define U32(a) (*(volatile uint32_t *)(uintptr_t)(a))

static struct { uint64_t batches, empty, items, main_items, woken, wait_ns; } S;   // the main thread's only

static int help_mode(void) {
    static int v = -1;
    if (v < 0) v = rt_knob("BATCH_HELP", "1");
    return v;
}

static int stats_on(void) {
    static int v = -1;
    if (v < 0) v = cfg_bool("XC2_BATCH_STATS");
    return v;
}

static void lock_ring(Cpu *c, uint64_t q) {
    uint32_t *w = (uint32_t *)(uintptr_t)(q + Q_LOCK);
    for (int i = 0; i < LOCK_SPINS; i++) {
        if (!__atomic_load_n(w, __ATOMIC_RELAXED) && !__atomic_exchange_n(w, 1, __ATOMIC_ACQUIRE)) return;
        plat_pause();
    }
    c->v[0] = 0;   // the lock's time limit argument: none
    rt_call(c, GUEST_SPIN_LOCK, 1, q + Q_LOCK);
}

// Takes the ring's oldest item, as the workers do (main+0x86974c). 0 when it is empty.
static int pop(Cpu *c, uint64_t q, uint64_t ring, void *item) {
    if (!U32(ring + R_COUNT)) return 0;
    lock_ring(c, q);
    uint64_t n = U64(ring + R_COUNT);
    if (n) {
        uint64_t head = U64(ring + R_HEAD);
        memcpy(item, (const void *)(uintptr_t)(U64(ring + R_ITEMS) + head * ITEM_SIZE), ITEM_SIZE);
        U64(ring + R_HEAD) = (head + 1) % U64(ring + R_CAP);
        U64(ring + R_COUNT) = n - 1;
    }
    __atomic_store_n((uint32_t *)(uintptr_t)(q + Q_LOCK), 0, __ATOMIC_RELEASE);
    return n != 0;
}

static void stats(Cpu *c) {
    if (S.batches % 100000) return;
    rt_log("batch: %llu batches, %.1f %% empty, %.2f items in the others, %.1f %% of the items on the main thread, "
           "%.2f workers woken a batch, %.2f us waited a batch, fpcr %#llx", (unsigned long long)S.batches,
           100.0 * S.empty / S.batches, S.batches > S.empty ? (double)S.items / (S.batches - S.empty) : 0.0,
           S.items ? 100.0 * S.main_items / S.items : 0.0, (double)S.woken / S.batches, S.wait_ns / 1e3 / S.batches,
           (unsigned long long)c->fpcr);
}

// main+0x8699f0 (x0 the queue, x1 the ring)
static void batch_start(Cpu *c) {
    uint64_t q = c->x[0], ring = c->x[1];
    uint32_t n = U32(ring + R_COUNT);
    int st = stats_on();
    S.batches++;
    S.items += n;
    if (!n) S.empty++;
    int mode = help_mode(), help = RT_KNOB_ON(mode);
    if (n || (mode == 2 && !help)) {
        uint32_t want = help ? n - 1 : Q_WORKERS, woken = 0;
        U64(q + Q_RING) = ring;
        // While the main thread helps, only the workers that can run beside it are woken (Q_BESIDE)
        int first = help ? Q_BESIDE : 0;
        for (int i = Q_WORKERS - 1; i >= first && want; i--) {
            if (!U64(q + Q_THREAD(i))) continue;
            rt_call(c, GUEST_EVENT_SET, 2, q + Q_WORK(i), (uint64_t)1);
            woken |= 1u << i;
            want--;
            S.woken++;
        }
        if (help) {
            uint64_t sp = c->sp;
            c->sp = sp - ITEM_SIZE;   // the handlers get the item on the stack, as from the workers
            uint64_t item = c->sp;
            while (pop(c, q, ring, (void *)(uintptr_t)item)) {
                rt_call(c, U64(ring + R_HANDLERS + 8ull * U32(item + ITEM_TYPE)), 1, item);
                S.main_items++;
            }
            c->sp = sp;
        }
        uint64_t t0 = st ? kern_now_ns() : 0;
        for (int i = 0; i < Q_WORKERS; i++)
            if (woken & 1u << i) rt_call(c, GUEST_EVENT_WAIT, 2, q + Q_DONE(i), (uint64_t)0);
        if (st) S.wait_ns += kern_now_ns() - t0;
        U64(q + Q_RING) = 0;
    }
    if (st) stats(c);
}

__attribute__((constructor)) static void batch_register(void) { rt_register_host(HOST_BATCH_START, batch_start); }

#endif
