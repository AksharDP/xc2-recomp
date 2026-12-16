#include <assert.h>
#include "../runtime/pipe_autosave.h"

static int tick(PipeAutosave *s, uint64_t now, uint64_t count, int quiet) {
    return pipe_autosave_poll(s, now, quiet) && pipe_autosave_due(s, now, count, quiet);
}

int main(void) {
    PipeAutosave normal = {0}, quiet = {0};
    assert(!tick(&normal, 19999, 1, 0));
    assert(tick(&normal, 20000, 1, 0));
    assert(!tick(&normal, 40000, 1, 0));
    assert(tick(&normal, 40001, 2, 0));
    assert(!tick(&normal, 60000, 3, 0));
    assert(tick(&normal, 60001, 3, 0));

    // A long system uptime must not trigger an immediate first quiet save.
    uint64_t start = 90000000;
    assert(!tick(&quiet, start, 5, 1));
    assert(!pipe_autosave_poll(&quiet, start + 1796999, 1));
    assert(!tick(&quiet, start + 1797000, 5, 1));
    assert(!tick(&quiet, start + 1799999, 5, 1));
    assert(tick(&quiet, start + 1800000, 5, 1));
    start += 1800000;
    assert(!tick(&quiet, start + 1797000, 6, 1));
    assert(!tick(&quiet, start + 1799500, 7, 1));
    assert(!tick(&quiet, start + 1802499, 7, 1));
    assert(tick(&quiet, start + 1802500, 7, 1));
    start += 1802500;
    for (unsigned ms = 0; ms < 1920000; ms += 500)
        assert(!tick(&quiet, start + ms, 8 + ms, 1));
    assert(tick(&quiet, start + 1920000, 1920008, 1));
    assert(!tick(&quiet, start + 4000000, 1920008, 1));
    assert(tick(&quiet, start + 4000500, 1920009, 1));
    return 0;
}
