/* SPDX-License-Identifier: GPL-2.0-or-later */
/* R300 3D draw -> normalized OpticsDraw. Register facts: AMD R3xx references and Linux/Mesa r300_reg.h for VAP, VTE,
 * SE_VPORT, scissor (offset 1440), TX_FORMAT component selects (A/R/G/B shifts 9/12/15/18), TX_OFFSET, blend factors.
 * Unverified: the RS_IP/RS_INST field layout has not been checked against a primary R300 document. Vertex stream data
 * types (FLOAT_1..4, BYTE, D3DCOLOR, SHORT_2/4 with SIGNED/NORMALIZE), TX formats 0x0/0x1/0x3/0x6/0xA/0xB/0xC/0xE/
 * 0xF-0x11 and the RB3D_CBLEND/ABLEND factor and function codes follow r300_reg.h.
 * Refused (with the code in the reason): other texture formats, blend factor codes outside the GL set, colour formats
 * other than those listed at the colour target. */
#include "draw.h"
#include "r300_state.h"
#include "pixel.h"
#include "raw_vertex.h"
#include "shader_failure.h"
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    VAP_CNTL_STATUS = 0x2140,
    VAP_OUT_VTX_FMT_0 = 0x2090,
    VAP_OUT_VTX_FMT_1 = 0x2094,
    SE_VTE_CNTL = 0x20b0,
    VAP_VTX_SIZE = 0x20b4,
    VAP_PROG_STREAM_CNTL_0 = 0x2150,
    VAP_PROG_STREAM_CNTL_EXT_0 = 0x21e0,
    VAP_PSC_SGN_NORM_CNTL = 0x21dc,
    SE_VPORT_XSCALE = 0x1d98,
    RS_COUNT = 0x4300,
    RS_INST_COUNT = 0x4304,
    RS_IP_0 = 0x4310,
    RS_INST_0 = 0x4330,
    SC_SCISSORS_TL = 0x43e0,
    SC_SCISSORS_BR = 0x43e4,
    TX_ENABLE = 0x4104,
    TX_FILTER0_0 = 0x4400,
    TX_FILTER1_0 = 0x4440,
    TX_FORMAT0_0 = 0x4480,
    TX_FORMAT1_0 = 0x44c0,
    TX_FORMAT2_0 = 0x4500,
    TX_OFFSET_0 = 0x4540,
    US_ALU_CONST_0 = 0x4c00,
    RB3D_BLENDCNTL = 0x4e04,
    RB3D_BLEND_COLOR = 0x4e10,
    RB3D_COLOR_CHANNEL_MASK = 0x4e0c,
    RB3D_COLOROFFSET0 = 0x4e28,
    RB3D_ABLENDCNTL = 0x4e08,
    RB3D_COLORPITCH0 = 0x4e38,
    US_OUT_FMT_0 = 0x46a4,
    ZB_CNTL = 0x4f00,
    ZB_DEPTHOFFSET = 0x4f20,
    SCISSOR_OFFSET = 1440,
    GA_POINT_S0 = 0x4200,
    GA_POINT_SIZE = 0x421c,
};
#define R(a) (reg[(a) / 4])
typedef struct {
    uint32_t type, dwords, skip, dst, ext;
} Stream;
/* A draw that is not built: the reason for the log, and 0. */
static int refuse(const char **reason, const char *why) {
    if (reason)
        *reason = why;
    return 0;
}
/* ZB_DEPTHCLEARVALUE by ZB_FORMAT: 24-bit formats hold Z in bits 31:8 (stencil 7:0), 16-bit formats in 15:0. */
float optics_draw_depth_clear(uint32_t value, uint32_t format) {
    return (format & 15) == 2 ? (float)(value >> 8) / 16777215.0f : (float)(value & 0xffff) / 65535.0f;
}
/* ZMASK=0 in D24 mode updates stencil even when stencil testing is disabled. */
unsigned optics_draw_clear_mask(unsigned planes, uint32_t format) {
    return (planes & 2) && (format & 15) == 2 ? planes | 4 : planes;
}
/* A register's bits as a float. */
static float f32(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "vertex array words are read with host loads: little-endian hosts only"
#endif
/* R300 fragment constants are 24-bit floats: sign, 7-bit exponent (bias 63), 16-bit mantissa. */
static float f24(uint32_t v) {
    if (!(v & 0x7fffff))
        return 0.0f;
    uint32_t s = v >> 23 & 1, e = v >> 16 & 0x7f, m = v & 0xffff;
    uint32_t bits = s << 31 | (e - 63 + 127) << 23 | m << 7;
    return f32(bits);
}
/* One stream element from its dwords. type: data type 3:0 | SIGNED bit 14 | NORMALIZE bit 15. BYTE: x = bits 7:0 of
 * the (swapped) dword; D3DCOLOR: x,y,z,w = bytes 2,1,0,3; SHORT: x = bits 15:0. Absent components read (0,0,0,1). */
/* VAP_CNTL_STATUS[1:0] array byte swap, before component extraction (AMD R3xx guide): 0 none, 1 bytes
 * within 16-bit halves, 2 full dword reverse, 3 exchange the 16-bit halves. */
static uint32_t vap_swap(uint32_t x, unsigned mode) {
    return mode == 2   ? x >> 24 | (x >> 8 & 0xff00) | (x << 8 & 0xff0000) | x << 24
           : mode == 1 ? (x >> 8 & 0x00ff00ff) | (x << 8 & 0xff00ff00)
           : mode == 3 ? x >> 16 | x << 16
                       : x;
}
void optics_unswap(unsigned mode, uint8_t *p, size_t n) {
    if (mode)
        for (size_t i = 0; i + 4 <= n; i += 4) {
            uint32_t x = vap_swap((uint32_t)p[i] | (uint32_t)p[i + 1] << 8 | (uint32_t)p[i + 2] << 16 |
                                          (uint32_t)p[i + 3] << 24,
                                  mode);
            p[i] = (uint8_t)x;
            p[i + 1] = (uint8_t)(x >> 8);
            p[i + 2] = (uint8_t)(x >> 16);
            p[i + 3] = (uint8_t)(x >> 24);
        }
}
void optics_texture_unswap(const OpticsTexture *t, uint8_t *p, size_t n) {
    optics_unswap(t->swap, p, n);
}
/* Signed method 2 follows AMD's endpoint/zero examples and OpenGL 1.5/2.1
 * table 2.9: (2*c+1)/(2^n-1). Unverified with a guest; on since 22.11 (a refused draw is wrong for sure), OPTICS_VAP_NORM2=0
 * refuses those draws again. */
static void decode_stream(uint32_t t, unsigned method, const uint32_t w[4], float raw[4]) {
    unsigned type = t & 15, sign = t >> 14 & 1, norm = t >> 15 & 1;
    raw[0] = raw[1] = raw[2] = 0;
    raw[3] = 1;
    if (type < 4) {
        for (unsigned c = 0; c <= type; c++)
            raw[c] = f32(w[c]);
        return;
    }
    unsigned n = type == 6 ? 2 : 4, bits = type < 6 ? 8 : 16;
    for (unsigned c = 0; c < n; c++) {
        unsigned k = type == 5 ? (c < 3 ? 2 - c : 3) : c;
        uint32_t x = type < 6 ? w[0] >> (8 * k) & 255 : w[k / 2] >> (16 * (k & 1)) & 0xffff;
        float m = (float)((1u << (bits - sign)) - 1),
              f = sign && x >> (bits - 1) ? (float)x - (float)(1u << bits) : (float)x;
        raw[c] = norm ? (sign && method == 2 ? (2.0f * f + 1.0f) / (float)((1u << bits) - 1)
                         : method == 1       ? fmaxf(f / m, -1.0f)
                                             : f / m)
                      : f;
    }
}
/* Keep conversion in the native Metal vertex fetch for an exact common AoS subset.
 * Unsupported layouts use the normalized decoder; no new guest memory mapping. On by default (Halo's time demo: 9% more
 * frames per second, 63% less draw-build time, the same image); OPTICS_RAW_VERTICES=0 expands every draw to float4. */
static int raw_snapshot(OpticsDraw *d, const Stream *stream, unsigned ns, const OpticsAos *aos, unsigned swap,
                        OpticsFetch fetch, void *ctx) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("OPTICS_RAW_VERTICES");
        enabled = !v || atoi(v) != 0;
    }
    if (!enabled || !d->vertices || swap == 1 || swap >= 3)
        return 0;
    if (aos->array[0].stride > 64)
        return 0;
    uint32_t stride = aos->array[0].stride * 4, mask = 0;
    uint64_t base = UINT64_MAX;
    unsigned extent = 0;
    if (!stride || stride > 256)
        return 0;
    for (unsigned s = 0; s < ns; s++)
        if (aos->array[s].offset < base)
            base = aos->array[s].offset;
    for (unsigned s = 0; s < ns; s++) {
        uint32_t type = stream[s].type & 15, dst = stream[s].dst;
        if ((type > 3 && stream[s].type != 0x8004) || stream[s].ext != 0xf688 ||
            aos->array[s].components < stream[s].dwords || aos->array[s].stride != stride / 4 || (mask & (1u << dst)) ||
            (type == 4 && swap))
            return 0;
        uint64_t off = aos->array[s].offset - base;
        unsigned n = stream[s].dwords * 4;
        if (off > stride || n > stride - off)
            return 0;
        d->raw_attribute[dst] = (OpticsRawAttribute){(uint16_t)off, (uint8_t)(type < 4 ? type + 1 : 4),
                                                     (uint8_t)(type < 4 ? swap == 2 : 2)};
        if (off + n > extent)
            extent = (unsigned)off + n;
        mask |= 1u << dst;
    }
    if (mask != (1u << d->inputs) - 1)
        return 0;
    size_t size = (size_t)d->vertices * stride, span = size - stride + extent;
    uint8_t *snapshot = calloc(size, 1);
    if (!snapshot)
        return 0;
    if (!fetch(ctx, base, snapshot, span)) {
        free(snapshot);
        return 0;
    }
    d->raw_vertex = snapshot;
    d->raw_stride = (uint16_t)stride;
    return 1;
}

/* Separate arrays are packed as bytes, never expanded to float4 on the CPU.
 * Each source is checked and snapshotted before a render worker sees the draw. */
static int raw_stream_snapshot(OpticsDraw *d, const Stream *stream, unsigned ns, const OpticsAos *aos,
                               const uint32_t *immediate, unsigned vsize, unsigned swap, uint32_t normalization,
                               OpticsFetch fetch, void *ctx) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *a = getenv("OPTICS_RAW_VERTICES"), *b = getenv("OPTICS_RAW_STREAMS");
        enabled = (!a || atoi(a) != 0) && (!b || atoi(b) != 0);
    }
    if (!enabled || !d->vertices || swap > 3)
        return 0;
    uint32_t mask = 0, packed = 0;
    uint64_t base = UINT64_MAX;
    unsigned extent = 0;
    for (unsigned j = 0; j < 16; j++) {
        d->raw_attribute[j] = (OpticsRawAttribute){0, 4, OPTICS_RAW_DEFAULT};
        d->raw_select[j] = 0;
    }
    for (unsigned s = 0; s < ns; s++) {
        unsigned dst = stream[s].dst, type = stream[s].type & 15, method = normalization >> (2 * s) & 3;
        if (mask & (1u << dst))
            return 0;
        /* A float array narrower than its stream is fetched narrower: the absent components read (0, 0, 0, 1), not
         * the pack's zeros (the R200's position arrays of three under W0 had w = 0: Cartoon, Specular, PearDemo,
         * VolumeTexture invisible, u452). */
        if (!immediate && type < 4 && aos->array[s].components && aos->array[s].components < type + 1)
            type = aos->array[s].components - 1;
        mask |= 1u << dst;
        unsigned format = type < 4 ? OPTICS_RAW_FLOAT + type + 4 * swap
                                   : OPTICS_RAW_INT + (type - 4) + ((stream[s].type >> 14 & 1) << 2) +
                                             ((stream[s].type >> 15 & 1) << 3) + ((method == 1) << 4) + (swap << 5);
        if (type >= 4 && (stream[s].type & 0xc000) == 0xc000 && method == 2)
            format = OPTICS_RAW_NORM2 + (type - 4) + 4 * swap;
        d->raw_attribute[dst] = (OpticsRawAttribute){(uint16_t)packed,
                                                     (uint8_t)(type < 4    ? type + 1
                                                               : type == 6 ? 2
                                                                           : 4),
                                                     (uint8_t)format};
        d->raw_select[dst] = (uint16_t)stream[s].ext;
        packed += stream[s].dwords * 4;
        if (!immediate && aos->array[s].offset < base)
            base = aos->array[s].offset;
    }
    if (!packed || packed > 256)
        return 0;
    if (immediate) {
        unsigned at = 0;
        for (unsigned s = 0; s < ns; s++) {
            d->raw_attribute[stream[s].dst].offset = (uint16_t)(4 * at);
            extent = 4 * (at + stream[s].dwords);
            at += stream[s].dwords + stream[s].skip;
        }
        unsigned stride = 4 * vsize;
        uint8_t *bytes = calloc(d->vertices, stride);
        if (!bytes)
            return 0;
        memcpy(bytes, immediate, (size_t)(d->vertices - 1) * stride + extent);
        d->raw_vertex = bytes;
        d->raw_stride = (uint16_t)stride;
        d->raw_general = 1;
        return 1;
    }
    /* A common interleaved row can be copied once, even for integer formats,
     * gaps and component routing. Partial attributes need the zero-filled pack. */
    uint64_t stride = (uint64_t)aos->array[0].stride * 4;
    int interleaved = stride && stride <= 256;
    for (unsigned s = 0; s < ns; s++) {
        uint64_t offset = aos->array[s].offset - base;
        unsigned size = stream[s].dwords * 4;
        if (aos->array[s].stride != aos->array[0].stride || aos->array[s].components < stream[s].dwords ||
            offset > stride || size > stride - offset)
            interleaved = 0;
        if (interleaved && offset + size > extent)
            extent = (unsigned)offset + size;
    }
    if (interleaved) {
        uint8_t *bytes = calloc(d->vertices, (size_t)stride);
        if (!bytes)
            return 0;
        if (fetch(ctx, base, bytes, (size_t)(d->vertices - 1) * stride + extent)) {
            for (unsigned s = 0; s < ns; s++)
                d->raw_attribute[stream[s].dst].offset = (uint16_t)(aos->array[s].offset - base);
            d->raw_vertex = bytes;
            d->raw_stride = (uint16_t)stride;
            d->raw_general = 1;
            return 1;
        }
        free(bytes); /* A combined mapping may cross an inaccessible hole. */
    }
    uint8_t *snapshot = calloc((size_t)d->vertices, packed);
    if (!snapshot)
        return 0;
    for (unsigned s = 0; s < ns; s++) {
        unsigned n = stream[s].dwords < aos->array[s].components ? stream[s].dwords : aos->array[s].components;
        if (!n)
            continue;
        uint64_t step = (uint64_t)aos->array[s].stride * 4, span = (uint64_t)(d->vertices - 1) * step + 4u * n;
        if (span > (64u << 20)) {
            free(snapshot);
            return 0;
        }
        uint8_t *array = malloc((size_t)span);
        if (!array) {
            free(snapshot);
            return 0;
        }
        if (!fetch(ctx, aos->array[s].offset, array, (size_t)span)) {
            free(array);
            free(snapshot);
            return 0;
        }
        for (unsigned v = 0; v < d->vertices; v++)
            memcpy(snapshot + (size_t)v * packed + d->raw_attribute[stream[s].dst].offset, array + (size_t)v * step,
                   4u * n);
        free(array);
    }
    d->raw_vertex = snapshot;
    d->raw_stride = (uint16_t)packed;
    d->raw_general = 1;
    return 1;
}

