/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Napalm r1.13 §§7.2–7.3, §18.3. Oracles use bytes and pixel-level truth tables. */
#include "pt_vsa100.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static PtVsa100 card;
static uint8_t ram[PT_VSA_RAM];
static unsigned random_state = 0x55442986;
static unsigned random_word(void) {
    random_state = random_state * 1664525 + 1013904223;
    return random_state >> 8;
}
static uint32_t xy(unsigned x, unsigned y) {
    return x | (y << 16);
}
static void write_reg(unsigned a, uint32_t w) {
    assert(pt_vsa100_mmio(&card, 0, 0x100000 + a, 4, 1, &w) == 1);
}
static uint32_t read_reg(unsigned a) {
    uint32_t x = 0;
    assert(pt_vsa100_mmio(&card, 0, 0x100000 + a, 4, 0, &x) == 1);
    return x;
}
static void fresh(unsigned sf, unsigned df, unsigned stride) {
    uint32_t pci = 2;
    assert(pt_vsa100_init(&card, ram, sizeof ram, NULL, 0, NULL, 0) == 1);
    assert(pt_vsa100_config(&card, 4, 4, 1, &pci) == 1);
    memset(ram, 0, 32768);
    write_reg(0xc, xy(256, 128));
    write_reg(0x14, df << 16 | stride);
    write_reg(0x54, sf << 16 | stride);
    write_reg(0x34, 8192);
    write_reg(0x68, xy(1, 1));
}
static unsigned truth(unsigned op, unsigned p, unsigned s, unsigned d) {
    unsigned out = 0;
    for (unsigned bit = 0; bit < 8; bit++) {
        unsigned i = ((p >> bit & 1) << 2) | ((s >> bit & 1) << 1) | (d >> bit & 1);
        out |= (op >> i & 1) << bit;
    }
    return out;
}
static void rops(void) {
    fresh(1, 1, 32);
    for (unsigned op = 0; op < 256; op++) {
        unsigned p = 0xf0, s = 0xcc, d = 0xaa;
        write_reg(0x100, p);
        ram[8192] = s;
        ram[0] = d;
        write_reg(0x70, (op << 24) | 257);
        assert(ram[0] == op); /* Eight bit positions exhaust P,S,D in binary order. */
        for (unsigned k = 0; k < 8; k++) {
            p = random_word() & 255;
            s = random_word() & 255;
            d = random_word() & 255;
            write_reg(0x44, p);
            ram[8192] = s;
            ram[0] = d;
            write_reg(0x80, 0);
            assert(ram[0] == truth(op, p, s, d));
        }
    }
}
static void keys_patterns(void) {
    fresh(1, 1, 32);
    write_reg(0x18, 100);
    write_reg(0x1c, 102);
    write_reg(0x20, 70);
    write_reg(0x24, 72);
    write_reg(0x38, 3);
    write_reg(0x30, 0x00ffaacc);
    write_reg(0x70, 1);
    for (unsigned i = 0; i < 4; i++) {
        unsigned s = i & 2 ? 102 : 103, d = i & 1 ? 70 : 69;
        ram[8192] = s;
        ram[0] = d;
        write_reg(0x80, 0);
        assert(ram[0] == (i == 0 ? 0 : i == 1 ? s : i == 2 ? d : 255));
    }
    fresh(0, 1, 32);
    write_reg(0x44, 0x810512aa);
    assert(read_reg(0x100) == 0x810512aa);
    write_reg(0x104, 0x307409cc);
    assert(read_reg(0x48) == 0x307409cc);
    write_reg(0x64, 11);
    write_reg(0x60, 24);
    write_reg(0x68, xy(8, 8));
    write_reg(0x70, 0xf0012105);
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            static const uint8_t mask[] = {0xaa, 0x12, 0x05, 0x81, 0xcc, 0x09, 0x74, 0x30};
            assert(ram[y * 32 + x] == ((mask[y] & (128u >> x)) ? 11 : 0));
        }
    fresh(1, 1, 32);
    write_reg(0x4c, xy(2, 1));
    write_reg(0x50, xy(6, 3));
    write_reg(0x64, 33);
    write_reg(0x68, xy(8, 4));
    write_reg(0x70, 0xcc800c05);
    write_reg(0x80, 0);
    assert(read_reg(0x6c) == xy(8, 4));
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 8; x++)
            assert(ram[y * 32 + x] == (x >= 2 && x < 6 && y >= 1 && y < 3 ? 33 : 0));
}
static void images(void) {
    for (unsigned trial = 0; trial < 150; trial++) {
        unsigned w = 1 + random_word() % 13, h = 1 + random_word() % 9, sx = random_word() % 8, sy = random_word() % 6;
        unsigned x = random_word() % 12, y = random_word() % 8;
        fresh(1, 1, 32);
        uint8_t want[1024];
        for (unsigned i = 0; i < 1024; i++)
            ram[8192 + i] = random_word();
        memset(want, 0, sizeof want);
        unsigned sw = w * 2, sh = h * 2;
        write_reg(0x68, xy(w, h));
        write_reg(0x58, xy(sw, sh));
        write_reg(0x6c, xy(x, y));
        write_reg(0x70, 0xcc000002);
        write_reg(0x8c, xy(sx, sy));
        for (unsigned j = 0; j < h; j++)
            for (unsigned i = 0; i < w; i++)
                want[(j + y) * 32 + i + x] = ram[8192 + (sy + 2 * j) * 32 + sx + 2 * i];
        assert(!memcmp(ram, want, sizeof want));
        fresh(1, 1, 32);
        for (unsigned i = 0; i < 1024; i++)
            ram[i] = random_word();
        memcpy(want, ram, 1024);
        write_reg(0x34, 0);
        for (unsigned j = 0; j < h; j++)
            memmove(want + (y + j) * 32 + x + 1, want + (y + j) * 32 + x, w);
        write_reg(0x68, xy(w, h));
        write_reg(0x6c, xy(x + w, y));
        write_reg(0x70, 0xcc004001);
        write_reg(0x80, xy(x + w - 1, y));
        assert(!memcmp(ram, want, 1024));
    }
    fresh(3, 5, 8);
    ram[8192] = 0xe0;
    ram[8193] = 7;
    write_reg(0x70, 0xcc000101);
    assert(!memcmp(ram, (uint8_t[]){0, 255, 0, 0}, 4));
    fresh(5, 3, 8);
    ram[8194] = 255;
    write_reg(0x70, 0xcc000101);
    assert(ram[0] == 0 && ram[1] == 0xf8);
    fresh(1, 4, 2);
    write_reg(0x10, 0x80000000);
    write_reg(0x64, 0xa1b2c3);
    write_reg(0x70, 0xcc000005);
    write_reg(0x80, xy(42, 1));
    assert(ram[128 + 126] == 0xc3 && ram[128 + 127] == 0xb2 && ram[4096 + 128] == 0xa1);
}
static void host(void) {
    /* §7.3.3.1: packed spans share a launch word, MSB-first monochrome pixels. */
    fresh(0, 1, 32);
    write_reg(0x54, 1u << 22);
    write_reg(0x68, xy(9, 3));
    write_reg(0x64, 0xa1);
    write_reg(0x60, 0x31);
    write_reg(0x70, 0xcc000003);
    write_reg(0x80, 0x80c00087);
    write_reg(0x84, 0x000000ff);
    const uint8_t raw[] = {0x87, 0, 0xc0, 0x80, 0xff, 0};
    for (unsigned y = 0; y < 3; y++)
        for (unsigned x = 0; x < 9; x++)
            assert(ram[y * 32 + x] == ((raw[y * 2 + x / 8] >> (7 - (x & 7)) & 1) ? 0xa1 : 0x31));
    for (unsigned swizzle = 0; swizzle < 4; swizzle++) {
        fresh(1, 1, 32);
        write_reg(0x54, 1u << 16 | swizzle << 20 | 1u << 22);
        write_reg(0x68, xy(4, 1));
        write_reg(0x70, 0xcc000003);
        write_reg(0x80, 0x40302010);
        for (unsigned i = 0; i < 4; i++)
            assert(ram[i] == 16 * (1 + (i ^ (swizzle & 1 ? 3 : 0) ^ (swizzle & 2 ? 2 : 0))));
    }
    for (unsigned trial = 0; trial < 100; trial++) {
        unsigned sw = 1 + random_word() % 10, w = 2 * sw, h = 1 + random_word() % 4;
        uint8_t src[64] = {0};
        for (unsigned i = 0; i < sw * h; i++)
            src[i] = random_word();
        fresh(1, 1, 32);
        write_reg(0x54, 1u << 16 | 1u << 22);
        write_reg(0x58, xy(sw, 1));
        write_reg(0x68, xy(w, h));
        write_reg(0x70, 0xcc000004);
        for (unsigned i = 0; i < sw * h; i += 4) {
            uint32_t data = 0;
            for (unsigned j = 0; j < 4; j++)
                data |= (uint32_t)src[i + j] << (j * 8);
            write_reg(0x80, data);
        }
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++)
                assert(ram[y * 32 + x] == src[y * sw + x / 2]);
    }
    fresh(4, 4, 32);
    write_reg(0x54, 4u << 16 | 1u << 22);
    write_reg(0x5c, 1);
    write_reg(0x68, xy(2, 1));
    write_reg(0x70, 0xcc000003);
    write_reg(0x80, 0x332211ff);
    write_reg(0x80, 0xff665544);
    assert(!memcmp(ram, (uint8_t[]){0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 6));
}
/* Chapter 7: srcXY selects the first pixel, packing determines subsequent row starts. */
static void host_row_offset(void) {
    uint8_t stream[64];
    for (unsigned i = 0; i < sizeof stream; i++)
        stream[i] = (uint8_t)(17 + 151 * i);
    for (unsigned sf = 0; sf <= 1; sf++)
        for (unsigned pack = 0; pack <= 3; pack++)
            for (unsigned offset = 0; offset < (sf ? 4u : 32u); offset++)
                for (unsigned width = 1; width <= 9; width++) {
                    unsigned bits = sf ? 8 : 1, origin = sf ? offset * 8 : offset;
                    unsigned align = pack ? 1u << (pack - 1) : 1;
                    /* Unpacked: the stride register, here the span's bytes plus 0-3 bytes of padding. */
                    unsigned stride = ((width * bits + 7) / 8 + align - 1) & ~(align - 1);
                    if (!pack)
                        stride += width % 4;
                    fresh(sf, 1, 32);
                    write_reg(0x54, sf << 16 | pack << 22 | (pack ? 0 : stride));
                    write_reg(0x5c, offset);
                    write_reg(0x60, 0x33);
                    write_reg(0x64, 0xcc);
                    write_reg(0x68, xy(width, 3));
                    write_reg(0x70, 0xcc000003);
                    for (unsigned at = 0; at * 8 < origin + 16 * stride + width * bits; at += 4) {
                        uint32_t word = stream[at] | (uint32_t)stream[at + 1] << 8 |
                                        (uint32_t)stream[at + 2] << 16 | (uint32_t)stream[at + 3] << 24;
                        write_reg(0x80, word);
                    }
                    for (unsigned y = 0; y < 3; y++)
                        for (unsigned x = 0; x <= width; x++) {
                            unsigned bit = origin + y * stride * 8 + x * bits;
                            unsigned v = stream[bit / 8];
                            unsigned expected = sf ? v : (v & (128u >> (bit & 7))) ? 0xcc : 0x33;
                            assert(ram[y * 32 + x] == (x == width ? 0 : expected));
                        }
                }
}

