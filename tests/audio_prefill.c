// Linux: clang -Iruntime -ffunction-sections -fdata-sections -Wl,--gc-sections tests/audio_prefill.c -lm -o /tmp/audio-prefill
#include "../runtime/audio_mixer.c"
#include <assert.h>

static void check_prefill(int rate, const char *ms, uint32_t consumed, uint64_t expected) {
    float ring[RING_FRAMES * 2] = {0};
    Mixer m = {.channels = 2, .ring = ring, .rate = rate, .frame = rate / 200, .prefill = prefill_blocks_for(ms)};
    m.playing = 1;
    m.rd = consumed;
    m.wr = consumed;
    m.ring[2 * (consumed % RING_FRAMES)] = 0.75f;
    float out[2048];
    // The producer only appends complete blocks. Probe the callback after each one.
    for (uint64_t have = m.frame; have <= RING_FRAMES; have += m.frame) {
        m.wr = consumed + have;
        ring_pull(&m, out, 1024);
        if (m.ready) {
            assert(have == expected && out[0] == 0.75f);
            assert(m.rd == consumed + 1024 && !m.underruns);
            return;
        }
        assert(m.rd == consumed && !out[0]);
    }
    assert(0 && "prefill blocked after the last whole render block");
}

int main(void) {
    check_prefill(48000, "0", 0, 1200);
    check_prefill(48000, "20", 0, 1200);
    check_prefill(48000, "100", 0, 4800);
    check_prefill(32000, "500", 0, 16000);
    check_prefill(48000, "340", 0, 16320);
    check_prefill(48000, "341", 0, 16320);
    check_prefill(48000, "500", 16320, 16320);
}
