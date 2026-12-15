// Linux: clang -Iruntime -ffunction-sections -fdata-sections -Wl,--gc-sections tests/audio_output.c -lSDL3 -lm -o /tmp/audio-output
#include <SDL3/SDL.h>
#include <stdatomic.h>
static _Atomic int fail_resume, unplugged;
static SDL_AudioDeviceID *playback_devices(int *count) {
    if (!atomic_load(&unplugged)) return SDL_GetAudioPlaybackDevices(count);
    *count = 0;
    return NULL;
}
#define SDL_GetAudioPlaybackDevices playback_devices
static bool resume_stream(SDL_AudioStream *stream) {
    return !atomic_exchange(&fail_resume, 0) && SDL_ResumeAudioStreamDevice(stream);
}
#define SDL_ResumeAudioStreamDevice resume_stream
#include "../runtime/audio_mixer.c"
#include <assert.h>

static const char *selected = "default";
static unsigned version;
static _Atomic int fallback, switched, failed;
unsigned cfg_version(void) { return version; }
const char *cfg_value(const char *name) { assert(!strcmp(name, "XC2_AUDIO_DEVICE")); return selected; }
const char *cfg_get(const char *name) { return NULL; }
void rt_log(const char *fmt, ...) {
    if (strstr(fmt, "selected output unavailable")) ++fallback;
    if (strstr(fmt, "switched output")) ++switched;
    if (strstr(fmt, "cannot switch")) ++failed;
}

static void change(Mixer *m, const char *name) {
    selected = name;
    ++version;
    float samples[480] = {0.5f};
    output_push(m, samples, 240);
}

static void wait_for(_Atomic int *count, int value) {
    for (int i = 0; i < 2000 && atomic_load(count) < value; ++i) SDL_Delay(1);
    assert(atomic_load(count) == value);
}

int main(void) {
    assert(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    char names[AUDIO_OUTPUT_MAX][AUDIO_OUTPUT_NAME];
    assert(!audio_output_names(names));
    for (int i = 0; i < 3; ++i) {
        Mixer m = {.rate = 48000};
        if (i == 1) selected = names[0];
        if (i == 2) selected = "__missing_device__";
        output_open(&m, 48000);
        assert(m.device_ok && m.stream && fallback == (i == 2));
        if (!i) assert(audio_output_names(names) > 0);
        output_close(&m);
    }
    Mixer live = {.rate = 48000, .frame = 240};
    selected = "default";
    output_open(&live, live.rate);
    assert(!live.output_thread);
    live.playing = 1;
    change(&live, "default");
    assert(!live.output_thread);
    change(&live, names[0]);
    wait_for(&switched, 1);
    unplugged = 1;
    wait_for(&switched, 2);
    assert(fallback == 2);
    unplugged = 0;
    wait_for(&switched, 3);
    SDL_AudioStream *working = live.stream;
    fail_resume = 1;
    change(&live, "default");
    wait_for(&failed, 1);
    assert(live.stream == working);
    change(&live, "__missing_device__");
    wait_for(&switched, 4);
    assert(fallback == 3);
    uint64_t heard = live.callback_nonzero;
    for (int i = 0; i < 50; ++i) change(&live, selected);
    for (int i = 0; i < 1000 && live.callback_nonzero == heard; ++i) SDL_Delay(1);
    assert(live.callback_nonzero > heard);
    for (int i = 0; i < 100; ++i) change(&live, i % 2 ? names[0] : "default");
    output_close(&live); // Join even with a request pending.
    SDL_Quit();
}
