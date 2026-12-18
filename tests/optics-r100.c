/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The R100 rewriting (src/optics/r100.c). A: a Quartz Extreme quad as a Radeon 7500 driver would send it - TCL, the
 * projection among the R100's matrix vectors, VC_FORMAT in the packet, one combiner word a unit - against the same quad
 * in the R200 state Tiger's Radeon 9000 driver programs (R69, tests/optics-r200.c): the R200 words come out, and both
 * build the same vertices. B: the Mac OS X 10.1 driver's packet shape - 3D_RNDR_GEN_PRIM without TCL, window
 * coordinates, a fog float after the colour, two projective sets - and the combiner's operations, run through the
 * translated pixel program. */
#include "draw.h"
#include "r100.h"
#include "r200.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static uint32_t bits(float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}
static bool texel(void *ctx, unsigned unit, unsigned op, const float coord[4], float out[4]) {
    (void)op;
    (void)coord;
    const float(*sample)[4] = ctx;
    assert(unit < 2);
    memcpy(out, sample[unit], 4 * sizeof(float));
    return true;
}
static const uint32_t common[][2] = {
        {0x1c14, 0x00000500}, {0x1c18, 0x08000000}, {0x1c38, 0x00801010}, {0x1c3c, 0x00001801}, {0x1c40, 0x00300000},
        {0x1c44, 0x02ff03ff}, {0x1c48, 0x00090400}, {0x1c54, 0x11000000}, {0x1c5c, 0x00600000}, {0x1c68, 0x40404040},
        {0x1d04, 0x00ff00ff}, {0x1d08, 0x000003e0}, {0x1d84, 0xffffffff}, {0x1d98, 0x44000000}, {0x1d9c, 0x44000000},
        {0x1da0, 0xc3c00000}, {0x1da4, 0x43c00000}, {0x1da8, 0x3f000000}, {0x1dac, 0x3f000000}, {0x2140, 0x00000002},
        {0x3218, 0xffffffff}, {0x321c, 0x27210000}, {0x3220, 0x27210000}};
static uint32_t r1[0x10000 / 4], r2[0x10000 / 4];
static const float d[4] = {0.5f, 0.25f, 0.75f, 0.5f},
                   sample[2][4] = {{0.5f, 1, 0.5f, 1}, {0.125f, 0.25f, 0.0625f, 0.25f}};
