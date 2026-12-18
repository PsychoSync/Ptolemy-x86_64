/* SPDX-License-Identifier: GPL-2.0-or-later */
/* R100/RV200 state as the R200's (r100.h). Register facts: Linux radeon_reg.h (RADEON_PP_*, RADEON_SE_*, the
 * RADEON_VS_* and RADEON_SS_* indices, RADEON_SE_VTX_FMT_*) and Mesa's r200_reg.h (the R200 side, as r200.c). The
 * combiner's arithmetic is read off what Mesa's R100 driver programs for GL's texture environments
 * (radeon_texstate.c: REPLACE is A = B = 0 with ADD, MODULATE C = 0, ADD B = the complement of zero, INTERPOLATE
 * BLEND with the factor in C): ADD A x B + C, SUBTRACT A x B - C, ADDSIGNED A x B + C - 1/2, BLEND A + (B - A) x C,
 * DOT3 with the 4X scale that driver adds. The order of a vertex's dwords: that driver's vertex emitters
 * (radeon_maos_vbtmp.h: position, w, normal, colour, specular, then each set's s t and q) and the Mac OS X 10.1
 * driver's packets (3D_RNDR_GEN_PRIM with VC_FORMAT 0x800043a6: x y, z, three colour floats, alpha, fog, s0 t0 q0,
 * s1 t1 q1). Nothing here has run against a guest yet. */
#include "r100.h"
#include "r200.h"
#include <stdlib.h>
#include <string.h>

enum {
    WORDS = 0x10000 / 4,
    F_W0 = 1u << 0,
    F_FPCOLOR = 1u << 1,
    F_FPALPHA = 1u << 2,
    F_PKCOLOR = 1u << 3,
    F_FPSPEC = 1u << 4,
    F_FPFOG = 1u << 5,
    F_PKSPEC = 1u << 6,
    F_ST0 = 1u << 7,
    F_ST1 = 1u << 8,
    F_Q1 = 1u << 9,
    F_ST2 = 1u << 10,
    F_Q2 = 1u << 11,
    F_Q0 = 1u << 14,
    F_N0 = 1u << 18 /* and Z, bit 31 */
};
struct OpticsR100 {
    OpticsR200 *sink;
    uint32_t at, stride, dword; /* SE_TCL_VECTOR_INDX: the vector, its stride; the dword the next data write fills */
    uint32_t sat, sstride; /* SE_TCL_SCALAR_INDX */
    uint32_t material[4][4]; /* emissive, ambient, diffuse, specular: the registers 0x2210-0x224c */
    uint32_t format; /* the last draw's VC_FORMAT; UINT32_MAX: none */
    uint32_t reg[WORDS]; /* the R200 register file of the last draw */
};
OpticsR100 *optics_r100_create(OpticsR200 *sink) {
    OpticsR100 *r = sink ? calloc(1, sizeof *r) : NULL;
    if (r) {
        r->sink = sink;
        optics_r200_r100_fog(sink, 1);
        r->format = UINT32_MAX;
    }
    return r;
}
void optics_r100_destroy(OpticsR100 *r) {
    if (r)
        optics_r200_r100_fog(r->sink, 0);
    free(r);
}
/* A vector's index as the R200's (RADEON_VS_* -> R200_VS_*): the matrices 0-63 at 0x80, the lights' vectors 64-111
 * (ambient, diffuse, specular, position, spot, attenuation, eight each) at 0x28, eye-to-clip 112 at 0xb8, the user
 * clip planes 116 at 0x60, global ambient 122, fog 123 and the eye vector 124 at 0x5c-0x5e; else 0x1ff, unused. */
