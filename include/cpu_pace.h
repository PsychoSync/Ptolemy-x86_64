/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_CPU_PACE_H
#define PT_CPU_PACE_H
#include <stdint.h>

/* Use uptime excluding manual pauses. Never scale TB, DEC or device clocks.
 * Each vCPU owns one instance under the engine lock. */
typedef struct {
    uint64_t deadline, resume;
    unsigned percent;
} PtCpuPace;

/* Return an uptime to wait until, or zero to execute. The normal cycle is
 * 4 ms. Account for late alarms and late wakeups, with bounded corrections
 * so a long stall cannot cause another stall or a burst of catch-up work. */
static inline uint64_t pt_cpu_pace(PtCpuPace *p, unsigned percent, uint64_t now) {
    if (percent != p->percent)
        *p = (PtCpuPace){.percent = percent};
    if (!percent || percent >= 100)
        return 0;
    if (p->deadline) {
        if (now < p->deadline)
            return 0;
        uint64_t late = now - p->deadline;
        if (late > 8000000)
            late = 8000000;
        // Extra time granted for a late wakeup has already been paid for.
        uint64_t rest = (40000 * percent + late) * (100 - percent) / percent;
        p->deadline = 0;
        p->resume = now + (rest < 8000000 ? rest : 8000000);
    }
    if (now < p->resume)
        return p->resume;
    uint64_t late = p->resume ? now - p->resume : 0;
    uint64_t credit = late > 4000000 ? 0 : late * percent / (100 - percent);
    p->resume = 0;
    p->deadline = now + 40000 * percent + (credit < 4000000 ? credit : 4000000);
    return 0;
}
#endif