/* Decoded programs by exact source words: a draw neither decodes nor re-validates a program seen before (the state
 * generation is the fast path). Decoded IR is canonical by construction, so per draw only the interface is checked.
 * Limit: 16 entries per stage, LRU, static (one CP thread); grow it when a title cycles through more programs. */
typedef struct {
    uint64_t id, used;
    uint32_t count, flow, constants, inputs;
    const char *fail;
    uint32_t words[PT_R2_SHADER_WORDS];
    PtR2ShaderIR ir;
} Program;
static Program *programs[2][16];
static const Program *last[2];
static const struct OpticsR300State *last_state[2];
static uint64_t last_generation[2], program_clock, program_ids = 1;
/* Program ids by exact content. A program evicted from the 16-entry LRU and decoded again keeps its id, so the Metal
 * program cache (keyed by ids) does not refill with new keys: with fresh ids Doom 3, which cycles through more
 * programs, reached the cache's 512-program admission limit. Limit: 4096 per stage; past that a fresh id each time. */
typedef struct {
    uint64_t hash, id;
    uint32_t count, flow, *words;
} Known;
static Known known[2][4096];
/* Interns a shader program (its words and flow control) and returns its stable id, for the renderer's pipeline
 * caches. */
static uint64_t program_id(unsigned k, const uint32_t *w, uint32_t count, uint32_t flow) {
    uint64_t h = 14695981039346656037ull ^ count ^ (uint64_t)flow << 32;
    for (uint32_t i = 0; i < count; i++) {
        h ^= w[i];
        h *= 1099511628211ull;
    }
    for (uint32_t i = (uint32_t)(h & 4095), n = 0; n < 4096; i = (i + 1) & 4095, n++) {
        Known *e = &known[k][i];
        if (!e->words) {
            if (!(e->words = malloc(4u * count)))
                break;
            memcpy(e->words, w, 4u * count);
            e->hash = h;
            e->count = count;
            e->flow = flow;
            e->id = ++program_ids;
            return e->id;
        }
        if (e->hash == h && e->count == count && e->flow == flow && !memcmp(e->words, w, 4u * count))
            return e->id;
    }
    return ++program_ids;
}
/* Highest PVS register of a bank read, plus one (constants, inputs). */
static unsigned bank_used(const PtR2ShaderIR *ir, unsigned bank) {
    unsigned n = 0;
    for (unsigned k = 0; k < ir->step_count; k++)
        if (ir->step[k].kind == PT_R2_STEP_PVS)
            for (int a = 0; a < 3; a++) {
                const PtR2ShaderOperand *r = &ir->step[k].u.pvs.arg[a];
                unsigned m = r->relative ? 256u : r->index + 1u; /* relative: any constant */
                if (r->bank == bank && m > n)
                    n = m;
            }
    return n;
}
/* The decoded vertex (PVS) or fragment (US) program in the registers now: the last one again while its state is
 * unchanged, else one of the 16 kept for its stage, else decoded now. Its id, constants and inputs come back too. */
static const PtR2ShaderIR *program(const struct OpticsR300State *st, PtR2ShaderStage stage, uint64_t *id,
                                   unsigned *constants, unsigned *inputs, const char **reason) {
    unsigned k = stage == PT_R2_SHADER_PVS;
    uint64_t g = optics_r300_generation(st, stage);
    const Program *hit = NULL;
    if (last[k] && last_state[k] == st && last_generation[k] == g)
        hit = last[k];
    else {
        static OpticsR300Program p;
        if (optics_r300_program(st, stage, &p) != OPTICS_STATE_OK) {
            refuse(reason, k ? "PVS program state incomplete" : "US program state incomplete");
            return NULL;
        }
        /* US_CODE_OFFSET's ALU_OFFSET (5:0) and TEX_OFFSET (17:13) only place the program in the US instruction
         * memory; the captured words are its active ranges and node addresses are relative to them. Without them one
         * program at another place is the same program (with them Doom 3 gave 1 082 US ids and filled the Metal
         * program cache). */
        if (!k && p.count > 2) {
            p.words[2] &= ~(63u | 31u << 13);
            pt_r2_shader_us_canonical(p.words, p.count); /* nor do instructions the nodes do not run make another program */
        }
        Program **slot = NULL;
        for (unsigned i = 0; i < 16 && !hit; i++) {
            Program *c = programs[k][i];
            if (c && c->count == p.count && c->flow == p.flow && !memcmp(c->words, p.words, 4 * p.count))
                hit = c;
            else if (!c) {
                if (!slot || *slot)
                    slot = &programs[k][i];
            } else if (!slot || (*slot && c->used < (*slot)->used))
                slot = &programs[k][i];
        }
        if (!hit) {
            if (!*slot && !(*slot = malloc(sizeof **slot))) {
                refuse(reason, "out of memory");
                return NULL;
            }
            Program *c = *slot;
            PtR2ShaderError e;
            c->count = (uint32_t)p.count;
            c->flow = p.flow;
            memcpy(c->words, p.words, 4 * p.count);
            c->id = program_id(k, p.words, (uint32_t)p.count, p.flow);
            c->fail = pt_r2_shader_decode(stage, PT_R2_SHADER_FP32_SEPARATE, p.words, p.count, k ? p.flow : 0, &c->ir,
                                          &e) == PT_R2_SHADER_OK
                              ? NULL
                      : k ? "PVS program not decodable"
                          : "US program not decodable";
            if (c->fail) {
                static unsigned shown;
                optics_shader_failure_dump(stage, p.words, p.count, k ? p.flow : 0, &e);
                /* the reason, not just "not decodable", in every session log; 32 programs at most */
                if (shown < 32) {
                    shown++;
                    fprintf(stderr, "optics-draw: %s: %s (word %u: %08x)\n", c->fail, e.reason, e.word,
                            e.raw_count ? e.raw[0] : 0u);
                }
            }
            c->constants = c->fail ? 0 : bank_used(&c->ir, PT_R2_CONSTANT);
            c->inputs = c->fail ? 0 : bank_used(&c->ir, PT_R2_INPUT);
            hit = c;
        }
        last[k] = hit;
        last_state[k] = st;
        last_generation[k] = g;
    }
    ((Program *)hit)->used = ++program_clock;
    if (hit->fail) {
        refuse(reason, hit->fail);
        return NULL;
    }
    *id = hit->id;
    *constants = hit->constants;
    *inputs = hit->inputs;
    return &hit->ir;
}
/* Whether the US program reads temporary t: an RS write that nothing reads cannot be observed. */
static int us_reads(const PtR2ShaderIR *us, unsigned t) {
    for (unsigned k = 0; k < us->step_count; k++) {
        const PtR2ShaderStep *s = &us->step[k];
        if (s->kind == PT_R2_STEP_TEX && s->u.tex.src == t)
            return 1;
        if (s->kind == PT_R2_STEP_US)
            for (int j = 0; j < 3; j++) {
                const PtR2ShaderOperand *a = &s->u.us.rgb_source[j], *b = &s->u.us.alpha_source[j];
                if ((a->bank == PT_R2_TEMP && a->index == t) || (b->bank == PT_R2_TEMP && b->index == t))
                    return 1;
            }
    }
    return 0;
}
/* A generated PVS program out[k]=in[k] for k<n: VE_ADD with a zero second operand. */
int optics_draw_passthrough(unsigned n, PtR2ShaderIR *ir) {
    uint32_t w[2 + 4 * 16];
    PtR2ShaderError e;
    if (!n || n > 16)
        return 0;
    w[0] = (n - 1) << 20;
    w[1] = 0;
    for (unsigned k = 0; k < n; k++) {
        w[2 + 4 * k] = 3u | 2u << 8 | k << 13 | 0xfu << 20;
        w[3 + 4 * k] = 1u | k << 5 | 0u << 13 | 1u << 16 | 2u << 19 | 3u << 22;
        w[4 + 4 * k] = w[5 + 4 * k] = 1u | k << 5 | 4u << 13 | 4u << 16 | 4u << 19 | 4u << 22;
    }
    return pt_r2_shader_decode(PT_R2_SHADER_PVS, PT_R2_SHADER_FP32_SEPARATE, w, 2 + 4 * n, 0, ir, &e) ==
           PT_R2_SHADER_OK;
}
/* OPTICS_MIP_LEVELS, for comparisons: 1 (default) the levels and anisotropy the registers ask for, 2 the levels without
 * anisotropy, 0 the base level only. */
static int mip_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("OPTICS_MIP_LEVELS");
        mode = v ? atoi(v) : 1;
    }
    return mode;
}

/* R200 enables anisotropy independently of the ordinary nearest/linear bits.
 * Keep both filters and the mip choice the builder has already encoded. */
void optics_draw_r200_sampler(OpticsDraw *d, uint32_t txfilter) {
    if (!(d->texture_mask & 1) || !(txfilter & 0x10) || mip_mode() != 1)
        return;
    unsigned ratio_log2 = txfilter >> 5 & 7;
    if (ratio_log2 > 4) {
        ratio_log2 = 4;
        d->approx |= OPTICS_APPROX_ANISO;
    }
    d->texture[0].sampler |= ratio_log2 << 10;
}

/* The Radeon 9000 driver clears stencil with one quad of window positions drawn without TCL (VTE: XY_FMT, no viewport):
 * corners v0, v1, v2 of the target's rectangle, v0 the corner next to both, and a v3 of v0 + v2 - v1 - (128, -128) for a
 * 128x128 target (u758zzn1, gl-features stencil.*: every clear the same). Drawn as given the quad covered half the
 * rectangle, cut on its diagonal: the other half kept the old stencil (stencil.ref-128, .count, .zfail failed on the 9000,
 * passed on the 9700). The card must make the rectangle of the three corners; here the fourth is v1 + v2 - v0 (every
 * input, as a parallelogram) and the corners go round the rectangle for the quad's triangles (0 1 2, 0 2 3). The OpenGL
 * driver clears depth inside a scissor the same way (Quake 3's views of its own - the main menu's logo, the HUD's ammo,
 * head and armor - kept half the old depth and showed the scene through half their square, owner 13.12), with VTE 0x400:
 * W0_FMT alone, the positions divided by W, which is the same for the corners. Any VTE without the viewport is taken; with
 * XY_FMT clear, the three corners' W must be equal (a parallelogram then stays one on the screen). */
void optics_draw_r200_rect(OpticsDraw *d, uint32_t vf) {
    if ((vf & 15) != 13 || vf >> 16 != 4 || d->vertices != 4 || (!d->vertex && !d->raw_vertex) || (d->vte & 0x3f))
        return;
    /* The packet's vertices are a raw snapshot (raw_stream_snapshot): decoded into d->vertex here, which replaces it. */
    float (*v)[OPTICS_DRAW_INPUTS][4] = d->vertex ? d->vertex : malloc(4 * sizeof *v);
    if (!v)
        return;
    if (!d->vertex)
        for (uint32_t k = 0; k < 4; k++)
            optics_draw_input(d, k, v[k]);
    int across = v[1][0][0] == v[0][0][0] && v[2][0][1] == v[0][0][1], down = v[1][0][1] == v[0][0][1] && v[2][0][0] == v[0][0][0];
    int flat = (d->vte & 0x100) || (v[1][0][3] == v[0][0][3] && v[2][0][3] == v[0][0][3]);
    if ((!across && !down) || !flat) {
        if (v != d->vertex)
            free(v);
        return;
    }
    float corner[OPTICS_DRAW_INPUTS][4];
    for (unsigned i = 0; i < OPTICS_DRAW_INPUTS; i++)
        for (unsigned c = 0; c < 4; c++)
            corner[i][c] = v[1][i][c] + v[2][i][c] - v[0][i][c];
    memcpy(v[3], v[2], sizeof v[3]);
    memcpy(v[2], corner, sizeof corner);
    if (v != d->vertex) {
        free(d->raw_vertex);
        d->raw_vertex = NULL;
        d->raw_stride = 0;
        d->raw_general = 0;
        d->vertex = v;
    }
}

