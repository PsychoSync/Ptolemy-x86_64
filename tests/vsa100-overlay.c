/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Visible scanout, Napalm 8.83 and 11. RGB arrays use display byte order. */
#include "pt_vsa100.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static PtVsa100 v;
static uint8_t ram[PT_VSA_RAM], rgba[96];
static void wr(unsigned off, uint32_t val) { assert(pt_vsa100_mmio(&v, 0, off, 4, 1, &val) == 1); }
static void cfg(unsigned off, uint32_t val) { assert(pt_vsa100_config(&v, off, 4, 1, &val) == 1); }
static void fb(unsigned off, uint32_t val) {
    ram[off] = val;
    ram[off + 1] = val >> 8;
    ram[off + 2] = val >> 16;
    ram[off + 3] = val >> 24;
}
static uint32_t pixel(unsigned x, unsigned y) {
    assert(pt_vsa100_rgba(&v, rgba, sizeof rgba, 24));
    const uint8_t *p = rgba + y * 24 + x * 4;
    assert(p[3] == 255);
    return p[0] * 65536u + p[1] * 256u + p[2];
}
static void swap_to(unsigned a) {
    wr(0x200250, a);
    wr(0x200128, 0);
}
int main(void) {
    assert(pt_vsa100_init(&v, ram, sizeof ram, 0, 0, 0, 0));
    cfg(4, 3);
    uint32_t modes = 1u | 128 | 256 | 1024 | 2048 | (3u << 18) | (3u << 21);
    wr(0x5c, modes);
    wr(0xe8, 24u | (16u << 16));
    wr(0x98, 6u | (4u << 12));
    wr(0x9c, 1u | (1u << 12));
    wr(0xa0, 3u | (2u << 12));
    for (unsigned i = 0; i < 24; i++)
        fb(i * 4, 0x102030);
    fb(4096, 0xff0000);
    fb(4100, 0x00ff00);
    fb(4104, 0x0000ff);
    fb(4112, 0x112233);
    fb(4120, 0x445566);
    wr(0x200250, 4096);
    assert(pixel(1, 1) != 0xff0000);
    swap_to(4096);
    assert(pixel(0, 0) == 0x102030 && pixel(1, 1) == 0xff0000 && pixel(2, 1) == 0xff00 &&
           pixel(3, 2) == 0x445566 && pixel(4, 1) == 0x102030);
    wr(0x8c, 0x101f30);
    wr(0x90, 0x102130);
    wr(0x5c, modes | 32);
    assert(pixel(1, 1) == 0xff0000);
    fb(28, 0x102031);
    assert(pixel(1, 1) == 0x102031);
    wr(0x5c, modes | 32 | 64);
    assert(pixel(1, 1) == 0xff0000);
    wr(0x5c, modes & ~128u);
    assert(pixel(0, 0) == 0 && pixel(1, 1) == 0xff0000);
    /* Magnify a red/green pair. The middle pixel receives half of each channel. */
    wr(0x5c, (modes & ~128u) | (1u << 14) | (3u << 16));
    wr(0xa4, 1u << 19);
    assert(pixel(2, 1) == 0x7f7f00);
    assert(pixel(3, 1) == 0x00ff00);
    /* RGB565 and RGB1555 select different green fields. */
    swap_to(8192);
    fb(8192, 0x001ff800);
    wr(0x5c, (modes & ~(7u << 21)) | (1u << 21));
    assert(pixel(1, 1) == 0xff0000 && pixel(2, 1) == 0xff);
    wr(0x5c, (modes & ~(7u << 21)) | (2u << 21));
    fb(8192, 0x03e0);
    assert(pixel(1, 1) == 0x00ff00);
    /* Tiled and gamma corrected, upper half of the DAC. */
    wr(0x5c, (modes & ~2048u) | (1u << 25) | (1u << 13));
    wr(0xe8, 24 | (2u << 16));
    swap_to(12288);
    fb(12288 + 128, 0x010203);
    wr(0x50, 257);
    wr(0x54, 0x550000);
    wr(0x50, 258);
    wr(0x54, 0x006600);
    wr(0x50, 259);
    wr(0x54, 0x000077);
    assert(pixel(1, 2) == 0x556677);
    /* Enhanced local add must retain nine bits before AA resolve. */
    wr(0x5c, modes);
    wr(0xe8, 24 | (16u << 16));
    swap_to(4096);
    cfg(0x80, 9);
    unsigned out[3];
    fb(28, 0x102030);
    assert(pt_vsa100_sample(&v, 1, 1, 1, out) && out[0] == 271 && out[1] == 32 && out[2] == 48);
    assert(pixel(1, 1) == 0xff2030);
    cfg(0x80, 9 | (1u << 12));
    assert(pixel(1, 1) == 0x871018);
    /* The planar port duplicates U/V onto both luma lines in packed YUYV (§19). */
    cfg(0x80, 0);
    wr(0x80100, 0x10000);
    wr(0x80104, 8);
    wr(0xd00000, 0x80808080);
    wr(0xe00000, 0x80808080);
    wr(0xc00000, 0xeb10eb10);
    wr(0xc00400, 0x1010ebeb);
    assert(!memcmp(ram + 0x10000, "\x10\x80\xeb\x80\x10\x80\xeb\x80", 8));
    assert(!memcmp(ram + 0x10008, "\xeb\x80\xeb\x80\x10\x80\x10\x80", 8));
    swap_to(0x10000);
    wr(0x5c, (modes & ~(7u << 21)) | (5u << 21));
    wr(0xe8, 24 | (8u << 16));
    assert(pixel(1, 1) == 0 && pixel(2, 1) == 0xffffff && pixel(1, 2) == 0xffffff);
    fb(0x10000, 0xeb801080);
    wr(0x5c, (modes & ~(7u << 21)) | (6u << 21));
    assert(pixel(1, 1) == 0 && pixel(2, 1) == 0xffffff);
    /* Per-channel thresholds keep high-contrast edges sharp.
       The descriptor marks the uncalibrated rounding for intermediate levels. */
    wr(0x5c, (modes & ~(7u << 21)) | (7u << 21) | (1u << 16));
    wr(0x58, 0x100810);
    wr(0xe8, 24 | (8u << 16));
    swap_to(0x18000);
    fb(0x18000, 0x07e0f800);
    fb(0x18008, 0x001fffff);
    PtVsaDisplay desc;
    pt_vsa100_display(&v, &desc);
    assert(desc.overlay_filter_estimated && desc.overlay_enabled && desc.overlay_filter == 1);
    assert(pixel(1, 1) == 0xff0000 && pixel(2, 1) == 0x00ff00);
    /* Four-tap 4x1, a source row belonging to an interleaved slave. With R/G/B endpoints
       every accepted tap equals the center, irrespective of the four weights. */
    wr(0x9c, 0);
    wr(0xa0, 5u | (3u << 12));
    wr(0xe8, 24 | (12u << 16));
    wr(0x5c, (modes & ~(7u << 21)) | (7u << 21) | (2u << 16));
    fb(0x18000, 0x07e0f800);
    fb(0x18004, 0xffff001f);
    fb(0x18008, 0xf8000000);
    pt_vsa100_display(&v, &desc);
    assert(desc.overlay_filter_estimated && !desc.overlay_point_preview);
    assert(pt_vsa100_sample(&v, 1, 0, 2, out) && !out[0] && out[1] == 255 && !out[2]);
    /* A midtone cannot determine a dithered four-tap result without calibration. */
    fb(0x18000, 0x07e07bef);
    assert(!pt_vsa100_sample(&v, 0, 0, 2, out));
    v.preview_filter4 = 1;
    pt_vsa100_display(&v, &desc);
    assert(desc.overlay_point_preview && pt_vsa100_sample(&v, 0, 0, 2, out));
    assert(out[0] == 123 && out[1] == 125 && out[2] == 123);
    v.preview_filter4 = 0;
    /* At the documented right edge, even a midtone is expressly sampled as a point. */
    fb(0x18008, 0x7bef0000);
    assert(pt_vsa100_sample(&v, 5, 0, 2, out) && out[1] == 125);
    /* Packed 4:2:0 inputs with a tiled 32-line boundary; invalid destination is transactional. */
    wr(0x80100, 0x20000);
    wr(0x80104, 0x80000002);
    wr(0xd04040, 0x03020100);
    assert(ram[0x20000 + 4 * 4096 + 1] == 0 && ram[0x20000 + 4 * 4096 + 5] == 1);
    assert(ram[0x20000 + 4 * 4096 + 128 + 9] == 2);
    wr(0x80100, PT_VSA_RAM - 3);
    wr(0x80104, 8);
    ram[PT_VSA_RAM - 2] = 0xa5;
    uint32_t probe = 0;
    assert(pt_vsa100_mmio(&v, 0, 0xd00000, 4, 1, &probe) == PT_VSA_REJECT && ram[PT_VSA_RAM - 2] == 0xa5);
    /* pt_vsa100_rgba reads linear desktops row by row outside the overlay's window: the same picture as sample_at
     * pixel by pixel, over random formats, CLUT banks and bypass, half lines, strides, overlay windows and memory. */
    static uint8_t big[48 * 40 * 4];
    unsigned seed = 1, compared = 0;
    for (unsigned k = 0; k < 4000; k++) {
        for (unsigned i = 0; i < 3; i++) {
            seed = seed * 1103515245u + 12345u;
            ram[(seed >> 8) % 65536] = (uint8_t)(seed >> 3);
        }
        seed = seed * 1103515245u + 12345u;
        uint32_t m = 1u | (seed & ((7u << 18) | (1u << 24) | (1u << 10) | (1u << 12) | (1u << 4) | 128 | 256 |
                                  (3u << 21) | (1u << 11)));
        wr(0x5c, m);
        seed = seed * 1103515245u + 12345u;
        unsigned w = 1 + seed % 48, h = 1 + (seed >> 8) % 40;
        wr(0x98, w | h << 12);
        wr(0xe8, (seed >> 16) % 300 | (seed >> 4 & 255) << 16);
        seed = seed * 1103515245u + 12345u;
        wr(0xe4, seed % 70000);
        wr(0x9c, (seed >> 4) % 48 | ((seed >> 10) % 40) << 12);
        wr(0xa0, (seed >> 16) % 48 | ((seed >> 22) % 40) << 12);
        PtVsaDisplay d;
        pt_vsa100_display(&v, &d);
        if (!d.enabled || d.width != w || d.height != h)
            continue;
        int ok = pt_vsa100_rgba(&v, big, sizeof big, 4 * w), all = 1;
        for (unsigned y = 0; y < h && all; y++)
            for (unsigned x = 0; x < w && all; x++) {
                unsigned c[3];
                if (!pt_vsa100_sample(&v, x, y, y, c)) {
                    all = 0;
                    break;
                }
                const uint8_t *p = big + 4 * (y * w + x);
                if (ok && (p[0] != c[0] || p[1] != c[1] || p[2] != c[2])) {
                    fprintf(stderr, "case %u (%u, %u): rgba %u %u %u, sample %u %u %u, mode %08x\n", k, x, y, p[0], p[1],
                            p[2], c[0], c[1], c[2], m);
                    assert(!"row path differs from sample_at");
                }
            }
        assert(ok == all);
        compared += ok;
    }
    assert(compared > 500);
    printf("vsa100-overlay: row path = sample_at in %u random pictures\n", compared);
    /* The overlay inside its window goes row by row as well (overlay_rows): every filter, texel format, scale and
     * offset, the dither's phase and thresholds, both CLUT banks and the bypass, tiles, summing with the desktop, the
     * chroma key, texels at the end of the memory - the same picture as sample_at, or none where it gives none. */
    unsigned inside = 0, boxed = 0, refused = 0, lines = 0, halves = 0;
    for (unsigned a = 0; a < 0x90000; a++) {
        seed = seed * 1103515245u + 12345u;
        ram[a] = (uint8_t)(seed >> 16);
    }
    for (unsigned k = 0; k < 6000; k++) {
        uint32_t r[6];
        for (unsigned i = 0; i < 6; i++) {
            seed = seed * 1103515245u + 12345u;
            r[i] = seed >> 4;
        }
        uint32_t m = 1u | 256 | (r[0] & ((3u << 16) | (7u << 21) | (1u << 11) | (1u << 13) | (1u << 25) | (1u << 26))) |
                     (r[0] % 3 ? 0 : 128 | (3u << 18)) | (r[0] % 5 ? 0 : 1u << 14) | (r[0] % 7 ? 0 : 1u << 15) |
                     (r[0] % 11 ? 0 : 32) | (r[0] % 13 ? 0 : 1u << 9) | (r[0] % 17 ? 0 : 4) |
                     (r[0] % 19 ? 0 : 1u << 31);
        unsigned w = 1 + r[1] % 48, h = 1 + (r[1] >> 8) % 40;
        wr(0x5c, m);
        wr(0x98, w | h << 12);
        wr(0xe8, 200 | (16 + (r[1] >> 16) % 300) << 16);
        wr(0xe4, 0x80000);
        swap_to(k % 50 ? r[2] % 0x40000 : PT_VSA_RAM - 2000 - r[2] % 3000);
        wr(0x9c, (r[3] % 12) | (r[3] >> 4) % 10 << 12 | (r[3] >> 8 & 15) << 24);
        wr(0xa0, (r[3] >> 12) % 48 | ((r[3] >> 18) % 40) << 12);
        wr(0xa4, r[4] & 0xfffff);
        wr(0xac, r[4] >> 8 & 0xfffff);
        wr(0xa8, k % 3 ? 0 : r[5] & 0x7ffff);
        wr(0xe0, k % 4 ? 0 : r[5] >> 6 & 0x7ffff);
        wr(0x58, r[2] >> 7 & 0x3f3f3f);
        wr(0x8c, 0x202020);
        wr(0x90, 0xa0a0a0);
        v.pci[0x80 / 4] = (v.pci[0x80 / 4] & ~8u) | (k % 6 ? 0 : 8);
        v.preview_filter4 = r[5] >> 27 & 1;
        PtVsaDisplay d;
        pt_vsa100_display(&v, &d);
        if (!d.enabled || d.width != w || d.height != h)
            continue;
        int ok = pt_vsa100_rgba(&v, big, sizeof big, 4 * w), all = 1;
        for (unsigned y = 0; y < h && all; y++)
            for (unsigned x = 0; x < w && all; x++) {
                unsigned c[3];
                if (!pt_vsa100_sample(&v, x, y, y, c)) {
                    all = 0;
                    break;
                }
                for (unsigned i = 0; i < 3; i++)
                    c[i] = c[i] > 255 ? 255 : c[i];
                const uint8_t *p = big + 4 * (y * w + x);
                if (ok && (p[0] != c[0] || p[1] != c[1] || p[2] != c[2])) {
                    fprintf(stderr, "case %u (%u, %u): rgba %u %u %u, sample %u %u %u, mode %08x\n", k, x, y, p[0],
                            p[1], p[2], c[0], c[1], c[2], m);
                    assert(!"the overlay's row path differs from sample_at");
                }
            }
        assert(ok == all);
        inside += ok, boxed += ok && (m >> 16 & 3) == 1, refused += !ok;
        /* pt_vsa100_line: a line is its pixels through pt_vsa100_sample, or none where one of them is none - a line
         * of this picture, and the line of a chip whose memory holds every other line (line y in row y / 2). */
        for (unsigned half = 0; half < 2; half++)
            for (unsigned y = 0; y < h; y++) {
                unsigned line[48][3], wider[49][3], row = half ? y / 2 : y;
                int got = pt_vsa100_line(&v, row, y, w, line), want = 1;
                /* a pixel, a row of the memory, a line of the screen outside the picture */
                assert(!pt_vsa100_line(&v, row, y, w + 1, wider) && !pt_vsa100_line(&v, h, y, w, wider) &&
                       !pt_vsa100_line(&v, row, h, w, wider));
                for (unsigned x = 0; x < w && want; x++) {
                    unsigned c[3];
                    want = pt_vsa100_sample(&v, x, row, y, c);
                    assert(!want || !got || !memcmp(c, line[x], sizeof c));
                }
                assert(got == want);
                lines += (unsigned)got;
                for (unsigned x = 0; x < w && got && row != y; x++) /* the overlay's texels from the row */
                    halves += line[x][0] || line[x][1] || line[x][2];
            }
    }
    v.pci[0x80 / 4] &= ~8u;
    v.preview_filter4 = 0;
    printf("vsa100-overlay: overlay rows = sample_at in %u random pictures (%u through the box filter), %u refused\n",
           inside, boxed, refused);
    assert(inside > 2000 && boxed > 500 && refused > 300);
    printf("vsa100-overlay: lines = their pixels in %u lines; %u lit pixels in lines of every other row\n", lines,
           halves);
    assert(lines > 50000 && halves > 5000);
    puts("vsa100-overlay: pass");
}
