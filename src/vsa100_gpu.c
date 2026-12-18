/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Batches of triangles for the GPU path (pt_vsa100_gpu.h): what goes into a batch, when it is drawn, and the copies
 * between the card's tiled or linear buffers and the linear ones the batch is drawn into. Texels are read from the
 * card's memory when the batch is drawn: a write to them by the guest has the batch drawn first, and so has a
 * triangle whose texels an earlier triangle of the batch drew over. */
#include "pt_vsa100_gpu.h"
#include "vsa100_pixel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The shader reads the records as they lie in the model's memory (vsa100_metal.metal asserts the same sizes). */
_Static_assert(sizeof(PtVsaTri) == 328 && sizeof(PtVsaState) == 408 && sizeof(PtVsaTmuTable) == 1120 &&
                       PT_VSA_MEM_BYTES + 0u == PT_VSA_RAM + 0u,
               "the records of a batch and the card's memory are shared with the GPU");
typedef struct {
    uint32_t base, stride; /* the registers */
    /* SLI (sliCtrl): the chip draws its own lines only, and its memory holds them row under row (pt_vsa_sli_row).
     * The copies stay whole pictures - a pixel of row y at row y - and the rows of the other chip's lines in them are
     * never drawn, read or written back. top: the line of buffer row 0 when the origin is at the bottom, else -1. */
    uint32_t sli;
    int top;
    unsigned width, rows; /* the pixels a row holds before it runs into the next, the rows inside the memory */
    unsigned used, lo, hi; /* by the batch: the bytes of the memory its pixels lie in */
    PtVsaBox box; /* the pixels of the triangles that use the buffer: columns and buffer rows */
} Buffer;
typedef struct {
    uint32_t lo, hi; /* the bytes of the memory the texels of a unit lie in; hi 0: none */
} Texels;
struct PtVsaGpu {
    PtVsaGpuBackend backend;
    PtVsaTri tri[PT_VSA_BATCH_TRIS];
    PtVsaState state[PT_VSA_BATCH_STATES];
    PtVsaTmuTable table[PT_VSA_BATCH_TABLES];
    Texels texels[PT_VSA_BATCH_STATES][2], all; /* of each state's units; all of them */
    unsigned tris, states, tables, bytes;
    unsigned turns; /* a triangle of the batch steps the stipple register: its value is not known before the draw */
    unsigned open; /* only fills of the aux buffer so far: the colour buffer is the next record's */
    PtVsaBox box; /* all the pixels of the batch */
    Buffer buffer[2]; /* colour, aux */
    void *own[2]; /* the linear memory when the backend has none */
    size_t own_bytes;
    PtVsaGpuStats stats;
    /* Residency (the CPU's walk and a backend that submits; one that draws and returns, as the tests' with failures,
     * keeps the copies in and out of every batch): the linear copies keep the buffers' pixels from batch to batch -
     * res[i] holds their layout and box, newer than the card's memory - and give them back at the next point where
     * anything but a batch reads or writes the memory (gpu_sync). Unreal's flyby waited on the GPU in a fifth of its
     * vCPU time for batches ended only because they were full (b6-031a sample). */
    int resident;
    Buffer res[2];
    unsigned res_width, res_rows, res_bytes;
    void *surface[2];
    unsigned pending; /* batches submitted and not waited for */
    unsigned flight_turns; /* a triangle of the batches since the sync steps the stipple register */
    Texels flight; /* the texels they read */
    uint32_t add[PT_VSA_ADDS]; /* their counters */
    uint32_t apart_sli; /* the last line mapping asked about (rows_apart) and the answer */
    int apart_top, apart_is;
    /* AA (aaCtrl bit 28): a triangle is drawn twice, the second time into the secondary buffers. Those passes collect
     * in batches of their own, drawn by a backend of their own into copies of their own - `second`, made by `make`
     * at the first such triangle. The two draw other bytes of the memory and add to the same counters, so the order
     * between them does not show; where one reads what the other draws, the other is drawn first (yields). */
    struct PtVsaGpu *second, *first; /* of the first: the second's; of the second: the first's */
    int (*make)(PtVsaGpuBackend *);
    int two; /* AA's second pass in batches (pt_vsa100_gpu_second) */
};
static int resides(const struct PtVsaGpu *g) {
    return !g->backend.draw || g->backend.submit;
}

/* Whether the chip draws buffer row y. */
static int owned(const Buffer *b, int y) {
    return pt_vsa_owns_line(b->sli, b->top < 0 ? y : b->top - y);
}
/* The line mapping of a state as the buffers have it. */
static void lines(Buffer *b, const PtVsaState *s) {
    b->sli = s->sli & (1u << 26) ? s->sli & 0x7ffffff : 0;
    b->top = b->sli && (s->fbz & (1u << 17)) ? (int)s->y_origin : -1;
}
/* Whether the rows the chip draws lie apart in its memory, in their order: then a copy's rows and the memory's are
 * one to one. Not so for a mapping that is not SLI's (a mask that does not match the bits dropped, an origin that
 * turns the bands over unevenly): two lines share a row, each pixel reads what the other line wrote - the walk's. */
