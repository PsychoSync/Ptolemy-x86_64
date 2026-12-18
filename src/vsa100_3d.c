/* SPDX-License-Identifier: GPL-2.0-or-later */
/* VSA-100 setup, command issue and raster walking (Napalm r1.13, chapter 8). */
#include "pt_vsa100_gpu.h"
#include "vsa100_pixel.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static float real32(uint32_t n) {
    float f;
    memcpy(&f, &n, 4);
    return f;
}
static uint32_t realbits(float f) {
    uint32_t n;
    memcpy(&n, &f, 4);
    return n;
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
/* The fraction bits a plane is kept with. Z keeps 12 at 32 bpp too, though its registers take 4 there: the 3dfx GL
 * offsets Quake 3's marks by 3 units of the 24-bit depth (zaColor fffffd), and with 4 the setup put a mark and the wall
 * under it further apart than that, so the marks broke into pieces (owner 16.12, b6-137l). S and T keep 32 as W does
 * (Napalm converts the start, fstart and slope registers into its internal fixed point, 8.6-8.12); the texture units
 * take 18 at the pixel (pt_vsa_tri_tex). With 18 a slope lost up to 2^-18 per pixel: across 264 pixels at W 2138 (UT's
 * recorded trace, 9.12) 1.4 texels at the far vertex, and Unreal's distant mountains swam as the camera turned (owner
 * 9.12). */
static unsigned kept(unsigned k) {
    return k < 5 ? 12 : 32;
}
/* A value truncated to frac fraction bits, as plane k keeps it; what 64 bits cannot hold saturates (only the W of
 * a parameter the pipeline does not use gets there). */
static int64_t fixed(double a, unsigned frac, unsigned k) {
    double t = ldexp(trunc(ldexp(a, (int)frac)), (int)(kept(k) - frac));
    return t >= 0x1p63 ? INT64_MAX : t <= -0x1p63 ? INT64_MIN : (int64_t)t;
}
/* A write of a setup register - a vertex coordinate or a start value or gradient (fixed point, or float when reg's bit
 * 5 says so) - to the chips in `chips`. 0: a value out of range. */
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
    unsigned group = (slot - 8) / 8;
    static const unsigned map[] = {0, 1, 2, 4, 3, 6, 7, 5};
    if (k < 5 || k == 7) {
        if (chips & 1)
            v->raster.plane[group][map[k]] = fixed(val, fp ? (k == 7 ? 32 : frac) : kept(map[k]), map[k]);
    }
    if (k >= 5) {
        for (unsigned u = 0; u < 2; u++)
            if (chips & (2u << u))
                v->raster.plane[group][6 + u * 3 + k - 5] = fixed(val, k == 7 || fp ? 32 : 18, 6 + u * 3 + k - 5);
    }
    return 1;
}
typedef struct {
    int x, y;
} Point;
/* One pass of a triangle over the pixels it covers, each run through the pipeline (or handed to the GPU batch). 0: a
 * state the model refuses. */
