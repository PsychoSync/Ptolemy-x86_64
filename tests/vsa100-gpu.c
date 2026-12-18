/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The batch path (vsa100_gpu.c) against the walk on the CPU: two cards get the same random registers, triangles,
 * textures, fills, frame buffer accesses and counter reads; one collects its triangles in batches. Whatever the
 * guest can read must be equal at once, the whole memory whenever the batch is flushed. The textures lie where the
 * guest and the triangles write between and during the batches: texture downloads, frame buffer writes into the
 * texels, the colour buffer over them. The batches are drawn three ways: on the CPU without a backend, by a
 * backend that draws them late, as a GPU does, and by one that fails every other draw; with PT_VSA_GPU=2
 * (tools/build-optics.sh --test, on a Mac)
 * a fourth time by the Metal backend. */
#define _DEFAULT_SOURCE /* glibc: MAP_ANON */
#include "pt_vsa100_gpu.h"
#include "vsa100_pixel.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    AUX_AT = 0x100000,
    SECOND = 0x200000,
    TEXELS = 0x300000, /* the textures: from here to COMPARE and some way beyond, where the memory is zero */
    COMPARE = 0x400000
};
static PtVsa100 card[2]; /* batches, the walk */
static uint8_t *ram[2]; /* whole pages: the Metal backend reads the texels from the memory in place */
static unsigned way_now; /* how the batches are drawn (main) */
static int both(unsigned reg, uint32_t value) {
    int rc[2];
    for (unsigned i = 0; i < 2; i++) {
        uint32_t w = value;
        rc[i] = pt_vsa100_mmio(&card[i], 0, 0x200000 + reg * 4, 4, 1, &w);
    }
    assert(rc[0] == rc[1]);
    return rc[0];
}
static void issue(unsigned reg, uint32_t value, int *ok) {
    ok[0] = ok[1] = both(reg, value) == 1;
}
static void y_origin(uint32_t value) {
    card[0].io[4] = card[1].io[4] = value;
}
#include "vsa100-random.h"
/* A register of one texture unit, of both cards. */
static void tmu(unsigned unit, unsigned reg, uint32_t value) {
    for (unsigned i = 0; i < 2; i++) {
        uint32_t w = value;
        assert(pt_vsa100_mmio(&card[i], 0, 0x200000 + (0x800u << unit) + reg * 4, 4, 1, &w) == 1);
    }
}
static uint32_t texel_address(void) {
    return (TEXELS + rnd() % 0xc0000) & ~15u;
}
/* The registers of a unit: any format, linear or tiled, one or several levels and base addresses; most of the time
 * a state the unit samples with. */
