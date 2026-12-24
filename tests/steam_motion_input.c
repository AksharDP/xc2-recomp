// Linux, without other controllers. From the repository root:
// clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iruntime -I"$VMA_INCLUDE" tests/steam_motion_input.c runtime/{input_sdl,input_map,input_script,cfg,platform/linux,platform/common}.c -lSDL3 -lm -pthread -o /tmp/steam-input
#include <setjmp.h>
#define plat_wait_ns sensor_tick
#include "../runtime/input.c"
#undef plat_wait_ns
#include <assert.h>

void rt_log(const char *fmt, ...) {}
void rt_fatal(const char *fmt, ...) { abort(); }
#include "input_sdl.h"

#include "steam_motion_pad.h"

// Drive the actual worker through a sensorless fallback and back to
// the original pad. sensor_tick runs between samples with the lock free.
static jmp_buf done;
static int samples;
uint64_t kern_now_ns(void) { return 1000000000ull; }
MotionFusion *motion_global(void) { return NULL; }
void motion_feed(MotionFusion *m, const double a[3], const double g[3], uint64_t now) {
    assert(gyro_status == GYRO_READY && fabs(g[0] + 0.01) < 1e-6);
    ++samples;
}
void sensor_tick(uint64_t ns) {
    static int tick;
    static SDL_JoystickID other;
    steam_motion.next_scan = 0;
    switch (++tick) {
    case 1: break;
    case 2:
        assert(samples == 1);
        other = attach(0x28de, 0x11ff, 0);
        break;
    case 3:
        assert(samples == 1 && gyro_status == GYRO_IDLE && !steam_motion.raw);
        assert(SDL_DetachVirtualJoystick(other));
        break;
    default:
        assert(samples == 2 && gyro_status == GYRO_READY);
        longjmp(done, 1);
    }
}

int main(int argc, char **argv) {
    assert(SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, "0x1234/0x4321", SDL_HINT_OVERRIDE));
    assert(!setenv("XC2_STEAM_MOTION", argc > 1 ? argv[1] : "1", 1));
    assert(!setenv("XC2_MOTION", "1", 1));
    assert(!setenv("XC2_PAD_BACKGROUND", "0", 1));
    assert(!setenv("XC2_STEAM_MOTION_SOURCE", "1234/4321", 1));
    uint64_t initial;
    int32_t x, y;
    assert(!input_pad_read(&initial, &x, &y));
    assert(state == 1);
    SDL_Event focus = {.type = SDL_EVENT_WINDOW_FOCUS_GAINED};
    input_sdl_event(&focus);
    if (argc > 1 && !strcmp(argv[1], "0")) {
        assert(!steam_motion.count);
        assert(!strcmp(SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES), "0x1234/0x4321"));
        SDL_Quit();
        return 0;
    }
    assert(steam_motion.count == 1);
    SDL_JoystickID physical = attach(0x1234, 0x4321, 2);
    scan_pads();
    assert(!pad);
    SDL_JoystickID virtual_id = attach(0x28de, 0x11ff, 2);
    scan_pads();
    assert(pad && SDL_GetGamepadID(pad) == virtual_id);
    assert(sensors_ready(motion_pick(&steam_motion, pad)) && sensor_pad == physical);
    uint64_t key = sensor_key;
    float accel[3], gyro[3];
    assert(!unsetenv("XC2_MOTION"));
    cfg_set("XC2_MOTION", "0");
    assert(!pad_sensor_read(accel, gyro) && !steam_motion.raw && !sensor_pad);
    cfg_set("XC2_MOTION", "1");
    assert(pad_sensor_read(accel, gyro) && sensor_pad == physical && sensor_key == key);
    focus.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    input_sdl_event(&focus);
    assert(!input_motion_enabled() && !pad_sensor_read(accel, gyro) && !steam_motion.raw);
    focus.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    input_sdl_event(&focus);
    assert(input_motion_enabled() && pad_sensor_read(accel, gyro) && sensor_pad == physical);
    gyro_status = GYRO_MEASURING;
    uint8_t buttons[PAD_COUNT] = {0};
    assert(SDL_SetJoystickVirtualButton(SDL_GetGamepadJoystick(pad), SDL_GAMEPAD_BUTTON_SOUTH, true));
    assert(pad_physical(buttons) && buttons[PAD_SOUTH]);
    assert(SDL_DetachVirtualJoystick(physical));
    assert(sensors_ready(motion_pick(&steam_motion, pad)) && sensor_pad == virtual_id);
    assert(gyro_status == GYRO_IDLE && key != sensor_key);
    physical = attach(0x1234, 0x4321, 2);
    steam_motion.next_scan = 0;
    assert(sensors_ready(motion_pick(&steam_motion, pad)) && sensor_pad == physical);
    assert(sensor_key == key);
    assert(SDL_DetachVirtualJoystick(virtual_id));
    virtual_id = attach(0x28de, 0x11ff, 0);
    scan_pads();
    assert(SDL_GetGamepadID(pad) == virtual_id);
    char record[64];
    gyro_encode(record, key, (double[]){0.01, 0, 0});
    cfg_set("XC2_GYRO_BIAS", record);
    if (!setjmp(done)) motion_main(NULL);
    assert(SDL_DetachVirtualJoystick(virtual_id));
    scan_pads();
    assert(!pad && !steam_motion.raw && !sensor_pad && !sensor_ok);
    SDL_Quit();
    puts("Steam input selection and calibration handoff passed");
}
