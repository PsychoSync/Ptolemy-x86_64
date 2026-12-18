/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The GPU path of the VSA-100 model: triangles after setup collect in a batch with the states they were drawn in;
 * the batch is drawn into linear copies of the colour and aux buffers by the pipeline of pt_vsa100_pipe.h, on the
 * GPU (the backend) or, failing that, on the CPU. The texture units read their texels from the card's memory in
 * place, as it was before the batch: no triangle of a batch reads texels the batch has drawn. The card's memory is
 * whole again at every point where anything but a triangle reads or writes it: nothing outside this path knows about
 * batches. */
#ifndef PT_VSA100_GPU_H
#define PT_VSA100_GPU_H
#include "pt_vsa100.h"
#include "pt_vsa100_pipe.h"
enum {
    PT_VSA_BATCH_TRIS = 4096,
    PT_VSA_BATCH_STATES = 256,
    PT_VSA_BATCH_TABLES = 16
};
typedef struct PtVsaBatch {
    const PtVsaTri *tri; /* in drawing order; tri[i].state indexes state[] */
    const PtVsaState *state;
    const PtVsaTmuTable *table; /* the palettes and NCC tables: state[j].tmu[u].table indexes table[] */
    const uint8_t *ram; /* the card's memory, PT_VSA_RAM bytes: the texels */
    unsigned tris, states, tables;
    /* Both buffers as rows of words of `bytes` bytes (2 or 4), `width` words a row, `rows` rows, a pixel of the
     * card's buffer at [row * width + x]. Only the pixels in the boxes of the triangles hold the card's memory. */
    unsigned width, rows, bytes;
    void *color, *aux;
    uint32_t add[PT_VSA_ADDS]; /* the counters of the batch; the backend adds to them */
} PtVsaBatch;
typedef struct PtVsaGpuBackend {
    void *ctx;
    /* Memory for both buffers of at least width x rows words of `bytes` bytes, readable and writable by the CPU
     * between draws; valid until the next call. 0: none. */
    int (*surfaces)(void *ctx, unsigned width, unsigned rows, unsigned bytes, void **color, void **aux);
    /* Draws the batch into that memory and returns when the memory holds the result. 0: it could not; the CPU
     * draws the batch again from the card's memory. */
    int (*draw)(void *ctx, PtVsaBatch *);
    /* Or (b6-c364): starts drawing the batch and returns; the memory from surfaces stays the batches' until wait, which
     * returns when every batch started holds its result, their counters added into add. Batches run in order; the
     * batch's records are copied before submit returns. 0 from submit: not started (the CPU draws it); from wait: a
     * batch failed (its pixels and counts are lost). surfaces is not called while batches are started. */
    int (*submit)(void *ctx, PtVsaBatch *);
    int (*wait)(void *ctx, uint32_t add[PT_VSA_ADDS]);
} PtVsaGpuBackend;
/* Why a batch was drawn (PtVsaGpuStats.flushes): every draw costs a trip to the GPU and back on the CPU's thread. */
enum {
    PT_VSA_FLUSH_OTHER, /* pt_vsa100_gpu_flush: the end, the view */
    PT_VSA_FLUSH_SWAP, /* swapbufferCMD */
    PT_VSA_FLUSH_READ, /* a read of a counter or the stipple */
    PT_VSA_FLUSH_TEXTURE, /* a texture download into texels the batch samples or pixels it draws */
    PT_VSA_FLUSH_LFB, /* the 3D LFB port */
    PT_VSA_FLUSH_TOUCH, /* pt_vsa100_gpu_touch: the view, a shown surface at a retrace */
    PT_VSA_FLUSH_WALK, /* a triangle the CPU walks */
    PT_VSA_FLUSH_CHANGE, /* other buffers, depth of pixels, stipple steps, tables, texels the batch drew */
    PT_VSA_FLUSH_FULL, /* triangles or states */
    PT_VSA_FLUSH_2D, /* a 2D operation */
    PT_VSA_FLUSH_NOP, /* nopCMD clearing the counters */
    PT_VSA_FLUSH_STIPPLE, /* a stipple write while the batch's triangles step it */
    PT_VSA_FLUSH_REASONS
};
typedef struct PtVsaGpuStats {
    uint64_t triangles, batches, cpu_batches; /* drawn through batches; batches; those the backend did not draw */
    uint64_t flushes[PT_VSA_FLUSH_REASONS]; /* the batches by why they were drawn */
    uint64_t textured; /* of the triangles drawn through batches */
    uint64_t cpu[PT_VSA_CPU_REASONS]; /* triangles left to the walk on the CPU, by PT_VSA_CPU_* */
} PtVsaGpuStats;
/* Turns the path on for a card; a NULL backend draws the batches on the CPU. 0: no memory. */
int pt_vsa100_gpu_attach(PtVsa100 *, const PtVsaGpuBackend *);
/* AA with two passes a chip (aaCtrl bit 28: 3dfx's 4 samples on two chips): the second pass's triangles and fills are
 * batches of their own, drawn by a backend of their own - make gives it (pt_vsa100_metal; NULL: on the CPU) when the
 * first such triangle comes. Without this call, or when make fails, both passes are walked on the CPU. */
void pt_vsa100_gpu_second(PtVsa100 *, int (*make)(PtVsaGpuBackend *));
/* Back to the walk on the CPU, the open batch drawn first. */
void pt_vsa100_gpu_detach(PtVsa100 *);
/* The batch into the card's memory and counters (why: PT_VSA_FLUSH_*; a full batch and a swap may stay in the copies
 * until a sync - with the CPU's walk and a backend that submits). */
void pt_vsa100_gpu_flush(PtVsa100 *);
void pt_vsa100_gpu_flush_for(PtVsa100 *, unsigned why);
/* A 2D fill that only stores a word of n bytes in every pixel of columns x0..x1 of rows y0..y1 of a surface (base;
 * stride as the 3D registers have it, bit 15: tiled): 1 when the surface is a buffer the 3D registers name and the
 * fill went among the batch's records, drawn with them in its turn; 0: it is the caller's to do. */
int pt_vsa100_gpu_words(PtVsa100 *, uint32_t base, uint32_t stride, unsigned n, int x0, int y0, int x1, int y1,
                        uint32_t word);
/* The same when the bytes at an address of the card's memory are among those the batch draws or the texels it reads. */
void pt_vsa100_gpu_touch(PtVsa100 *, uint32_t address, unsigned bytes);
/* As pt_vsa100_gpu_touch, counted under `why` (PT_VSA_FLUSH_*). */
void pt_vsa100_gpu_touch_for(PtVsa100 *, uint32_t address, unsigned bytes, unsigned why);
/* The same before a write of the stipple register: when a triangle of the batch steps it. */
void pt_vsa100_gpu_stipple(PtVsa100 *);
/* The batches drawn and their pixels back in the card's memory, the open batch left open: before the display reads
 * the memory. */
void pt_vsa100_gpu_sync(PtVsa100 *);
void pt_vsa100_gpu_stats(const PtVsa100 *, PtVsaGpuStats *);
/* The batch on the CPU: what a backend's draw does. */
void pt_vsa100_batch_run(PtVsaBatch *);
/* The Metal backend (vsa100_metal.mm): one for each card. 0: no Metal device or the shader did not build. */
int pt_vsa100_metal(PtVsaGpuBackend *);
#endif
