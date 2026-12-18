/* SPDX-License-Identifier: GPL-2.0-or-later */
/* End-to-end tests. Address constants and expected bytes are independent of the model. */
#define _DEFAULT_SOURCE /* glibc: MAP_ANON */
#include "pt_vsa100.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

enum {
    W = 40,
    H = 32,
    AUX = 0x8000
};
static PtVsa100 card;
static uint8_t *ram; /* whole pages: the Metal backend reads the texels from the memory in place */
/* The same scenes with the triangles in batches (pt_vsa100_gpu.h): PT_VSA_GPU=1 draws the batches on the CPU, 2 with
 * Metal. The test reads the card's memory directly: SYNC() brings the batch into it first. */
#ifdef PT_VSA_GPU
#include "pt_vsa100_gpu.h"
#define SYNC() pt_vsa100_gpu_flush(&card)
static uint64_t batched;
#else
#define SYNC() (void)0
#endif
static const char *outdir;
static uint32_t mm(unsigned a, int wr, uint32_t value) {
    int rc = pt_vsa100_mmio(&card, 0, a, 4, wr, &value);
    if (rc != 1) {
        fprintf(stderr, "MMIO %s %08x returned %d\n", wr ? "write" : "read", a, rc);
        abort();
    }
    return value;
}
static void reg(unsigned a, uint32_t w) {
    mm(0x200000 + a, 1, w);
}
static unsigned get(unsigned a) {
    return mm(0x200000 + a, 0, 0);
}
static unsigned rgba(unsigned a) {
    SYNC();
    return (uint32_t)ram[a] | (uint32_t)ram[a + 1] << 8 | (uint32_t)ram[a + 2] << 16 | (uint32_t)ram[a + 3] << 24;
}
static unsigned color(unsigned x, unsigned y) {
    return rgba((W * y + x) * 4);
}
static unsigned aux(unsigned x, unsigned y) {
    return rgba(AUX + (W * y + x) * 4);
}
static unsigned fbits(float f) {
    uint32_t n;
    memcpy(&n, &f, 4);
    return n;
}
static void fresh(void) {
#ifdef PT_VSA_GPU
    static PtVsaGpuBackend metal;
    PtVsaGpuStats stats;
    pt_vsa100_gpu_stats(&card, &stats);
    batched += stats.triangles;
    pt_vsa100_gpu_detach(&card);
    if (PT_VSA_GPU == 2 && !metal.submit)
        assert(pt_vsa100_metal(&metal));
#endif
    if (!ram)
        ram = mmap(0, PT_VSA_RAM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(ram != MAP_FAILED);
    memset(ram, 0, 0x10000);
    assert(pt_vsa100_init(&card, ram, PT_VSA_RAM, NULL, 0, NULL, 0) == 1);
#ifdef PT_VSA_GPU
    assert(pt_vsa100_gpu_attach(&card, PT_VSA_GPU == 2 ? &metal : NULL));
#endif
    uint32_t cfg = 2;
    assert(pt_vsa100_config(&card, 4, 4, 1, &cfg) == 1);
    reg(0x1e0, 0x1e0002);
    reg(0x1ec, 0);
    reg(0x1f0, W * 4);
    reg(0x1f4, AUX);
    reg(0x1f8, W * 4);
    reg(0x110, 0x201);
    reg(0x118, W);
    reg(0x11c, H);
    reg(0x104, 1u << 28);
}
static unsigned scene(const char *name) {
    uint8_t pixels[W * H * 3];
    unsigned hash = 2166136261u;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            unsigned p = color(x, y);
            for (unsigned i = 0; i < 3; i++) {
                uint8_t c = (uint8_t)(p >> (16 - i * 8));
                pixels[(y * W + x) * 3 + i] = c;
                hash = (hash ^ c) * 16777619u;
            }
        }
    if (outdir) {
        char path[1024];
        int n = snprintf(path, sizeof path, "%s/%s.ppm", outdir, name);
        assert(n > 0 && (size_t)n < sizeof path);
        FILE *fp = fopen(path, "wb");
        assert(fp);
        fprintf(fp, "P6\n%d %d\n255\n", W, H);
        assert(fwrite(pixels, 1, sizeof pixels, fp) == sizeof pixels);
        assert(fclose(fp) == 0);
    }
    printf("%s\t%08x\n", name, hash);
    return hash;
}
static void lfb(unsigned x, unsigned y, unsigned c) {
    mm(0x1000000 + (y * 2048 + x) * 4, 1, c);
}
static void triangle(void) {
    reg(0x08, 0);
    reg(0x0c, 0);
    reg(0x10, 32 * 16);
    reg(0x14, 0);
    reg(0x18, 0);
    reg(0x1c, 32 * 16);
    reg(0x80, 0);
}
static void fill(void) {
    reg(0x124, 0);
}
static void clear_test(void) {
    fresh();
    reg(0x148, 0xa1b2c3d4);
    reg(0x130, 0x00123456);
    reg(0x1e4, 0x008000ab);
    reg(0x110, 0x601);
    reg(0x118, (1u << 16) | 35);
    reg(0x11c, (2u << 16) | 31);
    fill();
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            int in = x >= 1 && x < 35 && y >= 2 && y < 31;
            assert(color(x, y) == (in ? 0xa1b2c3d4u : 0));
            assert(aux(x, y) == (in ? 0xab123456u : 0));
        }
    assert(get(0x15c) == 34 * 29);
    reg(0x1e0, 2 | (1u << 19));
    reg(0x1e4, 0);
    reg(0x110, 0x201);
    reg(0x148, 0x88556677);
    fill();
    assert(color(20, 10) == 0xa1b2c377);
    assert(aux(1, 2) == 0xab123456);
    reg(0x118, 1);
    reg(0x11c, 1);
    reg(0x148, 0xff112233);
    reg(0x1e0, 2 | (15u << 17) | (1u << 2) | (5u << 3));
    reg(0x110, 0x200 | (1u << 17));
    fill();
    assert(color(0, 5) == 0xff112233);
    assert(color(0, 0) == 0);
    reg(0x120, 1);
    assert(get(0x15c) == 0);
}
static void rotated_fill(void) {
    fresh();
    reg(0x1e0, 0x02be0004); /* Mac Glide 3, grSstWinOpenExt(AA2). */
    reg(0x210, 0x11830204);
    reg(0x108, 0x000a00c0);
    reg(0x110, 0x00000b21);
    reg(0x1ec, 0x80002000);
    reg(0x118, 4);
    reg(0x11c, 1);
    SYNC();
    memset(ram, 0x77, 8);
    memset(ram + 0x2000, 0x77, 8);
    mm(0x1c, 1, 1u << 30); /* SDRAM retains effective dithering for a FASTFILL of 1. */
    reg(0x148, 0);
    reg(0x124, 1);
    assert(!rgba(0) && !rgba(4) && !rgba(0x2000) && !rgba(0x2004));
    reg(0x148, 0xffff00ff);
    reg(0x124, 1);
    assert(rgba(0) == 0xf81ff81f && rgba(0x2000) == 0xf81ff81f);
    reg(0x148, 0xff806040);
    uint32_t command = 1;
    assert(pt_vsa100_mmio(&card, 0, 0x200124, 4, 1, &command) == PT_VSA_REJECT);
    assert(card.raster.refused_reg == 0x1e0 && rgba(0) == 0xf81ff81f && rgba(0x2000) == 0xf81ff81f);
    mm(0x1c, 1, 0); /* SGRAM disables dithering with bit 0 set. */
    reg(0x124, 1);
    assert(rgba(0) == 0x83088308 && rgba(0x2000) == 0x83088308);
    reg(0x110, 0x500); /* Depth-only fill with an intermediate color in color1. */
    reg(0x130, 0x5a5a);
    reg(0x1f4, 0x8000a000);
    reg(0x124, 0);
    assert((rgba(AUX) & 65535) == 0x5a5a && (rgba(0xa000) & 65535) == 0x5a5a);
    reg(0x1e0, (1u << 25) | (15u << 17) | 2);
    reg(0x110, 0x301);
    reg(0x124, 0);
    assert(rgba(0) == 0xff806040 && rgba(0x2000) == 0xff806040);
}
static void geometry(void) {
    fresh();
    reg(0x104, (1u << 28) | (1u << 26));
    reg(0x40, 8 * 4096);
    reg(0x64, 6 * 4096);
    reg(0x28, 29 * 4096);
    reg(0x30, 255 * 4096);
    triangle();
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            uint32_t expect = x + y < 31 ? 0xff00001du | ((x * 8 + 4) << 16) | ((y * 6 + 3) << 8) : 0;
            assert(color(x, y) == expect);
        }
    assert(get(0x25c) == 1);
    assert(get(0x14c) == 496);
    assert(get(0x15c) == 496);
    scene("gradient");
    fresh();
    reg(0x104, (1u << 28) | (1u << 26));
    reg(0x260, 3 | (1u << 16));
    reg(0x264, fbits(0));
    reg(0x268, fbits(0));
    reg(0x26c, 0xff000000);
    reg(0x2a4, 0);
    reg(0x264, fbits(32));
    reg(0x26c, 0xffc00000);
    reg(0x2a0, 0);
    reg(0x264, fbits(0));
    reg(0x268, fbits(32));
    reg(0x26c, 0xff00c000);
    reg(0x2a0, 0);
    assert(color(0, 0) == 0xff030300);
    assert(color(1, 2) == 0xff090f00);
    assert(color(31, 0) == 0);
    reg(0x264, fbits(-16));
    reg(0x268, fbits(0));
    reg(0x2a0, 0);
    assert(get(0x25c) == 2);
    reg(0x25c, 7); /* read-only counters ignore writes */
    reg(0x1fc, 0);
    assert(get(0x25c) == 2);
    reg(0x120, 2);
    assert(get(0x25c) == 0);
    /* The same strip with Glide's snap bias left in (UT, Carmageddon): the low 16 bits of 12.4 draw the same; an
     * unused Wb left uninitialised (Carmageddon) changes nothing. */
    fresh();
    reg(0x104, (1u << 28) | (1u << 26));
    reg(0x260, 3 | 8 | (1u << 16));
    reg(0x284, 0xf0f0f0f0);
    const float snap = 3 << 18;
    reg(0x264, fbits(snap));
    reg(0x268, fbits(snap));
    reg(0x26c, 0xff000000);
    reg(0x2a4, 0);
    reg(0x264, fbits(32 + snap));
    reg(0x26c, 0xffc00000);
    reg(0x2a0, 0);
    reg(0x264, fbits(snap));
    reg(0x268, fbits(32 + snap));
    reg(0x26c, 0xff00c000);
    reg(0x2a0, 0);
    assert(color(0, 0) == 0xff030300);
    assert(color(1, 2) == 0xff090f00);
    assert(color(31, 0) == 0);
    assert(get(0x25c) == 1);
    /* Two triangles share a diagonal at pixel centers and cover the square exactly once. */
    fresh();
    triangle();
    reg(0x08, 32 * 16);
    reg(0x0c, 0);
    reg(0x10, 32 * 16);
    reg(0x14, 32 * 16);
    reg(0x18, 0);
    reg(0x1c, 32 * 16);
    reg(0x80, 0);
    assert(get(0x15c) == 32 * 32);
}
static void shade(void) {
    fresh();
    reg(0x114, 0x105);
    reg(0x10c, 1 | (4u << 1) | (127u << 24));
    lfb(2, 3, 0x7f332211);
    lfb(3, 3, 0x80332211);
    assert(color(2, 3) == 0);
    assert(color(3, 3) == 0x80332211);
    assert(get(0x158) == 1);
    reg(0x10c, 0);
    reg(0x110, 0x203);
    reg(0x134, 0x203040);
    reg(0x138, 0x10506070);
    lfb(5, 4, 0xff456047);
    lfb(6, 4, 0xff195047);
    assert(color(5, 4) == 0);
    assert(color(6, 4) == 0xff195047);
    assert(get(0x150) == 1);
    reg(0x138, 0x19406070);
    lfb(7, 4, 0xff050010);
    assert(color(7, 4) == 0);
    fresh();
    reg(0x114, 0x105);
    reg(0x108, 9);
    reg(0x12c, 0xffffff);
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            unsigned a = (y * 8);
            lfb(x, y, (a << 24) | 0x283c50);
            uint32_t c = (a << 24) | ((40 + ((255 - 40) * (a + 1) >> 8)) << 16) |
                         ((60 + ((255 - 60) * (a + 1) >> 8)) << 8) | (80 + ((255 - 80) * (a + 1) >> 8));
            assert(color(x, y) == c);
        }
    scene("fog");
    reg(0x108, 1);
    reg(0x160, 0x00004000);
    reg(0x130, 0xfffffe);
    lfb(4, 3, 0xcc000000);
    assert(color(4, 3) == 0xcc404040);
    fresh();
    reg(0x114, 5);
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++)
            lfb(x, y, 0xff204080);
    reg(0x114, 0x105);
    reg(0x10c, 16 | (1u << 8) | (5u << 12) | (4u << 16));
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            unsigned a = x * 6;
            lfb(x, y, (a << 24) | 0xe00080);
            assert(color(x, y) == ((a << 24) | (((224 * (a + 1) + 32 * (256 - a)) >> 8) << 16) |
                                   (((64 * (256 - a)) >> 8) << 8) | 128));
        }
    scene("blend");
    /* An LFB write through the pipeline skips the colour combine: texture as c_other does not blacken it. */
    reg(0x10c, 0);
    reg(0x104, 1);
    lfb(1, 1, 0xff123456);
    assert(color(1, 1) == 0xff123456);
    /* An extended FBI mux takes color0 RGB with positive local and 2x output. */
    reg(0x144, 0x20102030);
    reg(0x104, 0x300);
    reg(0x208, 0x80004808);
    triangle();
    assert((color(0, 0) & 0xffffff) == 0x204060);
}
static void depth_stencil(void) {
    fresh();
    reg(0x1e4, 0x00ff0005);
    reg(0x130, 0x00ffffff);
    reg(0x110, 0x601);
    fill();
    reg(0x1e4, 0x050fff05);
    reg(0x1e8, 0x352);
    reg(0x110, 0x631);
    reg(0x114, 0x105);
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            unsigned z = (x + 2 * y) * 1024;
            reg(0x130, z);
            lfb(x, y, 0xff000000 | (x * 6 << 16) | (y * 8 << 8));
            assert(aux(x, y) == (0x06000000 | z));
        }
    scene("depth-stencil");
    reg(0x130, 0x123456);
    lfb(1, 1, 0xffffffff);
    assert(get(0x1fc) == 1);
    assert(aux(1, 1) == 0x05000c00);
    lfb(1, 1, 0xffffffff);
    assert(get(0x154) == 1);
    assert(aux(1, 1) == 0x0a000c00);
    reg(0x1e4, 0x0fff0000);
    reg(0x1e8, 0x200);
    reg(0x110, 0x201);
    reg(0x10c, 1);
    lfb(1, 1, 0);
    assert(aux(1, 1) == 0x0a000c00);
}
static void lfb_and_swap(void) {
    fresh();
    reg(0x114, 5);
    lfb(0, 0, 0x7e123456);
    assert(color(0, 0) == 0x7e123456);
    reg(0x114, 5 | (3u << 9) | (1u << 12));
    lfb(1, 0, 0x78332211);
    assert(color(1, 0) == 0x78332211);
    reg(0x114, 12);
    lfb(2, 1, 0x1234f800);
    assert((color(2, 1) & 0xffffff) == 0xff0000);
    assert(aux(2, 1) == 0x123412);
    reg(0x1f0, 0x8002);
    reg(0x114, 5);
    lfb(33, 1, 0xffc0ffee);
    assert(rgba(4096 + 128 + 4) == 0xffc0ffee);
    reg(0x1e0, 0);
    reg(0x1f0, W * 2);
    reg(0x114, 0);
    mm(0x1000000, 1, 0x07e0f800);
    assert(rgba(0) == 0x07e0f800);
    reg(0x118, 1);
    reg(0x11c, 1);
    reg(0x1f8, W * 2);
    reg(0x110, 0x631);
    reg(0x130, 65535);
    fill();
    reg(0x114, 0x105);
    reg(0x110, 0x639);
    reg(0x130, 0x8000);
    lfb(0, 0, 0xff0000ff);
    assert((rgba(AUX) & 65535) == 4096);
    assert((rgba(0) & 65535) == 31);
    reg(0x218, 0x4000);
    reg(0x250, 0x5000);
    reg(0x24c, 0);
    card.io[0x5c / 4] |= 1; /* the display on: a swap waits for its retraces */
    reg(0x128, 1024 | 3);
    assert(!(mm(0xe4, 0, 0)));
    assert((mm(0, 0, 0) >> 28 & 7) == 1);
    card.retraces++;
    pt_vsa100_swap_tick(&card);
    assert(!(mm(0xe4, 0, 0)));
    card.retraces++;
    pt_vsa100_swap_tick(&card);
    assert(mm(0xe4, 0, 0) == 0x4000);
    assert(mm(0xfc, 0, 0) == 0x5000);
    assert(get(0x258) == 2);
    assert((mm(0, 0, 0) >> 28 & 7) == 0);
    card.retraces += 8;
    reg(0x218, 0x9000);
    reg(0x24c, 0);
    reg(0x128, 1025);
    assert(mm(0xe4, 0, 0) == 0x4000);
    card.retraces++;
    pt_vsa100_swap_tick(&card);
    assert(mm(0xe4, 0, 0) == 0x9000);
    assert(get(0x258) == 0x29);
    /* The display off, no retrace will come (b6-0106): a synchronized swap is done at once - waiting, it held every
     * command behind it; one that waited when the display went off is done as its time passes. */
    card.io[0x5c / 4] &= ~1u;
    reg(0x218, 0xa000);
    reg(0x128, 1024 | 7 << 1 | 1);
    assert(mm(0xe4, 0, 0) == 0xa000 && (mm(0, 0, 0) >> 28 & 7) == 0);
    card.io[0x5c / 4] |= 1;
    reg(0x218, 0xb000);
    reg(0x128, 1024 | 7 << 1 | 1);
    assert(mm(0xe4, 0, 0) == 0xa000);
    uint32_t again = 0;
    assert(pt_vsa100_mmio(&card, 0, 0x200128, 4, 1, &again) == PT_VSA_WAIT); /* the queue of swaps is full */
    card.io[0x5c / 4] &= ~1u;
    pt_vsa100_clock(&card, 1);
    pt_vsa100_clock(&card, 2);
    assert(mm(0xe4, 0, 0) == 0xb000 && pt_vsa100_mmio(&card, 0, 0x200128, 4, 1, &again) == PT_VSA_OK);
    reg(0x004, 32);
    reg(0x13c, (0x5au << 2) | 3);
    assert(get(4) & 0x800);
    assert(((get(4) >> 12) & 255) == 0x5a);
    uint32_t word = 9;
    assert(pt_vsa100_mmio(&card, 0, 0x200144, 4, 1, &word) == PT_VSA_WAIT);
    reg(0x004, 0x80000020);
    reg(0x144, 9);
    assert(get(0x144) == 9);
}
static void textures(void) {
    fresh();
    unsigned mode = (15u << 8) | (65u << 12) | (65u << 21) | 6;
    reg(0x800 + 0x300, mode);
    reg(0x800 + 0x30c, 0x20000);
    reg(0x800 + 0x304, 0);
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            mm(0x600000 + 4 * (y * 256 + x), 1, 0xff000008u | (x * 6u << 16) | (y * 4u << 8));
    reg(0x104, (1u << 28) | (1u << 27) | 5);
    reg(0x34, 1u << 18);
    reg(0x38, 1u << 18);
    reg(0x54, 1u << 18);
    reg(0x78, 1u << 18);
    triangle();
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            assert(color(x, y) == (x + y < 31 ? (0xff000008u | ((x * 6 + 3) << 16) | ((y * 4 + 2) << 8)) : 0));
    scene("bilinear");
    /* Even TMU1 supplies blue. Odd TMU0 interpolates toward red with half LOD. */
    fresh();
    unsigned local = (15u << 8) | (65u << 12) | (65u << 21);
    unsigned lerp = (15u << 8) | ((2u | 20u | 64u) << 12) | (65u << 21);
    reg(0x1000 + 0x300, local);
    reg(0x1000 + 0x30c, 0x20000);
    reg(0x800 + 0x300, lerp);
    reg(0x800 + 0x30c, 0x80000);
    reg(0x1000 + 0x304, (1u << 19) | (2u << 12) | (32u << 6));
    reg(0x800 + 0x304, (1u << 19) | (1u << 18) | (2u << 12) | (32u << 6));
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            mm(0x800000 + 4 * (y * 256 + x), 1, 0xff000000 | (2 * y << 8) | (128 + 2 * x));
            mm(0x600000 + 4 * (y * 128 + x), 1, 0xff000000 | ((100 + 4 * x) << 16) | (4 * y << 8));
        }
    reg(0x104, (1u << 28) | (1u << 27) | 5);
    reg(0x54, 1u << 18);
    reg(0x78, 1u << 18);
    triangle();
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            unsigned r = 100 + 4 * (x / 2), g = 4 * (y / 2), b = 128 + 2 * x;
            assert(color(x, y) == (x + y < 31 ? (0xff000000 | (r / 2 << 16) | ((g + 2 * y) / 2 << 8) | (b / 2)) : 0));
        }
    scene("trilinear");
    reg(0x1000 + 0x304, (1u << 19) | (1u << 12) | (32u << 6));
    reg(0x800 + 0x304, (1u << 19) | (1u << 18) | (1u << 12) | (32u << 6));
    triangle();
    assert(color(0, 0) == 0xff190060);
}
static void interleave(void) {
    uint32_t target[32][32];
    fresh();
    reg(0x104, (1u << 28) | (1u << 26));
    reg(0x40, 8 * 4096);
    reg(0x64, 6 * 4096);
    reg(0x30, 255 * 4096);
    triangle();
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            target[y][x] = color(x, y);
    for (unsigned id = 0; id < 2; id++) {
        fresh();
        card.raster.chip_id = id;
        reg(0x214, 1u << (id ^ 1));
        reg(0x148, 0xffffffff);
        assert(get(0x148) == 0);
        reg(0x214, 1u << id);
        reg(0x20c, (1u << 26) | (1u << 24) | (id << 8) | 1);
        reg(0x104, (1u << 28) | (1u << 26));
        reg(0x40, 8 * 4096);
        reg(0x64, 6 * 4096);
        reg(0x30, 255 * 4096);
        triangle();
        for (unsigned y = id; y < 32; y += 2)
            for (unsigned x = 0; x < 32; x++)
                assert(color(x, y / 2) == target[y][x]);
        for (unsigned x = 0; x < 32; x++)
            assert(color(x, 16) == 0);
    }
    fresh();
    reg(0x110, 0x201);
    reg(0x30, 255 * 4096);
    reg(0x20, 255 * 4096);
    reg(0x1ec, 0x80004000);
    reg(0x1f4, 0x8000a000);
    reg(0x210, (1u << 28) | (8u << 14));
    triangle();
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            assert(color(x, y) == (x + y < 31 ? 0xffff0000u : 0));
            assert(rgba(0x4000 + (W * y + x) * 4) == (x + y <= 31 ? 0xffff0000u : 0));
        }
    reg(0x148, 0xff123456);
    reg(0x118, 2);
    reg(0x11c, 2);
    fill();
    assert(color(1, 1) == 0xff123456 && rgba(0x4000 + (W + 1) * 4) == 0xff123456);
    reg(0x114, 5);
    lfb(1, 1, 0xff765432);
    assert(rgba(0x4000 + (W + 1) * 4) == 0xff765432);
}

