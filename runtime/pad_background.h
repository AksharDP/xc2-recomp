#pragma once
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

// Use SDL's focus handling so buttons and sticks follow the same policy.
static inline int pad_background_apply(const char *mode) {
    if (!strcmp(mode, "auto")) {
        const char *game = getenv("SteamGameId");
        const char *overlay = getenv("SteamOverlayGameId");
        mode = ((game && *game) || (overlay && *overlay)) ? "0" : "1";
    }
    if (strcmp(mode, "0") && strcmp(mode, "1")) return 0;
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, mode);
    return !SDL_GetHintBoolean(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, false);
}
