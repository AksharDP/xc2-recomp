#pragma once
#include <assert.h>
#include <SDL3/SDL.h>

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
