#include <assert.h>
#include "../runtime/vk_exec_draw.c"

static unsigned reads;
static uint64_t tokens[129];
uint64_t vk_texture_slot_token(int id) {
    assert(id > 0 && id <= 128);
    ++reads;
    return tokens[id];
}

int main(void) {
    static VkExec ex;
    static prog_t prog = {.serial = 7};
    MemoKey k;
    ex.prog = &prog;
    const int stages[] = {NVN_STAGE_VS, NVN_STAGE_FS};
    for (int s = 0; s < 2; ++s)
        for (int i = 0; i < 32; ++i) {
            ex.tex[stages[s]][i] = 64 * s + i + 1;
            ex.img[stages[s]][i] = 64 * s + i + 33;
        }
    memo_tokens(&ex, &k);
    assert(reads == 128);
    for (int s = 0; s < 2; ++s) {
        SlotMask m = s ? (SlotMask){1, 0, 1u << 31} : (SlotMask){0, 2, 0};
        slotm[slotm_idx(prog.serial, stages[s])] = (typeof(slotm[0])){prog.serial, stages[s], m};
    }
    memo_key(&ex, 1, &k);
    ++tokens[1];
    assert(!memo_match(&ex, 2, &k)); // Unknown at snapshot time, still conservative.
    reads = 0;
    memo_tokens(&ex, &k);
    assert(reads == 4);
    ++tokens[128]; // Registration between the snapshot and lookup completion.
    memo_key(&ex, 2, &k);
    assert(!memo_match(&ex, 3, &k));
    memo_tokens(&ex, &k);
    memo_key(&ex, 3, &k);
    ++tokens[1];
    assert(memo_match(&ex, 4, &k));
    ++tokens[2];
    assert(!memo_match(&ex, 5, &k));
    --tokens[2];
    ++tokens[97];
    assert(!memo_match(&ex, 5, &k));
    --tokens[97];
    ++tokens[65];
    assert(!memo_match(&ex, 5, &k));
    ++ex.tex_serial;
    ex.tex[NVN_STAGE_VS][0] = 0;
    assert(!memo_match(&ex, 4, &k));
    return 0;
}
