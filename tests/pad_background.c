// Linux SDL3 regression. Run without physical controllers.
// clang -Iruntime -I"$VMA_INCLUDE" -ffunction-sections -fdata-sections -Wl,--gc-sections tests/pad_background.c
// with runtime/{input,input_map,input_script,cfg,platform/linux}.c -lSDL3 -lm -pthread -o /tmp/pad-bg
#include "input.h"
#include "cfg.h"
#include <SDL3/SDL.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int focused;
void ikb_clear_taps(void) {}
int ikb_foreground(void) { return focused; }
void rt_log(const char *fmt, ...) {}
void rt_fatal(const char *fmt, ...) { abort(); }

static void check(const char *mode, const char *game, const char *overlay, int allowed) {
    // Each policy is applied at startup, before SDL initializes its gamepad subsystem.
    pid_t child = fork();
    assert(child >= 0);
    if (child) {
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        return;
    }
    SDL_unsetenv_unsafe("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS");
    setenv("SteamGameId", game, 1);
    setenv("SteamOverlayGameId", overlay, 1);
    setenv("XC2_TEST_PAD", "26000,0,0,0", 1);
    setenv("XC2_PAD_BACKGROUND", mode, 1);
    uint64_t buttons;
    int32_t x, y;
    for (int i = 0; i < 4; ++i) {
        focused = i % 2;
        int active = input_pad_read(&buttons, &x, &y);
        assert(active == (focused || allowed));
        assert((x > 0) == active && !y && !buttons);
    }
    if (strcmp(mode, "default"))
        assert(SDL_GetHintBoolean(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, false) == allowed);
    else
        assert(!SDL_GetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS));
    SDL_Quit();
    _exit(0);
}

int main(void) {
    check("default", "", "", 1);
    check("auto", "", "", 1);
    check("auto", "42", "", 0);
    check("1", "42", "42", 1);
    check("auto", "", "42", 0);
    check("0", "", "", 0);
}