static uint32_t vector_index(uint32_t v) {
    return v < 64    ? 0x80 + v
           : v < 112 ? 0x28 + v - 64
           : v < 116 ? 0xb8 + v - 112
           : v < 122 ? 0x60 + v - 116
           : v < 125 ? 0x5c + v - 122
                     : 0x1ff;
}
static void scalar(OpticsR100 *r, uint32_t index, uint32_t v) {
    optics_r200_write(r->sink, 0x2208, index | 1u << 16);
    optics_r200_write(r->sink, 0x220c, v);
}
void optics_r100_write(OpticsR100 *r, uint32_t a, uint32_t v) {
    if (a == 0x2200) {
        r->at = v & 0xffff;
        r->stride = v >> 16 & 0xfff;
        r->dword = 0;
    } else if (a == 0x2204) {
        if (!r->dword)
            optics_r200_write(r->sink, 0x2200, vector_index(r->at) | 1u << 16);
        optics_r200_write(r->sink, 0x2204, v);
        if (++r->dword == 4) {
            r->dword = 0;
            r->at += r->stride;
        }
    } else if (a == 0x2208) {
        r->sat = v & 0xffff;
        r->sstride = v >> 16 & 0xfff ? v >> 16 & 0xfff : 1;
    } else if (a == 0x220c) {
        /* RADEON_SS_SHININESS 60 -> both materials' (R200_SS_MAT_0/1_SHININESS); the lights' range cutoffs 32-39 ->
         * 0x28 (unverified: squared there, as the R200's name says). The other scalars are not read. */
        if (r->sat == 60) {
            scalar(r, 0x100, v);
            scalar(r, 0x101, v);
        } else if (r->sat >= 32 && r->sat < 40)
            scalar(r, 0x28 + r->sat - 32, v);
        r->sat += r->sstride;
    } else if (a >= 0x2210 && a < 0x2250) {
        /* SE_TCL_MATERIAL_EMMISSIVE/AMBIENT/DIFFUSE/SPECULAR, four floats each: the R200's material vectors 0xb0-0xb3
         * and, the card having one material, the back face's 0xb4-0xb7 */
        unsigned m = (a - 0x2210) / 16;
        r->material[m][a / 4 & 3] = v;
        for (unsigned side = 0; side < 2; side++) {
            optics_r200_write(r->sink, 0x2200, (0xb0 + 4 * side + m) | 1u << 16);
            for (unsigned c = 0; c < 4; c++)
                optics_r200_write(r->sink, 0x2204, r->material[m][c]);
        }
    } else if (a == 0x2250) { /* SE_TCL_SHININESS */
        scalar(r, 0x100, v);
        scalar(r, 0x101, v);
    }
}
/* Components of the three texture sets as SE_VTX_FMT_1: STn two, with Qn three. */
static uint32_t sets(uint32_t f) {
    return (f & F_ST0 ? 2u + (f >> 14 & 1) : 0) | (f & F_ST1 ? 2u + (f >> 9 & 1) : 0) << 3 |
           (f & F_ST2 ? 2u + (f >> 11 & 1) : 0) << 6;
}
unsigned optics_r100_vertex_dwords(uint32_t f) {
    const uint32_t known = F_W0 | F_FPCOLOR | F_FPALPHA | F_PKCOLOR | F_FPSPEC | F_FPFOG | F_PKSPEC | F_ST0 | F_ST1 |
                           F_Q1 | F_ST2 | F_Q2 | F_Q0 | F_N0 | 1u << 31;
    if ((f & ~known) || ((f & F_PKCOLOR) && (f & (F_FPCOLOR | F_FPALPHA))) || ((f & F_FPALPHA) && !(f & F_FPCOLOR)) ||
        ((f & F_PKSPEC) && (f & F_FPSPEC)) || ((f & F_Q0) && !(f & F_ST0)) || ((f & F_Q1) && !(f & F_ST1)) ||
        ((f & F_Q2) && !(f & F_ST2)))
        return 0;
    uint32_t t = sets(f);
    return 2 + (f >> 31) + (f & F_W0) + (f & F_N0 ? 3 : 0) + (f & F_FPCOLOR ? 3 : 0) + (f & F_FPALPHA ? 1 : 0) +
           (f & F_PKCOLOR ? 1 : 0) + (f & F_FPSPEC ? 3 : 0) + (f & F_FPFOG ? 1 : 0) + (f & F_PKSPEC ? 1 : 0) + (t & 7) +
           (t >> 3 & 7) + (t >> 6 & 7);
}
void optics_r100_vertices(uint32_t f, uint32_t *p, unsigned count) {
    unsigned size = optics_r100_vertex_dwords(f), first = 2 + (f >> 31) + (f & F_W0) + (f & F_N0 ? 3 : 0),
             fog = first + (f & F_FPCOLOR ? 3 : 0) + (f & F_FPALPHA ? 1 : 0) + (f & F_PKCOLOR ? 1 : 0) +
                   (f & F_FPSPEC ? 3 : 0);
    if (!size || !(f & F_FPFOG) || fog == first)
        return;
    for (; count--; p += size) {
        uint32_t v = p[fog];
        memmove(p + first + 1, p + first, (fog - first) * 4);
        p[first] = v;
    }
}
static const uint32_t *refuse(const char **reason, const char *why) {
    if (reason)
        *reason = why;
    return NULL;
}
/* One combiner word - PP_TXCBLEND: arguments A 4:0, B 9:5, C 14:10 (0 zero, 2/3 the stage before's colour/alpha, 4/5
 * diffuse, 6/7 specular, 8/9 TFACTOR, 10 + 2n / 11 + 2n unit n's texel); PP_TXABLEND: A 3:0, B 7:4, C 11:8 (0 zero, 1
 * the stage before, 2 diffuse, 3 specular, 4 TFACTOR, 5 + n unit n) - with COMP_ARG_A/B/C 15-17, BLEND_CTL 20:18,
 * SCALE 22:21 and CLAMP_TX 23, as the R200's TXCBLEND/TXABLEND (arguments 5 bits each, COMP at 16 + 4k, operation
 * 31:28) and the SCALE 10:8 and CLAMP 12 of its second word. cur: what "the stage before" is - 4, the diffuse colour,
 * for the first stage, then 20, register R5, where r200.c is told to leave each stage but the last. SUBTRACT negates C
 * (bit 27), ADDSIGNED biases it (bit 25). DOT3 there is the bare product: arguments A and B get BIAS and SCALE, and
 * the 4X the R100 needs for it comes off the scale (1X: a quarter). */
