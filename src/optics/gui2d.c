/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gui2d.h"
#include <errno.h>
#include <string.h>

/* A register's two 16-bit halves exchanged (X_Y forms to Y_X). */
static uint32_t swap_xy(uint32_t v) {
    return (v << 16) | (v >> 16);
}
/* A 14-bit signed coordinate. */
static int coord(uint32_t v) {
    return (int)((v & 0x3fff) ^ 0x2000) - 0x2000;
}
/* A PITCH_OFFSET register: offset in 1 KiB units, pitch in 64-byte units, tiling in bits 31:30. */
static PtGui2dSurface unpack(uint32_t v) {
    return (PtGui2dSurface){(v & 0x3fffff) << 10, ((v >> 22) & 255) * 64, v >> 30};
}
void pt_gui2d_init(PtGui2d *s, uint32_t *staging, size_t words) {
    memset(s, 0, sizeof *s);
    s->host = staging;
    s->capacity = words;
    s->default_br = s->clip_br = s->src_br = 0x1fff1fff;
    s->cmp_mask = s->write_mask = s->cmp_mask_reg = s->write_mask_reg = UINT32_MAX;
    s->direction = 3;
}
/* GMC_CLR_CMP_CNTL_DIS (bit 28) and GMC_WR_MSK_DIS (bit 30) switch the colour compare and the write mask off while
 * they are set, whatever order the registers come in: Mac OS 9's ATI Accelerator writes CLR_CMP_CNTL after a GMC with
 * bit 28 (MacBench Publishing Graphics, u758zzk8c: the compare taken as on, 84 fills refused). */
/* CLR_CMP_CNTL's source select 3 is refused only with a compare function on: off (GMC bit 28 or functions 0) the select
 * means nothing - the accelerator's fills carry 0x03000505 under bit 28 (u758zzm0). */
static void in_effect(PtGui2d *s) {
    s->cmp = (s->gmc & (1u << 28)) ? s->cmp_reg & ~0x707u : s->cmp_reg;
    s->write_mask = (s->gmc & (1u << 30)) ? UINT32_MAX : s->write_mask_reg;
    s->cmp_mask = (s->gmc & (1u << 30)) ? UINT32_MAX : s->cmp_mask_reg;
}
/* DP_GUI_MASTER_CNTL: datatype, ROP, brush and source; the surfaces and clips its bits do not give explicitly fall back
 * to the defaults. */
static void master(PtGui2d *s, uint32_t v) {
    s->datatype = (s->datatype & (1u << 29)) | ((v >> 8) & 15) | ((v & 0xf0) << 4) | ((v & 0x3000) << 4) |
                  ((v & (1u << 27)) >> 9) | ((v & 0xc000) << 16);
    s->mix = (v & 0xff0000) | ((v >> 16) & 0x700);
    if (!(v & 1))
        s->src = s->def;
    if (!(v & 2))
        s->dst = s->def;
    if (!(v & 4))
        s->src_br = s->default_br;
    if (!(v & 8)) {
        s->clip_tl = 0;
        s->clip_br = s->default_br;
    }
    s->gmc = v;
    in_effect(s);
    if (v & (1u << 31))
        s->brush_xy = 0;
}
/* Whether a width x height rectangle at x, y lies inside the surface's pitch and the memory. */
static int fits(PtGui2dMemory m, PtGui2dSurface surf, int x, int y, unsigned width, unsigned height, unsigned bytes) {
    if (x < 0 || y < 0 || ((uint64_t)(unsigned)x + width) * bytes > surf.pitch)
        return 0;
    uint64_t end =
            surf.offset + ((uint64_t)(unsigned)y + height - 1) * surf.pitch + ((uint64_t)(unsigned)x + width) * bytes;
    return end <= m.size;
}
/* The address of pixel x, y of a surface. */
static uint8_t *pixel(PtGui2dMemory m, PtGui2dSurface surf, int x, int y, unsigned bytes) {
    return m.bytes + ((size_t)surf.offset + (size_t)y * surf.pitch + (size_t)x * bytes);
}
/* A pixel of `bytes` bytes, little- or big-endian. */
static uint32_t get_pixel(const uint8_t *p, unsigned bytes, int big) {
    uint32_t v = 0;
    for (unsigned i = 0; i < bytes; i++)
        v |= (uint32_t)p[big ? bytes - 1 - i : i] << (i * 8);
    return v;
}
static void put_pixel(uint8_t *p, unsigned bytes, int big, uint32_t v) {
    for (unsigned i = 0; i < bytes; i++) {
        p[big ? bytes - 1 - i : i] = (uint8_t)v;
        v >>= 8;
    }
}
/* Evaluate the three-input truth table by choosing D, S and P in turn. */
static uint32_t mix(unsigned rop, uint32_t p, uint32_t s, uint32_t d) {
    uint32_t row[4];
    for (unsigned i = 0; i < 4; i++, rop >>= 2)
        row[i] = ((rop & 1) ? ~d : 0) | ((rop & 2) ? d : 0);
    return (~p & ((~s & row[0]) | (s & row[1]))) | (p & ((~s & row[2]) | (s & row[3])));
}
/* The colour compare functions modelled: always, never, equal, not equal (0, 1, 4, 5). */
static int supported_cmp(unsigned f) {
    return f == 0 || f == 1 || f == 4 || f == 5;
}
/* Whether a pixel passes the colour compare: function 4 equal, 5 not equal (under the mask), 0 always. */
static int passes(unsigned f, uint32_t value, uint32_t key, uint32_t mask) {
    int eq = ((value ^ key) & mask) == 0;
    return !f || (f == 4 && eq) || (f == 5 && !eq);
}
/* Words of host data a width x height operation takes: packed pixels (type 3) or mono bits by 32-bit row. */
static size_t host_words(unsigned w, unsigned h, unsigned type, unsigned bytes) {
    if (type == 3)
        return ((size_t)w * h * bytes + 3) / 4;
    return (size_t)((w + 31) / 32) * h;
}
/* Pixel x, y of the host data: a colour (type 3, byte-swapped when the datatype asks) or a mono bit as the source
 * foreground or background; *skip for a transparent 0 (type 1). */
