// Host input for nn::hid (runtime/ov_input.c): an SDL3 gamepad (no SDL window needed), the keyboard and the mouse,
// merged into Switch npad button bits and stick axes. Button order follows libnx HidNpadButton (ISC). The key and pad
// bindings are the tables in input_map.c (xc2.ini overrides them). The keyboard and the mouse come from the window
// system's back end (input_wsys.h: input_win.c with Win32, input_sdl.c with SDL), which also owns the cursor capture.
// Keys and their map: docs/controls.md.
// The gamepad also rumbles (input_rumble) and, when it has a gyro and an accelerometer, feeds the six-axis sensor from a
// thread of its own (input_motion_start). Its Capture button takes a screenshot (gfx_screenshot) and never reaches the
// game. Every SDL call on the gamepad is made under `lock`.
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <SDL3/SDL.h>

#include "cfg.h"
#include "dbgcon.h"
#include "gyro_drift.h"
#include "steam_motion.h"
#include "gyro_calibration.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#ifdef __linux__
#include "pad_background.h"
static _Atomic int pad_requires_focus;
#endif
#include "input_script.h"
#include "input_wsys.h"
#include "nvn_api.h"
#include "ui/menu.h"
#include "vk.h"
#include "platform/platform.h"

enum { STICK_MAX = 32767, STICK_DIR = 16384, TRIGGER_ON = 16384, RESCAN_MS = 1000 };