static int rows_apart(struct PtVsaGpu *g, const Buffer *b) {
    if (!b->sli)
        return 1;
    if (g->apart_sli != b->sli || g->apart_top != b->top) {
        int last = -1, ok = 1;
        for (int y = 0; y <= (b->top < 0 ? 4095 : b->top) && ok; y++)
            if (owned(b, y)) {
                ok = (int)pt_vsa_sli_row(b->sli, (unsigned)y) > last;
                last = (int)pt_vsa_sli_row(b->sli, (unsigned)y);
            }
        g->apart_sli = b->sli;
        g->apart_top = b->top;
        g->apart_is = ok;
    }
    return g->apart_is;
}
/* The first and the last of rows y0..y1 the chip draws; 0: none. */
static int span(const Buffer *b, int *y0, int *y1) {
    while (*y0 <= *y1 && !owned(b, *y0))
        ++*y0;
    while (*y1 >= *y0 && !owned(b, *y1))
        --*y1;
    return *y0 <= *y1;
}
/* A stride register as the addresses read it (pt_vsa_addr). */
static uint32_t pitch(uint32_t stride) {
    return stride & 0x8000 ? 0x8000 | (stride & 127) : stride & 0x3ff0;
}
/* A register pair as a buffer: its width in pixels and the rows that lie wholly inside the memory. */
static void describe(Buffer *b, uint32_t base, uint32_t stride, unsigned n, const PtVsaState *s) {
    uint32_t at = base & 0x3fffff0, left = PT_VSA_RAM - at;
    *b = (Buffer){.base = base, .stride = stride};
    lines(b, s);
    if (stride & 0x8000) {
        unsigned tiles = stride & 127;
        b->width = tiles * 128 / n;
        b->rows = tiles ? left / (tiles * 4096) * 32 : 0;
    } else {
        unsigned pitch = stride & 0x3ff0;
        b->width = pitch / n;
        b->rows = pitch && left >= b->width * n ? (left - b->width * n) / pitch + 1 : 0;
    }
    if (b->rows > 4096)
        b->rows = 4096;
}
/* The smallest box holding both. */
static PtVsaBox join(PtVsaBox a, PtVsaBox b) {
    a.x0 = b.x0 < a.x0 ? b.x0 : a.x0;
    a.y0 = b.y0 < a.y0 ? b.y0 : a.y0;
    a.x1 = b.x1 > a.x1 ? b.x1 : a.x1;
    a.y1 = b.y1 > a.y1 ? b.y1 : a.y1;
    return a;
}
/* A box more of buffer b in the batch: the box grows, and the bytes it spans in memory (whole tile rows when tiled)
 * with it. */
static void include(Buffer *b, PtVsaBox box, unsigned n) {
    b->box = b->used ? join(b->box, box) : box;
    b->used = 1;
    /* the bytes from the first row of the box (of its tiles) to the end of the last - of the rows the chip draws */
    unsigned at = b->base & 0x3fffff0;
    int first = b->box.y0, last = b->box.y1;
    if (!span(b, &first, &last)) {
        b->lo = b->hi = at; /* none of them: no byte */
        return;
    }
    unsigned y0 = pt_vsa_sli_row(b->sli, (unsigned)first), y1 = pt_vsa_sli_row(b->sli, (unsigned)last);
    if (b->stride & 0x8000) {
        unsigned band = (b->stride & 127) * 4096;
        b->lo = at + y0 / 32 * band;
        b->hi = at + (y1 / 32 + 1) * band;
    } else {
        b->lo = at + y0 * (b->stride & 0x3ff0);
        b->hi = at + y1 * (b->stride & 0x3ff0) + b->width * n;
    }
}
/* The pixels of a box of a buffer between the card's memory and the linear copy, a run inside a tile at a time. */
static void transfer_box(PtVsa100 *v, const Buffer *b, PtVsaBox box, unsigned n, uint8_t *linear, unsigned width,
                         int to_card) {
    for (int y = box.y0; y <= box.y1; y++)
        for (int x = box.x0; x <= box.x1 && owned(b, y);) {
            unsigned at = 0, run = (unsigned)(box.x1 - x + 1);
            pt_vsa_addr(b->base, b->stride, n, b->sli, x, y, &at);
            if (b->stride & 0x8000) {
                unsigned room = (128 - (unsigned)x * n % 128) / n;
                run = run < room ? run : room;
            }
            uint8_t *copy = linear + ((size_t)y * width + (unsigned)x) * n;
            if (to_card)
                memcpy(v->ram + at, copy, run * n);
            else
                memcpy(copy, v->ram + at, run * n);
            x += (int)run;
        }
}
static void transfer(PtVsa100 *v, const Buffer *b, unsigned n, uint8_t *linear, unsigned width, int to_card) {
    transfer_box(v, b, b->box, n, linear, width, to_card);
}
void pt_vsa100_batch_run(PtVsaBatch *b) {
    for (unsigned i = 0; i < b->tris; i++) {
        const PtVsaTri *t = &b->tri[i];
        const PtVsaState *s = &b->state[t->state];
        PtVsaBox box = pt_vsa_tri_rows(t, s);
        for (int y = box.y0; y <= box.y1; y++)
            for (int x = box.x0; x <= box.x1; x++) {
                size_t at = (size_t)y * b->width + (unsigned)x;
                uint32_t color, aux;
                if (b->bytes == 4) {
                    color = ((uint32_t *)b->color)[at];
                    aux = ((uint32_t *)b->aux)[at];
                } else {
                    color = ((uint16_t *)b->color)[at];
                    aux = ((uint16_t *)b->aux)[at];
                }
                PtVsaPixel p = pt_vsa_pipe_surface(t, s, b->table, b->ram, x, y, color, aux);
                if (b->bytes == 4) {
                    ((uint32_t *)b->color)[at] = p.color;
                    ((uint32_t *)b->aux)[at] = p.aux;
                } else {
                    ((uint16_t *)b->color)[at] = (uint16_t)p.color;
                    ((uint16_t *)b->aux)[at] = (uint16_t)p.aux;
                }
                for (unsigned k = 0; k < 6; k++)
                    b->add[k] += !!(p.flags & (PT_VSA_PX_CHROMA_FAIL << k));
                b->add[PT_VSA_ADD_STIPPLE] += p.flags & PT_VSA_PX_ADVANCE;
            }
    }
}
/* The counters and the stipple steps of drawn batches into the registers. */
static void counters(PtVsa100 *v, const uint32_t *add) {
    static const unsigned counter[] = {CHROMA_FAIL, DEPTH_FAIL, ALPHA_FAIL, PIX_OUT, ST_FAIL, PIX_IN};
    for (unsigned i = 0; i < 6; i++)
        v->r3[counter[i]] = (v->r3[counter[i]] + add[i]) & 0xffffff;
    unsigned turn = add[PT_VSA_ADD_STIPPLE] & 31;
    v->r3[STIPPLE] = v->r3[STIPPLE] << turn | (turn ? v->r3[STIPPLE] >> (32 - turn) : 0);
}
/* The batches submitted done, their counters added up. */
static void settle(struct PtVsaGpu *g) {
    if (!g->pending)
        return;
    uint32_t add[PT_VSA_ADDS] = {0};
    if (!g->backend.wait(g->backend.ctx, add)) {
        static unsigned shown;
        if (shown++ < 4)
            fprintf(stderr, "voodoo5 gpu: a submitted batch failed: its pixels and counters are lost\n");
    }
    for (unsigned k = 0; k < PT_VSA_ADDS; k++)
        g->add[k] += add[k];
    g->pending = 0;
}
/* The batches submitted done, their counters in the registers and the resident pixels back in the card's memory. */
static void flush_one(PtVsa100 *v, struct PtVsaGpu *g, unsigned why);
static void gpu_sync(PtVsa100 *v, struct PtVsaGpu *g);
static int overlap(Texels t, uint32_t lo, uint32_t hi);
static int sampled(const struct PtVsaGpu *g, uint32_t lo, uint32_t hi);
/* The bytes of the memory context g has pixels of buffer i for that are not in the memory yet, or is to have: the
 * open batch's and the resident copy's - the copy grows into the box around both (bring). */