static void texture(unsigned unit) {
    static const unsigned formats[] = {0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    uint32_t mode = (rnd() << 16 ^ rnd()) & ~(15u << 8 | 1u << 31), lod = rnd() << 16 ^ rnd();
    mode |= formats[rnd() % 15] << 8;
    if (pick(15))
        mode = (mode & ~(15u << 8)) | (1 + rnd() % 3) << 8 | 1u << 31; /* compressed */
    if (pick(50))
        mode &= ~1u; /* no perspective: any W will do */
    if (pick(90)) { /* an LOD range that holds; one level half of the time */
        unsigned lo = rnd() % 33, hi = pick(50) ? lo : lo + rnd() % (36 - lo);
        lod = (lod & ~0xfffu) | lo | hi << 6;
    }
    unsigned tiled = pick(40);
    if (tiled || pick(80))
        lod &= ~(1u << 19); /* odd or even levels only: refused with a tiled base */
    if (pick(70))
        lod &= ~(1u << 30); /* the largest level 256 texels, not 2048 */
    tmu(unit, 0xc0, mode);
    tmu(unit, 0xc1, lod);
    tmu(unit, 0xc2, (rnd() << 16 ^ rnd()) & (pick(75) ? ~(1u << 21) : ~0u));
    /* now and then at the end of the memory: a level that does not fit is refused */
    uint32_t at = pick(4) ? (PT_VSA_RAM - 0x40000 + rnd() % 0x40000) & ~15u : texel_address();
    tmu(unit, 0xc3, at | tiled | (tiled ? (1 + rnd() % 16) << 25 : 0));
    for (unsigned j = 1; j < 4; j++)
        tmu(unit, 0xc3 + j, texel_address());
    tmu(unit, 0xc8, rnd() << 16 ^ rnd()); /* trexInit0: bit 26 cuts the weights of the linear filter */
    for (unsigned j = 0; j < 24; j++) /* both NCC tables; the I and Q words with bit 31 are palette entries */
        tmu(unit, 0xc9 + j, rnd() << 16 ^ rnd());
    for (unsigned k = 0; k < 40; k++)
        tmu(unit, 0xc9 + 4 + rnd() % 8, 0x80000000u | rnd() << 16 | rnd());
    uint32_t ex = rnd() << 16 ^ rnd();
    if (((ex >> 14) & 3) == 3 && pick(95))
        ex ^= 1u << 14;
    if (((ex >> 26) & 3) == 3 && pick(95))
        ex ^= 1u << 26;
    tmu(unit, COMBINE, (ex & ~(1u << 29)) | (!unit && pick(50) ? 1u << 29 : 0)); /* bit 29: unit 0 alone */
    tmu(unit, KEY, rnd() << 16 ^ rnd());
    tmu(unit, RANGE, (rnd() << 16 ^ rnd()) & (pick(95) ? ~(1u << 29) : ~0u));
}
/* --- Directed cases: texels and pixels in the same bytes, each built so that a batch drawn too late, or one that
 * took a triangle only the walk draws right, leaves other pixels than the walk. --- */
/* A plain state: a linear 16-bit colour buffer at 0, 256 pixels a row; the texture colour is stored as it is. */
static void plain(void) {
    static const unsigned zero[] = {ALPHA, FOG, STENCIL, ST_OP, COMBINE, SLI, AA, CLIPX1, CLIPY1, ZA};
    y_origin(0);
    both(RENDER, 0);
    both(COLOR_BASE, 0);
    both(COLOR_STRIDE, 512);
    both(AUX_BASE, AUX_AT);
    both(AUX_STRIDE, 512);
    both(CLIPX, 256);
    both(CLIPY, 256);
    both(FBZ, 1 | 512);
    both(PATH, 1u << 27 | 1);
    for (unsigned i = 0; i < sizeof zero / sizeof zero[0]; i++)
        both(zero[i], 0);
}
/* A point-sampled map of one level for a unit; own: the unit passes its texel on, else the colour of the unit before
 * it. Unit 0 alone is sampled unless `two`. */
static void map(unsigned unit, uint32_t mode, uint32_t base, unsigned level, uint32_t lod, int own, int two) {
    tmu(unit, 0xc0, mode | (own ? 1u << 12 | 1u << 18 | 1u << 21 | 1u << 27 : 0));
    tmu(unit, 0xc1, level * 4 | level * 4 << 6 | lod);
    tmu(unit, 0xc2, 0);
    for (unsigned j = 0; j < 4; j++)
        tmu(unit, 0xc3 + j, base);
    tmu(unit, 0xc8, 0);
    tmu(unit, KEY, 0);
    tmu(unit, RANGE, 0);
    tmu(unit, COMBINE, !unit && !two ? 1u << 29 : 0);
}
/* The triangle (x, y), (x + w, y), (x, y + h), every pixel of it at S and T (18 fraction bits) and W; the colour a
 * constant. dw: the step of W along X; real: W and its step as floats. */
static int flat(int x, int y, int w, int h, uint32_t s, uint32_t t, uint32_t w0, uint32_t dw, int real) {
    int c[6] = {x, y, x + w, y, x, y + h};
    for (unsigned i = 0; i < 6; i++)
        both(2 + i, (uint32_t)(c[i] * 16) & 0xffff);
    for (unsigned group = 0; group < 3; group++)
        for (unsigned k = 0; k < 8; k++)
            both(8 + group * 8 + k, group ? 0 : k == 5 ? s : k == 6 ? t : k < 3 ? (40 + rnd() % 200) << 12 : 0);
    both((real ? 0x28 : 8) + 7, w0);
    both((real ? 0x28 : 8) + 8 + 7, dw);
    return both(0x20, 0);
}
/* Where a byte of a level of a unit's map lies, as the registers stand. */
static uint32_t texel_byte(unsigned unit, unsigned level, unsigned xbyte, unsigned row) {
    PtVsaState s = {0};
    pt_vsa100_texture_state(&card[1], &s);
    return pt_vsa_tex_address(&s.tmu[unit], level, xbyte, row);
}
static void write_both(unsigned bar, uint32_t address, uint32_t value);
static void whole(size_t bytes, unsigned n);
/* Every word of a level through the frame buffer (port 0) or, of unit 0's linear map, through its download port. */
static void rewrite(unsigned unit, unsigned level, int port) {
    const PtVsaTmu *u = &card[1].texture.unit[unit];
    unsigned pitch = pt_vsa_tex_extent(u->mode, u->lod, level, 0), rows = pt_vsa_tex_extent(u->mode, u->lod, level, 1);
    for (unsigned row = 0; row < rows; row++)
        for (unsigned x = 0; x < pitch; x += 4) {
            uint32_t at = texel_byte(unit, level, x, row);
            if (port)
                write_both(0, 0x600000 + (at - (u->base[0] & 0x1fffff0)), rnd() << 16 ^ rnd());
            else
                write_both(1, at, rnd() << 16 ^ rnd());
        }
}
/* AA with two passes a chip (b6-0107). batched: there is a backend for the second pass (pt_vsa100_gpu_second). */
static void passes(int batched) {
    enum {
        ONE = 1 << 30,
        RGB565 = 10 << 8,
        INSIDE = 150 * 512,
        TWICE = 1 << 28,
        SECOND_ONLY = 1 << 28 | 1 << 30
    };
    PtVsaGpuStats before, after;
    /* Triangles and a fill, each twice - the second time into the secondary buffers, with their dither matrix -, the
     * second pass alone (bit 30), and with SLI's bands; 16 and 32 bits, linear and tiled. */
    for (unsigned k = 0; k < 12; k++) {
        unsigned only = k % 3 == 1, banded = k % 3 == 2, wide = k / 3 & 1, tiled = k / 6 & 1, n = only ? 1 : 2;
        plain();
        both(RENDER, (wide ? 2 : 0) | 1u << 25);
        both(FOG, 1u << 12 | 2u << 16);
        both(COLOR1, 0xff00ff);
        both(COLOR_STRIDE, tiled ? 0x8000 | (wide ? 8 : 4) : wide ? 1024 : 512);
        both(AUX_STRIDE, tiled ? 0x8000 | (wide ? 8 : 4) : wide ? 1024 : 512);
        both(COLOR_BASE, 0x80000000u | SECOND);
        both(AUX_BASE, 0x80000000u | (SECOND + AUX_AT));
        both(PATH, 0); /* the iterated colour */
        both(FBZ, 1 | 16 | 7 << 5 | 512 | 1024 | 256);
        both(AA, (only ? SECOND_ONLY : TWICE) | 5 << 21 | 3 << 14 | 2 << 7 | 6);
        if (banded)
            both(SLI, 1u << 26 | 1u << 24 | 3u << 16 | 4);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        assert(flat(10, 10, 150, 90, 0, 0, ONE, 0, 0) == 1 && both(FILL, 0) == 1);
        assert(flat(30, 21, 90, 150, 0, 0, ONE, 0, 0) == 1);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &after);
        if (batched) /* a batch a pass (the fill's two passes are drawn whatever bit 30 says) */
            assert(after.cpu[PT_VSA_CPU_AA] == before.cpu[PT_VSA_CPU_AA] &&
                   after.triangles == before.triangles + 2 * n + 2 && after.batches == before.batches + 2);
        else
            assert(after.cpu[PT_VSA_CPU_AA] == before.cpu[PT_VSA_CPU_AA] + 2 * n + 2 &&
                   after.triangles == before.triangles);
        whole(COMPARE, 900070 + k);
    }
    /* The passes in each other's bytes: a triangle without AA is the first pass's, one with bit 30 the second's.
     * 0: the secondary buffers are the primary ones - three triangles over each other, the middle one the other
     * pass's. 1 to 3: a pass (1: the first, 2 and 3: the second) draws two triangles 200 rows apart, the other pass
     * one in rows between them, which the copy of the two takes from the memory (3: the first of the two is drawn
     * before the others come, a swap); the batches are drawn (a swap), then synced. */
    for (unsigned k = 0; k < 4; k++) {
        uint32_t primary = k >= 2 ? 100 * 512 : 0, secondary = k == 1 ? 100 * 512 : 0;
        plain();
        both(PATH, 0); /* the iterated colour */
        both(FBZ, 1 | 16 | 7 << 5 | 512 | 1024);
        both(COLOR_BASE, primary);
        both(AUX_BASE, AUX_AT + primary);
        both(COLOR_BASE, 0x80000000u | secondary);
        both(AUX_BASE, 0x80000000u | (AUX_AT + secondary));
        pt_vsa100_gpu_stats(&card[0], &before);
        for (int turn = 0; turn < 3; turn++) {
            both(AA, (turn == 1) != (k >= 2) ? SECOND_ONLY : 0);
            assert(flat(10 + 20 * turn, k && turn != 1 ? 5 + 100 * turn : 5, 100, 20, 0, 0, ONE, 0, 0) == 1);
            if (k == 3 && !turn)
                pt_vsa100_gpu_flush_for(&card[0], PT_VSA_FLUSH_SWAP);
        }
        pt_vsa100_gpu_flush_for(&card[0], PT_VSA_FLUSH_SWAP);
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(!batched || after.triangles == before.triangles + 3);
        whole(COMPARE, 900090 + k);
    }
    /* Texels in the other pass's pixels: a map in rows 150 and on of the primary colour buffer. 0: the first pass
     * draws over them, then the second pass reads them; 1: the second pass reads them, then the first draws over;
     * 2: as 1, the second pass's batch submitted before (a swap). */
    for (unsigned k = 0; k < 3; k++) {
        plain();
        both(COLOR_BASE, 0x80000000u | SECOND);
        both(AUX_BASE, 0x80000000u | (SECOND + AUX_AT));
        map(0, RGB565, INSIDE, 0, 0, 1, 0);
        for (unsigned turn = 0; turn < 2; turn++)
            if (turn == (k != 0)) {
                both(AA, 0);
                both(PATH, 0);
                assert(flat(0, 145, 255, 20, 0, 0, ONE, 0, 0) == 1);
            } else {
                both(AA, SECOND_ONLY);
                both(PATH, 1u << 27 | 1);
                assert(flat(10, 10, 30, 30, 3 << 18, 2 << 18, ONE, 0, 0) == 1);
                if (k == 2)
                    pt_vsa100_gpu_flush_for(&card[0], PT_VSA_FLUSH_SWAP);
            }
        pt_vsa100_gpu_flush_for(&card[0], PT_VSA_FLUSH_SWAP);
        whole(COMPARE, 900095 + k);
    }
}
/* 2D operations and the batches (b6-0109). */
static void two(unsigned reg, uint32_t value) { /* a 2D register of both cards */
    write_both(0, 0x100000 + reg * 4, value);
}
static void operations(void) {
    enum {
        CL0 = 2,
        DB = 4,
        DF,
        DK0 = 8,
        DK1,
        ROPS = 12,
        EXTRA = 14,
        CL1 = 19,
        SF = 21,
        SXY = 23,
        FG = 25,
        DS,
        DXY,
        CMD,
        ONE = 1 << 30
    };
    PtVsaGpuStats before, after;
    /* A fill that only stores a word - 40 rows of the memory (20 of a chip of two), columns 20..119, lines 23 and on
     * of the screen - in the colour buffer, then in the aux buffer, between two triangles over its pixels: a record of their batch, no 2D flush, and the memory as the
     * 2D code and the walk leave it. One chip and each chip of two (bands of 4 lines), the origin at the top and at
     * the bottom, 16 and 32 bits, linear and tiled; the batch drawn before the fill (its copies resident) in some,
     * the fill started through the launch area in some, dstXY moved on after it in some. */
    for (unsigned k = 0; k < 96; k++) {
        unsigned sli = k % 3, bottom = k / 3 & 1, wide = k / 6 & 1, tiled = k / 12 & 1, aux = k / 24 & 1,
                 spoil = k / 48;
        unsigned stride = tiled ? (wide ? 8 : 4) : wide ? 1024 : 512, drawn = k % 4 == 1, launch = k % 5 == 0;
        uint32_t size = 100 | (sli ? 20 : 40) << 16, at = 20 | (bottom ? (sli ? 96 : 193) : (sli ? 12 : 23)) << 16;
        plain();
        both(PATH, 0);
        both(RENDER, wide ? 2 : k & 1); /* 32 bits; 565 and 1555 */
        both(COLOR_STRIDE, tiled ? 0x8000 | stride : stride);
        both(AUX_STRIDE, tiled ? 0x8000 | stride : stride);
        unsigned how = spoil ? 1 + k % 10 : 0;
        if (how == 3 && wide)
            how = 1; /* the 1555 mask is of 16-bit pixels */
        /* the buffers of a chip of two at the end of the memory: the 128 rows of its 128 lines, no more */
        uint32_t rows128 = tiled ? 4 * stride * 4096 : 128 * stride, base = aux ? AUX_AT : 0;
        if (sli && how != 9) {
            both(COLOR_BASE, PT_VSA_RAM - 2 * rows128);
            both(AUX_BASE, PT_VSA_RAM - rows128);
            base = PT_VSA_RAM - (aux ? 1 : 2) * rows128;
        }
        both(FBZ, 1 | 16 | 7 << 5 | 512 | 1024 | (bottom ? 1u << 17 : 0));
        y_origin(255u << 18);
        if (sli)
            both(SLI, 1u << 26 | 1u << 24 | 3u << 16 | (sli == 2 ? 4 << 8 : 0) | 4);
        unsigned clip = k % 8 < 3 ? CL0 : CL1, cut = k % 8 == 1 || k % 8 == 4; /* a clip rectangle inside the fill */
        two(clip, cut ? at + (9 | 2 << 16) : 0);
        two(clip + 1, cut ? at + (size & 0xffff) + (((size >> 16) - 3) << 16) - 11 : 4095 | 4095 << 16);
        two(clip == CL0 ? CL1 : CL0, 0);
        two((clip == CL0 ? CL1 : CL0) + 1, 0);
        two(EXTRA, 0);
        two(DB, base | (tiled ? 1u << 31 : 0));
        two(DF, (wide ? 5 : 3) << 16 | stride);
        two(FG, 0x9a3c5e71);
        two(DS, size);
        two(DXY, launch ? 0 : at);
        /* spoil: the same fill with what the batches do not take - a ROP with the destination in it, a key, the 1555
         * mask, a wait, a base between two words, another stride, columns beyond the buffer's, pixels of another
         * size, rows of the memory that are no line's (bands of 4 lines, each in its own rows: the fill of rows 8 to
         * 19), a pattern whose zeros leave the pixel as it is. The 2D code fills,
         * the batch drawn first where it holds bytes of the fill's rows. */
        static const uint32_t rop[] = {0xcc, 0x66, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc},
                              extra[] = {0, 0, 2, 1u << 28, 4, 0, 0, 0, 0, 0, 0};
        two(EXTRA, extra[how]);
        two(DK0, 0);
        two(DK1, 0xffffffff);
        two(ROPS, 0x55);
        if (how == 5)
            two(DB, base | (tiled ? 1u << 31 : 0) | 4);
        if (how == 6)
            two(DF, (wide ? 5 : 3) << 16 | (tiled ? stride + 1 : stride * 2));
        if (how == 7 && !cut)
            two(DS, size + 200);
        if (how == 8)
            two(DF, (wide ? 3 : 5) << 16 | stride);
        if (how == 9) {
            both(SLI, 1u << 26 | 3u << 16 | 4);
            cut = 0, at = 20 | 8 << 16;
            two(clip, 0);
            two(clip + 1, 4095 | 4095 << 16);
            two(DS, 100 | 12 << 16);
            two(DXY, launch ? 0 : at);
        }
        two(64, 0x55aa33cc); /* the pattern */
        two(65, 0x0ff055aa);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        assert(flat(10, 10, 150, 90, 0, 0, ONE, 0, 0) == 1);
        if (drawn)
            pt_vsa100_gpu_flush_for(&card[0], PT_VSA_FLUSH_SWAP);
        two(CMD, 5 | (launch ? 0 : 256) | rop[how] << 24 | (k % 7 ? 0 : 3u << 10) | (clip == CL1 ? 1u << 23 : 0) |
                         (how == 10 ? 1u << 13 | 1u << 16 : 0));
        if (launch)
            two(32, at);
        assert(card[0].r2[DXY] == card[1].r2[DXY] && (card[0].r2[DXY] != at) == !(k % 7));
        assert(flat(30, 21, 90, 150, 0, 0, ONE, 0, 0) == 1);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.triangles == before.triangles + 2 + (!how || (how == 7 && cut)));
        assert(how >= 6 || (after.batches == before.batches + 1 + (drawn || how) &&
                            after.flushes[PT_VSA_FLUSH_2D] == before.flushes[PT_VSA_FLUSH_2D] + (how && !drawn)));
        whole(PT_VSA_RAM, 900200 + k);
    }
    /* An operation whose pixels are other bytes than the batch holds leaves the batch open: a fill far from the
     * buffers; a host blit there. A host blit into the colour buffer has the batch drawn: one in the triangle's
     * rows, and one that starts under them and goes up (the command's bit 15). So has a copy from the colour buffer
     * to the place far from it. */
    for (unsigned k = 0; k < 5; k++) {
        plain();
        both(PATH, 0);
        two(EXTRA, 0);
        two(CL0, 0);
        two(CL0 + 1, 4095 | 4095 << 16);
        two(DB, k == 2 || k == 3 ? 0 : SECOND);
        two(13, 0); /* srcBaseAddr */
        two(DF, 3 << 16 | 512);
        two(SF, 3 << 16 | (k == 4 ? 512 : 8));
        two(SXY, k == 4 ? 12 | 12 << 16 : 0);
        two(FG, 0x1234);
        two(DS, 4 | 2 << 16);
        two(DXY, 12 | (k == 3 ? 60 : 11) << 16);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        assert(flat(10, 10, 50, 50, 0, 0, ONE, 0, 0) == 1);
        two(CMD, (k == 4 ? 1 | 256 : k ? 3 : 5 | 256) | 0xccu << 24 | (k == 3 ? 1u << 15 : 0));
        for (unsigned word = 0; k && k < 4 && word < 4; word++)
            two(32, 0x1e2d3c4b * (word + 1));
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.batches == before.batches + (k >= 2) &&
               after.flushes[PT_VSA_FLUSH_2D] == before.flushes[PT_VSA_FLUSH_2D] + (k >= 2));
        whole(COMPARE, 900300 + k);
    }
    two(DS, 0);
}
/* A retrace has what the screen shows in the memory (pt_vsa100_clock): the batch that draws into it is drawn. The
 * surface - the overlay, then the desktop - has 202 lines here; the batch draws into the buffer after its first 100
 * rows. A chip of two that shows every other band of 4 lines, the second band its first (cfgVideoCtrl0 bit 0,
 * cfgVideoCtrl1), holds 100 rows of it: the batch goes on. A chip alone shows 202 rows: the batch is drawn. So is
 * the batch of the chip of two that draws into the buffer after 50 rows. */