static PlatMutex lock = PLAT_MUTEX_INIT;
static int state;                    // 0 not started, 1 running, -1 disabled or SDL failed
static SDL_Gamepad *pad;
static SteamMotion steam_motion;
static uint64_t next_scan;
static int pad_rumble;               // the open gamepad has rumble motors
static volatile int32_t pad_labels[4];  // ... and the labels of its south, east, west, north buttons (PAD_LABEL_*), any thread
static int pad_east_a;               // ... and labels its east face button A (Nintendo layout under XC2_PAD_LAYOUT=auto)
static int pad_layout = -1;          // PAD_LAYOUT_* in effect for the open gamepad, -1 to pick again; live (cfg_version)
static unsigned pad_layout_seen;
static volatile int32_t pad_layout_shown = -1;   // pad_layout for the menu (any thread), -1 without a gamepad
static SDL_JoystickID sensor_pad;    // the gamepad whose sensors the motion thread set up, 0 none
static uint64_t sensor_key;
// SDL can deliver events on a different thread. Keep the device and both freshness bits
// in one word so a report from a disconnected device cannot mark the next pad fresh.
static uint64_t sensor_reports;
static bool SDLCALL sensor_filter(void *unused, SDL_Event *event) {
    (void)unused;
    if (event->type != SDL_EVENT_GAMEPAD_SENSOR_UPDATE) return true;
    const SDL_GamepadSensorEvent *s = &event->gsensor;
    uint64_t bit = s->sensor == SDL_SENSOR_GYRO ? 1 : s->sensor == SDL_SENSOR_ACCEL ? 2 : 0;
    uint64_t old = __atomic_load_n(&sensor_reports, __ATOMIC_RELAXED);
    while (bit && (old >> 2) == s->which && !(old & bit)) {
        if (__atomic_compare_exchange_n(&sensor_reports, &old, old | bit, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    return false;   // Don't wake the SDL window thread for each motion sample.
}
static int tracking_reports;
static GyroMeasure measurement;
static int gyro_status;   // protected by lock, as are measurement and sensor_key
static int sensor_ok;                // ... and it has both sensors, enabled
static int motion_thread;            // 0 not started, 1 running, -1 off (XC2_MOTION=0, no SDL)

// SDL buttons of the gamepad inputs (input_map.h PAD_*), by position; PAD_ZL and PAD_ZR are the triggers (axes).
static const SDL_GamepadButton pad_sdl[PAD_COUNT] = {
    [PAD_SOUTH] = SDL_GAMEPAD_BUTTON_SOUTH, [PAD_EAST] = SDL_GAMEPAD_BUTTON_EAST, [PAD_WEST] = SDL_GAMEPAD_BUTTON_WEST,
    [PAD_NORTH] = SDL_GAMEPAD_BUTTON_NORTH, [PAD_LSTICK] = SDL_GAMEPAD_BUTTON_LEFT_STICK,
    [PAD_RSTICK] = SDL_GAMEPAD_BUTTON_RIGHT_STICK, [PAD_L] = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    [PAD_R] = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, [PAD_START] = SDL_GAMEPAD_BUTTON_START, [PAD_BACK] = SDL_GAMEPAD_BUTTON_BACK,
    [PAD_DPAD_LEFT] = SDL_GAMEPAD_BUTTON_DPAD_LEFT, [PAD_DPAD_UP] = SDL_GAMEPAD_BUTTON_DPAD_UP,
    [PAD_DPAD_RIGHT] = SDL_GAMEPAD_BUTTON_DPAD_RIGHT, [PAD_DPAD_DOWN] = SDL_GAMEPAD_BUTTON_DPAD_DOWN,
    [PAD_LPADDLE1] = SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, [PAD_RPADDLE1] = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1,
    [PAD_LPADDLE2] = SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, [PAD_RPADDLE2] = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2,
};

// XC2_INPUT_SCRIPT=<file>: lines "<frame> <button> [hold]" or "<frame> LSTICK|RSTICK <x> <y> [hold]", ORed into the real input.
// <frame> and its hold are 60 Hz ticks of game time since the first present (frame_step_ticks).
// A line "@<ms> ..." uses milliseconds of frame_step_world_us, which also starts at the first present.
// Both schedules stay active in mixed scripts; neither clock detects completion of save loading.
// A timed event shorter than a polling interval is applied once.
static const struct { const char *name; int bit; } script_buttons[] = {
    {"A", B_A}, {"B", B_B}, {"X", B_X}, {"Y", B_Y}, {"LCLICK", B_STICK_L}, {"RCLICK", B_STICK_R}, {"L", B_L}, {"R", B_R},
    {"ZL", B_ZL}, {"ZR", B_ZR}, {"PLUS", B_PLUS}, {"MINUS", B_MINUS}, {"LEFT", B_LEFT}, {"UP", B_UP}, {"RIGHT", B_RIGHT}, {"DOWN", B_DOWN},
};
static ScriptEv *script_ev;
static int script_n, script_state;   // 0 not loaded, 1 loaded

static void script_load(void) {
    script_state = 1;
    const char *path = cfg_get("XC2_INPUT_SCRIPT");
    if (!path || !*path) return;
    FILE *f = fopen(path, "r");
    if (!f) { rt_log("input: cannot open XC2_INPUT_SCRIPT %s", path); return; }
    char line[256];
    int cap = 0, ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char name[32];
        uint64_t at;
        int timed;
        const char *args = input_script_parse_head(line, ln == 1, &timed, &at, name);
        if (!args) continue;
        ScriptEv e = {.at = at, .bit = -1, .timed = timed};
        long a, b;
        if (!strcmp(name, "LSTICK") || !strcmp(name, "RSTICK")) {
            int off = 0;
            int n = sscanf(args, "%ld %ld%n", &a, &b, &off);
            if (n < 2) { rt_log("input: script line %d: %s needs x y [hold]", ln, name); continue; }
            e.stick = name[0] == 'L' ? 1 : 2; e.x = (int32_t)a; e.y = (int32_t)b;
            args += off;
            snprintf(e.text, sizeof e.text, "%s %d %d", name, e.x, e.y);
        } else {
            for (size_t i = 0; i < sizeof script_buttons / sizeof *script_buttons; i++)
                if (!strcmp(name, script_buttons[i].name)) e.bit = script_buttons[i].bit;
            if (!strcmp(name, "CAPTURE")) e.bit = SCRIPT_CAPTURE;
            if (e.bit < 0) { rt_log("input: script line %d: unknown button %s", ln, name); continue; }
            snprintf(e.text, sizeof e.text, "%s", name);
        }
        if (!input_script_hold(args, timed, &e.hold)) continue;
        if (script_n == cap) {
            cap = cap ? cap * 2 : 32;
            script_ev = realloc(script_ev, (size_t)cap * sizeof *script_ev);
            if (!script_ev) { script_n = 0; fclose(f); return; }
        }
        script_ev[script_n++] = e;
    }
    fclose(f);
    rt_log("input: script %s, %d events", path, script_n);
}

static void script_log(const ScriptEv *event, uint64_t frame, uint64_t tick, int64_t world_us) {
    if (event->timed) rt_log("input: script frame %llu at %.1f ms: %s", (unsigned long long)frame,
                             world_us / 1000.0, event->text);
    else rt_log("input: script frame %llu tick %llu: %s", (unsigned long long)frame,
                (unsigned long long)tick, event->text);
}

// The debug console's hold command (dbgcon.c): button names of the input script, LSTICK x y and RSTICK x y, pressed
// on top of everything else until it ends.
static int dbgcon_apply(uint64_t *b, int32_t sl[2], int32_t sr[2]) {
    char buf[256], *save = NULL;
    if (!dbgcon_hold(buf, sizeof buf)) return 0;
    int wrote_right = 0;
    for (char *t = strtok_r(buf, " \r\n", &save); t; t = strtok_r(NULL, " \r\n", &save)) {
        if (!strcmp(t, "LSTICK") || !strcmp(t, "RSTICK")) {
            char *x = strtok_r(NULL, " \r\n", &save), *y = x ? strtok_r(NULL, " \r\n", &save) : NULL;
            if (!y) break;
            int32_t *s = t[0] == 'L' ? sl : sr;
            if (s == sr) wrote_right = 1;
            s[0] = (int32_t)strtol(x, NULL, 10), s[1] = (int32_t)strtol(y, NULL, 10);
            continue;
        }
        for (size_t i = 0; i < sizeof script_buttons / sizeof *script_buttons; i++)
            if (!strcmp(t, script_buttons[i].name)) *b |= 1ull << script_buttons[i].bit;
    }
    return wrote_right;
}

// *capture is set while a CAPTURE event holds.
static int script_apply(uint64_t *b, int32_t sl[2], int32_t sr[2], int *capture) {
    if (!script_state) script_load();
    if (!script_n) return 0;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    return input_script_apply(script_ev, script_n, frame, frame_step_ticks(), frame_step_world_us(),
                              b, sl, sr, capture, script_log);
}

// XC2_INPUT_RECORD=<file>: writes the merged input as XC2_INPUT_SCRIPT lines, one per button press and per stick
// segment, so a played session replays as a script. A stick segment ends when an axis moves by more than REC_STICK_STEP.
// An event that begins on the world clock is written timed ("@<ms>", hold in ms), one before it in ticks
// (frame_step_ticks). At the first present, held buttons and sticks are cut there and go on as timed events.
enum { REC_STICK_STEP = 2048 };
static FILE *rec;
static int rec_state;                // 0 not opened, 1 recording, -1 off
static uint64_t rec_down[16];        // tick + 1 at which each button went down, 0 while up
static int64_t rec_down_w[16];       // the world clock then, -1 before it started
static uint64_t rec_stick_from[2];   // tick + 1 at which the current non-zero stick segment began
static int64_t rec_stick_w[2];
static int32_t rec_stick[2][2];
static int64_t rec_last_w = -1;      // the world clock at the previous apply

// "<tick> <what> <hold>" or "@<ms> <what> <hold ms>": from tick from and world clock from_w to now.
static void rec_line(uint64_t from, int64_t from_w, uint64_t fr, int64_t w, const char *what) {
    if (from_w >= 0 && w >= from_w)
        fprintf(rec, "@%.1f %s %.1f\n", from_w / 1000.0, what, (w > from_w ? w - from_w : 1000) / 1000.0);
    else
        fprintf(rec, "%llu %s %llu\n", (unsigned long long)from, what, (unsigned long long)(fr > from ? fr - from : 1));
}

static void rec_close_stick(int s, uint64_t fr, int64_t w) {
    if (!rec_stick_from[s]) return;
    char what[48];
    snprintf(what, sizeof what, "%s %d %d", s ? "RSTICK" : "LSTICK", rec_stick[s][0], rec_stick[s][1]);
    rec_line(rec_stick_from[s] - 1, rec_stick_w[s], fr, w, what);
    rec_stick_from[s] = 0;
}

static void rec_flush_all(void) {
    if (rec_state != 1) return;
    uint64_t fr = frame_step_ticks() + 1;
    int64_t w = frame_step_world_us();
    for (int i = 0; i < 16; i++)
        if (rec_down[i]) { rec_line(rec_down[i] - 1, rec_down_w[i], fr, w, script_buttons[i].name); rec_down[i] = 0; }
    rec_close_stick(0, fr, w);
    rec_close_stick(1, fr, w);
    fflush(rec);
}

static void rec_apply(uint64_t b, const int32_t sl[2], const int32_t sr[2]) {
    if (!rec_state) {
        const char *path = cfg_get("XC2_INPUT_RECORD");   // no default: not recording when unset
        rec = path && *path ? fopen(path, "w") : NULL;
        rec_state = rec ? 1 : -1;
        if (path && *path && !rec) rt_log("input: cannot open XC2_INPUT_RECORD %s", path);
        if (rec) { fprintf(rec, "# Recorded input (XC2_INPUT_RECORD); frame = 60 Hz ticks of game time, @ms = world clock.\n"); atexit(rec_flush_all);
                   rt_log("input: recording to %s", path); }
    }
    if (rec_state != 1) return;
    uint64_t fr = frame_step_ticks();
    int64_t w = frame_step_world_us();
    int wrote = 0;
    if (w >= 0 && rec_last_w < 0) {   // the world clock starts: what is held goes on as timed events from @0
        for (int i = 0; i < 16; i++)
            if (rec_down[i]) {
                rec_line(rec_down[i] - 1, -1, fr, -1, script_buttons[i].name);
                rec_down[i] = fr + 1, rec_down_w[i] = w;
                wrote = 1;
            }
        for (int s = 0; s < 2; s++)
            if (rec_stick_from[s]) {
                rec_close_stick(s, fr, -1);
                rec_stick_from[s] = fr + 1, rec_stick_w[s] = w;
                wrote = 1;
            }
    }
    rec_last_w = w;
    for (int i = 0; i < 16; i++) {
        int bit = script_buttons[i].bit, down = (b >> bit & 1) != 0;
        if (down && !rec_down[i]) rec_down[i] = fr + 1, rec_down_w[i] = w;
        else if (!down && rec_down[i]) {
            rec_line(rec_down[i] - 1, rec_down_w[i], fr, w, script_buttons[i].name);
            rec_down[i] = 0;
            wrote = 1;
        }
    }
    const int32_t *st[2] = {sl, sr};
    for (int s = 0; s < 2; s++) {
        int moved = abs(st[s][0] - rec_stick[s][0]) > REC_STICK_STEP || abs(st[s][1] - rec_stick[s][1]) > REC_STICK_STEP ||
                    ((st[s][0] || st[s][1]) != (rec_stick[s][0] || rec_stick[s][1]));
        if (!moved) continue;
        if (rec_stick_from[s]) { rec_close_stick(s, fr, w); wrote = 1; }
        rec_stick[s][0] = st[s][0]; rec_stick[s][1] = st[s][1];
        if (st[s][0] || st[s][1]) rec_stick_from[s] = fr + 1, rec_stick_w[s] = w;
    }
    if (wrote) fflush(rec);
}

// Under the input lock. Scale the camera step, keeping the stick axes and direction buttons intact.
static float stick_sens_get(void) {
    static unsigned seen;
    static float speed;
    unsigned ver = cfg_version();
    if (!speed || seen != ver) {
        double v = cfg_double("XC2_STICK_SENS");
        speed = (float)(v < 0.1 ? 0.1 : v > 3 ? 3 : v);
        seen = ver;
    }
    return speed;
}

static float mouse_sens = -1;              // XC2_MOUSE_SENS, 0 = mouse camera off; live (cfg_version)
static unsigned mouse_sens_seen;

static float mouse_sens_get(void) {
    unsigned ver = cfg_version();
    if (mouse_sens >= 0 && ver == mouse_sens_seen) return mouse_sens;
    mouse_sens_seen = ver;
    double v = cfg_double("XC2_MOUSE_SENS");
    mouse_sens = (float)(v < 0 ? 0 : v > 10 ? 10 : v);
    return mouse_sens;
}

// ---- walk key: the keyboard's stick samples scaled down while a key is held (XC2_WALK_KEY, XC2_WALK_SCALE)
// A keyboard key is all or nothing, so every keyboard-driven stick sample is +/-32767 and the game only ever sees a
// full tilt. Holding this key scales those two samples, which gives the half tilt a gamepad gets from its analog range,
// so the keyboard can walk as well as run. yuzu and eden do the same with their modifier and modifier_scale settings.
// Only the keyboard is scaled: the gamepad's axes and the mouse camera sample their own values.
static int walk_key = KEY_NONE;        // XC2_WALK_KEY as a KEY_*, KEY_NONE = off; live (cfg_version)
static float walk_scale = 0.51f;       // XC2_WALK_SCALE, 0.2 to 0.9; live (cfg_version)
static unsigned walk_seen = ~0u;

// The ini takes the key names the Controls tab writes; a hand-written line may spell them in any case.
static int name_matches(const char *name, const char *key) {
    for (; *name && *key; name++, key++) {
        unsigned char a = (unsigned char)*name, b = (unsigned char)*key;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return *name == *key;
}

static void walk_get(void) {
    unsigned ver = cfg_version();
    if (ver == walk_seen) return;
    walk_seen = ver;
    const char *name = cfg_value("XC2_WALK_KEY");   // "none" (the default) turns the key off
    int key = KEY_NONE;
    if (*name && !name_matches(name, "none")) {
        for (int k = KEY_A; k < KEY_COUNT && key == KEY_NONE; k++)
            if (input_key_name(k) && name_matches(name, input_key_name(k))) key = k;
        if (key == KEY_NONE) rt_log("input: walk_key: unknown key '%s', the keyboard sticks keep their full tilt", name);
    }
    // 0.51 rather than 0.5: a keyboard sample is 32767, and 32767 * 0.5 = 16383 falls one short of stick_bits'
    // STICK_DIR (16384), which would leave the game's stick-direction bits clear while the walk key is held. The value
    // in the settings table carries that default; this code only rejects what the table's range does not allow.
    const char *sv = cfg_value("XC2_WALK_SCALE");
    char *end;
    double d = strtod(sv, &end);
    double s = end == sv || *end || !(d >= 0.2 && d <= 0.9) ? strtod(cfg_meta("XC2_WALK_SCALE")->def, NULL) : d;
    if (key != walk_key || (float)s != walk_scale) {
        walk_key = key;
        walk_scale = (float)s;
        rt_log("input: walk key %s, keyboard sticks at %.0f%% of their tilt (mouse and gamepad unchanged)",
               key != KEY_NONE ? input_key_name(key) : "off", s * 100);
    }
}

// How much faster than a fully deflected stick the mouse turns the camera this frame (1 = no faster). A stick sample
// stops at full deflection, which the mouse reaches at 3000 / sensitivity counts a second: an ordinary mouse movement
// got there at any sensitivity, so the slider seemed to do nothing. The patch set xc2fps scales the camera's yaw and
// pitch speeds by the patch page's +0x5c, which frame_rate.c writes as the frame step times this.
#define MOUSE_BOOST_MAX 8.0f
static _Atomic float camera_boost = 1.0f;

float input_camera_boost(void) { return atomic_load_explicit(&camera_boost, memory_order_relaxed); }

// The mouse camera as a right-stick sample, held for the whole presented frame. Under `lock`.
static float mouse_camera(int32_t out[2], int discard) {
    static uint64_t frame = ~0ull, t0;
    static int32_t held[2];
    static float boost = 1.0f;
    uint64_t now = plat_now_ns();
    int32_t dx, dy;
    if (discard || !ikb_captured()) {
        ikb_mouse_take(&dx, &dy);
        held[0] = held[1] = 0;
        boost = 1.0f;
        frame = ~0ull;
    } else {
        uint64_t fr = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        double age = frame == ~0ull ? 0 : (double)(now - t0) / 1e9;
        if (fr != frame) {
            double dt = age < 0.004 ? 0.004 : age > 0.1 ? 0.1 : age;
            ikb_mouse_take(&dx, &dy);
            double over = input_mouse_stick(dx, dy, dt, mouse_sens_get(), held);
            boost = over > 1 ? (over < MOUSE_BOOST_MAX ? (float)over : MOUSE_BOOST_MAX) : 1.0f;
            frame = fr;
            t0 = now;
        } else if (age > 0.1) {
            held[0] = held[1] = 0;   // frames stopped: do not hold a deflection
            boost = 1.0f;
        }
    }
    out[0] = held[0];
    out[1] = held[1];
    return boost;
}

static float stick_dead[2] = {-1, -1};     // input_pad_deadzone of the left and right stick; live (cfg_version)
static unsigned stick_dead_seen;

static float stick_dead_get(int s) {
    unsigned ver = cfg_version();
    if (stick_dead[0] < 0 || ver != stick_dead_seen) {
        stick_dead_seen = ver;
        stick_dead[0] = input_pad_deadzone(0);
        stick_dead[1] = input_pad_deadzone(1);
    }
    return stick_dead[s];
}

// One gamepad stick through the dead zone; SDL's Y grows downwards, the Switch's upwards.
static void stick(SDL_GamepadAxis ax, SDL_GamepadAxis ay, float dead, int32_t out[2]) {
    input_pad_stick(SDL_GetGamepadAxis(pad, ax), -(int32_t)SDL_GetGamepadAxis(pad, ay), dead, out);
}

// Open the first gamepad when none is open or the open one went away; logs once per change.
static void scan_pads(void) {
    if (pad && SDL_GamepadConnected(pad)) return;
    if (pad) {
        motion_release(&steam_motion);
        SDL_CloseGamepad(pad); pad = NULL; sensor_pad = 0; sensor_ok = 0;
        gyro_status = GYRO_IDLE;
        plat_xchg32(&pad_layout_shown, -1);
        for (int i = 0; i < 4; i++) plat_xchg32(&pad_labels[i], PAD_LABEL_NONE);
        rt_log("input: gamepad disconnected");
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n && !pad; i++)
        if (!motion_hidden(&steam_motion, ids[i])) pad = SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
    if (!pad) return;
    pad_rumble = SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
    pad_east_a = SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_LABEL_A;
    for (int i = 0; i < 4; i++) {
        SDL_GamepadButtonLabel lb = SDL_GetGamepadButtonLabel(pad, pad_sdl[PAD_SOUTH + i]);
        plat_xchg32(&pad_labels[i], lb == SDL_GAMEPAD_BUTTON_LABEL_A          ? PAD_LABEL_A
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_B        ? PAD_LABEL_B
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_X        ? PAD_LABEL_X
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_Y        ? PAD_LABEL_Y
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_CROSS    ? PAD_LABEL_CROSS
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_CIRCLE   ? PAD_LABEL_CIRCLE
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_SQUARE   ? PAD_LABEL_SQUARE
                                            : lb == SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE ? PAD_LABEL_TRIANGLE
                                                                                      : PAD_LABEL_NONE);
    }
    pad_layout = -1;
    int motion = SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) && SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL);
    rt_log("input: gamepad \"%s\" (%s, %s, east button %s)", SDL_GetGamepadName(pad), pad_rumble ? "rumble" : "no rumble",
           motion ? "gyro and accelerometer" : "no motion sensors", pad_east_a ? "labelled A" : "not labelled A");
}

// Under lock: the layout of the open gamepad, picked again when a setting or the gamepad changed; logs each change.
static int pad_layout_get(void) {
    unsigned ver = cfg_version();
    if (pad_layout >= 0 && ver == pad_layout_seen) return pad_layout;
    pad_layout_seen = ver;
    int was = pad_layout;
    const char *set = cfg_value("XC2_PAD_LAYOUT");
    pad_layout = input_pad_layout_pick(set, pad_east_a);
    if (pad_layout != was)
        rt_log("input: gamepad layout %s (pad_layout = %s)", pad_layout == PAD_LAYOUT_XBOX ? "xbox" : "nintendo", set);
    plat_xchg32(&pad_layout_shown, pad_layout);
    return pad_layout;
}

// The XC2_BIND_* values last applied, one per line; the tables are built again when one changes (the menu's remapping rows write
// them while the game runs). Under lock.
static unsigned binds_seen = ~0u;
static int gamepad_only;
static _Atomic int suppress_keyboard;
static char binds_applied[4096];

static void binds_refresh(void) {
    unsigned v = cfg_version();
    if (v == binds_seen) return;
    binds_seen = v;
    gamepad_only = cfg_bool("XC2_GAMEPAD_ONLY");
    char now[sizeof binds_applied];
    size_t len = 0;
    for (int a = 0; a < ACTION_COUNT; a++) {
        char var[32];
        snprintf(var, sizeof var, "XC2_BIND_%s", input_action_name(a));
        const char *s = cfg_get(var);
        len += (size_t)snprintf(now + len, len < sizeof now ? sizeof now - len : 0, "%s\n", s ? s : "");
    }
    if (!strcmp(now, binds_applied)) return;
    if (*binds_applied) ikb_clear_taps();
    memcpy(binds_applied, now, sizeof now);
    input_map_configure();
}

// XC2_TEST_PAD=<lx>,<ly>,<rx>,<ry> (test runs): an SDL virtual gamepad whose sticks rest at these raw SDL axis values
// (-32768..32767, down is +y), attached before the first scan so it is the gamepad the game reads: drift and full
// deflection go through the same mapping and dead zone as a real pad.
static void test_pad_attach(void) {
    static SDL_Joystick *joy;   // kept open: a virtual joystick's axes are set through an open handle
    const char *e = cfg_get("XC2_TEST_PAD");
    int v[4];
    if (!e || !*e) return;
    if (sscanf(e, "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) != 4) {
        rt_log("input: XC2_TEST_PAD=%s is not <lx>,<ly>,<rx>,<ry>; no test gamepad", e);
        return;
    }
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = "XC2 test gamepad";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    joy = id ? SDL_OpenJoystick(id) : NULL;
    if (!joy) {
        rt_log("input: test gamepad not attached (%s)", SDL_GetError());
        return;
    }
    static const SDL_GamepadAxis axes[4] = {SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX,
                                            SDL_GAMEPAD_AXIS_RIGHTY};
    for (int i = 0; i < 4; i++)
        SDL_SetJoystickVirtualAxis(joy, axes[i], (Sint16)(v[i] < -32768 ? -32768 : v[i] > 32767 ? 32767 : v[i]));
    rt_log("input: test gamepad attached, sticks at %d,%d %d,%d", v[0], v[1], v[2], v[3]);
}

static void start(void) {
    binds_refresh();
    const char *e = cfg_get("XC2_INPUT");
    if (e && !strcmp(e, "none")) { state = -1; rt_log("input: disabled (XC2_INPUT=none)"); return; }
#ifdef __linux__
    pad_requires_focus = pad_background_apply(cfg_value("XC2_PAD_BACKGROUND"));
#endif
    if (cfg_bool("XC2_STEAM_MOTION") && cfg_bool("XC2_MOTION")) {
        const char *src = cfg_value("XC2_STEAM_MOTION_SOURCE");
        if (SDL_strlen(src) < sizeof steam_motion.source) {
            SDL_strlcpy(steam_motion.source, src, sizeof steam_motion.source);
            motion_reveal(&steam_motion);
        }
    }
    if (!SDL_Init(SDL_INIT_GAMEPAD)) { state = -1; rt_log("input: SDL gamepad init failed (%s), keyboard only", SDL_GetError()); }
    else state = 1;
    if (state == 1) SDL_SetEventFilter(sensor_filter, NULL);
    if (state == 1) test_pad_attach();
    if (state == 1) {
        scan_pads();
        if (!pad) rt_log("input: no gamepad (keyboard only until one is connected)");
    }
    if (state == -1) state = 2;   // keyboard only
}

static void stick_bits(uint64_t *b, int32_t x, int32_t y, int first) {
    if (x < -STICK_DIR) *b |= 1ull << (first + 0);
    if (y > STICK_DIR) *b |= 1ull << (first + 1);
    if (x > STICK_DIR) *b |= 1ull << (first + 2);
    if (y < -STICK_DIR) *b |= 1ull << (first + 3);
}

static void pick(int32_t *x, int32_t *y, int32_t kx, int32_t ky) {
    int64_t a = (int64_t)*x * *x + (int64_t)*y * *y, b = (int64_t)kx * kx + (int64_t)ky * ky;
    if (b > a) { *x = kx; *y = ky; }
}

// Under lock, state 1: the open gamepad's inputs by position (pd[PAD_*] != 0 held); 0 without a connected gamepad.
static int pad_physical(uint8_t pd[PAD_COUNT]) {
    if ((!pad || !SDL_GamepadConnected(pad)) && plat_now_ns() / 1000000u >= next_scan) { next_scan = plat_now_ns() / 1000000u + RESCAN_MS; scan_pads(); }
    SDL_UpdateGamepads();
    if (!pad || !SDL_GamepadConnected(pad)) return 0;
#ifdef __linux__
    // SDL can expose an initial axis sample even when background events are disabled.
    if (pad_requires_focus && !ikb_foreground()) return 0;
#endif
    for (int p = PAD_SOUTH; p < PAD_ZL; p++) pd[p] = SDL_GetGamepadButton(pad, pad_sdl[p]);
    pd[PAD_ZL] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > TRIGGER_ON;
    pd[PAD_ZR] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > TRIGGER_ON;
    for (int p = PAD_ZR + 1; p < PAD_COUNT; p++) pd[p] = SDL_GetGamepadButton(pad, pad_sdl[p]);   // false without paddles
    return 1;
}

// Under lock, state 1: the open gamepad's buttons (Switch bits after XC2_PAD_LAYOUT and the XC2_BIND_* lines) and
// sticks; 0 without a connected gamepad.
static int pad_read(uint64_t *b, int32_t sl[2], int32_t sr[2]) {
    uint8_t pd[PAD_COUNT] = {0};
    if (!pad_physical(pd)) return 0;
    *b |= input_map_pad_buttons(pd, pad_layout_get());
    stick(SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, stick_dead_get(0), sl);
    stick(SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY, stick_dead_get(1), sr);
    return 1;
}

int input_pad_stick_percent(double pct[2]) {
    int ok = 0;
    pct[0] = pct[1] = 0;
    plat_mutex_lock(&lock);
    if (state == 1 && pad && SDL_GamepadConnected(pad)) {   // the game's poll keeps the state fresh (SDL_UpdateGamepads)
        pct[0] = input_stick_percent(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX),
                                     SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
        pct[1] = input_stick_percent(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX),
                                     SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
        ok = 1;
    }
    plat_mutex_unlock(&lock);
    return ok;
}

static void poll_merged(int taps, uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    uint64_t b = 0;
    int32_t sl[2] = {0, 0}, sr[2] = {0, 0};
    int capture = 0;   // the Capture button held: SDL's MISC1 (Switch Pro Controller and Joy-Con Capture, Xbox Series
                       // Share, DualSense microphone button), outside the npad bits and the bindings
    plat_mutex_lock(&lock);
    if (!state) start();
    int32_t mouse[2] = {0};
    float boost = 1.0f;
    int cursor_changed = 0;
    if (state > 0) {
        binds_refresh();
        int connected = state == 1 && pad_read(&b, sl, sr);
        if (connected) capture = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_MISC1);
        // Decide on connection, including an idle pad. A failed scan immediately restores keyboard input.
        int suppress = gamepad_only && connected;
        static int was_captured;
        if (suppress != atomic_load(&suppress_keyboard)) {
            ikb_clear_taps();
            atomic_store(&suppress_keyboard, suppress);
            cursor_changed = 1;
            was_captured = 0;
            int32_t ignored[2];
            mouse_camera(ignored, 1);   // discard motion and camera boost from the previous input mode
        }
        if (!suppress && ikb_foreground()) {
            uint8_t down[KEY_COUNT] = {0};
            // Mouse buttons count only while the cursor is captured, and a button already held when the capture began
            // (the click that refocused the window) is ignored until it is released.
            static uint8_t mouse_ignore[KEY_COUNT];
            int cap = ikb_captured();
            // Only the keys the result reads: the bound ones, the walk key and the mouse buttons. On Windows each
            // ikb_down is a GetAsyncKeyState call into the kernel, and asking for every key on every poll took 0.7 ms
            // of the game's main thread in frames over 15 ms.
            uint8_t want[KEY_COUNT] = {0};
            for (int i = 0; i < input_map.nkeys; i++) want[input_map.keys[i].key] = 1;
            walk_get();
            if (walk_key > 0 && walk_key < KEY_COUNT) want[walk_key] = 1;
            for (int k = KEY_MOUSE_L; k <= KEY_MOUSE_X2; k++) want[k] = 1;
            for (int k = 1; k < KEY_COUNT; k++) {
                down[k] = want[k] && (taps ? ikb_take(k) : ikb_down(k));
                if (k < KEY_MOUSE_L || k > KEY_MOUSE_X2) continue;
                if (cap && !was_captured) mouse_ignore[k] = down[k];
                if (!down[k]) mouse_ignore[k] = 0;
                if (!cap || mouse_ignore[k]) down[k] = 0;
            }
            was_captured = cap;
            b |= input_map_buttons(down);
            int32_t k[2];
            int walk = walk_key != KEY_NONE && down[walk_key];
            input_map_stick(down, 0, k);
            if (walk) k[0] = (int32_t)(k[0] * walk_scale), k[1] = (int32_t)(k[1] * walk_scale);
            pick(&sl[0], &sl[1], k[0], k[1]);
            input_map_stick(down, 1, k);
            if (walk) k[0] = (int32_t)(k[0] * walk_scale), k[1] = (int32_t)(k[1] * walk_scale);
            pick(&sr[0], &sr[1], k[0], k[1]);
            boost = mouse_camera(mouse, 0);
        }
    }
    // A scripted right stick replaces even a full mouse deflection and its boost.
    int override_right = script_apply(&b, sl, sr, &capture);
    override_right |= dbgcon_apply(&b, sl, sr);
    float speed = override_right ? stick_sens_get() : input_camera_merge(sr, stick_sens_get(), mouse, boost);
    rec_apply(b, sl, sr);
    // One screenshot per press of the Capture button. The game never sees the button, as on the Switch, where the
    // system takes the shot. Every poller (the game, the text entry) shares the latch, so a press counts once.
    static int capture_held;
    int shot = capture && !capture_held;
    capture_held = capture;
    // Minus and Plus held together (gamepad or keys) open or close the menu and never reach the game
    static int combo_held;
    int32_t st[4] = {sl[0], sl[1], sr[0], sr[1]};
    int toggle = input_menu_gate(&combo_held, menu_is_open(), &b, st);
    static int overlay_held;   // L3+R3 step the performance overlay (F10)
    int overlay = input_overlay_gate(&overlay_held, &b);
    sl[0] = st[0], sl[1] = st[1], sr[0] = st[2], sr[1] = st[3];
    atomic_store_explicit(&camera_boost, sr[0] || sr[1] ? speed : 1.0f, memory_order_relaxed);
    plat_mutex_unlock(&lock);
    if (cursor_changed) ikb_cursor_update();
    if (toggle) menu_toggle();
    if (overlay) menu_perf_cycle();
    if (shot) gfx_screenshot();
    stick_bits(&b, sl[0], sl[1], B_SL_LEFT);
    stick_bits(&b, sr[0], sr[1], B_SR_LEFT);
    *buttons = b; *lx = sl[0]; *ly = sl[1]; *rx = sr[0]; *ry = sr[1];
}

// Text entry (swkbd_*.c): while it is open the game reads no input, as behind the keyboard applet; after it closes
// the game reads none until every button and stick direction is released, so the press that closed it stays there.
// g_block: 0 off, 1 text entry open, 2 closed, waiting for the release. The cursor is released while it is open.
static volatile int32_t g_block;
static volatile int32_t g_menu;   // the in-game menu, the same way (input_menu)
// When g_block and g_menu last went to 2 (plat_now_ns). The wait for the release ends after RELEASE_WAIT_NS even with
// something held: an input that never reads as released (a button another program holds down, a key whose release
// went to another window, a stick that rests outside its dead zone) would otherwise keep the game deaf until restart
// (issue 63). A press that closed the menu is let go well within the wait; one still held after it is meant.
static volatile uint64_t g_block_closed, g_menu_closed;
#define RELEASE_WAIT_NS 1000000000ull

int input_cursor_allowed(void) {
    const char *in = cfg_get("XC2_INPUT");
    return !atomic_load(&suppress_keyboard) && g_block != 1 && g_menu != 1 &&
           mouse_sens_get() > 0 && !(in && !strcmp(in, "none"));
}

void input_block(int on) {
    if (!on) __atomic_store_n(&g_block_closed, plat_now_ns(), __ATOMIC_RELEASE);
    plat_xchg32(&g_block, on ? 1 : 2);
    ikb_clear_taps();
    ikb_cursor_update();
}

// The in-game menu (ui/menu.cpp) blocks the game's input the same way: g_menu 0 closed, 1 open, 2 closed, waiting for
// the release. The cursor is released while it is open, for the menu's mouse.
void input_menu(int open) {
    if (!open) __atomic_store_n(&g_menu_closed, plat_now_ns(), __ATOMIC_RELEASE);
    plat_xchg32(&g_menu, open ? 1 : 2);
    ikb_clear_taps();
    if (!open) ikb_menu_closed();   // the capture before Esc comes back
    ikb_cursor_update();
}

// 1 while flag (g_block, g_menu) blocks the game's input; state 2 ends at the first poll with nothing held, or with
// something still held RELEASE_WAIT_NS after closed. A stick axis counts as held as well: with the walk key the
// keyboard's sticks move part way without setting a direction bit, so a gate that watched the buttons alone would let
// that movement through the moment the menu or the text entry closes.
static int blocked(volatile int32_t *flag, volatile uint64_t *closed, const char *what, uint64_t buttons,
                   const int32_t *axes) {
    int32_t k = *flag;
    if (k != 2) return k != 0;
    int held = buttons != 0;
    for (int i = 0; i < 4; i++) held |= axes[i] != 0;
    if (held && plat_now_ns() - __atomic_load_n(closed, __ATOMIC_ACQUIRE) < RELEASE_WAIT_NS) return 1;
    if (plat_cas32(flag, 0, 2) != 2) return *flag != 0;   // reopened meanwhile
    if (held)
        rt_log("input: the %s closed 1 s ago and input is still held (buttons %#llx, sticks %d %d %d %d); the game "
               "gets it from now on", what, (unsigned long long)buttons, axes[0], axes[1], axes[2], axes[3]);
    return 0;
}

static void poll_game(int guest, uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    int taps = guest && !g_block && !g_menu;
    if (guest && !taps) ikb_clear_taps();
    poll_merged(taps, buttons, lx, ly, rx, ry);
    const int32_t axes[4] = {*lx, *ly, *rx, *ry};
    int text = blocked(&g_block, &g_block_closed, "text entry", *buttons, axes),
        menu = blocked(&g_menu, &g_menu_closed, "menu", *buttons, axes);
    if (!text && !menu) return;
    *buttons = 0; *lx = *ly = *rx = *ry = 0;
}

void input_poll(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    poll_game(1, buttons, lx, ly, rx, ry);
}

void input_poll_held(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    poll_game(0, buttons, lx, ly, rx, ry);
}

void input_poll_ui(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    poll_merged(0, buttons, lx, ly, rx, ry);
}

int input_pad_read(uint64_t *buttons, int32_t *lx, int32_t *ly) {
    uint64_t b = 0;
    int32_t sl[2] = {0, 0}, sr[2] = {0, 0};
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state > 0) binds_refresh();
    int ok = state == 1 && pad_read(&b, sl, sr);
    plat_mutex_unlock(&lock);
    *buttons = b;
    *lx = sl[0];
    *ly = sl[1];
    return ok;
}