static int holds(const struct PtVsaGpu *g, unsigned i, uint32_t *lo, uint32_t *hi) {
    const Buffer *b = &g->buffer[i], *r = &g->res[i];
    int batch = g->tris && b->used, copy = g->resident && r->used;
    *lo = batch && (!copy || b->lo < r->lo) ? b->lo : r->lo;
    *hi = batch && (!copy || b->hi > r->hi) ? b->hi : r->hi;
    return batch || copy;
}
/* The two passes of AA are two contexts, each with batches and copies of its own. Before context g reads texels from
 * bytes lo..hi-1 of the memory, or (writes) comes to hold them: what the other context holds there is drawn and in
 * the memory, and so are its batches that read texels there. The contexts never hold the same bytes. */
static void yields(PtVsa100 *v, struct PtVsaGpu *g, uint32_t lo, uint32_t hi, int writes) {
    struct PtVsaGpu *o = g->first ? g->first : g->second;
    if (!o || lo >= hi)
        return;
    int due = writes && ((o->tris && sampled(o, lo, hi)) || (o->pending && overlap(o->flight, lo, hi)));
    for (unsigned i = 0; i < 2; i++) {
        uint32_t from, to;
        due |= holds(o, i, &from, &to) && lo < to && hi > from;
    }
    if (due)
        flush_one(v, o, PT_VSA_FLUSH_CHANGE);
}
static void gpu_sync(PtVsa100 *v, struct PtVsaGpu *g) {
    settle(g);
    if (g->resident) {
        pt_vsa100_view_reclaim(v); /* the card's memory changes under any granule over it */
        for (unsigned i = 0; i < 2; i++)
            if (g->res[i].used)
                transfer(v, &g->res[i], g->res_bytes, g->surface[i], g->res_width, 1);
        g->resident = 0;
    }
    counters(v, g->add);
    memset(g->add, 0, sizeof g->add);
    g->flight = (Texels){0, 0};
    g->flight_turns = 0;
}
void pt_vsa100_gpu_sync(PtVsa100 *v) {
    for (struct PtVsaGpu *g = v->gpu; g; g = g->second)
        if (resides(g))
            gpu_sync(v, g);
}
static int meets(const Buffer *a, const Buffer *b) {
    return a->used && b->used && a->lo < b->hi && b->lo < a->hi;
}
/* The pixels of buffer i the batch draws that the copy does not hold yet - its box less the resident one, up to four
 * bands - from the card's memory, which the batches since the last sync have not written there. A GPU stores whole
 * tiles of what it draws, bands of the copy too: they are written once the batches submitted are done. */
static void bring(PtVsa100 *v, struct PtVsaGpu *g, unsigned i) {
    Buffer *b = &g->buffer[i], *r = &g->res[i];
    if (!r->used) {
        transfer(v, b, g->res_bytes, g->surface[i], g->res_width, 0);
        *r = *b;
        return;
    }
    PtVsaBox o = r->box, u = join(o, b->box);
    PtVsaBox band[4] = {{u.x0, u.y0, u.x1, o.y0 - 1}, {u.x0, o.y1 + 1, u.x1, u.y1}, {u.x0, o.y0, o.x0 - 1, o.y1},
                        {o.x1 + 1, o.y0, u.x1, o.y1}};
    for (unsigned k = 0; k < 4; k++)
        if (band[k].x0 <= band[k].x1 && band[k].y0 <= band[k].y1) {
            settle(g);
            transfer_box(v, r, band[k], g->res_bytes, g->surface[i], g->res_width, 0);
        }
    include(r, b->box, g->res_bytes);
}
/* The batch drawn into the resident copies: on the CPU at once, or submitted to the backend and waited for at the next
 * sync. A batch whose buffers lie otherwise than the resident ones, or need larger copies, syncs first. */