static void shown_rows(void) {
    PtVsaGpuStats before, after;
    uint64_t at[2] = {0, 0};
    plain();
    both(PATH, 0);
    both(SLI, 1u << 26 | 1u << 24 | 3u << 16 | 4 << 8 | 4);
    for (unsigned i = 0; i < 2; i++) {
        pt_vsa100_boot_display(&card[i]);
        pt_vsa100_clock(&card[i], 0);
    }
    for (unsigned k = 0; k < 6; k++) { /* bit 0: the chip alone; bit 1: the desktop; 4, 5: after 50 rows */
        uint64_t was = card[0].retraces;
        unsigned drawn = k & 1 || k >= 4;
        both(COLOR_BASE, (k >= 4 ? 50 : 100) * 512);
        assert(flat(10, 0, 100, 80, 0, 0, 1 << 30, 0, 0) == 1); /* from the buffer's first row on */
        pt_vsa100_gpu_stats(&card[0], &before);
        for (unsigned i = 0; i < 2; i++) {
            PtVsa100 *v = &card[i];
            v->io[0x5c / 4] = k & 2 || k == 5 ? 0x81 : 0x101;
            v->io[0x98 / 4] = 256 | 202 << 12;
            v->io[0xa0 / 4] = 255 | 201 << 12;
            v->io[0xe8 / 4] = 512 << 16 | 512;
            v->io[0xe4 / 4] = v->io[0xfc / 4] = 0;
            v->pci[0x80 / 4] = (v->pci[0x80 / 4] & ~1u) | (!(k & 1) || k >= 4);
            v->pci[0x84 / 4] = 4 << 8 | 4;
            while (v->retraces == was) /* to the next retrace, a millisecond at a time */
                pt_vsa100_clock(v, at[i] += 1000000);
        }
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(card[0].retraces == was + 1 && after.batches == before.batches + drawn &&
               after.flushes[PT_VSA_FLUSH_TOUCH] == before.flushes[PT_VSA_FLUSH_TOUCH] + drawn);
    }
    whole(COMPARE, 900100);
}
static void directed(void) {
    enum {
        ONE = 1 << 30, /* W = 1 in the gradient registers */
        MAP = TEXELS + 0x10000,
        INSIDE = 150 * 512, /* a map in row 150 of the colour buffer */
        RGB565 = 10 << 8,
        ARGB4444 = 12 << 8,
        P8 = 5 << 8
    };
    /* 0. SLI (b6-0105): a chip draws its own lines only, into rows of its memory that lie one under the other. The
     * triangles and the fill go into one batch - bands of 1, 2 and 4 lines (UT in Mac OS 9: 4), the first band or the
     * second, the origin at the top or at the bottom, 16 and 32 bits, linear and tiled - and the memory is the
     * walk's. A mapping that puts two lines into one row stays the walk's. */
    for (unsigned k = 0; k < 48; k++) {
        unsigned band = 1u << k % 3, second = k / 3 & 1, bottom = k / 6 & 1, wide = k / 12 & 1, tiled = k / 24 & 1;
        PtVsaGpuStats before, after;
        plain();
        both(RENDER, wide ? 2 : 0);
        both(COLOR_STRIDE, tiled ? 0x8000 | (wide ? 8 : 4) : wide ? 1024 : 512);
        both(AUX_STRIDE, tiled ? 0x8000 | (wide ? 8 : 4) : wide ? 1024 : 512);
        both(PATH, 0); /* the iterated colour */
        both(FBZ, 1 | 16 | 7 << 5 | 512 | 1024 | 256 | (bottom ? 1u << 17 : 0));
        y_origin(255u << 18);
        both(SLI, 1u << 26 | 1u << 24 | (band - 1) << 16 | (second ? band : 0) << 8 | band);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        uint32_t out = card[1].r3[PIX_OUT];
        assert(flat(10, 10, 150, 90, 0, 0, ONE, 0, 0) == 1);
        both(CLIPX, 40 << 16 | 104); /* a fill of a part, over the triangle's edge */
        both(CLIPY, 30 << 16 | 70);
        assert(both(FILL, 0) == 1);
        both(CLIPX, 256);
        both(CLIPY, 256);
        assert(flat(30, 21, 90, 150, 0, 0, ONE, 0, 0) == 1 && flat(3, 100, 5, 2, 0, 0, ONE, 0, 0) == 1);
        pt_vsa100_gpu_flush_for(&card[0], PT_VSA_FLUSH_SWAP); /* the pixels stay in the copies ... */
        assert(flat(60, 5, 150, 200, 0, 0, ONE, 0, 0) == 1); /* ... and the next batch draws over them */
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.triangles == before.triangles + 5 && after.batches == before.batches + 2);
        assert(after.cpu[PT_VSA_CPU_SLI] == before.cpu[PT_VSA_CPU_SLI]);
        assert(card[1].r3[PIX_OUT] - out > 6000); /* the triangles' pixels too: the fill's are 2560 a band */
        whole(COMPARE, 900000 + k);
    }
    /* the mapping changes between two triangles: each in a batch of its own, by the mapping it was issued in */
    for (unsigned k = 0; k < 3; k++) {
        PtVsaGpuStats before, after;
        plain();
        both(PATH, 0); /* the iterated colour */
        y_origin(255u << 18);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        if (k)
            both(SLI, 1u << 26 | 1u << 24 | 3u << 16 | 4);
        assert(flat(10, 10, 150, 90, 0, 0, ONE, 0, 0) == 1);
        if (k == 2)
            both(FBZ, 1 | 512 | 1u << 17); /* the same bands from the bottom: other rows of the copies */
        else
            both(SLI, k ? 0 : 1u << 26 | 1u << 24 | 3u << 16 | 4u << 8 | 4);
        assert(flat(30, 21, 90, 150, 0, 0, ONE, 0, 0) == 1);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.triangles == before.triangles + 2 && after.batches == before.batches + 2);
        whole(COMPARE, 900050 + k);
    }
    /* the rows inside the memory are counted in the chip's rows: 40 rows of memory hold lines 0-79 of a chip that
     * draws bands of 4, and a triangle down to line 79 is a batch's; one line more is outside, the walk's to refuse */
    for (unsigned k = 0; k < 2; k++) {
        PtVsaGpuStats before, after;
        plain();
        both(PATH, 0); /* the iterated colour */
        both(COLOR_BASE, PT_VSA_RAM - 40 * 512);
        both(SLI, 1u << 26 | 1u << 24 | 3u << 16 | 4);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        int rc = flat(10, 10, 100, k ? 71 : 70, 0, 0, ONE, 0, 0);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(rc == (k ? PT_VSA_REJECT : 1) && after.triangles == before.triangles + !k &&
               after.cpu[PT_VSA_CPU_RANGE] == before.cpu[PT_VSA_CPU_RANGE] + k);
        whole(PT_VSA_RAM, 900060 + k);
    }
    passes(1);
    operations();
    /* Mappings that are the walk's: bit 0 kept and bit 1 dropped - lines 0 and 2 in row 0; then bands of 4 lines with
     * the origin at the bottom, in line 255 (the bands whole: batches) and in line 253 (rows 2 to 5 a band, turned
     * over in the memory: the walk's). */
    for (unsigned k = 0; k < 3; k++) {
        PtVsaGpuStats before, after;
        plain();
        both(PATH, 0);
        both(SLI, k ? 1u << 26 | 1u << 24 | 3u << 16 | 4 : 1u << 26 | 1u << 24 | 1u << 16 | 1);
        both(FBZ, 1 | 512 | (k ? 1u << 17 : 0));
        y_origin((k == 2 ? 253u : 255u) << 18);
        pt_vsa100_gpu_stats(&card[0], &before);
        assert(flat(10, 10, 50, 50, 0, 0, ONE, 0, 0) == 1);
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.cpu[PT_VSA_CPU_SLI] == before.cpu[PT_VSA_CPU_SLI] + (k != 1) &&
               after.triangles == before.triangles + (k == 1));
        whole(COMPARE, 900048 + k);
    }
    /* 1. The guest writes the texels a batch has still to read: through the frame buffer, through the download
     * port; of unit 0, of unit 1; a tiled map's last tile; the level the level of detail chooses out of several. */
    for (unsigned k = 0; k < 6; k++) {
        unsigned unit = k == 2, level = k == 3 ? 0 : 5, read = level;
        plain();
        map(0, RGB565, MAP | (k == 3 ? 1 | 4u << 25 : 0), level, 0, !unit, unit);
        map(1, RGB565, MAP + 0x40000, level, 0, 1, 0);
        if (k == 4) { /* levels 1 to 3: four texels a pixel choose level 2 */
            tmu(0, 0xc1, 4 | 12 << 6);
            read = 2;
        }
        if (k == 5) { /* only the odd levels are in the memory: level 4 is read from level 5 */
            tmu(0, 0xc1, 16 | 16 << 6 | 3u << 18);
            read = 5;
        }
        assert(flat(10, 10, 50, 50, 3 << (18 + read), 2 << (18 + read), ONE, 0, 0) == 1);
        if (k == 4) { /* the same triangle with S stepping four texels a pixel */
            both(8 + 8 + 5, 4 << 18);
            assert(both(0x20, 0) == 1);
        }
        if (k == 3) { /* the last tile of the map: texel (250, 250) */
            assert(flat(70, 10, 50, 50, 250 << 18, 250 << 18, ONE, 0, 0) == 1);
            write_both(1, texel_byte(0, 0, 250 * 2 & ~3u, 250), rnd() << 16 ^ rnd());
        } else
            rewrite(unit, read, k == 1);
        whole(COMPARE, 900000 + k);
    }
    /* 2. Texels inside the colour buffer: a map whose first rows are rows 150 and on of the buffer. A triangle
     * that draws over texels a triangle before it read; a triangle whose texels the triangle before it drew over;
     * then a map at pixel (16, 10) and a triangle whose first pixel is its own texel (ARGB4444 read, 565 written:
     * every pixel after the first reads what the first wrote). */
    for (unsigned k = 0; k < 3; k++) {
        plain();
        map(0, k == 2 ? ARGB4444 : RGB565, k == 2 ? 10 * 512 + 32 : INSIDE, 0, 0, 1, 0);
        for (unsigned turn = 0; turn < 2; turn++)
            if (k == 2) {
                assert(flat(16, 10, 44, 40, 0, 0, ONE, 0, 0) == 1);
                break;
            } else if (turn == k) /* the textured one, well above row 150: texel (3, 2), in row 152 */
                assert(flat(10, 10, 30, 30, 3 << 18, 2 << 18, ONE, 0, 0) == 1);
            else { /* rows 145 to 164, over the map's first rows */
                both(PATH, 0);
                assert(flat(0, 145, 255, 20, 0, 0, ONE, 0, 0) == 1);
                both(PATH, 1u << 27 | 1);
            }
        whole(COMPARE, 900010 + k);
    }
    /* 3. Palettes and NCC tables, in every format that reads one. More of them in one batch than a batch holds,
     * differing in one late entry (palette entry 200; the Y entries 12 to 15); then both units with a palette each,
     * unit 0 passing unit 1's colour on. */
    static const unsigned tabled[] = {5, 6, 14, 1, 9};
    for (unsigned f = 0; f < 5; f++) {
        plain();
        map(0, tabled[f] << 8, MAP, 5, 0, 1, 0);
        rewrite(0, 5, 0);
        write_both(1, texel_byte(0, 5, 0, 0), 0xc8c8c8c8); /* texel (0, 0): entry 200; Y 12 */
        PtVsaGpuStats before, after;
        pt_vsa100_gpu_flush(&card[0]);
        pt_vsa100_gpu_stats(&card[0], &before);
        for (unsigned k = 0; k < PT_VSA_BATCH_TABLES + 4; k++) {
            tmu(0, 0xc9 + (f < 3 ? 4 : 3), (f < 3 ? 0x80000000u | 100u << 24 : 0) | (rnd() & 0xffffff));
            assert(flat(10 + (int)k * 8, 10, 8, 8, 0, 0, ONE, 0, 0) == 1);
        }
        /* the batch that held no more tables was drawn as a full one: no sync, nothing waited for (b6-0111) */
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.batches == before.batches + 1 &&
               after.flushes[PT_VSA_FLUSH_FULL] == before.flushes[PT_VSA_FLUSH_FULL] + 1 &&
               after.flushes[PT_VSA_FLUSH_CHANGE] == before.flushes[PT_VSA_FLUSH_CHANGE]);
        whole(COMPARE, 900020 + f);
    }
    plain();
    map(0, P8, MAP, 5, 0, 0, 1);
    map(1, P8, MAP, 5, 0, 1, 0);
    tmu(0, 0xc9 + 4, 0x80000000u | 100u << 24 | 0x112233);
    tmu(1, 0xc9 + 4, 0x80000000u | 100u << 24 | 0xddeeff);
    assert(flat(10, 10, 50, 50, 0, 0, ONE, 0, 0) == 1);
    whole(COMPARE, 900029);
    /* 4. Perspective and a W of 0, which the units refuse: at a pixel inside the triangle (W steps through 0 eight
     * pixels in), and where the plane wraps to it (2^30 and as much a pixel: 2^32 = 0 three pixels in). */
    for (unsigned k = 0; k < 2; k++) {
        plain();
        map(0, RGB565 | 1, MAP, 5, 0, 1, 0);
        int rc = k ? flat(10, 10, 50, 50, 0, 0, 0x4e800000, 0x4e800000, 1)
                   : flat(10, 10, 50, 50, 0, 0, (uint32_t)-(8 << 22), 1 << 22, 0);
        assert(rc == PT_VSA_REJECT);
        whole(COMPARE, 900030 + k);
    }
    /* 2. A fill joins the batch of the triangle before it, with the texture units on; so does the depth cleared as
     * a colour - the colour buffer set to the aux buffer for the fill, as Glide does - before and after triangles. */
    PtVsaGpuStats before, after;
    plain();
    map(0, RGB565, MAP, 5, 0, 1, 0);
    both(FBZ, 1 | 512 | 1024 | 256);
    pt_vsa100_gpu_flush(&card[0]);
    pt_vsa100_gpu_stats(&card[0], &before);
    assert(flat(10, 10, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1 && both(FILL, 0) == 1);
    assert(flat(30, 30, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1);
    pt_vsa100_gpu_flush(&card[0]);
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches + 1 && after.triangles == before.triangles + 3 &&
           after.cpu[PT_VSA_CPU_TEXTURE] == before.cpu[PT_VSA_CPU_TEXTURE]);
    whole(COMPARE, 900040);
    for (unsigned k = 0; k < 2; k++) { /* the batch begins with the fill; with a triangle */
        both(COLOR1, 0x00123456 * (k + 1));
        if (k)
            assert(flat(10, 10, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1);
        both(COLOR_BASE, AUX_AT);
        assert(both(FILL, k) == 1);
        both(COLOR_BASE, 0x40000); /* the first time: not the colour buffer of the batch before */
        assert(flat(30, 30, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1);
        pt_vsa100_gpu_flush(&card[0]);
        before = after;
        pt_vsa100_gpu_stats(&card[0], &after);
        assert(after.batches == before.batches + 1 && after.triangles == before.triangles + 2 + k);
        whole(COMPARE, 900041 + k);
    }
    /* 3. A texture download ends the batch only in texels it samples (any download did: ~18 batches a frame in
     * Unreal, b6-027a): one through unit 0's port 512 KiB past its map leaves the batch open, its own level does not. */
    plain();
    map(0, RGB565, TEXELS + 0x10000, 5, 0, 1, 0);
    pt_vsa100_gpu_flush(&card[0]);
    pt_vsa100_gpu_stats(&card[0], &before);
    assert(flat(10, 10, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1);
    write_both(0, 0x600000 + 0x80000, 0x12345678);
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches);
    rewrite(0, 5, 1);
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches + 1 &&
           after.flushes[PT_VSA_FLUSH_TEXTURE] == before.flushes[PT_VSA_FLUSH_TEXTURE] + 1);
    whole(COMPARE, 900045);
    /* 4. A 2D register write that starts nothing leaves the batch open (any 2D write drew it: Unreal's flyby spent 60 %
     * of the vCPU waiting for those draws, b6-027b); a command that runs an operation draws it first. */
    pt_vsa100_gpu_stats(&card[0], &before);
    assert(flat(10, 10, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1);
    for (unsigned i = 0; i < 2; i++) {
        uint32_t w = 0x12345678; /* colorFore */
        assert(pt_vsa100_mmio(&card[i], 0, 0x100000 + 25 * 4, 4, 1, &w) == 1);
    }
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches);
    for (unsigned i = 0; i < 2; i++) {
        uint32_t w = 5 | 256 | 0xccu << 24; /* command: a rectangle fill, now (of no size: nothing drawn) */
        pt_vsa100_mmio(&card[i], 0, 0x100000 + 28 * 4, 4, 1, &w);
    }
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches + 1 && after.flushes[PT_VSA_FLUSH_2D] == before.flushes[PT_VSA_FLUSH_2D] + 1);
    whole(COMPARE, 900046);
    /* 5. nopCMD without its counter clear leaves the batch open, with it draws it (any nopCMD did: b6-029d) */
    pt_vsa100_gpu_stats(&card[0], &before);
    assert(flat(10, 10, 50, 50, 3 << 23, 2 << 23, ONE, 0, 0) == 1);
    both(NOP, 2);
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches);
    both(NOP, 1);
    pt_vsa100_gpu_stats(&card[0], &after);
    assert(after.batches == before.batches + 1 && after.flushes[PT_VSA_FLUSH_NOP] == before.flushes[PT_VSA_FLUSH_NOP] + 1);
    whole(COMPARE, 900047);
}
/* A read the guest can make: the same value from both cards. */
static void read_both(unsigned bar, uint32_t address) {
    uint32_t w[2] = {0, 0};
    int rc[2];
    for (unsigned i = 0; i < 2; i++)
        rc[i] = pt_vsa100_mmio(&card[i], bar, address, 4, 0, &w[i]);
    assert(bar == 0 || rc[0] == 1);
    if (rc[0] != rc[1] || w[0] != w[1]) {
        fprintf(stderr, "read of BAR%u %08x: %08x (%d), the walk %08x (%d)\n", bar, address, w[0], rc[0], w[1], rc[1]);
        abort();
    }
}
static void write_both(unsigned bar, uint32_t address, uint32_t value) {
    int rc[2];
    for (unsigned i = 0; i < 2; i++) {
        uint32_t w = value;
        rc[i] = pt_vsa100_mmio(&card[i], bar, address, 4, 1, &w);
    }
    assert(rc[0] == rc[1]);
}
/* The word of the colour or the aux buffer that holds a pixel near the last triangle. */
static uint32_t near(void) {
    PtVsaState s;
    pt_vsa_state(&card[1], &s);
    unsigned aux = rnd() & 1, at = 0;
    int x = last_x + (int)(rnd() % 25) - 12, y = last_y + (int)(rnd() % 25) - 12;
    if (!pt_vsa_addr(card[1].r3[aux ? AUX_BASE : COLOR_BASE], card[1].r3[aux ? AUX_STRIDE : COLOR_STRIDE],
                     pt_vsa_bytes(s.render), 0, x, pt_vsa_row(&s, y, s.fbz & (1u << 17)), &at))
        return 0;
    return at & ~3u;
}
static void whole(size_t bytes, unsigned n) {
    static const unsigned regs[] = {PIX_IN, CHROMA_FAIL, DEPTH_FAIL, ALPHA_FAIL, PIX_OUT, ST_FAIL, TRI_COUNT, STIPPLE};
    pt_vsa100_gpu_flush(&card[0]);
    for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; i++)
        if (card[0].r3[regs[i]] != card[1].r3[regs[i]]) {
            fprintf(stderr, "case %u: register %x: %08x, the walk %08x\n", n, regs[i] * 4, card[0].r3[regs[i]],
                    card[1].r3[regs[i]]);
            abort();
        }
    if (memcmp(ram[0], ram[1], bytes))
        for (unsigned i = 0; i < bytes; i++)
            if (ram[0][i] != ram[1][i]) {
                fprintf(stderr, "case %u: memory %06x: %02x, the walk %02x\n", n, i, ram[0][i], ram[1][i]);
                abort();
            }
}
/* A backend with its own memory that draws with the pipeline on the CPU; `fails` makes every other draw fail. */
/* ctx: 0, or 1 for the backend of AA's second pass (pt_vsa100_gpu_second) - each has its memory and its batches. */
static void *held[2][2];
static size_t held_bytes[2];
static unsigned draws, fails;
static int surfaces(void *ctx, unsigned width, unsigned rows, unsigned bytes, void **color, void **aux) {
    size_t need = (size_t)width * rows * bytes;
    void **mine = held[(uintptr_t)ctx];
    if (need > held_bytes[(uintptr_t)ctx]) {
        free(mine[0]);
        free(mine[1]);
        mine[0] = malloc(need);
        mine[1] = malloc(need);
        held_bytes[(uintptr_t)ctx] = need;
    }
    *color = mine[0];
    *aux = mine[1];
    return mine[0] && mine[1];
}
/* The batch as a GPU draws it: each triangle over the pixels a rasteriser finds in pt_vsa_tri_corner's triangle - one
 * that is a sixteenth of a pixel short at every edge, the worst a GPU's own arithmetic may be - not over its box. */
