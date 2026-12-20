// clang tests/steam_motion.c -lSDL3 -o steam-motion
#include <assert.h>
#include <stdio.h>
#include "../runtime/steam_motion.h"

static SDL_JoystickID attach(Uint16 vendor, Uint16 product, int sensors) {
    SDL_VirtualJoystickSensorDesc axes[] = {{SDL_SENSOR_GYRO, 250}, {SDL_SENSOR_ACCEL, 250}};
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = vendor;
    d.product_id = product;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nsensors = sensors;
    d.sensors = axes;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    assert(id && SDL_IsGamepad(id));
    return id;
}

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
    SDL_Gamepad *raw = motion_pick(&s, buttons);
    assert(raw && SDL_GetGamepadID(raw) == first);
    assert(SDL_SetGamepadSensorEnabled(raw, SDL_SENSOR_GYRO, true));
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
