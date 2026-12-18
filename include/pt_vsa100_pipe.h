/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The VSA-100 raster and pixel pipeline and its texture units as one portable source (Napalm r1.13, 8.18,
 * 8.20-8.52, 8.76-8.82 and 20): integers only, no globals, no memory but the card's, which the texture units read
 * through the pointer they are given. The CPU model (vsa100_3d.c, vsa100_pixel.c, vsa100_texture.c) and the Metal
 * shader (vsa100_metal.metal) both include it, so the two agree by construction. C11, C++14 and the Metal Shading
 * Language: no goto, no static locals, no doubles, wrapping arithmetic only on unsigned types. */
#ifndef PT_VSA100_PIPE_H
#define PT_VSA100_PIPE_H
#ifdef __METAL_VERSION__
#define PT_VSA_FN static inline
#define PT_VSA_TABLE const
#else
#include <stdint.h>
#define PT_VSA_FN static inline
#define PT_VSA_TABLE static const
#endif
/* A read-only record passed by address: in the shader the address of the record in its buffer (Metal wants the
 * address space of every pointer named; a copy per pixel - 328 bytes of triangle, 408 of state - would live in the
 * thread's stack). PT_VSA_MEM: the card's memory, PT_VSA_MEM_BYTES of it; PT_VSA_TABLES: the palettes and NCC tables
 * the states of a batch name. Both are buffers of the shader. */
#ifdef __METAL_VERSION__
#define PT_VSA_IN(T) const device T *
#define PT_VSA_MEM const device uint8_t *
#define PT_VSA_TABLES const device PtVsaTmuTable *
#else
#define PT_VSA_IN(T) const T *
#define PT_VSA_MEM const uint8_t *
#define PT_VSA_TABLES const PtVsaTmuTable *
#endif
enum {
    PT_VSA_MEM_BYTES = 32 << 20
};

/* The registers of one texture unit. level[l]: where mipmap level l lies (vsa100_texture.c lays the levels out) -
 * the address of its first byte in a linear map, the byte column and the row of its rectangle in a tiled one
 * (column | row << 16). table: the unit's PtVsaTmuTable among those the pipeline is given. */
typedef struct PtVsaTmuState {
    uint32_t mode, lod, detail, base[4], init, combine, key, range, table;
    uint32_t level[12];
} PtVsaTmuState;
typedef struct PtVsaTmuTable {
    uint32_t ncc[2][12], palette[256];
} PtVsaTmuTable;

/* What the pipeline reads, taken once per triangle. */
typedef struct PtVsaState {
    uint32_t fbz, path, alpha, fog, render, stencil, st_op, combine;
    uint32_t clip_x, clip_y, clip_x1, clip_y1, sli, aa;
    uint32_t color0, color1, za, key, range, fog_color, stipple;
    uint32_t y_origin; /* renderMode bits 3-14 or vidDesktopOverlay's, already chosen */
    uint32_t fog_table[32];
    PtVsaTmuState tmu[2]; /* of a state with textures (fbzColorPath bit 27): the units it samples; else zero */
} PtVsaState;
enum {
    PT_VSA_PLANES = 12
}; /* R, G, B, A, Z, W, then S, T and W of the two texture units */
/* One triangle after setup. Planes: value at pixel (ax, ay), d/dx, d/dy; R, G, B, A and Z with 12 fraction bits,
 * S and T with 18, the three W with 32. */
typedef struct PtVsaTri {
    int32_t xy[6]; /* a, b, c in signed 12.4, the AA offset applied, b and c exchanged so that the area is positive */
    int32_t ax, ay;
    int64_t plane[3][PT_VSA_PLANES];
    uint32_t state, flags; /* index of the state record; PT_VSA_TRI_* */
} PtVsaTri;
enum {
    PT_VSA_TRI_SECONDARY = 1,
    PT_VSA_TRI_FILL = 2, /* not a triangle: a FASTFILL of the state's clip rectangle (pt_vsa_pipe_fill) */
    PT_VSA_TRI_DITHER = 4, /* of a fill: its colour dithered */
    PT_VSA_TRI_AUX = 8 /* of a fill: the colour buffer is the aux buffer (Glide clears the depth as a colour) */
};
/* The outcome of one pixel: the colour and aux words to store, and what happened. */
typedef struct PtVsaPixel {
    uint32_t color, aux, flags;
} PtVsaPixel;
enum {
    PT_VSA_PX_ADVANCE = 1, /* the rotating stipple register moved one bit */
    PT_VSA_PX_LIVE = 2, /* past clipping and stipple: the buffers the state uses were needed */
    PT_VSA_PX_COLOR = 4, /* store the colour word */
    PT_VSA_PX_AUX = 8, /* store the aux word */
    PT_VSA_PX_CHROMA_FAIL = 16,
    PT_VSA_PX_DEPTH_FAIL = 32,
    PT_VSA_PX_ALPHA_FAIL = 64,
    PT_VSA_PX_OUT = 128,
    PT_VSA_PX_STENCIL_FAIL = 256,
    PT_VSA_PX_IN = 512, /* covered by the triangle (pt_vsa_pipe_triangle) */
    PT_VSA_PX_REFUSED = 1024 /* a texture unit could not be sampled there: nothing was done */
};

PT_VSA_FN unsigned pt_vsa_ch(uint32_t v, unsigned c) {
    return (v >> (c * 8)) & 255;
}
PT_VSA_FN unsigned pt_vsa_clamp(int n, unsigned hi) {
    return n < 0 ? 0 : (unsigned)n > hi ? hi : (unsigned)n;
}
PT_VSA_FN unsigned pt_vsa_bytes(uint32_t render) {
    return (render & 3) == 2 ? 4 : 2;
}
/* The buffer row of screen line y (fbzMode bit 17, lfbMode bit 13: the origin at the bottom). */
PT_VSA_FN int pt_vsa_row(PT_VSA_IN(PtVsaState) s, int y, unsigned invert) {
    return invert ? (int)s->y_origin - y : y;
}
/* The rank (0-15) of pixel x, y in one of the four 4 x 4 dither matrices. */
PT_VSA_FN unsigned pt_vsa_rank4(unsigned x, unsigned y, unsigned matrix) {
    PT_VSA_TABLE unsigned char phase[4][4][4] = {{{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}},
                                                 {{12, 0, 14, 2}, {4, 8, 6, 10}, {15, 3, 13, 1}, {7, 11, 5, 9}},
                                                 {{4, 12, 6, 14}, {8, 0, 10, 2}, {7, 15, 5, 13}, {11, 3, 9, 1}},
                                                 {{8, 4, 10, 6}, {0, 12, 2, 14}, {11, 7, 9, 5}, {3, 15, 1, 13}}};
    return phase[matrix & 3][y & 3][x & 3];
}
PT_VSA_FN unsigned pt_vsa_quant(unsigned c, unsigned b, unsigned rank, unsigned dither) {
    return dither ? (c * ((1u << b) - 1) * 16 + rank * 255) / (255 * 16) : c >> (8 - b);
}
/* RGBA8888 into the word the colour buffer holds. */
PT_VSA_FN uint32_t pt_vsa_pack(PT_VSA_IN(PtVsaState) s, uint32_t rgba, int x, int y, unsigned dither, unsigned second) {
    unsigned render = s->render, rm = render & 3;
    if (rm == 2)
        return rgba;
    unsigned select = render & (1u << 25) ? (s->fog >> (second ? 16 : 12)) & 3 : 0;
    unsigned rank = pt_vsa_rank4((unsigned)x, (unsigned)y, select);
    if (s->fbz & 0x800)
        rank = pt_vsa_rank4((unsigned)x & 1, (unsigned)y & 1, select) & 12;
    unsigned g = rm == 1 ? 5 : 6;
    unsigned word = pt_vsa_quant(pt_vsa_ch(rgba, 0), 5, rank, dither) |
                    (pt_vsa_quant(pt_vsa_ch(rgba, 1), g, rank, dither) << 5) |
                    (pt_vsa_quant(pt_vsa_ch(rgba, 2), 5, rank, dither) << (g + 5));
    if (rm == 1) {
        unsigned mode = (render >> 15) & 3;
        if (mode == 1 || (mode == 2 && (rgba >> 31)))
            word |= 0x8000;
    }
    return word;
}
PT_VSA_FN uint32_t pt_vsa_expand16(unsigned word, unsigned use555) {
    unsigned g = use555 ? 5 : 6, r = (word >> (5 + g)) & 31, b = word & 31, gg = (word >> 5) & ((1u << g) - 1);
    return (use555 && !(word & 0x8000) ? 0u : 0xff000000u) | ((r * 8 + r / 4) << 16) |
           ((g == 5 ? gg * 8 + gg / 4 : gg * 4 + gg / 16) << 8) | (b * 8 + b / 4);
}
/* The bits of a colour buffer word a write may change: all of a 16-bit buffer; of a 32-bit one the channels renderMode
 * keeps writable (bits 17-20: R, G, B, A). */
PT_VSA_FN uint32_t pt_vsa_color_mask(uint32_t render) {
    if (pt_vsa_bytes(render) == 2)
        return 0xffff;
    unsigned mask = render >> 17;
    return ((mask & 1) ? 0xff0000u : 0) | ((mask & 2) ? 0xff00u : 0) | ((mask & 4) ? 0xffu : 0) |
           ((mask & 8) ? 0xff000000u : 0);
}
PT_VSA_FN int pt_vsa_rect(uint32_t xx, uint32_t yy, int x, int y) {
    return x >= (int)((xx >> 16) & 4095) && x < (int)(xx & 4095) && y >= (int)((yy >> 16) & 4095) &&
           y < (int)(yy & 4095);
}
PT_VSA_FN int pt_vsa_owns_line(uint32_t sli, int y) {
    return !(sli & (1u << 26)) || (((unsigned)y & (sli & 255)) == ((sli >> 8) & 255));
}
/* The row of a chip's memory that holds row `row` of a buffer (sliCtrl, Napalm 8.76): in SLI a chip stores only its own
 * lines, one band under the other - bits 23:16 of the row stay, the bits above move down by bits 25:24. */
