/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "jit-test.h"

int main(void) {
    static CPU c;
    c.pc = 0x2000;
    c.msr = MSR_PR | MSR_FP;
    assert(range_parse(NULL) && range_parse("0") && !in_range(&c));
    assert(!range_parse("2000-2000") && !range_parse("2000-1fff") && !range_parse("2001-3000"));
    assert(!range_parse("2000-4001") && !range_parse("2000-4000x"));
    assert(!range_parse("-1000-3000") && !range_parse("2000--1000"));
    assert(range_parse("2000-4000") && in_range(&c));
    c.msr &= ~MSR_PR;
    assert(!in_range(&c));
    c.msr |= MSR_PR;
    c.pc = 0x1ffc;
    assert(!in_range(&c));
    c.pc = 0x4000;
    assert(!in_range(&c));
    c.mem = calloc(1, 0x5000);
    assert(c.mem);
    c.preg[0] = (PRegion){0, 0x5000, c.mem, 0};
    c.npreg = 1;
    c.pc = 0x3ffc;
    memcpy(c.mem + c.pc, "\x38\x63\x00\x01", 4);
    c.gpr[3] = 40;
    assert(!block(&c) && c.pc == 0x4000 && c.gpr[3] == 41 && range_steps == 1);
    assert(!check && maxblk == 128 && !nolink && !nojc);
    free(c.mem);
    puts("OK: user range, last instruction, normal block configuration");
    return 0;
}