uint16_t rumble_motor(float a, float curve, float strength) {
    if (!(a > 0) || !(strength > 0)) return 0;
    float v = powf(a > 1 ? 1 : a, curve) * strength * 65535.0f + 0.5f;
    return v >= 65535.0f ? 65535 : (uint16_t)v;
}

int input_pad_layout(void) {
    return (int)plat_cas32(&pad_layout_shown, 0, 0);
}

int input_pad_identity(int *south, int *layout) {
    plat_mutex_lock(&lock);
    if (!state) start();
    int ok = state == 1 && pad && SDL_GamepadConnected(pad);
    if (ok) *layout = pad_layout_get();
    plat_mutex_unlock(&lock);
    if (ok) *south = input_pad_label(PAD_SOUTH);
    return ok;
}

int input_pad_label(int pad_id) {
    if (pad_id < PAD_SOUTH || pad_id > PAD_NORTH) return PAD_LABEL_NONE;
    return (int)plat_cas32(&pad_labels[pad_id - PAD_SOUTH], 0, 0);
}

void input_map_snapshot(InputMap *m) {
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state > 0) binds_refresh();
    *m = input_map;
    plat_mutex_unlock(&lock);
}

int input_capture(int reset, int *id) {
    static uint8_t prev_k[KEY_COUNT], prev_p[PAD_COUNT];
    static int prev_esc;
    uint8_t k[KEY_COUNT] = {0}, p[PAD_COUNT] = {0};
    int fg = ikb_foreground();
    for (int i = 1; i < KEY_COUNT; i++) k[i] = fg && ikb_down(i);
    int esc = fg && ikb_escape();
    plat_mutex_lock(&lock);
    if (!state) start();
    if (state == 1) pad_physical(p);
    plat_mutex_unlock(&lock);
    int got = INPUT_CAPTURE_NONE;
    if (!reset) {
        if (esc && !prev_esc) got = INPUT_CAPTURE_CANCEL;
        for (int i = 1; i < KEY_COUNT && !got; i++)
            if (k[i] && !prev_k[i]) got = INPUT_CAPTURE_KEY, *id = i;
        for (int i = 1; i < PAD_COUNT && !got; i++)
            if (p[i] && !prev_p[i]) got = INPUT_CAPTURE_PAD, *id = i;
    }
    memcpy(prev_k, k, sizeof k);
    memcpy(prev_p, p, sizeof p);
    prev_esc = esc;
    return got;
}