static void packet3(void) {
    fresh();
    reg(0x104, (1u << 26) | (1u << 28));
    unsigned ring = 0x20000;
    mm(0x80020, 1, ring >> 12);
    mm(0x8002c, 1, ring);
    mm(0x80034, 1, ring - 4);
    mm(0x8003c, 1, ring - 4);
    mm(0x80024, 1, 0x500);
    unsigned command[] = {3 | (3u << 6) | (3u << 10) | (1u << 28),
                          fbits(0),
                          fbits(0),
                          0xff000000,
                          fbits(32),
                          fbits(0),
                          0xffc00000,
                          fbits(0),
                          fbits(32),
                          0xff00c000};
    for (unsigned i = 0; i < 10; i++)
        assert(pt_vsa100_mmio(&card, 1, ring + 4 * i, 4, 1, &command[i]) == 1);
    mm(0x80028, 1, 10);
    assert(pt_vsa100_service(&card, 1) == 1);
    assert(get(0x25c) == 1);
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            assert(color(x, y) == (x + y < 31 ? (0xff000000 | ((x * 6 + 3) << 16) | ((y * 6 + 3) << 8)) : 0));
}
/* Same packet type and state as the stalled Glide submission. Check the fallback contract, not hardware accuracy. */
static void w24_packet(void) {
    fresh();
    reg(0x1e0, 0x00be0006);
    reg(0x200, W);
    reg(0x204, H);
    reg(0x110, 0x00010639);
    reg(0x104, (1u << 26) | (1u << 28));
    memset(ram + AUX, 0xff, 4 * W * H);
    unsigned ring = 0x20000;
    mm(0x80020, 1, ring >> 12);
    mm(0x8002c, 1, ring);
    mm(0x80034, 1, ring - 4);
    mm(0x8003c, 1, ring - 4);
    mm(0x80024, 1, 0x500);
    for (unsigned k = 0; k < 2; k++) {
        unsigned cmd[22] = {0x02002cc3};
        for (unsigned i = 0; i < 3; i++) {
            unsigned *u = cmd + 1 + i * 7;
            u[0] = fbits(i == 1 ? 32 : 0);
            u[1] = fbits(i == 2 ? 32 : 0);
            u[2 + k] = u[5] = fbits(255);
            u[6] = fbits(k ? 0.25 : 0.5);
        }
        for (unsigned j = 0; j < 22; j++)
            assert(pt_vsa100_mmio(&card, 1, ring + (k * 22 + j) * 4, 4, 1, &cmd[j]) == 1);
        mm(0x80028, 1, 22);
        assert(pt_vsa100_service(&card, 1) == 1);
        assert(!card.fifo[0].fault && get(0x25c) == k + 1);
        assert(color(1, 1) == 0xffff0000 && aux(1, 1) == 0xff100010);
    }
    assert(card.raster.w24_approx == 2);
    puts("w24 packet-3 fallback: ok");
}
static void masks(void) {
    fresh();
    reg(0x114, 0x105);
    reg(0x140, 0x80000001);
    lfb(0, 0, 0xff102030);
    assert(get(0x140) == 3);
    reg(0x110, 0x1205);
    reg(0x140, 0x80);
    lfb(0, 4, 0xffaabbcc);
    lfb(1, 4, 0xffaabbcc);
    assert(color(0, 4) == 0xffaabbcc && color(1, 4) == 0 && get(0x140) == 0x80);
    reg(0x110, 0x201);
    reg(0x200, (1u << 31) | (2u << 16) | 8);
    reg(0x204, (1u << 31) | (2u << 16) | 6);
    lfb(5, 5, 0xffff0000);
    lfb(8, 5, 0xff00ff00);
    assert(color(5, 5) == 0 && color(8, 5) == 0xff00ff00);
    reg(0x200, (2u << 16) | 8);
    reg(0x204, (2u << 16) | 6);
    reg(0x1e0, 2 | (15u << 17) | (1u << 21));
    reg(0x30, 255 * 4096);
    triangle();
    assert(color(5, 5) == 0xff000000 && color(8, 5) == 0xff00ff00);
    reg(0x1e0, 2 | (15u << 17));
    reg(0x110, 0x219);
    uint32_t cmd = 0;
    assert(pt_vsa100_mmio(&card, 0, 0x200080, 4, 1, &cmd) == PT_VSA_OK);
    assert(card.raster.w24_approx == 1 && color(5, 5) == 0xff000000);
    reg(0x1e0, 3);
    assert(pt_vsa100_mmio(&card, 0, 0x200080, 4, 1, &cmd) == PT_VSA_REJECT);
    assert(card.raster.refused_reg == 0x1e0 && card.raster.refused_value == 3 && card.raster.w24_approx == 1);
    /* The VSA default 4x4 matrix, row zero. Red alone quantizes to four or five. */
    fresh();
    reg(0x1e0, 0);
    reg(0x1f0, W * 2);
    reg(0x110, 0x301);
    reg(0x148, 0xff240000);
    fill();
    for (unsigned i = 0; i < 4; i++) {
        unsigned rank[] = {0, 8, 2, 10};
        unsigned code = ((36 * 31 * 16 + rank[i] * 255) / (255 * 16));
        SYNC();
        assert(ram[i * 2] == 0 && ram[i * 2 + 1] == code * 8);
    }
    fresh();
    reg(0x1e0, 1 | (2u << 15));
    reg(0x1f0, W * 2);
    reg(0x130, 0x80000000);
    reg(0x148, 0xff00ff00);
    fill();
    assert((rgba(0) & 65535) == 0x83e0);
    reg(0x130, 0);
    fill();
    assert((rgba(0) & 65535) == 0x03e0);
}

