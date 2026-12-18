/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "classic_watch.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    PtClassicWatch w = {0};
    uint64_t now = 0, polls = 0, ready = 4166;
    unsigned event = 0;
#define STEP(dec, count, seq, n, p) pt_classic_watch(&w, now += 250000000, dec, polls += (count), seq, n, 0x11a88, p)
    /* Ten seconds at 4 Hz, exactly, then hysteresis by episode, including recovery. */
    for (int i = 0; i < 40; i++)
        assert(!STEP(1, 0, 0, 0, 0));
    unsigned first = STEP(1, 0, 0, 0, 0);
    assert((first & 3) == PT_WATCH_DEC && STEP(1, 0, 0, 0, 0) == first);
    assert(!STEP(0, 0, 0, 0, 0));
    /* Healthy guest timer during a blocked draw. A split publication can wait indefinitely
     * without a warning unless the CPU actively polls busy status. */
    for (int i = 0; i < 120; i++)
        assert(!STEP(0, 1, ready, 44, 0));
    for (int i = 0; i < 40; i++)
        assert(!STEP(0, 20000, ready, 44, 0));
    event = STEP(0, 20000, ready, 44, 0);
    assert((event & 3) == PT_WATCH_FIFO && event != first && STEP(0, 20000, ready, 44, 0) == event);
    assert(!STEP(0, 20000, ready, 45, 0));
    for (int i = 0; i < 160; i++)
        assert(!STEP(0, 20000, ready + i / 20, 44, 0));
    for (int i = 0; i < 160; i++)
        assert(!STEP(0, 20000, ready, 44, (unsigned)i / 20));
    for (int i = 0; i < 38; i++)
        assert(!STEP(1, 20000, ready, 44, 0));
    now += 20000000000ull;
    assert(!STEP(1, 20000, ready, 44, 0));
    for (int i = 0; i < 46; i++)
        event = STEP(1, 20000, ready, 44, 0);
    assert((event & 3) == PT_WATCH_FIFO);
    assert(!STEP(0, 0, 0, 0, 0));
    puts("PASS classic-watch timer, active poll with live timer, progress, gaps and recovery");
}
