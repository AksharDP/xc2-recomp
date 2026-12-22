// Linux: clang -Iruntime -ffunction-sections -fdata-sections -Wl,--gc-sections tests/audio_output.c -lSDL3 -lm -o /tmp/audio-output
#include <SDL3/SDL.h>
#include <stdatomic.h>
static _Atomic int fail_resume, unplugged, no_outputs, open_attempts;
static _Atomic int fail_named;
static int twins, first_works;
enum { LEFT_ID = 4001, RIGHT_ID = 4002 };
static const char *test_name(SDL_AudioDeviceID id) {
    if (twins && (id == LEFT_ID || id == RIGHT_ID)) return "USB Audio";
    return SDL_GetAudioDeviceName(id);
}
#define SDL_GetAudioDeviceName test_name
static SDL_AudioStream *try_open(SDL_AudioDeviceID id, const SDL_AudioSpec *spec, SDL_AudioStreamCallback cb, void *user) {
    int absent = atomic_load(&no_outputs) || (id != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK && atomic_load(&fail_named));
    ++open_attempts;
    if (absent) return NULL;
    if (twins && (id == LEFT_ID || id == RIGHT_ID)) {
        if (id == LEFT_ID && !first_works) return NULL;
        id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    }
    return SDL_OpenAudioDeviceStream(id, spec, cb, user);
}
#define SDL_OpenAudioDeviceStream try_open
static SDL_AudioDeviceID *playback_devices(int *count) {
    if (twins) {
        SDL_AudioDeviceID *ids = SDL_calloc(3, sizeof *ids);
        ids[0] = LEFT_ID;
        if (twins == 2) ids[1] = RIGHT_ID;
        *count = twins;
        return ids;
    }
    if (!atomic_load(&unplugged)) return SDL_GetAudioPlaybackDevices(count);
    *count = 0;
    return NULL;
}
#define SDL_GetAudioPlaybackDevices playback_devices
static bool resume_stream(SDL_AudioStream *stream) {
    return !atomic_exchange(&fail_resume, 0) && SDL_ResumeAudioStreamDevice(stream);
}
#define SDL_ResumeAudioStreamDevice resume_stream
static int reported_channels;
static _Atomic int format_queries;
static SDL_AudioDeviceID queried;
static bool test_format(SDL_AudioDeviceID id, SDL_AudioSpec *spec, int *frames) {
    (void)frames;
    ++format_queries;
    queried = id;
    spec->channels = reported_channels;
    return reported_channels > 0;
}
#define SDL_GetAudioDeviceFormat test_format
#include "../runtime/audio_mixer.c"
#include <assert.h>

static const char *selected = "default";
static unsigned version;
static _Atomic int fallback, switched, failed;
unsigned cfg_version(void) { return version; }
static const char *layout = "stereo";
const char *cfg_value(const char *name) {
    if (!strcmp(name, "XC2_AUDIO_CHANNELS")) return layout;
    assert(!strcmp(name, "XC2_AUDIO_DEVICE"));
    return selected;
}
static int disabled;
const char *cfg_get(const char *name) { return disabled && !strcmp(name, "XC2_AUDIO") ? "none" : NULL; }
void rt_log(const char *fmt, ...) {
    if (strstr(fmt, "selected output unavailable")) ++fallback;
    if (strstr(fmt, "switched output")) ++switched;
    if (strstr(fmt, "cannot switch")) ++failed;
}

// All streams here stay paused. Exercise both the named open and its polling path.
static void same_name(void) {
    Mixer m = {0};
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, 48000};
    SDL_AudioDeviceID id;
    twins = 2;
    SDL_AudioStream *s = open_stream(&m, &spec, "USB Audio", &id, NULL);
    assert(s && id == RIGHT_ID);
    m.active_output = id;
    first_works = 1;
    int unchanged = 0, attempts = open_attempts;
    assert(!open_stream(&m, &spec, "USB Audio", &id, &unchanged));
    assert(unchanged && open_attempts == attempts);
    twins = 1;
    unchanged = 0;
    SDL_AudioStream *next = open_stream(&m, &spec, "USB Audio", &id, &unchanged);
    assert(next && !unchanged && id == LEFT_ID);
    SDL_DestroyAudioStream(next);
    SDL_DestroyAudioStream(s);
    twins = first_works = 0;
}