int input_rumble_triggers_enabled(void) {
    return cfg_bool("XC2_RUMBLE_TRIGGERS");
}

int input_rumble(uint16_t low, uint16_t high, uint32_t ms) {
    int ok = 0;
    static int triggers = -1;
    static unsigned seen;
    if (triggers < 0 || seen != cfg_version()) seen = cfg_version(), triggers = input_rumble_triggers_enabled();
    plat_mutex_lock(&lock);
    if (state == 1 && pad && pad_rumble) {
        ok = SDL_RumbleGamepad(pad, low, high, ms);
        if (triggers) SDL_RumbleGamepadTriggers(pad, high, high, ms);   // unsupported pads return false: ignored
    }
    plat_mutex_unlock(&lock);
    return ok;
}

// SDL gamepad sensor axes (SDL_sensor.h, a gamepad held in front of you): x to the right, y up out of the face (lying
// flat face up, +y points at the ceiling), z toward the player (out of the bottom edge). The accelerometer reads the
// push against gravity in m/s^2 (lying flat: y = +9.81); the gyro reads rad/s, counter-clockwise positive (right hand).
// Switch six-axis axes (nn::hid, as MacNativeGames' GCMotion feed and its Pro Controller HID path use them): x to the
// right, y toward the top edge (away from the player), z out of the face; acceleration as gravity reads (lying flat:
// z = -1 G). So Switch x = SDL x, Switch y = -SDL z, Switch z = SDL y: a rotation (right-handed to right-handed), so the
// gyro keeps its sense, while the acceleration is also negated (push -> gravity) and scaled to G.
void input_motion_axes(const float a[3], const float g[3], double acc[3], double gyro[3]) {
    acc[0] = -a[0] / SDL_STANDARD_GRAVITY;
    acc[1] = a[2] / SDL_STANDARD_GRAVITY;
    acc[2] = -a[1] / SDL_STANDARD_GRAVITY;
    gyro[0] = g[0];
    gyro[1] = -g[2];
    gyro[2] = g[1];
}