static int stage(uint32_t v, unsigned cur, int alpha, uint32_t *blend, uint32_t *blend2) {
    static const uint8_t colour[18] = {0, 255, 20, 21, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 255, 255},
                         alphas[9] = {0, 20, 4, 6, 8, 10, 12, 14, 255};
    unsigned op = v >> 18 & 7, scale = v >> 21 & 3, width = alpha ? 4 : 5;
    uint32_t b = 0;
    for (unsigned k = 0; k < 3; k++) {
        unsigned code = v >> (width * k) & ((1u << width) - 1), to = code >= (alpha ? 9u : 18u) ? 255
                                                                     : alpha                    ? alphas[code]
                                                                                                : colour[code];
        if (to == 255)
            return 0;
        if (to >= 20)
            to = cur + (to & 1);
        b |= to << (5 * k) | (v >> (15 + k) & 1) << (16 + 4 * k);
    }
    if (op == 1)
        b ^= 8u << 24;
    else if (op == 2)
        b |= 2u << 24;
    else if (op == 3)
        b |= 3u << 28;
    else if (op == 4) {
        b |= 4u << 28 | 6u << 16 | 6u << 20;
        scale = scale >= 2 ? scale - 2 : 6 - scale; /* the R200's 5 and 6: a half, a quarter */
    } else if (op)
        return 0;
    *blend = b;
    *blend2 = scale << 8 | (v >> 23 & 1) << 12 | (alpha && op == 4 ? 1u << 20 : 0);
    return 1;
}
const uint32_t *optics_r100_image(OpticsR100 *r, const uint32_t *reg, uint32_t f, uint32_t cntl, const char **reason) {
#define G(a) (reg[(a) / 4])
#define W(a, v) (r->reg[(a) / 4] = (v))
    if (!optics_r100_vertex_dwords(f))
        return refuse(reason, "R100 vertex format beyond position, normal, fog, two colours, three texture sets");
    if (r->format != f) { /* the format is no register here: the R200 translator's reuse must see it change */
        r->format = f;
        optics_r200_changed(r->sink);
    }
    /* What is the same on both: the target, depth, stencil, blending, clip, viewport, PP_MISC, the units' filter,
     * size, pitch, border and TFACTOR registers (r200.c reads units 0-2 at these addresses), the arrays of
     * 3D_LOAD_VBPNTR. The TCL block, the R200's texture extensions and its combiner slots are written below. */
    memcpy(r->reg + 0x1c00 / 4, reg + 0x1c00 / 4, 0x600);
    memcpy(r->reg + 0x2600 / 4, reg + 0x2600 / 4, 0x100);
    memcpy(r->reg + 0x3200 / 4, reg + 0x3200 / 4, 0x40);
    memset(r->reg + 0x2200 / 4, 0, 0x100);
    memset(r->reg + 0x2c00 / 4, 0, 0x400);
    /* PP_CNTL: units 0-2 (4-6), their combiner stages (12-14), specular, fog, alpha test (21-23), anti-aliasing
     * (25:24) are the R200's bits; STIPPLE, SCISSOR and PATTERN_ENABLE (0-2) are its RE_CNTL's, which also holds
     * PERSPECTIVE_ENABLE (3; here TXFORMAT 31, a unit). SE_COORD_FMT (0x1c50 here): XY and Z premultiplied by 1/w (0,
     * 1), W0_NORMALIZE (12), W0_IS_NOT_1_OVER_W0 (16), STn_NONPARAMETRIC (8-11: texel coordinates) and SE_CNTL
     * VPORT_XY/Z_XFORM_ENABLE (24, 25) -> SE_VTE_CNTL: scale and offset enables 5:0, XY_FMT 8, Z_FMT 9, W0_FMT 10 (w
     * comes as w, not 1/w), W0_NORMALIZE 11, ST_DENORMALIZED 12 (every set, as r200.c has it). */
    uint32_t pp = G(0x1c38), se = G(0x1c4c), coord = G(0x1c50);
    W(0x1c38, pp & (7u << 4 | 7u << 12 | 7u << 21 | 3u << 24));
    W(0x1c50, (pp & 7) | 8);
    W(0x1c4c, se & ~(3u << 24));
    W(0x20b0, (se >> 24 & 1 ? 0xfu : 0) | (se >> 25 & 1 ? 0x30u : 0) | (coord & 3) << 8 |
                      (coord >> 16 & 1 ? 0x400u : 0) | (coord >> 12 & 1) << 11 | (coord >> 8 & 15 ? 0x1000u : 0));
    /* TCL: VC_CNTL TCL_ENABLE (9) unless SE_CNTL_STATUS TCL_BYPASS (8) -> SE_VAP_CNTL TCL_ENABLE; FORCE_W_TO_ONE is
     * SE_TCL_UCP_VERT_BLEND_CTL 31 here. The packet's VC_CNTL has SE_VF_CNTL's fields. */
    uint32_t ucp = G(0x2264), lm = G(0x226c), ms0 = G(0x225c), ms1 = G(0x2260), tp = G(0x2268), osel = G(0x2258),
             ofmt = G(0x2254);
    unsigned tcl = (cntl >> 9 & 1) && !(G(0x2140) >> 8 & 1);
    W(0x2080, tcl | (ucp >> 31) << 16);
    W(0x2084, cntl);
    /* VC_FORMAT -> SE_VTX_FMT_0 (Z0 0, W0 1, N0 6, DISCRETE_FOG 8, colour 0 12:11 and colour 1 14:13: 1 packed, 2
     * three floats, 3 four) and SE_VTX_FMT_1; the TCL's output sets (SE_TCL_OUTPUT_VTX_FMT, the same bits) ->
     * SE_TCL_OUTPUT_VTX_FMT_1. */
    W(0x2088, (f >> 31) | (f & F_W0) << 1 | (f & F_N0 ? 1u << 6 : 0) | (f & F_FPFOG ? 1u << 8 : 0) |
                      (f & F_PKCOLOR   ? 1u
                       : f & F_FPALPHA ? 3u
                       : f & F_FPCOLOR ? 2u
                                       : 0)
                              << 11 |
                      (f & F_PKSPEC   ? 1u
                       : f & F_FPSPEC ? 2u
                                      : 0)
                              << 13);
    W(0x208c, sets(f));
    W(0x2090, 0);
    W(0x2094, sets(ofmt));
    /* SE_TCL_MATRIX_SELECT_0: MODELVIEW_0 3:0, IT_MODELVIEW_0 19:16; _1: MODELPROJECT_0 3:0, TEXMAT_n 19:16 + 4n -
     * matrix m is vectors 4m here, 0x80 + 4m there (optics_r100_write). SE_TCL_LIGHT_MODEL_CTL: bits 9:0 are
     * LIGHT_MODEL_CTL_0's, the emissive, ambient, diffuse and specular sources two bits each from 16 (0, 1 the material
     * premultiplied or not, 2, 3 the vertex's colours) the nibbles of CTL_1, the same codes, for both faces;
     * LIGHT_TWOSIDE is SE_TCL_UCP_VERT_BLEND_CTL 11 here, CTL_0 10 there. The per-light words and the rest of
     * UCP_VERT_BLEND_CTL (clip planes 7:2, fog 9:8, culling 30:28) are the same. */
    W(0x2230, ms0 & 15);
    W(0x2234, ms0 >> 16 & 15);
    W(0x2238, ms1 & 15);
    W(0x2268, (lm & 0x3ff) | (ucp >> 11 & 1) << 10);
    uint32_t sources = (lm >> 16 & 3) | (lm >> 18 & 3) << 4 | (lm >> 20 & 3) << 8 | (lm >> 22 & 3) << 12;
    W(0x226c, sources | sources << 16);
    for (uint32_t a = 0x2270; a <= 0x227c; a += 4)
        W(a, G(a));
    W(0x22c0, ucp & 0x700007ffu);
    /* Output set t (SE_TCL_OUTPUT_VTX_SEL nibble 16 + 4t): 0-3 the vertex's set, 8 + k what unit k generates - its
     * input (SE_TCL_TEXTURE_PROC_CTL nibble 16 + 4k: 0-3 a vertex set, 4 the object position, 5 the eye position, 6 the
     * eye normal, 7 the reflection, 8 the normalized eye position - the R200's 8, 9, 10, 11 and, unverified, 13)
     * through its matrix when TEXGEN_TEXMAT_k (k) or TEXMAT_k (4 + k) -> SE_TCL_TEX_PROC_CTL_1 nibble t, CTL_0 bits t
     * and 8 + t, MATRIX_SEL_3 byte t. */
    static const uint8_t input[16] = {0, 1, 2, 3, 8, 9, 10, 11, 13};
    uint32_t p0 = 0, p1 = 0, m3 = 0;
    for (unsigned t = 0; t < 3; t++) {
        unsigned o = osel >> (16 + 4 * t) & 15, k = o & 3;
        if (o & 8) {
            p1 |= (uint32_t)input[tp >> (16 + 4 * k) & 15] << (4 * t);
            p0 |= (tp >> k & 1) << t | (tp >> (4 + k) & 1) << (8 + t);
            m3 |= (ms1 >> (16 + 4 * k) & 15) << (8 * t);
        } else
            p1 |= (uint32_t)k << (4 * t);
    }
    W(0x22b0, p0);
    W(0x22b4, p1);
    W(0x223c, m3);
    /* Units: TXFORMAT's ST_ROUTE is two bits here (25:24); 27:26 are the texels' byte order (the R200's bit 26 is
     * the route's third bit, 27 switches the lookup off), which goes to TXOFFSET 1:0 - the same codes - when that is
     * 0 (unverified); 31 is PERSPECTIVE_ENABLE, 5 APPLE_YUV_MODE. TXFORMAT_X TEXCOORD (18:16): 1 a cube map, 3
     * projective - the unit's set comes with a q (Q0 14, Q1 9, Q2 11 of the format, or of the TCL's output). The LOD
     * bias (TXFILTER 15:8 here) is not carried over. */
    for (unsigned n = 0; n < 3; n++) {
        uint32_t fa = 0x1c58 + 0x18 * n, tf = G(fa), to = G(fa + 4), q = tcl ? ofmt : f;
        unsigned set = tf >> 24 & 3, proj = set == 0 ? q >> 14 & 1 : set == 1 ? q >> 9 & 1 : q >> 11 & 1;
        W(fa, tf & ~(1u << 5 | 3u << 26 | 1u << 31));
        if (!(to & 3))
            W(fa + 4, to | (tf >> 26 & 3));
        W(0x2c08 + 0x20 * n, (tf >> 30 & 1 ? 1u : proj ? 3u : 0) << 16);
    }
    /* Combiner stages 0-2 (PP_CNTL 12-14) into the R200's slots 0-2 (0x2f00 + 16n): TFACTOR n, each stage's result
     * in R5 (OUTPUT_REG 6) for the next and the last one's in R0, which r200.c takes as the pixel's colour. T0-T3 =
     * Tcur (TXCBLEND 27:24) is not rewritten. */
    unsigned stages = pp >> 12 & 7;
    for (unsigned n = 0; n < 3; n++)
        if (stages >> n & 1) {
            uint32_t c = G(0x1c60 + 0x18 * n), a = G(0x1c64 + 0x18 * n), b[2], b2[2];
            unsigned cur = stages & ((1u << n) - 1) ? 20 : 4, out = stages >> (n + 1) ? 6 : 1;
            if (c >> 24 & 15)
                return refuse(reason, "R100 combiner stage that copies its result into a texture register");
            if (!stage(c, cur, 0, &b[0], &b2[0]) || !stage(a, cur, 1, &b[1], &b2[1]))
                return refuse(reason, "R100 combiner argument or operation not translated");
            for (unsigned h = 0; h < 2; h++) {
                W(0x2f00 + 16 * n + 8 * h, b[h]);
                W(0x2f04 + 16 * n + 8 * h, n | b2[h] | out << 16);
            }
        }
    return r->reg;
#undef G
#undef W
}
