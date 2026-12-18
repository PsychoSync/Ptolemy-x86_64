/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_CLASSIC_WATCH_H
#define PT_CLASSIC_WATCH_H
#include <stdint.h>

/* CPU owner only, in virtual nanoseconds. A host stall is not a spinning guest.
 * A healthy decrementer does not rule out a 3D driver waiting on itself. */
enum { PT_WATCH_DEC = 1, PT_WATCH_FIFO = 2 };
typedef struct {
    uint64_t last, dec, fifo, ready, poll;
    uint32_t depth, at, progress;
    unsigned reason, event;
} PtClassicWatch;

static inline unsigned pt_classic_watch(PtClassicWatch *w, uint64_t now, int masked_dec, uint64_t polls,
                                        uint64_t ready, uint32_t depth, uint32_t at, uint32_t progress) {
    int gap = now - w->last > 1000000000ull;
    w->last = now;
    if (gap || !masked_dec)
        w->dec = 0;
    else if (!w->dec)
        w->dec = now;
    if (gap || !ready || polls - w->poll < 32 || ready != w->ready || w->depth != depth ||
        w->at != at || w->progress != progress)
        w->fifo = 0;
    else if (!w->fifo)
        w->fifo = now;
    w->poll = polls;
    w->ready = ready;
    w->depth = depth;
    w->at = at;
    w->progress = progress;
    unsigned reason = w->fifo && now - w->fifo >= 10000000000ull ? PT_WATCH_FIFO
                    : w->dec && now - w->dec >= 10000000000ull ? PT_WATCH_DEC : 0;
    if (reason != w->reason) {
        w->event += 4;
        w->reason = reason;
    }
    return reason ? w->event | reason : 0;
}
#endif