static void submit(PtVsa100 *v, struct PtVsaGpu *g, PtVsaBatch *batch) {
    for (unsigned i = 0; i < 2 && g->resident; i++) {
        const Buffer *b = &g->buffer[i], *r = &g->res[i];
        if (meets(b, &g->res[1 - i]) ||
            (b->used && r->used &&
             (b->base != r->base || b->stride != r->stride || b->sli != r->sli || b->top != r->top)))
            gpu_sync(v, g);
    }
    if (g->resident && (batch->width != g->res_width || batch->bytes != g->res_bytes || batch->rows > g->res_rows))
        gpu_sync(v, g);
    if (!g->resident) {
        void *color = NULL, *aux = NULL;
        /* rows to spare: a frame's batches reach lower and lower, and larger copies would sync them */
        batch->rows = batch->rows < 1024 ? 1024 : batch->rows;
        if (g->backend.submit) {
            if (!g->backend.surfaces(g->backend.ctx, batch->width, batch->rows, batch->bytes, &color, &aux))
                color = aux = NULL;
        } else {
            size_t need = (size_t)batch->width * batch->rows * batch->bytes;
            if (need > g->own_bytes) {
                free(g->own[0]);
                free(g->own[1]);
                g->own[0] = malloc(need);
                g->own[1] = malloc(need);
                g->own_bytes = g->own[0] && g->own[1] ? need : 0;
            }
            color = g->own[0];
            aux = g->own[1];
        }
        if (!color || !aux)
            return; /* without memory the batch is lost: there is nowhere to draw it */
        g->surface[0] = color;
        g->surface[1] = aux;
        g->res_width = batch->width;
        g->res_rows = batch->rows;
        g->res_bytes = batch->bytes;
        g->res[0].used = g->res[1].used = 0;
        g->resident = 1;
    }
    for (unsigned i = 0; i < 2; i++)
        if (g->buffer[i].used)
            bring(v, g, i);
    batch->color = g->surface[0];
    batch->aux = g->surface[1];
    batch->width = g->res_width;
    batch->rows = g->res_rows;
    g->flight_turns |= g->turns; /* the steps reach the register at the sync */
    if (g->backend.submit && g->backend.submit(g->backend.ctx, batch)) {
        g->pending++;
        g->flight.lo = g->flight.hi && g->flight.lo < g->all.lo ? g->flight.lo : g->all.lo;
        g->flight.hi = g->flight.hi > g->all.hi ? g->flight.hi : g->all.hi;
        return;
    }
    settle(g); /* a backend that refused the batch: the batches before it first, then this one on the CPU */
    pt_vsa100_batch_run(batch);
    g->stats.cpu_batches++;
    for (unsigned k = 0; k < PT_VSA_ADDS; k++)
        g->add[k] += batch->add[k];
}
/* A backend that draws and returns: the copies in and out of the card's memory around every batch. */
static void draw_now(PtVsa100 *v, struct PtVsaGpu *g, PtVsaBatch *batch) {
    Buffer *c = &g->buffer[0], *a = &g->buffer[1];
    if (!g->backend.surfaces(g->backend.ctx, batch->width, batch->rows, batch->bytes, &batch->color, &batch->aux))
        return; /* without memory the batch is lost: there is nowhere to draw it */
    pt_vsa100_view_reclaim(v); /* the batch writes the card's memory: granules over it would go stale */
    if (c->used)
        transfer(v, c, g->bytes, batch->color, batch->width, 0);
    if (a->used)
        transfer(v, a, g->bytes, batch->aux, batch->width, 0);
    if (!g->backend.draw(g->backend.ctx, batch)) { /* a draw that failed may have left some of its pixels */
        if (c->used)
            transfer(v, c, g->bytes, batch->color, batch->width, 0);
        if (a->used)
            transfer(v, a, g->bytes, batch->aux, batch->width, 0);
        memset(batch->add, 0, sizeof batch->add);
        pt_vsa100_batch_run(batch);
        g->stats.cpu_batches++;
    }
    if (c->used)
        transfer(v, c, g->bytes, batch->color, batch->width, 1);
    if (a->used)
        transfer(v, a, g->bytes, batch->aux, batch->width, 1);
    counters(v, batch->add);
}
void pt_vsa100_gpu_flush(PtVsa100 *v) {
    pt_vsa100_gpu_flush_for(v, PT_VSA_FLUSH_OTHER);
}
/* The open batch drawn; but for a full batch and a swap (the display syncs at its period, vsa_present), the memory and
 * the counters whole again. */
