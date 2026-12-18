/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Repeats a Voodoo 5 trace (the engine's PT_VSA_TRACE) on the model and compares each frame with the recorded hash:
 * the reference for Voodoo 5 on Metal (beta6 plan/VOODOO5-METAL-PLAN-CLAUDE-2026-12-04.md, M0).
 * vsa100-replay TRACE.gz [FRAMES-DIR]: FRAMES-DIR gets every frame as PPM (development).
 * Built with PT_VSA_GPU the triangles go through batches (pt_vsa100_gpu.h), as in the engine: 1 draws the batches on
 * the CPU, 2 with Metal (link vsa100_metal.o); the frames must be the same. */
#define _DEFAULT_SOURCE /* glibc: popen, MAP_ANON */
#include "pt_vsa100_gpu.h"
#include "pt_vsa100_pair.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static PtVsa100 chip[2];
static PtVsa100Pair pair;
static uint8_t *ram[2], rom[65536], edid[256], rgba[2048 * 1536 * 4]; /* ram: whole pages, for Metal */

static int get(FILE *f, void *p, size_t n) { return fread(p, 1, n, f) == n; }
static uint32_t frame_hash(const char *dir, unsigned c, uint32_t frame) {
    PtVsaDisplay d;
    pt_vsa100_gpu_flush(&chip[0]);
    pt_vsa100_gpu_flush(&chip[1]);
    pt_vsa100_display(&chip[0], &d);
    uint32_t h = 2166136261u;
    if (!d.width || !d.height || d.width > 2048 || d.height > 1536 ||
        !pt_vsa100_pair_rgba(&pair, rgba, 4ull * d.width * d.height, 4ull * d.width))
        return h;
    for (size_t i = 0; i < 4ull * d.width * d.height; i++)
        h = (h ^ rgba[i]) * 16777619u;
    if (dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/chip%u-%06u.ppm", dir, c, frame);
        FILE *o = fopen(path, "wb");
        if (o) {
            fprintf(o, "P6\n%u %u\n255\n", d.width, d.height);
            for (size_t i = 0; i < (size_t)d.width * d.height; i++)
                fwrite(rgba + 4 * i, 1, 3, o);
            fclose(o);
        }
    }
    return h;
}
int main(int argc, char **argv) {
    if (argc < 2 || argc > 3 || strchr(argv[1], '\'')) {
        fputs("usage: vsa100-replay TRACE.gz [FRAMES-DIR]\n", stderr);
        return 2;
    }
    char cmd[1100];
    snprintf(cmd, sizeof cmd, "/usr/bin/gzip -dc '%s'", argv[1]);
    FILE *f = popen(cmd, "r");
    uint32_t head[3], ne;
    if (!f || !get(f, head, sizeof head) || head[0] != 0x35565450u || head[1] != 1 || head[2] > sizeof rom ||
        !get(f, rom, head[2]) || !get(f, &ne, 4) || ne > sizeof edid || !get(f, edid, ne)) {
        fputs("vsa100-replay: not a PTV5 trace\n", stderr);
        return 1;
    }
    ram[0] = mmap(0, 2 * PT_VSA_RAM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ram[1] = ram[0] + PT_VSA_RAM;
    if (ram[0] == MAP_FAILED || !pt_vsa100_init(&chip[0], ram[0], PT_VSA_RAM, rom, head[2], edid, ne) ||
        !pt_vsa100_init(&chip[1], ram[1], PT_VSA_RAM, NULL, 0, NULL, 0) ||
        !pt_vsa100_pair_attach(&pair, &chip[0], &chip[1]))
        return 1;
#ifdef PT_VSA_GPU
    for (unsigned c = 0; c < 2; c++) {
        PtVsaGpuBackend metal;
        if ((PT_VSA_GPU == 2 && !pt_vsa100_metal(&metal)) ||
            !pt_vsa100_gpu_attach(&chip[c], PT_VSA_GPU == 2 ? &metal : NULL))
            return 1;
        pt_vsa100_gpu_second(&chip[c], PT_VSA_GPU == 2 ? pt_vsa100_metal : NULL);
    }
#endif
    chip[0].preview_filter4 = chip[1].preview_filter4 = 1; /* the overlay's 4-tap filter point-sampled, as the engine */
    pt_vsa100_boot_display(&chip[0]);
    unsigned long long writes = 0, steps = 0, frames = 0, differ = 0, short_service = 0;
    int type;
    while ((type = fgetc(f)) != EOF) {
        uint32_t r[3];
        uint64_t ns;
        if (type == 'T') {
            if (!get(f, &ns, 8))
                break;
            pt_vsa100_pair_clock(&pair, ns);
        } else if (type == 'S') {
            if (!get(f, r, 4))
                break;
            unsigned done = pt_vsa100_pair_service(&pair, r[0]);
            steps += done;
            short_service += done != r[0];
        } else if (type == 'W' || type == 'C') {
            if (!get(f, r, 12))
                break;
            uint32_t v = r[2];
            unsigned fn = r[0] & 255, bar = (r[0] >> 8) & 255, n = r[0] >> 16;
            if (type == 'W')
                pt_vsa100_pair_mmio(&pair, fn, bar, r[1], n, 1, &v);
            else
                pt_vsa100_pair_config(&pair, fn, r[1], n, 1, &v);
            writes++;
        } else if (type == 'F') {
            if (!get(f, r, 12))
                break;
            uint32_t h = frame_hash(argc == 3 ? argv[2] : NULL, r[0], r[1]);
            frames++;
            if (h != r[2] && differ++ < 10)
                fprintf(stderr, "frame %u of chip %u: recorded %08x, repeated %08x\n", r[1], r[0], r[2], h);
        } else {
            fprintf(stderr, "vsa100-replay: unknown record %02x\n", type);
            break;
        }
    }
    pclose(f);
    printf("vsa100-replay: %llu writes, %llu service steps (%llu calls short), %llu frames, %llu differ; chip 0: "
           "triangles %u, swaps %llu\n", writes, steps, short_service, frames, differ, chip[0].r3[0x97],
           (unsigned long long)chip[0].raster.swaps_done);
    for (unsigned c = 0; c < 2; c++) {
        PtVsaGpuStats s;
        pt_vsa100_gpu_stats(&chip[c], &s);
        if (s.batches)
            printf("chip %u: %llu triangles, %llu of them textured, in %llu batches (%llu drawn on the CPU); left to "
                   "the walk: texture %llu, stipple %llu, AA %llu, SLI %llu, outside the buffers %llu\n",
                   c, (unsigned long long)s.triangles, (unsigned long long)s.textured, (unsigned long long)s.batches,
                   (unsigned long long)s.cpu_batches, (unsigned long long)s.cpu[PT_VSA_CPU_TEXTURE],
                   (unsigned long long)s.cpu[PT_VSA_CPU_STIPPLE], (unsigned long long)s.cpu[PT_VSA_CPU_AA],
                   (unsigned long long)s.cpu[PT_VSA_CPU_SLI], (unsigned long long)s.cpu[PT_VSA_CPU_RANGE]);
        if (s.batches)
            printf("chip %u batches drawn for: other %llu, swap %llu, read %llu, texture %llu, lfb %llu, touch %llu, "
                   "walk %llu, change %llu, full %llu, 2D %llu, nop %llu, stipple %llu\n",
                   c, (unsigned long long)s.flushes[0], (unsigned long long)s.flushes[1],
                   (unsigned long long)s.flushes[2], (unsigned long long)s.flushes[3], (unsigned long long)s.flushes[4],
                   (unsigned long long)s.flushes[5], (unsigned long long)s.flushes[6], (unsigned long long)s.flushes[7],
                   (unsigned long long)s.flushes[8], (unsigned long long)s.flushes[9],
                   (unsigned long long)s.flushes[10], (unsigned long long)s.flushes[11]);
    }
    return differ ? 1 : 0;
}
