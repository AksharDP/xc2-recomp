// Linux: clang -Iruntime -ffunction-sections -fdata-sections -Wl,--gc-sections tests/audio_output.c -lSDL3 -lm -o /tmp/audio-output
#include "../runtime/audio_mixer.c"
#include <assert.h>

static const char *selected = "default";
static int fallback;
const char *cfg_value(const char *name) { assert(!strcmp(name, "XC2_AUDIO_DEVICE")); return selected; }
const char *cfg_get(const char *name) { return NULL; }
void rt_log(const char *fmt, ...) { if (strstr(fmt, "selected output unavailable")) ++fallback; }

int main(void) {
    assert(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    char names[AUDIO_OUTPUT_MAX][AUDIO_OUTPUT_NAME];
    assert(!audio_output_names(names));
    for (int i = 0; i < 3; ++i) {
        Mixer m = {0};
        if (i == 1) selected = names[0];
        if (i == 2) selected = "__missing_device__";
        output_open(&m, 48000);
        assert(m.device_ok && m.stream && fallback == (i == 2));
        if (!i) assert(audio_output_names(names) > 0);
        SDL_DestroyAudioStream(m.stream);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    SDL_Quit();
}