/* B's triangle with stage 1's two words: the pixel the translated program gives vertex 0. */
static void pixel(OpticsR100 *a, OpticsR200 *r, uint32_t c1, uint32_t a1, float out[4]) {
    const uint32_t format = 0x800043a6, cntl = 0x00030174;
    uint32_t packet[1 + 3 * 14] = {cntl};
    for (unsigned v = 0; v < 3; v++) {
        const float in[14] = {(float)(100 + 200 * (v & 1)),
                              (float)(50 + 100 * (v >> 1)),
                              0.5f,
                              d[0],
                              d[1],
                              d[2],
                              d[3],
                              0.75f,
                              0.5f,
                              0.25f,
                              1,
                              0.125f,
                              0.5f,
                              1};
        for (unsigned k = 0; k < 14; k++)
            packet[1 + 14 * v + k] = bits(in[k]);
    }
    optics_r100_vertices(format, packet + 1, 3);
    assert(packet[4] == bits(0.75f) && packet[5] == bits(d[0]) && packet[8] == bits(d[3]) && packet[9] == bits(0.5f));
    r1[0x1c78 / 4] = c1;
    r1[0x1c7c / 4] = a1;
    optics_r200_changed(r); /* a register changed: the frontend's call */
    const char *why = "";
    const uint32_t *image = optics_r100_image(a, r1, format, cntl, &why), *r3;
    const struct OpticsR300State *st;
    static OpticsDraw t;
    static OpticsVertexOut vo[3];
    if (!image || !optics_r200_translate(r, image, 0x35, &r3, &st, &why) ||
        !optics_draw_build(&t, r3, st, 0x35, packet, sizeof packet / sizeof *packet, NULL, NULL, NULL, &why) ||
        !optics_draw_vertices(&t, vo, &why)) {
        fprintf(stderr, "FAIL: %s\n", why);
        assert(0);
    }
    assert(image[0x20b0 / 4] == 0x300 && !(image[0x2080 / 4] & 1) && image[0x2088 / 4] == 0x1901 &&
           image[0x208c / 4] == 0x1b);
    assert((image[0x2c08 / 4] >> 16 & 7) == 3 && (image[0x2c28 / 4] >> 16 & 7) == 3);
    assert(!(image[0x1c58 / 4] >> 26) && (image[0x1c5c / 4] & 3) == 2); /* the texels' byte order left TXFORMAT */
    assert(vo[1].window[0] == 300 && vo[1].window[1] == 50 && vo[2].window[0] == 100 && vo[2].window[1] == 150);
    PtR2ShaderIO fragment = {0};
    for (unsigned j = 0; j < t.varyings; j++)
        memcpy(fragment.input[t.us_input[j]], vo[0].varying[j], sizeof vo[0].varying[j]);
    memcpy(fragment.constant, t.us_constant, sizeof t.us_constant);
    assert(pt_r2_shader_run(t.us, &t.fi, &fragment, texel, (void *)sample, NULL) == PT_R2_SHADER_OK);
    memcpy(out, fragment.output[0], 4 * sizeof(float));
    optics_draw_free(&t);
}
static float clamp(float v) {
    return v < 0 ? 0 : v > 1 ? 1 : v;
}
int main(void) {
    for (unsigned i = 0; i < sizeof common / sizeof common[0]; i++)
        r1[common[i][0] / 4] = r2[common[i][0] / 4] = common[i][1];
    OpticsR200 *ra = optics_r200_create(), *rb = optics_r200_create();
    OpticsR100 *a = optics_r100_create(ra);
    assert(ra && rb && a && !optics_r100_create(NULL));
    /* A. The R200 side: R69's words. The R100 side: SE_CNTL with the viewport enables, SE_COORD_FMT texel
     * coordinates for set 0 and W0_IS_NOT_1_OVER_W0 (10.1's driver writes 0x04010100), TXFORMAT with
     * PERSPECTIVE_ENABLE, MODULATE in one word (current x texel; alpha: diffuse x TFACTOR) with CLAMP_TX, the
     * projection as matrix 8 = vectors 32-35, and PP_CNTL with STIPPLE_ENABLE and PATTERN_ENABLE, which are RE_CNTL's
     * on the R200. */
    static const uint32_t s200[][2] = {{0x1c4c, 0x1800aadf}, {0x1c50, 0x0000000a}, {0x1c58, 0x000000c6},
                                       {0x2080, 0x00240001}, {0x2088, 0x00001801}, {0x208c, 0x00000002},
                                       {0x20b0, 0x0000143f}, {0x2238, 0x110e0b08}, {0x2f00, 0x00000144},
                                       {0x2f04, 0x00011000}, {0x2f08, 0x00000104}, {0x2f0c, 0x00011000}},
                          s100[][2] = {{0x1c38, 0x00801015}, {0x1c4c, 0x1b00aadf}, {0x1c50, 0x00010100},
                                       {0x1c58, 0x800000c6}, {0x2260, 0x00000008}, {0x1c60, 0x00800142},
                                       {0x1c64, 0x00800042}};
    for (unsigned i = 0; i < sizeof s200 / sizeof s200[0]; i++)
        r2[s200[i][0] / 4] = s200[i][1];
    for (unsigned i = 0; i < sizeof s100 / sizeof s100[0]; i++)
        r1[s100[i][0] / 4] = s100[i][1];
    static const float ortho[16] = {2.0f / 1024, 0, 0, -1, 0, -2.0f / 768, 0, 1, 0, 0, -1, 0, 0, 0, 0, 1};
    optics_r200_write(rb, 0x2200, 0x000100a0);
    optics_r100_write(a, 0x2200, 0x00010020);
    for (int i = 0; i < 16; i++) {
        optics_r200_write(rb, 0x2204, bits(ortho[i]));
        optics_r100_write(a, 0x2204, bits(ortho[i]));
    }
    const uint32_t format = 0x80000086, cntl = 0x00040375; /* Z, three colour floats and alpha, ST0; a fan with TCL */
    uint32_t packet[1 + 4 * 9] = {cntl};
    static const float at[4][2] = {{100, 50}, {356, 50}, {356, 306}, {100, 306}},
                       st[4][2] = {{0, 0}, {256, 0}, {256, 256}, {0, 256}};
    for (int v = 0; v < 4; v++) {
        const float in[9] = {at[v][0], at[v][1], 0, d[0], d[1], d[2], d[3], st[v][0], st[v][1]};
        for (int k = 0; k < 9; k++)
            packet[1 + 9 * v + k] = bits(in[k]);
    }
    assert(optics_r100_vertex_dwords(format) == 9 && optics_r100_vertex_dwords(0x800043a6) == 14);
    assert(!optics_r100_vertex_dwords(format | 1u << 3) && !optics_r100_vertex_dwords(1u << 14) &&
           !optics_r100_vertex_dwords(1u << 27));
    const char *why = "";
    const uint32_t *image = optics_r100_image(a, r1, format, cntl, &why), *r3;
    assert(image);
    static const uint16_t same[] = {0x1c38, 0x1c58, 0x2088, 0x208c, 0x20b0, 0x2f00, 0x2f04, 0x2f08, 0x2f0c};
    for (unsigned i = 0; i < sizeof same / sizeof same[0]; i++)
        if (image[same[i] / 4] != r2[same[i] / 4]) {
            fprintf(stderr, "FAIL: %04x is %08x, the R200 driver's word is %08x\n", same[i], image[same[i] / 4],
                    r2[same[i] / 4]);
            return 1;
        }
    assert((image[0x2080 / 4] & 5) == 1 && (image[0x2238 / 4] & 0xff) == 8 && (image[0x1c50 / 4] & 15) == 13);
    const struct OpticsR300State *sta;
    static OpticsDraw ta, tb;
    static OpticsVertexOut va[4], vb[4];
    r2[0x2084 / 4] = cntl;
    if (!optics_r200_translate(ra, image, 0x35, &r3, &sta, &why) ||
        !optics_draw_build(&ta, r3, sta, 0x35, packet, 37, NULL, NULL, NULL, &why) ||
        !optics_draw_vertices(&ta, va, &why) || !optics_r200_translate(rb, r2, 0x35, &r3, &sta, &why) ||
        !optics_draw_build(&tb, r3, sta, 0x35, packet, 37, NULL, NULL, NULL, &why) ||
        !optics_draw_vertices(&tb, vb, &why)) {
        fprintf(stderr, "FAIL: %s\n", why);
        return 1;
    }
    assert(ta.varyings == tb.varyings && va[2].window[0] == 356 && va[2].window[1] == 306);
    for (int v = 0; v < 4; v++) {
        assert(!memcmp(va[v].window, vb[v].window, sizeof va[v].window));
        for (unsigned j = 0; j < ta.varyings; j++)
            assert(!memcmp(va[v].varying[j], vb[v].varying[j], sizeof va[v].varying[j]));
    }
    optics_draw_free(&ta);
    optics_draw_free(&tb);
    /* Jaguar, 5144: four strips at -1/8 through -7/8. Switch modes without uploading vector 123 again. */
    r1[0x1c38 / 4] = 0x00400002;
    r1[0x1c18 / 4] = 0xff;
    r1[0x225c / 4] = 6;
    optics_r100_write(a, 0x2200, 0x00010018);
    for (unsigned i = 0; i < 16; i++)
        optics_r100_write(a, 0x2204, bits(i % 5 == 0));
    optics_r100_write(a, 0x2200, 0x0001007b);
    for (unsigned i = 0; i < 4; i++)
        optics_r100_write(a, 0x2204, bits(i == 1 || i == 2));
    for (unsigned i = 0; i < 4; i++)
        packet[3 + 9 * i] = bits(-(2 * (int)i + 1) / 8.0f);
    for (unsigned pass = 0; pass < 3; pass++) {
        r1[0x2264 / 4] = pass == 1 ? 0x10000100 : 0x10000300;
        optics_r200_changed(ra);
        image = optics_r100_image(a, r1, format, cntl, &why);
        assert(image && optics_r200_translate(ra, image, 0x35, &r3, &sta, &why) &&
               optics_draw_build(&ta, r3, sta, 0x35, packet, 37, NULL, NULL, NULL, &why));
        assert(ta.fog && ta.fog_color[2] == 1 && ta.fog_scale == -1 && ta.fog_offset == 1);
        if (pass == 1) {
            assert(ta.pvs_constant[6][2] == 1); /* exponential path unchanged */
        } else {
            static PtR2ShaderIO io;
            PtR2ShaderError e;
            memcpy(io.constant, ta.pvs_constant, sizeof io.constant);
            for (unsigned i = 0; i < 4; i++) {
                optics_draw_input(&ta, i, io.input);
                assert(pt_r2_shader_execute(ta.pvs, &ta.vi, &io, NULL, NULL, &e) == PT_R2_SHADER_OK);
                assert(io.output[ta.fog_output][3] == 1 - (2 * i + 1) / 8.0f);
            }
        }
        optics_draw_free(&ta);
    }
    r1[0x2264 / 4] = r1[0x225c / 4] = 0;
    r1[0x1c38 / 4] = 0x00801015;
    r1[0x1c18 / 4] = 0x08000000;
    /* TCL off by SE_CNTL_STATUS TCL_BYPASS; a stage that copies its result into a texture register is refused. */
    r1[0x2140 / 4] |= 0x100;
    assert(!(optics_r100_image(a, r1, format, cntl, &why)[0x2080 / 4] & 1));
    r1[0x2140 / 4] &= ~0x100u;
    r1[0x1c60 / 4] |= 1u << 24;
    assert(!optics_r100_image(a, r1, format, cntl, &why) && strstr(why, "texture register"));
    /* B. Window coordinates (SE_COORD_FMT 3, no viewport), units 0 and 1 on sets 0 and 1, unit 0's texels 32-bit
     * swapped (TXFORMAT 27:26 = 2); stage 0 modulates, stage 1 is the operation under test on (current, texel 1). */
    static const uint32_t b100[][2] = {{0x1c38, 0x00003030}, {0x1c4c, 0x1800aadf}, {0x1c50, 0x00000003},
                                       {0x1c58, 0x080000c6}, {0x1c60, 0x00800142}, {0x1c64, 0x00800051},
                                       {0x1c68, 0x80808080}, {0x1c6c, 0x11000000}, {0x1c70, 0x010000c6},
                                       {0x1c74, 0x00700000}, {0x1c80, 0x40404040}, {0x1d0c, 0x00ff00ff},
                                       {0x1d10, 0x000003e0}};
    for (unsigned i = 0; i < sizeof b100 / sizeof b100[0]; i++)
        r1[b100[i][0] / 4] = b100[i][1];
    const float tf = 64 / 255.0f;
    float c0[4], want[4], got[4];
    for (int c = 0; c < 4; c++)
        c0[c] = d[c] * sample[0][c];
    /* colour words: A current (2), B, C texel 1 (12) or TFACTOR (8); alpha words: current 1, texel 1 6, TFACTOR 4 */
    static const struct {
        const char *name;
        uint32_t colour, alpha;
    } op[] = {{"ADD", 0x00813002, 0x00810601},          {"SUBTRACT", 0x00853002, 0x00850601},
              {"ADDSIGNED", 0x00893002, 0x00890601},    {"BLEND", 0x008c204c, 0x008c0416},
              {"MODULATE x 2", 0x00a00182, 0x00a00061}, {"DOT3", 0x00d00182, 0x00810601}};
    for (unsigned k = 0; k < sizeof op / sizeof op[0]; k++) {
        pixel(a, ra, op[k].colour, op[k].alpha, got);
        float dot = 0;
        for (int c = 0; c < 3; c++)
            dot += (2 * c0[c] - 1) * (2 * sample[1][c] - 1);
        for (int c = 0; c < 4; c++) {
            float t1 = sample[1][c];
            want[c] = clamp(k == 0   ? c0[c] + t1
                            : k == 1 ? c0[c] - t1
                            : k == 2 ? c0[c] + t1 - 0.5f
                            : k == 3 ? t1 + (c0[c] - t1) * tf
                            : k == 4 ? 2 * c0[c] * t1
                            : c == 3 ? c0[c] + t1
                                     : dot);
            if (fabsf(got[c] - want[c]) > 1.0f / 256) {
                fprintf(stderr, "FAIL: %s component %d is %f, not %f\n", op[k].name, c, (double)got[c],
                        (double)want[c]);
                return 1;
            }
        }
    }
    optics_r100_destroy(a);
    optics_r200_destroy(ra);
    optics_r200_destroy(rb);
    puts("PASS: R100 as the R200: the Radeon 9000 driver's words and vertices for a TCL quad; a packet without TCL, "
         "with fog and two projective sets; ADD, SUBTRACT, ADDSIGNED, BLEND, 2X and DOT3");
    return 0;
}