void pt_vsa100_gpu_flush_for(PtVsa100 *v, unsigned why) {
    for (struct PtVsaGpu *g = v->gpu; g; g = g->second)
        flush_one(v, g, why);
}
static void flush_one(PtVsa100 *v, struct PtVsaGpu *g, unsigned why) {
    if (g->tris) {
        g->stats.flushes[why < PT_VSA_FLUSH_REASONS ? why : PT_VSA_FLUSH_OTHER]++;
        Buffer *c = &g->buffer[0], *a = &g->buffer[1];
        PtVsaBatch batch = {.tri = g->tri,
                            .state = g->state,
                            .table = g->table,
                            .ram = v->ram,
                            .tris = g->tris,
                            .states = g->states,
                            .tables = g->tables,
                            .bytes = g->bytes};
        /* as wide as the buffers the batch uses, so that the width stays the same from batch to batch */
        batch.width = c->used && c->width > batch.width ? c->width : batch.width;
        batch.width = a->used && a->width > batch.width ? a->width : batch.width;
        batch.width = ((batch.width ? batch.width : (unsigned)g->box.x1 + 1) + 63) & ~63u;
        batch.rows = ((unsigned)g->box.y1 + 64) & ~63u;
        if (resides(g)) {
            pt_vsa100_view_reclaim(v); /* granules over the batch's pixels: the guest is to ask for them (touch) */
            submit(v, g, &batch);
        } else
            draw_now(v, g, &batch);
        g->stats.batches++;
        g->stats.triangles += g->tris;
        g->tris = g->states = g->tables = g->turns = 0;
        g->all = (Texels){0, 0};
        c->used = a->used = 0;
    }
    if (resides(g) && why != PT_VSA_FLUSH_FULL && why != PT_VSA_FLUSH_SWAP)
        gpu_sync(v, g);
}
static int overlap(Texels t, uint32_t lo, uint32_t hi) {
    return lo < t.hi && hi > t.lo;
}
/* Whether bytes lo..hi-1 of the memory hold texels of the batch. */
static int sampled(const struct PtVsaGpu *g, uint32_t lo, uint32_t hi) {
    for (unsigned k = 0; k < g->states; k++)
        if (overlap(g->texels[k][0], lo, hi) || overlap(g->texels[k][1], lo, hi))
            return 1;
    return 0;
}
/* Whether no pixel of a textured triangle can be refused by the texture units - the walk on the CPU stops the
 * command stream at such a pixel - and the bytes of the memory each unit's texels lie in. */
