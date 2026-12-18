/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "jit-test.h"

int main(void) {
    static uint32_t code[2 * 50001];
    uint32_t pc = 0x18002003, other = pc + 4 * HT, pg = 0x80012345;
    uint32_t h = hix(pc, pg);
    gen = 1;
    assert(hix(other, pg) == h);
    insert(pc, pg, code);
    insert(other, pg, code + 2);
    for (int i = 0; i < 50000; ++i) {
        uint32_t *p = code + (i ? 2 * (i + 1) : 0);
        if (i)
            insert(pc, pg, p);
        assert(ht[(h + 2) & (HT - 1)].epoch != gen);
        assert(lookup(pc, pg) == p);
        blk[i].key = pc;
        blk[i].ppg = pg;
        blk[i].code = p;
        blk[i].dead = p + 1;
        kill_block(i);
        assert(!lookup(pc, pg));
        assert(lookup(other, pg) == code + 2);
    }
    ++gen;
    assert(!lookup(other, pg));
    puts("PASS 50000 rewrites, collision, generation");
    return 0;
}
