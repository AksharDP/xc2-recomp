#pragma once
#include <stdint.h>

// Owned by the pipeline cache writer. Time is monotonic milliseconds.
typedef struct {
    uint64_t interval_start, last_change, observed, saved;
    int started;
} PipeAutosave;

enum { PIPE_SAVE_MIN = 30 * 60000, PIPE_SAVE_CAP = 32 * 60000, PIPE_SAVE_IDLE = 3000 };

// Avoid taking the pipeline stats lock until a change can affect the next save.
static inline int pipe_autosave_poll(PipeAutosave *s, uint64_t now, int quiet) {
    if (!s->started) {
        s->started = 1;
        if (quiet) s->interval_start = now;
    }
    return now - s->interval_start >= (quiet ? PIPE_SAVE_MIN - PIPE_SAVE_IDLE : 20000);
}

static inline int pipe_autosave_due(PipeAutosave *s, uint64_t now, uint64_t count, int quiet) {
    if (count == s->saved) return 0;
    uint64_t elapsed = now - s->interval_start;
    if (quiet) {
        if (count != s->observed) {
            s->observed = count;
            s->last_change = now;
        }
        // Allow two extra minutes for a quiet window before forcing a checkpoint.
        if (elapsed < PIPE_SAVE_MIN || (elapsed < PIPE_SAVE_CAP && now - s->last_change < PIPE_SAVE_IDLE)) return 0;
    }
    s->interval_start = now;
    s->saved = count;
    return 1;
}
