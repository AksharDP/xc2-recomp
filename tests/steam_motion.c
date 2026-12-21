// clang tests/steam_motion.c -lSDL3 -o steam-motion
#include <assert.h>
#include <stdio.h>
#include <SDL3/SDL.h>

static bool fail_accel;
static SDL_JoystickID unavailable;
static SDL_JoystickID steam_peer;
static SDL_Gamepad *main_pad;
static const char *main_serial, *raw_serial;
static const char *test_serial(SDL_Gamepad *g) { return g == main_pad ? main_serial : raw_serial; }
static SDL_Gamepad *open_pad(SDL_JoystickID id) { return id == unavailable ? NULL : SDL_OpenGamepad(id); }
static Uint64 steam_handle(SDL_Gamepad *g) { return SDL_GetGamepadID(g) == steam_peer ? 1 : 0; }
static bool enable(SDL_Gamepad *g, SDL_SensorType sensor, bool on) {
    if (fail_accel && on && sensor == SDL_SENSOR_ACCEL) return false;
    return SDL_SetGamepadSensorEnabled(g, sensor, on);
}
#define SDL_GetGamepadSerial test_serial
#define SDL_OpenGamepad open_pad
#define SDL_GetGamepadSteamHandle steam_handle
#define SDL_SetGamepadSensorEnabled enable
#include "../runtime/steam_motion.h"
#undef SDL_SetGamepadSensorEnabled
#undef SDL_GetGamepadSerial
#undef SDL_OpenGamepad
#undef SDL_GetGamepadSteamHandle

#include "steam_motion_pad.h"

int main(void) {
    SteamMotion s = {0};
    const char *hint = SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES;
    const char *bad[] = {"", "0x1234/5,garbage", "12345/0000", "1234/", "28de/11ff", "1234/1234,"};
    for (unsigned i = 0; i < SDL_arraysize(bad); ++i) {
        assert(SDL_SetHintWithPriority(hint, bad[i], SDL_HINT_OVERRIDE));
        motion_reveal(&s);
        assert(!s.count && !SDL_strcmp(SDL_GetHint(hint), bad[i]));
    }
    assert(SDL_SetHintWithPriority(hint, "0x1234/0x4321, 1234/4322", SDL_HINT_OVERRIDE));
    motion_reveal(&s);
    assert(s.count == 2 && !*SDL_GetHint(hint));
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    SDL_JoystickID first = attach(0x1234, 0x4321, 2);
    SDL_JoystickID partial = attach(0x1234, 0x4322, 1);
    SDL_JoystickID steam = attach(0x28de, 0x11ff, 0);
    assert(motion_hidden(&s, first) && motion_hidden(&s, partial) && !motion_hidden(&s, steam));
    SDL_Gamepad *buttons = SDL_OpenGamepad(steam);
    assert(buttons);
    SteamMotion off = {0};
    assert(motion_pick(&off, buttons) == buttons);
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    main_pad = buttons;
    main_serial = "one";
    raw_serial = "two";
    s.next_scan = 0;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    raw_serial = "one";
    s.next_scan = 0;
    assert(SDL_GetGamepadID(motion_pick(&s, buttons)) == first);
    motion_release(&s);
    main_serial = raw_serial = NULL;
    SDL_strlcpy(s.source, "1234/4322", sizeof s.source);
    s.next_scan = 0;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    SDL_strlcpy(s.source, "1234/4321", sizeof s.source);
    s.next_scan = 0;
    main_serial = "one";
    raw_serial = "two";
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    main_serial = raw_serial = NULL;
    s.next_scan = 0;
    unavailable = partial;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    unavailable = 0;
    steam_peer = attach(0x1234, 0x7890, 0);
    s.next_scan = 0;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    assert(SDL_DetachVirtualJoystick(steam_peer));
    steam_peer = 0;
    s.next_scan = 0;
    fail_accel = true;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    fail_accel = false;
    s.next_scan = 0;
    SDL_Gamepad *raw = motion_pick(&s, buttons);
    assert(raw && SDL_GetGamepadID(raw) == first);
    assert(SDL_GamepadSensorEnabled(raw, SDL_SENSOR_GYRO) && SDL_GamepadSensorEnabled(raw, SDL_SENSOR_ACCEL));
    s.next_scan = 0;
    assert(motion_pick(&s, buttons) == raw && SDL_GamepadSensorEnabled(raw, SDL_SENSOR_GYRO));
    const float sent[] = {0.1f, -0.2f, 0.3f};
    float got[3];
    assert(SDL_SendJoystickVirtualSensorData(SDL_GetGamepadJoystick(raw), SDL_SENSOR_GYRO, 1000, sent, 3));
    assert(SDL_SetJoystickVirtualButton(SDL_GetGamepadJoystick(buttons), SDL_GAMEPAD_BUTTON_SOUTH, true));
    SDL_UpdateGamepads();
    assert(SDL_GetGamepadSensorData(raw, SDL_SENSOR_GYRO, got, 3));
    assert(!SDL_memcmp(sent, got, sizeof got));
    assert(SDL_GetGamepadButton(buttons, SDL_GAMEPAD_BUTTON_SOUTH));
    assert(!SDL_GetGamepadButton(raw, SDL_GAMEPAD_BUTTON_SOUTH));
    // One raw controller can belong to either of two Steam gamepads.
    SDL_JoystickID other = attach(0x28de, 0x11ff, 0);
    s.next_scan = 0;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    assert(SDL_DetachVirtualJoystick(other));
    s.next_scan = 0;
    assert(SDL_GetGamepadID(motion_pick(&s, buttons)) == first);
    SDL_JoystickID second = attach(0x1234, 0x4322, 2);
    s.next_scan = 0;
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    assert(SDL_DetachVirtualJoystick(second));
    s.next_scan = 0;
    assert(SDL_GetGamepadID(motion_pick(&s, buttons)) == first);
    assert(SDL_DetachVirtualJoystick(first));
    assert(motion_pick(&s, buttons) == buttons && !s.raw);
    assert(SDL_GamepadConnected(buttons));
    motion_release(&s);
    SDL_CloseGamepad(buttons);
    SDL_Quit();
    puts("Steam motion routing passed");
}
