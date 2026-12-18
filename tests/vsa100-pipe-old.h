/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The raster walk and the pixel pipeline as they were before pt_vsa100_pipe.h (b6-int1: iterators in doubles, the
 * pipeline reading the registers and the memory itself), unchanged but for the planes living in old_plane and the
 * name of old_fragment. tests/vsa100-pipe.c runs the model against it. */
static double old_plane[3][12];
static unsigned ch(uint32_t v, unsigned c) {
    return (v >> (c * 8)) & 255;
}
static unsigned clamp(int n, unsigned hi) {
    return n < 0 ? 0 : (unsigned)n > hi ? hi : (unsigned)n;
}
static unsigned bytes(const PtVsa100 *v) {
    return (v->r3[RENDER] & 3) == 2 ? 4 : 2;
}
static int addr(const PtVsa100 *v, int aux, int x, int y, unsigned *out) {
    if (x < 0 || y < 0 || x >= 4096 || y >= 4096)
        return 0;
    unsigned reg = aux ? AUX_BASE : COLOR_BASE, stride = v->r3[reg + 1], n = bytes(v), bx = (unsigned)x * n;
    uint64_t base = (v->raster.secondary_pass ? v->raster.secondary[aux] : v->r3[reg]) & 0x3fffff0, line = (unsigned)y;
    uint32_t sli = v->r3[SLI];
    if (sli & (1u << 26)) {
        unsigned m = (sli >> 24) & 3, scan = (sli >> 16) & 255;
        line = ((line >> m) & ~(uint64_t)scan) + (line & scan);
    }
    if (stride & 0x8000)
        base += ((line / 32) * (stride & 127) + bx / 128) * 4096 + (line % 32) * 128 + bx % 128;
    else
        base += line * (stride & 0x3ff0) + bx;
    if (base + n > PT_VSA_RAM)
        return 0;
    *out = (unsigned)base;
    return 1;
}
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
static int yaddr(const PtVsa100 *v, int y, unsigned invert) {
    if (!invert)
        return y;
    unsigned origin = v->r3[RENDER] & 4 ? (v->r3[RENDER] >> 3) & 4095 : (v->io[4] >> 18) & 4095;
    return (int)origin - y;
}
static unsigned rank4(unsigned x, unsigned y, unsigned matrix) {
    static const unsigned char phase[4][4][4] = {{{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}},
                                                 {{12, 0, 14, 2}, {4, 8, 6, 10}, {15, 3, 13, 1}, {7, 11, 5, 9}},
                                                 {{4, 12, 6, 14}, {8, 0, 10, 2}, {7, 15, 5, 13}, {11, 3, 9, 1}},
                                                 {{8, 4, 10, 6}, {0, 12, 2, 14}, {11, 7, 9, 5}, {3, 15, 1, 13}}};
    return phase[matrix & 3][y & 3][x & 3];
}
static unsigned quant(unsigned c, unsigned b, unsigned rank, int dither) {
    return dither ? (c * ((1u << b) - 1) * 16 + rank * 255) / (255 * 16) : c >> (8 - b);
}
static uint32_t pack(const PtVsa100 *v, uint32_t rgba, int x, int y, unsigned dither) {
    unsigned render = v->r3[RENDER], rm = render & 3;
    if (rm == 2)
        return rgba;
    unsigned select = render & (1u << 25) ? (v->r3[FOG] >> (v->raster.secondary_pass ? 16 : 12)) & 3 : 0;
    unsigned rank = rank4(x, y, select);
    if (v->r3[FBZ] & 0x800)
        rank = rank4(x & 1, y & 1, select) & 12;
    unsigned g = rm == 1 ? 5 : 6;
    unsigned word = quant(ch(rgba, 0), 5, rank, dither) | (quant(ch(rgba, 1), g, rank, dither) << 5) |
                    (quant(ch(rgba, 2), 5, rank, dither) << (g + 5));
    if (rm == 1) {
        unsigned mode = (render >> 15) & 3;
        if (mode == 1 || (mode == 2 && (rgba >> 31)))
            word |= 0x8000;
    }
    return word;
}
static uint32_t expand16(unsigned word, int use555) {
    unsigned g = use555 ? 5 : 6, r = (word >> (5 + g)) & 31, b = word & 31, gg = (word >> 5) & ((1u << g) - 1);
    return (use555 && !(word & 0x8000) ? 0u : 0xff000000u) | ((r * 8 + r / 4) << 16) |
           ((g == 5 ? gg * 8 + gg / 4 : gg * 4 + gg / 16) << 8) | (b * 8 + b / 4);
}
static uint32_t color_mask(const PtVsa100 *v) {
    if (bytes(v) == 2)
        return 0xffff;
    unsigned mask = v->r3[RENDER] >> 17;
    return ((mask & 1) ? 0xff0000u : 0) | ((mask & 2) ? 0xff00u : 0) | ((mask & 4) ? 0xffu : 0) |
           ((mask & 8) ? 0xff000000u : 0);
}
static int rect(uint32_t xx, uint32_t yy, int x, int y) {
    return x >= (int)((xx >> 16) & 4095) && x < (int)(xx & 4095) && y >= (int)((yy >> 16) & 4095) &&
           y < (int)(yy & 4095);
}
static int owns_line(const uint32_t *r, int y) {
    uint32_t s = r[SLI];
    return !(s & (1u << 26)) || (((unsigned)y & (s & 255)) == ((s >> 8) & 255));
}
static int secondary(const uint32_t *r, int x, int y) {
    return !(r[CLIPX1] >> 31) || (rect(r[CLIPX1], r[CLIPY1], x, y) != (int)(r[CLIPY1] >> 31));
}
static int compare(unsigned op, unsigned a, unsigned b) {
    return !!(op & (a < b ? 1u : a == b ? 2u : 4u));
}
static unsigned st_op(unsigned op, unsigned old, unsigned ref) {
    switch (op & 15) {
    case 0:
        return old;
    case 1:
        return 0;
    case 2:
        return ref;
    case 3:
        return old == 255 ? 255 : old + 1;
    case 4:
        return old ? old - 1 : 0;
    case 5:
        return old ^ 255;
    case 6:
        return (old + 1) & 255;
    default:
        return (old - 1) & 255;
    }
}
static void putst(PtVsa100 *v, unsigned a, uint32_t old, unsigned k) {
    unsigned mask = (v->r3[STENCIL] >> 16) & 255;
    unsigned s = st_op(v->r3[ST_OP] >> (4 * k), old >> 24, v->r3[STENCIL] & 255);
    v->ram[a + 3] = (uint8_t)((s & mask) | ((old >> 24) & ~mask));
}
static int chroma(const uint32_t *r, uint32_t c) {
    if (!(r[RANGE] & 0x10000000))
        return !((c ^ r[KEY]) & 0xffffff);
    unsigned matches = 0;
    for (unsigned i = 0; i < 3; i++) {
        unsigned x = ch(c, i);
        matches += ((x >= ch(r[KEY], i) && x <= ch(r[RANGE], i)) ^ ((r[RANGE] >> (24 + i)) & 1));
    }
    return r[RANGE] & 0x08000000 ? matches != 0 : matches == 3;
}
static unsigned w16(double w) {
    if (!(w >= 0 && w < 1))
        return 0;
    unsigned q = (unsigned)(w * 65536);
    if (!q)
        return 65535;
    unsigned exp = 0;
    while (!(q & 0x8000)) {
        q *= 2;
        ++exp;
    }
    return clamp((int)((exp << 12) | ((~q >> 3) & 4095)) + 1, 65535);
}
static unsigned fog_alpha(const uint32_t *r, unsigned wz, unsigned zhi, unsigned a, int x, int y) {
    unsigned mode = r[FOG];
    if (mode & 16)
        return zhi;
    if (mode & 8)
        return a;
    unsigned i = wz >> 10, pair = r[FOG_TABLE + i / 2] >> ((i & 1) * 16);
    int portion = (int)(((pair >> 2) & 63) * ((wz >> 2) & 255) >> 4);
    if ((mode & 128) && (pair & 2))
        portion = -portion;
    if (mode & 64)
        portion += (int)rank4(x, y, 0);
    return clamp((int)((pair >> 8) & 255) + (portion >> 4), 255);
}
static int inv(unsigned code, int n, int local) {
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
static unsigned comb(unsigned ctl, unsigned ext, unsigned other, unsigned local, unsigned ao, unsigned al, unsigned ta,
                     unsigned five, unsigned six, unsigned seven, unsigned extra) {
    unsigned mult[] = {0, local, ao, al, ta, five, six, seven};
    int factor = (int)mult[(ctl >> 2) & 7];
    if (!(ctl & 32))
        factor = 255 - factor;
    int a = inv(ext & 3, ctl & 1 ? 0 : (int)other, 0), b = inv((ext >> 2) & 3, ctl & 2 ? (int)local : 0, 1);
    unsigned adds = (ctl >> 6) & 3;
    int add = adds == 1 ? (int)local : adds == 2 ? (int)al : adds == 3 ? (int)extra : 0;
    if (ext & 16)
        add = 255 - add;
    int result = (((a + b) * (factor + 1) >> 8) + add) * (1 << ((ext >> 5) & 3));
    return clamp(result, 255) ^ (ctl & 256 ? 255u : 0u);
}
static unsigned factor(unsigned op, unsigned same, unsigned other, unsigned sa, unsigned da, unsigned raw, int dest) {
    unsigned f[] = {0, sa + 1, other + 1, da + 1, 256, 256 - sa, 256 - other, 256 - da, same + 1, 256 - same};
    if (op < 10)
        return f[op];
    return dest ? raw + 1 : 1 + (sa < 255 - da ? sa : 255 - da);
}
static int old_fragment(PtVsa100 *v, int x, int y, uint32_t iter, uint32_t tex, unsigned z, double w, int lfb) {
    uint32_t *r = v->r3, fbz = r[FBZ], path = r[PATH], rm = r[RENDER] & 3, ex = r[COMBINE], alpha = r[ALPHA],
             fog = r[FOG];
    if ((fbz & 1) && !rect(r[CLIPX], r[CLIPY], x, y))
        return 1;
    if (!secondary(r, x, y) || !owns_line(r, y))
        return 1;
    if (!lfb && (r[RENDER] & (1u << 21)) && !rect(r[CLIPX1], r[CLIPY1], x, y))
        return 1;
    if (x < 0 || y < 0 || x >= 4096 || y >= 4096)
        return 1;
    {
        unsigned covered;
        if (fbz & (1u << 12))
            covered = (r[STIPPLE] >> (8 * (y & 3) + 7 - (x & 7))) & 1;
        else {
            covered = r[STIPPLE] >> 31;
            r[STIPPLE] = (r[STIPPLE] << 1) | covered;
        }
        if ((fbz & 4) && !covered)
            return 1;
    }
    unsigned n = bytes(v), dz = rm == 2 ? 0xffffff : 65535, wz = w16(w), depth = fbz & 8 ? wz : z;
    if ((fbz & 8) && (fbz & (1u << 21)))
        depth = w16(z / 65536.0);
    if (fbz & (1u << 16)) {
        unsigned bias = r[ZA] & dz;
        int sb = bias & (dz / 2 + 1) ? (int)bias - (int)dz - 1 : (int)bias;
        depth = clamp((int)depth + sb, dz);
    }
    unsigned ahi = (r[STENCIL] >> 24) & 1;
    int stencil = rm == 2 && ahi;
    int yy = yaddr(v, y, fbz & (1u << 17));
    unsigned ca = 0, aa = 0;
    int uses_aux = stencil || (fbz & (16 | 1024)) || (rm == 0 && (fbz & (1u << 18)) && (alpha & 16));
    if ((uses_aux && !addr(v, 1, x, yy, &aa)) || ((fbz & 512 || alpha & 16) && !addr(v, 0, x, yy, &ca)))
        return 0;
    uint32_t aux = uses_aux ? loadword(v, aa, n) : 0;
    unsigned sm = (r[STENCIL] >> 8) & 255;
    if (stencil && !compare(r[STENCIL] >> 25, r[STENCIL] & sm, (aux >> 24) & sm)) {
        putst(v, aa, aux, 0);
        pt_vsa_count(v, ST_FAIL);
        return 1;
    }
    if ((fbz & 16) && !compare(fbz >> 5, fbz & (1u << 20) ? r[ZA] & dz : depth, aux & dz)) {
        if (stencil)
            putst(v, aa, aux, 1);
        pt_vsa_count(v, DEPTH_FAIL);
        return 1;
    }
    unsigned cr = (ex >> 31) ? (ex & 7) : path & 3, ar = (ex >> 31) ? (ex >> 16) & 3 : (path >> 2) & 3;
    uint32_t o[] = {iter,
                    tex,
                    r[COLOR1],
                    lfb ? iter : 0,
                    (iter >> 24) * 0x01010101u,
                    (tex >> 24) * 0x01010101u,
                    (r[COLOR1] >> 24) * 0x01010101u,
                    0};
    unsigned ao = ch(o[ar], 3);
    if ((fbz & 2) && chroma(r, o[cr])) {
        pt_vsa_count(v, CHROMA_FAIL);
        return 1;
    }
    if ((fbz & (1u << 13)) && !(ao & 1)) {
        pt_vsa_count(v, ALPHA_FAIL);
        return 1;
    }
    unsigned ia = iter >> 24, ta = tex >> 24, za = z >> (rm == 2 ? 16 : 8), c0a = r[COLOR0] >> 24,
             c1a = r[COLOR1] >> 24;
    double ww = fmod(floor(w), 65536.0);
    if (ww < 0)
        ww += 65536;
    unsigned wi = (unsigned)ww;
    if (path & (1u << 28))
        wi = w < 0 ? 0 : w >= 255 ? 255 : (unsigned)w;
    else
        wi = wi == 65535 ? 0 : wi == 256 ? 255 : wi & 255;
    unsigned locala[] = {ia, c0a, za, wi, ta, 0, 0, 0};
    unsigned al = locala[(ex >> 31) ? (ex >> 18) & 7 : (path >> 5) & 3];
    unsigned a = comb(path >> 17, (ex >> 21) & 127, ao, al, ao, al, ta, ia, c1a, 0, ta);
    if ((alpha & 1) && !compare(alpha >> 1, a, alpha >> 24)) {
        pt_vsa_count(v, ALPHA_FAIL);
        return 1;
    }
    uint32_t ls[] = {iter, r[COLOR0], tex, ia * 0x01010101u, c0a * 0x01010101u, ta * 0x01010101u, 0, 0};
    unsigned lc = path & 128 ? !!(ta & 128) : (ex >> 31) ? (ex >> 3) & 7 : (path >> 4) & 1;
    uint32_t old = ((fbz & 512) || (alpha & 16)) ? loadword(v, ca, n) : 0;
    uint32_t dst = rm == 2 ? old : expand16(old, rm == 1);
    unsigned da = rm == 0 ? (fbz & (1u << 18) ? aux & 255 : 255) : dst >> 24;
    unsigned fa = fog_alpha(r, wz, za, ia, x, y);
    uint32_t rgba = 0;
    for (unsigned c = 0; c < 4; c++) {
        unsigned ss[] = {ch(iter, c), ch(r[COLOR1], c), ia, c1a, 0, 0, 0, 0};
        unsigned m7 = (ex >> 31) ? ss[(ex >> 6) & 7] : 0;
        unsigned src = c == 3 ? a
                              : comb(path >> 8, (ex >> 9) & 127, ch(o[cr], c), ch(ls[lc], c), ao, al, ta, ch(tex, c), 0,
                                     m7, ch(tex, c));
        unsigned raw = src;
        if (c < 3 && (fog & 1)) {
            int base = fog & 4 ? 0 : (int)src;
            int fc = ch(r[FOG_COLOR], c);
            int d = (fog & 2 ? 0 : fc) - base;
            src = clamp(base + (fog & 32 ? fc : (d * (int)(fa + 1) >> 8)), 255);
        }
        if (alpha & 16) {
            unsigned dd = c == 3 ? da : ch(dst, c);
            int s = (int)(src * factor((alpha >> (c == 3 ? 16 : 8)) & 15, src, dd, a, da, raw, 0));
            int d = (int)(dd * factor((alpha >> (c == 3 ? 20 : 12)) & 15, dd, src, a, da, raw, 1));
            unsigned ctrl = fog >> (c == 3 ? 10 : 8);
            src = clamp((ctrl & 2 ? (ctrl & 1 ? d - s : s - d) : s + d) >> 8, 255);
        }
        rgba |= (uint32_t)src << (8 * c);
    }
    if (stencil)
        putst(v, aa, aux, 2);
    if (fbz & 1024) {
        uint32_t d = rm == 0 && (fbz & (1u << 18)) ? rgba >> 24 : depth;
        if (n == 4)
            d |= (uint32_t)v->ram[aa + 3] << 24;
        storeword(v, aa, n, d);
    }
    if (fbz & 512) {
        uint32_t mask = color_mask(v);
        storeword(v, ca, n, (old & ~mask) | (pack(v, rgba, x, y, fbz & 256) & mask));
    }
    pt_vsa_count(v, PIX_OUT);
    return 1;
}

static float real32(uint32_t n) {
    float f;
    memcpy(&f, &n, 4);
    return f;
}
static int32_t signbits(uint32_t val, unsigned b) {
    uint32_t m = 1u << (b - 1);
    return (int32_t)((val & (m - 1)) - (val & m));
}
/* Coordinates become 12.4 two's complement in 16 bits (Napalm 8.x): the setup unit keeps the low 16 bits, so Glide's
 * snap bias 3 << 18 (Glide 2.4 Programming Guide 14.1) vanishes. UT and Carmageddon add it and never subtract. */
static int coord(double f, int *out) {
    if (!isfinite(f) || fabs(f) >= 0x1p40)
        return 0;
    *out = signbits((uint32_t)(int64_t)floor(f * 16 + 0.5), 16);
    return 1;
}
static double fixed(double a, unsigned frac) {
    return ldexp(trunc(ldexp(a, (int)frac)), -(int)frac);
}
static unsigned attr_frac(unsigned k) {
    if (k <= 4)
        return 12;
    return 32; /* W, and S and T since b6-c371 (the texture units take 18 at the pixel) */
}
static int grad_write(PtVsa100 *v, unsigned reg, unsigned chips, uint32_t data) {
    unsigned slot = reg & 31, k = slot & 7, fp = reg & 32;
    if (slot < 8) {
        int c;
        if (fp) {
            if (!coord(real32(data), &c))
                return 0;
        } else
            c = signbits(data, 16);
        v->raster.xy[slot - 2] = c;
        return 1;
    }
    unsigned n = k == 7 || k == 5 || k == 6 || k == 3 ? 32 : 24;
    unsigned frac = k == 7 ? 30 : k == 5 || k == 6 ? 18 : k == 3 && (v->r3[RENDER] & 3) == 2 ? 4 : 12;
    double val = fp ? (double)real32(data) : ldexp(signbits(data, n), -(int)frac);
    if (!isfinite(val) || fabs(val) > 2147483648.)
        return 0;
    if (fp)
        val = fixed(val, k >= 5 ? 32 : frac);
    unsigned group = (slot - 8) / 8;
    static const unsigned map[] = {0, 1, 2, 4, 3, 6, 7, 5};
    if (k < 5 || k == 7) {
        if (chips & 1)
            old_plane[group][map[k]] = val;
    }
    if (k >= 5) {
        for (unsigned u = 0; u < 2; u++)
            if (chips & (2u << u))
                old_plane[group][6 + u * 3 + k - 5] = val;
    }
    return 1;
}
typedef struct {
    int x, y;
} Point;
static int64_t edge(Point a, Point b, int x, int y) {
    return (int64_t)(b.x - a.x) * (y - a.y) - (int64_t)(b.y - a.y) * (x - a.x);
}
static int covers(Point a, Point b, int x, int y) {
    int64_t e = edge(a, b, x, y);
    return e > 0 || (e == 0 && (b.y < a.y || (b.y == a.y && b.x > a.x)));
}
static unsigned wrap(double v, unsigned max, int clamped) {
    if (clamped) {
        if (!(v > 0))
            return 0;
        if (v > max)
            return max;
        return (unsigned)v;
    }
    /* The four guard bits implement the two special wraps in section 8.20. */
    double mod = fmod(floor(v), (max + 1.) * 16.);
    if (mod < 0)
        mod += (max + 1.) * 16.;
    unsigned n = (unsigned)mod;
    if (n == (max + 1) * 16 - 1)
        return 0;
    if (n == max + 1)
        return max;
    return n & max;
}
static int walk_once(PtVsa100 *v, Point a, Point b, Point c, int sign) {
    int64_t area = edge(a, b, c.x, c.y);
    if (!pt_vsa_pixel_state(v, 1))
        return 0;
    if (!area)
        return 1;
    if (sign >= 0 && sign != (area < 0))
        return 0;
    if (area < 0) {
        Point tmp = c;
        c = b;
        b = tmp;
    }
    unsigned path = v->r3[PATH];
    int ax = (int)floor(a.x / 16.), ay = (int)floor(a.y / 16.);
    double (*p)[12] = old_plane;
    if (path & (1u << 26)) {
        double dx = ax + .5 - a.x / 16., dy = ay + .5 - a.y / 16.;
        for (unsigned j = 0; j < 12; j++)
            p[0][j] += ldexp(floor(ldexp(p[1][j] * dx + p[2][j] * dy, (int)attr_frac(j))), -(int)attr_frac(j));
    }
    int x0 = (int)fmax(0, ceil((fmin(a.x, fmin(b.x, c.x)) - 8) / 16.));
    int y0 = (int)fmax(0, ceil((fmin(a.y, fmin(b.y, c.y)) - 8) / 16.));
    int x1 = (int)floor((fmax(a.x, fmax(b.x, c.x)) - 8) / 16.);
    int y1 = (int)floor((fmax(a.y, fmax(b.y, c.y)) - 8) / 16.);
    int clamp = !!(path & (1u << 28)), textured = !!(path & (1u << 27));
    double deriv[2][2][3];
    for (unsigned u = 0; u < 2; u++)
        for (unsigned d = 0; d < 2; d++) {
            memcpy(deriv[u][d], p[d + 1] + 6 + 3 * u, 3 * sizeof(double));
            deriv[u][d][0] = fixed(deriv[u][d][0], 18);
            deriv[u][d][1] = fixed(deriv[u][d][1], 18);
        }
    for (int y = y0; y <= y1; y++)
        for (int i = x0; i <= x1; i++) {
            int x = area > 0 ? i : x1 - (i - x0);
            int px = x * 16 + 8, py = y * 16 + 8;
            if (!covers(a, b, px, py) || !covers(b, c, px, py) || !covers(c, a, px, py))
                continue;
            double attr[12];
            int dx = x - ax, dy = y - ay;
            for (unsigned j = 0; j < (textured ? 12u : 6u); j++)
                attr[j] = p[0][j] + p[1][j] * dx + p[2][j] * dy;
            unsigned rgba = 0;
            for (unsigned j = 0; j < 4; j++)
                rgba |= wrap(attr[j], 255, clamp) << (j == 3 ? 24 : 16 - j * 8);
            uint32_t tex = 0;
            if (textured) {
                double stw[2][3];
                memcpy(stw, attr + 6, sizeof stw);
                for (unsigned u = 0; u < 2; u++) /* S and T as the texture units take them: 14.18 */
                    stw[u][0] = fixed(stw[u][0], 18), stw[u][1] = fixed(stw[u][1], 18);
                if (pt_vsa100_texture_sample_old(v, stw, deriv, x, y, rgba, &tex) != 1)
                    return 0;
            }
            unsigned z = wrap(attr[4], (v->r3[RENDER] & 3) == 2 ? 0xffffff : 0xffff, clamp);
            pt_vsa_count(v, PIX_IN);
            if (!old_fragment(v, x, y, rgba, tex, z, attr[5], 0))
                return 0;
        }
    pt_vsa_count(v, TRI_COUNT);
    return 1;
}
static int walk(PtVsa100 *v, Point a, Point b, Point c, int sign) {
    uint32_t aa = v->r3[AA];
    int repeat = !!(aa & (1u << 28)), first = repeat && !!(aa & (1u << 30));
    double start[12], primary[12];
    memcpy(start, old_plane[0], sizeof start);
    int ok = 1;
    for (int i = first; i <= repeat; i++) {
        int ox = signbits(aa >> (14 * i), 7), oy = signbits(aa >> (14 * i + 7), 7);
        if (i)
            memcpy(old_plane[0], start, sizeof start);
        v->raster.secondary_pass = (unsigned)i;
        ok = walk_once(v, (Point){a.x + ox, a.y + oy}, (Point){b.x + ox, b.y + oy}, (Point){c.x + ox, c.y + oy}, sign);
        if (!i)
            memcpy(primary, old_plane[0], sizeof primary);
        if (!ok)
            break;
    }
    if (repeat && !first)
        memcpy(old_plane[0], primary, sizeof primary);
    v->raster.secondary_pass = 0;
    return ok;
}
static int direct(PtVsa100 *v, uint32_t sign) {
    int *xy = v->raster.xy;
    return walk(v, (Point){xy[0], xy[1]}, (Point){xy[2], xy[3]}, (Point){xy[4], xy[5]}, (int)(sign >> 31));
}
static int setup(PtVsa100 *v, int begin) {
    PtVsa1003D *g = &v->raster;
    uint32_t *r = v->r3, mode = r[SETUP];
    static const unsigned offset[] = {RED, GREEN, BLUE, ALPHA_V, Z_V, W_V, S0_V, T0_V, W0_V, S1_V, T1_V, W1_V};
    static const unsigned mask[] = {1, 1, 1, 2, 4, 8, 32, 32, 16, 128, 128, 64};
    PtVsaVertex current = {0};
    current.x = real32(r[VX]);
    current.y = real32(r[VY]);
    /* The setup unit takes any value and never stops the FIFO. Games leave parameters the pipeline does not use
     * uninitialised (Carmageddon's Wb: f0f0f0f0, u628): those saturate here; a triangle with a coordinate the
     * iterators cannot hold is skipped. */
    for (unsigned i = 0; i < 12; i++) {
        unsigned key = offset[i];
        if (i == 8 && !(mode & 16))
            key = W_V;
        if (i >= 9 && !(mode & mask[i]))
            key = i == 11 ? (mode & 16 ? W0_V : W_V) : offset[i - 3];
        double a = real32(r[key]);
        current.attr[i] = isnan(a) ? 0 : fmax(-2147483648., fmin(2147483648., a));
    }
    if (begin) {
        g->vertices = 1;
        g->parity = 0;
        g->vertex[0] = current;
        return 1;
    }
    if (g->vertices < 2) {
        g->vertex[g->vertices++] = current;
        return 1;
    }
    PtVsaVertex a = g->vertex[0], b = g->vertex[1], c = current;
    g->vertex[0] = (mode & (1u << 16)) ? a : b;
    g->vertex[1] = c;
    double dx = b.x - a.x, dy = b.y - a.y, ex = c.x - a.x, ey = c.y - a.y, area = dx * ey - dy * ex;
    unsigned invert = (mode & ((1u << 16) | (1u << 19))) ? 0 : g->parity;
    g->parity ^= 1;
    if (!area || ((mode & (1u << 17)) && ((area < 0) ^ invert) == ((mode >> 18) & 1)))
        return 1;
    for (unsigned i = 0; i < 12; i++) {
        unsigned m = mask[i];
        if (i == 8)
            m |= 8;
        if (i == 11)
            m |= 8 | 16;
        if (i == 9 || i == 10)
            m |= 32;
        if (!(m & mode))
            continue;
        double p = b.attr[i] - a.attr[i], q = c.attr[i] - a.attr[i];
        unsigned frac = attr_frac(i);
        old_plane[0][i] = fixed(a.attr[i], frac);
        old_plane[1][i] = fixed((p * ey - q * dy) / area, frac);
        old_plane[2][i] = fixed((q * dx - p * ex) / area, frac);
    }
    Point p[3];
    PtVsaVertex vs[] = {a, b, c};
    for (unsigned i = 0; i < 3; i++)
        if (!coord(vs[i].x, &p[i].x) || !coord(vs[i].y, &p[i].y))
            return 1;
    return walk(v, p[0], p[1], p[2], -1);
}
