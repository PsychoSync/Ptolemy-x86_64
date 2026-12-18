/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Fast VRAM's CPU view without a VM (optics-guard-hvf runs it on real stage-2). A board double records the
 * view mapping and the protection of each 16 KiB granule; a CPU access the protection forbids goes to the fault route
 * (optics_frontend_cpu_grant) as HVF delivers it, then touches the view. Checks: lanes (swap32, a swap16 SURFACE region
 * inside a granule, none), read-only grants and the write upgrade, device reads/writes taking the CPU's bytes back and
 * closing the granule, snapshot invalidation, a lane change, trapped accesses on a held granule (interpreter) and through
 * aperture 1, the scanout of CPU pixels, a failed protection. */
#include "frontend.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum {
    G = 16384
};
static uint8_t *view;
static uint8_t prot[1u << 14];
static int fail, mapped;
static PtRadeon *dev;
static int (*route)(void *, uint64_t, uint64_t, int, uint64_t, uint32_t);
static void *route_device;
static unsigned faults;
static void map(void *o, uint8_t *p, size_t n, int enable) {
    (void)o;
    (void)n;
    view = enable ? p : NULL;
    mapped = enable;
}
static int protect(void *o, uint64_t off, uint64_t n, unsigned p) {
    (void)o;
    if (fail)
        return -1;
    for (uint64_t g = off / G; g < (off + n) / G; g++)
        prot[g] = (uint8_t)p;
    return 0;
}
static void guard(void *o, int (*f)(void *, uint64_t, uint64_t, int, uint64_t, uint32_t), void *d) {
    (void)o;
    route = f;
    route_device = d;
}
static int fault(void *d, uint64_t off, uint64_t far, int w, uint64_t pc, uint32_t in) {
    (void)far;
    (void)pc;
    (void)in;
    faults++;
    return optics_frontend_cpu_grant(d, off, w);
}
static int cpu(uint32_t off, void *b, unsigned n, int w) { /* one CPU access through the mapped view */
    for (int k = 0; !(prot[off / G] & (w ? 2 : 1)); k++) {
        if (k == 2 || route(route_device, off, 0, w, 0, 0) != 1)
            return -1;
    }
    if (w)
        memcpy(view + off, b, n);
    else
        memcpy(b, view + off, n);
    return 0;
}
static int cpu_is(uint32_t off, const char *e) {
    uint8_t b[4];
    return !cpu(off, b, 4, 0) && !memcmp(b, e, 4);
}
static void cpu_put(uint32_t off, const char *b) {
    assert(!cpu(off, (void *)b, 4, 1));
}
static void gpu_put(uint32_t off, const char *b) {
    assert(optics_frontend_gpu_write(dev, off, b, 4));
}
static int gpu_is(uint32_t off, const char *e) {
    uint8_t b[4];
    assert(optics_frontend_gpu_read(dev, off, b, 4));
    return !memcmp(b, e, 4);
}
static void mmio(unsigned a, uint32_t v) {
    uint8_t b[4];
    for (unsigned i = 0; i < 4; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    assert(!pt_radeon_mmio(dev, a, b, 4, 1));
}
int main(void) {
    static uint8_t ram[4096];
    PtRadeonConfig c = {
            .ram = {ram, sizeof ram, NULL}, .direct_map = map, .vram_protect = protect, .vram_guard = guard};
    optics_frontend_set_cpu_fault(fault);
    assert(!pt_radeon_create(&dev, &c));
    mmio(0x0b00, 2u << 20);
    assert(view && route && !prot[0]); /* aperture 0 swap32: mapped, closed */
    gpu_put(0, "\x04\x03\x02\x01");
    assert(cpu_is(0, "\x01\x02\x03\x04") && prot[0] == 1 && faults == 1); /* read grant */
    assert(cpu_is(0, "\x01\x02\x03\x04") && faults == 1);
    cpu_put(4, "\x0d\x0c\x0b\x0a");
    assert(prot[0] == 3 && faults == 2); /* write upgrade */
    assert(gpu_is(4, "\x0a\x0b\x0c\x0d") && prot[0] == 0); /* device read: back in device order, closed */
    assert(cpu_is(4, "\x0d\x0c\x0b\x0a") && faults == 3);
    /* a GPU snapshot of a page the CPU writes is stale once the page comes back */
    PtR2Io *io = optics_frontend_io(dev);
    PtR2IoToken snap;
    assert(pt_r2_io_snapshot(io, 0x10000, 16, &snap) == PT_R2_IO_OK);
    cpu_put(0x10000, "\x5a\0\0\0");
    assert(pt_r2_io_snapshot_valid(io, snap));
    assert(gpu_is(0x10000, "\0\0\0\x5a") && !pt_r2_io_snapshot_valid(io, snap));
    pt_r2_io_release(io, snap);
    /* a swap16 SURFACE region inside a granule: per-word lanes */
    mmio(0x0b04, 0x20000);
    mmio(0x0b08, 0x20fff);
    mmio(0x0b0c, 1u << 20);
    gpu_put(0x20000, "\x02\x01\x04\x03");
    gpu_put(0x21000, "\x04\x03\x02\x01");
    assert(cpu_is(0x20000, "\x01\x02\x03\x04") && cpu_is(0x21000, "\x01\x02\x03\x04"));
    cpu_put(0x20004, "\x11\x22\x33\x44");
    mmio(0x0b08, 0x1ffff); /* region ends: the word goes back as swap16 */
    assert(gpu_is(0x20004, "\x22\x11\x44\x33"));
    assert(cpu_is(0x20004, "\x33\x44\x11\x22")); /* now swap32 */
    /* a lane change takes the CPU's bytes back with the old lanes */
    cpu_put(0x14000, "\x44\x33\x22\x11");
    mmio(0x0b00, 0);
    assert(gpu_is(0x14000, "\x11\x22\x33\x44") && cpu_is(0x14000, "\x11\x22\x33\x44"));
    /* trapped accesses: a held granule's view (interpreter), aperture 1 takes it back */
    cpu_put(0x30000, "\xaa\xbb\xcc\xdd");
    uint8_t b[4];
    assert(!pt_radeon_vram(dev, 0x30000, b, 4, 0) && !memcmp(b, "\xaa\xbb\xcc\xdd", 4));
    assert(!pt_radeon_vram(dev, 0x30004, (uint8_t *)"\xee\xee\xee\xee", 4, 1) && prot[0x30000 / G] == 3 &&
           cpu_is(0x30004, "\xee\xee\xee\xee"));
    OpticsFrontendStats s;
    optics_frontend_stats(dev, &s);
    uint64_t trapped = s.cpu_vram_accesses;
    assert(!pt_radeon_vram(dev, (uint32_t)(128u << 20) + 0x30000, b, 4, 0) && !memcmp(b, "\xaa\xbb\xcc\xdd", 4) &&
           prot[0x30000 / G] == 0);
    optics_frontend_stats(dev, &s);
    assert(s.cpu_vram_accesses == trapped + 1);
    /* the scanout shows the CPU's pixels: 8 bits through aperture 1, linear also after Tiger's driver swaps aperture 0 */
    uint32_t fb;
    assert(!pt_radeon_display_mode(dev, 640, 480, 8, &fb) && fb == (128u << 20) + 0x8000 && mapped == 3 && !prot[0]);
    mmio(0x0b00, 0x00200001);
    cpu_put(0x40000, "\x01\x02\x03\x04");
    PtRadeonFrame f;
    pt_radeon_service(dev, 20000000);
    assert(pt_radeon_frame_acquire(dev, &f) && f.bpp == 8 && !memcmp(f.pixels + 0x40000 - 0x8000, "\x01\x02\x03\x04", 4));
    pt_radeon_frame_release(dev, &f);
    assert(prot[0x40000 / G] == 0);
    assert(!pt_radeon_display_mode(dev, 640, 480, 32, NULL) && mapped == 2 &&
           cpu_is(0x40000, "\x04\x03\x02\x01")); /* aperture 0 again */
    /* a failed protection is never a silent success */
    fail = 1;
    assert(cpu(0x50000, b, 4, 0) == -1);
    fail = 0;
    /* a mode switch whose sync fails reports it and changes nothing */
    cpu_put(0x60000, "\x01\x02\x03\x04");
    uint8_t g0[4], g1[4];
    assert(!pt_radeon_mmio(dev, 0x50, g0, 4, 0));
    fail = 1;
    assert(pt_radeon_display_mode(dev, 800, 600, 16, NULL) != 0);
    fail = 0;
    assert(!pt_radeon_mmio(dev, 0x50, g1, 4, 0) && !memcmp(g0, g1, 4));
    optics_frontend_stats(dev, &s);
    assert(s.guard_faults && s.guard_groups && !s.guard_emulated);
    pt_radeon_close(dev);
    /* The driver's first write to SURFACE_CNTL ends the boot console's lanes (swap32 at 32 bits) even when it writes
     * the value the register already holds: what the CPU wrote under the boot lanes goes back with them first. */
    memset(prot, 0, sizeof prot);
    PtRadeonConfig boot = c;
    boot.width = 640;
    boot.height = 480;
    assert(!pt_radeon_create(&dev, &boot) && view); /* the boot console's mode: the view is mapped */
    uint8_t held[4];
    assert(!pt_radeon_mmio(dev, 0x0b00, held, 4, 0) && (held[2] & 0x30) == 0x20); /* the register says swap32 too */
    gpu_put(0x8000, "\x04\x03\x02\x01");
    assert(cpu_is(0x8000, "\x01\x02\x03\x04"));
    cpu_put(0x8004, "\x0d\x0c\x0b\x0a");
    assert(!pt_radeon_mmio(dev, 0x0b00, held, 4, 1)); /* a driver's read and write-back: the lanes stay */
    assert(gpu_is(0x8004, "\x0a\x0b\x0c\x0d") && cpu_is(0x8004, "\x0d\x0c\x0b\x0a"));
    mmio(0x0b00, 0); /* a driver that turns the swap off: back as swap32; now none */
    assert(gpu_is(0x8004, "\x0a\x0b\x0c\x0d") && cpu_is(0x8004, "\x0a\x0b\x0c\x0d"));
    pt_radeon_close(dev);
    /* A Radeon 9000's SURFACE INFO: aperture 0's swap for reads in bits 23:22 (Tiger's RV250 glReadPixels region, u399),
     * for writes in 21:20 (Mac OS 9's 2vuy region, u758zzt0) */
    memset(prot, 0, sizeof prot);
    setenv("PT_RADEON_ID", "4966", 1);
    assert(!pt_radeon_create(&dev, &c));
    unsetenv("PT_RADEON_ID");
    mmio(0x0b00, 2u << 20);
    mmio(0x0b04, 0x20000);
    mmio(0x0b08, 0x20fff);
    mmio(0x0b0c, 0x00800000);
    gpu_put(0x20000, "\x04\x03\x02\x01");
    assert(cpu_is(0x20000, "\x01\x02\x03\x04")); /* swap32 through aperture 0 */
    mmio(0x0b0c, 0x00200000);
    assert(cpu_is(0x20000, "\x04\x03\x02\x01")); /* bits 21:20 are aperture 1's: none here */
    mmio(0x0b0c, 0x00410020);
    cpu_put(0x20004, "\x55\x10\x66\x20"); /* a write through aperture 0 takes bits 21:20: none */
    assert(gpu_is(0x20004, "\x55\x10\x66\x20") && gpu_is(0x20000, "\x04\x03\x02\x01")); /* the rest round-trips */
    /* Keep a pointer from the 32-bit desktop across Classic depth changes. */
    mmio(0x0b08, 0);
    /* Control: in the two-aperture layout a writer retaining AP0 reverses four indices. */
    unsetenv("PT_OS9_FIXED_FB");
    setenv("PT_DISPLAY_NDRV", "classic", 1);
    assert(!pt_radeon_display_mode(dev, 640, 480, 8, &fb) && mapped == 3);
    mmio(0x0b00, 0x00200000);
    uint8_t old[4] = {1, 2, 3, 4};
    assert(!pt_radeon_vram(dev, 0x8000, old, 4, 1));
    assert(cpu_is(0x8000, "\4\3\2\1"));
    setenv("PT_OS9_FIXED_FB", "1", 1);
    unsetenv("PT_DISPLAY_NDRV");
    assert(!pt_radeon_display_mode(dev, 640, 480, 8, &fb) && mapped == 3); /* other guests */
    setenv("PT_DISPLAY_NDRV", "classic", 1);
    assert(!pt_radeon_display_mode(dev, 640, 480, 32, &fb) && fb == 0x8000 && mapped == 2);
    const unsigned depths[] = {8, 16, 32, 16, 8, 32};
    static const uint8_t bytes[] = {0x81, 0x21, 0x42, 0x7e};
    uint32_t palette[] = {0x123456};
    for (unsigned i = 0; i < sizeof depths / sizeof *depths; i++) {
        unsigned depth = depths[i], stride = depth == 8 ? 768 : depth == 16 ? 1280 : 2560;
        uint32_t at;
        assert(!pt_radeon_display_mode(dev, 640, 480, depth, &at) && at == fb && mapped == 2);
        mmio(0x0b00, 0x00200000); /* RV250, astra-003 */
        if (depth == 8)
            assert(!pt_radeon_palette(dev, bytes[0], 1, palette));
        cpu_put(fb + stride, (const char *)bytes);
        PtRadeonFrame f;
        pt_radeon_service(dev, 1000000000ull + i * 20000000ull);
        assert(pt_radeon_frame_acquire(dev, &f));
        assert(f.line == stride && f.bpp == (depth == 16 ? 15 : depth));
        if (depth == 8)
            assert(!memcmp(f.palette[bytes[0]], "\x12\x34\x56", 3));
        else
            assert(!f.big_endian);
        for (unsigned j = 0; j < 4; j++)
            assert(f.pixels[stride + j] == bytes[j ^ (depth / 8 - 1)]);
        pt_radeon_frame_release(dev, &f);
        assert(cpu_is(fb + stride, (const char *)bytes));
    }
    unsetenv("PT_OS9_FIXED_FB");
    assert(!pt_radeon_display_mode(dev, 640, 480, 16, &fb) && mapped == 3);
    unsetenv("PT_DISPLAY_NDRV");
    pt_radeon_close(dev);
    puts("PASS: CPU view lanes (swap32, swap16 region, none), grants, device syncs, snapshots, lane changes, trapped accesses, scanout, R200 region order (reads, writes), Classic fixed framebuffer");
    return 0;
}