PT_VSA_FN unsigned pt_vsa_sli_row(uint32_t sli, unsigned row) {
    unsigned keep = (sli >> 16) & 255;
    return sli & (1u << 26) ? ((row >> ((sli >> 24) & 3)) & ~keep) + (row & keep) : row;
}
PT_VSA_FN int pt_vsa_second_clip(PT_VSA_IN(PtVsaState) s, int x, int y) {
    return !(s->clip_x1 >> 31) || (pt_vsa_rect(s->clip_x1, s->clip_y1, x, y) != (int)(s->clip_y1 >> 31));
}
PT_VSA_FN int pt_vsa_compare(unsigned op, unsigned a, unsigned b) {
    return !!(op & (a < b ? 1u : a == b ? 2u : 4u));
}
/* The stencil byte after outcome k (0 stencil fail, 1 depth fail, 2 pass). */
PT_VSA_FN unsigned pt_vsa_stencil(PT_VSA_IN(PtVsaState) s, uint32_t aux, unsigned k) {
    unsigned old = aux >> 24, ref = s->stencil & 255, mask = (s->stencil >> 16) & 255, next;
    switch ((s->st_op >> (4 * k)) & 15) {
    case 0:
        next = old;
        break;
    case 1:
        next = 0;
        break;
    case 2:
        next = ref;
        break;
    case 3:
        next = old == 255 ? 255 : old + 1;
        break;
    case 4:
        next = old ? old - 1 : 0;
        break;
    case 5:
        next = old ^ 255;
        break;
    case 6:
        next = (old + 1) & 255;
        break;
    default:
        next = (old - 1) & 255;
        break;
    }
    return (next & mask) | (old & ~mask & 255);
}
/* Whether colour c matches the chroma key: equal to chromaKey (RGB), or with chromaRange on (bit 28) inside [key,
 * range] per channel - outside where its bits 24-26 invert - in all three channels, or in any with bit 27. */
PT_VSA_FN int pt_vsa_chroma(PT_VSA_IN(PtVsaState) s, uint32_t c) {
    if (!(s->range & 0x10000000))
        return !((c ^ s->key) & 0xffffff);
    unsigned matches = 0;
    for (unsigned i = 0; i < 3; i++) {
        unsigned x = pt_vsa_ch(c, i);
        matches += ((x >= pt_vsa_ch(s->key, i) && x <= pt_vsa_ch(s->range, i)) ^ ((s->range >> (24 + i)) & 1));
    }
    return s->range & 0x08000000 ? matches != 0 : matches == 3;
}
/* W (32 fraction bits) as the 4.12 floating point depth of section 8.22; 0 outside [0, 1). */
PT_VSA_FN unsigned pt_vsa_w16(int64_t w) {
    if (w < 0 || w >= (int64_t)1 << 32)
        return 0;
    unsigned q = (unsigned)(w >> 16);
    if (!q)
        return 65535;
    unsigned exp = 0;
    while (!(q & 0x8000)) {
        q *= 2;
        ++exp;
    }
    return pt_vsa_clamp((int)((exp << 12) | ((~q >> 3) & 4095)) + 1, 65535);
}
/* The fog factor (0-255) by fogMode: Z's high byte (bit 4), iterated alpha (bit 3), or the fog table at W or Z (wz),
 * between two entries by its delta, dithered with bit 6. */
PT_VSA_FN unsigned pt_vsa_fog_alpha(PT_VSA_IN(PtVsaState) s, unsigned wz, unsigned zhi, unsigned a, int x, int y) {
    unsigned mode = s->fog;
    if (mode & 16)
        return zhi;
    if (mode & 8)
        return a;
    unsigned i = wz >> 10, pair = s->fog_table[i / 2] >> ((i & 1) * 16);
    int portion = (int)(((pair >> 2) & 63) * ((wz >> 2) & 255) >> 4);
    if ((mode & 128) && (pair & 2))
        portion = -portion;
    if (mode & 64)
        portion += (int)pt_vsa_rank4((unsigned)x, (unsigned)y, 0);
    return pt_vsa_clamp((int)((pair >> 8) & 255) + (portion >> 4), 255);
}
/* An operand as the Napalm combine extension's 2-bit code takes it: 0 other minus local (the local one negated), 1 local
 * minus other, 2 255 - n, 3 n - 128. */
PT_VSA_FN int pt_vsa_inv(unsigned code, int n, int local) {
    switch (code) {
    case 0:
        return local ? -n : n;
    case 1:
        return local ? n : -n;
    case 2:
        return 255 - n;
    default:
        return n - 128;
    }
}
/* One colour or alpha combine (fbzColorPath and its Napalm extension `ext`): (a + b) times the selected factor, plus
 * the added term, shifted, clamped, inverted with bit 8. */
PT_VSA_FN unsigned pt_vsa_comb(unsigned ctl, unsigned ext, unsigned other, unsigned local, unsigned ao, unsigned al,
                               unsigned ta, unsigned five, unsigned six, unsigned seven, unsigned extra) {
    unsigned mult[8] = {0, local, ao, al, ta, five, six, seven};
    int factor = (int)mult[(ctl >> 2) & 7];
    if (!(ctl & 32))
        factor = 255 - factor;
    int a = pt_vsa_inv(ext & 3, ctl & 1 ? 0 : (int)other, 0),
        b = pt_vsa_inv((ext >> 2) & 3, ctl & 2 ? (int)local : 0, 1);
    unsigned adds = (ctl >> 6) & 3;
    int add = adds == 1 ? (int)local : adds == 2 ? (int)al : adds == 3 ? (int)extra : 0;
    if (ext & 16)
        add = 255 - add;
    int result = (((a + b) * (factor + 1) >> 8) + add) * (1 << ((ext >> 5) & 3));
    return pt_vsa_clamp(result, 255) ^ (ctl & 256 ? 255u : 0u);
}
/* An alpha blend factor plus one (0-256) for blend function `op`: zero, source alpha, the other colour, destination
 * alpha, one, their inverses, the same colour and its inverse; past those, the colour before fog for the destination
 * and alpha saturate for the source. */
PT_VSA_FN unsigned pt_vsa_factor(unsigned op, unsigned same, unsigned other, unsigned sa, unsigned da, unsigned raw,
                                 int dest) {
    unsigned f[10] = {0, sa + 1, other + 1, da + 1, 256, 256 - sa, 256 - other, 256 - da, same + 1, 256 - same};
    if (op < 10)
        return f[op];
    return dest ? raw + 1 : 1 + (sa < 255 - da ? sa : 255 - da);
}
/* An iterator (12 fraction bits) as the pipeline sees it: clamped, or the low bits with the two special wraps of
 * section 8.20 that the four guard bits give. */
PT_VSA_FN unsigned pt_vsa_wrap(int64_t a, unsigned max, int clamped) {
    if (clamped) {
        if (a <= 0)
            return 0;
        if (a > (int64_t)max << 12)
            return max;
        return (unsigned)(a >> 12);
    }
    uint64_t span = ((uint64_t)max + 1) * 16, n = (uint64_t)(a >> 12) & (span - 1);
    if (n == span - 1)
        return 0;
    if (n == (uint64_t)max + 1)
        return max;
    return (unsigned)n & max;
}
PT_VSA_FN int64_t pt_vsa_edge(int ax, int ay, int bx, int by, int x, int y) {
    return (int64_t)(bx - ax) * (y - ay) - (int64_t)(by - ay) * (x - ax);
}
/* Inside the edge a-b of a triangle of positive area, a pixel on the edge by the top-left rule. */
PT_VSA_FN int pt_vsa_covers(int ax, int ay, int bx, int by, int x, int y) {
    int64_t e = pt_vsa_edge(ax, ay, bx, by, x, y);
    return e > 0 || (e == 0 && (by < ay || (by == ay && bx > ax)));
}
/* Whether the centre of pixel (x, y) is in the triangle; no pixel left of or above the origin is (pt_vsa_tri_box). */
PT_VSA_FN int pt_vsa_tri_covers(PT_VSA_IN(PtVsaTri) t, int x, int y) {
    int px = x * 16 + 8, py = y * 16 + 8;
    return x >= 0 && y >= 0 && pt_vsa_covers(t->xy[0], t->xy[1], t->xy[2], t->xy[3], px, py) &&
           pt_vsa_covers(t->xy[2], t->xy[3], t->xy[4], t->xy[5], px, py) &&
           pt_vsa_covers(t->xy[4], t->xy[5], t->xy[0], t->xy[1], px, py);
}
/* The pixels whose centres the triangle can cover: x0..x1, y0..y1, never left of or above the origin. */
typedef struct PtVsaBox {
    int x0, y0, x1, y1;
} PtVsaBox;
PT_VSA_FN int pt_vsa_min3(int a, int b, int c) {
    return a < b ? (a < c ? a : c) : (b < c ? b : c);
}
PT_VSA_FN int pt_vsa_max3(int a, int b, int c) {
    return a > b ? (a > c ? a : c) : (b > c ? b : c);
}
PT_VSA_FN PtVsaBox pt_vsa_tri_box(PT_VSA_IN(PtVsaTri) t) {
    PtVsaBox b;
    b.x0 = (pt_vsa_min3(t->xy[0], t->xy[2], t->xy[4]) + 7) >> 4;
    b.y0 = (pt_vsa_min3(t->xy[1], t->xy[3], t->xy[5]) + 7) >> 4;
    b.x1 = (pt_vsa_max3(t->xy[0], t->xy[2], t->xy[4]) - 8) >> 4;
    b.y1 = (pt_vsa_max3(t->xy[1], t->xy[3], t->xy[5]) - 8) >> 4;
    b.x0 = b.x0 < 0 ? 0 : b.x0;
    b.y0 = b.y0 < 0 ? 0 : b.y0;
    return b;
}
/* A plane at a pixel: start + d/dx * dx + d/dy * dy, wrapping in 64 bits. */
PT_VSA_FN int64_t pt_vsa_plane(int64_t start, int64_t ddx, int64_t ddy, int dx, int dy) {
    return (int64_t)((uint64_t)start + (uint64_t)ddx * (uint64_t)(int64_t)dx + (uint64_t)ddy * (uint64_t)(int64_t)dy);
}
/* The iterated colour (ARGB), Z and W of a triangle at pixel (x, y). */
typedef struct PtVsaIter {
    uint32_t rgba;
    unsigned z;
    int64_t w;
} PtVsaIter;
PT_VSA_FN PtVsaIter pt_vsa_tri_iter(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s, int x, int y) {
    int dx = x - t->ax, dy = y - t->ay, clamped = !!(s->path & (1u << 28));
    PtVsaIter it;
    it.rgba = 0;
    for (unsigned j = 0; j < 4; j++)
        it.rgba |= pt_vsa_wrap(pt_vsa_plane(t->plane[0][j], t->plane[1][j], t->plane[2][j], dx, dy), 255, clamped)
                   << (j == 3 ? 24 : 16 - j * 8);
    it.z = pt_vsa_wrap(pt_vsa_plane(t->plane[0][4], t->plane[1][4], t->plane[2][4], dx, dy),
                       (s->render & 3) == 2 ? 0xffffff : 0xffff, clamped);
    it.w = pt_vsa_plane(t->plane[0][5], t->plane[1][5], t->plane[2][5], dx, dy);
    return it;
}
/* Whether the pipeline of a state reads or writes the aux buffer, and the colour buffer. */
PT_VSA_FN int pt_vsa_uses_aux(PT_VSA_IN(PtVsaState) s) {
    unsigned rm = s->render & 3;
    return (rm == 2 && ((s->stencil >> 24) & 1)) || (s->fbz & (16 | 1024)) ||
           (rm == 0 && (s->fbz & (1u << 18)) && (s->alpha & 16));
}
PT_VSA_FN int pt_vsa_uses_color(PT_VSA_IN(PtVsaState) s) {
    return (s->fbz & 512) || (s->alpha & 16);
}
/* One pixel through the pipeline (sections 8.20-8.52): iterated colour, texture colour, Z and W (32 fraction bits) in;
 * old_color and old_aux are the words of the two buffers at the pixel (anything where the state does not read
 * them). lfb: a linear frame buffer write routed through the pipeline; second: the secondary AA pass. */
