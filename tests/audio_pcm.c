// clang -O2 -Iruntime -ffunction-sections -fdata-sections -Wl,--gc-sections tests/audio_pcm.c -lm -o /tmp/audio-pcm
#include "../runtime/audio_mixer.c"
#include <assert.h>
#include <time.h>

int audio_buffer_empty(const AudrenWaveBuffer *b) { return !b->address || !b->size || b->end <= b->start; }

static AudioRenderer renderer = {.param.sample_rate = 48000};
static float expected[6][MAX_FRAME], actual[6][MAX_FRAME];
static unsigned checks;

static void compare(ServerVoice v, int frames) {
    ServerVoice ref;
    memcpy(&ref, &v, sizeof v);
    memset(expected, 0x55, sizeof expected);
    memset(actual, 0x55, sizeof actual);
    double step = v.in.sample_rate * (v.in.pitch > 0 ? v.in.pitch : 1.0) / renderer.param.sample_rate;
    voice_resample(&ref, expected, frames, step);
    voice_render(&renderer, &v, actual, frames);
    assert(!memcmp(expected, actual, sizeof actual));
    assert(!memcmp(&ref, &v, sizeof v));
    ++checks;
}

int main(int argc, char **argv) {
    uint8_t data[4 * (MAX_FRAME + 32) + 1];
    for (unsigned i = 0; i < sizeof data; ++i) data[i] = (uint8_t)(i * 137 + i / 23);
    ServerVoice v = {.in = {.sample_format = FMT_PCM16, .sample_rate = 48000, .pitch = 1},
                     .index = 3, .offset = 5, .valid = {1, 0, 0, 1}};
    AudrenWaveBuffer *b = &v.buffers[3];
    const int sizes[] = {1, 2, 7, 16, 159, 160, 239, 240, 241, 1024};
    for (int cc = 1; cc <= 2; ++cc) for (int align = 0; align < 2; ++align) {
        v.in.channel_count = cc;
        for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
            int frames = sizes[i];
            *b = (AudrenWaveBuffer){.address = (uintptr_t)(data + align), .start = 3, .end = frames + 8,
                                    .size = (frames + 8) * cc * 2};
            v.buffers[0] = *b;
            assert(pcm16_block(&v, actual, frames));
            compare(v, frames);
            v.fraction = 0.25;
            compare(v, frames);
            v.fraction = 0;
            v.in.pitch = 0.75f;
            compare(v, frames);
            v.in.pitch = 1;
            --b->size;
            assert(!pcm16_block(&v, actual, frames));
            compare(v, frames);
            ++b->size;
            --b->end;
            assert(!pcm16_block(&v, actual, frames));
            compare(v, frames);
            b->loop = 1;
            b->loop_count = -1;
            b->loop_start = 4;
            compare(v, frames);
            b->loop = 0;
            b->end_of_stream = 1;
            compare(v, frames);
        }
    }
    printf("%u PCM block comparisons passed\n", checks);
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        volatile float sum = 0;
        for (int pass = 0; pass < 6; ++pass) {
            clock_t start = clock();
            for (int i = 0; i < 100000; ++i) {
                v.offset = i % 64;
                if (pass & 1) voice_render(&renderer, &v, actual, 240);
                else voice_resample(&v, actual, 240, 1);
                sum += actual[i % 2][i % 240];
            }
            printf("%s %.3f ms\n", pass & 1 ? "block" : "walker", 1000.0 * (clock() - start) / CLOCKS_PER_SEC);
        }
        printf("checksum %f\n", (double)sum);
    }
}
