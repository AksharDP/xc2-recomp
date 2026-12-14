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
#define realloc try_resize
#define malloc try_alloc
#define plat_sleep_ms test_sleep
#include "../runtime/nvn_api_cmd.c"
#undef plat_sleep_ms
#undef malloc
#undef realloc

uint32_t mem_trim_pending;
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