static uint64_t box_pixels, corner_pixels;
static void corners_run(PtVsaBatch *b) {
    for (unsigned i = 0; i < b->tris; i++) {
        const PtVsaTri *t = &b->tri[i];
        const PtVsaState *s = &b->state[t->state];
        PtVsaBox box = pt_vsa_tri_rows(t, s);
        PtVsaPoint c[3];
        double lo[2] = {1e9, 1e9}, hi[2] = {-1e9, -1e9}, turn;
        for (unsigned k = 0; k < 3; k++) {
            c[k] = pt_vsa_tri_corner(t, s, k);
            lo[0] = fmin(lo[0], c[k].x), hi[0] = fmax(hi[0], c[k].x);
            lo[1] = fmin(lo[1], c[k].y), hi[1] = fmax(hi[1], c[k].y);
        }
        turn = ((double)c[1].x - c[0].x) * ((double)c[2].y - c[0].y) -
               ((double)c[1].y - c[0].y) * ((double)c[2].x - c[0].x);
        if (box.x1 >= box.x0 && box.y1 >= box.y0)
            box_pixels += (uint64_t)(box.x1 - box.x0 + 1) * (uint64_t)(box.y1 - box.y0 + 1);
        for (int y = (int)fmax(floor(lo[1]), 0); y <= (int)fmin(hi[1], b->rows - 1.0); y++)
            for (int x = (int)fmax(floor(lo[0]), 0); x <= (int)fmin(hi[0], b->width - 1.0); x++) {
                int in = 1;
                for (unsigned k = 0; k < 3; k++) {
                    double ex = (double)c[(k + 1) % 3].x - c[k].x, ey = (double)c[(k + 1) % 3].y - c[k].y;
                    double e = (ex * (y + 0.5 - c[k].y) - ey * (x + 0.5 - c[k].x)) * (turn < 0 ? -1 : 1);
                    in &= e >= (fabs(ex) + fabs(ey)) / 16;
                }
                if (!in)
                    continue;
                size_t at = (size_t)y * b->width + (unsigned)x;
                uint16_t *c16 = b->color, *a16 = b->aux;
                uint32_t *c32 = b->color, *a32 = b->aux;
                PtVsaPixel p = pt_vsa_pipe_surface(t, s, b->table, b->ram, x, y, b->bytes == 4 ? c32[at] : c16[at],
                                                   b->bytes == 4 ? a32[at] : a16[at]);
                corner_pixels++;
                if (b->bytes == 4)
                    c32[at] = p.color, a32[at] = p.aux;
                else
                    c16[at] = (uint16_t)p.color, a16[at] = (uint16_t)p.aux;
                for (unsigned k = 0; k < 6; k++)
                    b->add[k] += !!(p.flags & (PT_VSA_PX_CHROMA_FAIL << k));
                b->add[PT_VSA_ADD_STIPPLE] += p.flags & PT_VSA_PX_ADVANCE;
            }
    }
}
static int draw(void *ctx, PtVsaBatch *b) {
    (void)ctx;
    if (fails && (draws++ & 1)) { /* as a real failure can: some pixels and counts are already there */
        memset(b->color, 0x5a, (size_t)b->width * b->rows * b->bytes / 2);
        b->add[PT_VSA_ADD_OUT] += 7;
        return 0;
    }
    corners_run(b);
    return 1;
}
/* A backend that submits: a batch is drawn when the one after the next is submitted, or at the wait, from the
 * memory as it is then. */
