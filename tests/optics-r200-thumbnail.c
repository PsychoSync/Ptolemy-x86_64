/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Mac OS 9 Monitors in thousands of colours (b6-125n), synthetic input pixels. */
#include "frontend.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { RB = 0x88800000, TX = 0x8bb92000, FB = 0x88008000, X = 941, Y = 509 };
static PtRadeon *d;
static uint32_t queue[2048], tail;
static void wr(unsigned a, uint32_t v) {
    assert(!pt_radeon_mmio(d, a, (uint8_t *)&v, 4, 1));
}
static void reg(unsigned a, uint32_t v) {
    queue[tail++] = a / 4;
    queue[tail++] = v;
}
static unsigned color(unsigned x, unsigned y) {
    return x == 15 || y == 37 ? 0 : (x & 1 ? 0xff : 0xff00) | (y & 1 ? 0xff0000 : 0);
}
int main(int argc, char **argv) {
    static uint8_t ram[4096];
    PtRadeonConfig c = {.ram = {ram, sizeof ram, NULL}, .vram_mb = 64};
    setenv("PT_RADEON_ID", "4966", 1);
    setenv("OPTICS_INTERNAL", "1", 1);
    optics_frontend_set_executor(optics_metal_executor());
    assert(!pt_radeon_create(&d, &c));
    wr(0x148, 0x8bff8800);
    wr(0x700, RB);
    wr(0x704, 10);
    reg(0x146c, 0x52f036d2);
    reg(0x142c, 0x1022ee48);
    reg(0x147c, 0);
    reg(0x16cc, 0xffffffff);
    reg(0x16ec, 0);
    reg(0x16f0, 0x1fff1fff);
    reg(0x1438, 0);
    reg(0x143c, 0x04000001);
    static const uint32_t upload[] = {0xc3009400, 0x53cc36fa, 0x00a2ee48, 0, 0x00260014,
                                      0x02670285, 0x00140198, 0, 0x00260014, 760};
    for (unsigned i = 0; i < sizeof upload / 4; ++i)
        queue[tail++] = upload[i];
    for (unsigned y = 0; y < 38; ++y)
        for (unsigned x = 0; x < 20; ++x)
            queue[tail++] = __builtin_bswap32(color(x, y));
    reg(0x2080, 0x00240000);
    reg(0x2140, 2);
    reg(0x1c38, 0x4040);
    reg(0x1c3c, 0xc50);
    reg(0x1c40, FB);
    reg(0x1d80, 0xc00);
    reg(0x1c48, 0x600);
    reg(0x1c4c, 0x1800001e);
    reg(0x1c50, 2);
    reg(0x1c84, 0x11000003);
    reg(0x1c88, 0x6486);
    reg(0x1c8c, TX);
    reg(0x2c48, 0);
    reg(0x1d14, 0x0025000f);
    reg(0x1d18, 0x60);
    reg(0x2f20, 0x3800);
    reg(0x2f24, 0x11000);
    reg(0x2f28, 0x3800);
    reg(0x2f2c, 0x11000);
    reg(0x2680, 0);
    reg(0x16c4, 0xf00);
    reg(0x2088, 0);
    reg(0x208c, 2);
    reg(0x20b0, argc > 1 && argv[1][0] == 'e' ? 0x1100 : 0x100);
    reg(0x26c0, 0x01fd03ad);
    reg(0x1c44, 0x022303bd);
    static const uint32_t draw[] = {0xc00c3500, 0x00030038, 0x446f4000, 0x43fe8000, 0x41800000, 0,
        0x446b4000, 0x43fe8000, 0, 0, 0x446b4000, 0x4408c000, 0, 0x42180000};
    for (unsigned i = 0; i < sizeof draw / 4; ++i)
        queue[tail++] = draw[i];
    if (argc > 1 && argv[1][0] == 'n')
        queue[tail - 10] = queue[tail - 1] = 0x3f800000;
    assert(optics_frontend_gpu_write(d, RB, queue, tail * 4));
    wr(0x714, tail);
    for (unsigned i = 1; i < 10000 && !optics_frontend_idle(d); ++i) {
        pt_radeon_service(d, i * 1000000ull);
        usleep(1000);
    }
    assert(optics_frontend_idle(d));
    OpticsFrontendStats s;
    optics_frontend_stats(d, &s);
    printf("draws=%llu blits=%llu refused=%llu faults=%llu\n", s.draws, s.blits, s.packets_refused+s.draws_refused+s.blits_refused, s.translate_faults);
    unsigned bad = 0, txbad = 0;
    for (unsigned y = 0; y < 38; ++y) {
        uint16_t row[16];
        uint32_t src[20];
        assert(!pt_radeon_vram(d, 0x8000 + 2 * ((Y + y) * 1536 + X), (uint8_t *)row, sizeof row, 0));
        assert(optics_frontend_gpu_read(d, TX + 128 * y, src, sizeof src));
        for (unsigned x = 0; x < 20; ++x) {
            unsigned rgb = color(x, y), want = ((rgb >> 9) & 0x7c00) | ((rgb >> 6) & 0x03e0) | ((rgb >> 3) & 31);
            txbad += src[x] != rgb;
            bad += x < 16 && (row[x] & 0x7fff) != want;
        }
        if (y < 2) printf("src %08x %08x row %04x %04x\n", src[0], src[1], row[0], row[1]);
    }
    pt_radeon_close(d);
    printf("texture bad=%u/760 target bad=%u/608\n", txbad, bad);
    return !!(bad || txbad || s.draws != 1 || s.blits != 2 || s.packets_refused || s.draws_refused || s.blits_refused || s.translate_faults || s.failed);
}
