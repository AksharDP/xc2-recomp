// Exercise sparse registration and unlocked shader memo reads without a GPU.
#include <assert.h>
#include "../runtime/vk_texture.c"

void plat_once(PlatOnce *o, void (*fn)(void *), void *arg) { abort(); }
void plat_rmutex_lock(PlatRMutex *m) { (void)m; }
void plat_rmutex_unlock(PlatRMutex *m) { (void)m; }
void rt_fatal(const char *fmt, ...) { abort(); }
int tex_vk_format(int format, TexVkFormat *out) {
    *out = (TexVkFormat){.vk = VK_FORMAT_R8_UINT};
    return 1;
}

static void empty(int id) {
    uint8_t swz[4];
    assert(!vk_texture_slot_token(id));
    assert(!vk_texture_slot_component(id));
    assert(!vk_texture_slot_swz(id, swz));
}

int main(void) {
    tex_ready = 1;
    int ids[] = {0, 255, 256, (1 << 20) - 1};
    tex_t t = {0};
    t.d.target = NVN_TEXTURE_TARGET_2D;
    for (int i = 0; i < 4; ++i) {
        empty(ids[i]);
        t.d.swizzle_r = i;
        vk_texture_register(ids[i], &t, NULL);
    }
    empty(-1);
    empty(1 << 20);
    empty(254);
    empty(512);
    unsigned pages = 0;
    for (unsigned i = 0; i < SLOT_LIMIT / SLOT_PAGE; ++i)
        if (slot_pages[i]) ++pages;
    assert(pages == 3);
    for (int i = 0; i < 4; ++i) {
        uint8_t swz[4];
        assert(vk_texture_slot_swz(ids[i], swz) && swz[0] == i);
        assert(vk_texture_slot_component(ids[i]) == GFX_TEX_UINT);
        assert(vk_texture_slot_token(ids[i]));
    }
    uint64_t first = vk_texture_slot_token(255);
    ++agen[agen_idx((uintptr_t)t.mem)];
    uint64_t changed = vk_texture_slot_token(255);
    assert(changed != first);
    t.d.target = NVN_TEXTURE_TARGET_BUFFER;
    vk_texture_register(255, &t, NULL);
    assert(vk_texture_slot_token(255) != changed);
    assert(!vk_texture_slot_component(255));
    assert(vk_texture_slot_component(256) == GFX_TEX_UINT);
    SlotPage *page = slot_page(256);
    slot_reset();
    for (int i = 0; i < 4; ++i) empty(ids[i]);
    assert(slot_page(256) == page && !page->slots);
    vk_texture_register(256, &t, NULL);
    assert(slot_page(256) == page && vk_texture_slot_token(256));
    slot_reset();
    return 0;
}