static int walk_once(PtVsa100 *v, Point a, Point b, Point c, int sign) {
    int64_t area = pt_vsa_edge(a.x, a.y, b.x, b.y, c.x, c.y);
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
    PtVsaState s;
    pt_vsa_state(v, &s);
    int textured = !!(s.path & (1u << 27));
    if (textured)
        pt_vsa100_texture_state(v, &s);
    int64_t(*p)[12] = v->raster.plane;
    PtVsaTri t = {.xy = {a.x, a.y, b.x, b.y, c.x, c.y},
                  .ax = a.x >> 4,
                  .ay = a.y >> 4,
                  .flags = v->raster.secondary_pass ? PT_VSA_TRI_SECONDARY : 0};
    if (s.path & (1u << 26)) { /* the start values move from the vertex to the pixel centre, in sixteenths */
        int dx = t.ax * 16 + 8 - a.x, dy = t.ay * 16 + 8 - a.y;
        for (unsigned j = 0; j < 12; j++)
            p[0][j] = (int64_t)((uint64_t)p[0][j] + (uint64_t)(pt_vsa_plane(0, p[1][j], p[2][j], dx, dy) >> 4));
    }
    for (unsigned d = 0; d < 3; d++)
        memcpy(t.plane[d], p[d], sizeof t.plane[d]);
    if (pt_vsa_gpu_triangle(v, &t, &s)) {
        pt_vsa_count(v, TRI_COUNT);
        return 1;
    }
    pt_vsa100_view_reclaim(v); /* walked here, the triangle writes the card's memory: the CPU's view goes stale */
    s.stipple = v->r3[STIPPLE]; /* the batch before this triangle may have stepped it */
    PtVsaBox box = pt_vsa_tri_box(&t);
    PtVsaTmuTable table[2]; /* s.tmu[i].table is i */
    for (unsigned i = 0; textured && i <= pt_vsa_tex_first(&s); i++)
        table[i] = v->texture.unit[i].table;
    for (int y = box.y0; y <= box.y1; y++)
        for (int i = box.x0; i <= box.x1; i++) {
            int x = area > 0 ? i : box.x1 - (i - box.x0);
            if (!pt_vsa_tri_covers(&t, x, y))
                continue;
            PtVsaIter it = pt_vsa_tri_iter(&t, &s, x, y);
            uint32_t tex = 0;
            if (textured) {
                PtVsaTexColor c = pt_vsa_tri_texture(&t, &s, table, v->ram, x, y, it.rgba);
                if (!c.ok) {
                    pt_vsa100_reject(v, PT_VSA_TEXTURE, 0x300u | c.color << 12, 0);
                    return 0;
                }
                tex = c.color;
            }
            pt_vsa_count(v, PIX_IN);
            if (!pt_vsa_fragment(v, &s, x, y, it.rgba, tex, it.z, it.w, 0))
                return 0;
        }
    pt_vsa_count(v, TRI_COUNT);
    return 1;
}
/* A triangle: one walk, or the two passes of antialiasing (aaCtrl), the start values restored for the second. */
static int walk(PtVsa100 *v, Point a, Point b, Point c, int sign) {
    uint32_t aa = v->r3[AA];
    int repeat = !!(aa & (1u << 28)), first = repeat && !!(aa & (1u << 30));
    int64_t start[12], primary[12];
    memcpy(start, v->raster.plane[0], sizeof start);
    int ok = 1;
    for (int i = first; i <= repeat; i++) {
        int ox = signbits(aa >> (14 * i), 7), oy = signbits(aa >> (14 * i + 7), 7);
        if (i)
            memcpy(v->raster.plane[0], start, sizeof start);
        v->raster.secondary_pass = (unsigned)i;
        ok = walk_once(v, (Point){a.x + ox, a.y + oy}, (Point){b.x + ox, b.y + oy}, (Point){c.x + ox, c.y + oy}, sign);
        if (!i)
            memcpy(primary, v->raster.plane[0], sizeof primary);
        if (!ok)
            break;
    }
    if (repeat && !first)
        memcpy(v->raster.plane[0], primary, sizeof primary);
    v->raster.secondary_pass = 0;
    return ok;
}
static int direct(PtVsa100 *v, uint32_t sign) {
    int *xy = v->raster.xy;
    return walk(v, (Point){xy[0], xy[1]}, (Point){xy[2], xy[3]}, (Point){xy[4], xy[5]}, (int)(sign >> 31));
}
/* A vertex for the setup unit (sSetupMode): with `begin`, a new strip or fan. Each new triangle gets its start values
 * and gradients from its three vertices, as the card's setup unit works them out, and is walked. */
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
        unsigned frac = kept(i);
        g->plane[0][i] = fixed(a.attr[i], frac, i);
        g->plane[1][i] = fixed((p * ey - q * dy) / area, frac, i);
        g->plane[2][i] = fixed((q * dx - p * ex) / area, frac, i);
    }
    Point p[3];
    PtVsaVertex vs[] = {a, b, c};
    for (unsigned i = 0; i < 3; i++)
        if (!coord(vs[i].x, &p[i].x) || !coord(vs[i].y, &p[i].y))
            return 1;
    return walk(v, p[0], p[1], p[2], -1);
}
void pt_vsa100_swap_tick(PtVsa100 *v) {
    PtVsa1003D *g = &v->raster;
    while (g->swaps) {
        uint32_t *entry = g->swap[0], cmd = entry[0];
        uint64_t tick = g->enqueue_retrace[0];
        if (cmd & 1) {
            uint64_t interval = g->last_swap + 1 + ((cmd >> 1) & 255);
            ++tick;
            if (tick < interval)
                tick = interval;
        } else if (tick < g->last_swap)
            tick = g->last_swap;
        if (v->retraces < tick && pt_vsa100_retracing(v))
            break;
        tick = v->retraces < tick ? v->retraces : tick; /* no retrace to wait for (b6-0106): now */
        uint64_t since = tick - g->last_swap;
        v->r3[HISTORY] = (v->r3[HISTORY] << 4) | (since > 15 ? 15 : (unsigned)since);
        if (cmd & 1024)
            v->io[0xe4 / 4] = entry[1] & 0x3ffffff;
        if (!(cmd & 512)) {
            v->io[0xfc / 4] = entry[2] & 0x3ffffff;
            g->overlay[1] = entry[3];
        }
        if (g->pending)
            g->pending--;
        g->last_swap = tick;
        g->swaps_done++;
        if (--g->swaps) {
            memcpy(g->swap[0], g->swap[1], sizeof g->swap[0]);
            g->enqueue_retrace[0] = g->enqueue_retrace[1];
        }
    }
}
static int stalled(PtVsa100 *v) {
    if (!(v->intr & 0x800))
        v->raster.irq_wait = 0;
    return v->raster.irq_wait || v->raster.swaps >= ((v->io[7] & (1u << 11)) ? 2u : 1u);
}
int pt_vsa100_lfb_stalled(PtVsa100 *v) { /* an LFB write would wait for a swap (pt_vsa100_lfb3d_peek) */
    return stalled(v);
}
int pt_vsa100_3d(PtVsa100 *v, uint32_t off, unsigned size, int write, uint32_t *word) {
    if ((off >= 0x600000 && off < 0xa00000) || (off >= 0x4000000 && off < 0x8000000)) {
        /* a download into texels the batch samples or pixels it draws ends it (pt_vsa100_texture_access): any
         * download did, about 18 batches a frame in Unreal's flyby (b6-027a) */
        return pt_vsa100_texture_access(v, off, size, write, word);
    }
    if (off >= 0x1000000 && off < 0x2000000) {
        pt_vsa100_gpu_flush_for(v, PT_VSA_FLUSH_LFB);
        if (stalled(v))
            return PT_VSA_WAIT;
        if (write && !(v->r3[CHIPMASK] & (1u << (v->raster.chip_id & 31))))
            return 1;
        int ok = pt_vsa_3d_lfb(v, off - 0x1000000, size, write, word);
        if (ok && write && (v->r3[AA] & (1u << 28))) {
            v->raster.secondary_pass = 1;
            ok = pt_vsa_3d_lfb(v, off - 0x1000000, size, write, word);
            v->raster.secondary_pass = 0;
        }
        return ok ? 1 : pt_vsa100_reject(v, PT_VSA_3DLFB, off, write);
    }
    if (off < 0x200000 || off >= 0x600000)
        return 0;
    uint32_t a = off - 0x200000, reg = (a >> 2) & 255;
    unsigned chips = (a >> 10) & 15;
    if (!chips)
        chips = 7;
    if (size != 4 || (a & 3))
        goto reject;
    uint32_t *r = v->r3;
    if (reg == 0 || reg == 1)
        return 0; /* Common status and interrupt aliases are served by the core. */
    if (reg == 0x21 || (reg > DESKTOP && reg < PENDING) || (reg > BEGIN && reg < 0xc0))
        goto reject;
    if (a & (1u << 21)) {
        unsigned slot = reg & 31;
        if (reg < 0x40 && slot >= 8)
            reg = (reg & 32) + 8 + (slot - 8) / 3 + 8 * ((slot - 8) % 3);
    }
    if (write && reg != CHIPMASK && !(r[CHIPMASK] & (1u << (v->raster.chip_id & 31))))
        return 1;
    int swizzle = !!(a & (1u << 20));
    /* The batch's pixels are due at a swap (a fill joins the batch or draws it first: pt_vsa_fill), its counters when
     * one is read or nopCMD clears them (bit 0), the stipple register when it is read or written while the batch's
     * triangles step it. Any nopCMD and stipple write drew it: Unreal's batches were drawn for them 34 192 times in
     * 2 212 frames once 2D writes no longer did (b6-029d). */
    uint32_t value = write ? (swizzle ? __builtin_bswap32(*word) : *word) : 0;
    if (write && (reg == SWAP || (reg == NOP && (value & 1))))
        pt_vsa100_gpu_flush_for(v, reg == SWAP ? PT_VSA_FLUSH_SWAP : PT_VSA_FLUSH_NOP);
    else if (write && reg == STIPPLE)
        pt_vsa100_gpu_stipple(v);
    else if (!write && ((reg >= PIX_IN && reg <= PIX_OUT) || reg == ST_FAIL || reg == STIPPLE))
        pt_vsa100_gpu_flush_for(v, PT_VSA_FLUSH_READ);
    if (!write) {
        if (reg < PATH || reg >= SETUP || (reg >= FOG_TABLE && reg < RENDER) || (reg >= COMBINE && reg <= PENDING) ||
            (reg >= NOP && reg < STIPPLE))
            goto reject;
        *word = swizzle ? __builtin_bswap32(r[reg]) : r[reg];
        return 1;
    }
    uint32_t data = swizzle ? __builtin_bswap32(*word) : *word;
    if (reg != PENDING && stalled(v))
        return PT_VSA_WAIT;
    unsigned tmask = (chips >> 1) & 3;
    if ((r[COMBINE] & (1u << 29)) && !(v->io[5] & (1u << 18)) && tmask)
        tmask = 3;
    if (reg >= 0xc0)
        return tmask ? pt_vsa100_texture_reg(v, tmask, reg * 4, data) : 1;
    if ((reg == COMBINE || reg == KEY || reg == RANGE) && tmask)
        if (pt_vsa100_texture_reg(v, tmask, reg * 4, data) != 1)
            return -2;
    if (reg < PATH && reg != 0x20 && reg != 0x40) {
        if (!grad_write(v, reg, (chips & 1) | (tmask << 1), data))
            goto reject;
        return 1;
    }
    if (!(chips & 1))
        return 1;
    /* Read-only counters ignore a write: the 3dfx OpenGL driver writes fbiStenciltestFail (0x1fc) inside a packet-4
     * block from renderMode to chipMask (u638, Cinebench 2000). */
    if ((reg >= PIX_IN && reg <= PIX_OUT) || reg == ST_FAIL || reg == HISTORY || reg == TRI_COUNT)
        return 1;
    if (reg == 0x20 || reg == 0x40) {
        if (!direct(v, data))
            goto reject;
        return 1;
    }
    if (reg == NOP) {
        if (data & 1) {
            memset(r + PIX_IN, 0, 5 * sizeof *r);
            r[ST_FAIL] = 0;
        }
        if (data & 2)
            r[TRI_COUNT] = 0;
        return 1;
    }
    if (reg == FILL) {
        pt_vsa100_view_reclaim(v); /* the fill writes the card's memory */
        int ok = pt_vsa_fill(v, data);
        if (ok && (r[AA] & (1u << 28))) {
            v->raster.secondary_pass = 1;
            ok = pt_vsa_fill(v, data);
            v->raster.secondary_pass = 0;
        }
        if (!ok)
            goto reject;
        return 1;
    }
    if (reg == PENDING) {
        if (v->raster.pending < 7)
            v->raster.pending++;
        return 1;
    }
    if (reg == SWAP) {
        pt_vsa100_swap_tick(v);
        if (v->raster.swaps >= ((v->io[7] & (1u << 11)) ? 2u : 1u))
            return PT_VSA_WAIT;
        v->raster.enqueue_retrace[v->raster.swaps] = v->retraces;
        uint32_t *e = v->raster.swap[v->raster.swaps++];
        e[0] = data;
        e[1] = r[DESKTOP];
        e[2] = r[OVERLAY_L];
        e[3] = r[OVERLAY_R];
        pt_vsa100_swap_tick(v);
        return 1;
    }
    if (reg == USER_IRQ) {
        if (v->intr & 32) {
            if ((data & 2) && (v->intr & 0x800))
                return PT_VSA_WAIT;
            if (data & 1)
                v->intr = (v->intr & ~0xff000u) | 0x800 | ((data & 0x3fc) << 10);
            if ((data & 2) && (v->intr & 0x800))
                v->raster.irq_wait = 1;
        }
        return 1;
    }
    if (reg == DRAW || reg == BEGIN) {
        if (!setup(v, reg == BEGIN)) {
            static unsigned shown;
            if (shown++ < 4) {
                fprintf(stderr, "voodoo5 setup reject: %s mode %08x xy %08x %08x attr", reg == BEGIN ? "begin" : "draw",
                        r[SETUP], r[VX], r[VY]);
                for (unsigned i = RED; i <= VY + 13; i++)
                    fprintf(stderr, " %08x", r[i]);
                fputc('\n', stderr);
            }
            goto reject;
        }
        return 1;
    }
    if ((reg == COLOR_BASE || reg == AUX_BASE) && (data >> 31))
        v->raster.secondary[reg == AUX_BASE] = data & 0x3fffff0;
    else
        r[reg] = data;
    if (reg == ARGB) {
        for (unsigned i = 0; i < 4; i++)
            r[RED + i] = realbits((float)((data >> (i == 3 ? 24 : 16 - i * 8)) & 255));
    }
    return 1;
reject:
    return pt_vsa100_reject(v, PT_VSA_3D, off, write);
}