static void shapes(void) {
    for (unsigned trial = 0; trial < 120; trial++) {
        unsigned x = 1 + random_word() % 8, y = 1 + random_word() % 7, w = 1 + random_word() % 11,
                 h = 1 + random_word() % 9;
        fresh(1, 1, 32);
        write_reg(0x64, 85);
        write_reg(0x5c, xy(x, y));
        write_reg(0x70, 0xcc000006);
        write_reg(0x80, xy(x + w, y));
        for (unsigned i = 0; i < 32; i++)
            assert(ram[y * 32 + i] == (i >= x && i <= x + w ? 85 : 0));
        write_reg(0x70, 0xcc000007);
        write_reg(0x80, xy(x + w, y + h));
        assert(!ram[(y + h) * 32 + x + w]);
        for (unsigned i = y; i < y + h; i++)
            assert(ram[i * 32 + x + w] == 85);
        fresh(1, 1, 32);
        write_reg(0x64, 254);
        write_reg(0x5c, xy(x, y));
        write_reg(0x6c, xy(x + w, y));
        write_reg(0x70, 0xcc000008);
        write_reg(0x80, xy(x, y + h));
        write_reg(0x80, xy(x + w, y + h));
        for (unsigned j = 0; j < 20; j++)
            for (unsigned i = 0; i < 28; i++)
                assert(ram[j * 32 + i] == (i >= x && i < x + w && j >= y && j < y + h ? 254 : 0));
    }
    fresh(1, 1, 32);
    write_reg(0x64, 7);
    write_reg(0x60, 3);
    write_reg(0x3c, 1);
    write_reg(0x40, 1u << 8 | 1);
    write_reg(0x70, 0xcc001006);
    write_reg(0x80, xy(6, 0));
    assert(!memcmp(ram, (uint8_t[]){7, 7, 3, 3, 7, 7, 3}, 7));
}
static void state(void) {
    fresh(1, 1, 32);
    for (unsigned a = 8; a <= 0x6c; a += 4) {
        uint32_t w = 0xfedca500 | a;
        write_reg(a, w);
        assert(read_reg(a) == w);
    }
    write_reg(0x70, 0x100); /* NOP. */
    uint32_t val = 0;
    assert(pt_vsa100_2d(&card, 0x74, 4, 1, &val) == 0);
    assert(pt_vsa100_2d(&card, 0x80, 4, 0, &val) == -2);
}
static void dram_ports(void) {
    uint32_t val = 3;
    assert(pt_vsa100_config(&card, 4, 4, 1, &val) == PT_VSA_OK);
    write_reg(0x64, 0x3456);
    val = 0xbeefc123;
    assert(pt_vsa100_mmio(&card, 0, 0x34, 4, 1, &val) == PT_VSA_OK);
    val = 0x10d;
    assert(pt_vsa100_io(&card, 0x30, 4, 1, &val) == PT_VSA_OK);
    assert(card.dram_mode == 0x0123 && read_reg(0x64) == 0x3456);
    write_reg(0x70, 0x10d);
    assert(card.dram_mode == 0x3456);
    val = 0x0d;
    assert(pt_vsa100_mmio(&card, 0, 0x30, 4, 1, &val) == PT_VSA_OK);
    assert(card.dram_mode == 0x3456);
    write_reg(0x80, 0);
    assert(card.dram_mode == 0x0123);
    val = 0x10e;
    assert(pt_vsa100_io(&card, 0x30, 4, 1, &val) == PT_VSA_REJECT);
}