/* Section 8.23: RGB = source*sf + destination*df. A zero df removes
 * destination RGB unless sf itself selects that component. */
static void undither_independence(void) {
    static const unsigned ranks[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    for (unsigned rm = 0; rm < 2; rm++) {
        fresh();
        reg(0x1e0, rm | (2u << 15));
        reg(0x1f0, W * 2);
        reg(0x1f8, W * 2);
        reg(0x114, 0x105);
        reg(0x110, 0x80301); /* Dither subtract, color writes, dither, clip. */
        for (unsigned sf = 1; sf <= 4; sf += 3) {
            reg(0x10c, 16 | (sf << 8) | (4u << 16));
            for (unsigned y = 0; y < 4; y++)
                for (unsigned x = 0; x < 4; x++) {
                    unsigned at = (W * y + x) * 2;
                    SYNC();
                    ram[at] = (uint8_t)(x * 125 + y);
                    ram[at + 1] = (uint8_t)(y * 105 + x);
                    lfb(x, y, 0x80c8822c);
                    unsigned rank = ranks[y][x];
                    unsigned red = sf == 1 ? 100 : 200, green = sf == 1 ? 65 : 130, blue = sf == 1 ? 22 : 44;
                    unsigned gmax = rm ? 31 : 63;
                    red = (red * 31 * 16 + rank * 255) / (255 * 16);
                    green = (green * gmax * 16 + rank * 255) / (255 * 16);
                    blue = (blue * 31 * 16 + rank * 255) / (255 * 16);
                    unsigned expect = (red << (rm ? 10 : 11)) | (green << 5) | blue | (rm ? 32768 : 0);
                    assert((ram[at] | ((unsigned)ram[at + 1] << 8)) == expect);
                }
        }
        /* sf=DST_COLOR still consumes destination RGB with df=ZERO. */
        uint32_t pixel = 0xffabcdef;
        unsigned saved = rgba(0), n = get(0x15c);
        reg(0x10c, 16 | (2u << 8) | (4u << 16));
        assert(pt_vsa100_mmio(&card, 0, 0x1000000, 4, 1, &pixel) == PT_VSA_REJECT);
        assert(card.raster.refused_reg == 0x110 && rgba(0) == saved && get(0x15c) == n);
        /* The inverse is needed for a nonzero df even when output dithering is disabled. */
        reg(0x110, 0x80201);
        reg(0x10c, 16 | (1u << 8) | (5u << 12) | (4u << 16));
        assert(pt_vsa100_mmio(&card, 0, 0x1000000, 4, 1, &pixel) == PT_VSA_REJECT);
        /* Depth-only passes have no consumer for destination RGB. */
        reg(0x110, 0x80501);
        reg(0x130, 0x734a);
        lfb(0, 0, pixel);
        assert((rgba(AUX) & 65535) == 0x734a && rgba(0) == saved);
    }
}

static void performance(void) {
    fresh();
    reg(0x08, 0);
    reg(0x0c, 0);
    reg(0x10, 32 * 16);
    reg(0x14, 0);
    reg(0x18, 0);
    reg(0x1c, 32 * 16);
    clock_t start = clock();
    for (unsigned i = 0; i < 2000; i++)
        reg(0x80, 0);
    double seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
    assert(get(0x25c) == 2000 && get(0x15c) == 992000);
    if (seconds > 0)
        printf("throughput\t%.0f triangles/s\t%.0f pixels/s\n", 2000 / seconds, 992000 / seconds);
}
/* The 3D LFB as memory of the guest (pt_vsa100_lfb3d_*, the board's vsa_lfb3d): raw 565 writes taken in a granule
 * and written back as the halfwords that changed leave the colour buffer as the same stores trapped one by one -
 * dithered, word and halfword stores, Carmageddon 2's lfbMode 0x1800 (word swap, byte swizzle). */
static uint16_t px16(unsigned x, unsigned y) {
    SYNC();
    return (uint16_t)(ram[(W * y + x) * 2] | ram[(W * y + x) * 2 + 1] << 8);
}
static void lfb3d_setup(uint32_t mode) {
    fresh();
    reg(0x1e0, 0); /* a 16-bit colour buffer, W pixels a line */
    reg(0x1f0, W * 2);
    reg(0x110, 0x301); /* dithered */
    reg(0x114, mode);
}
static void lfb3d_store(uint8_t *staged, uint32_t off, unsigned n, uint32_t value) { /* trapped, or into the granule */
    if (!staged) {
        assert(pt_vsa100_mmio(&card, 0, 0x1000000 + off, n, 1, &value) == 1);
        return;
    }
    for (unsigned i = 0; i < n; i++)
        staged[off + i] = (uint8_t)(value >> (8 * i)); /* the bytes whose little-endian read is the trapped value */
}
static void lfb3d_scene(uint8_t *staged) {
    for (unsigned y = 0; y < 12; y++)
        for (unsigned x = 0; x < 16; x += 2)
            lfb3d_store(staged, y * 4096 + x * 2, 4, 0x13579bdfu * (y * 16 + x + 1));
    lfb3d_store(staged, 13 * 4096 + 6, 2, 0xf81f);
    lfb3d_store(staged, 13 * 4096 + 8, 2, 0x07e0);
}
static void lfb3d(void) {
    static uint8_t staged[PT_VSA_VIEW_GRANULE * 4], was[sizeof staged];
    uint16_t trapped[14][16];
    lfb3d_setup(0x1800);
    lfb3d_scene(NULL);
    for (unsigned y = 0; y < 14; y++)
        for (unsigned x = 0; x < 16; x++)
            trapped[y][x] = px16(x, y);
    lfb3d_setup(0x1800);
    for (unsigned g = 0; g < 4; g++)
        assert(pt_vsa100_lfb3d_peek(&card, g * PT_VSA_VIEW_GRANULE, staged + g * PT_VSA_VIEW_GRANULE,
                                    PT_VSA_VIEW_GRANULE));
    memcpy(was, staged, sizeof staged);
    lfb3d_scene(staged);
    for (unsigned g = 0; g < 4; g++)
        assert(pt_vsa100_lfb3d_replay(&card, g * PT_VSA_VIEW_GRANULE, staged + g * PT_VSA_VIEW_GRANULE,
                                      was + g * PT_VSA_VIEW_GRANULE, PT_VSA_VIEW_GRANULE));
    for (unsigned y = 0; y < 14; y++)
        for (unsigned x = 0; x < 16; x++)
            assert(px16(x, y) == trapped[y][x]);
    assert(trapped[13][3] && trapped[13][4] && trapped[5][7]);
    /* peek inverts the write: each halfword written back as it reads leaves the buffer as it is (dither off) */
    reg(0x110, 0x201);
    assert(pt_vsa100_lfb3d_peek(&card, 0, staged, PT_VSA_VIEW_GRANULE));
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 16; x++)
            lfb3d_store(NULL, y * 4096 + x * 2, 2, staged[y * 4096 + x * 2] | staged[y * 4096 + x * 2 + 1] << 8);
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 16; x++)
            assert(px16(x, y) == trapped[y][x]);
    /* modes it does not take: the pixel pipeline, a 32-bit format, a 32-bit colour buffer */
    lfb3d_setup(0x1900);
    assert(!pt_vsa100_lfb3d_peek(&card, 0, staged, PT_VSA_VIEW_GRANULE));
    lfb3d_setup(0x1805);
    assert(!pt_vsa100_lfb3d_peek(&card, 0, staged, PT_VSA_VIEW_GRANULE));
    fresh();
    reg(0x114, 0x1800);
    assert(!pt_vsa100_lfb3d_peek(&card, 0, staged, PT_VSA_VIEW_GRANULE));
    puts("lfb3d\tok");
}
int main(int argc, char **argv) {
    assert(argc <= 2);
    if (argc == 2)
        outdir = argv[1];
    clear_test();
    rotated_fill();
    geometry();
    shade();
    depth_stencil();
    lfb_and_swap();
    lfb3d();
    textures();
    interleave();
    undither_independence();
    masks();
    packet3();
    w24_packet();
    performance();
#ifdef PT_VSA_GPU
    fresh();
    printf("in batches\t%llu triangles\n", (unsigned long long)batched);
    assert(batched > 1000);
#endif
    puts("vsa100-3d: pass");
    return 0;
}
