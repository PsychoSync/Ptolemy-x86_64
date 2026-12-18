/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "jit-test.h"

/* Decode the actual A64 branch without executing a fixture buffer. */
static uint32_t *next_entry(uint32_t *p) {
    assert((*p >> 26) == 5);
    return p + ((int32_t)(*p << 6) >> 6);
}

int main(void) {
    static uint32_t code[2 * 50002];
    uint32_t pc = 0x18000457, pg = 0x80000003;
    gen = 1;
    for (int i = 0; i < 50000; ++i) {
        uint32_t *p = code + 2 * i;
        link_old_entries(pc, pg, p);
        assert(blk[i].anchor == 0);
        if (i)
            assert(next_entry(code) == p);
        if (i > 1)
            assert(next_entry(p - 2) == code);
        blk[i].key = pc;
        blk[i].ppg = pg;
        blk[i].code = p;
        blk[i].dead = p + 1;
        ++nblk;
        kill_block(i);
        assert(next_entry(p) == p + 1);
    }
    for (int i = 0; i < nblk; ++i) {
        uint32_t *p = code + 2 * i;
        for (int j = 0; j < 3 && !((p - code) & 1); ++j)
            p = next_entry(p);
        assert(p == code + 2 * nblk - 1);
    }
    uint32_t *last = code + 2 * (nblk - 1);
    /* A collision or a change of SO must leave the previous dead exit intact. */
    link_old_entries(pc + 4 * HT, pg, last + 2);
    assert(blk[nblk].anchor == nblk && next_entry(last) == last + 1);
    link_old_entries(pc, pg ^ 0x80000000u, last + 2);
    assert(blk[nblk].anchor == nblk && next_entry(last) == last + 1);
    link_old_entries(pc, pg, last + 2);
    assert(next_entry(last) == code && next_entry(code) == last + 2);
    puts("PASS 50000 relinks, <=2 branches, dead exit, key separation");
    return 0;
}