/* One draw packet (IMMD_2, VBUF_2 or INDX_2) with the register state into an OpticsDraw: target, scissor, viewport,
 * programs, constants, textures, blending, depth and stencil, vertices and indices. 0: refused, with the reason. */
static int draw_build(OpticsDraw *d, const uint32_t *reg, const struct OpticsR300State *st, uint8_t opcode,
                      const uint32_t *payload, uint32_t words, const OpticsAos *aos, OpticsFetch fetch,
                      void *fetch_context, uint32_t **order, uint32_t *lowest, const char **reason) {
    /* Constants are filled below; do not clear 4.5 KiB that this draw will not read. */
    memset(d, 0, offsetof(OpticsDraw, pvs_constant));
    memset((uint8_t *)d + offsetof(OpticsDraw, inputs), 0, sizeof *d - offsetof(OpticsDraw, inputs));
    if (opcode != 0x35 && opcode != 0x34 && opcode != 0x36)
        return refuse(reason, "draw opcode other than IMMD_2/VBUF_2/INDX_2");
    if (!words)
        return refuse(reason, "empty draw");
    uint32_t vf = payload[0], prim = vf & 15, walk = vf >> 4 & 3, count = vf >> 16;
    /* walk 3: vertex data in the packet (IMMD_2); 2: vertex list from the arrays (VBUF_2); 1: indices (INDX_2). */
    if ((opcode == 0x35 && walk != 3) || (opcode == 0x34 && walk != 2) || (opcode == 0x36 && walk != 1))
        return refuse(reason, "vertex walk inconsistent with the draw packet");
    if (opcode != 0x35 && (!aos || !fetch || !aos->count))
        return refuse(reason, "array draw without 3D_LOAD_VBPNTR arrays");
    /* Colour target: COLORFORMAT (r300_reg.h) 3 ARGB1555, 4 RGB565, 6 ARGB8888, 9 I8, 10 ARGB16161616, 13 UV88, 15 ARGB4444.
     * Tiger 10.4's Core Image renders into ARGB16161616 intermediates (Preview); SimCity 4 draws its city map into
     * formats 15 and 13. Approximation: every format is rendered at 8 bits per channel and converted at import and
     * write-back (OPTICS_APPROX_WIDE: no quantization between draws into a narrow target); use a matching Metal target when
     * banding or blending shows the difference. */
    uint32_t pitch = R(RB3D_COLORPITCH0), format = pitch >> 21 & 15;
    static const uint8_t cbytes[16] = {0, 0, 0, 2, 2, 0, 4, 0, 0, 1, 8, 0, 0, 2, 0, 2};
    if (!cbytes[format]) {
        static char text[16][40];
        if (!text[format][0])
            snprintf(text[format], sizeof text[0], "colour format %u not modelled", format);
        return refuse(reason, text[format]);
    }
    if (format != 6)
        d->approx |= OPTICS_APPROX_WIDE;
    /* SU_CULL_MODE 0x42b8 bit 0 cull front, 1 cull back, 2 front face clockwise; SU_POLY_OFFSET_ENABLE 0x42b4 bits 0/1
     * front/back, FRONT_SCALE/FRONT_OFFSET 0x42a4/0x42a8 floats of GL factor x 12 and units x 4 (r300_reg.h readings;
     * Doom 3 sets both, and its r_offsetUnits -600 arrives as -2400). Lines and sprites are set below. */
    {
        uint32_t cm = R(0x42b8);
        d->cull = (uint8_t)(cm & 3);
        d->front_cw = (uint8_t)(cm >> 2 & 1);
        if (R(0x42b4) & 3) {
            d->depth_bias = f32(R(0x42a8)) / 4.0f;
            d->depth_slope = f32(R(0x42a4)) / 12.0f;
        }
    }
    { /* Development, OPTICS_STATE_LOG=1: the registers of the fixed-function units, one line whenever they change
         * (colour clear value first, to tell test cases apart; then fog, user clip planes with PVS vectors 1024-1029,
         * lines, points, output format, ROP, shading, polygon mode, texture unit 0 and 7 (stipple), AA, triangle stipple, RS,
         * sample positions, tile config, AA resolve). */
        static int on = -1;
        static unsigned lines;
        static uint32_t last[96];
        if (on < 0) {
            const char *v = getenv("OPTICS_STATE_LOG");
            on = v && atoi(v) != 0;
        }
        if (on && lines < 2000) {
            static const uint16_t at[] = {
                    0x4e14, 0x4bc0, 0x4bc4, 0x4bc8, 0x4bcc, 0x4bd0, 0x4bd8, 0x401c, 0x4294, 0x4298, 0x4008, 0x221c,
                    0x2080, 0x4234, 0x4238, 0x4260, 0x4264, 0x4268, 0x421c, 0x4230, 0x2090, 0x2094, 0x4e18, 0x4278,
                    0x4288, 0x42b8, 0x4400, 0x4440, 0x45c0, 0x4480, 0x44c0, 0x4500, 0x441c, 0x449c, 0x44dc, 0x451c,
                    0x455c, 0x4020, 0x46a4, 0x4104, 0x4214, 0x4300, 0x4304, 0x4310, 0x4314, 0x4318, 0x431c, 0x4330,
                    0x4334, 0x4338, 0x433c, 0x4320, 0x4324, 0x4328, 0x432c, 0x4f10, 0x4f24, 0x4bd4, 0x4e04, 0x4e08,
                    0x4e0c, 0x4010, 0x4014, 0x4018, 0x4e80, 0x4e84, 0x4e88};
            enum {
                N = sizeof at / sizeof at[0]
            };
            _Static_assert(N <= 96, "state log size");
            uint32_t k[N];
            for (unsigned i = 0; i < N; i++)
                k[i] = R(at[i]);
            k[0] = R(0x4e28) ^ prim << 28; /* the target and primitive instead of the clear value */
            if (memcmp(k, last, sizeof k)) {
                memcpy(last, k, sizeof k);
                lines++;
                char text[1600];
                int n = 0;
                for (unsigned i = 0; i < N && n < (int)sizeof text - 24; i++)
                    n += snprintf(text + n, sizeof text - n, " %04x=%08x", at[i], k[i]);
                if (k[11] & 63)
                    for (unsigned p = 0; p < 6 && n < (int)sizeof text - 80; p++) {
                        uint32_t v[4];
                        if (optics_r300_pvs_vector(st, 1024 + p, v) == OPTICS_STATE_OK)
                            n += snprintf(text + n, sizeof text - n, " ucp%u=(%g %g %g %g)", p, f32(v[0]), f32(v[1]),
                                          f32(v[2]), f32(v[3]));
                    }
                fprintf(stderr, "optics-state: prim %u%s\n", prim, text);
            }
        }
    }
    d->cb_bpp = cbytes[format];
    d->cb_format = (uint8_t)format;
    d->cb_select = (uint8_t)(R(US_OUT_FMT_0) >> 8);
    d->cb_fp16 = (R(US_OUT_FMT_0) & 31) == 18; /* r300_reg.h R300_US_OUT_FMT_C4_16_FP (Leopard: 0x3912, u195 #8) */
    d->cb_rgb10a2 = (R(US_OUT_FMT_0) & 31) == 13; /* C_2_10_10_10: Tiger's GL_RGB10_A2 FBO, 0x390d (u202 #22) */
    d->cb_endian = (uint8_t)(pitch >> 19 & 3);
    /* Fixed-function units (draw.h). FG_FOG_BLEND bit 0 enable; FG_FOG_COLOR_R/G/B 10-bit; GA_FOG_SCALE/OFFSET floats;
     * GB_SELECT [2:0] the fog input. VAP_CLIP_CNTL [5:0] user plane enables, bit 16 CLIP_DISABLE. RB3D_ROPCNTL bit 2
     * enable, [11:8] the GL truth-table code. GA_POLY_MODE: bit 0 enables front [6:4] and back [9:7] types (0 point,
     * 1 line, 2 triangle); Tiger's driver leaves 0x110 (disabled) in place for filled draws. Points are not modelled. */
    if (R(0x4bc0) & 1) {
        d->fog = 1;
        d->fog_select = (uint8_t)(R(0x401c) & 7);
        d->fog_scale = f32(R(0x4294));
        d->fog_offset = f32(R(0x4298));
        for (int c = 0; c < 3; c++)
            d->fog_color[c] = (float)(R(0x4bc8 + 4 * c) & 1023) / 1023.0f;
        if (d->fog_select > 5) {
            d->fog = 0;
            d->approx |= OPTICS_APPROX_FIXED;
        }
    }
    {
        uint32_t cc = R(0x221c);
        if ((cc & 63) && !(cc >> 16 & 1)) {
            d->clip_planes = (uint8_t)(cc & 63);
            for (unsigned p = 0; p < 6; p++)
                if (cc >> p & 1) {
                    uint32_t w[4];
                    if (optics_r300_pvs_vector(st, 1024 + p, w) != OPTICS_STATE_OK)
                        return refuse(reason, "user clip plane not loaded");
                    for (int c = 0; c < 4; c++)
                        d->clip_plane[p][c] = f32(w[c]);
                }
        }
    }
    {
        uint32_t rc = R(0x4e18);
        if (rc & 4)
            d->rop = (uint8_t)(1 + (rc >> 8 & 15));
    }
    /* GA_POLY_MODE (glPolygonMode): polygons with a face in line mode become lines after the build (polyline below);
     * both faces as points expand into sprites (below); faces in different modes go to the frontend as two passes.
     * Preserve the original polygon order, including indexed quads. Only register writes supply edge flags today. */
    d->poly_front = d->poly_back = 2;
    {
        uint32_t pm = R(0x4288);
        if (pm & 1) {
            unsigned front = pm >> 4 & 7, back = pm >> 7 & 7;
            if (front > 2 || back > 2)
                d->approx |= OPTICS_APPROX_FIXED;
            else {
                d->poly_front = (uint8_t)front;
                d->poly_back = (uint8_t)back;
            }
            if (d->poly_front == 1 && d->poly_back == 1)
                d->fill = 1;
        }
    }
    { /* Log whether Tiger's driver programs the output selects, once per format and value (I8, UV88 readings unverified) */
        static uint32_t seen[16];
        static unsigned n;
        uint32_t k = format << 16 | (R(US_OUT_FMT_0) & 0xffff);
        unsigned i = 0;
        while (i < n && seen[i] != k)
            i++;
        if (i == n && n < 16) {
            seen[n++] = k;
            fprintf(stderr, "optics-draw: colour format %u, US_OUT_FMT_0 %#x (first: target %#x, pitch %u)\n", format,
                    R(US_OUT_FMT_0), R(RB3D_COLOROFFSET0), pitch & 0x3ffe);
        }
    }
    /* ZB_CNTL: bit 0 stencil, 1 Z test, 2 Z write, 4 separate back-face stencil. ZB_ZSTENCILCNTL: ZFUNC 2:0, then
     * stencil func/fail/zpass/zfail at 5:3, 8:6, 11:9, 14:12 and the back face at 17:15.. 26:24. R300 compare order
     * NEVER LESS LEQUAL EQUAL GEQUAL GREATER NOTEQUAL ALWAYS is mapped to Metal's; stencil ops share Metal's order. */
    static const uint8_t cmp[8] = {0, 1, 3, 2, 6, 4, 5, 7};
    uint32_t zc = R(ZB_CNTL), zs = R(ZB_CNTL + 4), ref = R(ZB_CNTL + 8);
    d->zb_offset = R(ZB_DEPTHOFFSET) & ~31u;
    d->depth_enable = zc >> 1 & 1;
    d->depth_write = (zc >> 2 & 1) & d->depth_enable;
    d->depth_compare = cmp[zs & 7];
    /* Diagnostic switch: OPTICS_DEPTH_EQUAL_AS_LEQUAL=1 draws EQUAL depth tests as LEQUAL (does an exact depth match
     * between passes fail where the R300's 24-bit depth would match?). */
    {
        static int eq = -1;
        if (eq < 0) {
            const char *v = getenv("OPTICS_DEPTH_EQUAL_AS_LEQUAL");
            eq = v && atoi(v) != 0;
        }
        if (eq && d->depth_compare == 2)
            d->depth_compare = 3;
    }
    d->stencil_enable = zc & 1;
    d->stencil_ref = (uint8_t)ref;
    d->stencil_mask = (uint8_t)(ref >> 8);
    d->stencil_writemask = (uint8_t)(ref >> 16);
    d->stencil_op[0] = cmp[zs >> 3 & 7];
    d->stencil_op[1] = zs >> 6 & 7;
    d->stencil_op[2] = zs >> 12 & 7;
    d->stencil_op[3] = zs >> 9 & 7;
    if (zc >> 4 & 1) {
        d->stencil_back[0] = cmp[zs >> 15 & 7];
        d->stencil_back[1] = zs >> 18 & 7;
        d->stencil_back[2] = zs >> 24 & 7;
        d->stencil_back[3] = zs >> 21 & 7;
    } else
        memcpy(d->stencil_back, d->stencil_op, 4);
    /* R3xx CB:COLORPITCH 13:1 encodes two-pixel units; bits 2:1 are not padding (R3xx 3D Registers, p. 14). */
    d->cb_offset = R(RB3D_COLOROFFSET0) & ~31u;
    d->cb_pitch = pitch & 0x3ffeu;
    if (!d->cb_pitch)
        return refuse(reason, "zero colour pitch");
    uint32_t tl = R(SC_SCISSORS_TL), br = R(SC_SCISSORS_BR);
    int32_t x0 = (int32_t)(tl & 0x1fff) - SCISSOR_OFFSET, y0 = (int32_t)(tl >> 13 & 0x1fff) - SCISSOR_OFFSET;
    int32_t x1 = (int32_t)(br & 0x1fff) - SCISSOR_OFFSET + 1, y1 = (int32_t)(br >> 13 & 0x1fff) - SCISSOR_OFFSET + 1;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int32_t)d->cb_pitch)
        x1 = (int32_t)d->cb_pitch;
    d->vte = R(SE_VTE_CNTL);
    for (int i = 0; i < 6; i++)
        d->viewport[i] = f32(R(SE_VPORT_XSCALE + 4 * i));
    /* No register holds the colour buffer's height; the scissor gives it. Doom 3's full-view scissor ends a row past its
     * 640x480 buffer, so unclamped the surface takes the first 2560 bytes of the next VRAM object: every read of that
     * object then writes the whole surface back after a GPU wait (measured: 8.7k write-backs of ~2 ms, 54 -> 40-44 fps),
     * and a clear of the surface reaches into it. With the viewport transform on, a draw covers no pixel centre below
     * the viewport. Window coordinates say nothing of the kind: ATI's RAVE on Mac OS 9 sends them with VTX_XY_FMT and
     * a viewport scale of one row (scale 1, offset 0), and its 640x480 buffer became a surface of one row - drawn,
     * written back and copied to the screen as one row (u738: "colour target 0x8bb63000 640x1", and the old picture
     * stayed on the screen). */
    int window = d->vte >> 8 & 1 && fabsf(d->viewport[2]) == 1.0f;
    if ((d->vte & 0xc) == 0xc && !window) {
        int32_t vb = (int32_t)ceilf(fabsf(d->viewport[2]) + d->viewport[3] - 0.5f);
        if (vb > y0 && vb < y1)
            y1 = vb;
    }
    if (x1 <= x0 || y1 <= y0)
        return refuse(reason, "empty scissor");
    d->width = d->cb_pitch;
    d->height = (uint32_t)y1;
    d->scissor[0] = x0;
    d->scissor[1] = y0;
    d->scissor[2] = x1;
    d->scissor[3] = y1;
    d->color_mask = R(RB3D_COLOR_CHANNEL_MASK) & 15;
    d->color_clear = R(0x4e14);
    d->depth_clear_word = R(0x4f28);
    d->depth_clear_format = R(0x4f10);
    d->depth_clear = optics_draw_depth_clear(d->depth_clear_word, d->depth_clear_format);
    uint32_t af = R(0x4bd4); /* FG_ALPHA_FUNC: reference 7:0, function 10:8, enable 11 */
    d->alpha_test = af >> 11 & 1;
    d->alpha_func = af >> 8 & 7;
    d->alpha_ref = (float)(af & 255) / 255.0f;
    d->resolve = R(0x4e88) & 1;
    d->resolve_ctl = R(0x4e88) & 7;
    d->resolve_offset = R(0x4e80) & ~31u;
    d->resolve_pitch = R(0x4e84) & 0x3ffe; /* AARESOLVE_CTL/OFFSET/PITCH */
    {
        static const uint8_t samples[4] = {2, 3, 4, 6};
        d->aa_config = R(0x4020);
        d->aa_tile = R(0x4018);
        d->aa_mspos[0] = R(0x4010);
        d->aa_mspos[1] = R(0x4014);
        static int on = -1;
        if (on < 0) {
            const char *v = getenv("OPTICS_MSAA");
            on = !v || atoi(v) != 0;
        } /* diagnostic: OPTICS_MSAA=0 draws one sample */
        d->aa_samples = on && d->aa_config & 1 ? samples[d->aa_config >> 1 & 3] : 1;
    } /* GB_AA_CONFIG, GB_TILE_CONFIG, GB_MSPOS0/1 */
    /* Blend: RB3D_CBLEND bit 0 enable, bit 1 separate alpha (else alpha uses the colour factors, as glBlendFunc),
     * function 14:12, src 21:16, dst 29:24; RB3D_ABLEND has the same fields for alpha. Factor codes 32+n, n = ZERO ONE
     * SRC_COLOR 1-SRC_COLOR DST_COLOR 1-DST_COLOR SRC_ALPHA 1-SRC_ALPHA DST_ALPHA 1-DST_ALPHA SRC_ALPHA_SATURATE, then
     * CONST_COLOR 1-CONST_COLOR CONST_ALPHA 1-CONST_ALPHA (RB3D_BLEND_COLOR, Metal's blend colour). Functions:
     * ADD, ADD_NOCLAMP, SUB, SUB_NOCLAMP, MIN, MAX, RSUB, RSUB_NOCLAMP (an 8-bit target clamps either way). Encoded for the
     * executor in Metal's factor/operation enum order, see draw.h. */
    uint32_t blend = R(RB3D_BLENDCNTL);
    /* DISCARD_SRC_PIXELS 5:3 discards "when blending is enabled" (R3xx register reference): with ALPHA_BLEND_ENABLE off
     * the field does nothing. Halo's shadow blur draws so (blending off, discard if alpha is 0); discarding there kept
     * the blurred shadow map's stale background, and the ground under every creature darkened in a square. */
    d->discard = (uint8_t)(blend & 1 ? blend >> 3 & 7 : 0);
    if (d->discard == 7)
        return refuse(reason, "source pixel discard mode 7");
    if (blend & 1) {
        static const uint8_t factor[15] = {0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11, 12, 13, 14},
                             op[8] = {0, 0, 1, 1, 3, 4, 2, 2};
        uint32_t a = blend >> 1 & 1 ? R(RB3D_ABLENDCNTL) : blend,
                 f[4] = {blend >> 16 & 63, blend >> 24 & 63, a >> 16 & 63, a >> 24 & 63};
        for (int i = 0; i < 4; i++)
            if (f[i] < 32 || f[i] > 46)
                return refuse(reason, "blend factor code outside the GL set");
        d->blend_color = R(RB3D_BLEND_COLOR);
        d->blend = 1u << 31 | factor[f[0] - 32] | factor[f[1] - 32] << 4 | (uint32_t)op[blend >> 12 & 7] << 8 |
                   factor[f[2] - 32] << 12 | factor[f[3] - 32] << 16 | (uint32_t)op[a >> 12 & 7] << 20;
    }
    /* Programs */
    /* VAP_CNTL_STATUS bit 8: PVS bypass, the vertex stream vectors are the output vertex. Expressed as a generated
     * pass-through PVS program (output k = input k), so every executor runs one program form. */
    int bypass = R(VAP_CNTL_STATUS) >> 8 & 1;
    unsigned pvs_constants = 0, us_constants, pvs_inputs = 16, us_inputs;
    if (bypass) {
        static PtR2ShaderIR *pass16;
        if (!pass16 && (pass16 = malloc(sizeof *pass16)) && !optics_draw_passthrough(16, pass16)) {
            free(pass16);
            pass16 = NULL;
        }
        if (!pass16)
            return refuse(reason, "PVS bypass program");
        d->pvs = pass16;
        d->pvs_id = 1;
    } else if (!(d->pvs = program(st, PT_R2_SHADER_PVS, &d->pvs_id, &pvs_constants, &pvs_inputs, reason)))
        return 0;
    if (!(d->us = program(st, PT_R2_SHADER_US, &d->us_id, &us_constants, &us_inputs, reason)))
        return 0;
    d->pvs_constants = pvs_constants;
    d->pvs_inputs = pvs_inputs;
    /* Vertex streams: two 16-bit descriptors per register: type 3:0 (FLOAT_1..4, BYTE, D3DCOLOR, SHORT_2, SHORT_4),
     * skip dwords 7:4, PVS input 12:8, LAST_VEC 13, SIGNED 14, NORMALIZE 15. */
    uint32_t vsize = R(VAP_VTX_SIZE) & 0x7f, used = 0;
    Stream stream[16];
    unsigned ns = 0, field[16], vectors = 0;
    for (unsigned i = 0; i < 16; i++) {
        uint32_t s = R(VAP_PROG_STREAM_CNTL_0 + 4 * (i / 2)) >> (16 * (i & 1)) & 0xffff,
                 e = R(VAP_PROG_STREAM_CNTL_EXT_0 + 4 * (i / 2)) >> (16 * (i & 1)) & 0xffff;
        uint32_t type = s & 15, dwords = type < 4 ? type + 1 : type == 7 ? 2 : 1;
        if (type > 7)
            return refuse(reason, "vertex stream type VECTOR_3 or reserved");
        /* Unverified: in bypass the stream vectors in order are the output vertex, whatever their PVS input field;
         * streams sharing a field still fill one vector. Halo's intro movies are YUV draws in PVS bypass whose texture
         * coordinate reads (0,0,0,1) if routed by the input field. Diagnostic switch: OPTICS_BYPASS_DST=1 routes that way. */
        static int by_dst = -1;
        if (by_dst < 0) {
            const char *v = getenv("OPTICS_BYPASS_DST");
            by_dst = v && atoi(v) != 0;
        }
        unsigned dst = s >> 8 & 31;
        if (bypass && !by_dst) {
            unsigned k = 0;
            while (k < ns && field[k] != dst)
                k++;
            field[ns] = dst;
            dst = k < ns ? stream[k].dst : vectors++;
        }
        stream[ns++] = (Stream){s & 0xc00f, dwords, s >> 4 & 15, dst, e};
        used += dwords + (s >> 4 & 15);
        if (s & 0x2000)
            break;
        if (i == 15)
            return refuse(reason, "vertex stream list without LAST_VEC");
    }
    /* Index list for INDX_2: 16-bit pairs (low half first) or 32-bit, after the VF_CNTL word. */
    uint32_t *indices = NULL, nvert = count, first = count ? UINT32_MAX : 0;
    OpticsAos from;
    if (opcode == 0x36) {
        int wide = vf >> 11 & 1;
        uint32_t need = wide ? count : (count + 1) / 2;
        if (1 + need > words)
            return refuse(reason, "index data shorter than the draw");
        indices = malloc((count ? count : 1) * sizeof *indices);
        if (!indices)
            return refuse(reason, "out of memory");
        nvert = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t w = payload[1 + (wide ? i : i / 2)];
            indices[i] = wide ? w : (i & 1 ? w >> 16 : w & 0xffff);
            if (indices[i] >= OPTICS_DRAW_MAX_VERTICES) {
                free(indices);
                return refuse(reason, "vertex index outside the supported range");
            }
            if (indices[i] + 1 > nvert)
                nvert = indices[i] + 1;
            if (indices[i] < first)
                first = indices[i];
        }
        /* The arrays are read from the lowest index on, not from vertex 0: UT2004 draws ranges of one large array,
         * and each draw copied 58 KiB of vertices on average (47.8 GiB a run). */
        if (first) {
            from = *aos;
            for (unsigned s = 0; s < 16; s++)
                from.array[s].offset += (uint64_t)first * from.array[s].stride * 4;
            aos = &from;
            for (uint32_t i = 0; i < count; i++)
                indices[i] -= first;
            nvert -= first;
        }
    }
    if (nvert > OPTICS_DRAW_MAX_VERTICES ||
        (opcode == 0x35 && (!vsize || used > vsize || (uint64_t)count * vsize + 1 > words))) {
        free(indices);
        return refuse(reason, "vertex size/count inconsistent with the packet");
    }
    /* 3D_LOAD_VBPNTR arrays give each vertex one sequence of dwords that the streams take in order (their dwords, then
     * SKIP_DWORDS), so one array may feed several streams: Cro-Mag Rally's terrain (Tiger's driver) is one 6-dword array
     * for FLOAT_3, BYTE and FLOAT_2 streams. Each stream then reads a view into its array; a stream across two arrays is
     * refused. Arrays matching the streams one to one are read as before. */
    OpticsAos view;
    if (opcode != 0x35 && aos->count < ns) {
        view = *aos;
        view.local = 0;
        for (unsigned s = 0, a = 0, at = 0; s < ns; s++) {
            while (a < aos->count && at >= aos->array[a].components)
                at -= aos->array[a++].components;
            if (a == aos->count || at + stream[s].dwords > aos->array[a].components) {
                free(indices);
                return refuse(reason, "vertex stream across arrays or past the last array");
            }
            view.array[s] = aos->array[a];
            view.array[s].offset += 4u * at;
            view.array[s].components -= at;
            view.local |= (aos->local >> a & 1) << s;
            at += stream[s].dwords + stream[s].skip;
        }
        view.count = ns;
        aos = &view;
    }
    d->vertices = nvert;
    for (unsigned s = 0; s < ns; s++)
        if (stream[s].dst + 1 > d->inputs)
            d->inputs = stream[s].dst + 1;
    if (d->inputs > OPTICS_DRAW_INPUTS) {
        free(indices);
        return refuse(reason, "PVS input index beyond 15");
    }
    /* Array data endian (vap_swap). VC_SWAP swaps what the VAP fetches from system memory (GART/AGP), as
     * CP_RB_CNTL.BUF_SWAP is documented to; arrays in local VRAM are read as stored. Observed: Tiger's driver keeps
     * VC_SWAP 2 for every draw, its GART arrays hold big-endian floats and Doom 3's vertex buffers in VRAM little-endian
     * ones (the CPU wrote them through aperture 0's 32-bit swap); swapping those too gave garbage positions. swap 4: mixed
     * draw, per array in the decoder below, not in a raw snapshot. */
    unsigned vc_swap = R(VAP_CNTL_STATUS) & 3, local = 0, all = 0;
    if (opcode != 0x35)
        for (unsigned s = 0; s < ns; s++) {
            all |= 1u << s;
            if (aos->local >> s & 1)
                local |= 1u << s;
        }
    unsigned swap = !local ? vc_swap : local == all || !vc_swap ? 0 : 4;
    d->diag_vap_cntl_status = R(VAP_CNTL_STATUS);
    d->diag_array0 = opcode != 0x35 && aos->count ? (uint32_t)aos->array[0].offset : 0;
    static int norm2 = -1;
    if (norm2 < 0) {
        const char *v = getenv("OPTICS_VAP_NORM2");
        norm2 = !v || atoi(v) != 0;
    }
    for (unsigned s = 0; s < ns; s++)
        if ((stream[s].type & 0xc00f) >> 14 == 3 && (stream[s].type & 15) >= 4) {
            unsigned method = R(VAP_PSC_SGN_NORM_CNTL) >> (2 * s) & 3;
            if (method == 3 || (method == 2 && !norm2)) {
                free(indices);
                return refuse(reason, "signed normalization method 2 disabled or method 3 reserved");
            }
        }
    /* Polygons as points (GL_POINT for both faces) before the raw-vertex choice: points expand into quads on the CPU
     * from d->vertex, which a raw snapshot leaves unset (u370: gl-features crashed the engine on a NULL d->vertex). */
    int point_flags = aos && aos->edge && (prim == 4 || prim == 13 || prim == 15);
    if (!d->poly_front && !d->poly_back &&
        (prim == 4 || prim == 5 || prim == 6 || prim == 13 || prim == 14 || prim == 15))
        prim = 1;
    int raw = opcode != 0x35 && prim != 1 && raw_snapshot(d, stream, ns, aos, swap, fetch, fetch_context);
    if (!raw && prim != 1)
        raw = raw_stream_snapshot(d, stream, ns, aos, opcode == 0x35 ? payload + 1 : NULL, vsize,
                                  opcode == 0x35 ? 0 : swap, R(VAP_PSC_SGN_NORM_CNTL), fetch, fetch_context);
    if (!raw) {
        d->vertex = malloc((nvert ? nvert : 1) * sizeof *d->vertex);
        if (!d->vertex) {
            free(indices);
            return refuse(reason, "out of memory");
        }
        /* One fetch per array for the vertex range (not one translation and ownership check per attribute per vertex). */
        uint8_t *array[16] = {0};
        if (opcode != 0x35 && nvert)
            for (unsigned s = 0; s < ns; s++) {
                unsigned n = stream[s].dwords < aos->array[s].components ? stream[s].dwords : aos->array[s].components;
                size_t span = (size_t)(nvert - 1) * aos->array[s].stride * 4 + 4u * n;
                if (!(array[s] = malloc(span ? span : 1)) ||
                    !fetch(fetch_context, aos->array[s].offset, array[s], span)) {
                    for (unsigned k = 0; k <= s; k++)
                        free(array[k]);
                    free(indices);
                    return refuse(reason, "vertex array outside GPU memory");
                }
            }
        for (uint32_t v = 0; v < nvert; v++) {
            const uint32_t *in = opcode == 0x35 ? payload + 1 + (size_t)v * vsize : NULL;
            unsigned at = 0;
            for (unsigned k = 0; k < OPTICS_DRAW_INPUTS; k++) {
                d->vertex[v][k][0] = d->vertex[v][k][1] = d->vertex[v][k][2] = 0;
                d->vertex[v][k][3] = 1;
            }
            for (unsigned s = 0; s < ns; s++) {
                uint32_t w[4] = {0, 0, 0, 0};
                unsigned got = 4;
                if (in) {
                    for (unsigned c = 0; c < stream[s].dwords; c++)
                        w[c] = in[at + c];
                    at += stream[s].dwords + stream[s].skip;
                } else {
                    unsigned n =
                            stream[s].dwords < aos->array[s].components ? stream[s].dwords : aos->array[s].components;
                    const uint8_t *b = array[s] + (size_t)v * aos->array[s].stride * 4;
                    unsigned sw = local >> s & 1 ? 0 : vc_swap;
                    for (unsigned c = 0; c < n; c++) {
                        uint32_t x;
                        memcpy(&x, b + 4 * c, 4);
                        w[c] = vap_swap(x, sw);
                    } /* LE host: one load, not four (measured: the CP's hottest loop) */
                    got = n;
                }
                float raw[4];
                decode_stream(stream[s].type, R(VAP_PSC_SGN_NORM_CNTL) >> (2 * s) & 3, w, raw);
                /* A float array narrower than its stream reads (0, 0, 0, 1) for the absent components: the R200's
                 * position arrays of three under W0 (Cartoon, Specular, PearDemo, VolumeTexture, u452) had w = 0. */
                if (got < stream[s].dwords && (stream[s].type & 15) <= 3)
                    for (unsigned c = got; c < 4; c++)
                        raw[c] = c == 3 ? 1.0f : 0.0f;
                for (unsigned c = 0; c < 4; c++) {
                    if (!(stream[s].ext >> (12 + c) & 1))
                        continue;
                    unsigned sel = stream[s].ext >> (3 * c) & 7;
                    d->vertex[v][stream[s].dst][c] = sel < 4 ? raw[sel] : sel == 5 ? 1.0f : 0.0f;
                }
            }
        }
        for (unsigned s = 0; s < ns; s++)
            free(array[s]);
    }
    if (d->poly_front && d->poly_back && (d->poly_front == 1 || d->poly_back == 1) &&
        (!indices || prim >= 13 || (aos && aos->edge) || d->poly_front != d->poly_back) &&
        (prim == 4 || prim == 5 || prim == 6 || prim == 13 || prim == 14 || prim == 15)) {
        d->polyline = 1;
        d->poly_prim = (uint8_t)prim;
        d->poly_count = count;
        d->fill = 0;
    }
    /* Lines (2), line strip (3) and line loop (12) as Metal one-pixel lines (Cinebench draws GL_LINES). Approximation:
     * GA_LINE_CNTL width and stipple are not modelled; draw quads when wide lines show up. */
    if (prim == 2 || prim == 3 || prim == 12) {
        uint32_t n = prim == 2 ? count / 2 : count < 2 ? 0 : prim == 3 ? count - 1 : count;
        d->lines = 1;
        d->cull = 0;
        d->depth_bias = d->depth_slope = 0;
        d->indices = n * 2;
        d->line_width = (float)(R(0x4234) & 0xffff) / 6.0f;
        d->index = malloc((n ? n : 1) * 2 * sizeof *d->index);
        if (!d->index) {
            free(indices);
            return refuse(reason, "out of memory");
        }
        for (uint32_t l = 0; l < n; l++) {
            uint32_t a = prim == 2 ? 2 * l : l, b = prim == 2 ? 2 * l + 1 : l + 1 == count ? 0 : l + 1;
            d->index[2 * l] = indices ? indices[a] : a;
            d->index[2 * l + 1] = indices ? indices[b] : b;
        }
        free(indices);
        indices = NULL;
        prim = 0;
    }
    /* Triangles */
    if (prim == 1) { /* points: expand into sprite quads (an indexed draw's points in index order) */
        uint32_t ps = R(GA_POINT_SIZE);
        d->sprite = 1;
        d->cull = 0;
        d->depth_bias = d->depth_slope = 0;
        d->point_size[0] = (float)(ps >> 16) / 6.0f;
        d->point_size[1] = (float)(ps & 0xffff) / 6.0f; /* 1/12-pixel radius units */
        for (int i = 0; i < 4; i++)
            d->sprite_st[i] = f32(R(GA_POINT_S0 + 4 * i));
        {
            uint32_t mm = R(0x4230);
            d->point_min = (float)(mm & 0xffff) / 6.0f;
            d->point_max = (float)(mm >> 16) / 6.0f;
        }
        float(*quad)[OPTICS_DRAW_INPUTS][4] = calloc(count * 4u ? count * 4u : 1, sizeof *quad);
        d->corner = calloc(count * 4u ? count * 4u : 1, 1);
        if (!quad || !d->corner) {
            free(quad);
            free(indices);
            return refuse(reason, "out of memory");
        }
        static const uint8_t ring[4] = {0, 1, 3, 2}; /* quad-list vertices go around: TL, TR, BR, BL */
        uint32_t kept = 0;
        for (uint32_t v = 0; v < count; v++) {
            uint32_t j = indices ? indices[v] : v;
            if (point_flags && !aos->edge[j + (indices ? first : 0)])
                continue;
            for (int c = 0; c < 4; c++) {
                memcpy(quad[4 * kept + c], d->vertex[j], sizeof quad[0]);
                d->corner[4 * kept + c] = ring[c];
            }
            kept++;
        }
        count = kept;
        free(d->vertex);
        d->vertex = quad;
        d->vertices = count * 4;
        count *= 4;
        prim = 13;
        free(indices);
        indices = NULL;
    }
    if (!d->lines) {
        uint32_t tri = prim == 4                ? count / 3
                       : prim == 5 || prim == 6 ? (count >= 3 ? count - 2 : 0)
                       : prim == 13             ? count / 4 * 2
                       : prim == 14             ? (count >= 4 ? (count - 2) / 2 * 2 : 0)
                       : prim == 15             ? (count >= 3 ? count - 2 : 0)
                                                : UINT32_MAX;
        if (tri == UINT32_MAX) {
            free(indices);
            return refuse(reason, "primitive type other than triangles/fans/strips/quads/polygon");
        }
        d->indices = tri * 3;
        d->index = malloc((tri ? tri : 1) * 3 * sizeof *d->index);
        if (!d->index) {
            free(indices);
            return refuse(reason, "out of memory");
        }
        /* Flat shading (GA_COLOR_CONTROL 2 bits per colour, 1 FLAT; PROVOKING_VERTEX [17:16] 0..2 first..third, 3 last):
         * Metal takes a flat value from a triangle's first vertex, so each triangle is rotated (its winding kept) to
         * start with GL's provoking vertex: the chosen one of a list, strip or fan triangle, the last vertex of a quad
         * (whose two triangles then fan around it), the first of a polygon. */
        uint32_t cc = R(0x4278);
        int flat = !d->sprite && ((cc & 3) == 1 || (cc >> 4 & 3) == 1 || (cc >> 8 & 3) == 1 || (cc >> 12 & 3) == 1);
        unsigned pv = cc >> 16 & 3;
        if (pv == 3)
            pv = 2;
        for (uint32_t t = 0; t < tri; t++) {
            uint32_t *o = d->index + 3 * t, first = ~0u;
            if (prim == 4) {
                o[0] = 3 * t;
                o[1] = 3 * t + 1;
                o[2] = 3 * t + 2;
                first = 3 * t + pv;
            } else if (prim == 5 || prim == 15) {
                o[0] = 0;
                o[1] = t + 1;
                o[2] = t + 2;
                first = prim == 15 ? 0 : pv ? t + pv : 0;
            } else if (prim == 6) {
                o[0] = t;
                o[1] = t & 1 ? t + 2 : t + 1;
                o[2] = t & 1 ? t + 1 : t + 2;
                first = t + pv;
            } else if (prim == 13) {
                uint32_t q = t / 2 * 4;
                if (flat) {
                    o[0] = q + 3;
                    o[1] = t & 1 ? q + 1 : q;
                    o[2] = t & 1 ? q + 2 : q + 1;
                } else if (t & 1) {
                    o[0] = q;
                    o[1] = q + 2;
                    o[2] = q + 3;
                } else {
                    o[0] = q;
                    o[1] = q + 1;
                    o[2] = q + 2;
                }
            } else {
                uint32_t q = t / 2 * 2;
                if (t & 1) {
                    o[0] = q;
                    o[1] = q + 3;
                    o[2] = q + 2;
                } else {
                    o[0] = q;
                    o[1] = q + 1;
                    o[2] = q + 3;
                }
                first = q + 3;
            } /* quad q,q+1,q+3,q+2 split along q..q+3 */
            if (flat && first != ~0u)
                for (int k = 0; k < 2 && o[0] != first; k++) {
                    uint32_t x = o[0];
                    o[0] = o[1];
                    o[1] = o[2];
                    o[2] = x;
                }
            if (indices)
                for (int k = 0; k < 3; k++)
                    o[k] = indices[o[k]];
        }
        if (indices && d->polyline) {
            *order = indices;
            *lowest = first;
        } else
            free(indices);
        indices = NULL;
    }
    /* VAP output vertex: position, colours 0..3, then texture coordinate sets 0..7 in order; flattened scalar slots
     * of the texture coordinates are what RS_IP texture pointers index.
     * The rasterizer input packet streams the VAP output after the position - RS_COUNT IC_COUNT colours, then the
     * texture components - so VAP colours beyond IC_COUNT carry texture components. Cinebench R10 (1.2% of its draws):
     * VAP colours 0-3, no texture coordinates, IC_COUNT 2, IT_COUNT 3, the PVS writes position, colour 0 and colour 2,
     * and RS_IP7 takes S, T, R from texture components 0-2 (Unverified: that is colour 2). Applied only where a texture
     * pointer reaches past the texture coordinates (otherwise refused), so no other draw changes. */
    uint32_t f0 = R(VAP_OUT_VTX_FMT_0), f1 = R(VAP_OUT_VTX_FMT_1);
    d->diag_out_fmt[0] = f0;
    d->diag_out_fmt[1] = f1;
    if (!(f0 & 1))
        return refuse(reason, "VAP output without position");
    unsigned slot = 1, color_slot[4] = {~0u, ~0u, ~0u, ~0u}, scal_out[64], scal_comp[64], nscal = 0,
             ic = R(RS_COUNT) >> 7 & 15, ncol = 0, ntex = 0, reach = 0;
    if (f0 >> 16 & 1) {
        if (d->sprite)
            d->point_size_output = (uint8_t)slot;
        slot++;
    } /* PT_SIZE_PRESENT: the size follows the position */
    for (unsigned c = 0; c < 4; c++)
        if (f0 >> (1 + c) & 1)
            color_slot[c] = slot++;
    if (d->fog && d->fog_select < 4) {
        if (color_slot[d->fog_select] == ~0u) {
            d->fog = 0;
            d->approx |= OPTICS_APPROX_FIXED;
        } else
            d->fog_output = (uint8_t)color_slot[d->fog_select];
    }
    for (unsigned t = 0; t < 8; t++)
        ntex += f1 >> (3 * t) & 7;
    {
        uint32_t
                gb = R(0x4008),
                sc = R(0x4238); /* GB_ENABLE: LINE_STUFF 1, TRIANGLE_STUFF 2 for the sets whose TEXn_SOURCE (31:16) is set */
        if (!(gb >> 16)) {
        } else if (d->lines && gb >> 1 & 1) {
            d->stuff = 1;
            d->stipple_reset = (uint8_t)(sc & 3);
            d->stipple_scale = f32(sc & ~3u);
            d->line_s[0] = f32(R(0x4264));
            d->line_s[1] = f32(R(0x4268));
            if (d->stipple_reset != 1 && d->stipple_reset != 2)
                d->approx |= OPTICS_APPROX_FIXED;
        } else if (!d->lines && !d->sprite && gb >> 2 & 1) {
            uint32_t ts = R(0x4214);
            d->stuff = 2;
            d->stipple_shift[0] = (uint8_t)(ts & 15);
            d->stipple_shift[1] = (uint8_t)(ts >> 16 & 15);
        }
    }
    for (unsigned i = 0, n = (R(RS_INST_COUNT) & 15) + 1; i < n; i++) {
        uint32_t in = R(RS_INST_0 + 4 * i), ip = R(RS_IP_0 + 4 * (in & 7));
        if (in >> 3 & 1)
            for (unsigned c = 0; c < 4; c++)
                if ((ip >> (13 + 3 * c) & 7) < 4 && (ip & 63) + (ip >> (13 + 3 * c) & 7) + 1 > reach)
                    reach = (ip & 63) + (ip >> (13 + 3 * c) & 7) + 1;
    }
    if (reach > ntex && !d->sprite)
        for (unsigned c = 0; c < 4; c++)
            if (color_slot[c] != ~0u && ncol++ >= ic)
                for (unsigned q = 0; q < 4; q++) {
                    scal_out[nscal] = color_slot[c];
                    scal_comp[nscal++] = q;
                }
    for (unsigned t = 0; t < 8; t++) {
        unsigned n = f1 >> (3 * t) & 7;
        if (!n)
            continue;
        if (n > 4)
            return refuse(reason, "texture coordinate set wider than 4");
        for (unsigned c = 0; c < n; c++) {
            scal_out[nscal] = slot;
            scal_comp[nscal++] = c;
        }
        slot++;
    }
    if (slot > 16)
        return refuse(reason, "too many VAP outputs");
    /* RS: instruction i routes a texture interpolator and/or a colour interpolator into US temporaries. */
    unsigned ninst = (R(RS_INST_COUNT) & 15) + 1;
    for (unsigned i = 0; i < ninst; i++) {
        uint32_t inst = R(RS_INST_0 + 4 * i);
        for (int tex = 1; tex >= 0; tex--) {
            int write = tex ? inst >> 3 & 1 : inst >> 14 & 1;
            unsigned ip = tex ? inst & 7 : inst >> 11 & 7, addr = tex ? inst >> 6 & 31 : inst >> 17 & 31;
            if (!write)
                continue;
            if (d->varyings == OPTICS_DRAW_VARYINGS)
                return refuse(reason, "more than 8 rasterized varyings");
            uint32_t ipv = R(RS_IP_0 + 4 * ip);
            unsigned k = d->varyings;
            if (tex) {
                unsigned ptr = ipv & 63, out = ~0u;
                for (unsigned c = 0; c < 4; c++) {
                    unsigned sel = ipv >> (13 + 3 * c) & 7;
                    if (sel < 4 && ptr + sel >= nscal) {
                        /* Unverified: a component past the VAP output reads as GL's default texture coordinate (0,0,0,1).
                         * Some of Halo's fragment programs read texture coordinates 5 and 6 that the vertex program
                         * does not write; Tiger's driver points their RS_IP past the VAP output, at scalar 20 of 20. */
                        if (!d->sprite && !d->stuff) {
                            d->component[k][c] = (uint8_t)(c == 3 ? 5 : 4);
                            continue;
                        }
                        unsigned g = ptr + sel - nscal;
                        d->stuffed[k] = 1;
                        d->component[k][c] = (uint8_t)(g < 2 ? g : g == 3 ? 5 : 4);
                    } else if (sel < 4) {
                        if (d->stuffed[k])
                            return refuse(reason, "RS varying mixes generated and vertex coordinates");
                        if (out == ~0u)
                            out = scal_out[ptr + sel];
                        else if (out != scal_out[ptr + sel])
                            return refuse(reason, "RS varying spans two VAP outputs");
                        d->component[k][c] = (uint8_t)scal_comp[ptr + sel];
                    } else
                        d->component[k][c] = sel == 5 ? 5 : 4;
                }
                if (out == ~0u) { /* constant-only varying: route position, every component replaced */
                    out = 0;
                }
                d->pvs_output[k] = (uint8_t)out;
            } else {
                unsigned cp = ipv >> 6 & 7, fmt = ipv >> 9 & 15;
                static const int8_t table[16][4] = {{0, 1, 2, 3}, {0, 1, 2, 4}, {0, 1, 2, 5}, {0},
                                                    {4, 4, 4, 3}, {4, 4, 4, 4}, {4, 4, 4, 5}, {0},
                                                    {5, 5, 5, 3}, {5, 5, 5, 4}, {5, 5, 5, 5}};
                if (fmt == 3 || fmt == 7 || fmt > 10)
                    return refuse(reason, "RS colour format not modelled");
                /* Formats 5, 6, 9 and 10 are constants: they read no VAP colour (routed from position, every component
                 * replaced, as a constant-only texture varying). */
                bool reads = fmt < 3 || fmt == 4 || fmt == 8;
                if (reads && (cp >= 4 || color_slot[cp] == ~0u)) {
                    static char text[8][16][112];
                    /* Its value matters only if a US step reads it and the US result can be seen: colour writes, the alpha
                     * test, a depth output or a KIL (Doom 3 draws with VAP output position only read colour 3). */
                    int seen = d->color_mask || d->alpha_test || d->us->writes_depth;
                    for (unsigned q = 0; q < d->us->step_count && !seen; q++)
                        seen = d->us->step[q].kind == PT_R2_STEP_TEX && d->us->step[q].u.tex.op == 2;
                    if (seen && us_reads(d->us, addr)) {
                        if (!text[cp][fmt][0])
                            snprintf(
                                    text[cp][fmt], sizeof text[0][0],
                                    "RS colour %u (format %u) absent from the VAP output (VAP_OUT_VTX_FMT_0 %#x, _1 %#x), read by the US",
                                    cp, fmt, f0, f1);
                        return refuse(reason, text[cp][fmt]);
                    }
                    reads = false;
                    fmt = 5; /* unobservable: a constant (0,0,0,0) */
                }
                d->pvs_output[k] = (uint8_t)(reads ? color_slot[cp] : 0);
                for (unsigned c = 0; c < 4; c++)
                    d->component[k][c] = (uint8_t)table[fmt][c];
                if (reads && cp < 4 && (R(0x4278) >> (4 * cp) & 3) == 1 && !d->sprite && !d->lines)
                    d->flat |= (uint8_t)(1u << k);
            }
            d->us_input[k] = (uint8_t)addr;
            d->varyings++;
        }
    }
    /* Interfaces */
    /* Unsupplied PVS inputs read the stream default (0,0,0,1); PVS outputs beyond the VAP output format are dropped. */
    unsigned outs = slot;
    for (unsigned o = 0; o < 32; o++)
        if (d->pvs->outputs >> o & 1 && o + 1 > outs)
            outs = o + 1;
    d->inputs = OPTICS_DRAW_INPUTS;
    d->vi.abi = d->fi.abi = PT_R2_SHADER_ABI;
    d->vi.input_count = OPTICS_DRAW_INPUTS;
    d->vi.output_count = outs;
    d->vi.constant_count = 256;
    unsigned fin = 1;
    for (unsigned k = 0; k < d->varyings; k++)
        if (d->us_input[k] + 1u > fin)
            fin = d->us_input[k] + 1u;
    d->fi.input_count = fin;
    d->fi.output_count = 4;
    d->fi.constant_count = 32;
    d->fi.texture_mask = d->us->textures;
    PtR2ShaderError e;
    if (pt_r2_shader_check_interface(d->pvs, &d->vi, &e) != PT_R2_SHADER_OK)
        return refuse(reason, "PVS program does not fit the VAP interface");
    if (pt_r2_shader_check_interface(d->us, &d->fi, &e) != PT_R2_SHADER_OK)
        return refuse(reason, "US program does not fit the RS interface");
    /* Constants, from VAP_PVS_CONST_CNTL's PVS_CONST_BASE_OFFSET (7:0), which every constant address adds. Tiger's
     * driver leaves it 0; Leopard's window server runs at instruction 128 with its constants at 128. tu-turu-tutu */
    for (unsigned i = 0, base = R(0x22d4) & 255; i < (pvs_constants ? pvs_constants : 1); i++) {
        uint32_t w[4] = {0};
        if (optics_r300_pvs_vector(st, 512 + base + i, w) != OPTICS_STATE_OK)
            memset(w, 0, sizeof w);
        for (int c = 0; c < 4; c++)
            d->pvs_constant[i][c] = f32(w[c]);
    }
    for (unsigned i = 0; i < 32; i++)
        for (int c = 0; c < 4; c++)
            d->us_constant[i][c] = f24(R(US_ALU_CONST_0 + 16 * i + 4 * c));
    /* Textures used by the fragment program */
    uint32_t enabled = R(TX_ENABLE);
    for (unsigned u = 0; u < OPTICS_DRAW_TEXTURES; u++) {
        if (!(d->us->textures >> u & 1))
            continue;
        OpticsTexture *t = &d->texture[u];
        /* A disabled unit the program samples (Halo while it switches to full screen; gl-features: a unit without a
         * texture): (0, 0, 0, 1), what ARB_fragment_program gives for a unit without a complete texture (Apple's software
         * renderer gives white or black depending on what ran before). Unverified: the R300's own result. */
        if (!(enabled >> u & 1)) {
            memset(t, 0, sizeof *t);
            t->absent = 1;
            t->width = t->height = t->pitch = 1;
            t->levels = 1;
            t->bpp = 4;
            for (int c = 0; c < 4; c++)
                t->select[c] = (uint8_t)c;
            d->texture_mask |= 1u << u;
            continue;
        }
        uint32_t f0t = R(TX_FORMAT0_0 + 4 * u), f1t = R(TX_FORMAT1_0 + 4 * u), f2t = R(TX_FORMAT2_0 + 4 * u),
                 off = R(TX_OFFSET_0 + 4 * u), flt = R(TX_FILTER0_0 + 4 * u);
        t->width = (f0t & 0x7ff) + 1;
        t->height = (f0t >> 11 & 0x7ff) + 1;
        t->pitch = f0t >> 31 ? (f2t & 0x3fff) + 1 : t->width;
        t->format = f1t & 31;
        t->offset = off & ~31u;
        t->tile = (uint8_t)(off >> 2 & 7);
        /* Decoded through the renderer's linear layouts: X8 -> R8, Y8X8 -> RG8, W8Z8Y8X8 -> RGBA8 (X first), the 16-bit
         * formats (X in the low bits) -> 565/4444/1555 whose RGBA decode is Z,Y,X,W. */
        static const uint8_t to_rgba[4] = {2, 1, 0, 3};
        const uint8_t *map = NULL;
        if (t->format == 0x0) {
            t->layout = OPTICS_PIXEL_R8;
            t->bpp = 1;
        } else if (t->format == 0xc) {
            t->layout = OPTICS_PIXEL_RGBA8;
            t->bpp = 4;
        } else if (t->format == 0x3) {
            t->layout = OPTICS_PIXEL_RG8;
            t->bpp = 2;
        } /* Y8X8: X byte first */
        else if (t->format == 0xe) {
            t->layout = OPTICS_PIXEL_RGBA8;
            t->bpp = 8;
            d->approx |= OPTICS_APPROX_WIDE;
        } /* W16Z16Y16X16: the executor keeps each high byte */
        else if (t->format == 0x1) {
            t->layout = OPTICS_PIXEL_R8;
            t->bpp = 2;
            d->approx |= OPTICS_APPROX_WIDE;
        } /* X16 (SimCity 4): the same */
        else if (t->format == 0xd) {
            t->layout = OPTICS_PIXEL_RGBA8;
            t->bpp = 4;
            d->approx |= OPTICS_APPROX_WIDE;
        } /* W2Z10Y10X10: the executor rounds X, Y, Z to 8 bits */
        else if (t->format == 0x5) {
            t->layout = OPTICS_PIXEL_RGBA8;
            t->bpp = 1;
        } /* Z3Y3X2: the executor expands each texel to X, Y, Z, 1 */
        else if (t->format == 0x6) {
            t->layout = OPTICS_PIXEL_RGB565_LE;
            t->bpp = 2;
            map = to_rgba;
        } else if (t->format == 0xa) {
            t->layout = OPTICS_PIXEL_ARGB4444_LE;
            t->bpp = 2;
            map = to_rgba;
        } else if (t->format == 0xb) {
            t->layout = OPTICS_PIXEL_ARGB1555_LE;
            t->bpp = 2;
            map = to_rgba;
        }
        /* Formats 0xf-0x11 (sampled by SimCity 4 and Halo): DXT1, DXT3, DXT5 (r300_reg.h), 4x4 blocks of little-endian
         * words as stored (observed: DXT5 alpha endpoints 255, 0 at byte 0), bpp the block size, levels in the tight
         * layout described at TX_FILTER0 below. Components by the selects Tiger's driver programs (observed in Doom 3):
         * DXT1 Z,Y,X,ONE, so X=B, Y=G, Z=R as ARGB8888; DXT3/5 W,Z,Y,X, so X=A, Y=B, Z=G, W=R. Read as X=R, the HUD came
         * out opaque cyan. */
        else if (t->format >= 0xf && t->format <= 0x11) {
            static const uint8_t dxt35[4] = {3, 2, 1, 0};
            t->layout = OPTICS_PIXEL_DXT1 + (t->format - 0xf);
            t->bpp = t->format == 0xf ? 8 : 16;
            map = t->format == 0xf ? to_rgba : dxt35;
        } else if (t->format == 0x14 || t->format == 0x15) {
            /* On by default (the Setup Assistant movie draws YUV422); OPTICS_YUV422=0 turns it off. */
            const char *v = getenv("OPTICS_YUV422");
            if (v && !strcmp(v, "0"))
                return refuse(reason, "YUV422 disabled (OPTICS_YUV422=0)");
            if ((f1t >> 22 & 3) != 1)
                return refuse(reason, "YUV422 requires clamped hardware CSC; raw/no-clamp needs separate float layout");
            if (t->width == 1)
                return refuse(reason, "YUV422 needs complete chroma pairs");
            /* An odd width (Puma's Setup Assistant movie, 15.12: 630 draws refused, a blank window): the last column has
             * half a chroma pair - it is left out; the pitch is already taken. */
            t->width &= ~1u;
            d->approx |=
                    OPTICS_APPROX_YUV601; /* Unverified: BT.601 coefficients, not checked against Tiger or hardware. */
            t->layout = optics_pixel_r300_yuv(f1t);
            t->bpp = 2;
        } else if (t->format >= 0x18 &&
                   t->format <= 0x1d) { /* float: X, XW, XYZW at 16 or 32 bits per component (r300_reg.h FL_*); expanded
                                                       * to RGBA32F on the CPU by the executor */
            static const uint8_t comps[6] = {1, 2, 4, 1, 2, 4};
            unsigned k = t->format - 0x18;
            t->floating = (uint8_t)(1 + k);
            t->bpp = (uint8_t)(comps[k] * (k < 3 ? 2 : 4));
            t->layout = OPTICS_PIXEL_RGBA8;
        } else {
            static char text[32][40];
            if (!text[t->format][0])
                snprintf(text[t->format], sizeof text[0], "texture format 0x%02x not modelled", t->format);
            return refuse(reason, text[t->format]);
        }
        /* TX_FORMAT1 SIGNED_W/Z/Y/X 8:5 (r300_reg.h): read as unsigned. Tiger's OpenGL on this card offers no signed
         * texture format (no ATI_envmap_bumpmap, NV_texture_shader or snorm extension in its list), so only the driver
         * itself could set them; the draws are counted to show it if it does. */
        if (f1t >> 5 & 15)
            d->approx |= OPTICS_APPROX_SIGNED;
        /* Tiger 10.4's driver keeps texture memory byte-swapped and lets the texture unit swap it back (TX_OFFSET
         * ENDIAN_SWAP); 10.4.11 does not. */
        t->swap = (uint8_t)(off & 3);
        /* TEX_COORD_TYPE 26:25: 0 2D, 1 3D (depth: TX_FORMAT0 [25:22] log2, slices one after another), 2 cube
         * (Doom 3's normalization and light cube maps), 3 reserved. */
        if ((f1t >> 25 & 3) == 3)
            return refuse(reason, "texture coordinate type 3 (reserved)");
        if ((f1t >> 25 & 3) == 1) {
            t->depth = 1u << (f0t >> 22 & 15);
            d->fi.texture_dimension[u] = 1;
            if (t->layout >= OPTICS_PIXEL_YUYV601_SIGNED)
                return refuse(reason, "3D texture in a YUV or compressed format");
        }
        if ((f1t >> 25 & 3) == 2) {
            if (t->width != t->height)
                return refuse(reason, "cube map faces not square");
            t->cube = 1;
            d->fi.texture_dimension[u] = 2;
        }
        if (t->floating && (t->depth || t->cube))
            return refuse(reason, "3D or cube float texture");
        static const unsigned shift[4] = {12, 15, 18, 9}; /* output R,G,B,A select fields */
        for (unsigned c = 0; c < 4; c++) {
            unsigned s = t->format == 0x14 || t->format == 0x15 ? c : f1t >> shift[c] & 7;
            if (s > 5)
                return refuse(reason, "texture component select CUT_Z/W");
            t->select[c] = (uint8_t)(map && s < 4 ? map[s] : s);
        }
        /* DXT1: the fourth code of a three-colour block is transparent black, alpha 0, also where the alpha select is ONE.
         * Tiger's driver selects ONE for alpha in SimCity 4's DXT1 textures (Doom 3's too): with the select, its trees and
         * buildings came out in black boxes; with the block's alpha they look right. Unverified against an
         * R300: inferred from SimCity 4 drawing correctly on real Macs. OPTICS_DXT1_ALPHA=0 keeps the select. */
        {
            static int on = -1;
            if (on < 0) {
                const char *v = getenv("OPTICS_DXT1_ALPHA");
                on = !v || atoi(v) != 0;
            }
            if (on && t->format == 0xf && t->select[3] == 5)
                t->select[3] = 3;
        }
        t->linear = (flt >> 9 & 3) >= 2; /* 2 linear, 3 anisotropic */
        /* TX_FILTER0: CLAMP_S 2:0, CLAMP_T 5:3 (WRAP, MIRROR, CLAMP_TO_EDGE, MIRROR_ONCE_TO_EDGE, CLAMP, MIRROR_ONCE,
         * CLAMP_TO_BORDER, MIRROR_ONCE_TO_BORDER), MAG 10:9 and MIN 12:11 (1 point, 2 linear, 3 anisotropic), MIP 14:13
         * (0 none, 1 point, 2 linear), MAX_MIP_LEVEL 20:17 (the first level used). Approximation: CLAMP (GL_CLAMP) as edge
         * clamp, border modes with a zero border (TX_BORDER_COLOR not modelled).
         * Mip levels: NUM_LEVELS = TX_FORMAT0 29:26, levels - 1. Tiger's driver stores them one after another from the
         * largest, rows of exactly width * bytes per texel, a cube's six faces (a 3D texture's slices) of a level
         * together: in 461 of 517 mipmapped textures of HL and Doom 3 (a cube map among them) each level matched a 2x2
         * box filter of the level
         * above better in this layout than with rows padded to 32 bytes as R5xx Acceleration 4.1 describes for its parts,
         * in none worse; levels smaller than a micro tile are padded to it (texture_levels in frontend_metal.mm). Anisotropy: MAG/MIN 3; bits 23:21 were 3 in every such texture there. Unverified: read as log2 of
         * the largest ratio (8:1). */
        static const uint8_t address[8] = {2, 3, 0, 1, 0, 1, 4, 1};
        unsigned mip = flt >> 13 & 3, levels = f0t >> 26 & 15, full = 1,
                 aniso = (flt >> 9 & 3) == 3 || (flt >> 11 & 3) == 3 ? flt >> 21 & 7 : 0;
        for (unsigned m = t->width > t->height ? t->width : t->height, z = t->depth; (z > m ? z : m) > 1;
             m >>= 1, z >>= 1)
            full++; /* 3D: the depth too */
        if (mip == 3)
            return refuse(reason, "texture MIP_FILTER 3 (reserved)");
        t->levels = 1;
        int mips = mip_mode(); /* 0 level 0 only, 2 no anisotropy */
        if (mips != 1)
            aniso = 0;
        if (mip && levels && mips) {
            if (f0t >> 31 || levels + 1 > full)
                d->approx |= OPTICS_APPROX_MIP; /* TXPITCH, chain */
            if (!(f0t >> 31))
                t->levels = (uint8_t)(levels + 1 < full ? levels + 1 : full);
        }
        unsigned first = t->levels > 1 ? (flt >> 17 & 15) : 0;
        if (first >= t->levels)
            first = t->levels - 1u;
        if (aniso > 4) {
            aniso = 4;
            d->approx |= OPTICS_APPROX_ANISO;
        }
        {
            int b = (int)(R(TX_FILTER1_0 + 4 * u) >> 3 & 1023);
            if (b & 512)
                b -= 1024;
            d->lod_bias[u] = (float)b / 32.0f;
        } /* TX_FILTER1 LOD_BIAS, 1/32 level */
        if ((d->chroma[u] = (uint8_t)(R(TX_FILTER1_0 + 4 * u) & 3))) {
            uint32_t k = R(0x4580 + 4 * u);
            float x[4]; /* TX_CHROMA_KEY */
            if (d->chroma[u] == 3)
                return refuse(reason, "chroma key mode 3");
            for (int c = 0; c < 4; c++)
                x[c] = (float)(k >> (8 * c) & 255) / 255.0f;
            for (int c = 0; c < 4; c++)
                d->chroma_key[u][c] = t->select[c] < 4 ? x[t->select[c]] : t->select[c] == 5 ? 1.0f : 0.0f;
        }
        if ((flt & 7) >= 4 || (flt >> 3 & 7) >= 4) {
            /* CLAMP_TO_BORDER (6) and CLAMP (4) per axis, emulated over a zero border (draw.h); the border colour's bytes
             * are X..W in the texel's component order (Tiger's driver writes 0x9966cc33 for RGBA 0.2, 0.8, 0.4, 0.6 in
             * W8Z8Y8X8), read through the unit's selects. Approximation: other formats' border packing read the same way,
             * MIRROR_ONCE_TO_BORDER as mirror-once to edge. */
            unsigned ms = flt & 7, mt = flt >> 3 & 7;
            uint32_t bc = R(0x45c0 + 4 * u);
            float x[4];
            for (int c = 0; c < 4; c++)
                x[c] = (float)(bc >> (8 * c) & 255) / 255.0f;
            for (int c = 0; c < 4; c++)
                d->border[u][c] = t->select[c] < 4 ? x[t->select[c]] : t->select[c] == 5 ? 1.0f : 0.0f;
            unsigned lin = (flt >> 9 & 3) >= 2 || (flt >> 11 & 3) >= 2;
            d->border_mode[u] = (uint8_t)((ms == 6          ? 1
                                           : ms == 4 && lin ? 2
                                                            : 0) |
                                          (mt == 6          ? 1
                                           : mt == 4 && lin ? 2
                                                            : 0)
                                                  << 2 |
                                          lin << 4);
            if (ms == 7 || mt == 7)
                d->approx |= OPTICS_APPROX_BORDER;
            static int dump = -1;
            static unsigned shown;
            static uint64_t seen[32];
            if (dump < 0) {
                const char *v = getenv("OPTICS_BORDER_DUMP");
                dump = v && atoi(v) != 0;
            }
            if (dump && shown < 32) { /* development: border modes and colours in use */
                uint64_t h = (uint64_t)(flt & 0xffff) << 40 ^ (uint64_t)R(0x45c0 + 4 * u) << 8 ^ t->format;
                unsigned j = 0;
                while (j < shown && seen[j] != h)
                    j++;
                if (j == shown) {
                    seen[shown++] = h;
                    fprintf(stderr,
                            "optics-border: unit %u filter0 %08x (S %u T %u) border %08x format %#x %ux%u levels %u\n",
                            u, flt, flt & 7, flt >> 3 & 7, R(0x45c0 + 4 * u), t->format, t->width, t->height,
                            t->levels);
                }
            }
        }
        if (t->depth && (d->border_mode[u] || (flt >> 6 & 7) >= 4)) {
            d->border_mode[u] = 0;
            d->approx |= OPTICS_APPROX_BORDER;
        } /* 3D: the sampler's own clamp */
        if (off & 0x1c)
            d->approx |= OPTICS_APPROX_TILED; /* TXO_MACRO_TILE 2, TXO_MICRO_TILE 4:3 */
        /* GL_CLAMP with linear filtering samples the zero border too, for the border emulation (draw.h border_mode) */
        unsigned as = address[flt & 7], at = address[flt >> 3 & 7];
        if ((d->border_mode[u] & 3) == 2)
            as = 4;
        if ((d->border_mode[u] >> 2 & 3) == 2)
            at = 4;
        t->sampler = as | at << 3 | ((flt >> 9 & 3) >= 2) << 6 | ((flt >> 11 & 3) >= 2) << 7 |
                     (t->levels > 1 ? mip : 0) << 8 | aniso << 10 | first << 13 |
                     (t->depth ? address[flt >> 6 & 7] : 0) << 17; /* CLAMP_R 8:6 */
        d->texture_mask |= 1u << u;
    }
    {
        static int log = -1;
        static unsigned shown;
        static uint64_t seen[64];
        static unsigned long n[64];
        if (log < 0) {
            const char *v = getenv("OPTICS_BLEND_LOG");
            log = v && atoi(v) != 0;
        }
        if (log) { /* development: RB3D_BLENDCNTL, FG_ALPHA_FUNC and texture 0 in use, when first seen and at 1000 and 100000 draws */
            const OpticsTexture *t = &d->texture[0];
            uint32_t a = R(0x4bd4) & 0x1fff, f = d->texture_mask & 1 ? t->format | (uint32_t)t->select[3] << 8 : 0xffff;
            uint64_t h = (uint64_t)blend << 32 ^ (uint64_t)a << 16 ^ f;
            unsigned j = 0;
            while (j < shown && seen[j] != h)
                j++;
            if (j == shown && shown < 64) {
                seen[shown++] = h;
                n[j] = 0;
            }
            if (j < shown && (++n[j] == 1 || n[j] == 1000 || n[j] == 100000))
                fprintf(stderr,
                        "optics-blend: %lu draws: blendcntl %08x alpha %03x tex0 %#x sel %u%u%u%u mask %x colour %x\n",
                        n[j], blend, a, f & 0xff, t->select[0], t->select[1], t->select[2], t->select[3],
                        d->texture_mask, d->color_mask);
        }
    }
    return 1;
}
/* Polygons in line mode (draw.h polyline), after the build: each polygon's facing from its window positions (the CPU
 * vertex stage; SU_CULL_MODE front_cw: clockwise in the R300's y-down window, as the executor's Metal winding) and
 * culling, then the faces aos->faces selects in their mode: line mode draws the polygon's edges as lines, those whose
 * first vertex has its edge flag (aos->edge) for separate triangles, quads and polygons (OpenGL's rule: strips and fans
 * draw every edge), never the edges inside a quad or polygon; fill mode keeps the polygon's triangles. Approximation:
 * a flat-shaded edge takes its first vertex's colour, not the polygon's provoking vertex's; no line stipple. */
