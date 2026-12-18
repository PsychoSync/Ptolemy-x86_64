/* SPDX-License-Identifier: GPL-2.0-or-later */
/* R200/RV250 state -> R300 image (r200.h). Register facts: Linux radeon_reg.h (R100/R200 PP, RB3D, RE, SE_CNTL fields)
 * and Mesa's r200_reg.h (SE_VTX_FMT, TCL vector state, matrix selects, TXCBLEND/TXABLEND), checked against what the
 * Tiger 10.4.11 driver writes (claude-xfer/u353/reg-R69.log.gz): matrices are rows (an orthographic projection
 * (2/1024, 0, 0, -1), (0, -2/768, 0, 1) at vector 0xa0 = 0x80 + 4 x MATRIX_SEL_2's MODELPROJECT_0), texture unit 0
 * is programmed through the R100 addresses 0x1c54/0x1c58/0x1c5c/0x1d04/0x1d08. The R300 side is what draw.c decodes:
 * the program words follow foundation/shader_decode.c, the RS words draw.c's RS reading. */
#include "r200.h"
#include "r300_state.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    WORDS = 0x10000 / 4,
    VECTORS = 0x200
};
struct OpticsR200 {
    int r100_fog;
    float vector[VECTORS][4]; /* TCL vector state */
    uint32_t sat, sstride, scalar[2]; /* the scalar index and its stride, scalars 0x100-0x101 (materials' shininess) */
    uint32_t range[8]; /* scalars 0x28+: a light's range cutoff, squared */
    uint32_t at, stride, dword; /* the upload position */
    uint32_t stipple[32], stipple_at; /* RE_STIPPLE_DATA rows and RE_STIPPLE_ADDR */
    uint32_t reg[WORDS]; /* the R300 image of the last translated draw */
    OpticsR300State *st;
    uint64_t gen, done_gen; /* optics_r200_changed calls; gen at the last translated draw, UINT64_MAX: none */
    uint32_t done_key, reuse; /* that draw's opcode and VF_CNTL 15:0; reuse is on */
};
OpticsR200 *optics_r200_create(void) {
    OpticsR200 *r = calloc(1, sizeof *r);
    if (r)
        r->done_gen = UINT64_MAX;
    if (r && !(r->st = optics_r300_state_create(1))) {
        free(r);
        r = NULL;
    }
    return r;
}
void optics_r200_r100_fog(OpticsR200 *r, int enabled) {
    r->r100_fog = enabled;
    r->gen++;
}
void optics_r200_destroy(OpticsR200 *r) {
    if (r)
        optics_r300_state_destroy(r->st);
    free(r);
}
/* SE_TCL_VECTOR_INDX: the vector 15:0 and OCTWORD_STRIDE 27:16; each SE_TCL_VECTOR_DATA write fills the next dword,
 * four make a vector, then the index moves on by the stride (the driver uploads matrices with stride 1). */
void optics_r200_changed(OpticsR200 *r) {
    r->gen++;
    r->reuse = 1;
}
void optics_r200_write(OpticsR200 *r, uint32_t a, uint32_t v) {
    if (a == 0x1ccc || a == 0x2204 || a == 0x220c) /* data ports: the same value can land in another row or vector */
        r->gen++;
    if (a == 0x1cc8) /* RE_STIPPLE_ADDR: the row the next RE_STIPPLE_DATA fills; each fills the next (u423) */
        r->stipple_at = v & 31;
    else if (a == 0x1ccc)
        r->stipple[r->stipple_at++ & 31] = v;
    else if (a == 0x2200) {
        r->at = v & 0xffff;
        r->stride = v >> 16 & 0xfff;
        r->dword = 0;
    } else if (a == 0x2208) {
        r->sat = v & 0xffff;
        r->sstride = v >> 16 & 0xfff ? v >> 16 & 0xfff : 1; /* lights' scalars go up with stride 8 (u758zzj7 B3) */
    } else if (a == 0x220c) { /* SE_TCL_SCALAR_INDX/DATA: scalar 0x100, material 0's shininess (u432: 70); 0x101 */
        if (r->sat == 0x100 || r->sat == 0x101)
            r->scalar[r->sat - 0x100] = v;
        else if (r->sat >= 0x28 && r->sat < 0x30)
            r->range[r->sat - 0x28] = v;
        r->sat += r->sstride;
    } else if (a == 0x2204) {
        if (r->at < VECTORS)
            memcpy(&r->vector[r->at][r->dword], &v, 4);
        if (++r->dword == 4) {
            r->dword = 0;
            r->at += r->stride;
        }
    }
}
const uint32_t *optics_r200_stipple(const OpticsR200 *r) { return r->stipple; }
static int refuse(const char **reason, const char *why) {
    if (reason)
        *reason = why;
    return 0;
}
static void w(OpticsR200 *r, uint32_t a, uint32_t v) { r->reg[a / 4] = v; }
static void put(OpticsR200 *r, uint32_t a, uint32_t v) { (void)optics_r300_write(r->st, a, v); }
static uint32_t bits(float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}
static float flt(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}
/* A PVS source: register type (1 input, 2 constant), index, swizzle (0-3 xyzw, 4 zero, 5 one). */
static uint32_t src(unsigned type, unsigned index, unsigned x, unsigned y, unsigned z, unsigned ww) {
    return type | index << 5 | x << 13 | y << 16 | z << 19 | ww << 22;
}
/* The inverse of a 4x4 matrix (Gauss-Jordan with partial pivoting); 0 when it has none. */
static int invert(const float in[4][4], double out[4][4]) {
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++)
            a[i][j] = j < 4 ? in[i][j] : j - 4 == i;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int i = c + 1; i < 4; i++)
            if (fabs(a[i][c]) > fabs(a[p][c]))
                p = i;
        if (fabs(a[p][c]) < 1e-30)
            return 0;
        for (int j = 0; j < 8; j++) {
            double t = a[c][j];
            a[c][j] = a[p][j];
            a[p][j] = t;
        }
        for (int i = 0; i < 4; i++)
            if (i != c) {
                double f = a[i][c] / a[c][c];
                for (int j = 0; j < 8; j++)
                    a[i][j] -= f * a[c][j];
            }
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[i][j] = a[i][4 + j] / a[i][i];
    return 1;
}
/* Phase 2: the pixel program for texture units 0-5 (PP_CNTL TEX_n_ENABLE 4 + n) and combiner stages 0-5
 * (TEX_BLEND_n_ENABLE 12 + n) as one US node. Temporaries: T0 the diffuse colour, T2 + s texture coordinate set s, T8 + n
 * the sample of unit n - the combiner's register Rn, which a stage may overwrite - and T14-T16 a stage's modified
 * arguments A, B, C. Stage n: PP_TXCBLEND / TXCBLEND2 / TXABLEND / TXABLEND2 at 0x2f00 + 16n. TXCBLEND: arguments A
 * 4:0, B 9:5, C 14:10; per argument COMP (1 - x), BIAS (x - 1/2), SCALE (2x), NEG at 16 + 4k .. 19 + 4k; OP 31:28 (0
 * MADD A * B + C, 3 LERP A + (B - A) * C, 4 DOT3). Argument codes (u432, u430): 0 zero, 4/5 diffuse, 8/9 TFACTOR, 10 + 2n / 11 + 2n Rn; in TXC
 * the odd code is the alpha replicated, in TXA the blue. TXCBLEND2: TFACTOR select 2:0, SCALE 10:8 (the R300's output
 * modifier codes), CLAMP 13:12 (1 to 0..1), OUTPUT_REG 18:16 (1 + n = Rn); TXABLEND2 20: alpha = the DOT3 result.
 * The pixel's colour is R0 after the last stage (u432: every stage of the demos writes R0); without stages, diffuse. */
enum { T_SET = 2, T_REG = 8, T_MOD = 14, T_P2 = 17 }; /* T_P2 + n: unit n's second-pass result before it goes to Rn */
/* ATI_fragment_shader's two passes (PP_CNTL MULTI_PASS 19): the first pass's units (PP_CNTL_X 5:0) and, per unit,
 * its route and lookup-off bit (TXMULTI_CTL 6:4, 0); the second pass's units with lookups off (TXFORMAT 27) and those
 * whose coordinates are the first pass's R register (coord2: n + 1, TXMULTI_CTL PASS2_COORDS_REG 26:24 = 2 + n). One
 * pass: pass2 holds the units of PP_CNTL with lookups off (PassTexCoord), the rest is 0. */
typedef struct {
    unsigned multi, units1, pass1, pass2, route1[6], coord2[6];
} Passes;
/* A texture unit's registers: units 0-2 at the R100 addresses the driver writes for them (PP_TXFILTER 0x1c54 + 0x18n,
 * TXFORMAT +4, TXOFFSET +8, TFACTOR +0x14; TEX_SIZE/PITCH 0x1d04/0x1d08 + 8n; BORDER_COLOR 0x1d40 + 4n), 3-5 at the
 * R200's (PP_TXFILTER_n 0x2c00 + 0x20n, TXFORMAT +4, TXSIZE +0xc, TXPITCH +0x10, BORDER_COLOR +0x14; TXOFFSET 0x2d00 +
 * 0x18n; TFACTOR 0x2ee0 + 4n). Doom 3 on the 9000 enables units 3-5 (PP_CNTL 0x000ffbd0, TXFORMAT 3-5 at 0x2c64, 0x2c84,
 * 0x2ca4; u758zzj7 B2): the R100 stride took unit 5's format from RE_LINE_PATTERN (0x1cd0 = 0xffffffff, route 7) and
 * refused 919 070 draws in u758zzj8z. */
enum { TX_FILTER, TX_FORMAT, TX_OFFSET, TX_SIZE, TX_PITCH, TX_BORDER, TX_TFACTOR };
static uint32_t tx(const uint32_t *reg, unsigned n, unsigned what) {
    static const uint16_t r100[] = {0x1c54, 0x1c58, 0x1c5c, 0x1d04, 0x1d08, 0x1d40, 0x1c68},
                          r100n[] = {0x18, 0x18, 0x18, 8, 8, 4, 0x18}, r200[] = {0x2c00, 0x2c04, 0x2d00, 0x2c0c, 0x2c10, 0x2c14, 0x2ee0},
                          r200n[] = {0x20, 0x20, 0x18, 0x20, 0x20, 0x20, 4};
    return reg[(n < 3 ? r100[what] + r100n[what] * n : r200[what] + r200n[what] * n) / 4];
}
typedef struct {
    uint32_t ra, aa, ri, ai;
} UsAlu;
/* An argument code as an operand: *addr a temporary, *sel the selector class (0 the colour or alpha itself, 1 the
 * other: TXC alpha replicated, TXA blue); 0 for zero, 1 for one (TFACTOR white), -1 not translated. */
static int operand(OpticsR200 *r, unsigned code, unsigned units, unsigned index, uint32_t tfactor,
                   int alpha, unsigned *addr, unsigned *sel) {
    if (code == 0)
        return 0;
    if (code == 8 || code == 9) { /* TFACTOR is ARGB8. Keep inline zero/one for common monochrome draws. */
        uint32_t v = alpha ? (code == 8 ? tfactor >> 24 : tfactor & 0xff)
                           : (code == 8 ? tfactor & 0xffffff : (tfactor >> 24) * 0x010101u);
        if (!v || v == (alpha ? 0xffu : 0xffffffu))
            return v != 0;
        if (index >= 6)
            return -1;
        /* US has separate RGB/alpha address banks. The odd selector reads AAA for RGB and B for alpha. */
        static const unsigned shifts[2][4] = {{16, 8, 0, 24}, {24, 24, 24, 0}};
        unsigned slot = 2 * index + (code & 1);
        for (unsigned c = 0; c < 4; c++) {
            unsigned byte = tfactor >> shifts[code & 1][c] & 255;
            uint32_t f = bits(byte / 255.0f);
            uint32_t f24 = byte ? ((f + 63u + ((f >> 7) & 1)) >> 7) - (64u << 16) : 0;
            w(r, 0x4c00 + 16 * slot + 4 * c, f24);
        }
        *addr = 32 + slot;
        *sel = 0;
        return 2;
    }
    if (code >= 4 && code <= 7)
        *addr = (code - 4) / 2; /* T0 diffuse, T1 secondary */
    else if (code >= 10 && code < 22 && (units >> ((code - 10) / 2) & 1))
        *addr = T_REG + (code - 10) / 2;
    else
        return -1;
    *sel = code & 1;
    return 2;
}
/* The R300 selector of slot j (0-2) for an operand: RGB 0/4/8 rgb, 12/13/14 alpha replicated, 3/7/11 blue
 * replicated; alpha 9/10/11 alpha, 2/5/8 blue; constants RGB 20 zero, 21 one, 22 half, alpha 16, 17, 18. */
static uint32_t selector(int alpha, unsigned j, unsigned sel) {
    if (!alpha)
        return sel ? 12 + j : 4 * j;
    return sel ? 3 * j + 2 : 9 + j;
}
/* src * 1 + 0 into a temporary, RGB and alpha: an R register set to texture coordinates (PassTexCoord) or carried. */
static UsAlu mov(unsigned dst, unsigned src) {
    return (UsAlu){src | dst << 18 | 7u << 23, src | dst << 18 | 1u << 23, 0 | 21u << 7 | 20u << 14, 9 | 17u << 7 | 16u << 14};
}
/* The R200's pixel stage as an R300 US program in r's image: the lookups of each pass (PP_CNTL, PP_CNTL_X, TXMULTI_CTL,
 * ST_ROUTE), the combiner slots, and the output colour. *secondary gets the secondary colour inputs the slots read (bit
 * 0 RGB, bit 1 alpha). 0 with the reason when the state is outside what is translated. */