static uint32_t get_pixel(unsigned addr, unsigned n) {
    uint32_t p = 0;
    for (unsigned i = 0; i < n; i++)
        p |= (uint32_t)ram[addr + i] << (8 * i);
    return p;
}
static void yuv_blits(void) {
    /* Independent vectors: the two intensities in each pair share U and V. */
    static const uint8_t source[][8] = {{81, 90, 145, 240, 41, 240, 210, 110}, {90, 81, 240, 145, 240, 41, 110, 210}};
    static const uint32_t rgb[] = {0xfe0000, 0xff4a49, 0x0000ff, 0xc5c5ff};
    static const uint32_t rgb565[] = {0xf800, 0xfa49, 0x001f, 0xc63f};
    for (unsigned order = 0; order < 2; order++) {
        unsigned sf = order + 8;
        for (unsigned df = 3; df <= 5; df++) {
            fresh(sf, df, 32);
            memcpy(ram + 8192, source[order], 8);
            memset(ram, 0x77, 32);
            write_reg(0x5c, xy(1, 0));
            write_reg(0x68, xy(3, 1));
            write_reg(0x70, 0xcc000101);
            unsigned n = df - 1;
            for (unsigned i = 0; i < 3; i++)
                assert(get_pixel(i * n, n) == (df == 3 ? rgb565[i + 1] : rgb[i + 1]));
            assert(ram[3 * n] == 0x77);
        }
        /* Last pair of a tiled row followed by the first pair of the next tile. */
        fresh(sf, 5, 32);
        write_reg(0x34, 0x80002000);
        write_reg(0x54, sf << 16 | 2);
        memcpy(ram + 8192 + 31 * 128 + 124, source[order], 4);
        memcpy(ram + 12288 + 31 * 128, source[order] + 4, 4);
        write_reg(0x58, xy(4, 1));
        write_reg(0x68, xy(8, 2));
        write_reg(0x5c, xy(62, 31));
        write_reg(0x70, 0xcc000102);
        for (unsigned i = 0; i < 16; i++)
            assert(get_pixel(4 * i, 4) == rgb[(i % 8) / 2]);
        for (unsigned swap = 0; swap < 4; swap++) {
            fresh(sf, 5, 32);
            write_reg(0x54, sf << 16 | swap << 20 | 3u << 22);
            write_reg(0x58, xy(3, 1));
            write_reg(0x68, xy(6, 2));
            write_reg(0x70, 0xcc000004);
            /* The caller supplies both rows. The fourth Y in each row is padding. */
            for (unsigned line = 0; line < 2; line++)
                for (unsigned j = 0; j < 2; j++) {
                    uint32_t word = 0;
                    for (unsigned k = 0; k < 4; k++)
                        word |= (uint32_t)source[order][4 * j + (k ^ (swap & 1 ? 3u : 0) ^ (swap & 2 ? 2u : 0))]
                                << (8 * k);
                    write_reg(0x80, word);
                }
            for (unsigned y = 0; y < 2; y++)
                for (unsigned x = 0; x < 6; x++)
                    assert(get_pixel(y * 32 + 4 * x, 4) == rgb[x / 2]);
        }
    }
    /* Unpacked host rows can end after one displayed Y; the whole port word carries U/V (stride: one word). */
    fresh(8, 4, 32);
    write_reg(0x54, 8u << 16 | 4);
    write_reg(0x68, xy(1, 2));
    write_reg(0x70, 0xcc000003);
    write_reg(0x80, 0x80eb8010);
    write_reg(0x80, 0x801080eb);
    assert(get_pixel(0, 3) == 0 && get_pixel(32, 3) == 0xffffff);
    uint32_t launch = 0xcc000101;
    fresh(8, 5, 32);
    write_reg(0x34, 8194);
    ram[0] = 0xfa;
    assert(pt_vsa100_2d(&card, 0x70, 4, 1, &launch) == PT_VSA_REJECT && ram[0] == 0xfa);
    write_reg(0x34, 8192);
    write_reg(0x54, 8u << 16 | 6);
    assert(pt_vsa100_2d(&card, 0x70, 4, 1, &launch) == PT_VSA_REJECT && ram[0] == 0xfa);
    fresh(8, 5, 32);
    write_reg(0x54, 8u << 16 | 1u << 22);
    write_reg(0x68, xy(3, 1));
    write_reg(0x70, 0xcc000003);
    assert(pt_vsa100_2d(&card, 0x80, 4, 1, &launch) == PT_VSA_REJECT && ram[0] == 0);
}
static void preserve_1555(void) {
    fresh(3, 3, 32);
    write_reg(0x38, 1u << 28);
    write_reg(0x68, xy(2, 1));
    ram[1] = 0x80;
    ram[8192] = 0x55;
    ram[8194] = 0x77;
    ram[8195] = 0x80;
    write_reg(0x70, 0xcc000101);
    assert(get_pixel(0, 2) == 0x8055 && get_pixel(2, 2) == 0x0077);
    write_reg(0x70, 0x55000105); /* NOT destination, including bit 15 before the mask. */
    assert(get_pixel(0, 2) == 0xffaa && get_pixel(2, 2) == 0x7f88);
    write_reg(0x64, 0x1f);
    write_reg(0x70, 0xcc000006);
    write_reg(0x80, xy(1, 0));
    assert(get_pixel(0, 2) == 0x801f && get_pixel(2, 2) == 0x001f);
    write_reg(0x38, 0);
    write_reg(0x6c, xy(0, 0));
    write_reg(0x70, 0xcc000105);
    assert(get_pixel(0, 2) == 0x001f && get_pixel(2, 2) == 0x001f);
    fresh(5, 3, 32);
    write_reg(0x38, 1u << 28);
    uint32_t copy = 0xcc000101;
    assert(pt_vsa100_2d(&card, 0x70, 4, 1, &copy) == PT_VSA_REJECT);
}
/* u758zzj4 CB: the Mac driver's blit 33 rows above the screen, its registers as the FIFO gave them (y 0xfdf). */
static void above_screen(void) {
    fresh(0, 5, 4096);
    memset(ram + 0x1cfdf80, 0xff, 22 * 64); /* the mono source: every bit the foreground */
    memset(ram + 0x0cdf000, 0x5a, 4096);
    write_reg(0x10, 0x01d00000);
    write_reg(0x14, 0x00051000);
    write_reg(0x34, 0x01cfdf80);
    write_reg(0x54, 0x00000016);
    write_reg(0x4c, 0x4fdf03b0);
    write_reg(0x50, 0x4feb03f3);
    write_reg(0x5c, 0x0030008f);
    write_reg(0x60, 0);
    write_reg(0x64, 0x00ffffff);
    write_reg(0x68, 0x000c000b);
    write_reg(0x6c, 0x4fdf03b1);
    write_reg(0x70, 0xcc810101);
    for (unsigned row = 0; row < 12; row++)
        for (unsigned x = 945; x < 956; x++)
            assert(ram[0x1cdf000 + row * 4096 + x * 4] == 0xff && ram[0x1cdf000 + row * 4096 + x * 4 + 3] == 0);
    assert(ram[0x1cdf000 + 944 * 4] == 0 && ram[0x1cdf000 + 956 * 4] == 0 && ram[0x1cdf000 + 12 * 4096 + 945 * 4] == 0);
    assert(ram[0x0cdf000 + 945 * 4] == 0x5a); /* not the other half */
}
int main(void) {
    fresh(1, 1, 32);
    write_reg(0x64, 0x31);
    write_reg(0x38, 4);
    uint32_t fill = 0xcc000105;
    pt_vsa100_boot_display(&card); /* the display on: a fill that waits for the retrace (commandExtra bit 2) waits */
    assert(pt_vsa100_mmio(&card, 0, 0x100070, 4, 1, &fill) == PT_VSA_WAIT);
    assert(ram[0] == 0);
    card.retraces++;
    assert(pt_vsa100_mmio(&card, 0, 0x100070, 4, 1, &fill) == PT_VSA_OK);
    assert(ram[0] == 0x31);
    write_reg(0x64, 0x47); /* the display off, no retrace will come (b6-0106): it does not wait */
    card.io[0x5c / 4] &= ~1u;
    assert(pt_vsa100_mmio(&card, 0, 0x100070, 4, 1, &fill) == PT_VSA_OK && ram[0] == 0x47);
    state();
    rops();
    keys_patterns();
    images();
    host();
    host_row_offset();
    puts("PASS host spans: 1296 transfers (packed and by the stride register) across bit offsets, strides and byte boundaries");
    shapes();
    dram_ports();
    yuv_blits();
    preserve_1555();
    above_screen();
    puts("PASS VSA-100 2D: commands 0-8, 256 ROPs, keys, patterns, host packing, clipping and VRAM");
}
