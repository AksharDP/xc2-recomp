// Inject failures only in this test translation unit. No physical memory shortage is needed.
#include <assert.h>
#include <setjmp.h>
#define plat_mem_commit_status test_commit
#define plat_now_ns test_now
#define plat_sleep_ms test_sleep
#include "../runtime/memory.c"
#undef plat_mem_commit_status
#undef plat_now_ns
#undef plat_sleep_ms

static jmp_buf failed;
static unsigned attempts, notes, sleeps, trims, temporary;
static int final_status;
static uint64_t ms;
static const uint64_t address = 0x100000000ull;

int test_commit(uint64_t a, size_t n) {
    assert(a == address && n == 4096);
    return ++attempts <= temporary ? -1 : final_status;
}

uint64_t test_now(void) { return ms * 1000000; }

void test_sleep(uint32_t delay) {
    assert(plat_mutex_trylock(&frz_lock));
    plat_mutex_unlock(&frz_lock);
    if (mem_take_trim(TRIM_TEXTURES)) {
        assert(!mem_take_trim(TRIM_TEXTURES));
        assert(mem_take_trim(TRIM_HEADROOM) && !mem_take_trim(TRIM_HEADROOM));
        ++trims;
    }
    ms += delay;
    ++sleeps;
}

void rec_note_commit(uint64_t a, uint64_t n) {
    assert(a == address && n == 4096);
    ++notes;
}

void rt_fatal(const char *fmt, ...) {
    assert(strstr(fmt, "memory: commit"));
    longjmp(failed, 1);
}

static void run(unsigned failures, int status, int fatal) {
    attempts = notes = sleeps = trims = 0;
    ms = 0;
    temporary = failures;
    final_status = status;
    if (!setjmp(failed)) {
        commit(address, 4096, "test");
        assert(!fatal && notes == 1);
    } else {
        assert(fatal && !notes);
    }
    assert(attempts == sleeps + 1);
    assert(!mem_trim_pending);
}

int main(void) {
    run(0, 1, 0);
    assert(!sleeps && !trims);
    run(0, 0, 1);
    assert(!sleeps && !trims);
    run(2, 1, 0);
    assert(ms == 20 && trims == 1);
    run(1, 0, 1);
    assert(ms == 10 && trims == 1);
    run(1000, 1, 1);
    assert(ms == 30000 && trims == 30);
    puts("commit pressure: success, permanent failure, recovery, changed error and timeout passed");
}
