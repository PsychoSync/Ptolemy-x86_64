/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Single-chip pixel pipeline, Napalm r1.13 sections 8.18 and 8.20-8.52. */
#include "vsa100_pixel.h"
#include <stddef.h>
#include <string.h>

static unsigned bytes(const PtVsa100 *v) {
    return pt_vsa_bytes(v->r3[RENDER]);
}
int pt_vsa_addr(uint32_t base, uint32_t stride, unsigned n, uint32_t sli, int x, int y, unsigned *out) {
    if (x < 0 || y < 0 || x >= 4096 || y >= 4096)
        return 0;
    unsigned bx = (unsigned)x * n;
    uint64_t at = base & 0x3fffff0, line = pt_vsa_sli_row(sli, (unsigned)y);
    if (stride & 0x8000)
        at += ((line / 32) * (stride & 127) + bx / 128) * 4096 + (line % 32) * 128 + bx % 128;
    else
        at += line * (stride & 0x3ff0) + bx;
    if (at + n > PT_VSA_RAM)
        return 0;
    *out = (unsigned)at;
    return 1;
}
static int addr(const PtVsa100 *v, int aux, int x, int y, unsigned *out) {
    unsigned reg = aux ? AUX_BASE : COLOR_BASE;
    return pt_vsa_addr(v->raster.secondary_pass ? v->raster.secondary[aux] : v->r3[reg], v->r3[reg + 1], bytes(v),
                       v->r3[SLI], x, y, out);
}
/* n bytes of the card's memory at a, little-endian. */
static uint32_t loadword(const PtVsa100 *v, unsigned a, unsigned n) {
    uint32_t z = 0;
    for (unsigned i = 0; i < n; i++)
        z |= (uint32_t)v->ram[a + i] << (8 * i);
    return z;
}
static void storeword(PtVsa100 *v, unsigned a, unsigned n, uint32_t z) {
    for (unsigned i = 0; i < n; i++)
        v->ram[a + i] = (uint8_t)(z >> (8 * i));
}
void pt_vsa_state(const PtVsa100 *v, PtVsaState *s) {
    const uint32_t *r = v->r3;
    *s = (PtVsaState){.fbz = r[FBZ],
                      .path = r[PATH],
                      .alpha = r[ALPHA],
                      .fog = r[FOG],
                      .render = r[RENDER],
                      .stencil = r[STENCIL],
                      .st_op = r[ST_OP],
                      .combine = r[COMBINE],
                      .clip_x = r[CLIPX],
                      .clip_y = r[CLIPY],
                      .clip_x1 = r[CLIPX1],
                      .clip_y1 = r[CLIPY1],
                      .sli = r[SLI],
                      .aa = r[AA],
                      .color0 = r[COLOR0],
                      .color1 = r[COLOR1],
                      .za = r[ZA],
                      .key = r[KEY],
                      .range = r[RANGE],
                      .fog_color = r[FOG_COLOR],
                      .stipple = r[STIPPLE],
                      .y_origin = r[RENDER] & 4 ? (r[RENDER] >> 3) & 4095 : (v->io[4] >> 18) & 4095};
    memcpy(s->fog_table, r + FOG_TABLE, sizeof s->fog_table);
}
static int refuse(PtVsa100 *v, unsigned reg) {
    v->raster.refused_reg = reg * 4;
    v->raster.refused_value = v->r3[reg];
    return 0;
}
int pt_vsa_pixel_state(PtVsa100 *v, int raster) {
    const uint32_t *r = v->r3;
    unsigned rm = r[RENDER] & 3;
    if (rm == 3 || (rm == 1 && ((r[RENDER] >> 15) & 3) == 3))
        return refuse(v, RENDER);
    if (!raster)
        return 1;
    if (rm != 2 && (r[FBZ] & (1u << 19)) && (r[FBZ] & 512) && (r[ALPHA] & 16)) {
        unsigned sf = (r[ALPHA] >> 8) & 15, df = (r[ALPHA] >> 12) & 15;
        /* Source factors 2 and 6 use destination RGB. Destination alpha is independent of dithering. */
        if (df || sf == 2 || sf == 6)
            return refuse(v, FBZ);
    }
    if ((r[STENCIL] & (1u << 24)) && rm == 2 && (r[ST_OP] & 0x888))
        return refuse(v, ST_OP);
    if (((r[COMBINE] >> 14) & 3) == 3 || ((r[COMBINE] >> 26) & 3) == 3)
        return refuse(v, COMBINE);
    if (r[ALPHA] & 16) {
        for (unsigned i = 0; i < 4; i++) {
            unsigned f = (r[ALPHA] >> (8 + i * 4)) & 15;
            if (i < 2     ? (f > 9 && f != 15)
                : rm != 2 ? (f != 0 && f != 4)
                          : (f != 0 && f != 1 && f != 3 && f != 4 && f != 5 && f != 7))
                return refuse(v, ALPHA);
        }
    }
    if (rm == 2 && (r[FBZ] & 8))
        v->raster.w24_approx++;
    return 1;
}
int pt_vsa_fill(PtVsa100 *v, unsigned cmd) {
    uint32_t *r = v->r3;
    unsigned n = bytes(v), mode = r[FBZ], cmask = mode & 512 ? pt_vsa_color_mask(r[RENDER]) : 0;
    unsigned dz = n == 4 ? 0xffffffu : 0xffffu;
    unsigned amask = (mode & 1024 ? dz : 0) | (n == 4 && ((r[STENCIL] >> 16) & 255) ? 0xff000000u : 0);
    if (!pt_vsa_pixel_state(v, 0))
        return 0;
    PtVsaState s;
    pt_vsa_state(v, &s);
    /* SDRAM ignores the SGRAM blockwrite override. Napalm 8.26 leaves rotated FASTFILL
       dithering undefined; a full-scale or zero channel is independent of the matrix. */
    int dither = (mode & 256) && ((v->io[7] & (1u << 30)) || !(cmd & 1));
    if ((r[RENDER] & (1u << 25)) && n == 2 && cmask && dither) {
        for (unsigned i = 0; i < 3; i++) {
            unsigned c = pt_vsa_ch(r[COLOR1], i);
            if (c != 0 && c != 255)
                return refuse(v, RENDER);
        }
    }
    /* Among the triangles of a batch when the batch takes it (pt_vsa_pipe_fill): drawn with them, in its turn - a
     * fill a frame ended the batch and went over the frame on the CPU, 5-10 % of the vCPU thread in UT (FROM-CLAUDE
     * 6.12-6). A state a batch does not draw (AA with its second pass) has the batch drawn first. */
    PtVsaTri fill = {.flags = PT_VSA_TRI_FILL | (dither ? PT_VSA_TRI_DITHER : 0) |
                              ((v->raster.secondary_pass ? v->raster.secondary[0] == v->raster.secondary[1]
                                                         : r[COLOR_BASE] == r[AUX_BASE]) &&
                                               r[COLOR_STRIDE] == r[AUX_STRIDE]
                                       ? PT_VSA_TRI_AUX
                                       : 0)};
    if (pt_vsa_gpu_triangle(v, &fill, &s))
        return 1;
    for (int y = (r[CLIPY] >> 16) & 4095; y < (int)(r[CLIPY] & 4095); y++)
        for (int x = (r[CLIPX] >> 16) & 4095; x < (int)(r[CLIPX] & 4095); x++) {
            if (!pt_vsa_second_clip(&s, x, y) || !pt_vsa_owns_line(r[SLI], y))
                continue;
            int yy = pt_vsa_row(&s, y, mode & (1u << 17));
            unsigned ca = 0, aa = 0;
            if ((cmask && !addr(v, 0, x, yy, &ca)) || (amask && !addr(v, 1, x, yy, &aa)))
                return 0;
            uint32_t c = r[COLOR1];
            if (n == 2)
                c = (c & 0xffffff) | (r[ZA] & 0xff000000);
            c = pt_vsa_pack(&s, c, x, y, (unsigned)dither, v->raster.secondary_pass);
            if (cmask) {
                uint32_t old = loadword(v, ca, n);
                storeword(v, ca, n, (old & ~cmask) | (c & cmask));
            }
            if (amask) {
                uint32_t old = loadword(v, aa, n), a = (r[ZA] & dz) | ((r[STENCIL] & 255) << 24);
                storeword(v, aa, n, (old & ~amask) | (a & amask));
            }
            pt_vsa_count(v, PIX_OUT);
        }
    return 1;
}
int pt_vsa_fragment(PtVsa100 *v, PtVsaState *s, int x, int y, uint32_t iter, uint32_t tex, unsigned z, int64_t w,
                    int lfb) {
    uint32_t *r = v->r3, fbz = s->fbz;
    unsigned n = bytes(v), ca = 0, aa = 0;
    int yy = pt_vsa_row(s, y, fbz & (1u << 17));
    int uses_aux = pt_vsa_uses_aux(s), uses_color = pt_vsa_uses_color(s);
    int mapped = (!uses_aux || addr(v, 1, x, yy, &aa)) && (!uses_color || addr(v, 0, x, yy, &ca));
    PtVsaPixel p = pt_vsa_pipe_pixel(s, x, y, iter, tex, z, w, mapped && uses_color ? loadword(v, ca, n) : 0,
                                     mapped && uses_aux ? loadword(v, aa, n) : 0, lfb, v->raster.secondary_pass);
    if (p.flags & PT_VSA_PX_ADVANCE)
        r[STIPPLE] = s->stipple = (s->stipple << 1) | (s->stipple >> 31);
    if ((p.flags & PT_VSA_PX_LIVE) && !mapped)
        return 0;
    if (p.flags & PT_VSA_PX_AUX)
        storeword(v, aa, n, p.aux);
    if (p.flags & PT_VSA_PX_COLOR)
        storeword(v, ca, n, p.color);
    static const unsigned counter[] = {CHROMA_FAIL, DEPTH_FAIL, ALPHA_FAIL, PIX_OUT, ST_FAIL};
    for (unsigned i = 0; i < 5; i++)
        if (p.flags & (PT_VSA_PX_CHROMA_FAIL << i))
            pt_vsa_count(v, counter[i]);
    return 1;
}