PT_VSA_FN PtVsaPixel pt_vsa_pipe_pixel(PT_VSA_IN(PtVsaState) s, int x, int y, uint32_t iter, uint32_t tex, unsigned z,
                                       int64_t w, uint32_t old_color, uint32_t old_aux, int lfb, unsigned second) {
    uint32_t fbz = s->fbz, path = s->path, rm = s->render & 3, ex = s->combine, alpha = s->alpha, fog = s->fog;
    PtVsaPixel out;
    out.color = old_color;
    out.aux = old_aux;
    out.flags = 0;
    if ((fbz & 1) && !pt_vsa_rect(s->clip_x, s->clip_y, x, y))
        return out;
    if (!pt_vsa_second_clip(s, x, y) || !pt_vsa_owns_line(s->sli, y))
        return out;
    /* The guard band (renderMode bit 21). Napalm 8.45 asks for its left and right edges on even pixels; 3dfx's Glide
     * for Mac OS 9 sets the left one to 1 under 4-sample anti-aliasing (b6-135e): taken as written. */
    if (!lfb && (s->render & (1u << 21)) && !pt_vsa_rect(s->clip_x1, s->clip_y1, x, y))
        return out;
    if (x < 0 || y < 0 || x >= 4096 || y >= 4096)
        return out;
    {
        unsigned covered;
        if (fbz & (1u << 12))
            covered = (s->stipple >> (8 * ((unsigned)y & 3) + 7 - ((unsigned)x & 7))) & 1;
        else {
            covered = s->stipple >> 31;
            out.flags |= PT_VSA_PX_ADVANCE;
        }
        if ((fbz & 4) && !covered)
            return out;
    }
    out.flags |= PT_VSA_PX_LIVE;
    unsigned n = pt_vsa_bytes(s->render), dz = rm == 2 ? 0xffffff : 65535, wz = pt_vsa_w16(w), depth = fbz & 8 ? wz : z;
    if (fbz & 8) {
        if (fbz & (1u << 21))
            depth = pt_vsa_w16((int64_t)z << (rm == 2 ? 8 : 16));
        /* Approximate W24 by expanding W16 before bias and compare. Fog still uses W16. */
        if (rm == 2)
            depth = (depth << 8) | (depth >> 8);
    }
    if (fbz & (1u << 16)) {
        unsigned bias = s->za & dz;
        int sb = bias & (dz / 2 + 1) ? (int)bias - (int)dz - 1 : (int)bias;
        depth = pt_vsa_clamp((int)depth + sb, dz);
    }
    int stencil = rm == 2 && ((s->stencil >> 24) & 1);
    uint32_t aux = pt_vsa_uses_aux(s) ? old_aux : 0;
    unsigned sm = (s->stencil >> 8) & 255;
    if (stencil && !pt_vsa_compare(s->stencil >> 25, s->stencil & sm, (aux >> 24) & sm)) {
        out.aux = (aux & 0xffffff) | (uint32_t)pt_vsa_stencil(s, aux, 0) << 24;
        out.flags |= PT_VSA_PX_AUX | PT_VSA_PX_STENCIL_FAIL;
        return out;
    }
    if ((fbz & 16) && !pt_vsa_compare(fbz >> 5, fbz & (1u << 20) ? s->za & dz : depth, aux & dz)) {
        if (stencil) {
            out.aux = (aux & 0xffffff) | (uint32_t)pt_vsa_stencil(s, aux, 1) << 24;
            out.flags |= PT_VSA_PX_AUX;
        }
        out.flags |= PT_VSA_PX_DEPTH_FAIL;
        return out;
    }
    unsigned cr = (ex >> 31) ? (ex & 7) : path & 3, ar = (ex >> 31) ? (ex >> 16) & 3 : (path >> 2) & 3;
    uint32_t o[8] = {iter,
                     tex,
                     s->color1,
                     lfb ? iter : 0,
                     (iter >> 24) * 0x01010101u,
                     (tex >> 24) * 0x01010101u,
                     (s->color1 >> 24) * 0x01010101u,
                     0};
    /* A linear frame buffer write through the pipeline takes no part in the colour and alpha combine: its colour is
     * keyed, masked and tested as it came, then fogged and blended (as MAME's lfb_w does it). Through the combine,
     * with fbzColorPath left as the last triangles had it (texture as c_other), F/A-18 Korea's LFB writes came out
     * black: the cockpit at the start of a flight and the FILM label, a 32x10 block at the top (b6-015a, trace FT). */
    unsigned ao = lfb ? iter >> 24 : pt_vsa_ch(o[ar], 3);
    if ((fbz & 2) && pt_vsa_chroma(s, lfb ? iter : o[cr])) {
        out.flags |= PT_VSA_PX_CHROMA_FAIL;
        return out;
    }
    if ((fbz & (1u << 13)) && !(ao & 1)) {
        out.flags |= PT_VSA_PX_ALPHA_FAIL;
        return out;
    }
    unsigned ia = iter >> 24, ta = tex >> 24, za = z >> (rm == 2 ? 16 : 8), c0a = s->color0 >> 24,
             c1a = s->color1 >> 24, wi;
    if (path & (1u << 28))
        wi = w < 0 ? 0 : w >= (int64_t)255 << 32 ? 255 : (unsigned)(w >> 32);
    else {
        wi = (unsigned)(w >> 32) & 0xffff;
        wi = wi == 65535 ? 0 : wi == 256 ? 255 : wi & 255;
    }
    unsigned locala[8] = {ia, c0a, za, wi, ta, 0, 0, 0};
    unsigned al = locala[(ex >> 31) ? (ex >> 18) & 7 : (path >> 5) & 3];
    unsigned a = lfb ? ao : pt_vsa_comb(path >> 17, (ex >> 21) & 127, ao, al, ao, al, ta, ia, c1a, 0, ta);
    if ((alpha & 1) && !pt_vsa_compare(alpha >> 1, a, alpha >> 24)) {
        out.flags |= PT_VSA_PX_ALPHA_FAIL;
        return out;
    }
    uint32_t ls[8] = {iter, s->color0, tex, ia * 0x01010101u, c0a * 0x01010101u, ta * 0x01010101u, 0, 0};
    unsigned lc = path & 128 ? !!(ta & 128) : (ex >> 31) ? (ex >> 3) & 7 : (path >> 4) & 1;
    uint32_t old = pt_vsa_uses_color(s) ? old_color : 0;
    uint32_t dst = rm == 2 ? old : pt_vsa_expand16(old, rm == 1);
    unsigned da = rm == 0 ? (fbz & (1u << 18) ? aux & 255 : 255) : dst >> 24;
    unsigned fa = pt_vsa_fog_alpha(s, wz, za, ia, x, y);
    uint32_t rgba = 0;
    for (unsigned c = 0; c < 4; c++) {
        unsigned ss[8] = {pt_vsa_ch(iter, c), pt_vsa_ch(s->color1, c), ia, c1a, 0, 0, 0, 0};
        unsigned m7 = (ex >> 31) ? ss[(ex >> 6) & 7] : 0;
        unsigned src = c == 3 ? a
                       : lfb ? pt_vsa_ch(iter, c)
                             : pt_vsa_comb(path >> 8, (ex >> 9) & 127, pt_vsa_ch(o[cr], c), pt_vsa_ch(ls[lc], c), ao, al,
                                           ta, pt_vsa_ch(tex, c), 0, m7, pt_vsa_ch(tex, c));
        unsigned raw = src;
        if (c < 3 && (fog & 1)) {
            int base = fog & 4 ? 0 : (int)src;
            int fc = (int)pt_vsa_ch(s->fog_color, c);
            int d = (fog & 2 ? 0 : fc) - base;
            src = pt_vsa_clamp(base + (fog & 32 ? fc : (d * (int)(fa + 1) >> 8)), 255);
        }
        if (alpha & 16) {
            unsigned dd = c == 3 ? da : pt_vsa_ch(dst, c);
            int sv = (int)(src * pt_vsa_factor((alpha >> (c == 3 ? 16 : 8)) & 15, src, dd, a, da, raw, 0));
            int dv = (int)(dd * pt_vsa_factor((alpha >> (c == 3 ? 20 : 12)) & 15, dd, src, a, da, raw, 1));
            unsigned ctrl = fog >> (c == 3 ? 10 : 8);
            src = pt_vsa_clamp((ctrl & 2 ? (ctrl & 1 ? dv - sv : sv - dv) : sv + dv) >> 8, 255);
        }
        rgba |= (uint32_t)src << (8 * c);
    }
    if (stencil) {
        out.aux = (aux & 0xffffff) | (uint32_t)pt_vsa_stencil(s, aux, 2) << 24;
        out.flags |= PT_VSA_PX_AUX;
    }
    if (fbz & 1024) {
        uint32_t d = rm == 0 && (fbz & (1u << 18)) ? rgba >> 24 : depth;
        out.aux = n == 4 ? d | (out.aux & 0xff000000u) : d;
        out.flags |= PT_VSA_PX_AUX;
    }
    if (fbz & 512) {
        uint32_t mask = pt_vsa_color_mask(s->render);
        out.color = (old & ~mask) | (pt_vsa_pack(s, rgba, x, y, fbz & 256, second) & mask);
        out.flags |= PT_VSA_PX_COLOR;
    }
    out.flags |= PT_VSA_PX_OUT;
    return out;
}
/* --- Texture coordinates and the level of detail (Napalm r1.13, 8.34-8.41) on integers: what the TMU computes from
 * the S, T and W planes (18, 18 and 32 fraction bits) of a pixel and their steps along X and Y. --- */
