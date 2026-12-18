/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The R200 translator (src/optics/r200.c) on the state Tiger 10.4.11's Radeon 9000 driver programs for a Quartz
 * Extreme quad (the first refused draw of R69, claude-xfer/u353/reg-R69.log.gz), built by the R300 builder: target,
 * clip, texture, alpha test, blending, programs, and the quad's window positions and texture coordinates. */
#include "draw.h"
#include "r200.h"
#include "pixel.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static uint32_t reg[0x10000 / 4];
static uint8_t vertices[4 * 48];
static uint32_t be(float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24;
}
static int fetch(void *ctx, uint64_t gpu, void *out, size_t n) {
    (void)ctx;
    if (gpu < 0x18042280u || gpu - 0x18042280u + n > sizeof vertices)
        return 0;
    memcpy(out, vertices + (gpu - 0x18042280u), n);
    return 1;
}
static bool dot_texel(void *ctx, unsigned unit, unsigned op, const float coord[4], float out[4]) {
    (void)coord;
    assert(unit == 0 && op == 3);
    memcpy(out, ctx, 4 * sizeof(float));
    return true;
}
static bool lerp_texel(void *ctx, unsigned unit, unsigned op, const float coord[4], float out[4]) {
    (void)op;
    (void)coord;
    const float (*sample)[4] = ctx;
    assert(unit < 2);
    memcpy(out, sample[unit], 4 * sizeof(float));
    return true;
}
static bool coord_texel(void *ctx, unsigned unit, unsigned op, const float coord[4], float out[4]) {
    (void)ctx;
    (void)op;
    out[0] = 0.5f * coord[0] + 0.25f * (float)unit;
    out[1] = 0.5f * coord[1];
    out[2] = 0.125f * (float)unit;
    out[3] = 1;
    return true;
}
static void quad(void) {
    static const float at[4][2] = {{100, 50}, {356, 50}, {356, 306}, {100, 306}},
                       st[4][2] = {{0, 0}, {256, 0}, {256, 256}, {0, 256}};
    for (int v = 0; v < 4; v++) {
        float f[12] = {at[v][0], at[v][1], 0, 1, 1, 0.5f, 0.25f, 1, st[v][0], st[v][1], 0, 1};
        for (int c = 0; c < 12; c++) {
            uint32_t x = be(f[c]);
            memcpy(vertices + 48 * v + 4 * c, &x, 4);
        }
    }
}
int main(void) {
    { /* the 9000 driver's stencil clear (u758zzn1): three corners and an unused fourth -> the whole rectangle, once */
        static float q[4][OPTICS_DRAW_INPUTS][4] = {{{0, 0, 1, 1}}, {{0, 128, 1, 1}}, {{128, 0, 1, 1}}, {{128, -128, 1, 1}}};
        static OpticsDraw c;
        c.vertex = q;
        c.vertices = 4;
        c.vte = 0x43f; /* with the viewport (TCL): left alone */
        optics_draw_r200_rect(&c, 0x0004013d);
        assert(q[2][0][1] == 0 && q[3][0][1] == -128);
        c.vte = 0x300;
        optics_draw_r200_rect(&c, 0x0004013d);
        assert(q[2][0][0] == 128 && q[2][0][1] == 128 && q[2][0][2] == 1 && q[3][0][0] == 128 && q[3][0][1] == 0);
        optics_draw_r200_rect(&c, 0x0004013d);
        assert(q[2][0][1] == 128 && q[3][0][1] == 0);
        /* the OpenGL driver's depth clear inside a scissor (Quake 3's HUD models, b6-126i): VTE 0x400, W0_FMT alone */
        static float h[4][OPTICS_DRAW_INPUTS][4] = {{{10, 20, 1, 1}}, {{10, 96, 1, 1}}, {{86, 20, 1, 1}}, {{86, -56, 1, 1}}};
        c.vertex = h;
        c.vte = 0x400;
        optics_draw_r200_rect(&c, 0x0004013d);
        assert(h[2][0][0] == 86 && h[2][0][1] == 96 && h[3][0][0] == 86 && h[3][0][1] == 20);
        static float g[4][OPTICS_DRAW_INPUTS][4] = {{{10, 20, 1, 1}}, {{10, 96, 1, 2}}, {{86, 20, 1, 1}}, {{86, -56, 1, 1}}};
        c.vertex = g; /* corners of different W: a perspective quad, left alone */
        optics_draw_r200_rect(&c, 0x0004013d);
        assert(g[2][0][1] == 20 && g[3][0][1] == -56);
    }
    { /* the same quad as the driver sends it: its R200 state (u758zzn1 reg-R.log line 4944) and IMMD_2 packet - the
       * vertices a raw snapshot, decoded by the completion; the window corners after it */
        static const uint32_t clear[][2] = {
            {0x1c18, 0x08000000}, {0x1c24, 0x00a64000}, {0x1c28, 0x00080080}, {0x1c2c, 0x92227002}, {0x1c30,
            0x00ffffff}, {0x1c38, 0x00001000}, {0x1c3c, 0x00001882}, {0x1c40, 0x00a54000}, {0x1c44, 0x007f007f},
            {0x1c48, 0x00080080}, {0x1c4c, 0x1800aade}, {0x1c50, 0x00000002}, {0x1c5c, 0x0034600c}, {0x1c74,
            0x0034700c}, {0x1c8c, 0x0043700c}, {0x1ccc, 0xffffffff}, {0x1cd0, 0xffffffff}, {0x1d7c, 0xffff0080},
            {0x1d98, 0x3f800000}, {0x1d9c, 0x42800000}, {0x1da0, 0x3f800000}, {0x1da4, 0x42800000}, {0x1da8,
            0x3f000000}, {0x1dac, 0x3f000000}, {0x1db8, 0x00000010}, {0x2080, 0x00240000}, {0x2084, 0x0004013d},
            {0x2088, 0x00001801}, {0x2090, 0x00001903}, {0x20b0, 0x00000300}, {0x20c0, 0x00008005}, {0x20c4,
            0x14041404}, {0x20c8, 0x18066280}, {0x20cc, 0x18066290}, {0x20d0, 0x14041404}, {0x20d4, 0x180662a0},
            {0x20d8, 0x180662b0}, {0x20dc, 0x00001404}, {0x20e0, 0x180662c0}, {0x20e4, 0x18066280}, {0x210c,
            0x00ffffff}, {0x2140, 0x00000002}, {0x2150, 0x02030003}, {0x2154, 0x07030603}, {0x2158, 0x00002803},
            {0x2180, 0x00015555}, {0x2200, 0x000100a4}, {0x2204, 0x3f800000}, {0x2208, 0x00010080}, {0x220c,
            0x3f800000}, {0x2230, 0x13100d0a}, {0x2234, 0x120f0c09}, {0x2238, 0x110e0b08}, {0x223c, 0x03020100},
            {0x2240, 0x00000504}, {0x2250, 0x00000001}, {0x2258, 0x00000302}, {0x225c, 0x09080706}, {0x2260,
            0x00000b0a}, {0x2268, 0x00007140}, {0x226c, 0x30003000}, {0x22c0, 0x10000000}, {0x22c4, 0x00010000},
            {0x2c1c, 0x02000005}, {0x2c3c, 0x00000017}, {0x2c5c, 0x00000027}, {0x2c7c, 0x00000037}, {0x2c9c,
            0x00000047}, {0x2cbc, 0x00000057}, {0x2f00, 0x00001000}, {0x2f04, 0x00011000}, {0x2f08, 0x00001000},
            {0x2f0c, 0x00011000}, {0x2f80, 0x00002800}, {0x2f84, 0x00010000}, {0x2f88, 0x00002800}, {0x2f8c,
            0x00010000}, {0x3218, 0xffffffff}, {0x321c, 0x21210000}, {0x3220, 0x21210000}, {0x3254, 0x00000005},
            {0x3258, 0x00000300}, {0x325c, 0x0000000f}};
        static uint32_t r2[0x10000 / 4];
        for (size_t i = 0; i < sizeof clear / sizeof clear[0]; i++)
            r2[clear[i][0] / 4] = clear[i][1];
        uint32_t pay[29] = {0x0004013d};
        static const uint32_t xy[4][2] = {{0, 0}, {0, 0x43000000}, {0x43000000, 0}, {0x43000000, 0xc3000000}};
        for (int k = 0; k < 4; k++) {
            uint32_t *w = pay + 1 + 7 * k;
            w[0] = xy[k][0], w[1] = xy[k][1], w[2] = 0x3f800000, w[3] = 0x3e9a9a9b, w[4] = 0x3e4ccccd, w[5] = 0x3dd0d0d1;
            w[6] = 0x3f800000;
        }
        OpticsR200 *t = optics_r200_create();
        const uint32_t *t3;
        const struct OpticsR300State *tst;
        const char *why = "";
        static OpticsDraw q;
        static OpticsVertexOut out[4];
        assert(optics_r200_translate(t, r2, 0x35, &t3, &tst, &why) && optics_draw_build(&q, t3, tst, 0x35, pay, 29, NULL, NULL, NULL, &why));
        assert(q.raw_vertex && !q.vertex);
        optics_draw_r200_rect(&q, pay[0]);
        assert(!q.raw_vertex && q.vertex && optics_draw_vertices(&q, out, &why));
        assert(out[2].window[0] == 128 && out[2].window[1] == 128 && out[3].window[0] == 128 && out[3].window[1] == 0);
        optics_draw_free(&q);
        /* ... with W0 (SE_VTX_FMT_0 1) in a triangle: VTE 0x300 has no W0_FMT, so W0 is 1/W and the window w W, for
         * perspective-correct interpolation (Carmageddon 2 on RAVE, owner 9.12); SE_VAP_CNTL FORCE_W_TO_ONE drops it */
        uint32_t tri[1 + 3 * 8] = {0x00030134};
        for (int k = 0; k < 3; k++) {
            uint32_t *w = tri + 1 + 8 * k;
            w[0] = xy[k][0], w[1] = xy[k][1], w[2] = 0x3f800000, w[3] = 0x3e800000; /* 1/W = 0.25 */
            w[4] = w[5] = w[6] = w[7] = 0x3f800000;
        }
        r2[0x2088 / 4] = 0x00001803;
        for (unsigned force = 0; force < 2; force++) {
            r2[0x2080 / 4] = 0x00240000 | force << 16;
            assert(optics_r200_translate(t, r2, 0x35, &t3, &tst, &why) &&
                   optics_draw_build(&q, t3, tst, 0x35, tri, 25, NULL, NULL, NULL, &why));
            assert(optics_draw_vertices(&q, out, &why) && out[1].window[1] == 128 && out[1].window[3] == (force ? 1 : 4));
            optics_draw_free(&q);
        }
        /* OS 9 RAVE, 9000: inline XYZ, fog, BGRA. Keep z constant to rule out a depth shortcut. */
        r2[0x2080 / 4] = 0x00240000;
        r2[0x2088 / 4] = 0x1901;
        r2[0x1c18 / 4] = 0x080000ff;
        tri[0] = 0x00030034;
        for (unsigned k = 0; k < 3; k++) {
            tri[4 + 8 * k] = (uint32_t[]){0x3f600000, 0x3f200000, 0x3e000000}[k];
            tri[5 + 8 * k] = tri[6 + 8 * k] = 0;
        }
        for (unsigned on = 0; on < 3; on++) {
            r2[0x1c38 / 4] = 0x01001000 | (on & 1) << 22;
            assert(optics_r200_translate(t, r2, 0x35, &t3, &tst, &why) &&
                   optics_draw_build(&q, t3, tst, 0x35, tri, 25, NULL, NULL, NULL, &why));
            assert(q.fog == (on & 1));
            if (q.fog) {
                assert(q.fog_select == 1 && q.fog_output == 2 && q.fog_scale == -1 && q.fog_offset == 1);
                assert(q.fog_color[0] == 0 && q.fog_color[1] == 0 && q.fog_color[2] == 1);
                static PtR2ShaderIO io;
                PtR2ShaderError e;
                memcpy(io.constant, q.pvs_constant, sizeof io.constant);
                for (unsigned k = 0; k < 3; k++) {
                    optics_draw_input(&q, k, io.input);
                    assert(pt_r2_shader_execute(q.pvs, &q.vi, &io, NULL, NULL, &e) == PT_R2_SHADER_OK);
                    assert(io.output[q.fog_output][3] == ((float[]){0.875f, 0.625f, 0.125f})[k]);
                }
            }
            optics_draw_free(&q);
        }
        optics_r200_destroy(t);
    }
    { /* Terminus' HUD box on the 9000 (b6-072a, a refused draw a frame): a quad of window positions (VTE 0x400, no
       * viewport), diffuse black, unit 0 on (diffuse x texel 0) and no texture set in the vertex - drawn, the missing
       * set reading (0, 0, 0, 1). Its R200 state as the register log has it. */
        static const uint32_t hud[][2] = {
            {0x1c14, 0x00000500}, {0x1c18, 0x06000000}, {0x1c20, 0x21210000}, {0x1c24, 0x8bace000},
            {0x1c28, 0x00000280}, {0x1c2c, 0xf0000070}, {0x1c30, 0xffffffff}, {0x1c38, 0x00801010},
            {0x1c3c, 0x00000d16}, {0x1c40, 0x8bb65000}, {0x1c44, 0x01df027f}, {0x1c48, 0x00010280},
            {0x1c4c, 0x990055df}, {0x1c50, 0x0000000a}, {0x1c58, 0x00006803}, {0x1c5c, 0x8ba9900c},
            {0x1c70, 0x01000000}, {0x1c80, 0xffffffff}, {0x1ccc, 0xffffffff}, {0x1cd0, 0xdfffffff},
            {0x1d7c, 0xff000000}, {0x1d80, 0x00000c00}, {0x1d98, 0x425bfd2f}, {0x1d9c, 0x440b4000},
            {0x1da0, 0xc21ffdf4}, {0x1da4, 0x43d30000}, {0x1da8, 0x3f000000}, {0x1dac, 0x3f000000},
            {0x2080, 0x00240000}, {0x2084, 0x0004003d}, {0x2088, 0x00001803}, {0x2090, 0x00001803},
            {0x20b0, 0x00000400}, {0x20c0, 0x00008001}, {0x210c, 0x00ffffff}, {0x2140, 0x00000002},
            {0x2180, 0x00015555}, {0x2200, 0x0001005e}, {0x2208, 0x00010080}, {0x220c, 0x3f800000},
            {0x2230, 0x13100d0a}, {0x2234, 0x120f0c09}, {0x2238, 0x110e0b08}, {0x223c, 0x03020100},
            {0x2240, 0x00000504}, {0x2250, 0x00000001}, {0x2258, 0x00000302}, {0x225c, 0x09080706},
            {0x2260, 0x00000b0a}, {0x226c, 0xffff1111}, {0x22b4, 0x00000010}, {0x22c0, 0x10000000},
            {0x22c4, 0x00010000}, {0x2c08, 0x00030000}, {0x2f00, 0x00000144}, {0x2f04, 0x00011000},
            {0x2f08, 0x00100004}, {0x2f0c, 0x00011000}, {0x321c, 0x21210000}, {0x3220, 0x21210000},
            {0x3254, 0x00000005}, {0x3258, 0x00000f00}, {0x325c, 0x0000000f}};
        static uint32_t r2[0x10000 / 4];
        for (size_t i = 0; i < sizeof hud / sizeof hud[0]; i++)
            r2[hud[i][0] / 4] = hud[i][1];
        uint32_t pay[33] = {0x0004003d};
        static const uint32_t xy[4][2] = {{0x43fb0000, 0x43bf0000}, {0x44190000, 0x43bf0000}, {0x43fb0000, 0x43e70000},
                                          {0x44190000, 0x43e70000}}; /* 502/612, 382/462 */
        for (int k = 0; k < 4; k++) {
            uint32_t *w = pay + 1 + 8 * k;
            w[0] = xy[k][0], w[1] = xy[k][1], w[2] = w[3] = w[7] = 0x3f800000, w[4] = w[5] = w[6] = 0;
        }
        OpticsR200 *t = optics_r200_create();
        const uint32_t *t3;
        const struct OpticsR300State *tst;
        const char *why = "";
        static OpticsDraw q;
        static OpticsVertexOut out[4];
        if (!optics_r200_translate(t, r2, 0x35, &t3, &tst, &why) ||
            !optics_draw_build(&q, t3, tst, 0x35, pay, 33, NULL, NULL, NULL, &why)) {
            fprintf(stderr, "HUD box: %s\n", why);
            assert(0);
        }
        assert(optics_draw_vertices(&q, out, &why) && out[3].window[0] == 612 && out[3].window[1] == 462);
        int st = 0; /* a varying (0, 0, 0, 1) besides the colour: the texture set */
        for (unsigned k = 0; k < q.varyings; k++)
            st += out[3].varying[k][0] == 0 && out[3].varying[k][1] == 0 && out[3].varying[k][2] == 0 && out[3].varying[k][3] == 1;
        assert(q.varyings == 2 && st == 2);
        optics_draw_free(&q);
        optics_r200_destroy(t);
    }
    /* R69's first "r200" line (refused draw 1) */
    static const uint32_t state[][2] = {
            {0x1c14, 0x00000500}, {0x1c18, 0x08000000}, {0x1c34, 0xffffffff}, {0x1c38, 0x00801010}, {0x1c3c, 0x00001801},
            {0x1c40, 0x00300000}, {0x1c44, 0x02ff03ff}, {0x1c48, 0x00090400}, {0x1c4c, 0x1800aadf}, {0x1c50, 0x0554000a},
            {0x1c54, 0x11000000}, {0x1c58, 0x000000c6}, {0x1c5c, 0x00600000}, {0x1c68, 0xffffffff}, {0x1d04, 0x00ff00ff},
            {0x1d08, 0x000003e0}, {0x1d84, 0xffffffff}, {0x1d98, 0x44000000}, {0x1d9c, 0x44000000}, {0x1da0, 0xc3c00000},
            {0x1da4, 0x43c00000}, {0x1da8, 0x3f000000}, {0x1dac, 0x3f000000}, {0x2080, 0x00240001}, {0x2084, 0x00040fed}, {0x2088, 0x00001803},
            {0x208c, 0x00000004}, {0x20b0, 0x0000143f}, {0x20c0, 0x00008003}, {0x20c4, 0x0c040c04}, {0x20c8, 0x18042280},
            {0x20cc, 0x18042290}, {0x20d0, 0x00000c04}, {0x20d4, 0x180422a0}, {0x2140, 0x00000002}, {0x2238, 0x110e0b08},
            {0x2c08, 0xff430400}, {0x2f00, 0x00000144}, {0x2f04, 0x00011000}, {0x2f08, 0x00000104}, {0x2f0c, 0x00011000},
            {0x3218, 0xffffffff}, {0x321c, 0x27210000}, {0x3220, 0x27210000}};
    for (unsigned i = 0; i < sizeof state / sizeof state[0]; i++)
        reg[state[i][0] / 4] = state[i][1];
    OpticsR200 *r = optics_r200_create();
    assert(r);
    /* the orthographic projection at vector 0xa0, as the driver uploads it (stride 1) */
    static const float ortho[16] = {2.0f / 1024, 0, 0, -1, 0, -2.0f / 768, 0, 1, 0, 0, -1, 0, 0, 0, 0, 1};
    optics_r200_write(r, 0x2200, 0x000100a0);
    for (int i = 0; i < 16; i++) {
        uint32_t v;
        memcpy(&v, &ortho[i], 4);
        optics_r200_write(r, 0x2204, v);
    }
    quad();
    const uint32_t *r3;
    const struct OpticsR300State *st;
    const char *why = "";
    int ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
    if (!ok)
        fprintf(stderr, "translate: %s\n", why);
    assert(ok);
    OpticsAos aos = {0};
    aos.count = 3;
    for (int k = 0; k < 3; k++) {
        aos.array[k].components = 4;
        aos.array[k].stride = 12;
        aos.array[k].offset = 0x18042280u + 16u * k;
    }
    uint32_t payload[1] = {5 | 2u << 4 | 4u << 16}; /* triangle fan, vertex list, 4 vertices */
    OpticsDraw d;
    ok = optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
    if (!ok)
        fprintf(stderr, "build: %s\n", why);
    assert(ok);
    assert(d.cb_offset == 0x300000 && d.cb_pitch == 1024 && d.cb_format == 6 && d.width == 1024 && d.height == 768);
    { /* polygon offset (Quake 3's marks on the 9000): SE_CNTL ZBIAS_ENABLE_TRI and glPolygonOffset(-1, -2) as the
       * registers hold it - the factor, and the units in depth of 0 to 1 (16-bit Z here: / 0xffff) */
        const float factor = -1, constant = -2.0f / 65535;
        const uint32_t keep[3] = {reg[0x1c4c / 4], reg[0x1db0 / 4], reg[0x1db4 / 4]};
        reg[0x1c4c / 4] |= 1u << 18;
        memcpy(&reg[0x1db0 / 4], &factor, 4);
        memcpy(&reg[0x1db4 / 4], &constant, 4);
        OpticsDraw z;
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why) &&
             optics_draw_build(&z, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        assert(ok && fabsf(z.depth_slope + 1) < 1e-6f && fabsf(z.depth_bias + 2) < 1e-3f);
        optics_draw_free(&z);
        reg[0x1c4c / 4] = keep[0], reg[0x1db0 / 4] = keep[1], reg[0x1db4 / 4] = keep[2];
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why) &&
             optics_draw_build(&z, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        assert(ok && z.depth_slope == 0 && z.depth_bias == 0); /* and off again */
        optics_draw_free(&z);
    }
    { /* ATI's RAVE on Mac OS 9 (u738): window coordinates, VTX_XY_FMT and VTX_Z_FMT with the identity viewport. The
       * viewport says nothing about the buffer: its height is the clip rectangle's, 480 rows, not one. */
        static const uint32_t rave[][2] = {{0x20b0, 0x0000033f}, {0x1d98, 0x3f800000}, {0x1d9c, 0},
                                           {0x1da0, 0x3f800000}, {0x1da4, 0},          {0x1da8, 0x3f800000},
                                           {0x1dac, 0},          {0x1c44, 0x01df027f}};
        uint32_t kept[8];
        for (unsigned i = 0; i < 8; i++) {
            kept[i] = reg[rave[i][0] / 4];
            reg[rave[i][0] / 4] = rave[i][1];
        }
        OpticsDraw w;
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why) &&
             optics_draw_build(&w, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "window coordinates: %s\n", why);
        assert(ok && w.width == 1024 && w.height == 480 && w.scissor[2] == 640 && w.scissor[3] == 480);
        reg[0x1da0 / 4] = 0x43700000; /* a viewport of 240 + 240 rows under the same format still ends the surface */
        reg[0x1da4 / 4] = 0x43700000;
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why) &&
             optics_draw_build(&w, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        assert(ok && w.height == 480);
        reg[0x1c44 / 4] = 0x02ff027f; /* ... a clip rectangle of 768 rows: 480 from the viewport */
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why) &&
             optics_draw_build(&w, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        assert(ok && w.height == 480);
        for (unsigned i = 0; i < 8; i++)
            reg[rave[i][0] / 4] = kept[i];
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
        assert(ok);
    }
    { /* lighting (u432, the Bump demo's state): the program's colours against OpenGL's sum, one light and two */
        static const float mv[16] = {-2, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, -2.6f, 0, 0, 0, 1}, /* not a rotation: */
                           it[16] = {-0.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, -2.6f, 1}, /* its inverse transpose differs */
                           scene[4] = {0.2f, 0.2f, 0.2f, 1}, mat[4][4] = {{0.05f, 0, 0, 1}, {9, 9, 9, 9}, {9, 9, 9, 9}, {0.35f, 0.33f, 0.3f, 1}},
                           light[2][4][4] = {{{0.1f, 0.1f, 0.1f, 1}, {0.9f, 0.8f, 0.7f, 1}, {0.6f, 0.5f, 0.4f, 1}, {5, 4, -1.6f, 1}},
                                             {{0, 0, 0, 1}, {0.2f, 0.3f, 0.4f, 1}, {0.5f, 0.5f, 0.5f, 1}, {-0.96f, 0, -0.28f, 0}}}, /* behind, its half vector in front */
                           at[4] = {1, 2, 0.5f, 1}, normal[4] = {-0.6f, 0, -0.8f, 0}, colour[4] = {0.5f, 0.25f, 0.75f, 0.6f};
        const float shine = 2, shine1 = 3; /* materials 0 and 1 */
        static const float mat1[4][4] = {{0.02f, 0.04f, 0, 1}, {9, 9, 9, 9}, {9, 9, 9, 9}, {0.2f, 0.25f, 0.3f, 1}};
        uint32_t keep[6] = {reg[0x2088 / 4], reg[0x208c / 4], reg[0x2230 / 4], reg[0x2234 / 4], reg[0x2268 / 4], reg[0x226c / 4]}, v;
        OpticsAos four = {0};
        four.count = 4;
        for (int k = 0; k < 4; k++) {
            four.array[k].components = k == 1 ? 3 : 4;
            four.array[k].stride = 12;
            four.array[k].offset = 0x18042280u;
        }
#define VEC(index, p, n)                                                                                                \
    do {                                                                                                               \
        optics_r200_write(r, 0x2200, 0x00010000 | (index));                                                            \
        for (int q = 0; q < (n); q++)                                                                                  \
            memcpy(&v, &(p)[q], 4), optics_r200_write(r, 0x2204, v);                                                   \
    } while (0)
        VEC(0xa8, mv, 16);
        VEC(0xa4, it, 16);
        VEC(0x5c, scene, 4);
        for (unsigned row = 0; row < 4; row++) {
            VEC(0xb0 + row, mat[row], 4);
            VEC(0xb4 + row, mat1[row], 4);
        }
        for (int l = 0; l < 2; l++)
            for (int k = 0; k < 4; k++)
                VEC(0x28 + 8 * k + l, light[l][k], 4);
        optics_r200_write(r, 0x2208, 0x00010100);
        memcpy(&v, &shine, 4), optics_r200_write(r, 0x220c, v);
        memcpy(&v, &shine1, 4), optics_r200_write(r, 0x220c, v); /* scalar 0x101 */
        uint32_t se = reg[0x1c4c / 4];
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 4, reg[0x2230 / 4] = 0x13100d0a, reg[0x2234 / 4] = 0x120f0c09;
        reg[0x226c / 4] = 0xf22f1221; /* ambient and diffuse follow the vertex colour, emissive and specular the material */
        const uint32_t aosregs[3] = {reg[0x20c0 / 4], reg[0x20c4 / 4], reg[0x20d0 / 4]};
        static const float kqlc[4] = {0.05f, 0.3f, 0.5f, 0}; /* light 0's attenuation, vector 0x50 */
        const float far = 3.4e38f;
        VEC(0x50, kqlc, 4);
        optics_r200_write(r, 0x2208, 0x00080020); /* specular threshold 0x20, range cutoff 0x28 (FLT_MAX, as the driver) */
        optics_r200_write(r, 0x220c, 0), memcpy(&v, &far, 4), optics_r200_write(r, 0x220c, v);
        for (int pass = 0; pass < 9; pass++) { /* one light; a second one behind the surface, which adds nothing; the
                                                * second in front, and the specular sum apart, in colour 1; one light,
                                                * the material already in its colours (PearDemo: no vertex colour); two
                                                * sides with the front culled: back faces, material 1 (VolumeTexture);
                                                * then one light with LOCAL_VIEWER, LIGHT_IN_MODELSPACE, RESCALE_NORMALS */
            int lights = pass == 1 || pass == 2 ? 2 : 1, apart = pass == 2, premult = pass == 3, back = pass == 4;
            int local = pass == 5, model = pass == 6, rescale = pass == 7, atten = pass == 8; /* and attenuation */
            float A[3], S[3], E[3], sh = back ? shine1 : shine;
            for (int k = 0; k < 3; k++)
                A[k] = premult ? 1 : colour[k], S[k] = premult ? 1 : (back ? mat1 : mat)[3][k],
                E[k] = premult ? 0 : (back ? mat1 : mat)[0][k];
            reg[0x1c4c / 4] = back ? (se & ~0x1eu) | 6u : se; /* back faces solid, front culled */
            reg[0x226c / 4] = premult ? 0xf22f0000 : 0xf22f1221, reg[0x2088 / 4] = premult ? 0x43 : 0x1843;
            four.count = premult ? 3 : 4;
            reg[0x20c0 / 4] = 0x8000 | four.count, reg[0x20c4 / 4] = 0x0c030c04, reg[0x20d0 / 4] = 0x0c040c04; /* as four */
            four.array[2].components = 4;
            float flip = apart ? -1.0f : 1.0f, turned[4] = {0.96f, 0, 0.28f, 0};
            if (apart)
                VEC(0x41, turned, 4);
            float want[3], spec[3] = {0, 0, 0}, eye[3], n[3];
            OpticsDraw t;
            static PtR2ShaderIO io;
            PtR2ShaderError e;
            reg[0x2268 / 4] = (apart ? 0x2121 : 0x2161) | (back ? 0x400u : 0) | (local ? 4u : 0) | (model ? 2u : 0) |
                              (rescale ? 0x10u : 0);
            reg[0x2270 / 4] = 0x0f | (atten ? 0x40u : 0) | (lights == 2 ? 0x05u << 16 : 0); /* light 0 local, with
                                                                                                * ambient; light 1 at infinity */
            float nl = 0, el = 0, V[3];
            for (int k = 0; k < 3; k++) {
                eye[k] = model ? at[k] : mv[4 * k] * at[0] + mv[4 * k + 1] * at[1] + mv[4 * k + 2] * at[2] + mv[4 * k + 3] * at[3];
                n[k] = model ? -normal[k] : it[4 * k] * normal[0] + it[4 * k + 1] * normal[1] + it[4 * k + 2] * normal[2]; /* back, model: fed -normal */
                want[k] = E[k] + scene[k] * A[k];
                nl += n[k] * n[k], el += eye[k] * eye[k];
            }
            for (int k = 0; k < 3; k++) {
                if (rescale)
                    n[k] /= sqrtf(nl);
                V[k] = local ? -eye[k] / sqrtf(el) : k == 2; /* towards the eye; at infinity (0, 0, 1) */
            }
            for (int l = 0; l < lights; l++) {
                float L[3], H[3], len = 0, hl = 0, ndl = 0, ndh = 0;
                for (int k = 0; k < 3; k++)
                    L[k] = light[l][3][k] * (l ? flip : 1) - (l ? 0 : eye[k]), len += L[k] * L[k];
                for (int k = 0; k < 3; k++) {
                    if (!l)
                        L[k] /= sqrtf(len);
                    H[k] = L[k] + V[k], hl += H[k] * H[k], ndl += n[k] * L[k];
                }
                for (int k = 0; k < 3; k++)
                    ndh += n[k] * H[k] / sqrtf(hl);
                float s = ndl > 0 && ndh > 0 ? powf(ndh, sh) : 0, d = sqrtf(len);
                float f = atten && !l ? 1 / (kqlc[2] + kqlc[1] * d + kqlc[0] * d * d) : 1;
                for (int k = 0; k < 3; k++) {
                    want[k] += f * ((l ? 0 : light[l][0][k] * A[k]) + (ndl > 0 ? ndl : 0) * light[l][1][k] * A[k]);
                    spec[k] += f * s * light[l][2][k] * S[k];
                }
            }
            ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
            if (!ok)
                fprintf(stderr, "translate (light %d): %s\n", pass, why);
            assert(ok && r3[0x2090 / 4] == (apart ? 7u : 3u));
            ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &four, fetch, NULL, &why);
            if (!ok)
                fprintf(stderr, "build (light %d): %s\n", pass, why);
            assert(ok);
            memset(&io, 0, sizeof io);
            memcpy(io.constant, t.pvs_constant, sizeof io.constant);
            memcpy(io.input[0], at, 16), memcpy(io.input[1], colour, 16), memcpy(io.input[5], normal, 16);
            for (int k = 0; (back || model) && k < 3; k++)
                io.input[5][k] = -normal[k];
            assert(pt_r2_shader_execute(t.pvs, &t.vi, &io, NULL, NULL, &e) == PT_R2_SHADER_OK);
            for (int k = 0; k < 3; k++) {
                float got = io.output[1][k], exp = want[k] + (apart ? 0 : spec[k]);
                if (fabsf(got - exp) > 2e-4f || (apart && fabsf(io.output[2][k] - spec[k]) > 2e-4f))
                    fprintf(stderr, "light pass %d component %d: %g, want %g (specular %g, want %g)\n", pass, k, got, exp,
                            io.output[2][k], spec[k]);
                assert(fabsf(got - exp) <= 2e-4f && (!apart || fabsf(io.output[2][k] - spec[k]) <= 2e-4f));
            }
            assert(io.output[1][3] == (premult ? 1.0f : colour[3]) && spec[0] > 0.01f); /* alpha; a real highlight */
            optics_draw_free(&t);
        }
        reg[0x1c4c / 4] = (se & ~0x1eu) | 0x1eu, reg[0x2268 / 4] = 0x2561; /* two sides, both drawn: said */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "two-sided"));
        reg[0x1c4c / 4] = se, reg[0x2268 / 4] = 0x2161;
        reg[0x2270 / 4] = 0x0f | 1u << 4; /* a spot light: said, not drawn wrong */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "spot"));
        const float near = 100;
        optics_r200_write(r, 0x2208, 0x00080028), memcpy(&v, &near, 4), optics_r200_write(r, 0x220c, v);
        reg[0x2270 / 4] = 0x4f; /* attenuation with a finite range cutoff: said */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "range cutoff"));
        reg[0x2270 / 4] = 0, reg[0x2088 / 4] = keep[0], reg[0x208c / 4] = keep[1], reg[0x2230 / 4] = keep[2];
        reg[0x20c0 / 4] = aosregs[0], reg[0x20c4 / 4] = aosregs[1], reg[0x20d0 / 4] = aosregs[2];
        reg[0x2234 / 4] = keep[3], reg[0x2268 / 4] = keep[4], reg[0x226c / 4] = keep[5];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    { /* texture coordinate generation (u448: Specular, Cartoon, PearDemo 22b0 101 / 22b4 0d; VolVis 09; VolumeTexture
       * 08): set 0 from the sphere map, the eye or the object position, through texture matrix 0, against GL's formulas */
        static const float mv[16] = {0.8f, 0, 0.6f, 0.1f, 0, 1, 0, -0.2f, -0.6f, 0, 0.8f, -3, 0, 0, 0, 1}, /* a rotation */
                           tm[16] = {0.5f, 0, 0, 0.25f, 0, 2, 0, 0, 0, 0, 1, 0.5f, 0.125f, 0, 0, 1},
                           at[4] = {0.3f, -0.4f, 0.5f, 1}, normal[4] = {0.36f, 0.48f, 0.8f, 0}, colour[4] = {1, 1, 1, 1};
        uint32_t keep[7] = {reg[0x2088 / 4], reg[0x208c / 4], reg[0x2230 / 4], reg[0x2234 / 4], reg[0x223c / 4],
                            reg[0x22b0 / 4], reg[0x22b4 / 4]}, v;
        float it[16]; /* the inverse transpose of a rotation with a translation: the rotation, no translation */
        for (int k = 0; k < 16; k++)
            it[k] = k % 4 == 3 || k / 4 == 3 ? k == 15 : mv[k];
        VEC(0xa8, mv, 16);
        VEC(0xa4, it, 16);
        VEC(0x80, tm, 16);
        OpticsAos three = {0};
        three.count = 3;
        for (int k = 0; k < 3; k++) {
            three.array[k].components = k == 1 ? 3 : 4;
            three.array[k].stride = 12;
            three.array[k].offset = 0x18042280u;
        }
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 0, reg[0x2230 / 4] = 0x13100d0a, reg[0x2234 / 4] = 0x120f0c09;
        reg[0x223c / 4] = 0x03020100, reg[0x22b0 / 4] = 0x101;
        static const unsigned gens[3] = {0xd, 9, 8};
        for (int g = 0; g < 3; g++) {
            float e[4] = {0, 0, 0, 0}, n[3] = {0, 0, 0}, c[4], want[4];
            for (int k = 0; k < 4; k++)
                for (int q = 0; q < 4; q++)
                    e[k] += mv[4 * k + q] * at[q];
            for (int k = 0; k < 3; k++)
                for (int q = 0; q < 3; q++)
                    n[k] += it[4 * k + q] * normal[q];
            if (gens[g] == 0xd) {
                float len = sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), u[3], nu = 0, rr[3];
                for (int k = 0; k < 3; k++)
                    u[k] = e[k] / len, nu += n[k] * u[k];
                for (int k = 0; k < 3; k++)
                    rr[k] = u[k] - 2 * n[k] * nu;
                float m = 2 * sqrtf(rr[0] * rr[0] + rr[1] * rr[1] + (rr[2] + 1) * (rr[2] + 1));
                c[0] = rr[0] / m + 0.5f, c[1] = rr[1] / m + 0.5f, c[2] = 0, c[3] = 1;
            } else
                memcpy(c, gens[g] == 9 ? e : at, sizeof c);
            for (int k = 0; k < 4; k++)
                want[k] = tm[4 * k] * c[0] + tm[4 * k + 1] * c[1] + tm[4 * k + 2] * c[2] + tm[4 * k + 3] * c[3];
            reg[0x22b4 / 4] = gens[g];
            OpticsDraw t;
            static PtR2ShaderIO io;
            PtR2ShaderError err;
            ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
            if (!ok)
                fprintf(stderr, "translate (texgen %x): %s\n", gens[g], why);
            assert(ok);
            ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &three, fetch, NULL, &why);
            if (!ok)
                fprintf(stderr, "build (texgen %x): %s\n", gens[g], why);
            assert(ok);
            memset(&io, 0, sizeof io);
            memcpy(io.constant, t.pvs_constant, sizeof io.constant);
            memcpy(io.input[0], at, 16), memcpy(io.input[1], colour, 16), memcpy(io.input[5], normal, 16);
            assert(pt_r2_shader_execute(t.pvs, &t.vi, &io, NULL, NULL, &err) == PT_R2_SHADER_OK);
            for (int k = 0; k < 4; k++) {
                float got = io.output[2][k] / io.constant[200][k]; /* without the quad's ST_DENORMALIZED scale */
                if (fabsf(got - want[k]) > 1e-5f)
                    fprintf(stderr, "texgen %x component %d: %g, want %g\n", gens[g], k, got, want[k]);
                assert(fabsf(got - want[k]) <= 1e-5f);
            }
            optics_draw_free(&t);
        }
        reg[0x22b4 / 4] = 0xa; /* the eye normal without a normal in the vertex: said */
        reg[0x2088 / 4] = 0x1803;
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "generation"));
        reg[0x2088 / 4] = keep[0], reg[0x208c / 4] = keep[1], reg[0x2230 / 4] = keep[2], reg[0x2234 / 4] = keep[3];
        reg[0x223c / 4] = keep[4], reg[0x22b0 / 4] = keep[5], reg[0x22b4 / 4] = keep[6];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
    }
    { /* the Bump demo's vertex (u430): SE_VTX_FMT_0 1843, SE_VTX_FMT_1 24 - position, normal, colour, two texture sets
       * of four, five arrays of 4, 3, 4, 4, 4 dwords */
        uint32_t keep[6] = {reg[0x2088 / 4], reg[0x208c / 4], reg[0x20c0 / 4], reg[0x20c4 / 4], reg[0x20d0 / 4], reg[0x20dc / 4]};
        reg[0x20c0 / 4] = 0x8006, reg[0x20c4 / 4] = 0x0c030c04, reg[0x20d0 / 4] = 0x0c040c01; /* the arrays, and one */
        reg[0x20dc / 4] = 0x0c040c04; /* of a dword for the point size below, in its place after the normal */
        OpticsAos five = {0};
        OpticsDraw t;
        static const uint8_t comps[5] = {4, 3, 4, 4, 4};
        five.count = 5;
        for (int k = 0; k < 5; k++) {
            five.array[k].components = comps[k];
            five.array[k].stride = 12; /* the test's vertex memory: the demo's stride is 20 */
            five.array[k].offset = 0x18042280u;
        }
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 0x24;
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
        if (!ok)
            fprintf(stderr, "translate (1843/24): %s\n", why);
        assert(ok && r3[0x20b4 / 4] == 19);
        unsigned normal = 0, second = 0, streams = 0;
        for (unsigned k = 0; k < 16; k++) {
            uint32_t e = r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0xffff;
            normal |= (e & 0x1f0f) == (2u | 5u << 8); /* FLOAT_3 into input 5 */
            second |= (e & 0x1f0f) == (3u | 7u << 8); /* FLOAT_4 into input 7 */
            if (e >> 13 & 1)
                streams = k + 1;
        }
        assert(normal && second && streams == 5);
        ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &five, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "build (1843/24): %s\n", why);
        assert(ok);
        optics_draw_free(&t);
        reg[0x2088 / 4] = 0x1843 | 1u << 7; /* a point size too: one dword more, into input 6 */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x20b4 / 4] == 20);
        reg[0x2088 / 4] = 0x1843 | 1u << 2; /* a vertex weight: not translated, and said so */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "blending"));
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 5u << 3; /* a set of five components */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "wider"));
        /* UT2004 (u758zzj7 C3): the same format over four arrays of 3, 3, 1, 2 dwords, stride 9 - position, normal, a
         * packed colour, set 0 of two; set 1 has no array */
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 0x24;
        reg[0x20c0 / 4] = 0x8004, reg[0x20c4 / 4] = 0x09030903, reg[0x20d0 / 4] = 0x09020901;
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
        if (!ok)
            fprintf(stderr, "translate (UT2004 arrays): %s\n", why);
        assert(ok && r3[0x20b4 / 4] == 9);
        unsigned packed = 0, two = 0;
        streams = 0;
        for (unsigned k = 0; k < 16; k++) {
            uint32_t e = r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0xffff;
            packed |= (e & 0x8f0f) == (0x8004u | 1u << 8); /* UNSIGNED_BYTE x 4 into input 1 */
            two |= (e & 0x1f0f) == (1u | 2u << 8); /* FLOAT_2 into input 2 */
            if (e >> 13 & 1)
                streams = k + 1;
        }
        assert(packed && two && streams == 4);
        OpticsAos ut = {0};
        ut.count = 4;
        for (int k = 0; k < 4; k++) {
            static const uint8_t c[4] = {3, 3, 1, 2}, at[4] = {0, 3, 6, 7};
            ut.array[k].components = c[k];
            ut.array[k].stride = 9;
            ut.array[k].offset = 0x18042280u + 4u * at[k];
        }
        ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &ut, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "build (UT2004 arrays): %s\n", why);
        assert(ok);
        optics_draw_free(&t);
        /* as UT2004 has it: set 0 generated from the object position (TEX_PROC_CTL_1 nibble 8), set 1 from vertex set 1;
         * the output sets 0 and 1 - the array of two dwords is set 1, into input 7 */
        uint32_t proc = reg[0x22b4 / 4], out1 = reg[0x2094 / 4];
        reg[0x22b4 / 4] = 0x18, reg[0x2094 / 4] = 0x24;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x20b4 / 4] == 9);
        two = 0;
        for (unsigned k = 0; k < 16; k++)
            two |= (r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0x1f0f) == (1u | 7u << 8); /* FLOAT_2 into 7 */
        assert(two);
        reg[0x22b4 / 4] = proc, reg[0x2094 / 4] = out1;
        /* Leopard's Dock (u758zzj8z, its icons red): 1803 / 4 - colour 0 float RGBA, set 0 of four - over as many arrays,
         * 4, 1, 2 dwords, stride 7: the packed colour into input 1, set 0 as FLOAT_2 */
        reg[0x2088 / 4] = 0x1803, reg[0x208c / 4] = 4, reg[0x20c0 / 4] = 0x8003, reg[0x20c4 / 4] = 0x07010704;
        reg[0x20d0 / 4] = 0x00000702;
        proc = reg[0x22b4 / 4], out1 = reg[0x2094 / 4];
        reg[0x22b4 / 4] = 0x18, reg[0x2094 / 4] = 0x24; /* as many arrays as groups: each its own, whatever the sets take */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x20b4 / 4] == 7);
        reg[0x22b4 / 4] = proc, reg[0x2094 / 4] = out1;
        packed = two = 0;
        for (unsigned k = 0; k < 16; k++) {
            uint32_t e = r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0xffff;
            packed |= (e & 0x8f0f) == (0x8004u | 1u << 8);
            two |= (e & 0x1f0f) == (1u | 2u << 8);
        }
        assert(packed && two);
        /* lit, the material from nothing the vertex holds: 1843 / 4 over three arrays, 3, 3, 2 - no colour array, set 0
         * of two (UT2004's draws refused as "a colour of two dwords" by the first rule, u758zzj8z) */
        uint32_t lm = reg[0x2268 / 4], ls = reg[0x226c / 4];
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 4, reg[0x20c0 / 4] = 0x8003, reg[0x20c4 / 4] = 0x08030803;
        reg[0x20d0 / 4] = 0x00000802, reg[0x2268 / 4] = 0x2141, reg[0x226c / 4] = 0;
        ok = optics_r200_translate(r, reg, 0x34, &r3, &st, &why);
        if (!ok)
            fprintf(stderr, "translate (lit, no colour array): %s\n", why);
        assert(ok && r3[0x20b4 / 4] == 8);
        reg[0x2268 / 4] = lm, reg[0x226c / 4] = ls;
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 0x24, reg[0x20c0 / 4] = 0x8004, reg[0x20c4 / 4] = 0x09030903;
        reg[0x20d0 / 4] = 0x09020902; /* a colour of two dwords: said */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "two dwords"));
        reg[0x20c0 / 4] = keep[2], reg[0x20c4 / 4] = keep[3], reg[0x20d0 / 4] = keep[4], reg[0x20dc / 4] = keep[5];
        reg[0x2088 / 4] = keep[0], reg[0x208c / 4] = keep[1];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    { /* u585 Dock: PP_TXFORMAT 0xc7, pitched RGBA8888. Exercise the decoded bytes and the fragment program. */
        uint32_t keep[5] = {reg[0x1c58 / 4], reg[0x1d04 / 4], reg[0x1d08 / 4], reg[0x2c08 / 4], reg[0x2f08 / 4]};
        reg[0x1d04 / 4] = 0x003f004d;
        reg[0x1d08 / 4] = 0x120;
        reg[0x2c08 / 4] = 0x000b0400;
        reg[0x2f08 / 4] = 0x144;
        for (unsigned alpha = 0; alpha < 2; alpha++) {
            reg[0x1c58 / 4] = 0x87 | alpha << 6;
            OpticsDraw t;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            const OpticsTexture *tx = &t.texture[0];
            assert(tx->width == 78 && tx->height == 64 && tx->pitch == 80 && tx->bpp == 4);
            const uint8_t packed[] = {0x23, 0xe7, 0x71, 0x19}, want[] = {0x19, 0x71, 0xe7, alpha ? 0x23 : 0xff};
            OpticsPixelLayout layout = {tx->layout, {0}};
            memcpy(layout.component, tx->select, sizeof layout.component);
            uint8_t rgba[4];
            assert(optics_pixel_reference(layout, packed, rgba));
            PtR2ShaderIO io = {0};
            float sample[4];
            for (unsigned c = 0; c < 4; c++) {
                io.input[0][c] = 1;
                sample[c] = rgba[c] / 255.0f;
            }
            assert(pt_r2_shader_run(t.us, &t.fi, &io, dot_texel, sample, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++)
                assert(lroundf(io.output[0][c] * 255) == want[c]);
            optics_draw_free(&t);
        }
        reg[0x1c58 / 4] = keep[0], reg[0x1d04 / 4] = keep[1], reg[0x1d08 / 4] = keep[2];
        reg[0x2c08 / 4] = keep[3], reg[0x2f08 / 4] = keep[4];
    }
    { /* texture.mip-*, texture.lod-bias-* (u403): the level count, the three filter flags and the level bias */
        uint32_t keep[3] = {reg[0x1c54 / 4], reg[0x1c58 / 4], reg[0x2c08 / 4]};
        OpticsDraw t;
        reg[0x1c54 / 4] = 0x00060004, reg[0x1c58 / 4] = 0x6646, reg[0x2c08 / 4] = 0x080b0000; /* 64x64, 7 levels, +1 */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert((r3[0x4400 / 4] >> 9 & 0x3f) == (1 | 1 << 2 | 1 << 4) && r3[0x4440 / 4] == 32u << 3);
        ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "build (mip): %s\n", why);
        assert(ok && t.texture[0].width == 64 && t.texture[0].levels == 7 && !t.texture[0].linear && t.lod_bias[0] == 1.0f);
        optics_draw_free(&t);
        reg[0x1c54 / 4] = 0x0006000f, reg[0x2c08 / 4] = 0xf8080000; /* linear, linear in and between levels; -1 */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert((r3[0x4400 / 4] >> 9 & 0x3f) == (2 | 2 << 2 | 2 << 4) && r3[0x4440 / 4] == (uint32_t)(1024 - 32) << 3);
        reg[0x1c54 / 4] = 0x00060002; /* linear without mip levels: the level count stays out */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert((r3[0x4400 / 4] >> 9 & 0x3f) == (1 | 2 << 2) && !(r3[0x4480 / 4] >> 26 & 15));
        /* Anisotropic MIN 8..11 leaves MAG, within-level filtering and mip selection independent. */
        for (unsigned mode = 8; mode <= 11; mode++) {
            reg[0x1c54 / 4] = 6u << 16 | 3u << 5 | mode << 1 | 1u;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            optics_draw_r200_sampler(&t, reg[0x1c54 / 4]);
            unsigned sampler = t.texture[0].sampler;
            assert((sampler >> 10 & 7) == 3 && (sampler >> 6 & 1) == 1);
            assert((sampler >> 7 & 1) == (mode & 1) && (sampler >> 8 & 3) == ((mode >> 1) & 1));
            optics_draw_free(&t);
        }
        reg[0x1c54 / 4] = 6u << 16 | 3u << 5 | 4u; /* ratio bits alone do not enable anisotropy */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert(optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
        optics_draw_r200_sampler(&t, reg[0x1c54 / 4]);
        assert(!(t.texture[0].sampler >> 10 & 7));
        optics_draw_free(&t);
        reg[0x1c54 / 4] = keep[0], reg[0x1c58 / 4] = keep[1], reg[0x2c08 / 4] = keep[2];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    { /* format.* (u389: PP_TXFORMAT 3341, 3342, ca, 334b): AI88, RGB332 and the two YCbCr orders */
        uint32_t keep = reg[0x1c58 / 4];
        OpticsDraw t;
        static const uint32_t format[4][3] = {{0x3341, 0x3 | 1u << 9, 2}, {0x3342, 0x5 | 5u << 9 | 2u << 12 | 1u << 15, 1},
                {0xca, 0x14 | 5u << 9 | 1u << 15 | 2u << 18 | 1u << 22, 2}, {0x334b, 0x15 | 5u << 9 | 1u << 15 | 2u << 18 | 1u << 22, 2}};
        for (int k = 0; k < 4; k++) {
            reg[0x1c58 / 4] = format[k][0];
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x44c0 / 4] == format[k][1]);
            ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
            if (!ok)
                fprintf(stderr, "build (format %x): %s\n", format[k][0], why);
            assert(ok && t.texture[0].bpp == format[k][2] && t.texture[0].width == (k == 2 ? 256u : 8u));
            assert(k != 2 || t.texture[0].pitch == 512); /* the rectangle's 1024 bytes a row */
            optics_draw_free(&t);
        }
        reg[0x1c58 / 4] = keep;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    { /* texture.3d, texture.border-colour (u404): a volume's depth and the border colour */
        uint32_t keep[4] = {reg[0x1c54 / 4], reg[0x1c58 / 4], reg[0x2c08 / 4], reg[0x1d40 / 4]};
        OpticsDraw t;
        reg[0x1c54 / 4] = 0xb3000000, reg[0x1c58 / 4] = 0x3346, reg[0x2c08 / 4] = 0x000a0002, reg[0x1d40 / 4] = 0x9933cc66;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert((r3[0x4480 / 4] >> 22 & 15) == 2 && (r3[0x44c0 / 4] >> 25 & 3) == 1 && r3[0x45c0 / 4] == 0x9933cc66);
        ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "build (volume): %s\n", why);
        assert(ok && t.texture[0].depth == 4 && t.texture[0].width == 8);
        optics_draw_free(&t);
        /* u413: MAX=6, MIN=0, 64x64x4. The submitted sampler uses only the base level.
         * Vary just WRAP_R to check independent repeat, mirror and edge clamp. */
        reg[0x1c54 / 4] = 0x00060000;
        reg[0x1c58 / 4] = 0x6646;
        static const unsigned address[3] = {2, 3, 0};
        for (unsigned wrap = 0; wrap < 3; wrap++) {
            reg[0x2c08 / 4] = 0x000a0002 | wrap << 9;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            assert(t.texture[0].levels == 1 && t.texture[0].depth == 4);
            assert((t.texture[0].sampler >> 17 & 7) == address[wrap]);
            assert((t.texture[0].sampler & 63) == (2 | 2 << 3));
            optics_draw_free(&t);
        }
        reg[0x1c54 / 4] = 0xb3000000;
        reg[0x2c08 / 4] = 0x000b0000; /* flat again: the border reaches the draw, red, green, blue, alpha */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && !(r3[0x44c0 / 4] >> 25 & 3));
        assert(optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
        assert(fabsf(t.border[0][0] - 0x33 / 255.0f) < 1e-6f && fabsf(t.border[0][1] - 0xcc / 255.0f) < 1e-6f);
        assert(fabsf(t.border[0][2] - 0x66 / 255.0f) < 1e-6f && fabsf(t.border[0][3] - 0x99 / 255.0f) < 1e-6f);
        optics_draw_free(&t);
        reg[0x1c54 / 4] = keep[0], reg[0x1c58 / 4] = keep[1], reg[0x2c08 / 4] = keep[2], reg[0x1d40 / 4] = keep[3];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    { /* clip.* (u404): glClipPlane's eye-space planes x >= 40 and y <= 90 become the R300's clip-space planes */
        static const float eye[2][4] = {{1, 0, 0, -40}, {0, -1, 0, 90}}, one[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        uint32_t keep[2] = {reg[0x2230 / 4], reg[0x22c0 / 4]}, v;
        OpticsDraw t;
        optics_r200_write(r, 0x2200, 0x00010060);
        for (int i = 0; i < 8; i++)
            memcpy(&v, &eye[i / 4][i % 4], 4), optics_r200_write(r, 0x2204, v);
        optics_r200_write(r, 0x2200, 0x000100a8); /* the modelview: MATRIX_SEL_0 names matrix 10 */
        for (int i = 0; i < 16; i++)
            memcpy(&v, &one[i], 4), optics_r200_write(r, 0x2204, v);
        reg[0x2230 / 4] = 0x13100d0a, reg[0x22c0 / 4] = 0x1000000c;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x221c / 4] == 3);
        ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "build (clip): %s\n", why);
        assert(ok && t.clip_planes == 3);
        /* through the test's projection (x' = x / 512 - 1, y' = 1 - y / 384): 512 x' + 472 = x - 40, 384 y' - 294 = 90 - y */
        assert(fabsf(t.clip_plane[0][0] - 512) < 1e-2f && fabsf(t.clip_plane[0][3] - 472) < 1e-2f && fabsf(t.clip_plane[0][1]) < 1e-3f);
        assert(fabsf(t.clip_plane[1][1] - 384) < 1e-2f && fabsf(t.clip_plane[1][3] + 294) < 1e-2f && fabsf(t.clip_plane[1][0]) < 1e-3f);
        optics_draw_free(&t);
        reg[0x22c0 / 4] = 0x10000004; /* one plane */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x221c / 4] == 1);
        reg[0x2230 / 4] = keep[0], reg[0x22c0 / 4] = keep[1];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    { /* fog.* (u403): the factor from the eye distance into colour 1's alpha, the R300's fog unit on it */
        static const float param[3][4] = {{0, 0, -0.06f, 0}, {0, 0, -0.0025f, 0}, {0, 40.0f / 38, -1.0f / 38, 0}},
                           one[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        uint32_t keep[4] = {reg[0x1c38 / 4], reg[0x1c18 / 4], reg[0x22c0 / 4], reg[0x2230 / 4]}, v;
        optics_r200_write(r, 0x2200, 0x000100a8);
        for (int i = 0; i < 16; i++)
            memcpy(&v, &one[i], 4), optics_r200_write(r, 0x2204, v);
        reg[0x1c38 / 4] |= 1u << 22, reg[0x1c18 / 4] = 0x06e61a1a, reg[0x2230 / 4] = 0x13100d0a;
        for (unsigned mode = 1; mode <= 3; mode++) { /* exp, exp2, linear */
            OpticsDraw t;
            optics_r200_write(r, 0x2200, 0x0001005d);
            for (int i = 0; i < 4; i++)
                memcpy(&v, &param[mode - 1][i], 4), optics_r200_write(r, 0x2204, v);
            reg[0x22c0 / 4] = 0x10000000 | mode << 8;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x4bc0 / 4] == 1 && r3[0x2090 / 4] == 7);
            assert(r3[0x4bc8 / 4] == (0xe6u * 1023 + 127) / 255 && r3[0x4bcc / 4] == (0x1au * 1023 + 127) / 255);
            ok = optics_draw_build(&t, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
            if (!ok)
                fprintf(stderr, "build (fog %u): %s\n", mode, why);
            assert(ok && t.fog && t.fog_select == 1 && t.fog_output == 2 && t.fog_scale == -1 && t.fog_offset == 1);
            assert(fabsf(t.fog_color[0] - 0xe6 / 255.0f) < 1e-3f && fabsf(t.fog_color[2] - 0x1a / 255.0f) < 1e-3f);
            { /* the program itself, 20 units in front of the eye: e^-1.2, e^-1, 20/38 */
                static PtR2ShaderIO io;
                static const float at[4] = {100, 50, -20, 1}, want[3] = {0.3011942f, 0.3678794f, 20.0f / 38};
                PtR2ShaderError e;
                memset(&io, 0, sizeof io);
                memcpy(io.constant, t.pvs_constant, sizeof io.constant);
                memcpy(io.input[0], at, sizeof at);
                assert(pt_r2_shader_execute(t.pvs, &t.vi, &io, NULL, NULL, &e) == PT_R2_SHADER_OK);
                if (fabsf(io.output[t.fog_output][3] - want[mode - 1]) > 1e-5f)
                    fprintf(stderr, "fog %u: %g, want %g\n", mode, io.output[t.fog_output][3], want[mode - 1]);
                assert(fabsf(io.output[t.fog_output][3] - want[mode - 1]) <= 1e-5f);
                assert(fabsf(io.output[0][0] - (100.0f / 512 - 1)) < 1e-6f && io.output[0][3] == 1);
            }
            optics_draw_free(&t);
        }
        reg[0x22c0 / 4] = 0x10000000; /* fog on, no mode: left alone */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && !r3[0x4bc0 / 4] && r3[0x2090 / 4] == 3);
        reg[0x1c38 / 4] = keep[0], reg[0x1c18 / 4] = keep[1], reg[0x22c0 / 4] = keep[2], reg[0x2230 / 4] = keep[3];
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why)); /* the quad's image again, for what follows */
    }
    assert(d.scissor[0] == 0 && d.scissor[1] == 0 && d.scissor[2] == 1024 && d.scissor[3] == 768);
    assert(d.cb_endian == 2);
    assert(d.alpha_test == 1 && d.alpha_func == 4 && d.alpha_ref == 0); /* PP_MISC 0x500: GREATER 0 (R100 5, R300 4) */
    { /* PP_MISC's function in the R100's order into the R300's: glAlphaFunc(GL_GEQUAL, 0.05) is 0x40d (u573) */
        static const uint32_t r300[8] = {0, 1, 3, 2, 6, 4, 5, 7};
        uint32_t misc = reg[0x1c14 / 4];
        for (uint32_t f = 0; f < 8; f++) {
            reg[0x1c14 / 4] = f << 8 | 0x0d;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x4bd4 / 4] == (0x0d | r300[f] << 8 | 1u << 11));
        }
        reg[0x1c14 / 4] = misc;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
    }
    { /* TXFORMAT ALPHA_MASK_ENABLE (28) and no alpha test of the draw's own: GREATER 0 (u758zzf5, Bugdom's icons) */
        uint32_t pp = reg[0x1c38 / 4], tf = reg[0x1c58 / 4];
        reg[0x1c38 / 4] = pp & ~(1u << 23), reg[0x1c58 / 4] = tf | 1u << 28;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x4bd4 / 4] == (4u << 8 | 1u << 11));
        reg[0x1c58 / 4] = tf & ~(1u << 28);
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x4bd4 / 4] == 0);
        reg[0x1c38 / 4] = pp, reg[0x1c58 / 4] = tf;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
    }
    assert(d.blend >> 31 && (d.blend & 15) == 1 && (d.blend >> 4 & 15) == 5); /* one, one minus source alpha */
    assert(d.texture_mask & 1);
    const OpticsTexture *t = &d.texture[0];
    assert(!t->absent && t->width == 256 && t->height == 256 && t->pitch == 256 && t->format == 0xc && t->bpp == 4);
    assert(t->offset == 0x600000 && t->select[0] == 2 && t->select[1] == 1 && t->select[2] == 0 && t->select[3] == 3);
    assert(!t->linear);
    assert(d.varyings == 2 && d.vertices == 4);
    OpticsVertexOut out[4];
    ok = optics_draw_vertices(&d, out, &why);
    if (!ok)
        fprintf(stderr, "vertices: %s\n", why);
    assert(ok);
    static const float want[4][2] = {{100, 50}, {356, 50}, {356, 306}, {100, 306}},
                       tex[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (int v = 0; v < 4; v++) {
        int tv = d.us_input[0] == 2 ? 0 : 1; /* the varying routed into temporary 2 (set 0, phase 2) is the texture coordinate */
        printf("vertex %d: window %.2f %.2f  colour %.2f %.2f %.2f %.2f  tex %.3f %.3f\n", v, out[v].window[0],
               out[v].window[1], out[v].varying[1 - tv][0], out[v].varying[1 - tv][1], out[v].varying[1 - tv][2],
               out[v].varying[1 - tv][3], out[v].varying[tv][0], out[v].varying[tv][1]);
        assert(fabsf(out[v].window[0] - want[v][0]) < 0.01f && fabsf(out[v].window[1] - want[v][1]) < 0.01f);
        assert(fabsf(out[v].varying[tv][0] - tex[v][0]) < 1e-5f && fabsf(out[v].varying[tv][1] - tex[v][1]) < 1e-5f);
        assert(out[v].varying[1 - tv][1] == 0.5f && out[v].varying[1 - tv][2] == 0.25f);
    }
    /* the fragment program: colour x texture (MAD with a zero third argument), sampled with TXP */
    int tex_steps = 0, alu = 0;
    for (unsigned k = 0; k < d.us->step_count; k++)
        if (d.us->step[k].kind == PT_R2_STEP_TEX) {
            tex_steps++;
            assert(d.us->step[k].u.tex.op == 3 && d.us->step[k].u.tex.unit == 0 && d.us->step[k].u.tex.dst == 8);
        } else
            alu++;
    assert(tex_steps == 1 && alu == 2 && d.us->textures == 1); /* the stage, then R0 to the output (phase 2) */
    optics_draw_free(&d);
    { /* ARB DOT3: an interior value, a negative result, and positive saturation. */
        float sample[4] = {0.75f, 0.25f, 0.875f, 1};
        const float colours[][4] = {{0.75f, 0.625f, 0.75f, 0.25f}, {0, 1, 0, 0.25f}, {1, 0, 1, 0.25f}};
        const float expected[] = {0.5f, 0, 1};
        for (unsigned rgba = 0; rgba <= 1; rgba++) {
            reg[0x2f00 / 4] = rgba ? 0x4022008a : 0x40220144; /* texture and diffuse, either order */
            reg[0x2f04 / 4] = 0x11200;
            reg[0x2f08 / 4] = 4u << 10; /* RGB mode: alpha comes from the primary colour */
            reg[0x2f0c / 4] = rgba ? 0x111200 : 0x11000;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            for (unsigned k = 0; k < 3; k++) {
                PtR2ShaderIO io = {0};
                memcpy(io.input[0], colours[k], sizeof colours[k]);
                assert(pt_r2_shader_run(d.us, &d.fi, &io, dot_texel, sample, NULL) == PT_R2_SHADER_OK);
                for (unsigned c = 0; c < 3; c++)
                    assert(io.output[0][c] == expected[k]);
                assert(io.output[0][3] == (rgba ? expected[k] : colours[k][3]));
            }
            optics_draw_free(&d);
        }
        reg[0x2f00 / 4] |= 1u << 16; /* complement on A: a pre-instruction since phase 2 */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        reg[0x2f00 / 4] = 0x144;
        reg[0x2f04 / 4] = 0x11000;
        reg[0x2f08 / 4] = 0x104;
        reg[0x2f0c / 4] = 0x11000;
    }
    /* R70's refused draws: DISCRETE_FOG, no fog dword in the arrays (XYZW + RGBA, one 8-dword vertex) - two streams */
    {
        uint32_t f0 = reg[0x2088 / 4], f1 = reg[0x208c / 4], n0 = reg[0x20c0 / 4], a0 = reg[0x20c4 / 4], cb = reg[0x2f00 / 4],
                 ab = reg[0x2f08 / 4];
        reg[0x2088 / 4] = 0x1903, reg[0x208c / 4] = 0, reg[0x20c0 / 4] = 0x8002, reg[0x20c4 / 4] = 0x08040804;
        reg[0x1c38 / 4] &= ~0x10u, reg[0x2f00 / 4] = reg[0x2f08 / 4] = 0x1000; /* diffuse, no texture */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert((r3[0x2150 / 4] & 0x3fff) == 3 && (r3[0x2150 / 4] >> 16) == (3 | 1 << 8 | 1 << 13) && r3[0x20b4 / 4] == 8);
        reg[0x20c4 / 4] = 0x09050904; /* fog in the arrays (4 + 5 dwords): three streams */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && (r3[0x2154 / 4] & 0xffff) == (3 | 1 << 8 | 1 << 13));
        reg[0x2088 / 4] = f0, reg[0x208c / 4] = f1, reg[0x20c0 / 4] = n0, reg[0x20c4 / 4] = a0, reg[0x1c38 / 4] |= 0x10u;
        reg[0x2f00 / 4] = cb, reg[0x2f08 / 4] = ab;
    }
    /* PearDemo's lit draws (u448): COLOR_0 RGBA in SE_VTX_FMT_0, arrays of 4 and 3 dwords, the material in the lights -
     * position and normal streams; with the ambient from the vertex colour, which no array carries, said (b6-c277) */
    {
        uint32_t f0 = reg[0x2088 / 4], f1 = reg[0x208c / 4], n0 = reg[0x20c0 / 4], a0 = reg[0x20c4 / 4], cb = reg[0x2f00 / 4],
                 ab = reg[0x2f08 / 4], lm = reg[0x2268 / 4], ls = reg[0x226c / 4];
        reg[0x2088 / 4] = 0x1843, reg[0x208c / 4] = 0, reg[0x20c0 / 4] = 0x8002, reg[0x20c4 / 4] = 0x08030804;
        reg[0x2268 / 4] = 0x2141, reg[0x226c / 4] = 0;
        reg[0x1c38 / 4] &= ~0x10u, reg[0x2f00 / 4] = reg[0x2f08 / 4] = 0x1000;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
        assert((r3[0x2150 / 4] & 0xffff) == 3 && (r3[0x2150 / 4] >> 16) == (2 | 5 << 8 | 1 << 13) && r3[0x20b4 / 4] == 7);
        { /* the build: a position array of three under W0 reads w = 1 (u452: w was 0 and the pieces vanished) */
            OpticsAos two = {0};
            two.count = 2;
            two.array[0].components = two.array[1].components = 3;
            two.array[0].stride = two.array[1].stride = 12;
            two.array[0].offset = 0x18042280u, two.array[1].offset = 0x18042280u + 16;
            uint32_t fan[1] = {5 | 2u << 4 | 4u << 16};
            OpticsDraw t;
            assert(optics_draw_build(&t, r3, st, 0x34, fan, 1, &two, fetch, NULL, &why));
            assert(t.raw_vertex ? t.raw_attribute[0].components == 3 /* fetched as three, w = 1 */
                                : t.vertex[2][0][0] == 356 && t.vertex[2][0][1] == 306 && t.vertex[2][0][3] == 1);
            optics_draw_free(&t);
        }
        reg[0x226c / 4] = 0x20;
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "material source"));
        reg[0x2088 / 4] = f0, reg[0x208c / 4] = f1, reg[0x20c0 / 4] = n0, reg[0x20c4 / 4] = a0, reg[0x1c38 / 4] |= 0x10u;
        reg[0x2f00 / 4] = cb, reg[0x2f08 / 4] = ab, reg[0x2268 / 4] = lm, reg[0x226c / 4] = ls;
    }
    { /* texture formats: 1555, 565, 4444 and DXT1/3/5 into the R300's codes and selects (A 11:9, R, G, B) */
        static const uint32_t want[16] = {[3] = 0xb | 3u << 9 | 2u << 12 | 1u << 15, [4] = 0x6 | 5u << 9 | 2u << 12 | 1u << 15,
                                          [5] = 0xa | 3u << 9 | 2u << 12 | 1u << 15, [12] = 0xf | 5u << 9 | 2u << 12 | 1u << 15,
                                          [14] = 0x10 | 3u << 12 | 2u << 15 | 1u << 18, [15] = 0x11 | 3u << 12 | 2u << 15 | 1u << 18};
        uint32_t saved = reg[0x1c58 / 4];
        for (unsigned code = 3; code < 16; code++)
            if (want[code]) {
                reg[0x1c58 / 4] = code | 1u << 6 | 3u << 8 | 3u << 12; /* alpha in the map, 8x8 */
                assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x44c0 / 4] == want[code]);
                assert(r3[0x4480 / 4] == (7u | 7u << 11));
            }
        reg[0x1c58 / 4] = 9 | 3u << 8 | 3u << 12; /* code 9: not translated */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "texture format"));
        reg[0x1c58 / 4] = saved;
    }
    { /* colour 1 (SE_VTX_FMT_0 14:13; u387: 5803): three or four floats after colour 0, read into input 4 */
        uint32_t saved = reg[0x2088 / 4];
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why));
        uint32_t size = r3[0x20b4 / 4], found = 0;
        reg[0x2088 / 4] = saved | 2u << 13;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x20b4 / 4] == size + 3);
        for (unsigned k = 0; k < 8; k++)
            found |= (r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0x1f00) == 4u << 8;
        assert(found);
        reg[0x2088 / 4] = saved | 1u << 13; /* packed */
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x20b4 / 4] == size + 1);
        reg[0x2088 / 4] = saved;
    }
    { /* Immediate points: one dword each for primary and secondary colour, followed by texcoords. */
        uint32_t fmt = reg[0x2088 / 4], vf = reg[0x2084 / 4];
        reg[0x2088 / 4] = 0x2803;
        uint32_t packet[] = {0x00010031, 0, 0, 0, 0x3f800000, 0x7c1962e3, 0xe571b30c, 0, 0, 0, 0x3f800000};
        for (unsigned order = 0; order < 2; order++) {
            reg[0x2084 / 4] = packet[0] = (packet[0] & ~0x40u) | order << 6;
            assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x20b4 / 4] == 10);
            OpticsDraw t;
            assert(optics_draw_build(&t, r3, st, 0x35, packet, sizeof packet / sizeof *packet, NULL, NULL, NULL, &why));
            float in[OPTICS_DRAW_INPUTS][4];
            optics_draw_input(&t, 0, in);
            for (unsigned group = 0; group < 2; group++)
                for (unsigned c = 0; c < 4; c++) {
                    unsigned shift = !order && c < 3 ? 8 * (2 - c) : 8 * c;
                    float expect = ((packet[5 + group] >> shift) & 255) / 255.0f;
                    assert(fabsf(in[group ? 4 : 1][c] - expect) < 1e-6f);
                }
            assert(in[2][3] == 1);
            PtR2ShaderIO vertex = {0};
            memcpy(vertex.input, in, sizeof in);
            memcpy(vertex.constant, t.pvs_constant, sizeof t.pvs_constant);
            assert(pt_r2_shader_run(t.pvs, &t.vi, &vertex, NULL, NULL, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++)
                assert(fabsf(vertex.output[1][c] - in[1][c]) < 1e-6f);
            optics_draw_free(&t);
        }
        uint32_t count = reg[0x20c0 / 4], arrays = reg[0x20c4 / 4];
        reg[0x2088 / 4] |= 1u << 8;
        reg[0x20c0 / 4] = 1;
        reg[0x20c4 / 4] = 10; /* packed colours fit, no extra fog element in the array */
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x20b4 / 4] == 10);
        reg[0x20c4 / 4] = 11;
        assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x20b4 / 4] == 11);
        reg[0x20c0 / 4] = count, reg[0x20c4 / 4] = arrays;
        reg[0x2088 / 4] = fmt, reg[0x2084 / 4] = vf;
    }
    { /* the plane mask counts only while enabled: none of the colour bits, all of them, some of them */
        uint32_t cntl = reg[0x1c3c / 4];
        reg[0x1d84 / 4] = 0;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == 15);
        reg[0x1c3c / 4] = cntl | 2;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == 0);
        reg[0x1d84 / 4] = 0xffffffff;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == 15);
        reg[0x1d84 / 4] = 0x00ffffff; /* ARGB8888 by channel (glColorMask): no alpha; alpha alone; green alone */
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == 7);
        reg[0x1d84 / 4] = 0xff000000;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == 8);
        reg[0x1d84 / 4] = 0x0000ff00;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == 2);
        reg[0x1d84 / 4] = 0x00fff0ff; /* part of a channel: said */
        assert(!optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && strstr(why, "plane mask"));
        /* F-02: the 16-bit targets by their fields - ARGB1555 without alpha, its red alone, RGB565's green alone,
         * ARGB4444 without alpha; part of a field is still said */
        static const uint32_t sixteen[][3] = {{3, 0x7fff, 7}, {3, 0x7c00, 1}, {3, 0x8000, 8}, {4, 0x07e0, 2},
                                              {4, 0xf81f, 5}, {15, 0x0fff, 7}, {15, 0xf000, 8}};
        for (unsigned i = 0; i < sizeof sixteen / sizeof *sixteen; i++) {
            reg[0x1c3c / 4] = (cntl & ~(15u << 10)) | sixteen[i][0] << 10 | 2;
            reg[0x1d84 / 4] = sixteen[i][1] | 0xabcd0000; /* the bits above the pixel do not count */
            assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e0c / 4] == sixteen[i][2]);
        }
        reg[0x1c3c / 4] = (cntl & ~(15u << 10)) | 3u << 10 | 2;
        reg[0x1d84 / 4] = 0x7ffe;
        assert(!optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && strstr(why, "plane mask"));
        reg[0x1c3c / 4] = cntl;
    }
    { /* TEXCOORD_PROJ (TXFORMAT_X 18:16 = 3) on three components without TCL: s t q goes in as s t 0 q (Tomb Raider TLR,
       * u758zzpr); not projective, or with TCL: s t r 1 */
        uint32_t vc = reg[0x2080 / 4], f0 = reg[0x2088 / 4], f1 = reg[0x208c / 4], tfx = reg[0x2c08 / 4];
        reg[0x2088 / 4] = 0x1903, reg[0x208c / 4] = 3;
        for (int c = 0; c < 4; c++) { /* bit 0: projective; bit 1: TCL */
            reg[0x2080 / 4] = c & 2 ? (vc & ~4u) | 1 : vc & ~5u;
            reg[0x2c08 / 4] = (tfx & ~(7u << 16)) | (c & 1 ? 3u : 0u) << 16;
            ok = optics_r200_translate(r, reg, 0x35, &r3, &st, &why);
            if (!ok)
                fprintf(stderr, "translate (projective %d): %s\n", c, why);
            assert(ok);
            uint32_t got = 0;
            for (unsigned k = 0; k < 12; k++)
                if ((r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0x1f00) == 2u << 8)
                    got = r3[(0x21e0 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0xffff;
            assert(got == (c == 1 ? 0xf508u : 0xfa88u));
        }
        reg[0x2080 / 4] = vc, reg[0x2088 / 4] = f0, reg[0x208c / 4] = f1, reg[0x2c08 / 4] = tfx;
    }
    { /* reuse (b6-c330): off until optics_r200_changed; then the same image for the same opcode and VF_CNTL 15:0 with no
       * change between; a new one after a change, a data-port write or another VF_CNTL */
        OpticsR200 *q = optics_r200_create();
        const uint32_t *b3;
        const struct OpticsR300State *bs;
        uint32_t cntl = reg[0x1c3c / 4], vf = reg[0x2084 / 4];
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && !b3[0x4e18 / 4]);
        reg[0x1c3c / 4] = cntl | 1u << 6; /* ROP_ENABLE: RB3D_ROPCNTL 0x4e18 */
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && b3[0x4e18 / 4]); /* reuse is off: translated */
        optics_r200_changed(q);
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && b3[0x4e18 / 4]);
        reg[0x1c3c / 4] = cntl; /* not told: the last image stays */
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && b3[0x4e18 / 4]);
        optics_r200_changed(q);
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && !b3[0x4e18 / 4]);
        reg[0x1c3c / 4] = cntl | 1u << 6, reg[0x2084 / 4] = vf ^ 0x40; /* not told, another VF_CNTL low half: translated */
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && b3[0x4e18 / 4]);
        reg[0x1c3c / 4] = cntl, reg[0x2084 / 4] = vf ^ 0x40 ^ 0x00010000; /* the vertex count: the same image */
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && b3[0x4e18 / 4]);
        optics_r200_write(q, 0x2204, 0); /* a TCL vector: translated */
        assert(optics_r200_translate(q, reg, 0x35, &b3, &bs, &why) && !b3[0x4e18 / 4]);
        reg[0x2084 / 4] = vf;
        optics_r200_destroy(q);
    }
    { /* colour 0's VAP swizzle: x y z w with VF_CNTL's COLOR_ORDER_RGBA (Tiger's arrays, 0x40fed), z y x w (B, G, R, A
       * floats) without it (Jaguar's 3D_DRAW_IMMD, 0x4033d; u562), whatever TCL and SE_VTX_STATE_CNTL say */
        uint32_t vc = reg[0x2080 / 4], vs = reg[0x2180 / 4], vf = reg[0x2084 / 4], want[2] = {0xf688, 0xf60a};
        for (int c = 0; c < 8; c++) { /* bit 0: TCL; bit 1: SE_VTX_STATE_CNTL 0x15555; bit 2: COLOR_ORDER_RGBA */
            reg[0x2080 / 4] = c & 1 ? vc | 1 : vc & ~1u;
            reg[0x2180 / 4] = c & 2 ? 0x15555 : 0;
            reg[0x2084 / 4] = c & 4 ? 0x40fed : 0x4033d;
            assert(optics_r200_translate(r, reg, c & 4 ? 0x34 : 0x35, &r3, &st, &why));
            int found = 0;
            for (unsigned k = 0; k < 8; k++)
                if ((r3[(0x2150 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0x1f00) == 1u << 8)
                    found = (r3[(0x21e0 + 4 * (k / 2)) / 4] >> (16 * (k & 1)) & 0xffff) == want[!(c & 4)];
            assert(found);
        }
        reg[0x2080 / 4] = vc, reg[0x2180 / 4] = vs, reg[0x2084 / 4] = vf;
        uint32_t se = reg[0x1c4c / 4]; /* flat shading: the last vertex provokes */
        reg[0x1c4c / 4] = (se & ~0x300u) | 1u << 8;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4278 / 4] == (1 | 3u << 16));
        reg[0x1c4c / 4] = se;
    }
    { /* glLogicOp: RB3D_CNTL ROP_ENABLE and RB3D_ROPCNTL's code (6 XOR) into the R300's RB3D_ROPCNTL */
        uint32_t cntl = reg[0x1c3c / 4];
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e18 / 4] == 0);
        reg[0x1c3c / 4] = cntl | 1u << 6, reg[0x1d80 / 4] = 6u << 8;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4e18 / 4] == (4 | 6u << 8));
        reg[0x1c3c / 4] = cntl, reg[0x1d80 / 4] = 0;
    }
    { /* clamp to border: CLAMP_GL (6) under BORDER_MODE_D3D is the R300's CLAMP_TO_BORDER (6), else GL_CLAMP (4) */
        uint32_t f = reg[0x1c54 / 4];
        reg[0x1c54 / 4] = 0xb3000000;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && (r3[0x4400 / 4] & 0x3f) == (6 | 6u << 3));
        reg[0x1c54 / 4] = 0x33000000;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && (r3[0x4400 / 4] & 0x3f) == (4 | 4u << 3));
        reg[0x1c54 / 4] = f;
    }
    reg[0x1db8 / 4] = 0x30; /* a line three pixels wide */
    assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && r3[0x4234 / 4] == 18);
    assert(r3[0x421c / 4] == (6 | 6u << 16)); /* points: one pixel */
    /* refusals carry their reason */
    /* depth and stencil: the fields move into the R300's registers; the buffer's place is given with depth off too */
    reg[0x1c24 / 4] = 0x00900000, reg[0x1c28 / 4] = 1024;
    reg[0x1c2c / 4] = 2 | 2u << 4 | 5u << 12 | 1u << 16 | 3u << 20 | 2u << 24 | 1u << 30; /* 24-bit, lequal, written */
    reg[0x1d7c / 4] = 0x12 | 0x34u << 16 | 0x56u << 24;
    reg[0x1c30 / 4] = 0x80ffffff; /* the fast clear's value: Z 1.0, stencil 0x80 */
    assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x4f28 / 4] == 0xffffff80);
    assert(r3[0x4f00 / 4] == 0 && r3[0x4f10 / 4] == 2 && r3[0x4f20 / 4] == 0x00900000 && r3[0x4f24 / 4] == 1024);
    reg[0x1c3c / 4] = 0x1801 | 1u << 8 | 1u << 7;
    assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
    assert(r3[0x4f00 / 4] == 7 && r3[0x4f04 / 4] == (2 | 5u << 3 | 1u << 6 | 3u << 9 | 2u << 12));
    assert(r3[0x4f08 / 4] == (0x12 | 0x34u << 8 | 0x56u << 16));
    { /* and the builder takes them: lequal is Metal's 3, the depth buffer's place */
        OpticsDraw z;
        ok = optics_draw_build(&z, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why);
        if (!ok)
            fprintf(stderr, "build with depth: %s\n", why);
        assert(ok && z.depth_enable && z.depth_write && z.depth_compare == 3 && z.zb_offset == 0x00900000);
        assert(z.stencil_enable && z.stencil_ref == 0x12 && z.stencil_mask == 0x34 && z.stencil_writemask == 0x56);
        optics_draw_free(&z);
    }
    reg[0x1c2c / 4] &= ~(1u << 30); /* tested, not written */
    reg[0x1c3c / 4] = 0x1801 | 1u << 8;
    assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && r3[0x4f00 / 4] == 2);
    reg[0x1c2c / 4] = 5; /* a float depth format */
    assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "depth format"));
    reg[0x1c2c / 4] = 0;
    reg[0x1c3c / 4] = 0x1801;
    { /* u582 combiner layout, with independent factor selectors and four unequal bytes. */
        uint32_t saved[] = {reg[0x2f00 / 4], reg[0x2f04 / 4], reg[0x2f08 / 4], reg[0x2f0c / 4],
                            reg[0x1c68 / 4], reg[0x1c80 / 4]};
        reg[0x1c68 / 4] = 0x348619ed;
        reg[0x1c80 / 4] = 0xb12467c2;
        for (unsigned odd = 0; odd < 2; odd++) {
            reg[0x2f00 / 4] = (8u + odd) << 10;
            reg[0x2f08 / 4] = (8u + odd) << 10;
            reg[0x2f04 / 4] = 0x11000;
            reg[0x2f0c / 4] = 0x11001;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            PtR2ShaderIO io = {0};
            memcpy(io.constant, d.us_constant, sizeof d.us_constant);
            float sample[4] = {0};
            assert(pt_r2_shader_run(d.us, &d.fi, &io, dot_texel, sample, NULL) == PT_R2_SHADER_OK);
            const unsigned expected[2][4] = {{0x86, 0x19, 0xed, 0xb1}, {0x34, 0x34, 0x34, 0xc2}};
            for (unsigned c = 0; c < 4; c++)
                assert(fabsf(io.output[0][c] - expected[odd][c] / 255.0f) < 0.00001f);
            optics_draw_free(&d);
        }
        reg[0x2f04 / 4] = 0x11006;
        uint32_t spare = reg[(0x2ee0 + 6 * 4) / 4]; /* past TFACTOR_5 (0x2ef4): no factor 6 */
        reg[(0x2ee0 + 6 * 4) / 4] = 0x12345678;
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "combiner argument"));
        reg[(0x2ee0 + 6 * 4) / 4] = spare;
        reg[0x2f00 / 4] = saved[0], reg[0x2f04 / 4] = saved[1], reg[0x2f08 / 4] = saved[2];
        reg[0x2f0c / 4] = saved[3], reg[0x1c68 / 4] = saved[4], reg[0x1c80 / 4] = saved[5];
    }
    { /* Colour 1 through PVS, RS and US while a texture set is also live. */
        uint32_t fmt = reg[0x2088 / 4], rgb = reg[0x2f00 / 4], a = reg[0x2f08 / 4];
        const float spec[4] = {0.75f, 0.125f, 0.25f, 0.5f};
        float texel[4] = {0};
        uint32_t vap = reg[0x2080 / 4], ctl = reg[0x22d0 / 4], pp = reg[0x1c38 / 4];
        const uint32_t zero = 4u << 13 | 4u << 16 | 4u << 19 | 4u << 22;
        const uint32_t xyzw = 1u << 16 | 2u << 19 | 3u << 22;
        optics_r200_write(r, 0x2200, 0x00010180);
        for (unsigned o = 0; o < 3; o++) {
            optics_r200_write(r, 0x2204, 3u | (o ? 5u : 4u) << 8 | (o == 2 ? 1u : 0u) << 13 | 15u << 20);
            optics_r200_write(r, 0x2204, 1u | (o ? o + 1 : 0) << 5 | xyzw);
            optics_r200_write(r, 0x2204, zero);
            optics_r200_write(r, 0x2204, zero);
        }
        for (unsigned mode = 0; mode < 4; mode++) {
            unsigned odd = mode & 1, vp = mode >> 1;
            reg[0x2080 / 4] = vap | (vp << 2);
            reg[0x22d0 / 4] = 0x100 | 0x101u << 20; /* the secondary output is the third instruction */
            reg[0x1c38 / 4] = vp ? pp & ~0x10u : pp;
            reg[0x2f00 / 4] = reg[0x2f08 / 4] = (6u + odd) << 10;
            reg[0x2088 / 4] = fmt;
            assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, vp ? "no secondary" : "no source"));
            reg[0x22d0 / 4] = 0x100 | 0x102u << 20;
            reg[0x2088 / 4] |= 3u << 13;
            assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why));
            uint32_t packet[17] = {0x10031, 0, 0, 0, 0x3f800000};
            memcpy(packet + 9, spec, sizeof spec);
            OpticsDraw t;
            assert(optics_draw_build(&t, r3, st, 0x35, packet, 17, NULL, NULL, NULL, &why));
            PtR2ShaderIO vertex = {0}, fragment = {0};
            optics_draw_input(&t, 0, vertex.input);
            memcpy(vertex.constant, t.pvs_constant, sizeof t.pvs_constant);
            assert(pt_r2_shader_run(t.pvs, &t.vi, &vertex, NULL, NULL, NULL) == PT_R2_SHADER_OK);
            unsigned found = 0;
            for (unsigned j = 0; j < t.varyings; j++)
                if (t.us_input[j] == 1) {
                    assert(t.pvs_output[j] == 2);
                    memcpy(fragment.input[1], vertex.output[t.pvs_output[j]], sizeof spec);
                    found++;
                }
            assert(found == 1);
            assert(pt_r2_shader_run(t.us, &t.fi, &fragment, dot_texel, texel, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++)
                assert(fragment.output[0][c] == (odd ? spec[c == 3 ? 2 : 3] : spec[c]));
            optics_draw_free(&t);
        }
        /* A vertex program's attribute in COLOR_2 (Doom 3 on the 9000, u758zzj7 B2): input 4; the program's first words
         * with leftovers in bits 31:25 (0xa1, 0x2d, 0xff there), which are dropped. */
        optics_r200_write(r, 0x2200, 0x00010190);
        for (unsigned o = 0; o < 3; o++) {
            static const uint32_t junk[3] = {0xa1000000u, 0x2c000000u, 0xfe000000u};
            optics_r200_write(r, 0x2204, junk[o] | 3u | (o ? 5u : 4u) << 8 | (o == 2 ? 1u : 0u) << 13 | 15u << 20);
            optics_r200_write(r, 0x2204, 1u | (o == 2 ? 4u : o ? 2u : 0u) << 5 | xyzw);
            optics_r200_write(r, 0x2204, zero);
            optics_r200_write(r, 0x2204, zero);
        }
        reg[0x2080 / 4] = vap | 4u;
        reg[0x22d0 / 4] = 0x110 | 0x112u << 20;
        reg[0x1c38 / 4] = pp & ~0x10u;
        reg[0x2f00 / 4] = reg[0x2f08 / 4] = 6u << 10;
        reg[0x2088 / 4] = fmt | 3u << 15;
        assert(optics_r200_translate(r, reg, 0x35, &r3, &st, &why));
        {
            uint32_t packet[17] = {0x10031, 0, 0, 0, 0x3f800000};
            memcpy(packet + 9, spec, sizeof spec);
            OpticsDraw t;
            assert(optics_draw_build(&t, r3, st, 0x35, packet, 17, NULL, NULL, NULL, &why));
            PtR2ShaderIO vertex = {0};
            optics_draw_input(&t, 0, vertex.input);
            memcpy(vertex.constant, t.pvs_constant, sizeof t.pvs_constant);
            assert(pt_r2_shader_run(t.pvs, &t.vi, &vertex, NULL, NULL, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++)
                assert(vertex.input[4][c] == spec[c] && vertex.output[2][c] == spec[c]);
            optics_draw_free(&t);
        }
        reg[0x2088 / 4] = fmt | 3u << 15, reg[0x2080 / 4] = vap; /* not without a program: said */
        assert(!optics_r200_translate(r, reg, 0x35, &r3, &st, &why) && strstr(why, "vertex format beyond"));
        reg[0x2088 / 4] = fmt, reg[0x2f00 / 4] = rgb, reg[0x2f08 / 4] = a;
        reg[0x2080 / 4] = vap, reg[0x22d0 / 4] = ctl, reg[0x1c38 / 4] = pp;
    }
    { /* Independent RGB and alpha selectors may read opposite banks at the same operand index. */
        uint32_t rgb = reg[0x2f00 / 4], alpha = reg[0x2f08 / 4];
        for (unsigned mods = 0; mods < 4; mods++) {
            reg[0x2f00 / 4] = 11u << 10 | (mods & 1) << 24; /* sampled alpha -> RGB, optionally complemented */
            reg[0x2f08 / 4] = (mods & 2 ? 4u : 5u) << 10 | (mods & 1) << 24; /* diffuse A or B */
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            PtR2ShaderIO io = {0};
            io.input[0][2] = 0.375f;
            io.input[0][3] = 0.5f;
            float sample[4] = {0.875f, 0.125f, 0.625f, 0.25f};
            assert(pt_r2_shader_run(d.us, &d.fi, &io, dot_texel, sample, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++) {
                float expect = c == 3 ? (mods & 2 ? 0.5f : 0.375f) : 0.25f;
                assert(io.output[0][c] == (mods & 1 ? 1 - expect : expect));
            }
            optics_draw_free(&d);
        }
        reg[0x2f00 / 4] = rgb, reg[0x2f08 / 4] = alpha;
    }
    { /* u593's two-stage draw, with distinct texels and component weights to expose input swaps. */
        static uint32_t g[sizeof reg / sizeof reg[0]];
        memcpy(g, reg, sizeof g);
        memcpy(&g[0x2c20 / 4], &g[0x2c00 / 4], 0x20);
        g[0x1c38 / 4] = 0x3030;
        g[0x2f00 / 4] = g[0x2f08 / 4] = 0x144;
        g[0x2f04 / 4] = g[0x2f0c / 4] = 0x11000;
        g[0x2f14 / 4] = g[0x2f1c / 4] = 0x11001;
        float tex[2][4] = {{0.875f, 0.25f, 0.75f, 0.5f}, {0.125f, 0.75f, 0.5f, 0.25f}};
        const float diffuse[4] = {0.5f, 1, 0.125f, 0.75f};
        const uint32_t factor[] = {0, UINT32_MAX, 0x55555555, 0x40b07f20, 0x40b07f20, 0x40b07f20, 0x40b07f20};
        for (unsigned k = 0; k < sizeof factor / sizeof factor[0]; k++) {
            g[0x1c80 / 4] = factor[k];
            g[0x2f10 / 4] = k == 5 ? 0x214c : 0x3000214c;
            g[0x2f18 / 4] = k == 4 ? 0x214c : 0x3000214c;
            if (k == 6) {
                g[0x2f10 / 4] |= 1u << 20; /* 1 - B, then output x2 and clamp */
                g[0x2f18 / 4] |= 1u << 20;
                g[0x2f14 / 4] = g[0x2f1c / 4] = 0x11101;
            }
            assert(optics_r200_translate(r, g, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            PtR2ShaderIO io = {0};
            memcpy(io.input[0], diffuse, sizeof diffuse);
            memcpy(io.constant, d.us_constant, sizeof d.us_constant);
            assert(pt_r2_shader_run(d.us, &d.fi, &io, lerp_texel, tex, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++) {
                unsigned shift = (c == 3 ? 3u : 2u - c) * 8;
                float weight = ((factor[k] >> shift) & 255) / 255.0f;
                float prev = diffuse[c] * tex[0][c], next = tex[1][c];
                float expected = (k == 5 && c < 3) || (k == 4 && c == 3)
                                     ? fminf(1, next * prev + weight)
                                     : next * (1 - weight) + prev * weight;
                if (k == 6)
                    expected = fminf(1, 2 * (next * (1 - weight) + (1 - prev) * weight));
                assert(fabsf(io.output[0][c] - expected) < 0.00001f);
            }
            optics_draw_free(&d);
        }
        /* Stages with gaps (Mac OS 9's ATI RAVE, u720: 432 draws refused): a stage that is off is passed over.
         * Stage 1 alone blends into the texel that R0 holds; stages 0 and 2 are the two-stage draw again. */
        g[0x1c80 / 4] = 0x40b07f20;
        g[0x2f10 / 4] = g[0x2f18 / 4] = 0x3000214c;
        g[0x2f14 / 4] = g[0x2f1c / 4] = 0x11001;
        for (unsigned k = 0; k < 2; k++) {
            if (k)
                memcpy(&g[0x2f20 / 4], &g[0x2f10 / 4], 16);
            g[0x1c38 / 4] = k ? 0x5030 : 0x2030;
            assert(optics_r200_translate(r, g, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            PtR2ShaderIO io = {0};
            memcpy(io.input[0], diffuse, sizeof diffuse);
            memcpy(io.constant, d.us_constant, sizeof d.us_constant);
            assert(pt_r2_shader_run(d.us, &d.fi, &io, lerp_texel, tex, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++) {
                float weight = ((0x40b07f20u >> ((c == 3 ? 3u : 2u - c) * 8)) & 255) / 255.0f;
                float prev = k ? diffuse[c] * tex[0][c] : tex[0][c];
                assert(fabsf(io.output[0][c] - (tex[1][c] * (1 - weight) + prev * weight)) < 0.00001f);
            }
            optics_draw_free(&d);
        }
        /* Doom 3 on the 9000 (u758zzj7 B2): stage 0 writes R1's RGB alone (alpha OUTPUT_REG NONE), stage 1 reads R1 with
         * unit 1 off: R0 = diffuse * R1 = diffuse * diffuse * texel 0, alpha diffuse * texel 0's (R0 untouched by stage 0). */
        {
            g[0x1c38 / 4] = 0x3010;
            g[0x2f00 / 4] = g[0x2f08 / 4] = 0x144;
            g[0x2f04 / 4] = 0x21000, g[0x2f0c / 4] = 0x01000;
            g[0x2f10 / 4] = 0x184, g[0x2f18 / 4] = 0x144; /* diffuse x R1 colour; diffuse alpha x R0 alpha (TXA: even) */
            g[0x2f14 / 4] = g[0x2f1c / 4] = 0x11000;
            assert(optics_r200_translate(r, g, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            PtR2ShaderIO io = {0};
            memcpy(io.input[0], diffuse, sizeof diffuse);
            memcpy(io.constant, d.us_constant, sizeof d.us_constant);
            assert(pt_r2_shader_run(d.us, &d.fi, &io, lerp_texel, tex, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 4; c++)
                assert(fabsf(io.output[0][c] - (c < 3 ? diffuse[c] * diffuse[c] * tex[0][c] : diffuse[3] * tex[0][3])) < 0.00001f);
            optics_draw_free(&d);
        }
        /* Doom 3 on the 9000 (u758zzj7 B2): units 3-5 at the R200's addresses (TXFORMAT 0x2c04 + 0x20n, TXOFFSET 0x2d00 +
         * 0x18n), not the R100 stride (0x1ca0 is no texture register: garbage there must not count); a unit with
         * TXFORMAT bit 27 (lookup disable) is said. */
        {
            g[0x1c38 / 4] = 0x1190; /* units 0, 3, 4; stage 0 */
            g[0x1ca0 / 4] = 0xffffffff;
            g[0x2c64 / 4] = 0x000000c6, g[0x2c6c / 4] = 0x003f003f, g[0x2c70 / 4] = 0xe0, g[0x2d48 / 4] = 0x00123000;
            g[0x2c84 / 4] = 0x08000000;
            g[0x1c38 / 4] = 0x1090; /* units 0 and 3; stage 0 */
            ok = optics_r200_translate(r, g, 0x34, &r3, &st, &why);
            if (!ok)
                fprintf(stderr, "translate (units 3-5): %s\n", why);
            assert(ok && (r3[0x4104 / 4] & 0x3f) == 0x09 && r3[(0x4540 + 12) / 4] == 0x00123000);
            g[0x1c38 / 4] = 0x1110; /* unit 4 with bit 27 (lookup off, PassTexCoord): no texture state of its own */
            ok = optics_r200_translate(r, g, 0x34, &r3, &st, &why);
            if (!ok)
                fprintf(stderr, "translate (unit 4, bit 27): %s\n", why);
            assert(ok && (r3[0x4104 / 4] & 0x3f) == 0x01);
        }
        /* ATI_fragment_shader (Doom 3 on the 9000): PassTexCoord in one pass - R0 = the coordinates; two passes - unit 1
         * looked up in pass 1 (PP_CNTL_X, TXMULTI_CTL route 0), slot 8 R1 = diffuse x R1, then unit 0 looked up at R1
         * (TXMULTI_CTL PASS2_COORDS_REG 2 + 1) and slot 0 R0 = diffuse x R0. Texels: (0.5 x + 0.25 unit, 0.5 y,
         * 0.125 unit, 1). */
        {
            static const float st0[4] = {0.5f, 0.75f, 0, 1}, one[4] = {1, 1, 1, 1};
            const float want[3][4] = {{0.5f, 0.75f, 0, 1}, {0.25f, 0.1875f, 0, 1}, {0.0625f, 0.1875f, 0, 1}};
            g[0x1c58 / 4] = g[0x1c70 / 4] = 0x2206, g[0x1c5c / 4] = 0x1000, g[0x1c74 / 4] = 0x2000;
            g[0x2c84 / 4] = 0;
            g[0x2f00 / 4] = g[0x2f08 / 4] = 0x144, g[0x2f04 / 4] = g[0x2f0c / 4] = 0x11000;
            g[0x2f80 / 4] = g[0x2f88 / 4] = 0x184, g[0x2f84 / 4] = g[0x2f8c / 4] = 0x21000;
            /* k 2: slot 8 writes red only (OUTPUT_MASK R) with B's blue replicated: R1 = (R1.b, R1.g, R1.b) */
            for (unsigned k = 0; k < 3; k++) {
                if (k == 2)
                    g[0x2f84 / 4] = 0x21000 | 3u << 20 | 3u << 28;
                if (k) {
                    g[0x1c58 / 4] = 0x2206;
                    g[0x1c38 / 4] = 0x81010, g[0x2cc4 / 4] = 0x1082, g[0x2c3c / 4] = 0, g[0x2c1c / 4] = 3u << 24;
                    g[0x2c28 / 4] = 2u << 16; /* unit 1's TXFORMAT_X TEXCOORD volume: looked up in pass 1 only, not a 3D texture */
                } else {
                    g[0x1c58 / 4] = 0x08002206; /* lookup off */
                    g[0x1c38 / 4] = 0x1010;
                }
                ok = optics_r200_translate(r, g, 0x34, &r3, &st, &why);
                if (!ok)
                    fprintf(stderr, "translate (ATI_fragment_shader %u): %s\n", k, why);
                assert(ok && (r3[0x4104 / 4] & 0x3f) == (k ? 0x03u : 0u));
                assert(!k || (r3[(0x44c0 + 4) / 4] >> 25 & 3) == 0);
                assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
                PtR2ShaderIO io = {0};
                memcpy(io.input[0], one, sizeof one);
                memcpy(io.input[2], st0, sizeof st0); /* temporary 2 + set 0, as the rasterizer writes it */
                memcpy(io.constant, d.us_constant, sizeof d.us_constant);
                assert(pt_r2_shader_run(d.us, &d.fi, &io, coord_texel, NULL, NULL) == PT_R2_SHADER_OK);
                for (unsigned c = 0; c < 4; c++)
                    if (fabsf(io.output[0][c] - want[k][c]) > 0.00001f) {
                        fprintf(stderr, "ATI_fragment_shader %u: output %u is %f, want %f\n", k, c, io.output[0][c], want[k][c]);
                        assert(!"ATI_fragment_shader output");
                    }
                optics_draw_free(&d);
            }
            g[0x1c38 / 4] = 0x1010, g[0x2cc4 / 4] = 0, g[0x2c1c / 4] = 0, g[0x2f84 / 4] = 0x21000, g[0x2c28 / 4] = 0;
        }
    }
    { /* phase 2: argument modifiers by pre-instructions - COMP (1 - x) on A, BIAS (x - 1/2) on C, clamped to 0..1 */
        float sample[4] = {0.75f, 0.25f, 0.875f, 1}, colour[4] = {0.25f, 0.5f, 0.75f, 0.5f};
        /* third: constants - A zero with COMP (one), C zero with COMP, BIAS, NEG (-1/2): R0 - 1/2 */
        const uint32_t blend[3] = {0x144 | 1u << 16, 10u << 10 | 1u << 25, 10u << 5 | 1u << 16 | 11u << 24};
        const float want[3][3] = {{0.5625f, 0.125f, 0.21875f}, {0.25f, 0, 0.375f}, {0.25f, 0, 0.375f}};
        for (unsigned k = 0; k < 3; k++) {
            reg[0x2f00 / 4] = blend[k];
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why));
            assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, fetch, NULL, &why));
            PtR2ShaderIO io = {0};
            memcpy(io.input[0], colour, sizeof colour);
            assert(pt_r2_shader_run(d.us, &d.fi, &io, dot_texel, sample, NULL) == PT_R2_SHADER_OK);
            for (unsigned c = 0; c < 3; c++)
                assert(fabsf(io.output[0][c] - want[k][c]) < 1e-6f);
            assert(io.output[0][3] == 0.5f); /* TXABLEND 0x104: diffuse alpha x TFACTOR alpha (white) */
            optics_draw_free(&d);
        }
        /* Doom 3's shadow volumes on the 9000 (u758zzj7 B2): diffuse x R0 with no texture unit and every colour plane
         * masked - translated (R0 zero: nothing reaches the target); with the colour written, still said */
        {
            uint32_t pp = reg[0x1c38 / 4], cntl = reg[0x1c3c / 4], pm = reg[0x1d84 / 4];
            reg[0x1c38 / 4] = 0x1000, reg[0x1c3c / 4] = cntl | 2, reg[0x1d84 / 4] = 0;
            assert(optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && (r3[0x4e0c / 4] & 15) == 0);
            reg[0x1d84 / 4] = 0xffffffff;
            assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "combiner argument"));
            reg[0x1c38 / 4] = pp, reg[0x1c3c / 4] = cntl, reg[0x1d84 / 4] = pm;
        }
        reg[0x2f00 / 4] = 0x144;
        reg[0x2f00 / 4] |= 2u << 28; /* Conditional selection remains unsupported. */
        assert(!optics_r200_translate(r, reg, 0x34, &r3, &st, &why) && strstr(why, "combiner"));
        reg[0x2f00 / 4] = 0x144;
    }
    { /* three-vertex lines (VF_CNTL primitive 10): the ends stay, the triangle's third corner goes */
        uint32_t lines[1 + 6 * 2] = {6u << 16 | 0x13a, 10, 11, 20, 21, 30, 31, 40, 41, 50, 51, 60, 61}, same[13];
        assert(optics_r200_primitive(lines, 13) == 9 && lines[0] == (4u << 16 | 0x132));
        assert(lines[1] == 10 && lines[4] == 21 && lines[5] == 40 && lines[8] == 51);
        memcpy(same, lines, sizeof same);
        same[0] = 6u << 16 | 0x134; /* triangles: untouched */
        assert(optics_r200_primitive(same, 13) == 13 && same[0] == (6u << 16 | 0x134));
        same[0] = 5u << 16 | 0x13a; /* not whole lines: untouched, the builder refuses it */
        assert(optics_r200_primitive(same, 11) == 11);
        /* a rectangle's three corners (RECT_LIST, 8) become a quad: x, y, s, t and a packed colour that stays */
        float corner[2][3][4] = {{{64, 0, 96, 32}, {0, 0, 32, 32}, {0, 64, 32, 96}}, {{8, 4, 0, 0}, {8, 2, 0, 1}, {9, 2, 1, 3}}};
        uint32_t rect[1 + 8 * 5] = {6u << 16 | 0x138};
        for (int q = 0; q < 2; q++)
            for (int v = 0; v < 3; v++) {
                memcpy(&rect[1 + (3 * q + v) * 5], corner[q][v], 16);
                rect[1 + (3 * q + v) * 5 + 4] = 0xff102030;
            }
        assert(optics_r200_primitive(rect, 1 + 6 * 5) == 1 + 8 * 5 && rect[0] == (8u << 16 | 0x13d));
        float fourth[2][4];
        memcpy(fourth[0], &rect[1 + 3 * 5], 16);
        memcpy(fourth[1], &rect[1 + 7 * 5], 16);
        assert(fourth[0][0] == 64 && fourth[0][1] == 64 && fourth[0][2] == 96 && fourth[0][3] == 96);
        assert(fourth[1][0] == 9 && fourth[1][1] == 4 && fourth[1][2] == 1 && fourth[1][3] == 2); /* 0 + 3 - 1: all three differ */
        assert(rect[1 + 3 * 5 + 4] == 0xff102030 && rect[1 + 7 * 5 + 4] == 0xff102030);
        assert(!memcmp(&rect[1 + 4 * 5], corner[1][0], 16) && !memcmp(&rect[1 + 2 * 5], corner[0][2], 16));
    }
    { /* polygon stipple rows: RE_STIPPLE_ADDR, then RE_STIPPLE_DATA fills the next row each (u423) */
        optics_r200_write(r, 0x1cc8, 0);
        for (uint32_t i = 0; i < 32; i++)
            optics_r200_write(r, 0x1ccc, 0x01000000u * i);
        optics_r200_write(r, 0x1cc8, 30);
        optics_r200_write(r, 0x1ccc, 0xaaaaaaaa);
        optics_r200_write(r, 0x1ccc, 0x55555555);
        optics_r200_write(r, 0x1ccc, 0x12345678); /* wraps to row 0 */
        const uint32_t *row = optics_r200_stipple(r);
        assert(row[0] == 0x12345678 && row[1] == 0x01000000 && row[29] == 0x1d000000 && row[30] == 0xaaaaaaaa &&
               row[31] == 0x55555555);
    }
    optics_r200_destroy(r);
    printf("PASS: R200 Quartz Extreme quad through the R300 builder: target, clip, texture, alpha test, blending, programs, "
           "positions, texture coordinates\n");
    return 0;
}