int pt_vsa100_lfb_stalled(PtVsa100 *); /* vsa100_3d.c */
/* pt_vsa100_lfb3d_*: the raw 565 mode they take (pt_vsa100.h) - pt_vsa_3d_lfb's path for it, inverted and in bulk. */
unsigned pt_vsa100_lfb3d_why(PtVsa100 *v) {
    uint32_t *r = v->r3, m = r[LFB];
    return ((m & 15) != 0) | !!(m & 256) << 1 | !!((m >> 9) & 3) << 2 | (bytes(v) != 2) << 3 |
           !!(r[RENDER] & (1u << 25)) << 4 | !!(r[AA] & (1u << 28)) << 5 |
           !(r[CHIPMASK] & (1u << (v->raster.chip_id & 31))) << 6 | !pt_vsa_pixel_state(v, 0) << 7 |
           !!pt_vsa100_lfb_stalled(v) << 8;
}
static int lfb_raw565(PtVsa100 *v) {
    return !(pt_vsa100_lfb3d_why(v) & 0xff);
}
static unsigned lfb_index(uint32_t m, uint32_t off) { /* a 2-byte write's pixel (pt_vsa_3d_lfb) */
    return off / 2 ^ (!!(m & 2048) != !!(m & 4096));
}
int pt_vsa100_lfb3d_peek(PtVsa100 *v, uint32_t at, uint8_t *to, uint32_t n) {
    uint32_t m = v->r3[LFB];
    if (!lfb_raw565(v) || pt_vsa100_lfb_stalled(v))
        return 0;
    PtVsaState s;
    pt_vsa_state(v, &s);
    for (uint32_t k = 0; k + 1 < n; k += 2) {
        unsigned index = lfb_index(m, at + k), x = index % 2048, y = index / 2048, ca = 0;
        unsigned lo = addr(v, 0, (int)x, pt_vsa_row(&s, (int)y, m & 8192), &ca) ? loadword(v, ca, 2) : 0;
        if (m & 4096)
            lo = __builtin_bswap16((uint16_t)lo);
        to[k] = (uint8_t)lo;
        to[k + 1] = (uint8_t)(lo >> 8);
    }
    return 1;
}
int pt_vsa100_lfb3d_replay(PtVsa100 *v, uint32_t at, const uint8_t *now, const uint8_t *was, uint32_t n) {
    uint32_t *r = v->r3, m = r[LFB];
    if (!lfb_raw565(v))
        return 0;
    PtVsaState s;
    pt_vsa_state(v, &s);
    for (uint32_t k = 0; k + 1 < n; k += 2) {
        if (now[k] == was[k] && now[k + 1] == was[k + 1])
            continue;
        unsigned lo = now[k] | (unsigned)now[k + 1] << 8, index = lfb_index(m, at + k), x = index % 2048,
                 y = index / 2048, ca = 0;
        if (m & 4096)
            lo = __builtin_bswap16((uint16_t)lo);
        if (!pt_vsa_owns_line(r[SLI], (int)y) || !addr(v, 0, (int)x, pt_vsa_row(&s, (int)y, m & 8192), &ca))
            continue;
        uint32_t c = (pt_vsa_expand16(lo, 0) & 0xffffff) | (r[ZA] & 0xff000000);
        storeword(v, ca, 2, pt_vsa_pack(&s, c, (int)x, (int)y, r[FBZ] & 256, v->raster.secondary_pass));
        pt_vsa_count(v, PIX_OUT);
    }
    return 1;
}
/* LFB and the render target have independent strides and formats (section 8.24). */
int pt_vsa_3d_lfb(PtVsa100 *v, uint32_t off, unsigned size, int write, uint32_t *word) {
    uint32_t *r = v->r3, m = r[LFB], fmt = m & 15, rm = r[RENDER] & 3;
    unsigned n = bytes(v);
    if ((size != 2 && size != 4) || (off & (size - 1)) || !pt_vsa_pixel_state(v, write && (m & 256)))
        return 0;
    if (write && (r[RENDER] & (1u << 25)))
        return refuse(v, RENDER);
    PtVsaState s;
    pt_vsa_state(v, &s);
    if (!write) {
        /* The native color surface is visible in physical component order. */
        unsigned pixel = off / n, x = pixel % 2048, y = pixel / 2048, a;
        if (!addr(v, 0, x, pt_vsa_row(&s, (int)y, m & 8192), &a) || a + (off % n) + size > PT_VSA_RAM)
            return 0;
        *word = loadword(v, a + off % n, size);
        return 1;
    }
    int pair = fmt <= 2 || fmt == 15;
    if ((fmt > 2 && fmt < 4) || (fmt > 5 && fmt < 8) || (fmt > 8 && fmt < 12) || (!pair && size != 4))
        return 0;
    unsigned lanes = (m >> 9) & 3;
    uint32_t val = *word;
    if (m & 4096)
        val = size == 4 ? __builtin_bswap32(val) : __builtin_bswap16((uint16_t)val);
    if (size == 4 && (m & 2048) && fmt != 4 && fmt != 5 && fmt != 8)
        val = (val << 16) | (val >> 16);
    unsigned index = off / (pair ? 2 : 4);
    if (size == 2 && (!!(m & 2048) != !!(m & 4096)))
        index ^= 1;
    unsigned dz = n == 4 ? 0xffffff : 65535;
    for (unsigned i = 0; i < (pair ? size / 2 : 1); i++, index++) {
        unsigned x = index % 2048, y = index / 2048;
        if (!pt_vsa_owns_line(r[SLI], (int)y))
            continue;
        unsigned lo = pair ? (val >> (i * 16)) & 65535 : val & 65535;
        uint32_t c = r[COLOR1], z = r[ZA] & dz;
        unsigned k = fmt >= 12 ? fmt - 12 : fmt;
        if (fmt == 8)
            z = val >> (n == 4 ? 8 : 16);
        if (fmt >= 12) {
            unsigned d = fmt == 15 ? lo : val >> 16;
            z = n == 4 ? (d << 8) | (d >> 8) : d;
        }
        if (fmt == 4 || fmt == 5) {
            c = lanes & 2 ? (val >> 8) | (val << 24) : val;
        } else if (fmt != 8 && fmt != 15) {
            if (k && (lanes & 2))
                lo = (lo >> 1) | ((lo & 1) << 15);
            c = pt_vsa_expand16(lo, k != 0);
        }
        if (fmt != 8 && fmt != 15 && (lanes & 1))
            c = (c & 0xff00ff00u) | ((c & 255) << 16) | ((c >> 16) & 255);
        if (fmt != 2 && fmt != 5 && fmt != 14)
            c = (c & 0xffffff) | (r[ZA] & 0xff000000);
        if (m & 256) {
            int64_t w = (int64_t)(m & 16384 ? r[ZA] & dz : z) << (n == 4 ? 8 : 16); /* a fraction, 32 bits */
            if (!pt_vsa_fragment(v, &s, (int)x, (int)y, c, 0, z, w, 1))
                return 0;
        } else {
            int yy = pt_vsa_row(&s, (int)y, m & 8192);
            unsigned ca = 0, aa = 0;
            int depth = fmt >= 12 || fmt == 8;
            int write_color = fmt != 8 && fmt != 15;
            int aux_alpha = rm == 0 && (r[FBZ] & (1u << 18));
            int write_aux = aux_alpha ? (fmt == 2 || fmt == 5 || fmt == 14) : depth;
            if ((write_color && !addr(v, 0, x, yy, &ca)) || (write_aux && !addr(v, 1, x, yy, &aa)))
                return 0;
            if (write_color) {
                storeword(v, ca, n, pt_vsa_pack(&s, c, (int)x, (int)y, r[FBZ] & 256, v->raster.secondary_pass));
                pt_vsa_count(v, PIX_OUT);
            }
            if (write_aux) {
                uint32_t d = aux_alpha ? c >> 24 : z;
                if (n == 4)
                    d |= (uint32_t)v->ram[aa + 3] << 24;
                storeword(v, aa, n, d);
            }
        }
    }
    return 1;
}