typedef struct PtVsaWide {
    uint64_t hi, lo; /* an unsigned 128-bit value */
} PtVsaWide;
PT_VSA_FN uint64_t pt_vsa_magnitude(int64_t a) {
    return a < 0 ? 0 - (uint64_t)a : (uint64_t)a;
}
/* a times b, all 128 bits (no __int128 in Metal). */
PT_VSA_FN PtVsaWide pt_vsa_wide_mul(uint64_t a, uint64_t b) {
    uint64_t al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
    uint64_t ll = al * bl, lh = al * bh, hl = ah * bl;
    uint64_t mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
    PtVsaWide r;
    r.lo = mid << 32 | (ll & 0xffffffffu);
    r.hi = ah * bh + (lh >> 32) + (hl >> 32) + (mid >> 32);
    return r;
}
/* a + b, modulo 2^128. */
PT_VSA_FN PtVsaWide pt_vsa_wide_add(PtVsaWide a, PtVsaWide b) {
    PtVsaWide r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo);
    return r;
}
/* |a - b| */
PT_VSA_FN PtVsaWide pt_vsa_wide_distance(PtVsaWide a, PtVsaWide b) {
    int less = a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo);
    PtVsaWide x = less ? b : a, y = less ? a : b, r;
    r.lo = x.lo - y.lo;
    r.hi = x.hi - y.hi - (x.lo < y.lo);
    return r;
}
/* a shifted right by n bits. */
PT_VSA_FN PtVsaWide pt_vsa_wide_shr(PtVsaWide a, unsigned n) {
    PtVsaWide r;
    r.hi = n >= 64 ? 0 : a.hi >> n;
    r.lo = n >= 128 ? 0 : n >= 64 ? a.hi >> (n - 64) : n ? a.lo >> n | a.hi << (64 - n) : a.lo;
    return r;
}
/* The position of the highest set bit, from 1; 0 for zero. */
PT_VSA_FN unsigned pt_vsa_bits(uint64_t v) {
    unsigned n = 0;
    for (unsigned s = 32; s; s >>= 1)
        if (v >> s) {
            v >>= s;
            n += s;
        }
    return v ? n + 1 : 0;
}
PT_VSA_FN unsigned pt_vsa_wide_bits(PtVsaWide a) {
    return a.hi ? 64 + pt_vsa_bits(a.hi) : pt_vsa_bits(a.lo);
}
/* Zero bits below the lowest set bit of a value that is not zero. */
PT_VSA_FN unsigned pt_vsa_wide_zeros(PtVsaWide a) {
    uint64_t v = a.lo ? a.lo : a.hi;
    return (a.lo ? 0 : 64) + pt_vsa_bits(v & (0 - v)) - 1;
}
/* A 62-bit value with its top bit set, squared, as such a value again; *more: the square reached 2. */
typedef struct PtVsaMantissa {
    uint64_t m;
    unsigned more;
} PtVsaMantissa;
PT_VSA_FN PtVsaMantissa pt_vsa_mantissa_square(uint64_t m) {
    PtVsaWide p = pt_vsa_wide_mul(m, m);
    PtVsaMantissa r;
    r.more = (unsigned)(p.hi >> 59);
    r.m = r.more ? p.hi << 2 | p.lo >> 62 : p.hi << 3 | p.lo >> 61;
    return r;
}
/* floor(n * 2^shift / d) for shift < 64 and d != 0; what 63 bits cannot hold saturates. */
PT_VSA_FN int64_t pt_vsa_quotient(int64_t n, unsigned shift, int64_t d) {
    int negative = (n < 0) != (d < 0);
    uint64_t a = pt_vsa_magnitude(n), b = pt_vsa_magnitude(d), limit = (uint64_t)1 << 62;
    uint64_t hi = shift ? a >> (64 - shift) : 0, lo = a << shift, q = 0, r = hi;
    if (hi >= b)
        q = limit;
    else if (!hi) {
        q = lo / b;
        r = lo % b;
    } else
        for (int i = 63; i >= 0; i--) { /* r < b <= 2^63: the shift loses nothing */
            r = r << 1 | (lo >> i & 1);
            q <<= 1;
            if (r >= b) {
                r -= b;
                q |= 1;
            }
        }
    if (q >= limit) {
        q = limit;
        r = 0;
    }
    return negative ? 0 - (int64_t)q - (r != 0) : (int64_t)q;
}
/* One texture coordinate of a mipmap level: the texel column or row and the weight (0..255) of the next one. */
typedef struct PtVsaTexel {
    int at;
    unsigned weight;
} PtVsaTexel;
PT_VSA_FN PtVsaTexel pt_vsa_tex_coordinate(int64_t s, int64_t w, int perspective, unsigned level, int linear,
                                           unsigned size, int clamp) {
    int64_t c = perspective ? pt_vsa_quotient(s, 22 - level, w) : pt_vsa_quotient(s, 0, (int64_t)1 << (10 + level));
    c -= linear ? 128 : 0; /* in 256ths of a texel; a linear filter takes the texel half a texel back and the next */
    if (clamp)
        c = c < -256 ? -256 : c > ((int64_t)size + 1) * 256 ? ((int64_t)size + 1) * 256 : c;
    PtVsaTexel r;
    r.weight = (unsigned)((uint64_t)c & 255);
    c = (c - (int64_t)r.weight) / 256;
    r.at = clamp ? (int)c : (int)((uint64_t)c & (2 * (uint64_t)size - 1));
    return r;
}
/* The squares of two 128-bit magnitudes added, scaled down by 4^shift when they need more than 62 bits each;
 * lost: bits fell off in the scaling. */
typedef struct PtVsaSquares {
    PtVsaWide n;
    unsigned shift, lost;
} PtVsaSquares;
PT_VSA_FN PtVsaSquares pt_vsa_squares(PtVsaWide a, PtVsaWide b) {
    unsigned la = pt_vsa_wide_bits(a), lb = pt_vsa_wide_bits(b), l = la > lb ? la : lb;
    PtVsaSquares r;
    r.shift = l > 62 ? l - 62 : 0;
    r.lost = ((a.hi | a.lo) && pt_vsa_wide_zeros(a) < r.shift) || ((b.hi | b.lo) && pt_vsa_wide_zeros(b) < r.shift);
    uint64_t x = pt_vsa_wide_shr(a, r.shift).lo, y = pt_vsa_wide_shr(b, r.shift).lo;
    r.n = pt_vsa_wide_add(pt_vsa_wide_mul(x, x), pt_vsa_wide_mul(y, y));
    return r;
}
PT_VSA_FN int pt_vsa_squares_less(PtVsaSquares p, PtVsaSquares q) {
    unsigned lp = pt_vsa_wide_bits(p.n) + 2 * p.shift, lq = pt_vsa_wide_bits(q.n) + 2 * q.shift;
    unsigned s = p.shift > q.shift ? p.shift : q.shift;
    PtVsaWide a = pt_vsa_wide_shr(p.n, 2 * (s - p.shift)), b = pt_vsa_wide_shr(q.n, 2 * (s - q.shift));
    return lp != lq ? lp < lq : a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo);
}
/* |a * w - s * b|: the numerator of the step of s / w. */
PT_VSA_FN PtVsaWide pt_vsa_tex_step(int64_t a, int64_t w, int64_t s, int64_t b) {
    PtVsaWide p = pt_vsa_wide_mul(pt_vsa_magnitude(a), pt_vsa_magnitude(w));
    PtVsaWide q = pt_vsa_wide_mul(pt_vsa_magnitude(s), pt_vsa_magnitude(b));
    return ((a < 0) != (w < 0)) != ((s < 0) != (b < 0)) ? pt_vsa_wide_add(p, q) : pt_vsa_wide_distance(p, q);
}
/* (ds/dx)^2 + (dt/dx)^2 of one axis, without the divisor both axes share. */
PT_VSA_FN PtVsaSquares pt_vsa_tex_axis(int64_t s, int64_t t, int64_t w, int64_t ds, int64_t dt, int64_t dw,
                                       int perspective) {
    PtVsaWide a, b;
    if (perspective) {
        a = pt_vsa_tex_step(ds, w, s, dw);
        b = pt_vsa_tex_step(dt, w, t, dw);
    } else {
        a.hi = b.hi = 0;
        a.lo = pt_vsa_magnitude(ds);
        b.lo = pt_vsa_magnitude(dt);
    }
    return pt_vsa_squares(a, b);
}
/* log2 of rho, the texels the longer of the two steps (along X, along Y) crosses, as floor(log2(rho) * 2^15);
 * exact: nothing was cut off (rho^2 is a power of two, or rho is 0, which reads as 2^-64). With perspective
 * rho^2 = 2^28 * ((ds*w - s*dw)^2 + (dt*w - t*dw)^2) / w^4 and w is not 0; without, (ds^2 + dt^2) / 2^36.
 * The quotient and its logarithm are worked out on 62-bit mantissas: good to some 2^-45, not exact. */
