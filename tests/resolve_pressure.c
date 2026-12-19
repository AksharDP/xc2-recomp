// Exercise the real pool index and TLS cache without allocating GPU resources.
#include <assert.h>
#include "../runtime/vk_memory.c"

volatile int vk_capture_on;
void vk_capture_note(uint64_t addr, uint64_t size) { abort(); }
void rt_fatal(const char *fmt, ...) { abort(); }
const char *cfg_get(const char *name) { return NULL; }

static int locked;
void plat_mutex_lock_shared(PlatMutex *m) { assert(m == &pool_lock && !locked); locked = 1; }
void plat_mutex_unlock_shared(PlatMutex *m) { assert(m == &pool_lock && locked); locked = 0; }
void plat_mutex_lock(PlatMutex *m) { assert(m == &shadow_lock && locked); }
void plat_mutex_unlock(PlatMutex *m) { assert(m == &shadow_lock && locked); }

static void insert(PoolRec *r, uint64_t lo, uint64_t hi) {
    r->kind = POOL_IMPORT;
    r->buf = (VkBuffer)r;
    r->import_lo = lo;
    r->import_hi = hi;
    r->smap = (void *)r;
    pidx_ent e = {.lo = lo, .hi = hi, .buf = r, .key = r};
    int added = pidx_insert(&pool_index, &e);
    assert(added);
    pool_gen_bump_range(lo, hi);
}

int main(void) {
    PoolRec a = {0}, b = {0};
    VkMemSpan sp;
    const uint64_t chunk = 1ull << POOL_CHUNK_SHIFT;
    const uint64_t x = 4096, y = chunk + 17 * 4096;
    assert(rhit_slot(x) == rhit_slot(y));
    shadow_on = 1;
    insert(&a, x, chunk * 2);
    pool_gen_bump_range(x, x + 1);
    assert(vk_mem_resolve(x, 4, &sp) && sp.pool == &a);
    assert(rhit_slot(x)->hi == chunk);
    a.stouched = 0;
    nstouch = 0;
    // A cache hit must hold the shared pool lock while touching the shadow.
    assert(vk_mem_resolve(x, 4, &sp) && a.stouched && !locked);
    // Shadow fallback can be enabled after some pools were directly imported.
    // Finalization will never unlink such a pool from the shadow touch list.
    PoolRec direct = {0};
    insert(&direct, 3 * chunk, 4 * chunk);
    direct.smap = NULL;
    assert(vk_mem_resolve(3 * chunk, 4, &sp) && sp.pool == &direct);
    assert(vk_mem_resolve(3 * chunk, 4, &sp) && !direct.stouched);
    insert(&b, y, y + 64);
    assert(pool_chunk_of(x) == pool_chunk_of(y));
    assert(vk_mem_resolve(y, 4, &sp) && sp.pool == &b);
    assert(vk_mem_resolve(x, y - x + 4, &sp) && sp.pool == &a);
    assert(!locked);
    free(stouch);
    free(pool_index.e);
    free(pool_index.maxhi);
    puts("memory resolve: shared lock, mixed storage and equal-generation chunk collision passed");
}