static int polyline(OpticsDraw *d, const uint32_t *reg, const OpticsAos *aos, const uint32_t *order,
                    uint32_t lowest, const char **reason) {
    uint32_t prim = d->poly_prim, count = d->poly_count, np, p, j, k, v[4], nout = 0, tri = d->indices / 3;
    unsigned faces = aos && aos->faces ? aos->faces : 3, mode = faces == 1   ? d->poly_front
                                                                : faces == 2 ? d->poly_back
                                                                             : 1;
    int flags = aos && aos->edge && (prim == 4 || prim == 13 || prim == 15);
    np = prim == 4    ? count / 3
         : prim == 13 ? count / 4
         : prim == 15 ? count >= 3
         : prim == 14 ? (count >= 4 ? (count - 2) / 2 : 0)
         : count >= 3 ? count - 2
                      : 0;
    OpticsVertexOut *vo = malloc((d->vertices ? d->vertices : 1) * sizeof *vo);
    uint8_t *keep = calloc(np ? np : 1, 1);
    uint32_t *out = malloc(((size_t)(mode == 1 ? 2 * (prim == 15 ? count : 4 * np) : 3 * tri) + 1) * sizeof *out);
    if (!vo || !keep || !out) {
        free(vo);
        free(keep);
        free(out);
        return refuse(reason, "out of memory");
    }
    if (!optics_draw_vertices(d, vo, reason)) {
        free(vo);
        free(keep);
        free(out);
        return 0;
    }
    for (p = 0; p < np; p++) {
        uint32_t n = prim == 15 ? count : prim == 13 || prim == 14 ? 4 : 3;
        float area = 0;
        for (j = 0; j < n && j < 4; j++)
            v[j] = prim == 4    ? 3 * p + j
                   : prim == 13 ? 4 * p + j
                   : prim == 15 ? j
                   : prim == 5  ? (j ? p + j : 0)
                   : prim == 6  ? (p & 1 && j < 2 ? p + 1 - j : p + j)
                                : 2 * p + (j == 2   ? 3
                                           : j == 3 ? 2
                                                    : j);
        for (j = 0; j < n; j++) {
            uint32_t a = prim == 15 ? j : v[j], b = prim == 15 ? (j + 1) % n : v[(j + 1) % n];
            if (order) { a = order[a]; b = order[b]; }
            area += vo[a].window[0] * vo[b].window[1] - vo[b].window[0] * vo[a].window[1];
        }
        int front = d->front_cw ? area > 0 : area < 0;
        if ((front ? d->cull & 1 : d->cull & 2) || !(faces & (front ? 1u : 2u)) ||
            (front ? d->poly_front : d->poly_back) != mode)
            continue;
        keep[p] = 1;
        if (mode == 1)
            for (j = 0; j < n; j++) {
                uint32_t a = prim == 15 ? j : v[j], b = prim == 15 ? (j + 1) % n : v[(j + 1) % n];
                if (order) { a = order[a]; b = order[b]; }
                if (!flags || aos->edge[lowest + a]) {
                    out[nout++] = a;
                    out[nout++] = b;
                }
            }
    }
    if (mode != 1)
        for (k = 0; k < tri; k++) {
            p = prim == 4 || prim == 5 || prim == 6 ? k : prim == 15 ? 0 : k / 2;
            if (p < np && keep[p]) {
                memcpy(out + nout, d->index + 3 * k, 3 * sizeof *out);
                nout += 3;
            }
        }
    free(d->index);
    d->index = out;
    d->indices = nout;
    d->cull = 0;
    if (mode == 1) {
        d->lines = 1;
        d->line_width = (float)(R(0x4234) & 0xffff) / 6.0f;
        if (d->flat || d->stuff)
            d->approx |= OPTICS_APPROX_FIXED;
    }
    free(vo);
    free(keep);
    return 1;
}
/* Failed builds never transfer ownership of partial vertex/index allocations. */
int optics_draw_build(OpticsDraw *d, const uint32_t *reg, const struct OpticsR300State *st, uint8_t opcode,
                      const uint32_t *payload, uint32_t words, const OpticsAos *aos, OpticsFetch fetch, void *context,
                      const char **reason) {
    uint32_t *order = NULL, lowest = 0;
    int ok = draw_build(d, reg, st, opcode, payload, words, aos, fetch, context, &order, &lowest, reason);
    if (ok && d->polyline)
        ok = polyline(d, reg, aos, order, lowest, reason);
    free(order);
    if (!ok)
        optics_draw_free(d);
    return ok;
}
/* Frees the arrays a built (or half-built) draw owns. */
void optics_draw_free(OpticsDraw *d) {
    if (d) {
        free(d->vertex);
        free(d->raw_vertex);
        free(d->index);
        free(d->corner);
        d->vertex = NULL;
        d->raw_vertex = NULL;
        d->raw_stride = 0;
        d->raw_general = 0;
        d->index = NULL;
        d->corner = NULL;
    }
}
/* Vertex stage on the CPU with the foundation interpreter: window position (after SE_VTE, plus the sprite corner) and
 * the RS-selected varyings. Fine for compositor/2D-sized vertex counts; the Metal executor runs PVS+VTE+RS in its
 * vertex function instead when the draw allows it. */
