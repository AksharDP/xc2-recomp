// Linux SDL3 regression. Run without a physical controller.
// clang -Iruntime -I"$VMA_INCLUDE" -ffunction-sections -fdata-sections -Wl,--gc-sections tests/gamepad_only.c \
//   runtime/{input,input_map,input_script,cfg,platform/linux}.c -lSDL3 -lm -pthread -o /tmp/gamepad-only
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
int ikb_foreground(void) { return 1; }
int ikb_down(int key) { return key == KEY_E || key == KEY_W; }
int ikb_take(int key) { return ikb_down(key); }
void ikb_clear_taps(void) {}
int ikb_captured(void) { return input_cursor_allowed(); }
void ikb_mouse_take(int32_t *x, int32_t *y) { *x = *y = 0; }
void ikb_cursor_update(void) {}

static void check_input(int keyboard) {
    uint64_t buttons;
    int32_t x, y, rx, ry;
    input_poll_ui(&buttons, &x, &y, &rx, &ry);
    assert(!!(buttons & (1ull << B_A)) == keyboard);
    assert((y > 0) == keyboard);
    assert(!!input_cursor_allowed() == keyboard);
}

int main(void) {
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    assert(id);
    check_input(1);
    cfg_set("XC2_GAMEPAD_ONLY", "1");
    check_input(0);
    SDL_Joystick *joy = SDL_OpenJoystick(id);
    assert(joy && SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 32767));
    SDL_PumpEvents();
    uint64_t buttons;
    int32_t x, y, rx, ry;
    input_poll_ui(&buttons, &x, &y, &rx, &ry);
    assert(x > 0 && y == 0);
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 0));
    SDL_PumpEvents();
    SDL_CloseJoystick(joy);
    cfg_set("XC2_GAMEPAD_ONLY", "0");
    check_input(1);
    cfg_set("XC2_GAMEPAD_ONLY", "1");
    check_input(0);
    assert(SDL_DetachVirtualJoystick(id));
    SDL_PumpEvents();
    check_input(1);
    SDL_Quit();
}