// Under lock: (re)enable the sensors when the open gamepad changed; 1 if it has both and they are on.
static int sensors_ready(SDL_Gamepad *source) {
    SDL_JoystickID id = SDL_GetGamepadID(source);
    if (id == sensor_pad) return sensor_ok;
    sensor_pad = id;
    gyro_status = GYRO_IDLE;
    // Keep raw serials out of the ini. Identical models without serials can share a key.
    char guid[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid, sizeof guid);
    const char *parts[] = {guid, SDL_GetGamepadName(source), SDL_GetGamepadSerial(source),
                           SDL_GetGamepadSteamHandle(source) ? "steam" : "direct"};
    sensor_key = UINT64_C(14695981039346656037);
    for (unsigned i = 0; i < sizeof parts / sizeof *parts; ++i) {
        for (const char *s = parts[i]; s && *s; ++s)
            sensor_key = (sensor_key ^ (uint8_t)*s) * UINT64_C(1099511628211);
        sensor_key *= UINT64_C(1099511628211);
    }
    tracking_reports = 0;
    __atomic_store_n(&sensor_reports, 0, __ATOMIC_RELAXED);
    SDL_SetEventEnabled(SDL_EVENT_GAMEPAD_SENSOR_UPDATE, false);
    // motion_pick has already started both sensors for a separate controller.
    sensor_ok = source == steam_motion.raw ||
                (SDL_GamepadHasSensor(source, SDL_SENSOR_GYRO) && SDL_GamepadHasSensor(source, SDL_SENSOR_ACCEL) &&
                 SDL_SetGamepadSensorEnabled(source, SDL_SENSOR_GYRO, true) &&
                 SDL_SetGamepadSensorEnabled(source, SDL_SENSOR_ACCEL, true));
    if (sensor_ok) rt_log("input: motion sensors on (gyro %.0f Hz, accelerometer %.0f Hz)",
                          (double)SDL_GetGamepadSensorDataRate(source, SDL_SENSOR_GYRO),
                          (double)SDL_GetGamepadSensorDataRate(source, SDL_SENSOR_ACCEL));
    else rt_log("input: \"%s\" has no gyro and accelerometer: the six-axis sensor reads a controller at rest",
                SDL_GetGamepadName(source));
    return sensor_ok;
}

