/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The display NDRV's mode switch and colour table (hypercall ops 3 and 4) reach the scanout: geometry,
 * rows of whole 256 bytes as Tiger's ATI driver draws them (the boot mode keeps its own), depth (16 bits published as 1555), the framebuffer's aperture and its byte
 * lanes, palette; bad requests are refused and change nothing. 8-bit pixels written through the returned aperture after
 * Tiger's driver sets SURFACE_CNTL 0x00200001 (observed after every switch) reach the scanout in order; 16-bit ones land
 * little-endian, as its GPU writes them, and the scanout reads them so. */
#include "frontend.h"
#include "pt_gpu_memory.h"
#include <string.h>
#include <assert.h>
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
static uint8_t out[1u << 23];
static void scanout(PtRadeon *d, uint32_t ew, uint32_t eh, uint32_t ebpp, uint32_t eline, unsigned swap) {
    uint32_t w, h, bpp, line;
    assert(optics_frontend_scanout(d, out, sizeof out, &w, &h, &bpp, &line));
    assert(w == ew && h == eh && bpp == ebpp && line == eline && optics_frontend_cpu_view_xor(d) == swap);
}
static void frame(PtRadeon *d, uint64_t ns, uint32_t w, uint32_t bpp) {
    PtRadeonFrame f;
    pt_radeon_service(d, ns);
    assert(pt_radeon_frame_acquire(d, &f));
    assert(f.width == w && f.bpp == bpp && (bpp == 8 || !f.big_endian));
    if (bpp == 8)
        assert(f.palette[254][0] == 0x12 && f.palette[254][2] == 0x56 && f.palette[255][1] == 0xcd);
    pt_radeon_frame_release(d, &f);
}
static void mmio(PtRadeon *d, unsigned a, uint32_t v) {
    uint8_t b[4];
    for (unsigned i = 0; i < 4; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    assert(!pt_radeon_mmio(d, a, b, 4, 1));
}
static uint32_t read32(PtRadeon *d, unsigned a) {
    uint32_t v;
    assert(!pt_radeon_mmio(d, a, (uint8_t *)&v, 4, 0));
    return v;
}
static void modes(unsigned mib) {
    static uint8_t ram[4096];
    PtRadeonConfig c = {.ram = {ram, sizeof ram, NULL}, .width = 1000, .height = 700, .vram_mb = mib};
    PtRadeon *d;
    assert(!pt_radeon_create(&d, &c));
    scanout(d, 1000, 700, 32, 4000, 3); /* boot console */
    uint8_t at[4];
    assert(!pt_radeon_mmio(d, 0x224, at, 4, 0) && (at[0] | at[1] << 8 | at[2] << 16) == 0x8000); /* not VRAM 0 (u495) */
    uint32_t fb = 1;
    PtGpuMemory mem;
    assert(pt_gpu_memory(mib, &mem));
    const uint32_t ap1 = mem.vram;
    assert(mem.aperture == ap1 * 2 && mem.base % mem.aperture == 0 &&
           (uint64_t)mem.base + mem.aperture <= 0xd0000000ull);
    mmio(d, 0x148, ((mem.base + ap1 - 1) & 0xffff0000) | (mem.base >> 16));
    assert(read32(d, 0x100) == mem.base && read32(d, 0x104) == mem.base + ap1 && read32(d, 0x108) == ap1);
    printf("VRAM=%u AP0=%08x AP1=%08x MEMSIZE=%u MiB\n", ap1 >> 20, mem.base, mem.base+ap1, read32(d, 0xf8) >> 20);
    /* The second CPU aperture can be in a different 256 MiB segment. Check
     * both ends including lane reversal, and prevent wrapping past BAR0. */
    mmio(d, 0x0b00, 0x00200001);
    for (uint32_t off = 0; off < ap1; off += ap1 - 4) {
        uint8_t rev[4], value[] = {1, 2, 3, 4};
        assert(!pt_radeon_vram(d, ap1 + off, value, 4, 1));
        assert(!pt_radeon_vram(d, off, rev, 4, 0) && !memcmp(rev, "\4\3\2\1", 4));
    }
    assert(pt_radeon_vram(d, 2 * ap1, at, 4, 0) == EFAULT);
    assert(pt_radeon_vram(d, 2 * ap1 - 2, at, 4, 1) == EFAULT);
    assert(!pt_radeon_display_mode(d, 800, 600, 8, &fb) && fb == ap1 + 0x8000);
    scanout(d, 800, 600, 8, 1024, 0);
    mmio(d, 0x0b00, 0x00200001);
    assert(!pt_radeon_vram(d, fb + 1024, (uint8_t *)"\x01\x02\x03\x04", 4, 1));
    scanout(d, 800, 600, 8, 1024, 0);
    assert(out[800] == 1 && out[801] == 2 && out[802] == 3 && out[803] == 4);
    const uint32_t rgb[2] = {0x123456, 0xabcdef};
    assert(!pt_radeon_palette(d, 254, 2, rgb));
    frame(d, 20000000, 800, 8);
    assert(!pt_radeon_display_mode(d, 640, 480, 16, &fb) && fb == ap1 + 0x8000);
    scanout(d, 640, 480, 16, 1280, 1);
    frame(d, 40000000, 640, 15);
    mmio(d, 0x0b00, 0x00200001);
    assert(!pt_radeon_vram(d, fb + 1280, (uint8_t *)"\x80\x01", 2, 1)); /* a 1555 pixel, big-endian */
    scanout(d, 640, 480, 16, 1280, 1);
    assert(out[1280] == 0x01 && out[1281] == 0x80);
    frame(d, 50000000, 640, 15);
    assert(!pt_radeon_display_mode(d, 1000, 700, 16, NULL));
    scanout(d, 1000, 700, 16, 2048, 1);
    assert(!pt_radeon_display_mode(d, 1472, 924, 16, NULL));
    scanout(d, 1472, 924, 16, 3072, 1); /* Tiger draws with 3072, not 2944 */
    assert(!pt_radeon_display_mode(d, 1000, 700, 32, &fb) && fb == 0x8000);
    scanout(d, 1000, 700, 32, 4000, 3);
    frame(d, 60000000, 1000, 32);
    assert(!pt_radeon_display_mode(d, 640, 480, 16 | 0x100, &fb) && fb == 0x8000); /* one aperture (Mac OS X 10.1) */
    scanout(d, 640, 480, 16, 1280, 1);
    assert(!pt_radeon_vram(d, fb + 1280, (uint8_t *)"\x80\x01", 2, 1));
    scanout(d, 640, 480, 16, 1280, 1);
    assert(out[1280] == 0x01 && out[1281] == 0x80);
    assert(!pt_radeon_display_mode(d, 1000, 700, 32 | 0x100, &fb) && fb == 0x8000);
    scanout(d, 1000, 700, 32, 4000, 3);
    assert(pt_radeon_display_mode(d, 1000, 700, 0, NULL) == EINVAL &&
           pt_radeon_display_mode(d, 1000, 700, 24, NULL) == EINVAL &&
           pt_radeon_display_mode(d, 1004, 700, 32, NULL) == EINVAL &&
           pt_radeon_display_mode(d, 4104, 700, 8, NULL) == EINVAL /* wider than the R300 CRTC */ && pt_radeon_palette(d, 255, 2, rgb) == EINVAL);
    scanout(d, 1000, 700, 32, 4000, 3);
    pt_radeon_close(d);
}
int main(void) {
    modes(0);
    modes(64);
    modes(128);
    modes(256);
    puts("PASS: display modes 8/16/32 bpp, pitch, framebuffer aperture and swap (also all in aperture 0), colour table; bad requests refused");
    return 0;
}