void optics_draw_input(const OpticsDraw *d, uint32_t v, float out[OPTICS_DRAW_INPUTS][4]) {
    if (!d->raw_vertex) {
        memcpy(out, d->vertex[v], sizeof(float) * 4 * OPTICS_DRAW_INPUTS);
        return;
    }
    for (unsigned j = 0; j < OPTICS_DRAW_INPUTS; j++) {
        out[j][0] = out[j][1] = out[j][2] = 0;
        out[j][3] = 1;
    }
    const uint8_t *row = d->raw_vertex + (size_t)v * d->raw_stride;
    for (unsigned j = 0; j < d->inputs; j++) {
        OpticsRawAttribute a = d->raw_attribute[j];
        const uint8_t *p = row + a.offset;
        if (a.format == OPTICS_RAW_DEFAULT)
            continue;
        if (a.format >= OPTICS_RAW_INT) {
            uint32_t words[4] = {};
            unsigned width = optics_raw_width(a.format, a.components), format = a.format - OPTICS_RAW_INT;
            int no_zero = a.format >= OPTICS_RAW_NORM2;
            int floating = a.format >= OPTICS_RAW_FLOAT && a.format < OPTICS_RAW_DEFAULT;
            unsigned mode = no_zero    ? (a.format - OPTICS_RAW_NORM2) >> 2
                            : floating ? (a.format - OPTICS_RAW_FLOAT) >> 2
                                       : format >> 5;
            for (unsigned k = 0; k < width / 4; k++) {
                const uint8_t *q = p + k * 4;
                words[k] = vap_swap((uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24,
                                    mode);
            }
            unsigned type = no_zero    ? (((a.format - OPTICS_RAW_NORM2) & 3) + 4) | 0xc000
                            : floating ? (a.format - OPTICS_RAW_FLOAT) & 3
                                       : ((format & 3) + 4) | ((format >> 2 & 1) << 14) | ((format >> 3 & 1) << 15);
            float raw[4];
            decode_stream(type, no_zero ? 2 : format >> 4 & 1, words, raw);
            uint16_t select = d->raw_select[j];
            for (unsigned c = 0; c < 4; c++)
                if (select >> (12 + c) & 1) {
                    unsigned k = select >> (3 * c) & 7;
                    out[j][c] = k < 4 ? raw[k] : k == 5 ? 1.0f : 0.0f;
                }
        } else
            for (unsigned c = 0; c < a.components; c++) {
                if (a.format == 2)
                    out[j][c] = p[c] / 255.0f;
                else {
                    const uint8_t *q = p + c * 4;
                    uint32_t x = (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
                    out[j][c] = f32(vap_swap(x, a.format == 1 ? 2 : 0));
                }
            }
    }
}
/* Runs the vertex program on the CPU for a draw that needs it (points, lines, read-back cases), producing the
 * transformed vertices. */
int optics_draw_vertices(const OpticsDraw *d, OpticsVertexOut *out, const char **reason) {
    PtR2ShaderIO *io = malloc(sizeof *io);
    PtR2ShaderError e;
    if (!io)
        return refuse(reason, "out of memory");
    memset(io, 0, sizeof *io);
    if (d->pvs_constants > 256) {
        free(io);
        return refuse(reason, "PVS constant prefix outside the supported range");
    }
    memcpy(io->constant, d->pvs_constant, (size_t)d->pvs_constants * 16); /* (pvs, vi) checked by the build */
    for (uint32_t v = 0; v < d->vertices; v++) {
        optics_draw_input(d, v, io->input);
        if (pt_r2_shader_execute(d->pvs, &d->vi, io, NULL, NULL, &e) != PT_R2_SHADER_OK) {
            free(io);
            return refuse(reason, "PVS interpreter failed");
        }
        float *p = io->output[d->position_output], w = p[3], x = p[0], y = p[1], z = p[2];
        if (!(d->vte & 0x100)) {
            x /= w;
            y /= w;
        }
        if (!(d->vte & 0x200))
            z /= w;
        if (d->vte & 1)
            x *= d->viewport[0];
        if (d->vte & 2)
            x += d->viewport[1];
        if (d->vte & 4)
            y *= d->viewport[2];
        if (d->vte & 8)
            y += d->viewport[3];
        if (d->vte & 16)
            z *= d->viewport[4];
        if (d->vte & 32)
            z += d->viewport[5];
        if (d->sprite) {
            int c = d->corner[v];
            float sx = d->point_size[0], sy = d->point_size[1];
            if (d->point_size_output) {
                sx = sy = io->output[d->point_size_output][0];
                if (!(sx >= d->point_min))
                    sx = sy = d->point_min;
                if (sx > d->point_max)
                    sx = sy = d->point_max;
            } /* per-vertex size, clamped as GA_POINT_MINMAX */
            x += (c & 1 ? 0.5f : -0.5f) * sx;
            y += (c & 2 ? 0.5f : -0.5f) * sy;
            w = 1;
        }
        out[v].window[0] = x;
        out[v].window[1] = y;
        out[v].window[2] = z;
        /* Window coordinates (VTX_XY_FMT) still interpolate with perspective: by W0, which VTX_W0_FMT (10) says is W,
         * otherwise 1/W (R3xx register spec, VAP_VTE_CNTL). ATI's RAVE on Mac OS 9 sends VTE 0x33f; with w 1 here
         * Carmageddon 2's textures swam as the camera turned (owner 9.12), affine. */
        out[v].window[3] = d->sprite ? 1.0f : !(d->vte & 0x100) || d->vte & 0x400 ? w : w > 0 ? 1.0f / w : 1.0f;
        for (unsigned k = 0; k < d->varyings; k++)
            for (unsigned q = 0; q < 4; q++) {
                unsigned sel = d->component[k][q];
                if (d->stuffed[k] && d->sprite) { /* S0,T0 belong to the lower-left corner, S1,T1 to the upper-right */
                    int c = d->corner[v];
                    float st[2] = {c & 1 ? d->sprite_st[2] : d->sprite_st[0],
                                   c & 2 ? d->sprite_st[1] : d->sprite_st[3]};
                    out[v].varying[k][q] = sel < 2 ? st[sel] : sel == 5 ? 1.0f : 0.0f;
                } else if (d->stuffed[k])
                    out[v].varying[k][q] = sel == 5 ? 1.0f : 0.0f; /* lines: the executor fills s (draw.h) */
                else
                    out[v].varying[k][q] = sel < 4 ? io->output[d->pvs_output[k]][sel] : sel == 5 ? 1.0f : 0.0f;
            }
    }
    free(io);
    return 1;
}
