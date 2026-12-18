/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Napalm r1.13: actual PCI functions, original D renderer, digital video and LFB bus. */
#include "pt_vsa100_pair.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
enum { W = 16, H = 12, TILE = 0x10000, ALT = 0x30000 };
static PtVsa100 chips[3];
static uint8_t ram[3][PT_VSA_RAM];
static PtVsa100Pair board;
static unsigned cfg(unsigned fn, unsigned off, int wr, unsigned x) {
    assert(pt_vsa100_pair_config(&board, fn, off, 4, wr, &x) == 1);
    return x;
}
static unsigned bus(unsigned fn, unsigned bar, unsigned off, int wr, unsigned value) {
    assert(pt_vsa100_pair_mmio(&board, fn, bar, off, 4, wr, &value) == 1);
    return value;
}
static void wr(PtVsa100 *v, unsigned a, unsigned x) {
    assert(pt_vsa100_mmio(v, 0, a, 4, 1, &x) == 1);
}
static void reg(PtVsa100 *v, unsigned a, unsigned x) {
    wr(v, 0x200000 + a, x);
}
static void fresh(void) {
    for (unsigned i = 0; i < 3; i++) {
        uint32_t c = 3;
        memset(ram[i], 0, 0x80000);
        assert(pt_vsa100_init(&chips[i], ram[i], PT_VSA_RAM, NULL, 0, NULL, 0));
        assert(pt_vsa100_config(&chips[i], 4, 4, 1, &c) == 1);
    }
    assert(!pt_vsa100_pair_attach(&board, &chips[0], &chips[0]));
    assert(pt_vsa100_pair_attach(&board, &chips[0], &chips[1]));
}
static void snoop(void) {
    cfg(0, 0x14, 1, 0xa0000000);
    cfg(1, 0x14, 1, 0xc0000000);
    cfg(0, 0x40, 1, (1u << 28) | 0xb00);
    cfg(1, 0x40, 1, (1u << 28) | 0x6b00);
    cfg(1, 0x48, 1, (0xa0000000u >> 22) << 18);
}
/* Which card the window shows on a two-card machine: vidProcCfg as the 3dfx Mac driver writes it (UT, u758zzj4 trace). */
static void shown(void) {
    static const struct { unsigned vid; int shows; } at[] = {
        {0x080c0081, 0}, /* the card's desktop */
        {0x000c0001, 0}, {0x000c0000, 0}, {0x000c0001, 0}, /* a mode set: the desktop off, the video off and on */
        {0x02ec0101, 1}, /* Glide's full screen: the overlay without the desktop */
        {0x000c0001, 0}, {0x080c0081, 0}, /* the game ends: the desktop's mode set again */
        {0x080c0181, 0}, /* a video in a window of the desktop */
    };
    for (unsigned i = 0; i < sizeof at / sizeof at[0]; i++) {
        bus(0, 0, 0x5c, 1, at[i].vid);
        assert(pt_vsa100_pair_shows(&board, NULL) == at[i].shows && pt_vsa100_pair_shows(&board, "auto") == at[i].shows);
        assert(pt_vsa100_pair_shows(&board, "v5") == 1 && pt_vsa100_pair_shows(&board, "radeon") == 0);
    }
}
static void line_mode(unsigned id, unsigned band) {
    unsigned sl = (band | (id * band << 8) | ((band - 1) << 16));
    cfg(id, 0x8c, 1, 0x1d000000 | sl);
    reg(&chips[id], 0x20c, 0x05000000 | sl);
    cfg(id, 0x84, 1, band | (id * band << 8)); /* All CRT lines enabled. */
    cfg(id, 0x88, 1, band | (band << 8));      /* The bus carries the second chip's bands. */
    cfg(id, 0x80, 1, id ? 3 : (1 | (2u << 4)));
}
static void desktop(PtVsa100 *v) {
    wr(v, 0x98, W | (H << 12));
    wr(v, 0xe4, 0);
    wr(v, 0xe8, 4 * W);
    wr(v, 0x5c, 0x81 | (3u << 18) | (1u << 10));
    reg(v, 0x1e0, 0x1e0002);
    reg(v, 0x1ec, 0);
    reg(v, 0x1f0, 4 * W);
    reg(v, 0x110, 0x201);
    reg(v, 0x118, W);
}
static unsigned shade(unsigned x, unsigned y) {
    return 0xff000000 | (x * 9 + y * 3) << 16 | (y * 13 + 1) << 8 | (x * 7 + y * 5);
}
static void image(PtVsa100 *v) {
    /* A different color on every scanline and pixel. Issued through the 3D clear command. */
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            reg(v, 0x118, (x << 16) | (x + 1));
            reg(v, 0x11c, (y << 16) | (y + 1));
            reg(v, 0x148, shade(x, y));
            reg(v, 0x124, 0);
        }
}
/* pt_vsa100_pair_rgba takes a line of each chip at a time (pt_vsa100_line). Pixel by pixel the picture is this - the
 * same, or none either way. */