static uint32_t host_pixel(const PtGui2d *s, unsigned x, unsigned y, unsigned w, unsigned type, unsigned bytes,
                           int *skip) {
    if (type != 3) {
        size_t idx = (size_t)y * ((w + 31) / 32) + x / 32;
        unsigned shift = (3 - (x / 8) % 4) * 8 + ((s->datatype & (1u << 30)) ? x % 8 : 7 - x % 8);
        int set = (s->host[idx] >> shift) & 1;
        *skip = type == 1 && !set;
        return set ? s->src_fg : s->src_bg;
    }
    size_t off = ((size_t)y * w + x) * bytes;
    uint32_t word = s->host[off / 4], result = word >> ((4 - bytes - (off % 4)) * 8);
    if ((s->datatype & (1u << 29)) && bytes == 2)
        result = ((result & 255) << 8) | ((result >> 8) & 255);
    if ((s->datatype & (1u << 29)) && bytes == 4)
        result = (result >> 24) | ((result >> 8) & 0xff00) | ((result << 8) & 0xff0000) | (result << 24);
    return result;
}
/* The brush at x, y: solid (13, 15), colour 8 x 8 (10), or mono 8 x 8 as foreground and background; *skip for a
 * transparent 0 (type 1). */
static uint32_t brush_pixel(const PtGui2d *s, unsigned brush, int x, int y, unsigned bytes, int *skip) {
    if (brush == 13 || brush == 15)
        return s->brush_fg;
    unsigned col = ((unsigned)x + (s->brush_xy & 7)) & 7, row = ((unsigned)y + ((s->brush_xy >> 8) & 7)) & 7;
    if (brush == 10) {
        unsigned offset = (row * 8 + col) * bytes;
        return s->brush[offset / 4] >> ((offset % 4) * 8);
    }
    unsigned shift = (row % 4) * 8 + ((s->datatype & (1u << 30)) ? col : 7 - col);
    int set = (s->brush[row / 4] >> shift) & 1;
    *skip = brush == 1 && !set;
    return set ? s->brush_fg : s->brush_bg;
}
/* The dirty box grows to hold x, y. */
static void include_pixel(PtGui2dRect *r, int x, int y) {
    if (!r->width) {
        *r = (PtGui2dRect){x, y, 1, 1};
        return;
    }
    int right = r->x + r->width, bottom = r->y + r->height;
    if (x < r->x)
        r->x = x;
    if (y < r->y)
        r->y = y;
    if (x >= right)
        right = x + 1;
    if (y >= bottom)
        bottom = y + 1;
    r->width = right - r->x;
    r->height = bottom - r->y;
}
static int draw(PtGui2d *s, PtGui2dMemory m, PtGui2dRect *dirty, int host_ready) {
    unsigned w = s->extent & 0x3fff, h = (s->extent >> 16) & 0x3fff;
    if (!w || !h)
        return 0;
    unsigned fmt = s->datatype & 15, bytes = fmt == 2 || fmt == 7 ? 1 : fmt == 3 || fmt == 4 ? 2 : fmt == 6 ? 4 : 0;
    unsigned type = (s->datatype >> 16) & 7, brush = (s->datatype >> 8) & 15, source = (s->mix >> 8) & 7,
             rop = (s->mix >> 16) & 255;
    unsigned select = (s->cmp >> 24) & 3, sf = s->cmp & 7, df = (s->cmp >> 8) & 7;
    int src_cmp = (select == 1 || select == 2) && sf, dst_cmp = (select == 0 || select == 2) && df;
    int use_s = ((rop ^ (rop >> 2)) & 0x33) || src_cmp, use_p = ((rop ^ (rop >> 4)) & 15) != 0;
    int mem = use_s && source == 2, host = source == 3;
    if (!bytes || s->dst.tile || (s->direction & 0x18) || (mem && s->src.tile) || (select == 3 && (sf || df)) ||
        (src_cmp && !supported_cmp(sf)) || (dst_cmp && !supported_cmp(df)) || (use_s && !mem && !host) ||
        (mem && type != 3) || (host && type != 0 && type != 1 && type != 3) ||
        (use_p && brush != 0 && brush != 1 && brush != 10 && brush != 13 && brush != 15))
        return ENOTSUP;
    int ax = coord(s->dst_xy), ay = coord(s->dst_xy >> 16), bx = coord(s->src_xy), by = coord(s->src_xy >> 16);
    int step_x = (s->direction & 1) ? 1 : -1, step_y = (s->direction & 2) ? 1 : -1;
    int left = step_x < 0 ? 1 - (int)w : 0, top = step_y < 0 ? 1 - (int)h : 0;
    if (!m.bytes || !fits(m, s->dst, ax + left, ay + top, w, h, bytes) ||
        (mem && !fits(m, s->src, bx + left, by + top, w, h, bytes)))
        return ERANGE;
    if (host && !host_ready) {
        size_t needed = host_words(w, h, type, bytes);
        if (!s->host || needed > s->capacity)
            return ENOSPC;
        s->needed = needed;
        s->used = 0;
        return 0;
    }
    unsigned mask = s->write_mask;
    if (bytes == 1)
        mask &= 255;
    if (bytes == 2)
        mask &= 65535; /* 1555 has a stored high bit. */
    for (unsigned j = 0; j < h; j++) {
        int dy = ay + step_y * (int)j, sy = by + step_y * (int)j;
        if (dy < coord(s->clip_tl >> 16) || dy >= coord(s->clip_br >> 16) || (mem && sy >= coord(s->src_br >> 16)))
            continue;
        for (unsigned i = 0; i < w; i++) {
            int dx = ax + step_x * (int)i, sx = bx + step_x * (int)i;
            if (dx < coord(s->clip_tl) || dx >= coord(s->clip_br) || (mem && sx >= coord(s->src_br)))
                continue;
            uint8_t *dst = pixel(m, s->dst, dx, dy, bytes);
            uint32_t d = get_pixel(dst, bytes, m.big_endian), src = 0, p = 0;
            int skip = 0;
            if (host)
                src = host_pixel(s, i, j, w, type, bytes, &skip);
            if (skip)
                continue;
            if (mem)
                src = get_pixel(pixel(m, s->src, sx, sy, bytes), bytes, m.big_endian);
            if (use_p)
                p = brush_pixel(s, brush, dx, dy, bytes, &skip);
            unsigned cm = s->cmp_mask & (bytes == 1 ? 255u : bytes == 2 ? 65535u : UINT32_MAX);
            if (skip || (src_cmp && !passes(sf, src, s->cmp_src, cm)) || (dst_cmp && !passes(df, d, s->cmp_dst, cm)))
                continue;
            uint32_t result = (mix(rop, p, src, d) & mask) | (d & ~mask);
            if (result != d) {
                put_pixel(dst, bytes, m.big_endian, result);
                include_pixel(dirty, dx, dy);
            }
        }
    }
    return 0;
}
int pt_gui2d_write(PtGui2d *s, PtGui2dMemory m, unsigned reg, uint32_t v, PtGui2dRect *dirty) {
    if (!s || !dirty || (reg & 3))
        return EINVAL;
    *dirty = (PtGui2dRect){0};
    if (reg >= 0x17c0 && reg <= 0x17e0) {
        if (!s->needed)
            return EINVAL;
        if (reg == 0x17e0 && s->used + 1 != s->needed) {
            s->needed = s->used = 0;
            return EMSGSIZE;
        }
        s->host[s->used++] = v;
        if (s->used < s->needed)
            return 0;
        s->used = s->needed = 0;
        return draw(s, m, dirty, 1);
    }
    if (s->needed)
        return EBUSY;
    if (reg >= 0x1480 && reg <= 0x157c) {
        s->brush[(reg - 0x1480) / 4] = v;
        return 0;
    }
    switch (reg) {
    case 0x146c:
        master(s, v);
        break;
    case 0x16c4:
        s->datatype = v;
        break;
    case 0x16c8:
        s->mix = v;
        break;
    case 0x16c0:
        s->direction = v;
        break;
    case 0x16cc:
        s->write_mask_reg = v;
        in_effect(s);
        break;
    case 0x1474:
        s->brush_xy = v;
        break;
    case 0x1478:
        s->brush_bg = v;
        break;
    case 0x147c:
        s->brush_fg = v;
        break;
    case 0x15dc:
        s->src_bg = v;
        break;
    case 0x15d8:
        s->src_fg = v;
        break;
    case 0x15c0:
        s->cmp_reg = v;
        in_effect(s);
        break;
    case 0x15c4:
        s->cmp_src = v;
        break;
    case 0x15c8:
        s->cmp_dst = v;
        break;
    case 0x15cc:
        s->cmp_mask_reg = v;
        in_effect(s);
        break;
    case 0x16e0:
        s->def = unpack(v);
        break;
    case 0x16e4:
        s->def.pitch = v;
        break;
    case 0x1404:
        s->dst.offset = v;
        break;
    case 0x1408:
        s->dst.pitch = v;
        break;
    case 0x142c:
        s->dst = unpack(v);
        break;
    case 0x15ac:
        s->src.offset = v;
        break;
    case 0x15b0:
        s->src.pitch = v;
        break;
    case 0x1428:
        s->src = unpack(v);
        break;
    case 0x1414:
        s->src_xy = (s->src_xy & 0xffff0000u) | (v & 0x3fff);
        break;
    case 0x1418:
        s->src_xy = (s->src_xy & 0xffffu) | ((v & 0x3fff) << 16);
        break;
    case 0x141c:
        s->dst_xy = (s->dst_xy & 0xffff0000u) | (v & 0x3fff);
        break;
    case 0x1420:
        s->dst_xy = (s->dst_xy & 0xffffu) | ((v & 0x3fff) << 16);
        break;
    case 0x1410:
        s->extent = (s->extent & 0xffffu) | ((v & 0x3fff) << 16);
        break;
    case 0x140c:
        s->extent = (s->extent & 0xffff0000u) | (v & 0x3fff);
        return draw(s, m, dirty, 0);
    case 0x1438:
        s->dst_xy = v;
        break;
    case 0x1594:
        s->dst_xy = swap_xy(v);
        break;
    case 0x1434:
        s->src_xy = v;
        break;
    case 0x1590:
        s->src_xy = swap_xy(v);
        break;
    case 0x1640: /* SC_LEFT */
        s->clip_tl = (s->clip_tl & 0xffff0000u) | (v & 0x3fff);
        break;
    case 0x1644: /* SC_RIGHT */
        s->clip_br = (s->clip_br & 0xffff0000u) | (v & 0x3fff);
        break;
    case 0x1648: /* SC_TOP */
        s->clip_tl = (s->clip_tl & 0xffffu) | ((v & 0x3fff) << 16);
        break;
    case 0x164c: /* SC_BOTTOM */
        s->clip_br = (s->clip_br & 0xffffu) | ((v & 0x3fff) << 16);
        break;
    case 0x16ec:
        s->clip_tl = v;
        break;
    case 0x16f0:
        s->clip_br = v;
        break;
    case 0x16f4:
        s->src_br = v;
        break;
    case 0x16e8:
        s->default_br = v;
        break;
    case 0x143c:
    case 0x1598:
        s->extent = reg == 0x143c ? v : swap_xy(v);
        return draw(s, m, dirty, 0);
    default:
        return ENOTSUP;
    }
    return 0;
}
