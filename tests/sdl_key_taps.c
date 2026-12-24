// Linux SDL3. Run with no controllers attached.
// clang -O2 -Iruntime -I"$VMA_INCLUDE" -ffunction-sections -fdata-sections -Wl,--gc-sections tests/sdl_key_taps.c
//     runtime/{input,input_sdl,input_map,input_script,cfg,platform/linux,platform/common}.c -lSDL3 -lm -pthread -o /tmp/key-taps
#include <stdio.h>
#include "input_sdl.h"
#include "host.h"
#include "input.h"
#include "input_wsys.h"
#include "input_map.h"
#include "nvn_api.h"
#include "cfg.h"
#include <SDL3/SDL.h>
#include <assert.h>
#include <stdlib.h>

GfxStats gfx_counters;
void rt_log(const char *fmt, ...) {}
void rt_fatal(const char *fmt, ...) { abort(); }
int dbgcon_hold(char *buttons, size_t len) { return 0; }
int menu_is_open(void) { return 0; }
void menu_toggle(void) {}
void menu_perf_cycle(void) {}
void gfx_screenshot(void) {}
int64_t frame_step_world_us(void) { return 0; }
uint64_t frame_step_ticks(void) { return 0; }

static void event(Uint32 type, int repeat) {
    SDL_Event e = {.type = type};
    e.key.scancode = SDL_SCANCODE_E;
    e.key.repeat = repeat;
    input_sdl_event(&e);
}

static void tap(void) {
    event(SDL_EVENT_KEY_DOWN, 0);
    event(SDL_EVENT_KEY_UP, 0);
}

static int pressed(int reader) {
    uint64_t b;
    int32_t x, y, rx, ry;
    (reader == 1 ? input_poll_held : reader == 2 ? input_poll_ui : input_poll)(&b, &x, &y, &rx, &ry);
    return !!(b & (1ull << B_A));
}

int main(void) {
    event(SDL_EVENT_WINDOW_FOCUS_GAINED, 0);
    assert(!pressed(0));
    tap();
    assert(!ikb_down(KEY_E) && !pressed(1) && !pressed(2));
    assert(pressed(0) && !pressed(0));
    event(SDL_EVENT_KEY_DOWN, 0);
    assert(pressed(0) && pressed(0));
    event(SDL_EVENT_KEY_UP, 0);
    assert(!pressed(0));
    event(SDL_EVENT_KEY_DOWN, 1);
    event(SDL_EVENT_KEY_UP, 0);
    assert(!pressed(0));
    tap();
    event(SDL_EVENT_WINDOW_FOCUS_LOST, 0);
    tap();
    event(SDL_EVENT_WINDOW_FOCUS_GAINED, 0);
    assert(!pressed(0));
    input_menu(1);
    tap();
    input_menu(0);
    assert(!pressed(0) && !pressed(0));
    input_block(1);
    tap();
    input_block(0);
    assert(!pressed(0) && !pressed(0));
    tap();
    assert(pressed(0) && !pressed(0));
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    assert(id);
    cfg_set("XC2_GAMEPAD_ONLY", "1");
    SDL_Delay(1100);
    assert(!pressed(0));
    tap();
    assert(!pressed(0));
    cfg_set("XC2_GAMEPAD_ONLY", "0");
    assert(!pressed(0));
    tap();
    assert(pressed(0) && !pressed(0));
    SDL_Quit();
    puts("SDL keyboard taps passed");
}