static int by_pixels(uint8_t *dst, unsigned w, unsigned h) {
    const PtVsa100 *master = &chips[0], *slave = &chips[1];
    unsigned mc = master->pci[0x80 / 4], sc = slave->pci[0x80 / 4], divider = (mc >> 12) & 7, row[2] = {0, 0};
    for (unsigned y = 0; y < h; y++) {
        unsigned at[6] = {master->pci[0x84 / 4], slave->pci[0x84 / 4], master->pci[0x88 / 4], slave->pci[0x88 / 4],
                          master->pci[0x84 / 4] >> 16},
                 flip[5] = {mc >> 8, sc >> 8, mc >> 10, sc >> 10, mc >> 9}, is[5];
        for (unsigned k = 0; k < 5; k++)
            is[k] = ((y & (at[k] & 255)) == ((at[k] >> 8) & 255)) ^ (flip[k] & 1);
        unsigned mux = (mc >> (is[2] ? 4 : 6)) & 3;
        int wire = (sc & 3) == 3 && (is[3] || (sc & (1u << 15)));
        if (is[4] && (mux == 3 || (mux != 2 && !is[0]) || (mux && (!wire || !is[1]))))
            return 0;
        for (unsigned x = 0; x < w; x++) {
            unsigned local[3] = {0}, other[3] = {0}, rgb[3] = {0};
            if (is[4]) {
                if ((mux != 2 && !pt_vsa100_sample(master, x, row[0], y, local)) ||
                    (mux && !pt_vsa100_sample(slave, x, row[1], y, other)))
                    return 0;
                for (unsigned c = 0; c < 3; c++)
                    rgb[c] = (local[c] + other[c]) >> divider > 255 ? 255 : (local[c] + other[c]) >> divider;
                if (!pt_vsa100_cursor(master, x, y, rgb))
                    return 0;
            }
            for (unsigned c = 0; c < 4; c++)
                dst[4 * (y * w + x) + c] = c < 3 ? (uint8_t)rgb[c] : 255;
        }
        row[0] += is[0];
        row[1] += is[1];
    }
    return 1;
}
static void same(unsigned w, unsigned h, int shown) {
    static uint8_t lines[4 * W * H], pixels[sizeof lines];
    assert(w * h * 4 <= sizeof lines);
    assert(pt_vsa100_pair_rgba(&board, lines, 4 * w * h, 4 * w) == shown && by_pixels(pixels, w, h) == shown);
    assert(!shown || !memcmp(lines, pixels, 4 * w * h));
}
/* Glide's full screen on the two chips, as Unreal Tournament in Mac OS 9 has it. SLI (b6-135b): bands of `band` lines,
 * each chip's video the overlay alone - 565 texels through the CLUT, the 4-tap filter shown point-sampled - and the
 * hardware cursor over a corner. band 0, 4 samples (b6-135e): every line from both chips, each one's overlay added
 * to its desktop, the four a quarter each. Then what leaves no picture: a cursor whose pattern is not in the memory,
 * texels that are not, the filter without the preview. */