static void change(Mixer *m, const char *name) {
    selected = name;
    ++version;
    float samples[240 * 6] = {0};
    samples[m->channels - 1] = 0.5f;
    output_push(m, samples, 240);
}

static void wait_for(_Atomic int *count, int value) {
    for (int i = 0; i < 2000 && atomic_load(count) < value; ++i) SDL_Delay(1);
    assert(atomic_load(count) == value);
}

static void speakers(void) {
    layout = "5.1";
    disabled = 1;
    assert(detect_channels() == 2 && !SDL_WasInit(SDL_INIT_AUDIO));
    disabled = 0;
    assert(detect_channels() == 6);
    layout = "auto";
    for (reported_channels = 0; reported_channels <= 8; ++reported_channels) {
        assert(detect_channels() == (reported_channels >= 6 ? 6 : 2));
        assert(queried == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK && !SDL_WasInit(SDL_INIT_AUDIO));
    }
    assert(SDL_InitSubSystem(SDL_INIT_AUDIO));
    char names[AUDIO_OUTPUT_MAX][AUDIO_OUTPUT_NAME];
    assert(audio_output_names(names) > 0);
    selected = names[0];
    same_name();
    assert(detect_channels() == 6 && queried != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    selected = "__missing_device__";
    assert(detect_channels() == 6 && queried == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    selected = "default";
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    layout = "stereo";

    AudrenSinkIn sink = {.input_count = 6};
    float tones[6][6] = {0}, out[42], stereo[12];
    const float *ch[6];
    for (int c = 0; c < 6; c++) {
        tones[c][c] = 1;
        ch[c] = tones[c];
    }
    mix_speakers(&sink, ch, 0.5f, out, 6, 6);
    for (int i = 0; i < 36; ++i) assert(out[i] == (i % 7 ? 0 : 0.5f));
    mix_speakers(&sink, ch, 1, stereo, 6, 2);
    const float expected[] = {1,0, 0,1, .7071f,.7071f, .251f,.251f, .7071f,0, 0,.7071f};
    assert(!memcmp(stereo, expected, sizeof expected));

    Mixer m = {.channels = 6, .audio_initialized = 1, .playing = 1, .frame = 6, .ready = 1};
    m.ring = calloc(RING_FRAMES * 6, sizeof(float));
    assert(m.ring);
    m.rd = m.wr = RING_FRAMES - 2;
    m.stream = (SDL_AudioStream *)&m; // Only used as a non-null flag by output_push.
    output_push(&m, out, 6);
    memset(out, 0xff, sizeof out);
    ring_pull(&m, out, 7);
    assert(m.callback_nonzero == 6 && m.missing_frames == 1 && !m.ready);
    for (int i = 0; i < 42; ++i) assert(out[i] == (i < 36 && !(i % 7) ? 0.5f : 0));
    free(m.ring);
    sink.input_count = 2;
    mix_speakers(&sink, ch, 2, out, 6, 6);
    for (int i = 0; i < 36; ++i) assert(out[i] == (i == 0 || i == 7));
}

static int SDLCALL query_layout(void *unused) {
    (void)unused;
    for (int i = 0; i < 1000; ++i) assert(audio_output_channels() == 6);
    return 0;
}

int main(int argc, char **argv) {
    assert(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    speakers();
    if (argc == 2) layout = argv[1];
    reported_channels = 8;
    format_queries = 0;
    audio_select_speakers();
    if (!strcmp(layout, "auto")) {
        assert(format_queries == 1);
        reported_channels = 2;
        SDL_Thread *readers[8];
        for (int i = 0; i < 8; ++i) {
            readers[i] = SDL_CreateThread(query_layout, "speaker-query", NULL);
            assert(readers[i]);
        }
        for (int i = 0; i < 8; ++i) SDL_WaitThread(readers[i], NULL);
        assert(format_queries == 1 && !SDL_WasInit(SDL_INIT_AUDIO));
    } else assert(!format_queries);
    char names[AUDIO_OUTPUT_MAX][AUDIO_OUTPUT_NAME];
    assert(!audio_output_names(names));
    for (int i = 0; i < 3; ++i) {
        Mixer m = {.rate = 48000};
        if (i == 1) selected = names[0];
        if (i == 2) selected = "__missing_device__";
        output_open(&m, 48000);
        assert(m.stream && fallback == (i == 2));
        SDL_AudioSpec input;
        assert(SDL_GetAudioStreamFormat(m.stream, &input, NULL));
        assert(input.channels == (argc == 2 ? 6 : 2));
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
    SDL_AudioSpec reopened;
    assert(SDL_GetAudioStreamFormat(live.stream, &reopened, NULL));
    assert(reopened.channels == (argc == 2 ? 6 : 2));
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
    Mixer named = {.rate = 48000, .frame = 240};
    selected = names[0];
    fail_named = 1;
    switched = failed = fallback = open_attempts = 0;
    output_open(&named, named.rate);
    assert(named.stream && fallback == 1);
    wait_for(&open_attempts, 3); // Retry the same ID without reopening the working fallback.
    assert(!switched && fallback == 1);
    fail_named = 0;
    wait_for(&switched, 1);
    fail_resume = 1;
    unplugged = 1;
    wait_for(&failed, 1);
    wait_for(&switched, 2); // Retry failed fallback while the device remains absent.
    fail_resume = 1;
    unplugged = 0;
    wait_for(&failed, 2);
    wait_for(&switched, 3); // Retry failed resume without another device change.
    output_close(&named);
    Mixer cold = {.rate = 48000, .frame = 240};
    selected = "default";
    no_outputs = 1;
    open_attempts = 0;
    output_open(&cold, cold.rate);
    assert(!cold.stream && cold.output_thread);
    cold.playing = 1;
    for (int i = 0; i < 100; ++i) change(&cold, selected);
    assert(!cold.overruns);
    wait_for(&open_attempts, 2);
    no_outputs = 0;
    for (int i = 0; i < 3000 && !cold.stream; ++i) SDL_Delay(1);
    assert(cold.stream);
    SDL_Delay(100);
    assert(!cold.callback_nonzero); // Audio produced before the device arrived stays discarded.
    for (int i = 0; i < 50; ++i) change(&cold, selected);
    for (int i = 0; i < 1000 && !cold.callback_nonzero; ++i) SDL_Delay(1);
    assert(cold.callback_nonzero);
    output_close(&cold);
    assert(!SDL_WasInit(SDL_INIT_AUDIO));
    Mixer retry = {.rate = 48000};
    fail_resume = 1;
    output_open(&retry, retry.rate);
    assert(!retry.stream && retry.output_thread);
    change(&retry, names[0]);
    for (int i = 0; i < 2000 && !retry.stream; ++i) SDL_Delay(1);
    assert(retry.stream);
    output_close(&retry);
    Mixer absent = {.rate = 48000};
    no_outputs = 1;
    output_open(&absent, absent.rate);
    output_close(&absent);
    assert(!SDL_WasInit(SDL_INIT_AUDIO));
    Mixer silent = {.rate = 48000};
    disabled = 1;
    open_attempts = 0;
    output_open(&silent, silent.rate);
    change(&silent, "default");
    assert(!silent.output_thread && !open_attempts && !SDL_WasInit(SDL_INIT_AUDIO));
    output_close(&silent);
    SDL_Quit();
}
