// Optional split input. Called under the gamepad lock. Keep SDL's ignore list
// intact unless the user requests raw motion and every entry is understood.
#pragma once
#include <SDL3/SDL.h>

#define STEAM_VIRTUAL_VID_PID 0x28de11ffu

typedef struct {
    Uint32 ids[64];
    int count;
    char source[10];
    SDL_Gamepad *raw;
    Uint64 next_scan;
} SteamMotion;

static inline Uint32 motion_vid_pid(SDL_JoystickID id) {
    Uint16 vendor, product;
    // The gamepad vendor/product accessors can report the emulated controller.
    SDL_GetJoystickGUIDInfo(SDL_GetGamepadGUIDForID(id), &vendor, &product, NULL, NULL);
    return ((Uint32)vendor << 16) | product;
}

static inline bool motion_hidden(const SteamMotion *s, SDL_JoystickID id) {
    if (!s->count) return false;
    Uint32 pair = motion_vid_pid(id);
    for (int i = 0; i < s->count; ++i)
        if (s->ids[i] == pair) return true;
    return false;
}

static inline void motion_reveal(SteamMotion *s) {
    const char *p = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES);
    int n = 0;
    if (!p || !*p || s->count) return;
    for (;;) {
        if (n == 64) return;
        Uint32 pair = 0;
        for (int field = 0; field < 2; ++field) {
            while (*p == ' ') ++p;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            unsigned value = 0, digits = 0;
            while (SDL_isxdigit(*p)) {
                if (++digits > 4) return;
                value = value * 16 + (SDL_isdigit(*p) ? *p - '0' : SDL_tolower(*p) - 'a' + 10);
                ++p;
            }
            if (!digits || (!field && *p++ != '/')) return;
            pair = (pair << 16) | value;
        }
        if (!pair || pair == STEAM_VIRTUAL_VID_PID) return;
        s->ids[n++] = pair;
        while (*p == ' ') ++p;
        if (!*p) break;
        if (*p++ != ',') return;
    }
    if (SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, "", SDL_HINT_OVERRIDE))
        s->count = n;
}

static inline void motion_release(SteamMotion *s) {
    if (s->raw) SDL_CloseGamepad(s->raw);
    s->raw = NULL;
    s->next_scan = 0;
}

// Steam's virtual VID/PID alone cannot identify the controller behind it.
// Where SDL supplies no matching serial, require the player's explicit choice.
static inline bool motion_paired(const SteamMotion *s, SDL_Gamepad *buttons, SDL_Gamepad *raw) {
    const char *serial = SDL_GetGamepadSerial(buttons);
    const char *other = SDL_GetGamepadSerial(raw);
    int identified = serial && *serial && other && *other;
    if (identified && SDL_strcmp(serial, other)) return false;
    if (!*s->source) return identified;
    Uint32 pair = motion_vid_pid(SDL_GetGamepadID(raw));
    char id[10];
    SDL_snprintf(id, sizeof id, "%04x/%04x", (unsigned)(pair >> 16), (unsigned)(pair & 65535));
    return !SDL_strcasecmp(s->source, id);
}

// Recheck once per second for hotplug. An uninspectable pad could be a
// second Steam player, so keep motion on the button pad in that case.
static inline SDL_Gamepad *motion_pick(SteamMotion *s, SDL_Gamepad *buttons) {
    if (!s->count) return buttons;
    if (s->raw && !SDL_GamepadConnected(s->raw)) motion_release(s);
    Uint64 now = SDL_GetTicks();
    if (now < s->next_scan) return s->raw ? s->raw : buttons;
    s->next_scan = now + 1000;
    SDL_JoystickID main_id = SDL_GetGamepadID(buttons);
    if (motion_vid_pid(main_id) != STEAM_VIRTUAL_VID_PID && !SDL_GetGamepadSteamHandle(buttons)) return buttons;
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    SDL_Gamepad *choice = NULL;
    for (int i = 0; ids && i < count; ++i) {
        if (ids[i] == main_id) continue;
        SDL_Gamepad *g = SDL_OpenGamepad(ids[i]);
        if (!g || motion_vid_pid(ids[i]) == STEAM_VIRTUAL_VID_PID || SDL_GetGamepadSteamHandle(g)) {
            if (g) SDL_CloseGamepad(g);
            if (choice) SDL_CloseGamepad(choice);
            choice = NULL;
            break;
        }
        if (!motion_hidden(s, ids[i]) || !SDL_GamepadHasSensor(g, SDL_SENSOR_GYRO) ||
            !SDL_GamepadHasSensor(g, SDL_SENSOR_ACCEL)) {
            SDL_CloseGamepad(g);
            continue;
        }
        if (choice) {
            SDL_CloseGamepad(g);
            SDL_CloseGamepad(choice);
            choice = NULL;
            break;
        }
        choice = g;
    }
    SDL_free(ids);
    if (choice && !motion_paired(s, buttons, choice)) {
        SDL_CloseGamepad(choice);
        choice = NULL;
    }
    // Some devices advertise both sensors but fail to start them. Keep the
    // virtual pad usable and retry the physical source at the next scan.
    if (choice && choice != s->raw) {
        bool had_gyro = SDL_GamepadSensorEnabled(choice, SDL_SENSOR_GYRO);
        if (!SDL_SetGamepadSensorEnabled(choice, SDL_SENSOR_GYRO, true) ||
            !SDL_SetGamepadSensorEnabled(choice, SDL_SENSOR_ACCEL, true)) {
            if (!had_gyro) SDL_SetGamepadSensorEnabled(choice, SDL_SENSOR_GYRO, false);
            SDL_CloseGamepad(choice);
            choice = NULL;
        }
    }
    if (s->raw) SDL_CloseGamepad(s->raw);
    s->raw = choice;
    return choice ? choice : buttons;
}
