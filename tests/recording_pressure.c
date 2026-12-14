// Inject failures only in the recording implementation. Use real allocations between failures.
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>

static unsigned failures, attempts, sleeps, away;
static int fail(void) {
    attempts++;
    if (!failures) return 0;
    failures--;
    return 1;
}
static void *try_resize(void *p, size_t n) { return fail() ? NULL : realloc(p, n); }
static void *try_alloc(size_t n) { return fail() ? NULL : malloc(n); }
static unsigned fail_values;
static void *try_zero(size_t n, size_t size) {
    if (fail_values) { --fail_values; return NULL; }
    return calloc(n, size);
}
#define calloc try_zero
#define realloc try_resize
#define malloc try_alloc
#define plat_sleep_ms test_sleep
#include "../runtime/nvn_api_cmd.c"
#undef plat_sleep_ms
#undef malloc
#undef realloc
#undef calloc

uint32_t mem_trim_pending;
unsigned rt_trace;
void rt_log(const char *fmt, ...) { abort(); }
uint64_t gfx_replayed_submits(void) { return 0; }
static jmp_buf fatal;
static cmd_t cmd;
// This single-threaded fixture checks lock ownership without the SDL platform layer.
void plat_mutex_lock(PlatMutex *m) { assert(!m->p); m->p = m; }
void plat_mutex_unlock(PlatMutex *m) { assert(m->p == m); m->p = NULL; }
int cfg_is_set(const char *name) { return 0; }
int cfg_bool(const char *name) { return 0; }
int kern_core_away(void) { assert(!away); return away = 1; }
void kern_core_back(int *token) { assert(*token && away); away = 0; }
void test_sleep(uint32_t delay) {
    assert(away && delay == 10 && !fl_lock.p && !copy_lock.p);
    ++sleeps;
}
void rt_fatal(const char *fmt, ...) { longjmp(fatal, 1); }

static void check_indices(void) {
    copy_prefix *copies[65];
    for (unsigned i = 0; i < 65; ++i) {
        copy_prefix *pf = copies[i] = copy_alloc(128);
        pf->magic = COPY_MAGIC;
        pf->used_at = 1;
        pf->bytes = 128;
        pf->side = NULL;
        if (i == 0 || i == 8) failures = 1;  // first live map and first bucket expansion
        if (i == 48) {
            // Fail both value-array allocations after the keys were allocated.
            plat_mutex_lock(&copy_lock);
            fail_values = 2;
            if (!setjmp(fatal)) {
                copy_reserve_entry(&copy_live);
                assert(0);
            }
            assert(!fail_values && copy_live.n == 48 && copy_live.cap == 64);
            for (unsigned j = 0; j < i; ++j)
                assert(copy_find((uintptr_t)(copies[j] + 1)) == copies[j]);
            plat_mutex_unlock(&copy_lock);
            fail_values = 1;
        }
        copy_add(0x1000, 0x1008, (uint8_t *)(pf + 1));
        assert(!failures && !fail_values);
    }
    assert(copy_live.n == 65 && copy_pages.n == 1);
    failures = 1;
    release_copies(0x1000, 0x1008);
    assert(!copy_live.n && !copy_pages.n && nzombies == 65 && !failures);
    plat_mutex_lock(&copy_lock);
    zombie_sweep(0);
    assert(nzombies == 65 && !fl_n);
    // A failed resize must leave the original queue and capacity intact.
    copy_prefix **original = zombies;
    uint32_t count = nzombies;
    while (nzombies < cap_zombies) zombie_add(copies[0]);
    failures = 2;
    if (!setjmp(fatal)) {
        zombie_add(copies[0]);
        assert(0);
    }
    assert(!failures && zombies == original && cap_zombies == 128 && nzombies == 128);
    nzombies = count;  // discard only the synthetic padding references
    zombie_sweep(1);
    assert(!nzombies && fl_n);
    plat_mutex_unlock(&copy_lock);
    release_cached_copies();
    free(zombies);
    free(copy_live.keys); free(copy_live.vals);
    free(copy_pages.keys); free(copy_pages.vals);
}

int main(void) {
    cmd_reserve(&cmd, 16);
    memset(cmd.cur, 0x42, 16);
    cmd.cur += 16;
    cmd_reserve(&cmd, 16);
    assert(attempts == 1 && !mem_trim_pending);

    copy_prefix *live = copy_alloc(128);
    live->magic = COPY_MAGIC;
    copy_prefix *idle = copy_alloc(256);
    idle->side = NULL;
    copy_free(idle);
    assert(fl_n == 1 && fl_bytes == FL_STEP);
    failures = 3;
    cmd_reserve(&cmd, FL_STEP);
    assert(!fl_n && !fl_bytes && live->magic == COPY_MAGIC);
    assert(mem_take_trim(TRIM_TEXTURES) && mem_take_trim(TRIM_HEADROOM));
    assert(!away && sleeps == 2 && cmd.cur == cmd.seg + 16);
    for (int i = 0; i < 16; ++i) assert(cmd.seg[i] == 0x42);

    // A submit-time clone can already hold copy_lock. It must never sleep.
    failures = 1;
    plat_mutex_lock(&copy_lock);
    copy_prefix *clone = copy_alloc(128);
    plat_mutex_unlock(&copy_lock);
    assert(clone && clone->cap == FL_STEP && sleeps == 2);
    free(clone);
    free(live);
    check_indices();
    assert(!away && sleeps == 2 && !fl_lock.p && !copy_lock.p);

    uint8_t *old = cmd.seg;
    attempts = sleeps = 0;
    failures = 100;
    if (!setjmp(fatal)) {
        cmd_reserve(&cmd, 4 * FL_STEP);
        assert(0);
    }
    assert(!away && sleeps == 10 && attempts == 12 && cmd.seg == old && old[0] == 0x42);
    if (!setjmp(fatal)) {
        cmd_reserve(&cmd, SIZE_MAX);
        assert(0);
    }
    assert(attempts == 12);
    free(cmd.seg);
    return 0;
}
