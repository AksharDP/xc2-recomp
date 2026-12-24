// Script scheduling without a window system or a gamepad. The caller supplies both game clocks.
#pragma once
#include <stdint.h>

int input_script_hold(const char *args, int timed, uint64_t *hold);

// Parse the clock, timestamp and control name. Return the remaining arguments or NULL.
const char *input_script_parse_head(const char *line, int first, int *timed, uint64_t *at, char name[32]);

typedef struct {
    uint64_t at, hold;   // ticks, or microseconds when timed
    int bit, stick, timed;
    int32_t x, y;
    int logged;
    char text[48];
} ScriptEv;

// Capture has no npad bit; input.c handles it through a separate output.
enum { SCRIPT_CAPTURE = 64 };
typedef void (*ScriptLog)(const ScriptEv *event, uint64_t frame, uint64_t tick, int64_t world_us);

// OR buttons into existing input and overwrite active stick segments in script order.
// Timed events missed between polls apply once; tick events retain their original hold window.
// Return whether a segment supplied the right stick, even if its axes were unchanged.
int input_script_apply(ScriptEv *events, int count, uint64_t frame, uint64_t tick, int64_t world_us,
                       uint64_t *buttons, int32_t left[2], int32_t right[2], int *capture, ScriptLog log);