typedef struct PtVsaRho {
    int64_t log;
    int exact;
} PtVsaRho;
PT_VSA_FN PtVsaRho pt_vsa_tex_rho(int64_t s, int64_t t, int64_t w, int64_t dsx, int64_t dtx, int64_t dwx, int64_t dsy,
                                  int64_t dty, int64_t dwy, int perspective) {
    PtVsaSquares best = pt_vsa_tex_axis(s, t, w, dsx, dtx, dwx, perspective);
    PtVsaSquares other = pt_vsa_tex_axis(s, t, w, dsy, dty, dwy, perspective);
    if (pt_vsa_squares_less(best, other))
        best = other;
    PtVsaRho r;
    r.exact = 1;
    r.log = -64 * 32768;
    if (!(best.n.hi | best.n.lo))
        return r;
    uint64_t uw = pt_vsa_magnitude(w);
    int base = 2 * (int)best.shift + (perspective ? 28 : -36); /* log2(rho^2) = log2(n) + base - 4 log2|w| */
    unsigned zeros = pt_vsa_wide_zeros(best.n), wzeros = perspective ? pt_vsa_bits(uw & (0 - uw)) - 1 : 0;
    PtVsaWide odd = pt_vsa_wide_shr(best.n, zeros), unit;
    uint64_t wodd = perspective ? uw >> wzeros : 1;
    unit = pt_vsa_wide_mul(wodd * wodd, wodd * wodd);
    if (!best.lost && wodd >> 32 == 0 && odd.hi == unit.hi && odd.lo == unit.lo) {
        r.log = ((int64_t)zeros - 4 * (int64_t)wzeros + base) * 16384;
        return r;
    }
    unsigned ln = pt_vsa_wide_bits(best.n);
    uint64_t m = ln > 62 ? pt_vsa_wide_shr(best.n, ln - 62).lo : best.n.lo << (62 - ln);
    int e = (int)ln - 1 + base; /* n = (m / 2^61) * 2^(ln - 1) */
    if (perspective) {
        unsigned lw = pt_vsa_bits(uw);
        PtVsaMantissa w2 = pt_vsa_mantissa_square(lw > 62 ? uw >> (lw - 62) : uw << (62 - lw));
        PtVsaMantissa w4 = pt_vsa_mantissa_square(w2.m);
        uint64_t rest = m, q = 0;
        for (int i = 0; i < 62; i++) {
            q <<= 1;
            if (rest >= w4.m) {
                rest -= w4.m;
                q |= 1;
            }
            rest <<= 1;
        }
        e -= 4 * ((int)lw - 1) + 2 * (int)w2.more + (int)w4.more;
        if (!(q >> 61)) {
            q <<= 1;
            e -= 1;
        }
        m = q;
    }
    unsigned fraction = 0;
    for (int i = 0; i < 14; i++) {
        PtVsaMantissa p = pt_vsa_mantissa_square(m);
        fraction = fraction << 1 | p.more;
        m = p.m;
    }
    r.exact = 0;
    r.log = (int64_t)e * 16384 + fraction;
    return r;
}
/* LOD min and LOD max of tLOD in quarters of a level, the maximum no further than the smallest level; ok: 0 when
 * the minimum exceeds it. */
typedef struct PtVsaTexRange {
    int ok;
    unsigned lo, hi;
} PtVsaTexRange;
PT_VSA_FN PtVsaTexRange pt_vsa_tex_range(uint32_t lod) {
    unsigned top = ((lod & (1u << 30)) ? 11 : 8) * 4;
    PtVsaTexRange r;
    r.lo = lod & 63;
    r.hi = (lod >> 6) & 63;
    r.hi = r.hi > top ? top : r.hi;
    r.ok = r.lo <= r.hi;
    return r;
}
/* tLOD, textureMode and tDetail applied to rho at pixel (x, y): the mipmap level, the blend towards the next one
 * (0..255), the detail factor, and whether the texture is minified. ok: 0 when LOD min exceeds LOD max. */
typedef struct PtVsaTexLevel {
    int ok, minify;
    unsigned level, fraction, detail;
} PtVsaTexLevel;
PT_VSA_FN PtVsaTexLevel pt_vsa_tex_level(PtVsaRho rho, uint32_t lod, uint32_t mode, uint32_t detail, unsigned x,
                                         unsigned y) {
    PT_VSA_TABLE int dither[4] = {0, 2, 3, 1};
    int64_t bias = (int64_t)(lod >> 12 & 31) - (int64_t)(lod >> 12 & 32);
    int64_t f = rho.log + (bias + ((mode & 16) ? dither[(x & 1) + 2 * (y & 1)] : 0)) * 8192; /* lod * 2^15 */
    PtVsaTexRange range = pt_vsa_tex_range(lod);
    int64_t lo = (int64_t)range.lo * 8192, hi = (int64_t)range.hi * 8192;
    int exact = rho.exact;
    PtVsaTexLevel r;
    r.ok = range.ok;
    r.minify = f >= lo;
    if (f < lo) {
        f = lo;
        exact = 1;
    }
    if (f >= hi) {
        f = hi;
        exact = 1;
    }
    r.level = (unsigned)(f >> 15) & 15;
    r.fraction = (unsigned)(f >> 7) & 255;
    /* floor((bias - lod) * 2^(8 + scale)), where lod lies strictly between f and f + 1 unless it is exact */
    int64_t v = 2 * (((int64_t)(detail >> 8 & 31) - (int64_t)(detail >> 8 & 32)) * 32768 - f) - (exact ? 0 : 1);
    int64_t d = v > 0 ? v >> (8 - (detail >> 14 & 7)) : 0;
    r.detail = d > (int64_t)(detail & 255) ? detail & 255 : (unsigned)d;
    return r;
}

/* --- Texels and the texture combine units (Napalm r1.13, 8.21, 8.76-8.82 and 20): what a unit reads from the
 * card's memory at the coordinates above and what it makes of it. Coordinates are in base-level texels. --- */