static int texels(const PtVsaTri *t, const PtVsaState *s, Texels out[2]) {
    for (unsigned i = 0; i <= pt_vsa_tex_first(s); i++) {
        const PtVsaTmuState *u = &s->tmu[i];
        if (!pt_vsa_tex_usable(u))
            return 0;
        /* A W of 0 is refused: the same sign at the three vertices, 16 W there inside 64 bits. W is linear, so every pixel
         * the triangle covers (its centre at 16 x + 8 in 12.4, inside the triangle) has a W between the vertices': of
         * their sign, not 0, no wider. The corners of the box were asked before - outside the triangle a perspective
         * plane runs through 0, and UT's close walls and sky went to the walk (u758zzm8d3 C2: 12 535 triangles, 73 % of
         * the vCPU thread, 8 frames a second). */
        if (u->mode & 1) {
            for (unsigned v = 0, negative = 0; v < 3; v++) {
                __int128 w = (__int128)t->plane[0][8 + 3 * i] * 16;
                w += (__int128)t->plane[1][8 + 3 * i] * (t->xy[2 * v] - 8 - 16 * t->ax);
                w += (__int128)t->plane[2][8 + 3 * i] * (t->xy[2 * v + 1] - 8 - 16 * t->ay);
                if (!w || w > INT64_MAX || w < INT64_MIN || (v && (w < 0) != negative))
                    return 0;
                negative = w < 0;
            }
        }
        /* every level the level of detail can choose, each whole inside the memory */
        PtVsaTexRange range = pt_vsa_tex_range(u->lod);
        uint64_t lo = PT_VSA_RAM, hi = 0;
        for (unsigned q = range.lo / 4; q <= range.hi / 4; q++) {
            unsigned l = pt_vsa_tex_stored(u->lod, q);
            unsigned rows = pt_vsa_tex_extent(u->mode, u->lod, l, 1), pitch = pt_vsa_tex_extent(u->mode, u->lod, l, 0);
            uint64_t from = u->level[l], to = from + (uint64_t)rows * pitch;
            if (u->base[0] & 1) { /* the tiles from the first byte of the rectangle to the last */
                uint64_t x = u->level[l] & 0xffff, y = u->level[l] >> 16, tiles = u->base[0] >> 25;
                uint64_t base = pt_vsa_tex_base(u, (u->lod & (1u << 24)) ? (l < 3 ? l : 3) : 0);
                from = base + ((y / 32) * tiles + x / 128) * 4096;
                to = base + (((y + rows - 1) / 32) * tiles + (x + pitch - 1) / 128 + 1) * 4096;
            }
            if (to > PT_VSA_RAM)
                return 0;
            lo = from < lo ? from : lo;
            hi = to > hi ? to : hi;
        }
        out[i] = (Texels){(uint32_t)lo, (uint32_t)hi};
    }
    return 1;
}
/* A format whose texels index the palette or an NCC table. */
static int tabled(uint32_t mode) {
    unsigned f = (mode >> 8) & 15;
    return !(mode >> 31) && (f == 1 || f == 5 || f == 6 || f == 9 || f == 14);
}
/* The batch's copy of this palette or NCC table; -1 when it has none yet. */
static int find(const struct PtVsaGpu *g, const PtVsaTmuTable *table) {
    for (unsigned k = g->tables; k-- > 0;)
        if (!memcmp(&g->table[k], table, sizeof *table))
            return (int)k;
    return -1;
}
/* The tables of a state's units into the batch, which has room for them, and their places into the state. */
static void tables(struct PtVsaGpu *g, const PtVsaTmuTable *const table[2], PtVsaState *s) {
    for (unsigned i = 0; i < 2; i++) {
        int k = table[i] ? find(g, table[i]) : 0;
        if (k < 0) {
            k = (int)g->tables++;
            g->table[k] = *table[i];
        }
        s->tmu[i].table = (uint32_t)k;
    }
}
void pt_vsa100_gpu_touch(PtVsa100 *v, uint32_t address, unsigned bytes) {
    pt_vsa100_gpu_touch_for(v, address, bytes, PT_VSA_FLUSH_TOUCH);
}
static void touch_one(PtVsa100 *v, struct PtVsaGpu *g, uint32_t address, unsigned bytes, unsigned why);
void pt_vsa100_gpu_touch_for(PtVsa100 *v, uint32_t address, unsigned bytes, unsigned why) {
    for (struct PtVsaGpu *g = v->gpu; g; g = g->second)
        touch_one(v, g, address, bytes, why);
}
static void touch_one(PtVsa100 *v, struct PtVsaGpu *g, uint32_t address, unsigned bytes, unsigned why) {
    if (!g->tris && !g->resident && !g->pending)
        return;
    uint32_t end = address + bytes;
    for (unsigned i = 0; i < 2 && g->tris; i++)
        if (g->buffer[i].used && address < g->buffer[i].hi && end > g->buffer[i].lo) {
            flush_one(v, g, why);
            return;
        }
    if (g->tris && address < g->all.hi && end > g->all.lo && sampled(g, address, end)) {
        flush_one(v, g, why);
        return;
    }
    /* pixels the copies hold for the card's memory, texels submitted batches have still to read */
    int due = g->pending && overlap(g->flight, address, end);
    for (unsigned i = 0; i < 2 && g->resident; i++)
        due |= g->res[i].used && address < g->res[i].hi && end > g->res[i].lo;
    if (due)
        gpu_sync(v, g);
}
/* Whether a batch drawn or to be drawn steps the stipple register: its value is not known before. */
static int turning(const PtVsa100 *v) {
    for (const struct PtVsaGpu *g = v->gpu; g; g = g->second)
        if ((g->tris && g->turns) || g->flight_turns)
            return 1;
    return 0;
}
void pt_vsa100_gpu_stipple(PtVsa100 *v) {
    if (turning(v))
        pt_vsa100_gpu_flush_for(v, PT_VSA_FLUSH_STIPPLE);
}
/* The context of AA's second pass; NULL without a backend for it. */
static struct PtVsaGpu *second(struct PtVsaGpu *g) {
    if (!g->second && g->two) {
        PtVsaGpuBackend backend = {0};
        struct PtVsaGpu *o = !g->make || g->make(&backend) ? calloc(1, sizeof *o) : NULL;
        if (o) {
            o->backend = backend;
            o->first = g;
            g->second = o;
        } else
            g->two = 0; /* not asked again */
    }
    return g->second;
}
int pt_vsa_gpu_triangle(PtVsa100 *v, const PtVsaTri *t, const PtVsaState *s) {
    struct PtVsaGpu *first = v->gpu, *g = first;
    if (!g)
        return 0;
    unsigned why = pt_vsa_pipe_cpu(s), n = pt_vsa_bytes(s->render);
    /* AA: each pass into the batches of its own context, the second pass into the secondary buffers */
    int pass = (int)v->raster.secondary_pass;
    if (why == PT_VSA_CPU_AA && second(first)) {
        why = 0;
        g = pass ? first->second : first;
    }
    uint32_t base[2] = {pass ? v->raster.secondary[0] : v->r3[COLOR_BASE],
                        pass ? v->raster.secondary[1] : v->r3[AUX_BASE]};
    Buffer now[2];
    describe(&now[0], base[0], v->r3[COLOR_STRIDE], n, s);
    describe(&now[1], base[1], v->r3[AUX_STRIDE], n, s);
    if (!why && !rows_apart(g, &now[1]))
        why = PT_VSA_CPU_SLI;
    PtVsaBox box = pt_vsa_tri_rows(t, s);
    /* A fill writes the stencil by its mask alone and reads no texels. One whose colour buffer is the aux buffer -
     * Glide clears the depth so, UT once a frame, and sets the colour buffer back before its triangles - is a fill
     * of the aux buffer: it leaves the batch's colour buffer to the records around it. */
    int fill = !!(t->flags & PT_VSA_TRI_FILL), aux = !!(t->flags & PT_VSA_TRI_AUX);
    int uses[2] = {!aux && pt_vsa_uses_color(s),
                   pt_vsa_uses_aux(s) || (fill && n == 4 && (s->stencil >> 16 & 255)) || (aux && (s->fbz & 512))};
    int textured = !fill && (s->path & (1u << 27));
    if (aux)
        now[0] = g->tris && !g->open ? g->buffer[0] : now[1];
    int empty = box.x1 < box.x0 || box.y1 < box.y0; /* no pixel centre inside */
    /* every pixel of the box has to be a pixel of each buffer the state uses: the walk on the CPU stops the
     * command stream at the first one outside the memory, and a row wider than the buffer runs into the next */
    if (!why && (box.y0 < 0 || box.x1 >= 4096 || box.y1 >= 4096))
        why = PT_VSA_CPU_RANGE;
    for (unsigned i = 0; i < 2 && !why; i++) {
        int first = box.y0, last = box.y1; /* the last row the chip draws is the lowest in its memory */
        if (uses[i] && (box.x1 >= (int)now[i].width ||
                        (span(&now[i], &first, &last) && pt_vsa_sli_row(now[i].sli, (unsigned)last) >= now[i].rows)))
            why = PT_VSA_CPU_RANGE;
    }
    /* the bytes the triangle draws, and those its texels lie in: apart, or each pixel reads what the one before it
     * wrote, which only the walk does */
    Texels tex[2] = {{0, 0}, {0, 0}};
    for (unsigned i = 0; i < 2 && !why && !empty; i++)
        if (uses[i])
            include(&now[i], box, n);
    /* two buffers in the same bytes of the memory (a fill of the depth through a colour buffer laid out another
     * way): a batch has a copy of each */
    if (!why && now[0].used && now[1].used && now[0].lo < now[1].hi && now[1].lo < now[0].hi)
        why = PT_VSA_CPU_RANGE;
    if (!why && !empty && textured && !texels(t, s, tex))
        why = PT_VSA_CPU_TEXTURE;
    for (unsigned i = 0; i < 2 && !why; i++)
        if (now[i].used && (overlap(tex[0], now[i].lo, now[i].hi) || overlap(tex[1], now[i].lo, now[i].hi)))
            why = PT_VSA_CPU_TEXTURE;
    if (why) {
        first->stats.cpu[why]++;
        pt_vsa100_gpu_flush_for(v, PT_VSA_FLUSH_WALK);
        return 0;
    }
    if (empty)
        return 1;
    /* AA's other pass: its pixels where this triangle's texels lie, and its steps of the stipple register */
    struct PtVsaGpu *other = g->first ? g->first : g->second;
    yields(v, g, tex[0].lo, tex[0].hi, 0);
    yields(v, g, tex[1].lo, tex[1].hi, 0);
    if (other && (s->fbz & 4) && ((other->tris && other->turns) || other->flight_turns))
        flush_one(v, other, PT_VSA_FLUSH_CHANGE);
    const PtVsaTmuTable *table[2] = {NULL, NULL};
    unsigned missing = 0;
    for (unsigned i = 0; textured && i <= pt_vsa_tex_first(s); i++)
        if (tabled(s->tmu[i].mode)) {
            table[i] = &v->texture.unit[i].table;
            missing += find(g, table[i]) < 0;
        }
    /* Texels are read from the card's memory as it is when the batch is drawn: ones the batch has drawn over wait
     * for the batch. (Pixels a later triangle draws over texels do not: the texels are read before.) */
    int apart = 1;
    for (unsigned i = 0; i < 2 && g->tris; i++) {
        const Buffer *b = &g->buffer[i];
        if (b->used && (overlap(tex[0], b->lo, b->hi) || overlap(tex[1], b->lo, b->hi)))
            apart = 0;
    }
    /* So do texels in pixels the copies hold for the card's memory, and a stipple pattern while submitted batches step
     * the register: the memory and the register whole first. */
    int stale = g->flight_turns && (s->fbz & 4);
    for (unsigned i = 0; i < 2 && g->resident; i++)
        if (g->res[i].used && (overlap(tex[0], g->res[i].lo, g->res[i].hi) || overlap(tex[1], g->res[i].lo, g->res[i].hi)))
            stale = 1;
    if (stale)
        flush_one(v, g, PT_VSA_FLUSH_CHANGE);
    /* a stipple pattern is read from the register: the steps of the batch have to be in it */
    if (g->tris &&
        (g->bytes != n || (!g->open && (g->buffer[0].base != now[0].base || g->buffer[0].stride != now[0].stride)) ||
         g->buffer[1].base != now[1].base || g->buffer[1].stride != now[1].stride || g->buffer[1].sli != now[1].sli ||
         g->buffer[1].top != now[1].top || (g->turns && (s->fbz & 4)) || !apart))
        flush_one(v, g, PT_VSA_FLUSH_CHANGE);
    /* More palettes and NCC tables than a batch holds: the batch is full. It is drawn while the next one is gathered -
     * nothing of it is waited for. (As a change it was a sync: a wait for the GPU in the middle of the frame.) */
    if (g->tris && g->tables + missing > PT_VSA_BATCH_TABLES)
        flush_one(v, g, PT_VSA_FLUSH_FULL);
    PtVsaState fresh = *s;
    fresh.stipple = v->r3[STIPPLE];
    tables(g, table, &fresh);
    int known = g->states && !memcmp(&g->state[g->states - 1], &fresh, sizeof fresh);
    if (g->tris == PT_VSA_BATCH_TRIS || (g->states == PT_VSA_BATCH_STATES && !known)) {
        flush_one(v, g, PT_VSA_FLUSH_FULL);
        fresh.stipple = v->r3[STIPPLE];
        tables(g, table, &fresh);
        known = 0;
    }
    if (!g->tris) {
        g->bytes = n;
        g->open = 1;
        describe(&g->buffer[1], base[1], v->r3[AUX_STRIDE], n, s);
    }
    if (g->open && !aux) {
        g->open = 0;
        describe(&g->buffer[0], base[0], v->r3[COLOR_STRIDE], n, s);
    }
    if (!known) {
        g->texels[g->states][0] = tex[0];
        g->texels[g->states][1] = tex[1];
        g->state[g->states++] = fresh;
        for (unsigned i = 0; i < 2; i++)
            if (tex[i].hi) {
                g->all.lo = g->all.hi && g->all.lo < tex[i].lo ? g->all.lo : tex[i].lo;
                g->all.hi = g->all.hi > tex[i].hi ? g->all.hi : tex[i].hi;
            }
    }
    g->stats.textured += (unsigned)textured;
    g->tri[g->tris] = *t;
    g->tri[g->tris].state = g->states - 1;
    g->box = g->tris++ ? join(g->box, box) : box;
    g->turns |= !(s->fbz & (1u << 12));
    for (unsigned i = 0; i < 2; i++)
        if (uses[i])
            include(&g->buffer[i], box, n);
    for (unsigned i = 0; i < 2; i++) {
        uint32_t lo, hi;
        if (holds(g, i, &lo, &hi))
            yields(v, g, lo, hi, 1);
    }
    return 1;
}
/* Glide in SLI clears the colour and the depth with 2D fills before every frame's triangles. Done by the 2D code each
 * was a sync of the batches, a walk over the memory on the CPU and the copy sent anew: 41 % of the vCPU thread in
 * Unreal Tournament (b6-135s). Among the batch's records it is a fill (FASTFILL's record, nothing new for a backend)
 * of the lines whose rows of the memory these are, its colour the one that packs into the word; the pixels a fill
 * counts as drawn, which a 2D fill does not, are taken off the counter. */
