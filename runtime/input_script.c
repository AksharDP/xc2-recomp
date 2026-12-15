#include "input_script.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// UINT64_MAX rounds up to 2^64 in double, so the upper bound must be exclusive.
static int script_time(double value, int timed, uint64_t *out) {
    double rounded = value * (timed ? 1000.0 : 1.0) + 0.5;
    if (!(value >= 0 && rounded < 0x1p64)) return 0;
    *out = (uint64_t)rounded;
    return 1;
}

int input_script_hold(const char *args, int timed, uint64_t *hold) {
    args += strspn(args, " \t\r\n");
    if (!*args) {
        *hold = timed ? 66667 : 4;
        return 1;
    }
    char *end;
    double value = strtod(args, &end);
    return end != args && value > 0 && script_time(value, timed, hold);
}

const char *input_script_parse_head(const char *line, int first, int *timed, uint64_t *at, char name[32]) {
    if (first && !strncmp(line, "\xEF\xBB\xBF", 3)) line += 3;
    line += strspn(line, " \t");
    *timed = line[0] == '@';
    int off = 0;
    char *end;
    double value = strtod(line + *timed, &end);
    if (end == line + *timed || !script_time(value, *timed, at)) return NULL;
    if (sscanf(end, "%31s%n", name, &off) != 1) return NULL;
    return end + off;
}

int input_script_apply(ScriptEv *events, int count, uint64_t frame, uint64_t tick, int64_t world_us,
                       uint64_t *buttons, int32_t left[2], int32_t right[2], int *capture, ScriptLog log) {
    int wrote_right = 0;
    for (int i = 0; i < count; i++) {
        ScriptEv *event = &events[i];
        // Tick events remain eligible after the millisecond clock starts. Mixing
        // the two units must not disable title-menu navigation.
        if (event->timed && world_us < 0) continue;
        uint64_t now = event->timed ? (uint64_t)world_us : tick;
        if (now < event->at || (now - event->at >= event->hold && (event->logged || !event->timed))) continue;
        if (!event->logged) {
            event->logged = 1;
            if (log) log(event, frame, tick, world_us);
        }
        if (event->stick) {
            int32_t *stick = event->stick == 1 ? left : right;
            if (stick == right) wrote_right = 1;
            stick[0] = event->x;
            stick[1] = event->y;
        } else if (event->bit == SCRIPT_CAPTURE) *capture = 1;
        else *buttons |= 1ull << event->bit;
    }
    return wrote_right;
}