int input_motion_enabled(void) {
#ifdef __linux__
    // Also gate six_fill, which can still see cached samples after focus loss.
    if (pad_requires_focus && !ikb_foreground()) return 0;
#endif
    static _Thread_local int on = -1;
    static _Thread_local unsigned seen;
    unsigned v = cfg_version();
    if (on < 0 || v != seen) {
        seen = v;
        on = cfg_bool("XC2_MOTION");
    }
    return on;
}

void input_gyro_calibrate(void) {
    input_motion_start();
    plat_mutex_lock(&lock);
    if (cfg_from_env("XC2_GYRO_BIAS")) gyro_status = GYRO_OVERRIDE;
    else if (motion_thread != 1 || !pad || !SDL_GamepadConnected(pad) || !input_motion_enabled() ||
             !cfg_bool("XC2_GYRO_CALIBRATION") || !sensors_ready(motion_pick(&steam_motion, pad))) gyro_status = GYRO_MISSING;
    else {
        __atomic_store_n(&sensor_reports, (uint64_t)sensor_pad << 2, __ATOMIC_RELAXED);
        uint64_t now = kern_now_ns();
        measurement = (GyroMeasure){.start = now, .last = now};
        gyro_status = GYRO_MEASURING;
    }
    plat_mutex_unlock(&lock);
}

