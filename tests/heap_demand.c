// Drive the Windows heap policy explicitly over Linux mappings. Windows --probe-gfx-abi
// also exercises real read/write faults with XC2_HEAP_LAZY=1.
#include <assert.h>
#include "../runtime/memory.c"

static unsigned commits;
void rec_note_commit(uint64_t addr, uint64_t n) {
    assert(addr >= L.heap.base && n && !(n % HEAP_UNIT));
    ++commits;
}
void rec_note_decommit(uint64_t addr, uint64_t n) { (void)addr; (void)n; }
void rt_logf(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
int ldr_count(void) { return 0; }
const RtLoaded *ldr_module(int i) { (void)i; abort(); }
const char *cfg_get(const char *key) { (void)key; return NULL; }

int main(void) {
    uint64_t base = 4 * GiB, size = 8 * HEAP_UNIT;
    while (base < 32 * GiB && !plat_mem_reserve(base, size, 0)) base += GiB;
    assert(base < 32 * GiB);
    L.heap = (RtRange){base, size};
    L.pool = size;
    assert(!mem_set_heap_size(size, NULL) && commits == 1);
    assert(!mem_set_heap_size(0, NULL));
    commits = 0;
    lazy_heap = 1;
    assert(!mem_set_heap_size(size, NULL));
    assert(mem_heap_committed() == size && !commits);
    assert(!heap_fault(base - 1) && !heap_fault(base + size));
    mem_heap_prepare(UINT64_MAX - 8, 16);
    mem_heap_prepare(base, 0);
    assert(!commits);
    assert(heap_fault(base + HEAP_UNIT) && commits == 1);
    assert(heap_fault(base + HEAP_UNIT) && commits == 1);
    mem_heap_prepare(base - 16, 3 * HEAP_UNIT + 16);
    assert(backed_bytes == 3 * HEAP_UNIT && commits == 3);
    mem_read_begin(base + 3 * HEAP_UNIT, size);
    assert(backed_bytes == size && commits == 4);
    mem_read_end(base + 3 * HEAP_UNIT, size);
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)base;
    p[0] = 1;
    p[size - 1] = 2;
    assert(!mem_set_heap_size(2 * HEAP_UNIT, NULL) && backed_bytes == 2 * HEAP_UNIT);
    assert(!heap_fault(base + size - 1));
    assert(!mem_set_heap_size(size, NULL) && heap_fault(base + size - 1));
    assert(p[0] == 1 && !p[size - 1] && backed_bytes == 3 * HEAP_UNIT);
    assert(!mem_set_heap_size(0, NULL) && !backed_bytes);
    return 0;
}