PT_VSA_FN unsigned pt_vsa_tex_bytes(uint32_t mode) {
    unsigned f = (mode >> 8) & 15;
    return f == 15 ? 4 : (f < 8 ? 1 : 2);
}
/* The texels a level is wide (vertical: high). */
PT_VSA_FN unsigned pt_vsa_tex_size(uint32_t lod, unsigned level, int vertical) {
    int exp = (lod & (1u << 30) ? 11 : 8) - (int)level;
    if (vertical == (int)((lod >> 20) & 1))
        exp -= (int)((lod >> 21) & 3);
    return exp > 0 ? 1u << exp : 1;
}
/* The bytes a row of a level takes in the memory (rows: the rows of texels or of compressed blocks). */
PT_VSA_FN unsigned pt_vsa_tex_extent(uint32_t mode, uint32_t lod, unsigned level, int rows) {
    unsigned n = pt_vsa_tex_size(lod, level, rows), fmt = (mode >> 8) & 15;
    if (!(mode >> 31))
        return rows ? n : n * pt_vsa_tex_bytes(mode);
    if (rows)
        return (n + 3) / 4;
    return fmt == 1 ? ((n + 7) / 8) * 16 : ((n + 3) / 4) * 16;
}
/* With tLOD bit 19 the memory holds only the odd or only the even levels. */
PT_VSA_FN int pt_vsa_tex_has_level(uint32_t lod, unsigned l) {
    return !(lod & (1u << 19)) || (l & 1) == ((lod >> 18) & 1);
}
/* The level a unit reads when the level of detail asks for level l: the next one when l is not in the memory. */
PT_VSA_FN unsigned pt_vsa_tex_stored(uint32_t lod, unsigned l) {
    if (pt_vsa_tex_has_level(lod, l))
        return l;
    return l == ((lod & (1u << 30)) ? 11u : 8u) ? l - 1 : l + 1;
}
/* texBaseAddr (j = 0) and texBaseAddr_1, _2, _38 as addresses. */
PT_VSA_FN uint32_t pt_vsa_tex_base(PT_VSA_IN(PtVsaTmuState) u, unsigned j) {
    return j ? u->base[j] & 0x3fffff0u : (u->base[0] & 0x1fffff0u) | ((u->base[0] & 2u) << 24);
}
/* Where byte column xbyte of row y of a level lies in the memory. */
PT_VSA_FN uint32_t pt_vsa_tex_address(PT_VSA_IN(PtVsaTmuState) u, unsigned level, unsigned xbyte, unsigned y) {
    uint32_t at = u->level[level < 12 ? level : 11];
    if (!(u->base[0] & 1))
        return (at + y * pt_vsa_tex_extent(u->mode, u->lod, level, 0) + xbyte) & 0x3ffffff;
    unsigned first = (u->lod & (1u << 24)) ? (level < 3 ? level : 3) : 0;
    unsigned bx = (at & 0xffff) + xbyte, row = (at >> 16) + y;
    return (pt_vsa_tex_base(u, first) + ((row / 32) * (u->base[0] >> 25) + bx / 128) * 4096 + (row % 32) * 128 +
            bx % 128) &
           0x3ffffff;
}
PT_VSA_FN int pt_vsa_tex_signed(unsigned field, unsigned bits) {
    unsigned sign = 1u << (bits - 1);
    return (int)(field & (sign - 1)) - (int)(field & sign);
}
/* A field of `bits` bits as eight, its high bits repeated below. */
PT_VSA_FN unsigned pt_vsa_tex_expand(unsigned field, unsigned bits) {
    field &= (1u << bits) - 1;
    unsigned result = field, count = bits;
    while (count < 8) {
        result = (result << bits) | field;
        count += bits;
    }
    return result >> (count - 8);
}
/* The bits of a texel as ARGB (section 8.76). */
PT_VSA_FN uint32_t pt_vsa_tex_decode(PT_VSA_IN(PtVsaTmuState) u, PT_VSA_TABLES tables, unsigned fmt, unsigned texel) {
    unsigned a = 255, r = 0, g = 0, b = 0;
    if (fmt == 15)
        return texel;
    if (fmt == 6) {
        uint32_t color = tables[u->table].palette[texel & 255], out = 0;
        for (unsigned i = 0; i < 4; i++)
            out |= pt_vsa_tex_expand(color >> (6 * i), 6) << (8 * i);
        return out;
    }
    if (fmt == 0 || fmt == 8) {
        if (fmt == 8)
            a = texel >> 8;
        r = pt_vsa_tex_expand(texel >> 5, 3);
        g = pt_vsa_tex_expand(texel >> 2, 3);
        b = pt_vsa_tex_expand(texel, 2);
    } else if (fmt == 1 || fmt == 9) {
        unsigned which = (u->mode >> 5) & 1, yi = (texel >> 4) & 15;
        int lum = (int)((tables[u->table].ncc[which][yi >> 2] >> ((yi & 3) * 8)) & 255);
        uint32_t i = tables[u->table].ncc[which][4 + ((texel >> 2) & 3)];
        uint32_t q = tables[u->table].ncc[which][8 + (texel & 3)];
        if (fmt == 9)
            a = texel >> 8;
        r = pt_vsa_clamp(lum + pt_vsa_tex_signed(i >> 18, 9) + pt_vsa_tex_signed(q >> 18, 9), 255);
        g = pt_vsa_clamp(lum + pt_vsa_tex_signed(i >> 9, 9) + pt_vsa_tex_signed(q >> 9, 9), 255);
        b = pt_vsa_clamp(lum + pt_vsa_tex_signed(i, 9) + pt_vsa_tex_signed(q, 9), 255);
    } else if (fmt == 5 || fmt == 14) {
        a = fmt == 5 ? 255 : texel >> 8;
        return (a << 24) | tables[u->table].palette[texel & 255];
    } else if (fmt == 2 || fmt == 3 || fmt == 4 || fmt == 13) {
        r = g = b = fmt == 4 ? pt_vsa_tex_expand(texel, 4) : texel & 255;
        if (fmt == 2)
            a = r;
        if (fmt == 4)
            a = pt_vsa_tex_expand(texel >> 4, 4);
        if (fmt == 13)
            a = texel >> 8;
    } else if (fmt == 10 || fmt == 11) {
        if (fmt == 11)
            a = (texel & 0x8000) ? 255 : 0;
        unsigned gbits = fmt == 10 ? 6 : 5;
        r = pt_vsa_tex_expand(texel >> (5 + gbits), 5);
        g = pt_vsa_tex_expand(texel >> 5, gbits);
        b = pt_vsa_tex_expand(texel, 5);
    } else if (fmt == 12) {
        a = pt_vsa_tex_expand(texel >> 12, 4);
        r = pt_vsa_tex_expand(texel >> 8, 4);
        g = pt_vsa_tex_expand(texel >> 4, 4);
        b = pt_vsa_tex_expand(texel, 4);
    } else
        return 0; /* Reserved texture format. */
    return (a << 24) | (r << 16) | (g << 8) | b;
}
/* A colour a unit read or made; ok: 0 when it could not (the registers, a W of 0, a texel outside the memory). */
typedef struct PtVsaTexColor {
    int ok;
    uint32_t color;
} PtVsaTexColor;
/* Napalm 8.76, 20.2 and 3dfx Texus2 DXT encodings. The RGB block follows the alpha block. A block (8 or 16 bytes)
 * and a texel (1, 2 or 4) are aligned to their size inside a 128-byte tile row or a linear row, so their bytes are
 * consecutive in memory. */
PT_VSA_FN PtVsaTexColor pt_vsa_tex_block(PT_VSA_IN(PtVsaTmuState) u, PT_VSA_TABLES tables, PT_VSA_MEM ram,
                                         unsigned level, unsigned x, unsigned y) {
    unsigned f = (u->mode >> 8) & 15, n = f == 1 ? 8 : 16, slot = (y % 4) * 4 + x % 4;
    uint8_t block[16];
    uint32_t p = pt_vsa_tex_address(u, level, (x / 4) * n, y / 4);
    PtVsaTexColor out;
    out.ok = 0;
    out.color = 0;
    if (p + n > PT_VSA_MEM_BYTES)
        return out;
    for (unsigned i = 0; i < n; i++)
        block[i] = ram[p + i];
    unsigned at = n - 8; /* of the RGB block */
    unsigned p0 = block[at] + 256u * block[at + 1], p1 = block[at + 2] + 256u * block[at + 3];
    unsigned index = ((unsigned)block[at + 4 + slot / 4] >> (2 * (slot & 3))) & 3;
    uint32_t c0 = pt_vsa_tex_decode(u, tables, 10, p0), c1 = pt_vsa_tex_decode(u, tables, 10, p1), value = 0;
    unsigned alpha = 255;
    if (f == 2)
        alpha = 17 * (((unsigned)block[slot / 2] >> (4 * (slot & 1))) & 15);
    if (f == 3) {
        uint64_t selectors = 0;
        for (unsigned i = 0; i < 6; i++)
            selectors |= (uint64_t)block[2 + i] << (8 * i);
        unsigned choice = (unsigned)(selectors >> (3 * slot)) & 7, a = block[0], b = block[1];
        if (choice < 2)
            alpha = block[choice];
        else if (a > b)
            alpha = ((8 - choice) * a + (choice - 1) * b) / 7;
        else if (choice < 6)
            alpha = ((6 - choice) * a + (choice - 1) * b) / 5;
        else
            alpha = choice == 7 ? 255 : 0;
    }
    out.ok = 1;
    if (f == 1 && index == 3 && p0 <= p1)
        return out;
    for (unsigned j = 0; j < 24; j += 8) {
        unsigned a = (c0 >> j) & 255, b = (c1 >> j) & 255;
        unsigned ch = index == 0             ? a
                      : index == 1           ? b
                      : (f == 1 && p0 <= p1) ? (a + b) / 2
                      : index == 2           ? (2 * a + b) / 3
                                             : (a + 2 * b) / 3;
        value |= ch << j;
    }
    out.color = value | alpha << 24;
    return out;
}
/* A texel column or row inside the level: clamped, wrapped or mirrored. */
PT_VSA_FN unsigned pt_vsa_tex_inside(int x, unsigned size, int clamp, int mirror) {
    if (clamp)
        return x < 0 ? 0 : ((unsigned)x >= size ? size - 1 : (unsigned)x);
    unsigned q = (unsigned)x & (2 * size - 1);
    return mirror && q >= size ? 2 * size - 1 - q : q & (size - 1);
}
/* One texel of a level at column x, row y (clamped, wrapped or mirrored as the unit says), decoded to ARGB8888; ok: 0
 * when it lies outside the card's memory. */
PT_VSA_FN PtVsaTexColor pt_vsa_tex_texel(PT_VSA_IN(PtVsaTmuState) u, PT_VSA_TABLES tables, PT_VSA_MEM ram,
                                         unsigned level, int x, int y) {
    unsigned sx = pt_vsa_tex_inside(x, pt_vsa_tex_size(u->lod, level, 0), u->mode & 64, !!(u->lod & (1u << 28)));
    unsigned sy = pt_vsa_tex_inside(y, pt_vsa_tex_size(u->lod, level, 1), u->mode & 128, !!(u->lod & (1u << 29)));
    if (u->mode >> 31)
        return pt_vsa_tex_block(u, tables, ram, level, sx, sy);
    unsigned b = pt_vsa_tex_bytes(u->mode), bits = 0;
    uint32_t pos = pt_vsa_tex_address(u, level, sx * b, sy);
    PtVsaTexColor out;
    out.ok = 0;
    out.color = 0;
    if (pos + b > PT_VSA_MEM_BYTES)
        return out;
    for (unsigned i = 0; i < b; i++)
        bits |= (uint32_t)ram[pos + i] << (8 * i);
    out.ok = 1;
    out.color = pt_vsa_tex_decode(u, tables, (u->mode >> 8) & 15, bits);
    return out;
}
/* S, T and W of a unit at a pixel and their steps along X and Y, as the planes keep them (18, 18 and 32 fraction
 * bits). */
