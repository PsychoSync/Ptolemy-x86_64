/* SPDX-License-Identifier: GPL-2.0-or-later */
/* OPTICS_DEPTH_IO=2 (linear depth imported and exported eagerly): a byte read exports one dirty version; partial CPU
 * writes preserve neighbours. OPTICS_DEPTH_IO=1: demand() below. */
#define main legacy_depth_contract
#include "optics-depth-metal.c"
#undef main
#include "pixel.h"
#include "io.h"
/* OPTICS_DEPTH_IO=1, the product default: depth stays on the GPU, and a CPU read exports the rows it covers to VRAM, in
 * the ZB format, before the read is served. */
static int card(int r2, uint8_t *p);
static int demand(void) {
    for (unsigned pass = 1; pass <= 3; pass++) { /* D16, D24S8, a Radeon 9000's D24S8 */
        unsigned format = pass == 3 ? 2 : pass;
        int r2 = pass == 3;
        static uint8_t ram[1 << 20];
        PtRadeonConfig c = {.ram = {ram, sizeof ram, NULL}};
        PtRadeon *d;
        if (r2)
            setenv("PT_RADEON_ID", "4966", 1);
        assert(!pt_radeon_create(&d, &c));
        unsetenv("PT_RADEON_ID");
        void *x = m->create(d);
        assert(x);
        uint8_t pitch[4] = {N, 0, 0, 0};
        assert(!pt_radeon_mmio(d, 0x4f24, pitch, 4, 1));
        unsigned bpp = format == 1 ? 2 : 4;
        dr.depth_clear_format = format;
        draw(x, d, C0, Z0, 0.5f, 1, 0, 0);
        assert(pixel(x, d, C0) == 0xffff0000u);
        assert(!m->materialize(x, d, Z0 + (8 * N + 8) * bpp, Z0 + (8 * N + 8) * bpp + 1, 0));
        uint8_t q[4], want[4] = {0};
        assert(optics_frontend_gpu_read(d, Z0 + (8 * N + 8) * bpp, q, bpp));
        assert(optics_depth_pack(format, 0.5f, 0, want) && card(r2, want));
        assert(!memcmp(q, want, bpp));
        m->destroy(x, d);
        pt_radeon_close(d);
    }
    puts("PASS: on-demand export of the depth rows a CPU read covers (D16, D24S8, R200 D24S8)");
    return 0;
}
/* The executor's D24S8 word (Z 31:8, stencil 7:0, little-endian bytes) as a Radeon 9000 keeps it (Z 23:0, stencil 31:24). */
static int card(int r2, uint8_t *p) {
    if (r2) {
        uint32_t v = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        v = v >> 8 | v << 24;
        for (unsigned i = 0; i < 4; i++)
            p[i] = (uint8_t)(v >> (8 * i));
    }
    return 1;
}
int main(void) {
    depth_triangle();
    const char *mode = getenv("OPTICS_DEPTH_IO");
    if (mode && !strcmp(mode, "1"))
        return demand();

    void *saved = dr.vertex;
    for (unsigned pass = 1; pass <= 3; pass++) { /* D16, D24S8, a Radeon 9000's D24S8 (Z 23:0, stencil 31:24) */
        unsigned format = pass == 3 ? 2 : pass;
        int r2 = pass == 3;
        static uint8_t ram[1 << 20];
        PtRadeonConfig c = {.ram = {ram, sizeof ram, NULL}};
        PtRadeon *d;
        if (r2)
            setenv("PT_RADEON_ID", "4966", 1);
        assert(!pt_radeon_create(&d, &c));
        unsetenv("PT_RADEON_ID");
        assert(optics_frontend_r200(d) == r2);
        void *x = m->create(d);
        assert(x);
        dr.vertex = saved;
        dr.height = dr.scissor[3] = N;
        dr.depth_compare = LESS;
        dr.depth_write = 1;
        dr.stencil_enable = 0;
        dr.depth_clear_format = format;
        uint8_t pitch[4] = {N, 0, 0, 0};
        assert(!pt_radeon_mmio(d, 0x4f24, pitch, 4, 1));
        unsigned bpp = format == 1 ? 2 : 4;
        uint8_t bytes[N * N * 4];
        for (unsigned i = 0; i < N * N; i++)
            assert(optics_depth_pack(format, 0.75f, 0x67, bytes + i * bpp) && card(r2, bytes + i * bpp));
        assert(optics_frontend_gpu_write(d, Z0, bytes, N * N * bpp));
        draw(x, d, C0, Z0, 0.5f, 1, 0, 0);
        assert(pixel(x, d, C0) == 0xffff0000u);
        /* Read only one byte first; it must publish both planes and every row. */
        assert(!m->materialize(x, d, Z0 + N * bpp * 8, Z0 + N * bpp * 8 + 1, 0));
        uint8_t q[4];
        assert(optics_frontend_gpu_read(d, Z0 + (8 * N + 8) * bpp, q, bpp));
        uint8_t want[4] = {0};
        assert(optics_depth_pack(format, 0.5f, 0x67, want) && card(r2, want));
        assert(!memcmp(q, want, bpp));
        /* The CPU aperture presents the canonical integer in PPC byte order. */
        uint32_t control = (format == 1 ? 1u : 2u) << 20;
        uint8_t aperture[4], ctrl[4];
        for (unsigned i = 0; i < 4; i++)
            ctrl[i] = (uint8_t)(control >> (8 * i));
        assert(!pt_radeon_mmio(d, 0xb00, ctrl, 4, 1));
        assert(!pt_radeon_vram(d, Z0 + (8 * N + 8) * bpp, aperture, bpp, 0));
        for (unsigned i = 0; i < bpp; i++)
            assert(aperture[i] == want[bpp - 1 - i]);
        memset(ctrl, 0, 4);
        assert(!pt_radeon_mmio(d, 0xb00, ctrl, 4, 1));
        PtR2IoStats before, after;
        pt_r2_io_stats(optics_frontend_io(d), &before);
        for (unsigned i = 0; i < 200; i++)
            assert(!m->materialize(x, d, Z0 + 7, Z0 + 8, 0));
        pt_r2_io_stats(optics_frontend_io(d), &after);
        assert(before.cpu_writes == after.cpu_writes);
        /* A later CPU byte write drops the view only after exporting untouched bytes. */
        draw(x, d, C0, Z0, 0.25f, 0, 1, 0);
        pt_r2_io_stats(optics_frontend_io(d), &after);
        printf("depth-io: redraw guards=%llu invalidations=%llu pages=%u\n",
               (unsigned long long)(after.guard_calls - before.guard_calls),
               (unsigned long long)(after.invalidations - before.invalidations), after.pages);
        assert(after.pages == before.pages && after.transfers == before.transfers);
        assert(after.invalidations - before.invalidations == before.pages);
        assert(pt_r2_io_before_physical(optics_frontend_io(d), 0, C0, 1, 0) == PT_R2_IO_BUSY);
        assert(pt_r2_io_before_physical(optics_frontend_io(d), 0, Z0, 1, 1) == PT_R2_IO_BUSY);
        assert(!m->materialize(x, d, Z0 + (8 * N + 8) * bpp, Z0 + (8 * N + 8) * bpp + 1, 1));
        assert(optics_frontend_gpu_write(d, Z0 + (8 * N + 8) * bpp, (uint8_t[]){0x42}, 1));
        draw(x, d, C0, Z0, 0.6f, 0, 0, 1);
        assert(pixel(x, d, C0) == 0xff00ff00u);
        assert(!m->materialize(x, d, Z0 + (8 * N + 9) * bpp, Z0 + (8 * N + 9) * bpp + bpp, 0));
        assert(optics_frontend_gpu_read(d, Z0 + (8 * N + 9) * bpp, q, bpp));
        assert(optics_depth_pack(format, 0.25f, 0x67, want) && card(r2, want));
        assert(!memcmp(q, want, bpp));
        /* A pending clear becomes visible on a CPU read even without another draw. */
        uint32_t clear = format == 1 ? 0x1234u : 0x89abcd67u;
        uint8_t word[4];
        for (unsigned i = 0; i < 4; i++)
            word[i] = (uint8_t)(clear >> (8 * i));
        assert(!pt_radeon_mmio(d, 0x4f28, word, 4, 1));
        memset(word, 0, 4);
        word[0] = (uint8_t)format;
        assert(!pt_radeon_mmio(d, 0x4f10, word, 4, 1));
        assert(!m->clear(x, d, Z0, 2));
        assert(!m->materialize(x, d, Z0, Z0 + 1, 0));
        assert(optics_frontend_gpu_read(d, Z0, q, bpp));
        uint32_t seen = r2 ? clear >> 8 | clear << 24 : clear; /* the card's word for ZB_DEPTHCLEARVALUE */
        for (unsigned i = 0; i < bpp; i++)
            assert(q[i] == (uint8_t)(seen >> (8 * i)));
        /* With the transfer table full a writer must still be able to replace its own watch. */
        PtR2IoToken watches[4096];
        unsigned held = 0;
        if (r2) {
            PtR2IoResult result;
            while (held < 4096 &&
                   (result = pt_r2_io_watch(optics_frontend_io(d), 0x500000, 1, &watches[held])) == PT_R2_IO_OK)
                held++;
            assert(held && held < 4096 && result == PT_R2_IO_CAPACITY);
        }
        draw(x, d, C0, Z0, 0.0f, 1, 0, 0);
        while (held)
            assert(pt_r2_io_release(optics_frontend_io(d), watches[--held]) == PT_R2_IO_OK);
        /* Reset must export dirty depth before retiring its private Metal storage. */
        assert(!m->reset(x, d));
        assert(optics_frontend_gpu_read(d, Z0 + (8 * N + 8) * bpp, q, bpp));
        assert(optics_depth_pack(format, 0.0f, (uint8_t)clear, want) && card(r2, want));
        assert(!memcmp(q, want, bpp));
        m->destroy(x, d);
        pt_radeon_close(d);
    }
    puts("PASS: linear D16/D24S8 import, lazy exact packing, retained stencil, byte write and repeated reads; R200 word layout");
    return 0;
}