static struct {
    PtVsaBatch b;
    PtVsaTri tri[PT_VSA_BATCH_TRIS];
    PtVsaState state[PT_VSA_BATCH_STATES];
    PtVsaTmuTable table[PT_VSA_BATCH_TABLES];
} lates[2][2];
static unsigned late_ns[2], late_ats[2];
static uint32_t late_adds[2][PT_VSA_ADDS];
static void late_run(unsigned c) {
    PtVsaBatch *b = &lates[c][late_ats[c]].b;
    memset(b->add, 0, sizeof b->add);
    corners_run(b);
    for (unsigned k = 0; k < PT_VSA_ADDS; k++)
        late_adds[c][k] += b->add[k];
    late_ats[c] ^= 1;
    late_ns[c]--;
}
static int later(void *ctx, PtVsaBatch *b) {
    unsigned c = (unsigned)(uintptr_t)ctx;
    if (late_ns[c] == 2)
        late_run(c);
    unsigned k = (late_ats[c] + late_ns[c]++) & 1;
    lates[c][k].b = *b;
    memcpy(lates[c][k].tri, b->tri, b->tris * sizeof *b->tri);
    memcpy(lates[c][k].state, b->state, b->states * sizeof *b->state);
    memcpy(lates[c][k].table, b->table, b->tables * sizeof *b->table);
    lates[c][k].b.tri = lates[c][k].tri;
    lates[c][k].b.state = lates[c][k].state;
    lates[c][k].b.table = lates[c][k].table;
    return 1;
}
static int drain(void *ctx, uint32_t add[PT_VSA_ADDS]) {
    unsigned c = (unsigned)(uintptr_t)ctx;
    while (late_ns[c])
        late_run(c);
    for (unsigned k = 0; k < PT_VSA_ADDS; k++)
        add[k] += late_adds[c][k];
    memset(late_adds[c], 0, sizeof late_adds[c]);
    return 1;
}
/* The backend of AA's second pass, of the kind the way's first is. */
static int second_backend(PtVsaGpuBackend *b) {
#if defined PT_VSA_GPU && PT_VSA_GPU == 2
    if (way_now == 3)
        return pt_vsa100_metal(b);
#endif
    *b = (PtVsaGpuBackend){.ctx = (void *)1, .surfaces = surfaces, .draw = way_now == 1 ? NULL : draw};
    if (way_now == 1)
        b->submit = later, b->wait = drain;
    return 1;
}
int main(int argc, char **argv) {
    unsigned cases = argc > 1 ? (unsigned)atoi(argv[1]) : 6000, n = 0;
    for (unsigned i = 0; i < 2; i++) {
        ram[i] = mmap(0, PT_VSA_RAM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        assert(ram[i] != MAP_FAILED && pt_vsa100_init(&card[i], ram[i], PT_VSA_RAM, NULL, 0, NULL, 0) == 1);
        uint32_t cfg = 2;
        assert(pt_vsa100_config(&card[i], 4, 4, 1, &cfg) == 1);
        card[i].tile_compare = 0xffff; /* the whole frame buffer aperture is plain memory */
    }
    for (unsigned a = 0; a < COMPARE; a++)
        ram[0][a] = ram[1][a] = (uint8_t)rnd();
    PtVsaGpuStats total = {0};
#if defined PT_VSA_GPU && PT_VSA_GPU == 2 /* and a fourth: Metal */
    unsigned ways = 4;
#else
    unsigned ways = 3;
#endif
    for (unsigned way = 0; way < ways; way++) {
        PtVsaGpuBackend backend = {.surfaces = surfaces, .draw = way == 1 ? NULL : draw};
        if (way == 1)
            backend.submit = later, backend.wait = drain;
        fails = way == 2;
#if defined PT_VSA_GPU && PT_VSA_GPU == 2
        if (way == 3)
            assert(pt_vsa100_metal(&backend));
#endif
        assert(pt_vsa100_gpu_attach(&card[0], way ? &backend : NULL));
        way_now = way;
        pt_vsa100_gpu_second(&card[0], way ? second_backend : NULL);
        directed();
        for (unsigned end = n + cases / 3; n < end; n++) {
            if (n % 16 == 0) {
                state();
                texture(0);
                texture(1);
                if (pick(60))
                    both(PATH, card[1].r3[PATH] | 1u << 27);
                if (pick(6)) /* the colour buffer where the textures are */
                    both(COLOR_BASE, TEXELS + (rnd() % 0x40000 & ~15u));
                if (pick(25)) { /* SLI proper: bands of 1, 2 or 4 lines, the first or the second (vsa100-random.h's
                                   mappings mostly put two lines into one row and go to the walk) */
                    unsigned band = 1u << rnd() % 3;
                    both(SLI, 1u << 26 | 1u << 24 | (band - 1) << 16 | (pick(50) ? band : 0) << 8 | band);
                }
            } else if (pick(15)) /* another texture, palette or NCC table inside a batch */
                texture(rnd() & 1);
            else if (pick(60)) { /* a new state inside a batch: none of these registers ends one */
                unsigned which = rnd() % 8;
                uint32_t *r = card[1].r3, px = 256 * (4 >> (pick(50) ? 1 : 0));
                if (which < 4)
                    both(which == 0 ? COLOR0 : which == 1 ? COLOR1 : which == 2 ? ZA : FOG_COLOR, rnd() << 16 ^ rnd());
                else if (which < 6)
                    both(FBZ, r[FBZ] ^ (which == 4 ? 256 | 0x800 : 4 | 1u << 12));
                else if (which == 6) /* the same buffer tiled or linear */
                    both(pick(50) ? COLOR_STRIDE : AUX_STRIDE, pick(50) ? 0x8000 | px / 128 : px);
                else { /* the other pixel size */
                    both(RENDER, (r[RENDER] & ~3u) | (px == 1024 ? 2 : 0));
                    if (pick(50)) { /* or in the buffers as they are */
                        both(COLOR_STRIDE, r[COLOR_STRIDE] & 0x8000 ? 0x8000 | px / 128 : px);
                        both(AUX_STRIDE, r[AUX_STRIDE] & 0x8000 ? 0x8000 | px / 128 : px);
                    }
                }
            }
            int ok[2] = {1, 1};
            if (pick(40)) {
                both(SETUP, (rnd() & 0xff) | (pick(30) ? 1u << 16 : 0) | (pick(30) ? 1u << 17 : 0) | (rnd() & 1) << 18);
                for (unsigned k = 0; k < 3 + rnd() % 3 && ok[0]; k++)
                    setup_vertex(!k, ok);
            } else
                direct_triangle(ok);
            if (pick(30)) /* a batch ended as a full one or a swap ends it: the pixels stay in the copies */
                pt_vsa100_gpu_flush_for(&card[0], pick(50) ? PT_VSA_FLUSH_FULL : PT_VSA_FLUSH_SWAP);
            unsigned what = rnd() % 100;
            if (what < 8)
                read_both(0, 0x200000 + (PIX_IN + rnd() % 5) * 4);
            else if (what < 10)
                read_both(0, 0x200000 + STIPPLE * 4);
            else if (what < 15) /* frame buffer reads and writes where the batch draws */
                for (unsigned k = 0; k < 24; k++)
                    read_both(1, near());
            else if (what < 20)
                for (unsigned k = 0; k < 6; k++)
                    write_both(1, near(), rnd() << 16 ^ rnd());
            else if (what < 24) {
                uint32_t base = card[1].r3[COLOR_BASE], stride = card[1].r3[COLOR_STRIDE];
                if (pick(40)) { /* the depth cleared as a colour; now and then laid out its own way */
                    both(COLOR_BASE, card[1].r3[AUX_BASE]);
                    if (pick(70))
                        both(COLOR_STRIDE, card[1].r3[AUX_STRIDE]);
                }
                both(FILL, rnd() & 1);
                both(COLOR_BASE, base);
                both(COLOR_STRIDE, stride);
            }
            else if (what < 26)
                both(NOP, rnd() & 3);
            else if (what < 29) {
                both(LFB, (rnd() & 0x7f00) | (pick(50) ? 256 : 0) | (rnd() % 3 == 0 ? 5 : rnd() & 1));
                write_both(0, 0x1000000 + (rnd() % 100 * 2048 + rnd() % 200) * 4, rnd() << 16 ^ rnd());
            } else if (what < 31)
                both(STIPPLE, rnd() << 16 ^ rnd());
            else if (what < 36) /* a texture download through unit 0's port */
                write_both(0, 0x600000 + (rnd() % 0x40000 & ~3u), rnd() << 16 ^ rnd());
            else if (what < 44) /* frame buffer writes into the texels, where a texture of the batch may lie */
                for (unsigned k = 0; k < 4; k++)
                    write_both(1, (pick(50) ? card[1].texture.unit[k & 1].base[0] & 0x3fffff0 : texel_address()) +
                                          (rnd() % 0x800 & ~3u),
                               rnd() << 16 ^ rnd());
            if (n % 64 == 63)
                whole(COMPARE, n);
        }
        whole(PT_VSA_RAM, n);
        PtVsaGpuStats s;
        pt_vsa100_gpu_stats(&card[0], &s);
        /* every way drew in batches of more than one triangle, by the backend unless it failed */
        assert(s.triangles > 2 * s.batches && s.batches > cases / 60 && s.textured > cases / 60);
        assert(way == 0 ? s.cpu_batches == s.batches : way == 2 ? s.cpu_batches * 3 > s.batches : !s.cpu_batches);
        total.triangles += s.triangles;
        total.batches += s.batches;
        total.cpu_batches += s.cpu_batches;
        total.textured += s.textured;
        for (unsigned i = 0; i < PT_VSA_CPU_REASONS; i++)
            total.cpu[i] += s.cpu[i];
        pt_vsa100_gpu_detach(&card[0]);
    }
    assert(pt_vsa100_gpu_attach(&card[0], NULL)); /* no backend for the second pass: both passes are the walk's */
    passes(0);
    shown_rows();
    PtVsaGpuStats walked;
    pt_vsa100_gpu_stats(&card[0], &walked);
    total.cpu[PT_VSA_CPU_AA] += walked.cpu[PT_VSA_CPU_AA];
    pt_vsa100_gpu_detach(&card[0]);
    /* the triangles of these scenes fill about half of their boxes */
    printf("vsa100-gpu: %llu pixels in the corners' triangles, %llu in the boxes\n", (unsigned long long)corner_pixels,
           (unsigned long long)box_pixels);
    assert(corner_pixels && corner_pixels * 10 < box_pixels * 7);
    printf("vsa100-gpu: %u cases; %llu triangles, %llu of them textured, in %llu batches (%llu drawn on the CPU); "
           "left to the walk: texture %llu, stipple %llu, AA %llu, SLI %llu, outside the buffers %llu\n",
           n, (unsigned long long)total.triangles, (unsigned long long)total.textured,
           (unsigned long long)total.batches,
           (unsigned long long)total.cpu_batches, (unsigned long long)total.cpu[PT_VSA_CPU_TEXTURE],
           (unsigned long long)total.cpu[PT_VSA_CPU_STIPPLE], (unsigned long long)total.cpu[PT_VSA_CPU_AA],
           (unsigned long long)total.cpu[PT_VSA_CPU_SLI], (unsigned long long)total.cpu[PT_VSA_CPU_RANGE]);
    for (unsigned i = 1; i < PT_VSA_CPU_REASONS; i++)
        assert(total.cpu[i]);
    for (unsigned i = 0; i < 4; i++)
        free(held[i / 2][i % 2]);
    puts("vsa100-gpu: pass");
    return 0;
}