typedef struct PtVsaTexPoint {
    int64_t s, t, w, dsx, dtx, dwx, dsy, dty, dwy;
} PtVsaTexPoint;
/* The texel, or the four around the point weighed, of a level; origin: the coordinates read as 0. */
PT_VSA_FN PtVsaTexColor pt_vsa_tex_filter(PT_VSA_IN(PtVsaTmuState) u, PT_VSA_TABLES tables, PT_VSA_MEM ram,
                                          unsigned level, PtVsaTexPoint p, int origin, int linear) {
    PtVsaTexel cx = pt_vsa_tex_coordinate(origin ? 0 : p.s, p.w, u->mode & 1, level, linear,
                                          pt_vsa_tex_size(u->lod, level, 0), u->mode & 64);
    PtVsaTexel cy = pt_vsa_tex_coordinate(origin ? 0 : p.t, p.w, u->mode & 1, level, linear,
                                          pt_vsa_tex_size(u->lod, level, 1), u->mode & 128);
    PtVsaTexColor q0 = pt_vsa_tex_texel(u, tables, ram, level, cx.at, cy.at);
    if (!linear || !q0.ok)
        return q0;
    PtVsaTexColor q1 = pt_vsa_tex_texel(u, tables, ram, level, cx.at + 1, cy.at);
    PtVsaTexColor q2 = pt_vsa_tex_texel(u, tables, ram, level, cx.at, cy.at + 1);
    PtVsaTexColor q3 = pt_vsa_tex_texel(u, tables, ram, level, cx.at + 1, cy.at + 1);
    unsigned a = cx.weight, b = cy.weight;
    if (u->init & (1u << 26)) {
        a &= 240;
        b &= 240;
    }
    PtVsaTexColor out;
    out.ok = q1.ok && q2.ok && q3.ok;
    out.color = 0;
    for (unsigned j = 0; j < 32; j += 8) {
        unsigned top = ((q0.color >> j) & 255) * (256 - a) + ((q1.color >> j) & 255) * a;
        unsigned bottom = ((q2.color >> j) & 255) * (256 - a) + ((q3.color >> j) & 255) * a;
        out.color |= ((top * (256 - b) + bottom * b) >> 16) << j;
    }
    return out;
}
/* A texture combine operand by its 2-bit transform: as is, negated, 255 - x, or x - 128. */
PT_VSA_FN int pt_vsa_tex_transform(int x, unsigned type) {
    switch (type & 3) {
    case 1:
        return -x;
    case 2:
        return 255 - x;
    case 3:
        return x - 128;
    default:
        return x;
    }
}
/* The texture combine unit (8.21, combineMode 8.82): the unit's own colour, the one from the unit before it, the
 * iterated colour, the level and its fraction, the detail factor. The scale of 8 is not one the model knows:
 * pt_vsa_tex_usable refuses it. */
PT_VSA_FN uint32_t pt_vsa_tex_combine(PT_VSA_IN(PtVsaTmuState) u, uint32_t sample, uint32_t incoming, uint32_t iter,
                                      unsigned level, unsigned frac, unsigned detail) {
    uint32_t out = 0, ext = u->combine;
    for (unsigned j = 0; j < 32; j += 8) {
        int alpha = (j == 24);
        unsigned ctl = (u->mode >> (alpha ? 21 : 12)) & 511;
        unsigned other = (incoming >> j) & 255, local = (sample >> j) & 255, acol = sample >> 24, ao = incoming >> 24;
        unsigned ic = (iter >> j) & 255, ia = iter >> 24, rc = (u->range >> j) & 255, ra = u->range >> 24,
                 kc = (u->key >> j) & 255, ka = u->key >> 24;
        unsigned os[8] = {other, ao, local, acol, ic, ia, rc, ra}, ls[8] = {local, acol, other, ao, ic, ia, kc, ka};
        unsigned ms[8] = {local, 0, other, 0, ic, ia, rc, ra};
        unsigned amux[4] = {ao, acol, ia, ra}, almux[4] = {acol, ao, ia, ka};
        unsigned lo = alpha ? almux[(ext >> 18) & 3] : ls[(ext >> 3) & 7];
        unsigned ot = alpha ? amux[(ext >> 16) & 3] : os[ext & 7];
        unsigned extra = ms[(ext >> 6) & 7];
        unsigned factors[8] = {0, lo, ao, acol, detail, frac, alpha ? ia : 0, alpha ? ra : extra};
        unsigned factor = factors[(ctl >> 2) & 7];
        if ((!(ctl & 32)) ^ ((u->mode >> 30) & level & 1))
            factor ^= 255;
        int a = pt_vsa_tex_transform((ctl & 1) ? 0 : (int)ot, ext >> (alpha ? 21 : 9));
        unsigned li = (ext >> (alpha ? 23 : 11)) & 3;
        int lv = (ctl & 2) ? (int)lo : 0;
        int b = li == 0 ? -lv : li == 1 ? lv : li == 2 ? 255 - lv : lv - 128;
        int product = (a + b) * (int)(factor + 1);
        int scaled = product >= 0 ? product / 256 : -((-product + 255) / 256);
        unsigned add[4] = {0, lo, acol, ic};
        scaled += (int)(add[(ctl >> 6) & 3] ^ (((ext >> (alpha ? 25 : 13)) & 1) ? 255u : 0u));
        unsigned c = pt_vsa_clamp(scaled * (1 << ((ext >> (alpha ? 26 : 14)) & 3)), 255);
        if (ctl & 256)
            c ^= 255;
        out |= c << j;
    }
    return out;
}
/* Whether the registers of a unit are ones the model samples with; otherwise no pixel of the unit is sampled. */
PT_VSA_FN int pt_vsa_tex_usable(PT_VSA_IN(PtVsaTmuState) u) {
    unsigned fmt = (u->mode >> 8) & 15;
    if (((u->mode >> 31) && (fmt == 0 || fmt > 3)) || fmt == 7 ||
        (!(u->combine & (1u << 30)) && ((u->range >> 29) & 3) == 3))
        return 0;
    if ((u->base[0] & 1) && (u->lod & (1u << 19)))
        return 0;
    if (((u->combine >> 14) & 3) == 3 || ((u->combine >> 26) & 3) == 3)
        return 0;
    return pt_vsa_tex_range(u->lod).ok;
}
/* One unit at a pixel: the colour it passes on, from its texels and `incoming`, the colour of the unit before. */
PT_VSA_FN PtVsaTexColor pt_vsa_tex_unit(PT_VSA_IN(PtVsaTmuState) u, PT_VSA_TABLES tables, PT_VSA_MEM ram,
                                        PtVsaTexPoint p, unsigned x, unsigned y, uint32_t iter, uint32_t incoming) {
    PtVsaTexColor no, c;
    no.ok = 0;
    no.color = 0;
    if (!pt_vsa_tex_usable(u) || ((u->mode & 1) && !p.w)) {
#ifdef __METAL_VERSION__
        /* Work around an AMD Navi 14 Metal compiler bug that miscompiles the short-circuit check when
         * both early returns return the identical constant {0, 0}. pt_vsa_tri_texture overwrites c.color. */
        no.color = (p.w == 0) ? 1u : 2u;
#endif
        return no;
    }
    /* The level of detail decides the level, the blend, the detail factor and which of the two filters is used.
     * With one level to choose from and the same filter either way, the level is known without it. */
    PtVsaTexRange range = pt_vsa_tex_range(u->lod);
    PtVsaRho rho;
    rho.exact = 1;
    rho.log = -64 * 32768;
    if (range.lo != range.hi || (u->detail & (1u << 21)) || ((u->mode >> 1) & 1) != ((u->mode >> 2) & 1))
        rho = pt_vsa_tex_rho(p.s, p.t, p.w, p.dsx, p.dtx, p.dwx, p.dsy, p.dty, p.dwy, u->mode & 1);
    PtVsaTexLevel lv = pt_vsa_tex_level(rho, u->lod, u->mode, u->detail, x, y);
    int origin = (u->mode & 8) && p.w < 0, minify = lv.minify;
    unsigned l = pt_vsa_tex_stored(u->lod, lv.level);
    if (u->detail & (1u << 21)) {
        int rgb = (u->detail >> (minify ? 17 : 18)) & 1, af = (u->detail >> (minify ? 19 : 20)) & 1;
        c = pt_vsa_tex_filter(u, tables, ram, l, p, origin, rgb);
        if (c.ok && af != rgb) {
            PtVsaTexColor alpha = pt_vsa_tex_filter(u, tables, ram, l, p, origin, af);
            c.ok = alpha.ok;
            c.color = (c.color & 0xffffff) | (alpha.color & 0xff000000u);
        }
    } else
        c = pt_vsa_tex_filter(u, tables, ram, l, p, origin, (u->mode >> (minify ? 1 : 2)) & 1);
    if (!c.ok)
        return no;
    c.color = pt_vsa_tex_combine(u, c.color, incoming, iter, lv.level, u->lod & (1u << 23) ? 0 : lv.fraction,
                                 lv.detail);
    return c;
}
/* The first unit a state samples: the second unit feeds the first unless combineMode bit 29 of the first leaves it
 * out. */
PT_VSA_FN unsigned pt_vsa_tex_first(PT_VSA_IN(PtVsaState) s) {
    return (s->tmu[0].combine & (1u << 29)) ? 0 : 1;
}
/* An S or T plane value (32 fraction bits) as the texture units take it: 14.18, truncated toward zero. */
PT_VSA_FN int64_t pt_vsa_st18(int64_t v) {
    uint64_t m = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    return v < 0 ? 0 - (int64_t)(m >> 14) : (int64_t)(m >> 14);
}
/* A unit's S, T and W at pixel x, y of the triangle, and their steps along X and Y, from its planes. */
PT_VSA_FN PtVsaTexPoint pt_vsa_tri_tex(PT_VSA_IN(PtVsaTri) t, unsigned unit, int x, int y) {
    unsigned k = 6 + 3 * unit;
    int dx = x - t->ax, dy = y - t->ay;
    PtVsaTexPoint p;
    p.s = pt_vsa_st18(pt_vsa_plane(t->plane[0][k], t->plane[1][k], t->plane[2][k], dx, dy));
    p.t = pt_vsa_st18(pt_vsa_plane(t->plane[0][k + 1], t->plane[1][k + 1], t->plane[2][k + 1], dx, dy));
    p.w = pt_vsa_plane(t->plane[0][k + 2], t->plane[1][k + 2], t->plane[2][k + 2], dx, dy);
    p.dsx = pt_vsa_st18(t->plane[1][k]);
    p.dtx = pt_vsa_st18(t->plane[1][k + 1]);
    p.dwx = t->plane[1][k + 2];
    p.dsy = pt_vsa_st18(t->plane[2][k]);
    p.dty = pt_vsa_st18(t->plane[2][k + 1]);
    p.dwy = t->plane[2][k + 2];
    return p;
}
/* The texture colour of a triangle at pixel (x, y). ok: 0 when a unit could not be sampled; color is then that
 * unit's number. */
