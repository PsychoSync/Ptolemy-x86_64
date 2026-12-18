/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host-data blits (colour source, 8 bpp, as Leopard's window server uploads glyph masks) with and without destination
 * clipping, BITBLT_MULTI with destination clipping, and DST_ENDIAN on register copies: applied into system memory (the
 * PCI GART), not into VRAM. The glyph words are the ones Leopard sent. */
#include "frontend.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static void wr(PtRadeon *d, unsigned a, uint32_t v) {
    uint8_t b[4];
    for (unsigned k = 0; k < 4; k++)
        b[k] = (uint8_t)(v >> (k * 8));
    assert(!pt_radeon_mmio(d, a, b, 4, 1));
}
static void word(PtRadeon *d, unsigned i, uint32_t v) {
    uint8_t b[4];
    for (unsigned k = 0; k < 4; k++)
        b[k] = (uint8_t)(v >> (k * 8));
    assert(optics_frontend_gpu_write(d, 0x800000 + 4 * i, b, 4));
}
int main(void) {
    static uint8_t ram[16384];
    PtRadeonConfig c = {.ram = {ram, sizeof ram, NULL}};
    PtRadeon *d;
    assert(!pt_radeon_create(&d, &c));
    enum {
        ATLAS = 0x367000,
        P = 320
    };
    static uint8_t atlas[P * 16], out[P * 16];
    memset(atlas, 0xa5, sizeof atlas);
    assert(optics_frontend_gpu_write(d, ATLAS, atlas, sizeof atlas));
    static const uint32_t glyph[13] = {0x11d91300, 0x0ac67815, 0xff170088, 0xfd8d15ff, 0x172ce1ad,
                                       0x8d15ff18, 0xc4569e8d, 0x15ff7bb8, 0x009e8d15, 0xffee2200,
                                       0x9e8d15ff, 0x7b00009e, 0x8d000000};
    uint8_t bytes[52];
    for (unsigned i = 0; i < 13; i++)
        for (unsigned k = 0; k < 4; k++)
            bytes[4 * i + k] = (uint8_t)(glyph[i] >> (24 - 8 * k));
    wr(d, 0x146c, 0x03cc32fa);
    wr(d, 0x142c, (P / 64) << 22 | ATLAS >> 10);
    wr(d, 0x16ec, 0);
    wr(d, 0x16f0, P << 16 | P); /* GMC, DST_PITCH_OFFSET, scissor */
    wr(d, 0x1438, 0 << 16 | 12);
    wr(d, 0x143c, 7 << 16 | 7);
    for (unsigned i = 0; i < 13; i++)
        wr(d, 0x17c0, glyph[i]);
    assert(optics_frontend_gpu_read(d, ATLAS, out, sizeof out));
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < P; x++)
            assert(out[y * P + x] == (y < 7 && x >= 12 && x < 19 ? bytes[y * 7 + x - 12] : 0xa5));
    assert(out[1 * P + 13] == 0xff && out[6 * P + 17] == 0x9e); /* the glyph's stems (a lowercase letter's) */
    /* Clipped: the same glyph at (6,2), scissor right 10, bottom 5: columns 6-9 of rows 2-4 only. */
    wr(d, 0x16f0, 5 << 16 | 10);
    wr(d, 0x1438, 2 << 16 | 6);
    wr(d, 0x143c, 7 << 16 | 7);
    for (unsigned i = 0; i < 13; i++)
        wr(d, 0x17c0 + 4 * (i % 8), glyph[i]);
    assert(optics_frontend_gpu_read(d, ATLAS, out, sizeof out));
    for (unsigned y = 2; y < 9; y++)
        for (unsigned x = 6; x < 13; x++) {
            uint8_t want = y < 5 && x < 10    ? bytes[(y - 2) * 7 + x - 6]
                           : x >= 12 && y < 7 ? bytes[y * 7 + x - 12]
                                              : 0xa5;
            assert(out[y * P + x] == want);
        }
    /* SRC_ENDIAN 2 left by an earlier copy: the same words, the same glyph at (24,8). */
    wr(d, 0x16f0, P << 16 | P);
    wr(d, 0x15d4, 2);
    wr(d, 0x1438, 8 << 16 | 24);
    wr(d, 0x143c, 7 << 16 | 7);
    for (unsigned i = 0; i < 13; i++)
        wr(d, 0x17c0, glyph[i]);
    wr(d, 0x15d4, 0);
    assert(optics_frontend_gpu_read(d, ATLAS, out, sizeof out));
    for (unsigned y = 8; y < 15; y++)
        assert(!memcmp(out + y * P + 24, bytes + (y - 8) * 7, 7) && out[y * P + 23] == 0xa5 && out[y * P + 31] == 0xa5);
    /* 16 bpp (GMC datatype 3, ARGB1555 - Mac OS 9's RAVE textures): the low half first, bytes high first: words
     * aabbccdd 11223344 give the pixels ccdd aabb 3344 1122 as bytes cc dd aa bb 33 44 11 22 */
    wr(d, 0x146c, 0x03cc33fa);
    wr(d, 0x1438, 15 << 16 | 0);
    wr(d, 0x143c, 1 << 16 | 4);
    wr(d, 0x17c0, 0xaabbccdd);
    wr(d, 0x17c0, 0x11223344);
    assert(optics_frontend_gpu_read(d, ATLAS, out, sizeof out));
    static const uint8_t px16[8] = {0xcc, 0xdd, 0xaa, 0xbb, 0x33, 0x44, 0x11, 0x22};
    assert(!memcmp(out + 15 * P, px16, 8) && out[15 * P + 8] == 0xa5);
    OpticsFrontendStats st;
    optics_frontend_stats(d, &st);
    assert(st.blits == 4 && !st.blits_refused);
    /* BITBLT_MULTI, 32 bpp, destination clipping as Leopard sends it (GMC 0x52cc36fb, 8 words). */
    enum {
        SRC = 0x100000,
        DST = 0x200000,
        SP = 4096,
        DP = 4096
    };
    static uint8_t src[SP * 8], dst[DP * 8];
    for (unsigned i = 0; i < sizeof src; i++)
        src[i] = (uint8_t)(i * 13 + i / SP);
    memset(dst, 0x5a, sizeof dst);
    assert(optics_frontend_gpu_write(d, SRC, src, sizeof src) && optics_frontend_gpu_write(d, DST, dst, sizeof dst));
    word(d, 0, 0xc0079b00);
    word(d, 1, 0x52cc36fb);
    word(d, 2, (SP / 64) << 22 | SRC >> 10);
    word(d, 3, (DP / 64) << 22 | DST >> 10);
    word(d, 4, 1 << 16 | 3);
    word(d, 5, 6 << 16 | 9); /* scissor: x 3-8, y 1-5 */
    word(d, 6, 10u << 16 | 0);
    word(d, 7, 1u << 16 | 0);
    word(d, 8, 12u << 16 | 8); /* src (10,0) -> dst (1,0), 12 x 8 */
    wr(d, 0x700, 0x800000);
    wr(d, 0x704, 9);
    wr(d, 0x714, 9);
    assert(optics_frontend_gpu_read(d, DST, dst, sizeof dst));
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 16; x++)
            for (unsigned b = 0; b < 4; b++) {
                int in = x >= 3 && x < 9 && y >= 1 && y < 6;
                assert(dst[y * DP + 4 * x + b] == (in ? src[y * SP + 4 * (x - 1 + 10) + b] : 0x5a));
            }
    optics_frontend_stats(d, &st);
    assert(st.blits == 5 && !st.packets_refused && !st.blits_refused);
    /* A window read back as Leopard's kext does it: VRAM -> PCI GART (page 0 of 0x0fc00000 at RAM 0x2000), 4 x 2
     * pixels, SRC_ENDIAN 0, DST_ENDIAN 2: each word reversed in RAM. Then the same copy into VRAM with DST_ENDIAN
     * still 2: unchanged bytes. */
    enum {
        GART = 0x0fc00000,
        GP = 64
    };
    ram[0] = 0x00;
    ram[1] = 0x20; /* page table entry (little-endian): page 0 -> 0x2000 */
    wr(d, 0x0148, 0x0fbf0000);
    wr(d, 0x0ab0, 0);
    wr(d, 0x01dc, GART);
    wr(d, 0x01e0, GART + 0xfff);
    wr(d, 0x01d0, 1); /* MC_FB_LOCATION, PCIGART_PT_BASE, AIC_LO/HI, AIC_CNTL */
    memset(ram + 0x2000, 0x77, 4096);
    wr(d, 0x146c, 0x52cc36f3);
    wr(d, 0x16cc, 0xffffffff);
    wr(d, 0x1428, (SP / 64) << 22 | SRC >> 10);
    wr(d, 0x142c, (GP / 64) << 22 | GART >> 10);
    wr(d, 0x15d4, 0);
    wr(d, 0x15d0, 2);
    wr(d, 0x1434, 0);
    wr(d, 0x1438, 0);
    wr(d, 0x143c, 2 << 16 | 4);
    for (unsigned y = 0; y < 2; y++)
        for (unsigned x = 0; x < 16; x++)
            assert(ram[0x2000 + y * GP + x] == src[y * SP + (x ^ 3)]);
    assert(ram[0x2000 + 16] == 0x77 && ram[0x2000 + 2 * GP] == 0x77);
    wr(d, 0x142c, (DP / 64) << 22 | DST >> 10);
    wr(d, 0x143c, 2 << 16 | 4);
    wr(d, 0x15d0, 0);
    assert(optics_frontend_gpu_read(d, DST, dst, sizeof dst));
    for (unsigned y = 0; y < 2; y++)
        assert(!memcmp(dst + y * DP, src + y * SP, 16));
    optics_frontend_stats(d, &st);
    assert(st.blits == 7 && !st.blits_refused);
    /* ATI RAVE: the old window clip excludes the entire 64x64 upload.
     * The driver resets four edges instead of writing the two packed registers. */
    wr(d, 0x16ec, 0x006000a0);
    wr(d, 0x16f0, 0x01f00320);
    wr(d, 0x146c, 0x53cc33fa);
    wr(d, 0x1404, ATLAS);
    wr(d, 0x1408, 128);
    wr(d, 0x1700, 3);
    wr(d, 0x1640, 0);
    wr(d, 0x1644, 2048);
    wr(d, 0x1648, 0);
    wr(d, 0x164c, 2048);
    wr(d, 0x1438, 0);
    wr(d, 0x143c, 0x00400040);
    for (int i = 0; i < 2048; ++i)
        wr(d, 0x17c0, 0xaabbccdd);
    uint8_t tile[8192];
    assert(optics_frontend_gpu_read(d, ATLAS, tile, sizeof tile));
    for (int i = 0; i < 8192; ++i)
        assert(tile[i] == px16[i % 4]);
    /* A partial update must retain the other coordinates from the packed write. */
    wr(d, 0x16ec, 2u << 16 | 4u);
    wr(d, 0x16f0, 6u << 16 | 7u);
    wr(d, 0x1640, 1);
    wr(d, 0x164c, 3);
    wr(d, 0x143c, 0x00080008);
    for (int i = 0; i < 32; ++i)
        wr(d, 0x17c0, 0);
    assert(optics_frontend_gpu_read(d, ATLAS, tile, sizeof tile));
    for (int i = 0; i < 8192; ++i)
        assert(tile[i] == (i >= 258 && i < 270 ? 0 : px16[i % 4]));
    wr(d, 0x1644, 3);
    wr(d, 0x1648, 1);
    wr(d, 0x143c, 0x00080008);
    for (int i = 0; i < 32; ++i)
        wr(d, 0x17c0, 0xffffffff);
    assert(optics_frontend_gpu_read(d, ATLAS, tile, sizeof tile));
    for (int i = 0; i < 8192; ++i) {
        int x = i % 128 / 2, y = i / 128;
        int white = x >= 1 && x < 3 && y >= 1 && y < 3;
        int black = x >= 1 && x < 7 && y == 2;
        assert(tile[i] == (white ? 255 : black ? 0 : px16[i % 4]));
    }
    puts("PASS: RAVE texture upload, split and packed scissor writes");
    pt_radeon_close(d);
    puts("PASS: host-data glyph upload (packed rows, high byte first whatever SRC_ENDIAN), scissor clipping, BITBLT_MULTI destination clipping, DST_ENDIAN into the GART only");
    return 0;
}