int pt_vsa100_gpu_words(PtVsa100 *v, uint32_t base, uint32_t stride, unsigned n, int x0, int y0, int x1, int y1,
                        uint32_t word) {
    struct PtVsaGpu *g = v->gpu;
    const uint32_t *r = v->r3;
    PtVsaState now, s = {0};
    if (!g)
        return 0;
    pt_vsa_state(v, &now);
    int aux = base == (r[AUX_BASE] & 0x3fffff0) && stride == pitch(r[AUX_STRIDE]);
    if ((!aux && (base != (r[COLOR_BASE] & 0x3fffff0) || stride != pitch(r[COLOR_STRIDE]))) ||
        n != pt_vsa_bytes(now.render))
        return 0;
    s.fbz = (now.fbz & (1u << 17)) | 512 | 1u << 12; /* the origin; the colour word; no step of the stipple */
    /* every byte of a 32-bit word as it is; a 16-bit one from 5, 6 and 5 bits (pt_vsa_pack) */
    s.render = n == 4 ? now.render | 15u << 17 : now.render & ~3u;
    s.color1 = n == 4 ? word : (word & 31) << 3 | (word >> 5 & 63) << 10 | (word >> 11 & 31) << 19;
    s.sli = now.sli;
    s.y_origin = now.y_origin;
    Buffer b;
    describe(&b, r[aux ? AUX_BASE : COLOR_BASE], r[aux ? AUX_STRIDE : COLOR_STRIDE], n, &s);
    /* the rows of the buffer whose rows of the memory are y0..y1: every one of these the row of a line the chip
     * draws (two lines in one row: pt_vsa_gpu_triangle leaves it to the walk) */
    int lo = 0, hi = 0, count = 0;
    for (int row = 0; row < 4096; row++)
        if (owned(&b, row)) {
            int at = (int)pt_vsa_sli_row(b.sli, (unsigned)row);
            lo = at == y0 ? row : lo;
            hi = at == y1 ? row : hi;
            count += at >= y0 && at <= y1;
        }
    if (count != y1 - y0 + 1 || x0 < 0 || x1 >= 4095)
        return 0;
    int top = s.fbz & (1u << 17) ? (int)s.y_origin - hi : lo, bottom = s.fbz & (1u << 17) ? (int)s.y_origin - lo : hi;
    if (top < 0 || bottom >= 4095)
        return 0;
    s.clip_x = (uint32_t)x0 << 16 | (uint32_t)(x1 + 1);
    s.clip_y = (uint32_t)top << 16 | (uint32_t)(bottom + 1);
    PtVsaTri fill = {.flags = PT_VSA_TRI_FILL | (aux ? PT_VSA_TRI_AUX : 0)};
    if (!pt_vsa_gpu_triangle(v, &fill, &s))
        return 0;
    /* a read of the counter draws the batch first (PT_VSA_FLUSH_READ): it never sees the pixels taken off alone */
    v->r3[PIX_OUT] = (v->r3[PIX_OUT] - (uint32_t)(x1 - x0 + 1) * (uint32_t)count) & 0xffffff;
    return 1;
}
int pt_vsa100_gpu_attach(PtVsa100 *v, const PtVsaGpuBackend *backend) {
    pt_vsa100_gpu_detach(v);
    v->gpu = calloc(1, sizeof *v->gpu);
    if (v->gpu && backend)
        v->gpu->backend = *backend;
    return v->gpu != NULL;
}
void pt_vsa100_gpu_second(PtVsa100 *v, int (*make)(PtVsaGpuBackend *)) {
    if (v->gpu && !v->gpu->second) {
        v->gpu->make = make;
        v->gpu->two = 1;
    }
}
void pt_vsa100_gpu_detach(PtVsa100 *v) {
    if (!v->gpu)
        return;
    pt_vsa100_gpu_flush(v); /* and synced */
    for (struct PtVsaGpu *g = v->gpu, *next; g; g = next) {
        next = g->second;
        free(g->own[0]);
        free(g->own[1]);
        free(g);
    }
    v->gpu = NULL;
}
void pt_vsa100_gpu_stats(const PtVsa100 *v, PtVsaGpuStats *out) {
    *out = v->gpu ? v->gpu->stats : (PtVsaGpuStats){0};
    const struct PtVsaGpu *o = v->gpu ? v->gpu->second : NULL;
    if (!o)
        return;
    out->triangles += o->stats.triangles; /* the reasons for the walk are counted by the first */
    out->batches += o->stats.batches;
    out->cpu_batches += o->stats.cpu_batches;
    out->textured += o->stats.textured;
    for (unsigned k = 0; k < PT_VSA_FLUSH_REASONS; k++)
        out->flushes[k] += o->stats.flushes[k];
}
