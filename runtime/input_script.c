#include "input_script.h"

void input_script_apply(ScriptEv *events, int count, uint64_t frame, uint64_t tick, int64_t world_us,
                        uint64_t *buttons, int32_t left[2], int32_t right[2], int *capture, ScriptLog log) {
    for (int i = 0; i < count; i++) {
        ScriptEv *event = &events[i];
        // Tick events remain eligible after the millisecond clock starts. Mixing
        // the two units must not disable title-menu navigation.
        if (event->timed && world_us < 0) continue;
        uint64_t now = event->timed ? (uint64_t)world_us : tick;
        if (now < event->at || (now >= event->at + event->hold && (event->logged || !event->timed))) continue;
        if (!event->logged) {
            event->logged = 1;
            if (log) log(event, frame, tick, world_us);
        }
        if (event->stick) {
            int32_t *stick = event->stick == 1 ? left : right;
            stick[0] = event->x;
            stick[1] = event->y;
        } else if (event->bit == SCRIPT_CAPTURE) *capture = 1;
        else *buttons |= 1ull << event->bit;
    }
}