static void glide_screen(unsigned band) {
    fresh();
    snoop();
    for (unsigned i = 0; i < 2; i++) {
        PtVsa100 *v = &chips[i];
        wr(v, 0x98, W | (H << 12));
        wr(v, 0xe8, 4 * W | (2 * W) << 16);
        wr(v, 0x5c, (band ? 0x00ee0101 : 0x002401a1) | (i ? 0 : 1u << 27));
        wr(v, 0xe4, 0);
        wr(v, 0x9c, 0);
        wr(v, 0xa0, (W - 1) | ((H - 1) << 12));
        wr(v, 0x60, 0x40000);
        wr(v, 0x64, (63 + 9) | (63 + 4) << 16);
        reg(v, 0x250, ALT);
        reg(v, 0x128, 0);
        for (unsigned c = 0; c < 256; c++) {
            wr(v, 0x50, c);
            wr(v, 0x54, ((c * 3 + 1) & 255) << 16 | (255 - c) << 8 | (c ^ 0x5a));
        }
        v->preview_filter4 = 1;
        if (band)
            line_mode(i, band);
        else {
            cfg(i, 0x80, 1, i ? 0x80b : 0x2019);
            cfg(i, 0x84, 1, i ? 0xff000000 : 0);
            cfg(i, 0x88, 1, 0);
        }
        for (unsigned a = 0; a < 2 * W * H; a++) {
            ram[i][ALT + a] = (uint8_t)(a * 37 + i * 101 + (a >> 5) * 11);
            ram[i][a] = (uint8_t)(a * 53 + i * 7 + (a >> 4) * 3);
        }
        for (unsigned a = 0; a < 1024; a++)
            ram[i][0x40000 + a] = (uint8_t)(a * 29 + 5);
    }
    same(W, H, 1);
    uint8_t out[4 * W * H];
    assert(pt_vsa100_pair_rgba(&board, out, sizeof out, 4 * W));
    for (unsigned y = 0; y < 4 && band; y++) { /* above the cursor: the owner's texel through the CLUT */
        unsigned owner = (y & band) != 0, row = ((y >> 1) & ~(band - 1)) | (y & (band - 1));
        unsigned texel = ram[owner][ALT + 2 * W * row + 6] | ram[owner][ALT + 2 * W * row + 7] << 8, b = texel & 31;
        assert(out[4 * (y * W + 3) + 2] == ((b << 3 | b >> 2) ^ 0x5a));
    }
    wr(&chips[0], 0x60, PT_VSA_RAM - 512);
    same(W, H, 0);
    wr(&chips[0], 0x60, 0x40000);
    reg(&chips[1], 0x250, PT_VSA_RAM - 2 * W * 2);
    reg(&chips[1], 0x128, 0);
    same(W, H, 0);
    reg(&chips[1], 0x250, ALT);
    reg(&chips[1], 0x128, 0);
    same(W, H, 1);
    for (unsigned a = 0, lit = 0; a < sizeof out && !lit; a++)
        assert((lit = out[a] && out[a] != 255) || a + 1 < sizeof out);
    chips[1].preview_filter4 = 0; /* the filter's consensus refuses these texels */
    same(W, H, band ? 0 : 1);
}
static void bands(unsigned band) {
    uint8_t out[4 * W * H], single[sizeof out];
    fresh();
    snoop();
    for (unsigned i = 0; i < 3; i++)
        desktop(&chips[i]);
    for (unsigned i = 0; i < 2; i++)
        line_mode(i, band);
    for (unsigned i = 0; i < 3; i++)
        image(&chips[i]);
    assert(pt_vsa100_rgba(&chips[2], single, sizeof single, W * 4));
    assert(pt_vsa100_pair_rgba(&board, out, sizeof out, W * 4));
    assert(!memcmp(single, out, sizeof out));
    same(W, H, 1);
    for (unsigned y = 0; y < H; y++) {
        unsigned owner = (y & band) != 0, local = ((y >> 1) & ~(band - 1)) | (y & (band - 1));
        for (unsigned x = 0; x < W; x++) {
            unsigned expected = shade(x, y), a = 4 * (local * W + x), i = 4 * (y * W + x);
            assert(ram[owner][a] == (expected & 255));
            assert(out[i] == (expected >> 16 & 255) && out[i + 1] == (expected >> 8 & 255) &&
                   out[i + 2] == (expected & 255) && out[i + 3] == 255);
        }
    }
    printf("SLI band %u: row 0 chip 0 RGB %02x%02x%02x; row %u chip %u RGB %02x%02x%02x\n", band, out[0],
           out[1], out[2], H - 1, !!((H - 1) & band), out[(H - 1) * W * 4], out[(H - 1) * W * 4 + 1],
           out[(H - 1) * W * 4 + 2]);
}
static void tiled_lfb(unsigned band) {
    fresh();
    snoop();
    for (unsigned i = 0; i < 2; i++) {
        line_mode(i, band);
        wr(&chips[i], 0xc, (TILE >> 12) | (1u << 16)); /* 1 tile stride, 1024 PCI bytes/line. */
    }
    for (unsigned y = 0; y < 8; y++)
        bus(0, 1, TILE + 1024 * y, 1, 0x11223300 + y);
    for (unsigned y = 0; y < 8; y++) {
        unsigned owner = (y / band) % 2, row = (y / (2 * band)) * band + y % band;
        assert(ram[owner][TILE + row * 128] == y);
        assert(bus(0, 1, TILE + 1024 * y, 0, 0) == 0x11223300 + y);
    }
    uint32_t z = 0;
    assert(pt_vsa100_pair_mmio(&board, 1, 1, TILE, 4, 0, &z) == PT_VSA_UNMAPPED);
    /* Non-matching snoop page: the other chip's memory does not change. */
    cfg(1, 0x48, 1, (0xc0000000u >> 22) << 18);
    bus(0, 1, 0x40, 1, 0x12345678);
    assert(ram[0][0x40] == 0x78 && ram[1][0x40] == 0);
}
static void stash(unsigned chip, unsigned addr, unsigned value) {
    for (unsigned i = 0; i < 4; i++)
        ram[chip][addr + i] = (uint8_t)(value >> (8 * i));
}
static void aa_lfb(unsigned format, unsigned word0, unsigned word1, unsigned expected) {
    fresh();
    snoop();
    unsigned ctrl = ALT | (1u << 26) | (1u << 28) | (format << 29) | (1u << 31);
    for (unsigned id = 0; id < 2; id++) {
        wr(&chips[id], 0xc, (TILE >> 12) | (1u << 16));
        cfg(id, 0x94, 1, ctrl);
    }
    bus(0, 1, TILE, 1, 0x89abcdef);
    assert(ram[0][TILE] == 0xef && ram[1][TILE] == 0xef && ram[0][ALT] == 0xef && ram[1][ALT] == 0xef);
    stash(0, TILE, word0);
    stash(0, ALT, word1);
    stash(1, TILE, word0);
    stash(1, ALT, word1);
    assert(bus(0, 1, TILE, 0, 0) == expected);
    cfg(0, 0x90, 1, (TILE >> 12) | ((TILE >> 12) << 16)); /* Depth reads select primary. */
    assert(bus(0, 1, TILE, 0, 0) == word0);
}
static void aa_video(void) {
    uint8_t out[4 * W * H];
    fresh();
    for (unsigned i = 0; i < 2; i++) {
        desktop(&chips[i]);
        cfg(i, 0x84, 1, 0);
        cfg(i, 0x88, 1, 0);
    }
    cfg(0, 0x80, 1, (1u << 12) | (1u << 4) | 1); /* Local plus bus, divided by two. */
    cfg(1, 0x80, 1, 3);
    for (unsigned j = 0; j < W * H; j++) {
        stash(0, 4 * j, 0x102030);
        stash(1, 4 * j, 0x203040);
    }
    assert(pt_vsa100_pair_rgba(&board, out, sizeof out, W * 4));
    for (unsigned j = 0; j < W * H; j++)
        assert(out[4 * j] == 0x18 && out[4 * j + 1] == 0x28 && out[4 * j + 2] == 0x38);
    same(W, H, 1);
    cfg(1, 0x80, 1, 0);
    assert(!pt_vsa100_pair_rgba(&board, out, sizeof out, W * 4));
    same(W, H, 0);
}
static void rendered_aa(void) {
    fresh();
    snoop();
    for (unsigned i = 0; i < 2; i++) {
        PtVsa100 *v = &chips[i];
        desktop(v);
        wr(v, 0xc, (TILE >> 12) | (1u << 16));
        cfg(i, 0x94, 1, ALT | (1u << 28) | (2u << 29) | (1u << 31));
        reg(v, 0x118, 8);
        reg(v, 0x11c, 8);
        reg(v, 0x1ec, TILE);
        reg(v, 0x1f0, 0x8001);
        reg(v, 0x1ec, 0x80000000 | ALT);
        reg(v, 0x210, (1u << 28) | (i == 0 ? 8u << 14 : 0));
        reg(v, 0x20, 255 * 4096);
        reg(v, 0x30, 255 * 4096);
        reg(v, 0x08, 0);
        reg(v, 0x0c, 0);
        reg(v, 0x10, 8 * 16);
        reg(v, 0x14, 0);
        reg(v, 0x18, 0);
        reg(v, 0x1c, 8 * 16);
        reg(v, 0x80, 0);
    }
    /* Present the same four render samples through the two video processors and their digital link. */
    for (unsigned i = 0; i < 2; i++) {
        PtVsa100 *v = &chips[i];
        wr(v, 0x98, 8 | (8u << 12));
        wr(v, 0xe4, TILE);
        wr(v, 0xe8, 1 | (1u << 16));
        wr(v, 0x5c, 0x81 | 256 | 1024 | 2048 | (3u << 18) | (3u << 21) | (3u << 24));
        wr(v, 0x9c, 0);
        wr(v, 0xa0, 7 | (7u << 12));
        reg(v, 0x250, ALT);
        reg(v, 0x128, 0);
        cfg(i, 0x84, 1, 0);
        cfg(i, 0x88, 1, 0);
        cfg(i, 0x80, 1, i ? 11 : 9 | (1u << 4) | (2u << 12));
    }
    uint8_t rgba[8 * 8 * 4];
    assert(pt_vsa100_pair_rgba(&board, rgba, sizeof rgba, 8 * 4));
    same(8, 8, 1);
    /* Four actual renderer sub-samples. The half-pixel shift moves only one over the diagonal. */
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            uint32_t want = x + y < 7 ? 0xffff0000 : x + y == 7 ? 0x3f3f0000 : 0;
            uint32_t got = bus(0, 1, TILE + 1024 * y + 4 * x, 0, 0);
            assert(got == want);
            const uint8_t *pixel = rgba + (y * 8 + x) * 4;
            assert(pixel[0] == (want >> 16 & 255) && !pixel[1] && !pixel[2] && pixel[3] == 255);
        }
    printf("4x AA diagonal: inside %08x, edge %08x, outside %08x\n", bus(0, 1, TILE + 4 * 6, 0, 0),
           bus(0, 1, TILE + 4 * 7, 0, 0), bus(0, 1, TILE + 1024 + 4 * 7, 0, 0));
}
static void mirrored_fifo(void) {
    fresh();
    snoop();
    for (unsigned id = 0; id < 2; id++) {
        bus(id, 0, 0x80020, 1, 4);
        bus(id, 0, 0x8002c, 1, 0x4000);
        bus(id, 0, 0x80034, 1, 0x3ffc);
        bus(id, 0, 0x8003c, 1, 0x3ffc);
        bus(id, 0, 0x80024, 1, 0x100);
    }
    bus(0, 1, 0x4000, 1, 1 | (1u << 16) | (0x51u << 3)); /* color0, offset 0x144 */
    bus(0, 1, 0x4004, 1, 0xffaa4488);
    assert(bus(0, 0, 0x80044, 0, 0) == 2 && bus(1, 0, 0x80044, 0, 0) == 2);
    assert(pt_vsa100_pair_service(&board, 2) == 2);
    assert(bus(0, 0, 0x200144, 0, 0) == 0xffaa4488 && bus(1, 0, 0x200144, 0, 0) == 0xffaa4488);
    /* Isolated direct graphics register writes target the addressed PCI function. */
    bus(1, 0, 0x200144, 1, 0x11111111);
    assert(bus(0, 0, 0x200144, 0, 0) == 0xffaa4488);
}
/* A ring bumped by software, driven the way Mac OS 9's 3dfx 2D driver drives it (3dfx Graphics Accelerator, 'accl'
 * 1): the room is read from cmdRdPtrL alone - above the writer: up to it, else free to the end - and the wrap is a JMP
 * bumped by itself. Nothing here calls the service: the card runs what is bumped. Each packet sets colorBack to its
 * number; up to a third of the ring is bumped at once, as a window's pixels are. */