PT_VSA_FN PtVsaTexColor pt_vsa_tri_texture(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s, PT_VSA_TABLES tables,
                                           PT_VSA_MEM ram, int x, int y, uint32_t iter) {
    PtVsaTexColor c;
    c.ok = 1;
    c.color = 0;
    for (int i = (int)pt_vsa_tex_first(s); i >= 0 && c.ok; i--) {
        c = pt_vsa_tex_unit(&s->tmu[i], tables, ram, pt_vsa_tri_tex(t, (unsigned)i, x, y), (unsigned)x, (unsigned)y, iter,
                            c.color);
        if (!c.ok)
            c.color = (uint32_t)i;
    }
    return c;
}

/* --- A triangle's pixel --- */
/* Pixel (x, y) of a triangle: coverage, iterators, texture units, pipeline. */
PT_VSA_FN PtVsaPixel pt_vsa_pipe_triangle(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s, PT_VSA_TABLES tables,
                                          PT_VSA_MEM ram, int x, int y, uint32_t old_color, uint32_t old_aux) {
    PtVsaPixel out;
    out.color = old_color;
    out.aux = old_aux;
    out.flags = 0;
    if (!pt_vsa_tri_covers(t, x, y))
        return out;
    PtVsaIter it = pt_vsa_tri_iter(t, s, x, y);
    uint32_t tex = 0;
    if (s->path & (1u << 27)) {
        PtVsaTexColor c = pt_vsa_tri_texture(t, s, tables, ram, x, y, it.rgba);
        if (!c.ok) {
            out.flags = PT_VSA_PX_REFUSED;
            return out;
        }
        tex = c.color;
    }
    PtVsaPixel p = pt_vsa_pipe_pixel(s, x, y, it.rgba, tex, it.z, it.w, old_color, old_aux, 0,
                                     t->flags & PT_VSA_TRI_SECONDARY);
    p.flags |= PT_VSA_PX_IN;
    return p;
}
/* What a state needs that only the walk on the CPU has: 0 when the pipeline can run per pixel in any order. A
 * stipple register that rotates pixel by pixel while it masks and the two passes of AA; PT_VSA_CPU_SLI: a line
 * mapping that puts two of the chip's lines into one row of its memory (vsa100_gpu.c finds it; the lines of SLI
 * proper are skipped by the pipeline and lie apart in the memory, pt_vsa_sli_row);
 * PT_VSA_CPU_TEXTURE: a textured triangle the sampler may refuse a pixel of, or one whose texels lie in the pixels
 * it draws (vsa100_gpu.c finds those); PT_VSA_CPU_RANGE: a triangle outside the buffers. */
enum {
    PT_VSA_CPU_TEXTURE = 1,
    PT_VSA_CPU_STIPPLE,
    PT_VSA_CPU_AA,
    PT_VSA_CPU_SLI,
    PT_VSA_CPU_RANGE,
    PT_VSA_CPU_REASONS
};
PT_VSA_FN unsigned pt_vsa_pipe_cpu(PT_VSA_IN(PtVsaState) s) {
    if ((s->fbz & 4) && !(s->fbz & (1u << 12)))
        return PT_VSA_CPU_STIPPLE;
    if (s->aa & (1u << 28))
        return PT_VSA_CPU_AA;
    return 0;
}
/* FASTFILL at a pixel (Napalm 8.26): colour1 and zaColor - and the stencil's reference - into the words of the buffers
 * the masks of fbzMode open, inside the clip rectangles. A fill among the triangles of a batch is drawn with them. */
PT_VSA_FN PtVsaPixel pt_vsa_pipe_fill(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s, int x, int y, uint32_t old_color,
                                      uint32_t old_aux) {
    PtVsaPixel out;
    unsigned n = pt_vsa_bytes(s->render);
    uint32_t dz = n == 4 ? 0xffffffu : 0xffffu, cmask = s->fbz & 512 ? pt_vsa_color_mask(s->render) : 0;
    uint32_t amask = (s->fbz & 1024 ? dz : 0) | (n == 4 && ((s->stencil >> 16) & 255) ? 0xff000000u : 0);
    uint32_t c = n == 2 ? (s->color1 & 0xffffff) | (s->za & 0xff000000u) : s->color1;
    out.color = old_color;
    out.aux = old_aux;
    out.flags = 0;
    if (!pt_vsa_rect(s->clip_x, s->clip_y, x, y) || !pt_vsa_second_clip(s, x, y) || !pt_vsa_owns_line(s->sli, y))
        return out;
    c = pt_vsa_pack(s, c, x, y, (t->flags & PT_VSA_TRI_DITHER) != 0, 0); /* no batch draws AA's second buffer */
    if (t->flags & PT_VSA_TRI_AUX) /* one word of the memory: the colour into it, then the depth */
        old_aux = (old_aux & ~cmask) | (c & cmask);
    else
        out.color = (old_color & ~cmask) | (c & cmask);
    out.aux = (old_aux & ~amask) | (((s->za & dz) | ((s->stencil & 255) << 24)) & amask);
    out.flags = PT_VSA_PX_OUT;
    return out;
}
/* The box of a triangle - of a fill: its clip rectangle - in the buffers: columns and buffer rows. */
PT_VSA_FN PtVsaBox pt_vsa_tri_rows(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s) {
    PtVsaBox b = pt_vsa_tri_box(t);
    if (t->flags & PT_VSA_TRI_FILL) {
        b.x0 = (int)((s->clip_x >> 16) & 4095);
        b.x1 = (int)(s->clip_x & 4095) - 1;
        b.y0 = (int)((s->clip_y >> 16) & 4095);
        b.y1 = (int)(s->clip_y & 4095) - 1;
    }
    if (s->fbz & (1u << 17)) {
        int y0 = b.y0;
        b.y0 = (int)s->y_origin - b.y1;
        b.y1 = (int)s->y_origin - y0;
    }
    return b;
}
/* For a GPU's rasteriser: corner k of a triangle that holds the centre of every pixel pt_vsa_tri_covers accepts, in
 * pixels of the buffers (the centre of pixel x of row y at x + 0.5, y + 0.5). The triangle's edges are moved out by a
 * quarter of a pixel along both axes: the rasteriser's fixed point and the floats of its viewport are not the 12.4 of
 * the card and its rule for a centre on an edge is its own - pt_vsa_pipe_triangle still decides every pixel. Half
 * the pixels of the box are outside a triangle, and each costs a run of the pipeline. Where the edges moved out meet
 * more than 256 pixels from a corner (a sliver of a tenth of a degree: a float no longer holds an edge that far to
 * a fraction of a pixel, and a GPU clips it) the triangle is one around the box; so is a fill's, which has no area. */
typedef struct PtVsaPoint {
    float x, y;
} PtVsaPoint;
PT_VSA_FN int pt_vsa_abs(int a) {
    return a < 0 ? -a : a;
}
PT_VSA_FN PtVsaPoint pt_vsa_tri_corner(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s, unsigned k) {
    PtVsaPoint out;
    int sliver = 0;
    out.x = out.y = 0;
    for (unsigned i = 0; i < 3; i++) {
        unsigned a = (i + 2) % 3 * 2, b = i * 2, c = (i + 1) % 3 * 2;
        int e1x = t->xy[b] - t->xy[a], e1y = t->xy[b + 1] - t->xy[a + 1]; /* the edge into corner i, the edge out */
        int e2x = t->xy[c] - t->xy[b], e2y = t->xy[c + 1] - t->xy[b + 1];
        int64_t area = (int64_t)e1x * e2y - (int64_t)e1y * e2x; /* twice the triangle's, positive */
        float d1 = 4.0f * (float)(pt_vsa_abs(e1x) + pt_vsa_abs(e1y));
        float d2 = 4.0f * (float)(pt_vsa_abs(e2x) + pt_vsa_abs(e2y));
        float qx = area > 0 ? (d2 * (float)e1x - d1 * (float)e2x) / (float)area : 8192.0f;
        float qy = area > 0 ? (d2 * (float)e1y - d1 * (float)e2y) / (float)area : 8192.0f;
        sliver |= qx > 4096.0f || qx < -4096.0f || qy > 4096.0f || qy < -4096.0f;
        if (i == k) {
            out.x = ((float)t->xy[b] + qx) / 16.0f;
            out.y = ((float)t->xy[b + 1] + qy) / 16.0f;
        }
    }
    if (s->fbz & (1u << 17))
        out.y = (float)((int)s->y_origin + 1) - out.y;
    if (sliver) {
        PtVsaBox box = pt_vsa_tri_rows(t, s);
        out.x = (float)(box.x0 - 1 + (k == 1 ? 2 * (box.x1 - box.x0 + 3) : 0));
        out.y = (float)(box.y0 - 1 + (k == 2 ? 2 * (box.y1 - box.y0 + 3) : 0));
    }
    return out;
}
/* The same at a pixel of the buffers: row is the buffer's row, which the origin at the bottom turns over. */
PT_VSA_FN PtVsaPixel pt_vsa_pipe_surface(PT_VSA_IN(PtVsaTri) t, PT_VSA_IN(PtVsaState) s, PT_VSA_TABLES tables,
                                         PT_VSA_MEM ram, int x, int row, uint32_t old_color, uint32_t old_aux) {
    int y = pt_vsa_row(s, row, s->fbz & (1u << 17));
    if (t->flags & PT_VSA_TRI_FILL)
        return pt_vsa_pipe_fill(t, s, x, y, old_color, old_aux);
    return pt_vsa_pipe_triangle(t, s, tables, ram, x, y, old_color, old_aux);
}
/* The counters a batch adds up, in the order of the PT_VSA_PX_* bits from PT_VSA_PX_CHROMA_FAIL, then the pixels in
 * and the steps of the stipple register. */
enum {
    PT_VSA_ADD_CHROMA,
    PT_VSA_ADD_DEPTH,
    PT_VSA_ADD_ALPHA,
    PT_VSA_ADD_OUT,
    PT_VSA_ADD_STENCIL,
    PT_VSA_ADD_IN,
    PT_VSA_ADD_STIPPLE,
    PT_VSA_ADDS
};
#endif
