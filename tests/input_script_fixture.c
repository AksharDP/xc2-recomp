// Exercise the production scheduler with deterministic clocks and no SDL or game files.
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "input_script.h"

static int logs;
static void logged(const ScriptEv *event, uint64_t frame, uint64_t tick, int64_t world_us) {
    (void)frame; (void)tick; (void)world_us;
    assert(event->logged);
    logs++;
}
static uint64_t poll(ScriptEv *events, int count, uint64_t tick, int64_t world_us,
                     int32_t left[2], int32_t right[2], int *capture) {
    uint64_t buttons = 1ull << 15;  // Existing real input must survive.
    input_script_apply(events, count, tick * 2, tick, world_us, &buttons, left, right, capture, logged);
    assert(buttons & (1ull << 15));
    return buttons & ~(1ull << 15);
}
int main(void) {
    char name[32];
    int timed;
    uint64_t at;
    const char *args = input_script_parse_head("  \t@26.5 LSTICK 0 32767 900", 0, &timed, &at, name);
    assert(args && timed && at == 26500 && !strcmp(name, "LSTICK") && !strcmp(args, " 0 32767 900"));
    args = input_script_parse_head("\xEF\xBB\xBF@4500 A 200", 1, &timed, &at, name);
    assert(args && timed && at == 4500000 && !strcmp(name, "A") && !strcmp(args, " 200"));
    args = input_script_parse_head("\xEF\xBB\xBF  300 B", 1, &timed, &at, name);
    assert(args && !timed && at == 300 && !strcmp(name, "B") && !*args);
    assert(!input_script_parse_head("  \t", 0, &timed, &at, name));
    assert(!input_script_parse_head("\xEF\xBB\xBF@20 X", 0, &timed, &at, name));
    assert(!input_script_parse_head("  @nan A 200", 0, &timed, &at, name));
    assert(!input_script_parse_head("@1e17 A", 0, &timed, &at, name));
    assert(!input_script_parse_head("18446744073709551616 A", 0, &timed, &at, name));
    uint64_t hold;
    args = input_script_parse_head("  @0 A inf", 0, &timed, &at, name);
    assert(args && !input_script_hold(args, timed, &hold));
    assert(!input_script_hold(" inf", 1, &hold));
    assert(!input_script_hold(" nan", 0, &hold));
    assert(!input_script_hold(" 1e17", 1, &hold));
    assert(input_script_hold(" 26.5", 1, &hold) && hold == 26500);
    assert(input_script_hold(" ", 1, &hold) && hold == 66667);
    assert(input_script_hold("", 0, &hold) && hold == 4);
    ScriptEv mixed[] = {
        {.at = 300, .hold = 4, .bit = 0},
        {.at = 25000000, .hold = 50000, .bit = 2, .timed = 1},
    };
    int32_t left[2] = {0}, right[2] = {0};
    int capture = 0;
    ScriptEv wrapping = {.at = UINT64_MAX - 2, .hold = 4, .bit = 1, .logged = 1};
    assert(poll(&wrapping, 1, UINT64_MAX, 0, left, right, &capture) == 2);
    assert(!poll(mixed, 2, 299, 4983333, left, right, &capture));
    assert(poll(mixed, 2, 300, 5000000, left, right, &capture) == 1);
    assert(poll(mixed, 2, 303, 5050000, left, right, &capture) == 1);
    assert(!poll(mixed, 2, 304, 5066667, left, right, &capture));
    assert(logs == 1);
    // At the later time, both event types can be active together.
    mixed[0].at = 1500;
    assert(poll(mixed, 2, 1500, 25000000, left, right, &capture) == 5);
    assert(poll(mixed, 2, 1502, 25049999, left, right, &capture) == 5);
    assert(poll(mixed, 2, 1504, 25050000, left, right, &capture) == 0);
    assert(logs == 2);

    // The full title-navigation prefix stays active when a later timed action is present.
    ScriptEv navigation[] = {
        {.at = 300, .hold = 4, .bit = 0},
        {.at = 520, .hold = 4, .bit = 0},
        {.at = 700, .hold = 4, .bit = 0},
        {.at = 900, .hold = 4, .bit = 0},
        {.at = 33333000, .hold = 1000, .bit = 2, .timed = 1},
    };
    const uint64_t title_ticks[] = {300, 520, 700, 900};
    for (int i = 0; i < 4; i++)
        assert(poll(navigation, 5, title_ticks[i], (int64_t)(title_ticks[i] * 1000000 / 60),
                    left, right, &capture) == 1);
    assert(poll(navigation, 5, 2000, 33333000, left, right, &capture) == 4);

    ScriptEv late[] = {
        {.at = 10, .hold = 1, .bit = 1},
        {.at = 100000, .hold = 1, .bit = 3, .timed = 1},
    };
    assert(!poll(late, 2, 0, -1, left, right, &capture));
    assert(poll(late, 2, 20, 200000, left, right, &capture) == 8);
    assert(!poll(late, 2, 20, 200000, left, right, &capture));
    assert(!late[0].logged && late[1].logged);

    ScriptEv segments[] = {
        {.at = 1, .hold = 4, .stick = 1, .x = 100, .y = 200},
        {.at = 1000, .hold = 1000, .timed = 1, .stick = 2, .x = -300, .y = 400},
        {.at = 1, .hold = 4, .stick = 1, .x = 500, .y = 600},
        {.at = 1, .hold = 4, .bit = SCRIPT_CAPTURE},
    };
    assert(!poll(segments, 4, 1, 1000, left, right, &capture));
    assert(left[0] == 500 && left[1] == 600); // Last active segment wins on its own stick.
    assert(right[0] == -300 && right[1] == 400 && capture == 1);
    int before = logs;
    poll(segments, 4, 2, 1500, left, right, &capture);
    assert(logs == before);
    left[0] = 7; left[1] = 8; right[0] = 9; right[1] = 10; capture = 0;
    poll(segments, 4, 5, 2000, left, right, &capture);
    assert(left[0] == 7 && left[1] == 8 && right[0] == 9 && right[1] == 10 && !capture);
    // A right-stick override must replace the mouse boost even when the axes match.
    ScriptEv override[] = {
        {.at = 1, .hold = 5, .stick = 1, .x = 300},
        {.at = 2, .hold = 2, .stick = 2, .x = 9, .y = 10},
        {.at = 3, .hold = 1, .stick = 2},
    };
    uint64_t buttons = 0;
    assert(!input_script_apply(override, 3, 1, 1, 0, &buttons, left, right, &capture, NULL));
    assert(input_script_apply(override, 3, 2, 2, 0, &buttons, left, right, &capture, NULL));
    assert(right[0] == 9 && right[1] == 10);
    assert(input_script_apply(override, 3, 3, 3, 0, &buttons, left, right, &capture, NULL));
    assert(!right[0] && !right[1]);
    assert(!input_script_apply(override, 3, 4, 4, 0, &buttons, left, right, &capture, NULL));
    return 0;
}
