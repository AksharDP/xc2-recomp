// Use the real release list, texture indices and destruction path with fake Vulkan handles.
#include <assert.h>
#include "../runtime/vk_texture.c"

static unsigned invalidated, deferred;
unsigned rt_trace;
uint64_t plat_now_ns(void) { abort(); }
void plat_mutex_lock(PlatMutex *m) { (void)m; abort(); }
void plat_mutex_unlock(PlatMutex *m) { (void)m; abort(); }
void vk_exec_image_gone(VkImage image) {
    assert((uintptr_t)image == invalidated + 6);
    ++invalidated;
}
void vk_defer_image(VkImage image, VmaAllocation allocation) {
    assert((uintptr_t)image == deferred + 6 && allocation);
    ++deferred;
}

int main(void) {
    for (uintptr_t i = 1; i <= RELEASED_SWEEP_LIMIT + 6; ++i) {
        Tex *e = calloc(1, sizeof *e);
        assert(e);
        e->pub.image = (VkImage)i;
        e->key.addr = i * 4096;
        e->released = 1;
        e->alloc = i == 1 ? NULL : (VmaAllocation)i;
        e->pub.mirrored = i != 2;
        e->pub.gpu_owned = i == 3;
        e->gpu_dirty = i == 4;
        e->wr_fence = i == 5;
        rel_append(e);
        ++nreleased;
        nvn_hm_put(&by_key, &e->key, e);
        nvn_hm_put(&by_addr, &e->key.addr, e);
    }
    trim_released();
    assert(invalidated == RELEASED_SWEEP_LIMIT && deferred == invalidated);
    assert(nreleased == 6 && by_addr.n == 6 && by_key.n == 6);
    trim_released();
    assert(invalidated == RELEASED_SWEEP_LIMIT + 1 && deferred == invalidated);
    assert(nreleased == 5 && by_addr.n == 5 && by_key.n == 5);
    for (uintptr_t i = 1; i <= 5; ++i) {
        Tex *e = rel_head;
        assert(e && (uintptr_t)e->pub.image == i);
        assert(nvn_hm_get(&by_key, &e->key) == e && nvn_hm_get(&by_addr, &e->key.addr) == e);
        rel_unlink(e);
        free(e);
    }
    free(by_addr.keys);
    free(by_addr.vals);
    free(by_key.keys);
    free(by_key.vals);
    puts("texture pressure: bounded eviction and five retention cases passed");
}
