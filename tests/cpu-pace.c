/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exact time model, including late alarms and an early input wakeup. */
#include "cpu_pace.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    PtCpuPace p = {0};
    uint64_t now = 10000000000ull;
    for (unsigned v = 1; v < 100; v++) {
        for (int n = 0; n < 10; n++) {
            assert(!pt_cpu_pace(&p, v, now));
            uint64_t end = now + v * 40000;
            assert(p.deadline == end && !pt_cpu_pace(&p, v, end - 1));
            now += 4000000;
            assert(pt_cpu_pace(&p, v, end) == now && !p.deadline);
            assert(pt_cpu_pace(&p, v, now - 1) == now);
        }
    }
    assert(!pt_cpu_pace(&p, 25, now));
    assert(pt_cpu_pace(&p, 25, now + 1100000) == now + 4400000);
    assert(!pt_cpu_pace(&p, 25, now + 4550000) && p.deadline == now + 5600000);
    assert(pt_cpu_pace(&p, 25, p.deadline) == now + 8600000);
    assert(!pt_cpu_pace(&p, 100, now + 5800000) && !p.resume && !p.deadline);
    assert(!pt_cpu_pace(&p, 1, now + 6000000));
    uint64_t late = now + 10000000000ull;
    assert(pt_cpu_pace(&p, 1, late) == late + 8000000);
    assert(!pt_cpu_pace(&p, 90, late + 100) && p.deadline == late + 3600100);
    assert(!pt_cpu_pace(&p, 100, late + 200) && !p.deadline);
    puts("PASS 1..100%, wakeups, late delivery, bounded delay and live reset");
}
