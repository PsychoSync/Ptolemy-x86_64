/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The linear frame buffer past the installed 32 MiB: reads and writes wrap instead of failing the bus cycle. */
#include "pt_vsa100.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static PtVsa100 card;
static uint8_t memory[PT_VSA_RAM];
static uint32_t rd(unsigned a) {
    uint32_t x = 0;
    assert(pt_vsa100_mmio(&card, 1, a, 4, 0, &x) == 1);
    return x;
}
static void put(unsigned a, uint32_t x) {
    assert(pt_vsa100_mmio(&card, 1, a, 4, 1, &x) == 1);
}
/* A scanline occupies 8 KiB of aperture, but only 10 or 20 tile columns in RAM.
 * Check physical storage, not a round trip through the same address decoder. */
static void tiled_surface(unsigned bytes, unsigned start, unsigned alias) {
    unsigned tiles = 640 * bytes / 128;
    uint32_t decode = 0x15;
    assert(pt_vsa100_config(&card, 0x48, 1, 1, &decode) == 1);
    card.tile_ctrl = (start >> 12) | (3u << 13) | tiles << 16;
    card.io[0x14 / 4] = (1u << 22) | (2u << 20);
    memset(memory, 0, sizeof memory);
    for (unsigned image = 0; image < 3; image++) {
        for (unsigned y = 0; y < 480; y++) {
            for (unsigned x = 0; x < 640; x += 31) {
                unsigned a = start + (480 * image + y) * 8192 + bytes * x;
                unsigned pixel = start + image * 480 * 640 * bytes +
                    4096 * (y / 32 * tiles + x * bytes / 128) + y % 32 * 128 + x * bytes % 128;
                unsigned data = 0x50200100 + image * 1000 + x + y;
                uint32_t word = 0;
                assert(pt_vsa100_mmio(&card, 1, alias + a, bytes, 1, &data) == 1);
                for (unsigned k = 0; k < bytes; k++)
                    assert(memory[pixel + k] == (uint8_t)(data >> (8 * (bytes - 1 - k))));
                assert(pt_vsa100_mmio(&card, 1, alias + a, bytes, 0, &word) == 1);
                assert(word == (bytes == 2 ? data & 65535 : data));
            }
        }
    }
    for (unsigned i = 0; i < start; i++)
        assert(!memory[i]);
}
int main(void) {
    uint32_t command = 3;
    assert(pt_vsa100_init(&card, memory, sizeof memory, NULL, 0, NULL, 0));
    assert(pt_vsa100_config(&card, 4, 4, 1, &command) == 1);
    put(16, 0x11223344);
    assert(rd(PT_VSA_RAM + 16) == 0x11223344);
    put(PT_VSA_RAM + 0xfe0704, 0x01000000);
    assert(rd(0xfe0704) == 0x01000000);
    assert(card.unknown[PT_VSA_LFB] == 0);
    tiled_surface(2, 0x01e3c000, 0x0c000000);
    tiled_surface(4, 0x01c7a000, 0x04000000);
    puts("VSA LFB: high tiled 16/32-bit apertures reach both color surfaces and depth");
    puts("VSA LFB: addresses past the installed 32 MiB wrap, no refused cycle");
}
