/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CNTL_PAINT (packet3 0x91) as Mac OS 9's ATI Graphics Accelerator sends it on the Radeon 9000 (u718), 32 bits:
 *   - a solid fill (GMC 52f036d2): the colour, corners y << 16 | x, the bottom-right one exclusive;
 *   - the outline of a window being dragged (GMC d2500612): white through the grey 8x8 pattern 55aa55aa with ROP 50h
 *     (brush AND NOT destination) inverts every other pixel and leaves the rest; sent again, it restores the picture;
 *   - a pattern that tells rows and bits apart, copied (ROP f0h), and one with a background (the Accelerator's other
 *     pattern fill: background, foreground, the two words);
 *   - the brush origin BRUSH_Y_X (QuickDraw's portBits.bounds.left & 7): the card's column (x + BRUSH_X) & 7, row
 *     (y + BRUSH_Y) & 7 (c241);
 *   - refused, the picture untouched: a ROP that needs a source, a pattern of colours;
 * and ROP3s of source and destination (QuickDraw's CopyBits modes, c241) in HOSTDATA_BLT (94h), TRANS_BITBLT (9Ch) and
 * BITBLT_MULTI (9Bh): 66h, 99h, 33h; at 16 bits and in 256 colours (8 bits) as well. */
#include "frontend.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
enum {
    RING = 0x800000,
    DST = 0x900000,
    PITCH = 256, /* bytes: 64 pixels */
    ROWS = 16
};
static PtRadeon *d;
static unsigned ring;
static void wr(unsigned a, uint32_t v) {
    uint8_t b[4];
    for (unsigned k = 0; k < 4; k++)
        b[k] = (uint8_t)(v >> (k * 8));
    assert(!pt_radeon_mmio(d, a, b, 4, 1));
}
static void send(const uint32_t *w, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        uint8_t b[4];
        for (unsigned k = 0; k < 4; k++)
            b[k] = (uint8_t)(w[i] >> (k * 8));
        assert(optics_frontend_gpu_write(d, RING + 4 * ring++, b, 4));
    }
    wr(0x714, ring);
}
static uint32_t at(const uint8_t *p, unsigned x, unsigned y) {
    const uint8_t *b = p + y * PITCH + x * 4;
    return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}
int main(void) {
    static uint8_t ram[4096], was[PITCH * ROWS], got[PITCH * ROWS];
    PtRadeonConfig c = {.ram = {ram, sizeof ram, NULL}};
    OpticsFrontendStats stats;
    const uint32_t po = (PITCH / 64) << 22 | DST >> 10;
    assert(!pt_radeon_create(&d, &c));
    for (unsigned i = 0; i < sizeof was; i++)
        was[i] = (uint8_t)(i * 7 + 3);
    assert(optics_frontend_gpu_write(d, DST, was, sizeof was));
    wr(0x700, RING);
    wr(0x704, 9);

    const uint32_t fill[] = {0xc0049100, 0x52f036d2, po, 0x00c0ffee, 2u << 16 | 3u, 5u << 16 | 9u};
    send(fill, 6);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == (x >= 3 && x < 9 && y >= 2 && y < 5 ? 0x00c0ffeeu : at(was, x, y)));
    memcpy(was, got, sizeof was);

    const uint32_t line[] = {0xc0079100,    0xd2500612,     po, 0xffffffff, 0x55aa55aa, 0x55aa55aa, 0,
                             1u << 16 | 1u, 11u << 16 | 20u};
    send(line, 9);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++) { /* rows aa 55 aa 55...: row 0 has the odd pixels, row 1 the even ones */
            int on = x >= 1 && x < 20 && y >= 1 && y < 11 && ((x ^ y) & 1);
            assert(at(got, x, y) == (on ? ~at(was, x, y) : at(was, x, y)));
        }
    send(line, 9);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got) && !memcmp(got, was, sizeof was));
    /* which bit is which pixel: rows 01 02 04 ... 80 are a diagonal from the top left (row 0 is the low byte of the
     * first word, bit 0 the left pixel: the Accelerator reverses the bits of QuickDraw's pattern bytes) */
    const uint32_t diagonal[] = {0xc0079100, 0xd2f00612, po, 0x00123456, 0x08040201, 0x80402010, 0, 0, 16u << 16 | 64u};
    send(diagonal, 9);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == ((x & 7) == (y & 7) ? 0x00123456u : at(was, x, y)));
    memcpy(was, got, sizeof was);
    const uint32_t two[] = {0xc0079100,    0x52f03602,     po, 0x00000042, 0x00ffffff, 0x08040201, 0x80402010,
                            8u << 16 | 8u, 16u << 16 | 24u};
    send(two, 9);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == (x < 8 || x >= 24 || y < 8 ? at(was, x, y)
                                     : (x & 7) == (y & 7)      ? 0x00ffffffu
                                                               : 0x42u));
    memcpy(was, got, sizeof was);
    optics_frontend_stats(d, &stats);
    assert(stats.blits == 5 && !stats.packets_refused);

    const uint32_t origin[] = {0xc0079100, 0xd2f00612, po, 0x00654321, 0x08040201, 0x80402010, 0x0103, 0, 16u << 16 | 64u};
    send(origin, 9); /* the diagonal again, from x 3 and y 1 */
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == (((x + 3) & 7) == ((y + 1) & 7) ? 0x00654321u : at(was, x, y)));
    memcpy(was, got, sizeof was);
    const uint32_t source[] = {0xc0049100, 0x52cc36d2, po, 0x00c0ffee, 0, 4u << 16 | 4u};
    const uint32_t colours[] = {0xc0069100, 0x52f036a2, po, 0x00c0ffee, 0x55aa55aa, 0x55aa55aa, 0, 4u << 16 | 4u};
    send(source, 6);
    send(colours, 8);
    optics_frontend_stats(d, &stats);
    assert(stats.blits == 6 && stats.packets_refused == 2);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got) && !memcmp(got, was, sizeof was));
    /* HOSTDATA_BLT (94h) at 16 bits, as UT's uploads through ATI RAVE (u726, GMC 53cc33fa without the clip): two pixels
     * a word in the guest's byte order, the first in the high half; 3x2 at (1, 1), one stream */
    const uint32_t host16[] = {0xc0099400, 0x53cc33f2, po, 0, 0, 1u << 16 | 1u, 2u << 16 | 3u, 3,
                               0x78563412, 0xf0debc9a, 0x33221100};
    static const uint16_t px[6] = {0x1234, 0x5678, 0x9abc, 0xdef0, 0x0011, 0x2233};
    send(host16, 11);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < PITCH / 2; x++) {
            unsigned i = y * PITCH + x * 2, in = x >= 1 && x < 4 && y >= 1 && y < 3;
            assert((got[i] | got[i + 1] << 8) == (in ? px[(y - 1) * 3 + x - 1] : (was[i] | was[i + 1] << 8)));
        }
    /* CNTL_PAINT at 16 bits (u733: GMC 52f033d2, a solid fill in ARGB1555): the low half of the colour */
    const uint32_t fill16[] = {0xc0049100, 0x52f033d2, po, 0x0000294a, 3u << 16 | 10u, 5u << 16 | 12u};
    memcpy(was, got, sizeof was);
    send(fill16, 6);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < PITCH / 2; x++) {
            unsigned i = y * PITCH + x * 2, in = x >= 10 && x < 12 && y >= 3 && y < 5;
            assert((got[i] | got[i + 1] << 8) == (in ? 0x294a : (was[i] | was[i + 1] << 8)));
        }
    optics_frontend_stats(d, &stats);
    assert(stats.blits == 8 && stats.packets_refused == 2);
    /* srcXor through 94h: two colour pixels at (5, 6), a word each, the guest's byte order */
    memcpy(was, got, sizeof was);
    const uint32_t xor94[] = {0xc0089400, 0x536636f2, po, 0, 0, 6u << 16 | 5u, 1u << 16 | 2u, 2, 0x11223344, 0x55667788};
    send(xor94, 10);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == (y == 6 && x == 5   ? (0x44332211u ^ at(was, x, y))
                                     : y == 6 && x == 6 ? (0x88776655u ^ at(was, x, y))
                                                        : at(was, x, y)));
    /* NOT (S XOR D), 99h, through 9Ch: (0, 10) 2x1 to (10, 12); no source pixel equals the key */
    memcpy(was, got, sizeof was);
    const uint32_t xor9c[] = {0xc0089c00, 0x429936f3, po, po, 0x01000004, 0x0badf00d, 0xffffffff,
                              0u << 16 | 10u, 10u << 16 | 12u, 2u << 16 | 1u};
    send(xor9c, 10);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == (y == 12 && (x == 10 || x == 11) ? ~(at(was, x - 10, 10) ^ at(was, x, y))
                                                                       : at(was, x, y)));
    /* notSrcCopy through 9Bh (the reference engine): (20, 1) 3x2 to (40, 8) */
    memcpy(was, got, sizeof was);
    const uint32_t not9b[] = {0xc0059b00, 0x523336f3, po, po, 20u << 16 | 1u, 40u << 16 | 8u, 3u << 16 | 2u};
    send(not9b, 7);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < 64; x++)
            assert(at(got, x, y) == (x >= 40 && x < 43 && y >= 8 && y < 10 ? ~at(was, x - 20, y - 7) : at(was, x, y)));
    optics_frontend_stats(d, &stats);
    assert(stats.blits == 11 && stats.packets_refused == 2);
    /* 9Ch at 16 bits as Combat Mission sends it over its 3D view (GMC 42cc33f3: ROP CCh, key 0 under ffffffff): a row of
     * 8 source pixels at (0, 14), the ones equal to the key skipped, to (30, 15) */
    memcpy(was, got, sizeof was);
    static const uint16_t row16[8] = {0x7fff, 0, 0x1234, 0, 0, 0x0421, 0x8000, 0};
    uint8_t src16[16];
    for (unsigned i = 0; i < 8; i++)
        src16[2 * i] = (uint8_t)row16[i], src16[2 * i + 1] = (uint8_t)(row16[i] >> 8);
    assert(optics_frontend_gpu_write(d, DST + 14 * PITCH, src16, sizeof src16));
    memcpy(was + 14 * PITCH, src16, sizeof src16);
    const uint32_t key16[] = {0xc0089c00, 0x42cc33f3, po, po, 0x01000004, 0, 0xffffffff, 0u << 16 | 14u, 30u << 16 | 15u, 8u << 16 | 1u};
    send(key16, 10);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < PITCH / 2; x++) {
            unsigned i = y * PITCH + x * 2, in = y == 15 && x >= 30 && x < 38 && row16[x - 30];
            assert((got[i] | got[i + 1] << 8) == (in ? row16[x - 30] : (was[i] | was[i + 1] << 8)));
        }
    optics_frontend_stats(d, &stats);
    assert(stats.blits == 12 && stats.packets_refused == 2);
    /* 256 colours (b6-125i), GMC as the Accelerator sends them at 8 bits: a solid fill (52f032d2, the low byte of the
     * colour), the dragged outline through the grey pattern (d2500212: ROP 50h, the foreground alone, BRUSH_Y_X), and an
     * upload of 6x1 (53cc32f2) whose four pixels a word come in the guest's order, the first in the high byte: the menu
     * bar's black corner fading into its grey, ff fb f8 f6 */
    memcpy(was, got, sizeof was);
    const uint32_t fill8[] = {0xc0049100, 0x52f032d2, po, 0xffffffa5, 1u << 16 | 100u, 3u << 16 | 107u};
    send(fill8, 6);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned i = 0; i < sizeof got; i++) {
        unsigned x = i % PITCH, y = i / PITCH;
        assert(got[i] == (x >= 100 && x < 107 && y >= 1 && y < 3 ? 0xa5 : was[i]));
    }
    memcpy(was, got, sizeof was);
    const uint32_t outline8[] = {0xc0079100, 0xd2500212, po, 0xffffffff, 0x55aa55aa, 0x55aa55aa, 0,
                                 4u << 16 | 120u, 6u << 16 | 136u};
    send(outline8, 9);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned i = 0; i < sizeof got; i++) {
        unsigned x = i % PITCH, y = i / PITCH, on = x >= 120 && x < 136 && y >= 4 && y < 6 && ((x ^ y) & 1);
        assert(got[i] == (on ? (uint8_t)~was[i] : was[i]));
    }
    memcpy(was, got, sizeof was);
    const uint32_t host8[] = {0xc0089400, 0x53cc32f2, po, 0, 0, 8u << 16 | 200u, 1u << 16 | 6u, 2, 0xf6f8fbff, 0x00002211};
    static const uint8_t px8[6] = {0xff, 0xfb, 0xf8, 0xf6, 0x11, 0x22};
    send(host8, 10);
    assert(optics_frontend_gpu_read(d, DST, got, sizeof got));
    for (unsigned i = 0; i < sizeof got; i++) {
        unsigned x = i % PITCH, y = i / PITCH;
        assert(got[i] == (y == 8 && x >= 200 && x < 206 ? px8[x - 200] : was[i]));
    }
    optics_frontend_stats(d, &stats);
    assert(stats.blits == 15 && stats.packets_refused == 2);
    pt_radeon_close(d);
    puts("PASS: CNTL_PAINT solid, patterns (grey with ROP 50h and back, rows and bits, with a background, from an "
         "origin), refusals; HOSTDATA_BLT, CNTL_PAINT and TRANS_BITBLT at 16 bits; ROP3s of source and destination in 94h, 9Ch and 9Bh; 256 colours");
    return 0;
}