int input_gyro_status(void) {
    plat_mutex_lock(&lock);
    int status = gyro_status;
    plat_mutex_unlock(&lock);
    return status;
}

// SDL_GetGamepadSensorData can succeed for cached samples during radio silence.
// Only collect sensor events while learning. Leave all other event types alone.
static int fresh_pair(SDL_JoystickID id, int track) {
    uint64_t device = (uint64_t)id << 2;
    if (track != tracking_reports) {
        __atomic_store_n(&sensor_reports, track ? device : 0, __ATOMIC_RELAXED);
        SDL_SetEventEnabled(SDL_EVENT_GAMEPAD_SENSOR_UPDATE, track != 0);
        tracking_reports = track;
    }
    uint64_t pair = device | 3;
    return track && __atomic_compare_exchange_n(&sensor_reports, &pair, device, 0,
                                                 __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

// Called under lock. Do not keep polling a separate physical controller
// after the player turns motion off in the menu.
static int pad_sensor_read(float accel[3], float gyro[3]) {
    int connected = pad && SDL_GamepadConnected(pad);
    if (connected) SDL_UpdateGamepads();
    if (!connected || !input_motion_enabled()) {
        if (steam_motion.raw) {
            motion_release(&steam_motion);
            sensor_pad = 0;
            sensor_ok = 0;
        }
        return 0;
    }
    SDL_Gamepad *source = motion_pick(&steam_motion, pad);
    return sensors_ready(source) && SDL_GetGamepadSensorData(source, SDL_SENSOR_ACCEL, accel, 3) &&
           SDL_GetGamepadSensorData(source, SDL_SENSOR_GYRO, gyro, 3);
}

// 250 Hz: the gamepads update (reports read, rumble expiry) and the newest gyro and accelerometer sample goes into the
// fusion. Without a gamepad with sensors, or with motion off (XC2_MOTION=0, live), nothing is fed and the six-axis
// sensor reads at rest.
static void motion_main(void *arg) {
    (void)arg;
    GyroDrift drift = {0};
    SDL_JoystickID previous = 0;
    double bias[3] = {0};
    unsigned seen = 0;
    int auto_bias = -1;
    for (;;) {
        plat_wait_ns(4000000);
        float a[3], g[3];
        plat_mutex_lock(&lock);
        int have = pad_sensor_read(a, g);
        SDL_JoystickID device = sensor_pad;
        uint64_t key = sensor_key;
        if (!have) {
            // A sensorless fallback can reset gyro_status without ever producing
            // a sample. Reload calibration even if the same device comes back.
            previous = 0;
            fresh_pair(device, 0);
            if (gyro_status == GYRO_MEASURING) gyro_status = GYRO_MISSING;
            plat_mutex_unlock(&lock);
            if (drift.device) memset(&drift, 0, sizeof drift);
            continue;
        }
        unsigned version = cfg_version();
        if (auto_bias < 0 || version != seen || previous != device) {
            seen = version;
            auto_bias = cfg_bool("XC2_GYRO_AUTO_BIAS");
            int manual = cfg_bool("XC2_GYRO_CALIBRATION");
            double saved[3] = {0};
            int loaded = manual && gyro_decode(cfg_get("XC2_GYRO_BIAS"), key, saved);
            if (!auto_bias || previous != device || memcmp(saved, bias, sizeof bias))
                memset(&drift, 0, sizeof drift);
            memcpy(bias, saved, sizeof bias);
            previous = device;
            if (!manual) gyro_status = GYRO_IDLE;
            else if (gyro_status == GYRO_IDLE || gyro_status == GYRO_READY)
                gyro_status = loaded ? GYRO_READY : GYRO_IDLE;
        }
        double acc[3], gyro[3];
        input_motion_axes(a, g, acc, gyro);
        if (!isfinite(acc[0]) || !isfinite(acc[1]) || !isfinite(acc[2]) ||
            !isfinite(gyro[0]) || !isfinite(gyro[1]) || !isfinite(gyro[2])) {
            if (gyro_status == GYRO_MEASURING) gyro_status = GYRO_MOVED;
            plat_mutex_unlock(&lock);
            continue;
        }
        uint64_t now = kern_now_ns();
        int fresh = fresh_pair(device, auto_bias || gyro_status == GYRO_MEASURING);
        if (!fresh && gyro_status == GYRO_MEASURING && now - measurement.last > 200000000ull)
            gyro_status = GYRO_MISSING;
        int save = 0;
        if (fresh && gyro_status == GYRO_MEASURING) {
            int ok = gyro_measure(&measurement, acc, gyro, now, bias);
            if (ok < 0) gyro_status = GYRO_MOVED;
            if (ok > 0) {
                gyro_status = GYRO_READY;
                save = 1;
                memset(&drift, 0, sizeof drift);
            }
        }
        plat_mutex_unlock(&lock);
        if (save) {
            char record[64];
            gyro_encode(record, key, bias);
            cfg_set("XC2_GYRO_BIAS", record);
            if (!cfg_save()) {
                plat_mutex_lock(&lock);
                if (sensor_pad == device && gyro_status == GYRO_READY) gyro_status = GYRO_UNSAVED;
                plat_mutex_unlock(&lock);
            }
        }
        for (int i = 0; i < 3; ++i) gyro[i] -= bias[i];
        if (auto_bias) {
            if (fresh) {
                if (!gyro_correct(&drift, device, now, acc, gyro)) continue;
            } else {
                if (drift.device && now - drift.last > 200000000ull) memset(&drift, 0, sizeof drift);
                for (int i = 0; i < 3; ++i) gyro[i] -= drift.bias[i];
            }
        }
        motion_feed(motion_global(), acc, gyro, now);
    }
}

void input_motion_start(void) {
    plat_mutex_lock(&lock);
    if (!state) start();
    if (!motion_thread) {
        if (!input_motion_enabled()) rt_log("input: motion off (XC2_MOTION=0); it can be turned on while the game runs");
        if (state != 1) motion_thread = -1;
        else {
            if (!plat_thread_spawn(motion_main, NULL, "motion", 0)) rt_fatal("input: cannot start the motion thread");
            motion_thread = 1;
        }
    }
    plat_mutex_unlock(&lock);
}