static int fragment(OpticsR200 *r, const uint32_t *reg, uint32_t pp, unsigned units, const unsigned route[6],
                    const Passes *ps, unsigned *secondary, const char **reason) {
#define G(a) (reg[(a) / 4])
    UsAlu alu[64];
    unsigned na = 0, nt = 0, top = units | ps->units1 ? (ps->multi ? T_P2 + 5 : T_REG + 5) : 1;
    /* The first node's lookups: one pass - the units of PP_CNTL with their ST_ROUTE and TXFORMAT_X TEXCOORD (3:
     * projective); two passes - those of PP_CNTL_X with TXMULTI_CTL's pass-1 route and TEXCOORD (2:1). A unit whose
     * lookup is off (TXFORMAT 27; TXMULTI_CTL 0 in pass 1) puts its coordinates into Rn instead (PassTexCoord). */
    unsigned first = ps->multi ? ps->units1 & ~ps->pass1 : units & ~ps->pass2, coords = ps->multi ? ps->pass1 : ps->pass2;
    for (unsigned n = 0; n < 6; n++)
        if (first >> n & 1) {
            unsigned set = ps->multi ? ps->route1[n] : route[n];
            unsigned type = ps->multi ? G(0x2c1c + 0x20 * n) >> 1 & 3 : G(0x2c08 + 0x20 * n) >> 16 & 7;
            put(r, 0x4620 + 4 * nt++, (T_SET + set) | (T_REG + n) << 6 | n << 11 | (type == 3 ? 3u : 1u) << 15);
        }
    unsigned nt1 = nt, na1 = 0;
    for (unsigned n = 0; n < 6; n++)
        if (coords >> n & 1)
            alu[na++] = mov(T_REG + n, T_SET + (ps->multi ? ps->route1[n] : route[n]));
    /* Instruction slots (PP_TXCBLEND... at 0x2f00 + 16n): PP_CNTL TEX_BLEND_0..6_ENABLE (12-18) and 7 (11) enable
     * slots 0-7 - one pass, or the second; with two passes PP_CNTL_X FPS_INST_ENABLE (12-19) enables slots 8-15, the
     * first pass. The enabled ones run in order, a disabled one is skipped - Mac OS 9's ATI RAVE enables them with gaps
     * (u720: 432 draws of UT 348 refused); each names its own output register. */
    uint16_t at[16];
    unsigned nslots = 0, nslots1 = 0;
    for (unsigned i = 0; ps->multi && i < 8; i++)
        if (G(0x2cc4) >> (12 + i) & 1)
            at[nslots++] = (uint16_t)(0x2f80 + 16 * i);
    nslots1 = nslots;
    for (unsigned i = 0; i < 8; i++)
        if (i < 7 ? pp >> (12 + i) & 1 : pp >> 11 & 1)
            at[nslots++] = (uint16_t)(0x2f00 + 16 * i);
    unsigned filled = ps->multi ? ps->units1 : units, written = 0; /* written: R registers a slot wrote (OUTPUT_REG) */
    for (unsigned k = 0; k <= nslots; k++) {
        if (ps->multi && k == nslots1) {
            /* The second pass: its lookups in a node of their own, their coordinates a texture set or (TXMULTI_CTL
             * PASS2_COORDS_REG 26:24 = 2 + n) the first pass's Rn - a dependent read. All read what the first pass
             * left: the results go to staging temporaries, then into R0-R5. */
            if (!na)
                alu[na++] = (UsAlu){0, 0, 0 | 21u << 7 | 20u << 14, 9 | 17u << 7 | 16u << 14}; /* a node needs one */
            na1 = na;
            for (unsigned n = 0; n < 6; n++)
                if (units >> n & 1 && !(ps->pass2 >> n & 1)) {
                    unsigned src = ps->coord2[n] ? T_REG + ps->coord2[n] - 1 : T_SET + route[n];
                    unsigned type = G(0x2c08 + 0x20 * n) >> 16 & 7;
                    put(r, 0x4620 + 4 * nt++, src | (T_P2 + n) << 6 | n << 11 | (type == 3 ? 3u : 1u) << 15);
                }
            for (unsigned n = 0; n < 6; n++)
                if (units >> n & 1 && ps->pass2 >> n & 1)
                    alu[na++] = mov(T_P2 + n, ps->coord2[n] ? T_REG + ps->coord2[n] - 1 : T_SET + route[n]);
            for (unsigned n = 0; n < 6; n++)
                if (units >> n & 1)
                    alu[na++] = mov(T_REG + n, T_P2 + n);
            filled |= units;
        }
        if (k == nslots)
            break;
        if (na + 7 > 63)
            return refuse(reason, "R200 fragment shader beyond 64 instructions");
        uint32_t b[2] = {G(at[k]), G(at[k] + 8)}, b2[2] = {G(at[k] + 4), G(at[k] + 12)};
        unsigned op = b[0] >> 28, dot_alpha = op == 4 && (b2[1] >> 20 & 1);
        unsigned alpha_op = b[1] >> 28;
        if ((op != 0 && op != 3 && op != 4) ||
            (alpha_op != 0 && !(alpha_op == 3 && !dot_alpha) && !(alpha_op == 4 && dot_alpha)))
            return refuse(reason, "R200 combiner operation beyond MADD, LERP and DOT3");
        UsAlu m = {0}, delta = {0};
        unsigned modmask = 0;
        uint32_t mods[2][3] = {{0}};
        for (int h = 0; h < 2; h++) {
            /* OUTPUT_REG 0 is NONE: that half writes nothing (Doom 3's interaction stages on the 9000 compute RGB
             * only, TXABLEND2 0; u758zzj7 B2) */
            /* RGB: OUTPUT_MASK 22:20 (the channels written; Doom 3's first pass writes R4.r = R4.a) and REPL_ARG_A/B/C
             * 27:26, 29:28, 31:30 (an argument's red, green or blue replicated) */
            if (b2[h] & ~(0x7u | 0x700u | 0x3000u | 0x70000u | (h ? 0x100000u : 0xfc700000u)) || (b2[h] >> 8 & 7) == 7 ||
                (b2[h] >> 12 & 3) > 1 || (b2[h] >> 16 & 7) > 6)
                return refuse(reason, "R200 combiner stage output not translated");
            uint32_t tf = tx(reg, b2[h] & 7, TX_TFACTOR);
            int lerp = (h ? alpha_op : op) == 3;
            unsigned addrs[3] = {0}, na3 = 0;
            uint32_t sel[3];
            for (unsigned k = 0; k < 3; k++) {
                unsigned addr = 0, cls = 0;
                unsigned code = b[h] >> (5 * k) & 31;
                if (code == 6 || code == 7)
                    *secondary |= 1u << (h ^ (code & 1)); /* bit 0 RGB/B, bit 1 alpha */
                /* Rn is unit n's texel, or what an earlier stage left there (Doom 3 on the 9000: stage 1 reads R1, the
                 * output of stage 0, with unit 1 off; u758zzj7 B2) */
                int o = operand(r, code, filled | written, b2[h] & 7, tf, h, &addr, &cls);
                /* An R register no unit or stage filled, in a draw that writes no colour (RB3D_PLANEMASK 0): Doom 3's
                 * shadow volumes on the 9000 (diffuse x R0, no texture unit, stencil on; u758zzj7 B2: 30 of the 33
                 * draws refused, 21 681 in u758zzj8z) - any value will do, zero. RB3D_CNTL PLANE_MASK_ENABLE (1) as below. */
                if (o < 0 && code >= 10 && code < 22 && (G(0x1c3c) & 2) && !G(0x1d84))
                    o = 0;
                if (o < 0)
                    return refuse(reason, "R200 combiner argument not translated");
                uint32_t mod = b[h] >> (16 + 4 * k) & 15; /* COMP 1, BIAS 2, SCALE 4, NEG 8 */
                if (o < 2) { /* modifiers fold into the constant, in halves: COMP 1 - x, BIAS x - 1/2, SCALE 2x, NEG */
                    int v = 2 * o;
                    v = mod & 1 ? 2 - v : v;
                    v = mod & 2 ? v - 1 : v;
                    v = mod & 4 ? 2 * v : v;
                    v = mod & 8 ? -v : v;
                    unsigned mag = (unsigned)(v < 0 ? -v : v);
                    if (mag > 2)
                        return refuse(reason, "R200 combiner constant argument beyond 1");
                    sel[k] = ((h ? 16u : 20u) + (mag == 2 ? 1u : mag ? 2u : 0u)) | (v < 0 ? 32u : 0); /* zero, one, half */
                    continue;
                } else {
                    if ((mod & 7) || cls) { /* normalize the value into its own RGB or alpha source bank */
                        modmask |= 1u << k;
                        mods[h][k] = mod | 16u | addr << 5 | cls << 11;
                        addr = T_MOD + k;
                        cls = 0;
                    }
                    unsigned j = k;
                    if (lerp) {
                        addrs[k] = addr; /* Slot B will hold the difference in the second MAD. */
                    } else {
                        j = 0;
                        while (j < na3 && addrs[j] != addr)
                            j++;
                        if (j == na3)
                            addrs[na3++] = addr;
                    }
                    sel[k] = selector(h, j, cls) + (h || cls ? 0 : b2[0] >> (26 + 2 * k) & 3); /* RGB j: 4j + 1-3 */
                }
                if (mod & 8)
                    sel[k] |= 32; /* NEG */
            }
            uint32_t addr_word = 0;
            for (unsigned j = 0; j < (lerp ? 3u : na3); j++)
                addr_word |= addrs[j] << (6 * j);
            unsigned outreg = b2[h] >> 16 & 7, dst = outreg ? T_REG + outreg - 1 : T_REG, omod = b2[h] >> 8 & 7,
                     clamp = b2[h] >> 12 & 1;
            if (lerp) {
                /* B - A into B's modifier temporary; only the final MAD gets output scale and clamp. */
                uint32_t diff = sel[1] | (h ? 17u : 21u) << 7 | (sel[0] ^ 32u) << 14;
                uint32_t dest = addr_word | (T_MOD + 1) << 18 | (h ? 1u : 7u) << 23;
                if (h) {
                    delta.aa = dest;
                    delta.ai = diff;
                } else {
                    delta.ra = dest;
                    delta.ri = diff;
                }
                addr_word = (addr_word & ~(63u << 6)) | (T_MOD + 1) << 6;
                sel[1] = sel[2];
                sel[2] = sel[0];
                sel[0] = selector(h, 1, 0);
            }
            uint32_t inst = sel[0] | sel[1] << 7 | sel[2] << 14 | omod << 27 | clamp << 30;
            if (op == 4)
                inst = (h && !dot_alpha) ? inst : (h ? 0 : sel[0] | sel[1] << 7 | 20u << 14) | 1u << 23 | omod << 27 | clamp << 30;
            if (h) {
                m.aa = addr_word | dst << 18 | (outreg ? 1u : 0) << 23;
                m.ai = inst;
            } else {
                static const unsigned wmask[8] = {7, 3, 5, 1, 6, 2, 4, 0}; /* RGB, RG, RB, R, GB, G, B, none */
                m.ra = addr_word | dst << 18 | (outreg ? wmask[b2[0] >> 20 & 7] : 0) << 23;
                m.ri = inst;
            }
        }
        for (unsigned k = 0; k < 3; k++) /* pre-instructions: x * (COMP ? -1 : 1) + (COMP ? 1 : 0) - (BIAS ? 1/2 : 0), x 2 */
            if (modmask >> k & 1) {
                UsAlu pre[2] = {{0}};
                /* A cross-bank read can conflict with the other half's independent source. */
                unsigned diff = mods[0][k] ^ mods[1][k];
                unsigned split = mods[0][k] && mods[1][k] && (diff >> 11 & 1) && (diff >> 5 & 63);
                for (int h = 0; h < 2; h++) {
                    uint32_t q = mods[h][k];
                    if (!q)
                        continue;
                    unsigned comp = q & 1, bias = q >> 1 & 1, scale = q >> 2 & 1, src = q >> 5 & 63, cls = q >> 11 & 1;
                    uint32_t c = comp ? (bias ? 2u : 1u) : (bias ? 2u | 32u : 0u); /* one, half, -half or zero */
                    UsAlu *p = &pre[split ? h : 0];
                    if (h ^ cls)
                        p->aa |= src;
                    else
                        p->ra |= src;
                    uint32_t dst_word = (T_MOD + k) << 18 | (h ? 1u << 23 : 7u << 23);
                    uint32_t inst = (selector(h, 0, cls) | (comp ? 32u : 0)) | ((h ? 17u : 21u)) << 7 |
                                    (((h ? 16u : 20u) + (c & 31)) | (c & 32)) << 14 | (scale ? 1u : 0) << 27;
                    if (h) {
                        p->aa |= dst_word;
                        p->ai = inst;
                    } else {
                        p->ra |= dst_word;
                        p->ri = inst;
                    }
                }
                alu[na++] = pre[0];
                if (split)
                    alu[na++] = pre[1];
            }
        for (int h = 0; h < 2; h++)
            if (b2[h] >> 16 & 7)
                written |= 1u << ((b2[h] >> 16 & 7) - 1);
        if (delta.ra || delta.aa)
            alu[na++] = delta;
        alu[na++] = m; /* at most seven instructions per slot (checked above), and one export */
        top = top > T_MOD + 2 ? top : T_MOD + 2;
    }
    /* The output: R0 after the slots, else diffuse - as src0 * 1 + 0, written to the colour output only. */
    unsigned out = nslots ? T_REG : 0;
    alu[na++] = (UsAlu){out | 7u << 26, out | 1u << 24, 0 | 21u << 7 | 20u << 14, 9 | 17u << 7 | 16u << 14};
    /* Two nodes when the second pass looks anything up (US_CONFIG NLEVEL 1: nodes 2 and 3; FIRST_TEX 3 when the first
     * has lookups); else one. US_CODE_ADDR: ALU start 5:0, size - 1 11:6, TEX start 16:12, size - 1 21:17. */
    int two = ps->multi && nt > nt1;
    put(r, 0x4600, (two ? 1u : 0u) | ((two ? nt1 : nt) ? 8u : 0u));
    put(r, 0x4604, top);
    put(r, 0x4608, (na - 1) << 6 | (nt ? nt - 1 : 0) << 18);
    put(r, 0x4610, 0);
    put(r, 0x4614, 0);
    put(r, 0x4618, two ? (na1 - 1) << 6 | (nt1 ? nt1 - 1 : 0) << 17 : 0);
    put(r, 0x461c, two ? na1 | (na - na1 - 1) << 6 | nt1 << 12 | (nt - nt1 - 1) << 17 : (na - 1) << 6 | (nt ? nt - 1 : 0) << 17);
    for (unsigned i = 0; i < na; i++) {
        put(r, 0x46c0 + 4 * i, alu[i].ra);
        put(r, 0x47c0 + 4 * i, alu[i].aa);
        put(r, 0x48c0 + 4 * i, alu[i].ri);
        put(r, 0x49c0 + 4 * i, alu[i].ai);
    }
    return 1;
#undef G
}
int optics_r200_translate(OpticsR200 *r, const uint32_t *reg, uint8_t opcode, const uint32_t **r300_reg,
                          const struct OpticsR300State **r300_state, const char **reason) {
#define G(a) (reg[(a) / 4])
    /* Bugdom on the 9000 (u758zzpx): ~230 000 draws a second, most with the state of the one before; translating each
     * again (the image cleared, the program and its constants rebuilt) was a fifth of the CP thread. */
    uint32_t key = (uint32_t)opcode << 16 | (G(0x2084) & 0xffff);
    if (r->reuse && r->done_gen == r->gen && r->done_key == key) {
        *r300_reg = r->reg;
        *r300_state = r->st;
        return 1;
    }
    r->done_gen = UINT64_MAX;
    memset(r->reg, 0, sizeof r->reg);
    /* Colour target: RB3D_CNTL ALPHA_BLEND_ENABLE 0, Z_ENABLE 8, COLOR_FORMAT 13:10 (codes as the R300's: 3 1555,
     * 4 565, 6 8888, 15 4444); RB3D_COLORPITCH pitch 12:3 in pixels, macro tile 16, micro tile 17, endian 19:18. */
    uint32_t cntl = G(0x1c3c), format = cntl >> 10 & 15, pitch = G(0x1c48);
    if (format != 3 && format != 4 && format != 6 && format != 15)
        return refuse(reason, "R200 colour format not translated");
    /* Depth and stencil. RB3D_CNTL: STENCIL_ENABLE 7, Z_ENABLE 8. RB3D_ZSTENCILCNTL (0x1c2c): DEPTH_FORMAT 3:0
     * (0 16-bit Z, 2 24-bit Z with 8-bit stencil), Z_TEST 6:4, STENCIL_TEST 14:12, the stencil operations for fail,
     * depth pass and depth fail at 18:16, 22:20, 26:24, Z_WRITE_ENABLE 30. The compare functions and the operations
     * are in the R300's order (never, less, lequal, equal, gequal, greater, notequal, always; keep, zero, replace,
     * increment, decrement, invert, and the two wrapping ones), so the fields only move. RB3D_STENCILREFMASK
     * (0x1d7c): reference 7:0, mask 23:16, write mask 31:24. RB3D_DEPTHOFFSET 0x1c24, RB3D_DEPTHPITCH 0x1c28 (pixels,
     * 12:3). Unverified: the stencil operation fields (the driver has not been seen to use stencil), and how a 24-bit
     * depth word is laid out in memory - the R300 keeps Z in 31:8 and stencil in 7:0, and this card's words are taken
     * to be the same; a depth buffer cleared through the 2D engine or read by the CPU would show a difference. */
    /* DEPTH_FORMAT 4, 32-bit integer Z (Leopard's window server on this card, u588: 0xd0000014), is drawn as the R300's
     * 24-bit Z in 31:8 of the same word; the low byte, Z's least bits there, is an unused stencil. */
    uint32_t zs = G(0x1c2c), sr = G(0x1d7c), depth_format = zs & 15;
    if ((cntl >> 7 & 3) && depth_format != 0 && depth_format != 2 && depth_format != 4)
        return refuse(reason, "R200 depth format not translated");
    w(r, 0x4f00, ((cntl >> 7 & 1) && depth_format != 4) | (cntl >> 8 & 1) << 1 | ((cntl >> 8 & 1) & (zs >> 30 & 1)) << 2);
    w(r, 0x4f04,
      (zs >> 4 & 7) | (zs >> 12 & 7) << 3 | (zs >> 16 & 7) << 6 | (zs >> 20 & 7) << 9 | (zs >> 24 & 7) << 12);
    w(r, 0x4f08, (sr & 0xff) | (sr >> 16 & 0xff) << 8 | (sr >> 24 & 0xff) << 16);
    w(r, 0x4f10, depth_format == 2 || depth_format == 4 ? 2 : 0); /* the buffer's place and format also while a draw leaves depth off */
    w(r, 0x4f20, G(0x1c24));
    w(r, 0x4f24, G(0x1c28) & 0x1ff8);
    /* RB3D_DEPTHCLEARVALUE (0x1c30), the value of a fast clear; the Radeon 9000 driver writes it after its
     * 3D_CLEAR_ZMASK packet (u378). Z in 23:0 and stencil in 31:24 at 24 bits; ZB_DEPTHCLEARVALUE: Z 31:8, stencil 7:0. */
    uint32_t zc = G(0x1c30);
    w(r, 0x4f28, depth_format == 2 ? zc << 8 | zc >> 24 : depth_format == 4 ? zc : zc & 0xffff);
    w(r, 0x4e38, (pitch & 0x1ff8) | (pitch >> 16 & 3) << 16 | (pitch >> 18 & 3) << 19 | format << 21);
    w(r, 0x4e28, G(0x1c40));
    /* SE_LINE_WIDTH (0x1db8): pixels in 12.4 (u389: 0x10, 0x30, 0x40, 0x70 for widths 1, 3, 4, 7); GA_LINE_CNTL: sixths. */
    w(r, 0x4234, (G(0x1db8) & 0xffff) * 6 / 16);
    /* GA_POINT_SIZE: one pixel (6 twelfths each way). Tiger's driver writes no point size for the card's points; wider
     * ones it draws as quads without TCL (point.size-1 drew nothing at size 0, point.size-6 came as quads, u403). */
    w(r, 0x421c, 6u | 6u << 16);
    /* RB3D_PLANEMASK (0x1d84) under RB3D_CNTL PLANE_MASK_ENABLE (bit 1): the driver's pass over the depth buffer before
     * the processor reads it is a rectangle with every colour bit masked (u389). All bits or none; with ARGB8888 also
     * whole channels (glColorMask: Doom 3 on the 9000, 6 498 draws refused in u760) - the bytes A R G B into the
     * channel mask's alpha, red, green and blue bits (3, 0, 1, 2, as draw.c and the renderer read them). Others refused. */
    /* Logic op: RB3D_CNTL ROP_ENABLE 6, RB3D_ROPCNTL (0x1d80) ROP 11:8 -> the R300's RB3D_ROPCNTL ROP_ENABLE 2, ROP 11:8
     * (radeon_reg.h and r300_reg.h list the same sixteen codes, copy 12) */
    if (cntl >> 6 & 1)
        w(r, 0x4e18, 4u | (G(0x1d80) & 0xf00));
    uint32_t planes = cntl & 2 ? G(0x1d84) & (format == 6 ? 0xffffffffu : 0xffff) : 1;
    unsigned channels = planes ? 15 : 0;
    if (planes && (cntl & 2) && planes != (format == 6 ? 0xffffffffu : 0xffff)) {
        /* F-02: the 16-bit targets by their fields too (ARGB1555, RGB565, ARGB4444; a Mac's Thousands is 1555, where
         * glColorMask without alpha leaves 0x7fff): every draw under such a mask was refused. Fields B, G, R, A. */
        static const uint8_t bit[4] = {2, 1, 0, 3};
        static const uint32_t field[16][4] = {[3] = {0x001f, 0x03e0, 0x7c00, 0x8000},
                                              [4] = {0x001f, 0x07e0, 0xf800, 0},
                                              [6] = {0x000000ff, 0x0000ff00, 0x00ff0000, 0xff000000},
                                              [15] = {0x000f, 0x00f0, 0x0f00, 0xf000}};
        channels = 0;
        for (unsigned k = 0; k < 4; k++) {
            uint32_t part = planes & field[format][k];
            if (part && part != field[format][k])
                return refuse(reason, "R200 partial plane mask"); /* part of a channel */
            channels |= part ? 1u << bit[k] : 0;
        }
    }
    w(r, 0x4e0c, channels);
    /* Clip rectangle: RE_TOP_LEFT and RE_WIDTH_HEIGHT (right and bottom inclusive) as SC_SCISSORS (offset 1440). */
    uint32_t tl = G(0x26c0), wh = G(0x1c44), x0 = tl & 0x7ff, y0 = tl >> 16 & 0x7ff, x1 = wh & 0x7ff,
             y1 = wh >> 16 & 0x7ff;
    w(r, 0x43e0, (x0 + 1440) | (y0 + 1440) << 13);
    w(r, 0x43e4, (x1 + 1440) | (y1 + 1440) << 13);
    /* Viewport and SE_VTE_CNTL: the same addresses and fields on the R300; ST_DENORMALIZED (12) is done below. */
    w(r, 0x20b0, G(0x20b0) & 0xfff);
    for (uint32_t a = 0x1d98; a <= 0x1dac; a += 4)
        w(r, a, G(a));
    w(r, 0x2140, G(0x2140) & 3); /* VC_SWAP of the arrays */
    /* Blending: R200 RB3D_CBLENDCNTL/ABLENDCNTL (0x3220/0x321c) hold the R300's fields (function 14:12, source 21:16,
     * destination 29:24); RB3D_BLENDCOLOR 0x3218. */
    if (cntl & 1) {
        uint32_t c = G(0x3220), a = G(0x321c);
        w(r, 0x4e04, (c & 0x3f3f7000u) | 1 | (a != c ? 2 : 0));
        w(r, 0x4e08, a & 0x3f3f7000u);
        w(r, 0x4e10, G(0x3218));
    }
    /* Alpha test: PP_CNTL ALPHA_TEST_ENABLE 23, PP_MISC reference 7:0 and function 10:8 in the R100's order (FAIL, LESS,
     * LEQUAL, EQUAL, GEQUAL, GREATER, NEQUAL, PASS: the AlphaTest demo's glAlphaFunc(GL_GEQUAL, 0.05) is 0x40d, u573)
     * into the R300's (NEVER, LESS, EQUAL, LE, GREATER, NOTEQUAL, GE, ALWAYS). */
    static const uint8_t alpha_func[8] = {0, 1, 3, 2, 6, 4, 5, 7};
    uint32_t pp = G(0x1c38), misc = G(0x1c14);
    if (pp >> 23 & 1)
        w(r, 0x4bd4, (misc & 0xff) | (uint32_t)alpha_func[misc >> 8 & 7] << 8 | 1u << 11);
    /* SE_CNTL: FFACE_CULL_DIR 0 (1 counter-clockwise), BFACE 2:1 and FFACE 4:3 (3 solid, else culled), DIFFUSE_SHADE
     * 9:8 (1 flat) -> SU_CULL_MODE (front 0, back 1, front clockwise 2) and GA_COLOR_CONTROL colour 0. */
    uint32_t se = G(0x1c4c);
    w(r, 0x42b8, ((se >> 3 & 3) != 3 ? 1u : 0) | ((se >> 1 & 3) != 3 ? 2u : 0) | (se & 1 ? 0 : 4u));
    if ((se >> 8 & 3) == 1) /* flat: GL's provoking vertex, the last (PROVOKING_VERTEX 17:16 = 3; shade.flat, u399) */
        w(r, 0x4278, 1 | 3u << 16);
    /* Polygon offset: SE_CNTL ZBIAS_ENABLE_TRI 18 (POINT 16 and LINE 17 too, but draw.c offsets triangles only) with
     * SE_ZBIAS_FACTOR 0x1db0 and SE_ZBIAS_CONSTANT 0x1db4, floats: GL's factor, and GL's units in the setup engine's
     * depth of 0 to 1 (Mesa's r200 driver writes units / 0xffff or / 0xffffff after the depth format) -> the R300's
     * SU_POLY_OFFSET_ENABLE 0x42b4 front and back, FRONT/BACK_SCALE 0x42a4/0x42ac (factor x 12) and FRONT/BACK_OFFSET
     * 0x42a8/0x42b0 (units x 4), as draw.c reads them. Quake 3's marks on the 9000 flickered without it (owner 13.12:
     * soot, blood and lava decals). */
    if (se >> 18 & 1) {
        float factor = flt(G(0x1db0)), units = flt(G(0x1db4)) * (depth_format == 0 ? 65535.0f : 16777215.0f);
        w(r, 0x42b4, 3);
        w(r, 0x42a4, bits(factor * 12));
        w(r, 0x42ac, bits(factor * 12));
        w(r, 0x42a8, bits(units * 4));
        w(r, 0x42b0, bits(units * 4));
    }
    /* Vertex format: SE_VTX_FMT_0 Z0 0, W0 1, N0 6, POINT_SIZE 7, DISCRETE_FOG 8, COLOR_n 12:11 + 2n (2 RGB, 3 RGBA
     * floats); SE_VTX_FMT_1 three bits of components per texture set, six sets. One array per component group, in the
     * order of the bits (VAP_VTX_AOS from 3D_LOAD_VBPNTR; u430, the Bump demo: 1843 / 24 with arrays of 4, 3, 4, 4, 4
     * dwords): position, normal, point size, fog, colours 0-1, texture sets 0-5. PVS inputs: 0 position, 1 colour 0,
     * 2 texture set 0, 3 fog, 4 colour 1, 5 normal, 6 point size, 7-11 texture sets 1-5. */
    uint32_t f0 = G(0x2088), f1 = G(0x208c);
    unsigned color = f0 >> 11 & 3, color1 = f0 >> 13 & 3, tex = f1 & 7;
    unsigned vp = G(0x2080) >> 2 & 1; /* SE_VAP_CNTL PROG_VTX_SHADER_ENABLE: the driver's vertex program, inputs below */
    if (f0 & (7u << 2 | 1u << 5 | 0xfu << 28))
        return refuse(reason, "R200 vertex blending (weights, a second position or normal) not translated");
    /* COLOR_2-3 (18:15) only as a vertex program's attributes: Doom 3 on the 9000 sends tangents and the like there,
     * SE_VTX_FMT_0 0x0007f803 (u758zzj7 B2: 918 909 draws refused in u760). They feed program inputs 4 and 5, after
     * colours 0-1 (inputs 2-3) and before texture set 0 (input 6) - the slots the public driver's vertex program setup
     * gives them. */
    unsigned color2 = vp ? f0 >> 15 & 3 : 0, color3 = vp ? f0 >> 17 & 3 : 0;
    if (f0 & 3u << 9 || (!vp && f0 & 0xfu << 15) || f0 >> 19 & 0x1ff || f1 >> 18)
        return refuse(reason, "R200 vertex format beyond position, normal, point size, fog, colours 0-1, six texture sets");
    static const uint8_t color_words[] = {0, 1, 3, 4}; /* absent, packed, float RGB, float RGBA */
    /* UT2004 on the 9000 (u758zzj7 C3: 32 960 draws refused): SE_VTX_FMT 1843 / 24 - colour 0 float RGBA, sets 0 and 1
     * of four - over four arrays of 3, 3, 1 and 2 dwords. With TCL the arrays, one a group in the format's order, are the
     * vertex: the position has its array's components (3: XYZ, w 1, though Z0 and W0 say XYZW), a colour array of one
     * dword is a packed colour, of three float RGB; a set has its array's components; the groups past the last array are
     * absent (as fog and PearDemo's colour below). With fewer arrays than groups, a vertex set no output set takes
     * (SE_TCL_TEX_PROC_CTL_1 nibbles of the sets in SE_TCL_OUTPUT_VTX_FMT_1) has no array - UT2004's set 0 is generated
     * (nibble 8 or 11), its one array of two dwords is set 1 - nor has colour 0 of a lit draw whose material takes
     * nothing from it. As many arrays as groups: one each, in order - Leopard's Dock and UT2004 send 1803 (colour 0
     * float RGBA) over arrays of 4 or 3, 1, 2 (u758zzj8z: its 1-dword packed colour read as floats - NaN red, 0 green
     * and blue: the Dock's icons and UT2004's palm leaves red). Not with a vertex program, fewer groups than arrays, an
     * array wider than 4 (one array for several groups) or the fog bit. */
    unsigned posn = 0, na = G(0x20c0) & 31, groups = 1 + (f0 >> 6 & 1) + (f0 >> 7 & 1) + !!color + !!color1 + !!color2 + !!color3;
    for (unsigned k = 0; k < 6; k++)
        groups += !!(f1 >> (3 * k) & 7);
    if (opcode != 0x35 && !vp && (G(0x2080) & 1) && na && na <= groups && !(f0 >> 8 & 1)) {
        unsigned comp[16], wide = 0, k = 1 + (f0 >> 6 & 1) + (f0 >> 7 & 1), *cs[4] = {&color, &color1, &color2, &color3};
        for (unsigned a = 0; a < na; a++)
            wide |= (comp[a] = G(0x20c4 + 12 * (a / 2)) >> (16 * (a & 1)) & 0x7f) > 4;
        posn = wide || comp[0] < 2 ? 0 : comp[0];
        uint32_t ls = G(0x226c) & 0xffff;
        int unread = (G(0x2268) & 1) && (f0 >> 6 & 1) && (ls & 0xf) != 2 && (ls >> 4 & 0xf) != 2 && (ls >> 8 & 0xf) != 2 &&
                     (ls >> 12 & 0xf) != 2; /* lit, no material source the vertex colour */
        for (unsigned c = 0; c < 4 && !wide; c++)
            if (c == 0 && color && na < groups && unread)
                color = 0;
            else if (*cs[c]) {
                if (k < na && comp[k] == 2)
                    return refuse(reason, "R200 colour array of two dwords");
                *cs[c] = k >= na ? 0 : comp[k] == 1 ? 1 : comp[k] == 3 ? 2 : 3;
                k++;
            }
        for (unsigned t = 0, taken; t < 6 && !wide; t++)
            if (f1 >> (3 * t) & 7) {
                taken = na == groups || !G(0x2094);
                for (unsigned o = 0; o < 6; o++)
                    taken |= (G(0x2094) >> (3 * o) & 7) && (G(0x22b4) >> (4 * o) & 15) == t;
                f1 = (f1 & ~(7u << (3 * t))) | (taken && k < na ? comp[k] : 0) << (3 * t);
                k += taken;
            }
        tex = f1 & 7;
    }
    unsigned texdwords = 0;
    for (unsigned k = 0; k < 6; k++) {
        if ((f1 >> (3 * k) & 7) > 4)
            return refuse(reason, "R200 texture set wider than 4");
        texdwords += f1 >> (3 * k) & 7;
    }
    uint16_t stream[12], ext[12];
    unsigned ns = 0, dwords = 0, n = posn ? posn : 2 + (f0 & 1) + (f0 >> 1 & 1);
    static const uint16_t sel[5] = {0, 0xfb20 /* x 0 0 1 */, 0xfb08 /* x y 0 1 */, 0xfa88 /* x y z 1 */, 0xf688};
    /* TXFORMAT_X TEXCOORD_PROJ (3 in 18:16) on a set of three components: s, t, q - the R200 divides by the third. Tomb
     * Raider TLR on the 9000 (u758zzpr): pre-transformed vertices with w 1 and (s, t, q) = (1.537, 0.771, 3.061) for its
     * atlas corner (0.5, 0.25); read as s t r, the walls showed pieces of other atlas tiles. The R300's projective lookup
     * divides by w: such a set goes in as s t 0 q. Without TCL only (TCL's texture matrices take s t r 1). */
    unsigned proj = 0;
    if (!vp && !(G(0x2080) & 1) && !(pp >> 19 & 1))
        for (unsigned u = 0; u < 6; u++)
            if (pp >> (4 + u) & 1 && (G(0x2c08 + 0x20 * u) >> 16 & 7) == 3)
                proj |= 1u << (tx(reg, u, TX_FORMAT) >> 24 & 7);
    /* A colour's floats come as B, G, R(, A) unless the draw's VF_CNTL sets COLOR_ORDER_RGBA (bit 6; the frontend keeps
     * the packet's VF_CNTL in SE_VF_CNTL, 0x2084): Jaguar's window server sends 3D_DRAW_IMMD with 0x0004033d (u497/u562:
     * its blue desktop 0x426bad as 0.678 0.420 0.259 1), Tiger's vertex arrays come with 0x00040fed (u562, R, G, B;
     * b6-c151 and c174 guessed from SE_VTX_STATE_CNTL, TCL and the opcode, which are the same in both). Read as z y x. */
    static const uint16_t bgr[5] = {0, 0, 0, 0xfa0a /* z y x 1 */, 0xf60a /* z y x w */};
    const uint16_t *csel = G(0x2084) & 0x40 ? sel : bgr;
    stream[ns] = (uint16_t)(n - 1);
    ext[ns++] = sel[n == 4 && (G(0x2080) & 0x10001) == 0x10000 ? 3 : n]; /* SE_VAP_CNTL FORCE_W_TO_ONE (16), no TCL: W0 1 */
    dwords += n;
    if (f0 >> 6 & 1) { /* the normal: FLOAT_3 into input 5 as x y z 0 */
        stream[ns] = (uint16_t)(2 | (vp ? 1 : 5) << 8);
        ext[ns++] = 0xf888;
        dwords += 3;
    }
    if (f0 >> 7 & 1) { /* the point size: FLOAT_1 into input 6 */
        if (vp)
            return refuse(reason, "R200 vertex program with a point size input");
        stream[ns] = 0 | 6 << 8;
        ext[ns++] = sel[1];
        dwords++;
    }
    /* Tiger's driver sets DISCRETE_FOG with no fog dword in its arrays (R70: XYZW and RGBA in one 8-dword vertex, two
     * arrays): the fog stream is kept only when the arrays carry one dword more than the other groups. */
    unsigned have = 0;
    for (unsigned k = 0; k < (G(0x20c0) & 31) && k < 16; k++)
        have += G(0x20c4 + 12 * (k / 2)) >> (16 * (k & 1)) & 0x7f;
    unsigned discrete_fog = 0;
    if (f0 >> 8 & 1 && (opcode == 0x35 || have > dwords + color_words[color] + color_words[color1] + color_words[color2] +
                                                   color_words[color3] + texdwords)) {
        stream[ns] = (uint16_t)(0 | (vp ? 15 : 3) << 8); /* FLOAT_1 */
        discrete_fog = (pp >> 22 & 1) && !(G(0x2080) & 1) && !vp;
        ext[ns++] = sel[1];
        dwords++;
    }
    /* PearDemo (u448): lit, the material multiplied into the lights (SE_TCL_MATERIAL sources 0), SE_VTX_FMT_0 with
     * COLOR_0 RGBA but two arrays of 4 and 3 dwords - no colour in them. A colour no one reads and the arrays do not
     * carry is dropped. */
    uint32_t ls16 = G(0x226c) & 0xffff;
    if (color && !vp && opcode != 0x35 && (G(0x2080) & 1) && (G(0x2268) & 1) && (f0 >> 6 & 1) && (ls16 & 0xf) != 2 &&
        (ls16 >> 4 & 0xf) != 2 && (ls16 >> 8 & 0xf) != 2 && (ls16 >> 12 & 0xf) != 2 &&
        have < dwords + color_words[color] + color_words[color1] + texdwords)
        color = 0;
    for (unsigned c = 0; c < 4; c++) {
        unsigned fmt = c == 0 ? color : c == 1 ? color1 : c == 2 ? color2 : color3;
        if (fmt) {
            /* A packed colour occupies one dword. VF_CNTL selects RGBA or BGRA for the colour inputs. */
            unsigned input = vp ? 2 + c : c ? 4 : 1;
            stream[ns] = (uint16_t)((fmt == 1 ? 0x8004u : fmt) | input << 8);
            ext[ns++] = csel[fmt == 1 ? 4 : color_words[fmt]];
            dwords += color_words[fmt];
        }
    }
    if (tex) {
        stream[ns] = (uint16_t)((tex - 1) | (vp ? 6 : 2) << 8);
        ext[ns++] = tex == 3 && proj & 1 ? 0xf508 /* s t 0 q */ : sel[tex];
        dwords += tex;
    }
    for (unsigned k = 1; k < 6; k++) { /* texture sets 1-5 into inputs 7-11 */
        unsigned c = f1 >> (3 * k) & 7;
        if (c) {
            stream[ns] = (uint16_t)((c - 1) | (6 + k) << 8);
            ext[ns++] = c == 3 && proj >> k & 1 ? 0xf508 : sel[c];
            dwords += c;
        }
    }
    stream[ns - 1] |= 1 << 13; /* LAST_VEC */
    for (unsigned s = 0; s < ns; s++) {
        r->reg[(0x2150 + 4 * (s / 2)) / 4] |= (uint32_t)stream[s] << (16 * (s & 1));
        r->reg[(0x21e0 + 4 * (s / 2)) / 4] |= (uint32_t)ext[s] << (16 * (s & 1));
    }
    w(r, 0x20b4, dwords); /* VAP_VTX_SIZE, for IMMD_2 */
    /* Texture unit 0 (PP_CNTL TEX_0_ENABLE 4; units 1-5 and combiner stages 1-5 are not translated). R100 TXFORMAT
     * format 4:0 (0 I8, 6 ARGB8888), ALPHA_IN_MAP 6, NON_POWER2 7 (then PP_TEX_SIZE w-1 10:0, h-1 26:16 and PP_TEX_PITCH
     * bytes - 32 13:5), else log2 width 11:8 and height 15:12; TXFILTER MAG 0, MIN 3:1, CLAMP_S 25:23, CLAMP_T 29:27;
     * TXOFFSET endian 1:0, macro tile 2, micro tile 4:3 as the R300's TX_OFFSET. */
    float sx = 1, sy = 1, sxs[6] = {1, 1, 1, 1, 1, 1}, sys[6] = {1, 1, 1, 1, 1, 1};
    unsigned units = pp >> 4 & 63, route[6] = {0}, sets = 0, look = 0, absent = 0;
    /* The passes (Passes above): which units look up a texture in either pass, the coordinate sets the passes read. */
    Passes ps = {.multi = pp >> 19 & 1};
    ps.units1 = ps.multi ? G(0x2cc4) & 63 : 0;
    for (unsigned n = 0; n < 6; n++) {
        unsigned used[2] = {8, 8}; /* the coordinate sets this unit reads, 8: none */
        if (ps.units1 >> n & 1) {
            uint32_t tm = G(0x2c1c + 0x20 * n);
            ps.route1[n] = used[0] = tm >> 4 & 7;
            if (tm & 1)
                ps.pass1 |= 1u << n;
            else
                look |= 1u << n;
        }
        if (units >> n & 1) {
            uint32_t tf = tx(reg, n, TX_FORMAT), creg = ps.multi ? G(0x2c1c + 0x20 * n) >> 24 & 7 : 0;
            route[n] = tf >> 24 & 7; /* ST_ROUTE: the texture coordinate set (u432: unit 1 of LightMap, 0x01007746) */
            if (creg >= 2)
                ps.coord2[n] = creg - 1;
            else
                used[1] = route[n];
            if (tf >> 27 & 1) /* LOOKUP_DISABLE (Mesa's r200_reg.h), PassTexCoord: Doom 3's units 0 and 4 in pass 2 */
                ps.pass2 |= 1u << n;
            else
                look |= 1u << n;
        }
        for (unsigned k = 0; k < 2; k++) {
            unsigned rt = used[k];
            if (rt == 8)
                continue;
            unsigned gen = rt > 5 ? 0 : !vp && G(0x2080) & 1 ? G(0x22b4) >> (4 * rt) & 15 : rt;
            /* Without TCL a set the vertex lacks reads (0, 0, 0, 1) below. Terminus on the 9000 clears a HUD box so
             * every frame: a black quad, diffuse x texel 0, with unit 0 on and no texture set (b6-072a). */
            if (rt <= 5 && !vp && !(G(0x2080) & 1) && !(f1 >> (3 * rt) & 7))
                absent |= 1u << rt;
            else if (rt > 5 || (gen < 6 && !((vp ? G(0x2094) : f1) >> (3 * gen) & 7))) /* a program's: its outputs */
                return refuse(reason, "R200 texture sampled without texture coordinates");
            if ((gen > 5 && (gen < 8 || gen > 13 || (gen >= 10 && gen != 12 && !(f0 >> 6 & 1)))) || (!vp && (G(0x22a8) || G(0x22ac))))
                return refuse(reason, "R200 texture coordinate generation not translated");
            sets |= 1u << rt;
        }
    }
    for (unsigned n = 0; n < 6; n++) {
        if (!(look >> n & 1))
            continue;
        uint32_t tf = tx(reg, n, TX_FORMAT), filter = tx(reg, n, TX_FILTER), width, height, rowpitch;
        unsigned rt = ps.units1 >> n & 1 && !(ps.pass1 >> n & 1) ? ps.route1[n] : route[n]; /* for ST_DENORMALIZED */
        unsigned code = tf & 31;
        if (tf >> 7 & 1) {
            width = (tx(reg, n, TX_SIZE) & 0x7ff) + 1;
            height = (tx(reg, n, TX_SIZE) >> 16 & 0x7ff) + 1;
            rowpitch = (tx(reg, n, TX_PITCH) & 0x3fe0) + 32;
        } else {
            width = 1u << (tf >> 8 & 15);
            height = 1u << (tf >> 12 & 15);
            rowpitch = 0;
        }
        uint32_t f1r, bpp;
        int alpha = tf >> 6 & 1;
        /* R300 TX_FORMAT1: format 4:0, selects A 11:9, R 14:12, G 17:15, B 20:18 (0-3 X..W, 4 zero, 5 one). */
        if (code == 6) { /* ARGB8888 -> W8Z8Y8X8: X = B, Y = G, Z = R, W = A */
            f1r = 0xc | (alpha ? 3u : 5u) << 9 | 2u << 12 | 1u << 15 | 0u << 18;
            bpp = 4;
        } else if (code == 7) { /* RGBA8888 (Leopard's Dock, u588) -> W8Z8Y8X8: X = A, Y = B, Z = G, W = R */
            f1r = 0xc | (alpha ? 0u : 5u) << 9 | 3u << 12 | 2u << 15 | 1u << 18;
            bpp = 4;
        } else if (code == 0) { /* I8 -> X8, every component X */
            f1r = 0x0 | (alpha ? 0u : 5u) << 9;
            bpp = 1;
        } else if (code == 1) { /* AI88 -> Y8X8: X = I (the low byte), Y = A */
            f1r = 0x3 | (alpha ? 1u : 5u) << 9;
            bpp = 2;
        } else if (code == 2) { /* RGB332 -> Z3Y3X2: X = B, Y = G, Z = R */
            f1r = 0x5 | 5u << 9 | 2u << 12 | 1u << 15 | 0u << 18;
            bpp = 1;
        } else if (code == 10 || code == 11) { /* VYUY422, YVYU422 -> the R300's of the same names, converted to RGB
            * and clamped (TX_FORMAT1 23:22 = 1). Unverified: R, G, B = X, Y, Z. */
            f1r = (code == 10 ? 0x14u : 0x15u) | 5u << 9 | 0u << 12 | 1u << 15 | 2u << 18 | 1u << 22;
            bpp = 2;
        } else if (code >= 3 && code <= 5) { /* ARGB1555, RGB565, ARGB4444 -> W1Z5Y5X5, Z5Y6X5, W4Z4Y4X4 as ARGB8888 */
            static const uint8_t to[3] = {0xb, 0x6, 0xa};
            f1r = to[code - 3] | (alpha && code != 4 ? 3u : 5u) << 9 | 2u << 12 | 1u << 15 | 0u << 18;
            bpp = 2;
        } else if (code == 12 || code == 14 || code == 15) { /* DXT1, DXT3, DXT5 with the selects Tiger's R300 driver
            * programs (draw.c): DXT1 R, G, B = Z, Y, X and A one; DXT3/5 R, G, B, A = W, Z, Y, X. bpp: a 4x4 block. */
            if (rowpitch)
                return refuse(reason, "R200 compressed texture with a pitch");
            f1r = code == 12 ? 0xfu | 5u << 9 | 2u << 12 | 1u << 15 : (code == 14 ? 0x10u : 0x11u) | 3u << 12 | 2u << 15 | 1u << 18;
            bpp = code == 12 ? 8 : 16;
        } else
            return refuse(reason, "R200 texture format not translated");
        /* R100 CLAMP_BORDER 4 / MIRROR_CLAMP_BORDER 5 / CLAMP_GL 6 / MIRROR_CLAMP_GL 7 -> the R300's 6 / 7 / 4 / 5. With
         * BORDER_MODE_D3D (TXFILTER 31) the GL ones clamp to the border too: Tiger's GL_CLAMP_TO_BORDER is 0xb3000000
         * (u404, texture.border-colour). */
        uint8_t clamp[8] = {0, 1, 2, 3, 6, 7, 4, 5};
        if (filter >> 31)
            clamp[6] = 6, clamp[7] = 7;
        uint32_t f0r = (width - 1) | (height - 1) << 11;
        if (rowpitch) {
            if (rowpitch % bpp)
                return refuse(reason, "R200 texture pitch not whole texels");
            f0r |= 1u << 31;
            w(r, 0x4500 + 4 * n, rowpitch / bpp - 1);
        }
        /* TXFILTER MIN 3:1 is three flags (GL_NEAREST_MIPMAP_NEAREST is 2, u403): 1 linear within a level, 2 mip
         * levels, 4 linear between them; MAX_MIP_LEVEL 19:16 is the last level, the R300's NUM_LEVELS. Unverified: the
         * levels lie in memory as the R300's do under micro tiling. TXFORMAT_X (0x2c08) LOD_BIAS 31:19, signed, 1/256
         * level (u403: GL's bias +1 is 0x08000000 and the driver adds 1/256) -> TX_FILTER1 12:3, 1/32 level. */
        unsigned minf = filter >> 1 & 7;
        unsigned wrap_r = 0;
        if (minf & 2 && !rowpitch)
            f0r |= (filter >> 16 & 15) << 26;
        /* TXFORMAT_X TEXCOORD 18:16 = 2: a volume, its DEPTH_LOG2 3:0 (u404). A unit looked up only in the first pass takes
         * its coordinate type from TXMULTI_CTL 2:1 instead: TXFORMAT_X then says how the second pass passes coordinates on
         * (Doom 3's unit 0 on the 9000: a DXT5 projection looked up in pass 1, PassTexCoord STR in pass 2 - 40 729 draws
         * refused as a compressed volume, u758zzm6; gl-features: PassTexCoord t0.str is TEXCOORD 2, u758zzm6 R). */
        unsigned second = units >> n & 1 && !(ps.pass2 >> n & 1);
        if ((second ? G(0x2c08 + 0x20 * n) >> 16 & 7 : G(0x2c1c + 0x20 * n) >> 1 & 3) == 2) {
            f0r |= (G(0x2c08 + 0x20 * n) & 15) << 22;
            f1r |= 1u << 25;
            /* TXFORMAT_X[11:9] is the third wrap mode, independent of S and T. */
            wrap_r = clamp[G(0x2c08 + 0x20 * n) >> 9 & 7];
        }
        w(r, 0x45c0 + 4 * n, tx(reg, n, TX_BORDER)); /* PP_BORDER_COLOR, ARGB8888: the bytes of TX_BORDER_COLOR */
        w(r, 0x4480 + 4 * n, f0r);
        w(r, 0x44c0 + 4 * n, f1r);
        w(r, 0x4400 + 4 * n, clamp[filter >> 23 & 7] | (uint32_t)clamp[filter >> 27 & 7] << 3 | wrap_r << 6 | (filter & 1 ? 2u : 1u) << 9 |
                             (minf & 1 ? 2u : 1u) << 11 | (minf & 4 ? 2u : minf & 2 ? 1u : 0u) << 13);
        w(r, 0x4440 + 4 * n, ((uint32_t)((int32_t)G(0x2c08 + 0x20 * n) >> 22) & 1023) << 3);
        w(r, 0x4540 + 4 * n, tx(reg, n, TX_OFFSET));
        r->reg[0x4104 / 4] |= 1u << n;
        if (G(0x20b0) >> 12 & 1) { /* ST_DENORMALIZED: texel coordinates, per coordinate set (its first unit's size) */
            sxs[rt] = 1.0f / (float)width;
            sys[rt] = 1.0f / (float)height;
        }
    }
    sx = sxs[0];
    sy = sys[0];
    /* TXFORMAT ALPHA_MASK_ENABLE (28), read off Bugdom's menu on the 9000 (u758zzf5): its icons, ARGB1555 with
     * ALPHA_IN_MAP, carry bit 28 and nothing else that could make their background transparent - no blending, no
     * alpha test. Texels of alpha 0 are not drawn: an alpha test GREATER 0 when the draw has none of its own.
     * Unverified: the bit's name in ATI's register list, and whether the card masks before or after filtering
     * (after, here). */
    for (unsigned n = 0; n < 6 && !(pp >> 23 & 1); n++)
        if (units >> n & 1 && (tx(reg, n, TX_FORMAT) >> 27 & 3) == 2) {
            w(r, 0x4bd4, 4u << 8 | 1u << 11);
            break;
        }
    unsigned secondary = 0;
    if (!fragment(r, reg, pp, units, route, &ps, &secondary, reason))
        return 0;
    /* Vertex program: position = the TCL position matrix (rows) x input 0, colour = input 1, texture coordinate 0 =
     * input 2 x (sx, sy, 1, 1). MATRIX_SEL_2 MODELPROJECT_0 7:0 counts matrices of four vectors from vector 0x80. With
     * SE_VAP_CNTL TCL_ENABLE (0) off the vertices are already transformed: identity. */
    float m[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    if ((G(0x2080) & 1) && !vp) {
        uint32_t at = 0x80 + 4 * (G(0x2238) & 0xff);
        if (at + 4 > VECTORS)
            return refuse(reason, "R200 position matrix outside the TCL vector state");
        memcpy(m, r->vector[at], sizeof m);
    }
    /* Fog: PP_CNTL FOG_ENABLE (22). With TCL the card works out the factor (1 clear, 0 all fog) from the eye distance
     * by SE_TCL_UCP_VERT_BLEND_CTL 9:8 (1 exp, 2 exp2, 3 linear) and vector 0x5d (u403: 0, end / (end - start),
     * -1 / (end - start) linear; 0, 0, -density exp, -density^2 exp2) and blends PP_FOG_COLOR 23:0 by it. Here the
     * factor goes into colour 1's alpha and the R300's fog unit takes it with scale -1 and offset 1.
     * RAVE without TCL supplies the factor directly in the discrete fog stream. */
    if (vp && (pp >> 22 & 1))
        return refuse(reason, "R200 vertex program with fog not translated");
    unsigned fog = (pp >> 22 & 1) && (G(0x2080) & 1) ? G(0x22c0) >> 8 & 3 : 0;
    uint32_t eye = 0x80 + 4 * (G(0x2230) & 0xff); /* MATRIX_SEL_0 MODELVIEW_0 */
    if (eye + 4 > VECTORS)
        fog = 0;
    /* Lighting: SE_TCL_LIGHT_MODEL_CTL_0 (0x2268) LIGHTING_ENABLE 0, NORMALIZE_NORMALS 3, SPECULAR_LIGHTS 5,
     * DIFFUSE_SPECULAR_COMBINE 6 (specular into colour 0; else it is colour 1); _CTL_1 (0x226c) a nibble for the front
     * emissive, ambient, diffuse and specular source (0 none: the driver has multiplied the material into the lights
     * and the scene's ambient - PearDemo, vertices without a colour; 1 material 0; 2 vertex colour 0); SE_TCL_PER_LIGHT_CTL_n
     * (0x2270+) a byte a light at 0 and 16: ENABLE 0, ENABLE_AMBIENT 1, ENABLE_SPECULAR 2, IS_LOCAL 3. Vectors: a
     * light's ambient, diffuse, specular colours and eye-space position at 0x28, 0x30, 0x38, 0x40 + its number, the
     * scene's ambient 0x5c, material 0 emissive, ambient, diffuse, specular 0xb0-0xb3; scalar 0x100 its shininess;
     * MATRIX_SEL_1 the modelview's inverse transpose. Read off the Bump demo's state (u432: 2161, f22f1221, 0d, the
     * back material holding GL's defaults; PearDemo: light 1 alone is 000b0000) with the field names of the public
     * register lists. The sum is OpenGL's, in eye space, the viewer at infinity. Unverified: with source 0 the
     * emissive colour is taken to be in the scene's ambient, and alpha is 1. */
    uint32_t lm = G(0x2268), ls = G(0x226c) & 0xffff, imv = 0x80 + 4 * (G(0x2234) & 0xff);
    int lit = !vp && (G(0x2080) & 1) && (lm & 1) && (f0 >> 6 & 1), sepspec = lit && (lm >> 5 & 1) && !(lm >> 6 & 1);
    /* LIGHT_TWOSIDE (10), translated per draw when SE_CNTL draws one side: back faces alone (VolumeTexture, u448: the
     * object twice, 1800aac7 then 1800aad9) take the negated normal, the back sources (226c 31:16, 15 material 1 at
     * vectors 0xb4-0xb7) and scalar 0x101 - BACK_SHININESS_SOURCE 14:13 is not looked at. */
    unsigned back = lit && (lm >> 10 & 1) && (se >> 3 & 3) != 3;
    if (lit) {
        /* LIGHT_IN_MODELSPACE 1 (the driver gives the lights in object space): position and normal stay as they come.
         * LOCAL_VIEWER 2: the half vector towards the eye, not with model space (the eye's object-space position is not
         * a vector this translator knows). RESCALE_NORMALS 4: as NORMALIZE_NORMALS, the same for the uniform scales
         * GL_RESCALE_NORMAL is meant for. FRONT_SHININESS_SOURCE 12:11 other than 0 stays refused (its values are not known;
         * the demos set the back one, 14:13, to 1). Field names from the public register lists; which ones a game sets:
         * u758zzj7 (UT2004 on the 9000, 90 810 draws refused by the former test of bits 1, 2, 4 and 12:11). */
        if ((lm >> 1 & 1 && lm >> 2 & 1) || lm >> 11 & 3)
            return refuse(reason, "R200 lighting mode (local viewer in model space, front shininess source) not translated");
        if (lm >> 10 & 1 && (se >> 3 & 3) == 3 && (se >> 1 & 3) == 3)
            return refuse(reason, "R200 two-sided lighting with both sides drawn");
        if (back)
            ls = G(0x226c) >> 16;
        for (unsigned k = 0; k < 4; k++) { /* 0 none, the side's material (front 1, back 15), 2 vertex colour 0 */
            unsigned source = ls >> (4 * k) & 15;
            if (source && source != (back ? 15u : 1u) && (source != 2 || !color))
                return refuse(reason, "R200 material source other than the side's material and vertex colour 0");
        }
        /* PER_LIGHT_CTL IS_SPOT 4, DUAL_CONE 5 stay refused. ENABLE_RANGE_ATTEN 6 (CONSTANT_RANGE_ATTEN 7 with it): a
         * local light times 1 / (kc + kl d + kq d^2), vector 0x50 + light (kq, kl, kc), as GL's attenuation - UT2004 on
         * the 9000 (u758zzj7 B3: 49, kc 0.01, 0.39, kl 0.0002-0.3, kq 0; scalar 0x30 + light 1 / kc, 0x28 + light the
         * range cutoff squared, FLT_MAX); a light past a finite cutoff is not known to drop out - refused. */
        for (unsigned i = 0; i < 8; i++) {
            unsigned flags = G(0x2270 + 4 * (i / 2)) >> (16 * (i & 1)) & 0xff;
            float cut;
            memcpy(&cut, &r->range[i], 4);
            if ((flags & 1) && ((flags & 0x30) || ((flags & 0x48) == 0x48 && cut < 1e30f)))
                return refuse(reason, "R200 spot light or range cutoff not translated");
        }
        if (eye + 4 > VECTORS || imv + 4 > VECTORS)
            return refuse(reason, "R200 lighting matrix outside the TCL vector state");
    }
    if (secondary && !vp && (lit ? (!sepspec || ((secondary & 2) && !fog)) : !color1))
        return refuse(reason, "R200 secondary combiner input has no source");
    unsigned col1 = fog || discrete_fog || sepspec || (!vp && secondary); /* colour 1 leaves the program: the fog factor in its alpha, the specular sum */
    uint32_t code[224][4];
    unsigned ni = 0;
#define I(op, dst, a, b, c) (code[ni][0] = (uint32_t)(op) | (dst), code[ni][1] = (a), code[ni][2] = (b), code[ni++][3] = (c))
#define TMP(k, mask) ((uint32_t)(k) << 13 | (uint32_t)(mask) << 20)
#define OUT(k, mask) (2u << 8 | (uint32_t)(k) << 13 | (uint32_t)(mask) << 20)
    unsigned psize = 0, posend = 0;
    if (vp) {
        /* The driver's vertex program (Tiger's RV250 driver runs ARB_vertex_program on the card, u582): its words at TCL
         * vectors 0x80 + SE_VAP_PVS_CNTL_1 (0x22d0) first 9:0 .. last 29:20, the position's last write 19:10, as the
         * R300's VAP_PVS_CNTL_1; its parameters from vector 0, SE_VAP_PVS_CNTL_2 (0x22d4) 25:16 of them. The words are
         * the R300's PVS ones but for the destination class 11:8: 0 temporary, 4 position, 5 colour 0-1, 6 texture set,
         * 7 fog, 8 point size (u582, point.vertex-size: DP4 0x00100401 into result.position.x, ADD 0x00100803
         * result.pointsize.x, 0x00f00503 result.color; its colour input is 2). Here: out 0 position, 1 the point size,
         * then colours 0-1, then each sampled set from temporary 20 + set times c(200 + set). */
        uint32_t c1 = G(0x22d0), first = c1 & 0x3ff, last = c1 >> 20 & 0x3ff;
        if (last < first || last - first + 7 > sizeof code / sizeof code[0] || 0x80 + last >= VECTORS)
            return refuse(reason, "R200 vertex program outside the TCL vector state");
        unsigned arl = 0;
        for (unsigned i = first; i <= last; i++) {
            uint32_t word = 0;
            memcpy(&word, r->vector[0x80 + i], 4);
            psize |= (word >> 8 & 15) == 8;
            col1 |= (word >> 8 & 15) == 5 && (word >> 13 & 0x7f) == 1;
            arl |= (word & 0x7f) == 13; /* ARL: the address register */
        }
        /* Relative addressing bits - destination 12 and 24, source 31 - come set or clear from one upload of the same
         * program to the next (u588: 0x00101401, 0x01100401, 0x00100401 for one DP4; 0x80d10062 or 0x00d10062 for one
         * source, in a run of identical frames). Without an ARL the address register stays 0, so they change nothing:
         * dropped. With one they are refused below. */
        for (unsigned i = first; i <= last; i++) {
            uint32_t v[4], to;
            memcpy(v, r->vector[0x80 + i], sizeof v);
            unsigned cls = v[0] >> 8 & 15, k = v[0] >> 13 & 0x7f;
            if (arl && ((v[0] & (1u << 12 | 1u << 24)) || (v[1] | v[2] | v[3]) >> 31))
                return refuse(reason, "R200 vertex program relative addressing not translated");
            for (unsigned c = 1; c < 4; c++)
                v[c] &= ~(1u << 31);
            if (cls == 0 && k < 20)
                to = k << 13;
            else if (cls == 4)
                to = 2u << 8, posend = ni;
            else if (cls == 8)
                to = 2u << 8 | 1u << 13;
            else if (cls == 5 && k < 2)
                to = 2u << 8 | (1 + psize + k) << 13;
            else if (cls == 6 && k < 6)
                to = (20 + k) << 13;
            else
                return refuse(reason, "R200 vertex program register (address, fog, temporary 20+) not translated");
            /* Bits 31:25 of the first word vary from instruction to instruction in Doom 3's programs on the 9000 (0xa1,
             * 0x2d, 0xff, 0xc0 over one program, u758zzj7 B2) - leftovers in the driver's buffer, like bits 12 and 24:
             * dropped (the R300 reads predication, dual math and clamp there). */
            code[ni][0] = (v[0] & ~(0xfu << 8 | 1u << 12 | 0x7fu << 13 | 0xffu << 24)) | to;
            code[ni][1] = v[1], code[ni][2] = v[2], code[ni++][3] = v[3];
        }
        for (unsigned t = 0, j = 0; t < 6; t++)
            if (sets >> t & 1)
                I(2, OUT(2 + psize + col1 + j++, 15), src(0, 20 + t, 0, 1, 2, 3), src(2, 200 + t, 0, 1, 2, 3),
                  src(0, 0, 4, 4, 4, 4));
    } else { /* fixed function */
    for (unsigned k = 0; k < 4; k++) { /* DP4 out0.k = in0 . c_k */
        code[ni][0] = 1 | 2u << 8 | 0u << 13 | 1u << (20 + k);
        code[ni][1] = src(1, 0, 0, 1, 2, 3);
        code[ni][2] = src(2, k, 0, 1, 2, 3);
        code[ni++][3] = src(1, 0, 4, 4, 4, 4);
    }
    if (!lit)
        I(3, OUT(1, 15), src(1, 1, 0, 1, 2, 3), src(1, 1, 4, 4, 4, 4), src(1, 1, 4, 4, 4, 4)); /* ADD out1 = in1 + 0 */
    else { /* constants: c7-9 modelview rows, c10-12 its inverse transpose, c13 scene ambient, c14-17 the material,
            * c18 (0, 0, 1, shininess), from c19 four a light. Temporaries: 1 eye position, 2 normal, 3 scalars, 4 the
            * sum, 5 the specular sum, 6 the light vector, 7 the half vector, 8 a product. */
        const uint32_t Z = src(0, 0, 4, 4, 4, 4), col = src(1, 1, 0, 1, 2, 3);
        const uint32_t one = src(0, 0, 5, 5, 5, 5);
#define SOURCE(shift, none, material) ((ls >> (shift) & 15) == 2 ? col : ls >> (shift) & 15 ? src(2, material, 0, 1, 2, 3) : (none))
        const uint32_t me = SOURCE(0, Z, 14), ma = SOURCE(4, one, 15), md = SOURCE(8, one, 16), ms = SOURCE(12, one, 17);
        if (lm >> 1 & 1) { /* LIGHT_IN_MODELSPACE: t1 = in0, t2 = the normal */
            I(3, TMP(1, 7), src(1, 0, 0, 1, 2, 4), Z, Z);
            I(3, TMP(2, 7), src(1, 5, 0, 1, 2, 4) | (back ? 0xfu << 25 : 0), Z, Z);
        } else
            for (unsigned k = 0; k < 3; k++) {
                I(1, TMP(1, 1u << k), src(1, 0, 0, 1, 2, 3), src(2, 7 + k, 0, 1, 2, 3), Z); /* DP4 t1.k = in0 . c7+k */
                I(1, TMP(2, 1u << k), src(1, 5, 0, 1, 2, 4) | (back ? 0xfu << 25 : 0), src(2, 10 + k, 0, 1, 2, 4), Z); /* t2.k = normal . c10+k */
            }
        if (lm >> 2 & 1) { /* LOCAL_VIEWER: t13 = normalize(-t1), the direction to the eye */
            I(1, TMP(3, 1), src(0, 1, 0, 1, 2, 4), src(0, 1, 0, 1, 2, 4), Z);
            I(20 | 64, TMP(3, 1), src(0, 3, 0, 0, 0, 0), Z, Z); /* RSQ */
            I(2, TMP(13, 7), src(0, 1, 0, 1, 2, 4) | 0xfu << 25, src(0, 3, 0, 0, 0, 0), Z);
        }
        if (lm >> 3 & 1 || lm >> 4 & 1) { /* NORMALIZE_NORMALS, RESCALE_NORMALS */
            I(1, TMP(3, 1), src(0, 2, 0, 1, 2, 4), src(0, 2, 0, 1, 2, 4), Z);
            I(20 | 64, TMP(3, 1), src(0, 3, 0, 0, 0, 0), Z, Z); /* RSQ */
            I(2, TMP(2, 7), src(0, 2, 0, 1, 2, 4), src(0, 3, 0, 0, 0, 0), Z);
        }
        I(4, TMP(4, 7), src(2, 13, 0, 1, 2, 4), ma, me); /* MAD t4 = scene ambient * material ambient + emissive */
        if (sepspec)
            I(3, TMP(5, 7), Z, Z, Z);
        for (unsigned i = 0, nl = 0; i < 8; i++) {
            unsigned flags = G(0x2270 + 4 * (i / 2)) >> (16 * (i & 1)) & 0xff, c = 19 + 5 * nl;
            unsigned atten = (flags & 0x48) == 0x48; /* t14.w = the attenuation */
            const uint32_t att = src(0, 14, 3, 3, 3, 3);
            if (!(flags & 1))
                continue;
            nl++;
            uint32_t L = src(2, c + 3, 0, 1, 2, 4); /* a light at infinity: its direction */
            if (flags >> 3 & 1) { /* local: t6 = normalize(position - t1) */
                I(3, TMP(6, 7), L, src(0, 1, 0, 1, 2, 4) | 0xfu << 25, Z);
                I(1, TMP(3, 1), src(0, 6, 0, 1, 2, 4), src(0, 6, 0, 1, 2, 4), Z);
                if (atten)
                    I(3, TMP(14, 1), src(0, 3, 0, 0, 0, 0), Z, Z); /* t14.x = d^2 */
                I(20 | 64, TMP(3, 1), src(0, 3, 0, 0, 0, 0), Z, Z);
                I(2, TMP(6, 7), src(0, 6, 0, 1, 2, 4), src(0, 3, 0, 0, 0, 0), Z);
                L = src(0, 6, 0, 1, 2, 4);
                if (atten) {
                    I(2, TMP(14, 2), src(0, 14, 0, 0, 0, 0), src(0, 3, 0, 0, 0, 0), Z); /* t14.y = d */
                    I(4, TMP(14, 4), src(0, 14, 1, 1, 1, 1), src(2, c + 4, 1, 1, 1, 1), src(2, c + 4, 2, 2, 2, 2));
                    I(4, TMP(14, 4), src(0, 14, 0, 0, 0, 0), src(2, c + 4, 0, 0, 0, 0), src(0, 14, 2, 2, 2, 2));
                    I(19 | 64, TMP(14, 8), src(0, 14, 2, 2, 2, 2), Z, Z); /* RCP */
                }
            } else
                atten = 0;
            if (atten && flags >> 1 & 1) {
                I(2, TMP(8, 7), src(2, c, 0, 1, 2, 4), ma, Z);
                I(4, TMP(4, 7), src(0, 8, 0, 1, 2, 4), att, src(0, 4, 0, 1, 2, 4));
            } else if (flags >> 1 & 1)
                I(4, TMP(4, 7), src(2, c, 0, 1, 2, 4), ma, src(0, 4, 0, 1, 2, 4));
            I(1, TMP(3, 2), src(0, 2, 0, 1, 2, 4), L, Z); /* t3.y = N . L */
            I(7, TMP(3, 4), src(0, 3, 1, 1, 1, 1), Z, Z); /* t3.z = max(N . L, 0) */
            I(2, TMP(8, 7), src(2, c + 1, 0, 1, 2, 4), md, Z);
            if (atten)
                I(2, TMP(8, 7), src(0, 8, 0, 1, 2, 4), att, Z);
            I(4, TMP(4, 7), src(0, 8, 0, 1, 2, 4), src(0, 3, 2, 2, 2, 2), src(0, 4, 0, 1, 2, 4));
            if ((lm >> 5 & 1) && (flags >> 2 & 1)) { /* specular: (N . H)^shininess where N . L > 0, H = L + (0, 0, 1) */
                I(3, TMP(7, 7), L, lm >> 2 & 1 ? src(0, 13, 0, 1, 2, 4) : src(2, 18, 0, 1, 2, 4), Z); /* + view */
                I(1, TMP(3, 1), src(0, 7, 0, 1, 2, 4), src(0, 7, 0, 1, 2, 4), Z);
                I(20 | 64, TMP(3, 1), src(0, 3, 0, 0, 0, 0), Z, Z);
                I(2, TMP(7, 7), src(0, 7, 0, 1, 2, 4), src(0, 3, 0, 0, 0, 0), Z);
                I(1, TMP(3, 1), src(0, 2, 0, 1, 2, 4), src(0, 7, 0, 1, 2, 4), Z);
                I(7, TMP(3, 1), src(0, 3, 0, 0, 0, 0), Z, Z);
                I(5 | 64, TMP(3, 1), src(0, 3, 0, 0, 0, 0), Z, src(2, 18, 3, 3, 3, 3)); /* POW */
                I(10, TMP(3, 8), Z, src(0, 3, 1, 1, 1, 1), Z); /* SLT t3.w = 0 < N . L */
                I(2, TMP(3, 1), src(0, 3, 0, 0, 0, 0), src(0, 3, 3, 3, 3, 3), Z);
                I(2, TMP(8, 7), src(2, c + 2, 0, 1, 2, 4), ms, Z);
                if (atten)
                    I(2, TMP(8, 7), src(0, 8, 0, 1, 2, 4), att, Z);
                I(4, TMP(sepspec ? 5 : 4, 7), src(0, 8, 0, 1, 2, 4), src(0, 3, 0, 0, 0, 0), src(0, sepspec ? 5 : 4, 0, 1, 2, 4));
            }
        }
        I(3, OUT(1, 7), src(0, 4, 0, 1, 2, 4), Z, Z); /* colour 0: the sum, the diffuse source's alpha */
        I(3, OUT(1, 8), md, Z, Z);
        if (sepspec)
            I(3, OUT(2, 7), src(0, 5, 0, 1, 2, 4), Z, Z);
    }
    if (secondary && !lit)
        I(3, OUT(2, 15), src(1, 4, 0, 1, 2, 3), src(1, 4, 4, 4, 4, 4), src(1, 4, 4, 4, 4, 4));
    /* The sets units sample: out(2|3 + j) = coordinate x c(200 + t), after colour 1 when that is there. With TCL a set's
     * coordinate is SE_TCL_TEX_PROC_CTL_1 (0x22b4) nibble t: 0-5 vertex set k, 8 the object position, 9 the eye
     * position, 10 the eye normal, 11 its reflection, 12 the normalized eye position, 13 GL's sphere map (s, t, 0, 1);
     * then the texture matrix (MATRIX_SEL_3/4 byte t) when TEX_PROC_CTL_0 (0x22b0) TEXGEN_TEXMAT_t 0+t or TEXMAT_t 8+t
     * (u448, the demos: 101 with 0d sphere map, 09 eye, 08 object; 10 two sets passed through). Constants c210 + 4t the
     * matrix, c234-237 the modelview, c238-240 its inverse transpose, c241 (2, 1/2, 1, 0). Temporaries 9 eye position,
     * 10 normal, 11 the coordinate, 12 scalars, 13 the coordinate through the matrix. */
    const uint32_t Zs = src(0, 0, 4, 4, 4, 4);
    for (unsigned t = 0, j = 0; t < 6; t++)
        if (sets >> t & 1) {
            if (ni + 32 > sizeof code / sizeof code[0])
                return refuse(reason, "R200 vertex program too long");
            unsigned gen = G(0x2080) & 1 ? G(0x22b4) >> (4 * t) & 15 : t;
            uint32_t coord = absent >> t & 1 ? src(0, 0, 4, 4, 4, 5) : src(1, gen ? 6 + gen : 2, 0, 1, 2, 3);
            if (gen > 5) {
                if (gen != 8) { /* t9 = the eye position */
                    for (unsigned k = 0; k < 4; k++)
                        I(1, TMP(9, 1u << k), src(1, 0, 0, 1, 2, 3), src(2, 234 + k, 0, 1, 2, 3), Zs);
                }
                if (gen == 10 || gen == 11 || gen == 13) { /* t10 = the eye normal, normalized under NORMALIZE_NORMALS */
                    for (unsigned k = 0; k < 3; k++)
                        I(1, TMP(10, 1u << k), src(1, 5, 0, 1, 2, 4), src(2, 238 + k, 0, 1, 2, 4), Zs);
                    if (lm >> 3 & 1) {
                        I(1, TMP(12, 1), src(0, 10, 0, 1, 2, 4), src(0, 10, 0, 1, 2, 4), Zs);
                        I(20 | 64, TMP(12, 1), src(0, 12, 0, 0, 0, 0), Zs, Zs); /* RSQ */
                        I(2, TMP(10, 7), src(0, 10, 0, 1, 2, 4), src(0, 12, 0, 0, 0, 0), Zs);
                    }
                }
                if (gen == 8)
                    I(3, TMP(11, 15), src(1, 0, 0, 1, 2, 3), Zs, Zs);
                else if (gen == 9)
                    I(3, TMP(11, 15), src(0, 9, 0, 1, 2, 3), Zs, Zs);
                else if (gen == 10)
                    I(3, TMP(11, 15), src(0, 10, 0, 1, 2, 5), Zs, Zs); /* (n, 1) */
                else { /* u = normalize(eye position); 12 that; 11, 13: r = u - 2 n (n . u) */
                    I(1, TMP(12, 1), src(0, 9, 0, 1, 2, 4), src(0, 9, 0, 1, 2, 4), Zs);
                    I(20 | 64, TMP(12, 1), src(0, 12, 0, 0, 0, 0), Zs, Zs);
                    I(2, TMP(11, 7), src(0, 9, 0, 1, 2, 4), src(0, 12, 0, 0, 0, 0), Zs);
                    I(3, TMP(11, 8), src(0, 0, 5, 5, 5, 5), Zs, Zs); /* w = 1 */
                    if (gen != 12) {
                        I(1, TMP(12, 2), src(0, 10, 0, 1, 2, 4), src(0, 11, 0, 1, 2, 4), Zs); /* t12.y = n . u */
                        I(2, TMP(12, 2), src(0, 12, 1, 1, 1, 1), src(2, 241, 0, 0, 0, 0), Zs); /* 2 (n . u) */
                        I(4, TMP(11, 7), src(0, 10, 0, 1, 2, 4), src(0, 12, 1, 1, 1, 1) | 0xfu << 25, src(0, 11, 0, 1, 2, 4));
                    }
                    if (gen == 13) { /* m = 2 sqrt(rx^2 + ry^2 + (rz + 1)^2); (s, t) = r.xy / m + 1/2 */
                        I(3, TMP(11, 4), src(0, 11, 2, 2, 2, 2), src(2, 241, 2, 2, 2, 2), Zs);
                        I(1, TMP(12, 1), src(0, 11, 0, 1, 2, 4), src(0, 11, 0, 1, 2, 4), Zs);
                        I(20 | 64, TMP(12, 1), src(0, 12, 0, 0, 0, 0), Zs, Zs);
                        I(2, TMP(12, 1), src(0, 12, 0, 0, 0, 0), src(2, 241, 1, 1, 1, 1), Zs);
                        I(4, TMP(11, 3), src(0, 11, 0, 1, 2, 3), src(0, 12, 0, 0, 0, 0), src(2, 241, 1, 1, 1, 1));
                        I(3, TMP(11, 4), Zs, Zs, Zs); /* z = 0 */
                    }
                }
                coord = src(0, 11, 0, 1, 2, 3);
            }
            if (G(0x2080) & 1 && G(0x22b0) >> t & 0x101) {
                for (unsigned k = 0; k < 4; k++) /* DP4 t13.k = coordinate . c(210 + 4t + k) */
                    I(1, TMP(13, 1u << k), coord, src(2, 210 + 4 * t + k, 0, 1, 2, 3), Zs);
                coord = src(0, 13, 0, 1, 2, 3);
            }
            I(2, OUT((col1 ? 3u : 2u) + j++, 15), coord, src(2, 200 + t, 0, 1, 2, 3), Zs);
        }
    if (fog) {
        uint32_t t0 = src(0, 0, 0, 0, 0, 0), zero = src(0, 0, 4, 4, 4, 4);
        code[ni][0] = 1 | 1u << 20; /* DP4 t0.x = in0 . c5: the eye z */
        code[ni][1] = src(1, 0, 0, 1, 2, 3);
        code[ni][2] = src(2, 5, 0, 1, 2, 3);
        code[ni++][3] = zero;
        code[ni][0] = (fog == 2 ? 2 : 7) | 1u << 20; /* exp2: MUL t0.x = z * z; else MAX t0.x = z, -z */
        code[ni][1] = t0;
        code[ni][2] = fog == 2 ? t0 : t0 | 0xfu << 25;
        code[ni++][3] = zero;
        if (fog == 3) { /* MAD out2.w = t0.x * c6.z + c6.y */
            code[ni][0] = 4 | 2u << 8 | 2u << 13 | 8u << 20;
            code[ni][1] = t0;
            code[ni][2] = src(2, 6, 2, 2, 2, 2);
            code[ni++][3] = src(2, 6, 1, 1, 1, 1);
        } else { /* MUL t0.x = t0.x * c6.z; EXP_BASEE_FF out2.w = e^t0.x (math engine: the operand is the third word) */
            code[ni][0] = 2 | 1u << 20;
            code[ni][1] = t0;
            code[ni][2] = src(2, 6, 2, 2, 2, 2);
            code[ni++][3] = zero;
            code[ni][0] = 3 | 64 | 2u << 8 | 2u << 13 | 8u << 20;
            code[ni][1] = code[ni][2] = zero;
            code[ni++][3] = t0;
        }
    } else if (discrete_fog) {
        I(3, OUT(2, 8), src(1, 3, 0, 0, 0, 0), Zs, Zs);
    }
    if (fog || discrete_fog) {
        uint32_t fc = G(0x1c18);
        w(r, 0x4bc0, 1);
        for (unsigned c = 0; c < 3; c++) /* FG_FOG_COLOR_R, G, B: ten bits */
            w(r, 0x4bc8 + 4 * c, ((fc >> (16 - 8 * c) & 255) * 1023 + 127) / 255);
        w(r, 0x401c, 1); /* GB_SELECT: the fog input is colour 1's alpha */
        w(r, 0x4294, bits(-1));
        w(r, 0x4298, bits(1));
    }
    } /* fixed function */
    put(r, 0x22d0, posend << 10 | (ni - 1) << 20);
    put(r, 0x22d8, 0);
    put(r, 0x22dc, 0);
    put(r, 0x2200, 0);
    for (unsigned i = 0; i < ni; i++)
        for (unsigned c = 0; c < 4; c++)
            put(r, 0x2208, code[i][c]);
    put(r, 0x2200, 512);
    if (vp) { /* the program's parameters */
        uint32_t count = G(0x22d4) >> 16 & 0x3ff;
        if (count > 200)
            return refuse(reason, "R200 vertex program parameters past c200");
        for (unsigned k = 0; k < count; k++)
            for (unsigned c = 0; c < 4; c++) {
                uint32_t word;
                memcpy(&word, &r->vector[k][c], 4);
                put(r, 0x2208, word);
            }
    } else { /* fixed function */
    for (unsigned k = 0; k < 4; k++)
        for (unsigned c = 0; c < 4; c++)
            put(r, 0x2208, bits(m[k][c]));
    put(r, 0x2208, bits(sx));
    put(r, 0x2208, bits(sy));
    put(r, 0x2208, bits(1));
    put(r, 0x2208, bits(1));
    for (unsigned c = 0; c < 4; c++) /* c5: the modelview's third row */
        put(r, 0x2208, bits(fog ? r->vector[eye + 2][c] : 0));
    for (unsigned c = 0; c < 4; c++) /* c6: the fog parameters */
        /* Jaguar on R100 uploads +1 for linear fog from 0 to 1 at negative eye z. This path uses |z|. */
        put(r, 0x2208, bits(r->vector[0x5d][c]) ^ (r->r100_fog && fog == 3 && c == 2 ? 0x80000000u : 0));
    if (lit) {
        float view[4] = {0, 0, 1, 0};
        memcpy(&view[3], &r->scalar[back], 4);
        unsigned mat = back ? 0xb4 : 0xb0;
        const float *v[12] = {r->vector[eye], r->vector[eye + 1], r->vector[eye + 2], r->vector[imv], r->vector[imv + 1],
                              r->vector[imv + 2], r->vector[0x5c], r->vector[mat], r->vector[mat + 1], r->vector[mat + 2],
                              r->vector[mat + 3], view};
        for (unsigned k = 0; k < 12; k++)
            for (unsigned c = 0; c < 4; c++)
                put(r, 0x2208, bits(v[k][c]));
        for (unsigned i = 0; i < 8; i++)
            if (G(0x2270 + 4 * (i / 2)) >> (16 * (i & 1)) & 1)
                for (unsigned k = 0; k < 5; k++) /* ambient, diffuse, specular, position, attenuation */
                    for (unsigned c = 0; c < 4; c++)
                        put(r, 0x2208, bits(r->vector[(k < 4 ? 0x28 + 8 * k : 0x50) + i][c]));
    }
    } /* fixed function */
    /* User clip planes: SE_TCL_UCP_VERT_BLEND_CTL (0x22c0) UCP_ENABLE_0-5 in bits 2-7, the planes at vectors 0x60+ as
     * glClipPlane keeps them, in eye space (u404: its arguments under an identity modelview). The R300's are in clip
     * space, PVS vectors 1024+: plane x MODELVIEW_0 (MATRIX_SEL_0 7:0) x MODELPROJECT_0^-1. Only with TCL. */
    unsigned ucp = G(0x2080) & 1 ? G(0x22c0) >> 2 & 63 : 0;
    if (ucp && vp)
        return refuse(reason, "R200 vertex program with clip planes not translated");
    if (ucp) {
        uint32_t mv = 0x80 + 4 * (G(0x2230) & 0xff);
        double inv[4][4];
        if (mv + 4 > VECTORS || !invert(m, inv))
            return refuse(reason, "R200 clip plane without its matrices");
        put(r, 0x2200, 1024);
        for (unsigned p = 0; p < 6; p++) {
            double o[4] = {0, 0, 0, 0}; /* the plane in object space */
            for (int j = 0; j < 4; j++)
                for (int k = 0; k < 4; k++)
                    o[j] += (double)r->vector[0x60 + p][k] * (double)r->vector[mv + k][j];
            for (int j = 0; j < 4; j++) {
                double c = 0;
                for (int k = 0; k < 4; k++)
                    c += o[k] * inv[k][j];
                put(r, 0x2208, bits((float)c));
            }
        }
        w(r, 0x221c, ucp);
    }
    put(r, 0x2200, 512 + 200);
    for (unsigned t = 0; t < 6; t++) {
        put(r, 0x2208, bits(sxs[t]));
        put(r, 0x2208, bits(sys[t]));
        put(r, 0x2208, bits(1));
        put(r, 0x2208, bits(1));
    }
    if ((G(0x2080) & 1) && !vp) { /* texture coordinate generation (above): c210-241 */
        put(r, 0x2200, 512 + 210);
        for (unsigned t = 0; t < 6; t++) {
            uint32_t at = 0x80 + 4 * (G(t < 4 ? 0x223c : 0x2240) >> (8 * (t & 3)) & 0xff);
            for (unsigned k = 0; k < 4; k++)
                for (unsigned c = 0; c < 4; c++)
                    put(r, 0x2208, bits(at + 4 <= VECTORS ? r->vector[at + k][c] : k == c));
        }
        for (unsigned k = 0; k < 7; k++)
            for (unsigned c = 0; c < 4; c++)
                put(r, 0x2208, bits(k < 4 ? (eye + 4 <= VECTORS ? r->vector[eye + k][c] : k == c)
                                          : (imv + 4 <= VECTORS ? r->vector[imv + k - 4][c] : k - 4 == c)));
        const float c241[4] = {2, 0.5f, 1, 0};
        for (unsigned c = 0; c < 4; c++)
            put(r, 0x2208, bits(c241[c]));
    }
    /* VAP output and rasterizer: position, colour 0, texture set 0 (four components); RS instruction 0 routes the
     * colour (RS_IP_0, RGBA) into temporary 0 and texture coordinate 0 (RS_IP_1, XYZW) into temporary 1. */
    /* Phase 2: one four-component VAP output per sampled set; RS interpolator 1 + j (RS_IP_1 + j: pointer 4j, x y z w)
     * into temporary 2 + set (instruction j); the colour (RS_IP_0) into temporary 0 by instruction 0. */
    unsigned nset = 0, f1o = 0;
    for (unsigned t = 0; t < 6; t++)
        if (sets >> t & 1) {
            f1o |= 4u << (3 * nset);
            w(r, 0x4314 + 4 * nset, 4 * nset | 0u << 13 | 1u << 16 | 2u << 19 | 3u << 22);
            w(r, 0x4330 + 4 * nset, (1 + nset) | 1u << 3 | (2 + t) << 6 | (nset ? 0 : 0u << 11 | 1u << 14 | 0u << 17));
            nset++;
        }
    if (!nset)
        w(r, 0x4330, 0u << 11 | 1u << 14 | 0u << 17);
    w(r, 0x2090, 1 | 2 | (col1 ? 4u : 0) | psize << 16); /* PT_SIZE_PRESENT: the size follows the position */
    if (psize)
        w(r, 0x4230, 0xffffu << 16); /* GA_POINT_MINMAX: the program's size as it is */
    w(r, 0x2094, f1o);
    unsigned rs = nset ? nset : 1;
    if (secondary) {
        if (!col1)
            return refuse(reason, "R200 vertex program has no secondary colour output");
        w(r, 0x432c, 1u << 6); /* RS_IP_7: colour pointer 1, format RGBA */
        w(r, 0x4330 + 4 * rs++, 7u << 11 | 1u << 14 | 1u << 17); /* route to T1 */
    }
    w(r, 0x4300, (secondary ? 2u : 1u) << 7 | 4 * nset);
    w(r, 0x4304, rs - 1);
    w(r, 0x4310, 0);
    *r300_reg = r->reg;
    *r300_state = r->st;
    r->done_gen = r->gen;
    r->done_key = key;
    return 1;
#undef G
}
/* ATI's 2D driver emits RECT_LIST copies both with and without ST_DENORMALIZED.
 * Only infer missing units for a complete one-to-one XY/ST copy of a pitched texture.
 * Normalized ST, repeated textures, projected geometry and explicit scaling stay intact. */
void optics_r200_rect_copy(const uint32_t *reg, uint32_t *p, unsigned words) {
    if (words != 13 || (p[0] & 0xffff003f) != 0x30038 || reg[0x20b0 / 4] != 0x100 ||
        (reg[0x2080 / 4] & 5) || reg[0x2088 / 4] || reg[0x208c / 4] != 2)
        return;
    unsigned pp = reg[0x1c38 / 4], mask = pp >> 4 & 63;
    if (!mask || (mask & (mask - 1)) || (pp & (1u << 19)))
        return;
    unsigned n = __builtin_ctz(mask), tf = tx(reg, n, TX_FORMAT), size = tx(reg, n, TX_SIZE);
    if ((tf & 0x0f000080) != 0x80 || (tx(reg, n, TX_FILTER) & 0x3f800000) != 0x11000000)
        return;
    for (unsigned axis = 0; axis < 2; axis++) {
        float len = 1 + ((size >> (16 * axis)) & 2047);
        float origin = flt(p[5 + axis]);
        if (flt(p[7 + axis]) != 0 || flt(p[3 + axis]) != (axis ? 0 : len) ||
            flt(p[11 + axis]) != (axis ? len : 0) || flt(p[1 + axis]) - origin != (axis ? 0 : len) ||
            flt(p[9 + axis]) - origin != (axis ? len : 0))
            return;
    }
    p[3] = p[12] = bits(1);
}
unsigned optics_r200_primitive(uint32_t *payload, unsigned words) {
    uint32_t vf = payload[0], count = vf >> 16;
    if (((vf & 15) != 10 && (vf & 15) != 8) || (vf >> 4 & 3) != 3 || !count || count % 3 || (words - 1) % count)
        return words;
    unsigned size = (words - 1) / count, lines = count / 3;
    if ((vf & 15) == 8) {
        for (unsigned q = lines; q-- > 0;) { /* from the last one: a quad ends past its rectangle */
            uint32_t *in = payload + 1 + 3 * q * size, *out = payload + 1 + 4 * q * size;
            memmove(out, in, 3 * size * sizeof *in);
            for (unsigned k = 0; k < size; k++) { /* the fourth corner: 0 + 2 - 1, exact where two of them agree */
                float f[3];
                memcpy(f, (uint32_t[3]){out[k], out[size + k], out[2 * size + k]}, sizeof f);
                float sum = f[0] + f[2] - f[1];
                if (out[k] == out[size + k])
                    out[3 * size + k] = out[2 * size + k];
                else if (out[size + k] == out[2 * size + k])
                    out[3 * size + k] = out[k];
                else
                    memcpy(&out[3 * size + k], &sum, 4);
            }
        }
        payload[0] = (vf & 0xfff0) | 13 | (4 * lines) << 16;
        return 1 + 4 * lines * size;
    }
    for (unsigned l = 1; l < lines; l++)
        memmove(payload + 1 + 2 * l * size, payload + 1 + 3 * l * size, 2 * size * sizeof *payload);
    payload[0] = (vf & 0xfff0) | 2 | (2 * lines) << 16;
    return 1 + 2 * lines * size;
}