static void bumped_ring(unsigned id) {
    enum { RING = 0x4000, BYTES = 2 * 4096 };
    const unsigned FIFO = 0x80000 + id * 0x30;
    fresh();
    bus(0, 0, FIFO + 0x20, 1, RING >> 12);
    bus(0, 0, FIFO + 0x2c, 1, RING);
    bus(0, 0, FIFO + 0x34, 1, RING - 4);
    bus(0, 0, FIFO + 0x3c, 1, RING - 4);
    bus(0, 0, FIFO + 0x24, 1, 0x501); /* two pages, enabled, in the frame buffer, bumped by software */
    unsigned ptr = RING, last = RING, seed = 1;
    for (unsigned k = 1; k < 30000; k++) {
        if (ptr + 8 > RING + BYTES - 32) {
            bus(0, 1, ptr, 1, 3u << 3 | RING << 4);
            bus(0, 0, FIFO + 0x28, 1, (ptr + 4 - last) / 4);
            last = ptr = RING;
        }
        unsigned rp = bus(0, 0, FIFO + 0x2c, 0, 0);
        assert((rp > ptr ? rp - ptr : RING + BYTES - ptr) >= 8); /* the driver would wait, and nothing else runs it */
        bus(0, 1, ptr, 1, 1u << 16 | (0x800u | 0x60 / 4) << 3 | 1);
        bus(0, 1, ptr + 4, 1, k);
        ptr += 8;
        seed = seed * 1103515245u + 12345u;
        if ((seed >> 16) % 700 == 0 || ptr - last > BYTES / 3) {
            bus(0, 0, FIFO + 0x28, 1, (ptr - last) / 4);
            last = ptr;
            assert(bus(0, 0, 0x100060, 0, 0) == k && bus(0, 0, FIFO + 0x2c, 0, 0) == ptr &&
                   bus(0, 0, FIFO + 0x44, 0, 0) == 0);
        }
    }
    assert(!chips[0].fifo[id].fault);
}
int main(void) {
    fresh();
    assert((cfg(0, 0xc, 0, 0) & 0x800000) && cfg(1, 0, 0, 0) == 0x0009121a && (cfg(1, 8, 0, 0) >> 24) == 4);
    bus(1, 0, 0x38, 1, 1);
    assert((bus(1, 0, 0x38, 0, 0) & 0x1f8400) == 0x1c8400);
    shown();
    bands(1);
    bands(2);
    bands(4);
    tiled_lfb(1);
    tiled_lfb(2);
    tiled_lfb(4);
    aa_video();
    rendered_aa();
    glide_screen(0);
    glide_screen(1);
    glide_screen(2);
    glide_screen(4);
    mirrored_fifo();
    bumped_ring(0);
    bumped_ring(1);
    aa_lfb(2, 0x10203040, 0x40506070, 0x28384858);
    aa_lfb(0, 0xf800001f, 0x07e0f800, 0x7be0780f);
    aa_lfb(1, 0x7c00001f, 0x03e07c00, 0x3de03c0f);
    puts("VSA pair: PCI, tiled bus writes and reads, SLI, AA RGB and depth, a bumped ring passed");
}
