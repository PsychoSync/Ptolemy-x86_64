/* SPDX-License-Identifier: GPL-2.0-or-later */
/* VSA-100 2D, Napalm r1.13 chapter 7. All offsets below address the 2D aperture. */
#include "pt_vsa100.h"
#include "pt_vsa100_gpu.h"
#include "vsa100_yuv.h"
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum {
    CL0 = 2,
    DB = 4,
    DF,
    SK0,
    SK1,
    DK0,
    DK1,
    ERR0,
    ERR1,
    ROPS,
    SB,
    EXTRA,
    STIP,
    STYLE,
    PA0,
    PA1,
    CL1,
    CL1MAX,
    SF,
    SS,
    SXY,
    BG,
    FG,
    DS,
    DXY,
    CMD,
    PAT = 64
};

static int coord(uint32_t v) {
    return (int)(v & 4095) - (int)(v & 4096);
}
static uint32_t xy(int x, int y) {
    return ((uint32_t)x & 8191) | (((uint32_t)y & 8191) << 16);
}
static unsigned xsize(uint32_t w) {
    return w & 8191;
}
static unsigned ysize(uint32_t w) {
    return (w >> 16) & 8191;
}
static unsigned fmt(uint32_t w) {
    return w >> 16 & 15;
}
static int yuv(unsigned f) {
    return f == 8 || f == 9;
}
static unsigned bytes(unsigned f) {
    return f == 1 ? 1 : (f >= 3 && f <= 5 ? f - 1 : 0);
}
static int reject(PtVsa100 *v, unsigned off) {
    return pt_vsa100_reject(v, PT_VSA_2D, off, 1);
}

/* Unaligned 24-bit pixels can cross the boundary of a 128-byte tile row. A linear address past the card's memory
 * wraps within the 16 MiB half its base is in: the Mac driver draws 33 rows above the screen (its cursor's save area)
 * as dstBase = the screen (0x1d00000), stride 4096, y 0xfdf = 4063 = -33 mod 4096, clip 0xfdf-0xfeb, its mono source
 * at 0x1cfdf80 (u758zzj4 CB, u758zzj1 A: refused, the command FIFO faulted and Mac OS 9 hung at start on cmdFifoDepth).
 * Inferred from that use, not from the documentation; an address inside the memory is unchanged. */
static uint64_t address(uint32_t base, uint32_t f, unsigned xbyte, unsigned y) {
    uint64_t stride = f & (base >> 31 ? 127u : 0x3fffu), b = base & 0x3ffffff;
    uint64_t delta = base >> 31 ? ((uint64_t)(y >> 5) * stride + (xbyte >> 7)) * 4096 + (y & 31) * 128 + (xbyte & 127)
                                : y * stride + xbyte;
    if (!(base >> 31) && b + delta >= PT_VSA_RAM)
        return (b & ~0xffffffull) | ((b + delta) & 0xffffff);
    return b + delta;
}
/* n bytes of a pixel of a 2D surface (base register, format register) at x, y, read or written; 0 outside the card's
 * memory. */
static int surface(PtVsa100 *v, unsigned base, unsigned form, int x, int y, unsigned n, int wr, uint32_t *value) {
    if (x < 0 || y < 0)
        return 0;
    uint64_t at[4];
    for (unsigned i = 0; i < n; i++) {
        at[i] = address(v->r2[base], v->r2[form], (unsigned)x * n + i, (unsigned)y);
        if (at[i] >= PT_VSA_RAM)
            return 0;
    }
    if (!wr)
        *value = 0;
    for (unsigned i = 0; i < n; i++) {
        if (wr)
            v->ram[at[i]] = (uint8_t)(*value >> (8 * i));
        else
            *value |= (uint32_t)v->ram[at[i]] << (8 * i);
    }
    return 1;
}
static int pixel_in_clip(const uint32_t *r, int x, int y) {
    unsigned i = r[CMD] & (1u << 23) ? CL1 : CL0;
    return x >= (int)(r[i] & 4095) && x < (int)(r[i + 1] & 4095) && y >= (int)(r[i] >> 16 & 4095) &&
           y < (int)(r[i + 1] >> 16 & 4095);
}
/* Whether pixel p of format f lies within the colour key range [lo, hi] (each channel, or the 8-bit index). */
static int key(uint32_t p, unsigned f, uint32_t lo, uint32_t hi) {
    if (f == 1)
        return (p & 255) >= (lo & 255) && (p & 255) <= (hi & 255);
    unsigned start = 0;
    for (unsigned i = 0; i < 3; i++) {
        unsigned n = f == 3 ? (i == 1 ? 6 : 5) : 8, mask = (1u << n) - 1;
        unsigned c = (p >> start) & mask;
        if (c < ((lo >> start) & mask) || c > ((hi >> start) & mask))
            return 0;
        start += n;
    }
    return 1;
}
/* A pixel from source format s to destination format d: RGB565 to and from 24- or 32-bit RGB; between the others the
 * low 24 bits as they are. */
static uint32_t convert(uint32_t p, unsigned s, unsigned d) {
    if (s == d)
        return p;
    if (s == 3) {
        unsigned r = p >> 11, g = p >> 5 & 63, b = p & 31;
        return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    }
    if (d == 3)
        return ((p >> 8) & 0xf800) | ((p >> 5) & 0x7e0) | ((p >> 3) & 31);
    return p & 0xffffff;
}
/* Shannon expansion on P, S and D in the ternary raster-op truth table. */
static uint32_t raster(unsigned op, uint32_t p, uint32_t s, uint32_t d) {
    uint32_t out = 0;
    for (unsigned k = 0; k < 8; k++)
        if (op & (1u << k))
            out |= (k & 4 ? p : ~p) & (k & 2 ? s : ~s) & (k & 1 ? d : ~d);
    return out;
}
/* One destination pixel of a 2D operation: clip, colour keys, the ROP with source, pattern and destination, the write.
 * 0: the destination is outside the card's memory. */
static int paint(PtVsa100 *v, int x, int y, uint32_t s, unsigned sf, int use_key) {
    uint32_t *r = v->r2, cmd = r[CMD], d, pat = 0;
    unsigned df = fmt(r[DF]), n = bytes(df);
    if (!pixel_in_clip(r, x, y))
        return 1;
    if (!surface(v, DB, DF, x, y, n, 0, &d))
        return 0;
    unsigned px = ((unsigned)x + (cmd >> 17)) & 7;
    unsigned py = r[EXTRA] & 8 ? 0 : ((unsigned)y + (cmd >> 20)) & 7;
    if (cmd & (1u << 13)) {
        unsigned bit = py * 8 + 7 - px;
        int one = (r[PAT + bit / 32] >> (bit & 31)) & 1;
        if (!one && (cmd & (1u << 16)))
            return 1;
        pat = r[one ? FG : BG];
    } else {
        unsigned at = (py * 8 + px) * n;
        for (unsigned i = 0; i < n; i++)
            pat |= ((r[PAT + (at + i) / 4] >> ((at + i) % 4 * 8)) & 255) << (i * 8);
    }
    unsigned select = ((r[EXTRA] & 1) && use_key && sf && key(s, sf, r[SK0], r[SK1])) * 2u +
                      ((r[EXTRA] & 2) && key(d, df, r[DK0], r[DK1]));
    unsigned op = select ? ((r[ROPS] >> ((select - 1) * 8)) & 255) : cmd >> 24;
    if (!sf) {
        if (!s && (cmd & (1u << 16)))
            return 1;
        s = r[s ? FG : BG];
    } else
        s = convert(s, sf, df);
    uint32_t result = raster(op, pat, s, d);
    if (r[EXTRA] & (1u << 28))
        result = (result & 0x7fff) | (d & 0x8000);
    return surface(v, DB, DF, x, y, n, 1, &result);
}
/* After an operation, dstXY moves past the rectangle where the command's bits 10 and 11 ask. */
static void advance(uint32_t *r) {
    int x = coord(r[DXY]), y = coord(r[DXY] >> 16);
    if (r[CMD] & (1u << 10))
        x += (int)xsize(r[DS]);
    if (r[CMD] & (1u << 11))
        y += (int)ysize(r[DS]);
    r[DXY] = xy(x, y);
}
static int compatible(unsigned sf, unsigned df) {
    if (yuv(sf))
        return df >= 3 && df <= 5;
    return bytes(df) && (!sf || (bytes(sf) && ((sf == 1) == (df == 1))));
}
/* A rectangle operation from the registers: screen-to-screen blit (op 1, in the direction its bits ask), stretch blit
 * (2), rectangle fill (5). */
static int rectangle(PtVsa100 *v, unsigned op) {
    uint32_t *r = v->r2;
    unsigned w = xsize(r[DS]), h = ysize(r[DS]), sw = op == 2 ? xsize(r[SS]) : w, sh = op == 2 ? ysize(r[SS]) : h;
    int dx = coord(r[DXY]), dy = coord(r[DXY] >> 16), sx = coord(r[SXY]), sy = coord(r[SXY] >> 16);
    int xdir = op == 1 && (r[CMD] & (1u << 14)) ? -1 : 1, ydir = op == 1 && (r[CMD] & (1u << 15)) ? -1 : 1;
    unsigned sf = op == 5 ? fmt(r[DF]) : fmt(r[SF]);
    if (!compatible(sf, fmt(r[DF])) || (op == 2 && (r[ERR0] >> 31 || r[ERR1] >> 31)))
        return 0;
    if (yuv(sf) && ((r[SB] & 3) || (r[SB] >> 31 ? (r[SF] & (3u << 22)) : (r[SF] & 3))))
        return 0;
    if (xdir < 0 && (sf != fmt(r[DF]) || (r[EXTRA] & 3)))
        return 0;
    if (!sw || !sh || !w || !h) {
        advance(r);
        return 1;
    }
    for (unsigned j = 0; j < h; j++) {
        int y = dy + (int)j * ydir, source_y = sy + (int)((uint64_t)j * sh / h) * ydir;
        unsigned clip = (r[CMD] & (1u << 23)) ? CL1 : CL0;
        if (y < (int)(r[clip] >> 16 & 4095) || y >= (int)(r[clip + 1] >> 16 & 4095))
            continue;
        for (unsigned i = 0; i < w; i++) {
            int x = dx + (int)i * xdir;
            if (!pixel_in_clip(r, x, y))
                continue;
            uint32_t s = r[FG];
            if (op != 5) {
                int source_x = sx + (int)((uint64_t)i * sw / w) * xdir;
                if (!sf) {
                    if (source_x < 0 || !surface(v, SB, SF, source_x >> 3, source_y, 1, 0, &s))
                        return 0;
                    s = s >> (7 - (source_x & 7)) & 1;
                } else if (yuv(sf)) {
                    uint32_t pair;
                    if (source_x < 0 || !surface(v, SB, SF, source_x / 2, source_y, 4, 0, &pair))
                        return 0;
                    s = vsa_yuv_rgb(pair, (unsigned)source_x, sf == 9);
                } else if (!surface(v, SB, SF, source_x, source_y, bytes(sf), 0, &s))
                    return 0;
            }
            if (!paint(v, x, y, s, sf, op != 5))
                return 0;
        }
    }
    advance(r);
    return 1;
}
/* A line from srcXY to dstXY by Bresenham's rule, the starting error from bresError0 when it is set; `last` draws the
 * end pixel too. */
static int line(PtVsa100 *v, int last) {
    uint32_t *r = v->r2;
    int x = coord(r[SXY]), y = coord(r[SXY] >> 16), ex = coord(r[DXY]), ey = coord(r[DXY] >> 16);
    int ax = abs(ex - x), ay = abs(ey - y), sx = x < ex ? 1 : -1, sy = y < ey ? 1 : -1;
    int xmajor = ax >= ay, major = xmajor ? ax : ay, minor = xmajor ? ay : ax;
    int err = (r[ERR0] >> 31) ? (int)(r[ERR0] & 65535) - (int)(r[ERR0] & 65536) : 2 * minor - major;
    int tie = (r[CMD] & (1u << 9)) ? (xmajor ? sx : sy) > 0 : 1;
    unsigned repeat = r[STYLE] & 255, maxbit = r[STYLE] >> 8 & 31, frac = r[STYLE] >> 16 & 255,
             bit = r[STYLE] >> 24 & 31;
    if (!bytes(fmt(r[DF])))
        return 0;
    for (int i = 0; i < major + last; i++) {
        int one = !(r[CMD] & (1u << 12)) || (r[STIP] & (1u << bit));
        if ((one || !(r[CMD] & (1u << 16))) && !paint(v, x, y, r[one ? FG : BG], fmt(r[DF]), 0))
            return 0;
        if (r[CMD] & (1u << 12)) {
            if (frac == repeat) {
                frac = 0;
                bit = bit == maxbit ? 0 : (bit + 1) & 31;
            } else
                frac = (frac + 1) & 255;
        }
        if (err > 0 || (!err && tie)) {
            if (xmajor)
                y += sy;
            else
                x += sx;
            err -= 2 * major;
        }
        if (xmajor)
            x += sx;
        else
            y += sy;
        err += 2 * minor;
    }
    r[STYLE] = (r[STYLE] & 0xffff) | (frac << 16) | (bit << 24);
    r[SXY] = r[DXY];
    return 1;
}
static int edge_x(uint32_t a, uint32_t b, int y) {
    int x = coord(a), ay = coord(a >> 16), by = coord(b >> 16), height = by - ay;
    int num = (coord(b) - x) * (y - ay);
    return x + num / height + (num % height > 0);
}
/* One vertex of a polygon fill: the left and right edges walk down and the spans between them are filled. */
static int polygon(PtVsa100 *v, uint32_t vertex) {
    uint32_t *r = v->r2, *top = v->blt.edge_top;
    if (!bytes(fmt(r[DF])) || (r[ERR0] >> 31) || (r[ERR1] >> 31))
        return 0;
    int side = coord(r[SXY] >> 16) > coord(r[DXY] >> 16);
    unsigned index = side ? DXY : SXY;
    if (coord(vertex >> 16) < coord(r[index] >> 16))
        return 0;
    top[side] = r[index];
    r[index] = vertex;
    int y0 = coord(top[0] >> 16), y1 = coord(r[SXY] >> 16), other = coord(top[1] >> 16);
    if (other > y0)
        y0 = other;
    other = coord(r[DXY] >> 16);
    if (other < y1)
        y1 = other;
    for (int y = y0; y < y1; y++) {
        int left = edge_x(top[0], r[SXY], y), right = edge_x(top[1], r[DXY], y);
        for (int x = left; x < right; x++)
            if (!paint(v, x, y, r[FG], fmt(r[DF]), 0))
                return 0;
    }
    return 1;
}
/* Begins a host blit: the host's words go to the launch area until the rectangle is complete. */
static void host_start(PtVsa100 *v) {
    PtVsa1002D *b = &v->blt;
    b->active = 1;
    b->used = 0;
    b->row = 0;
    b->skip = 0;
    unsigned x = v->r2[SXY] & (fmt(v->r2[SF]) ? 3 : 31);
    b->first_bit = fmt(v->r2[SF]) ? x * 8 : x;
    b->skip = b->first_bit / 8;
    b->first_bit &= 7;
}
/* One word of a host blit (op 3) or stretched host blit (op 4): its pixels or mono bits into the current row, painted
 * as rows fill. 0: formats or state the model does not convert. */
static int host_word(PtVsa100 *v, uint32_t data) {
    uint32_t *r = v->r2, sreg = r[SF];
    unsigned sf = fmt(sreg), df = fmt(r[DF]), n = bytes(sf), w = xsize(r[DS]), h = ysize(r[DS]);
    unsigned sw = (r[CMD] & 15) == 4 ? xsize(r[SS]) : w, pack = sreg >> 22 & 3;
    if (!compatible(sf, df) || ((r[CMD] & 15) == 4 && (r[ERR1] >> 31)))
        return 0;
    if (!w || !h || !sw)
        return 1;
    if (yuv(sf)) {
        /* A complete chroma pair is available for an odd last pixel in a dword-aligned row. */
        if ((r[SXY] & 3) || (sreg & 3) || ((sw & 1) && (pack == 1 || pack == 2)))
            return 0;
        n = 2;
    }
    PtVsa1002D *b = &v->blt;
    if (b->active == 2)
        return 1; /* Ignore trailing words after a completed transfer. */
    if (!b->active)
        host_start(v);
    if (sreg & (1u << 20))
        data = __builtin_bswap32(data);
    if (sreg & (1u << 21))
        data = (data << 16) | (data >> 16);
    for (unsigned k = 0; k < 4; k++) {
        if (!b->active)
            break;
        if (b->skip) {
            b->skip--;
            continue;
        }
        unsigned bits = n ? 8 * n : 1, total = (b->first_bit + sw * bits + 7) / 8;
        if (yuv(sf))
            total = (total + 3) & ~3u;
        b->host_row[b->used++] = (uint8_t)(data >> (k * 8));
        if (b->used != total)
            continue;
        int dx = coord(r[DXY]), dy = coord(r[DXY] >> 16) + (int)b->row * (r[CMD] & (1u << 15) ? -1 : 1);
        for (unsigned i = 0; i < w; i++) {
            unsigned bit = b->first_bit + (unsigned)((uint64_t)i * sw / w) * bits;
            uint32_t s = 0;
            if (!n)
                s = b->host_row[bit / 8] >> (7 - (bit & 7)) & 1;
            else if (yuv(sf)) {
                unsigned sx = bit / 16;
                const uint8_t *p = b->host_row + 4 * (sx / 2);
                uint32_t pair = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
                s = vsa_yuv_rgb(pair, sx, sf == 9);
            } else
                for (unsigned j = 0; j < n; j++)
                    s |= (uint32_t)b->host_row[bit / 8 + j] << (j * 8);
            if (!paint(v, dx + (int)i, dy, s, sf, 1))
                return 0;
        }
        if (++b->row == h) {
            b->active = 2;
            advance(r);
            break;
        }
        /* Spans lie in one stream: each starts a stride after the previous one (Banshee 2D databook, srcFormat and
         * host-to-screen blts), the stride register's or, packed, the span's width aligned. The Finder's labels in
         * 256 colours come as 72-pixel spans 76 bytes apart (u634c). An unaligned mono span can share its boundary
         * byte with the next. */
        b->used = 0;
        unsigned align = pack ? 1u << (pack - 1) : 1;
        unsigned stride = pack ? ((sw * bits + 7) / 8 + align - 1) & ~(align - 1) : (sreg & 0x3fff);
        if (stride < total) {
            memmove(b->host_row, b->host_row + stride, total - stride);
            b->used = total - stride;
        } else
            b->skip = stride - total;
    }
    return 1;
}
/* The bytes of the memory the pixels of columns x0..x1 of rows y0..y1 of the destination lie in (address()), n bytes
 * a pixel; 0 where they are not in one piece of the memory. */
static int reach(const uint32_t *r, unsigned n, int x0, int y0, int x1, int y1, uint32_t *lo, uint32_t *hi) {
    unsigned tile = r[DB] >> 31, first = (unsigned)x0 * n, last = (unsigned)x1 * n + n - 1;
    if (x0 < 0 || y0 < 0 || x1 < x0 || y1 < y0)
        return 0;
    uint64_t from = address(r[DB], r[DF], tile ? first & ~127u : first, tile ? (unsigned)y0 & ~31u : (unsigned)y0);
    uint64_t to = address(r[DB], r[DF], tile ? last | 127 : last, tile ? (unsigned)y1 | 31 : (unsigned)y1) + 1;
    *lo = (uint32_t)from;
    *hi = (uint32_t)to;
    return from < to && to <= PT_VSA_RAM;
}
/* What a rectangle fill (op 5) or a host blit (3, 4) writes, its rectangle inside the clip rectangle, is all of the
 * memory the operation touches: the batches that hold other bytes go on. A fill that only stores its colour - the
 * source copied, no pattern bit left out, no key, no 1555 mask, no wait - goes among the batch's records where the
 * batches take it (pt_vsa100_gpu_words): 1, it is done. Any other operation has the batches drawn first. */
static int batches(PtVsa100 *v, unsigned op) {
    uint32_t *r = v->r2, cmd = r[CMD], lo, hi;
    unsigned n = bytes(fmt(r[DF])), clip = cmd & (1u << 23) ? CL1 : CL0, w = xsize(r[DS]), h = ysize(r[DS]);
    int up = op != 5 && (cmd & (1u << 15)), x0 = coord(r[DXY]), y0 = coord(r[DXY] >> 16) - (up ? (int)h - 1 : 0);
    int x1 = x0 + (int)w - 1, y1 = y0 + (int)h - 1, cx = (int)(r[clip + 1] & 4095),
        cy = (int)(r[clip + 1] >> 16 & 4095);
    x0 = x0 < (int)(r[clip] & 4095) ? (int)(r[clip] & 4095) : x0;
    y0 = y0 < (int)(r[clip] >> 16 & 4095) ? (int)(r[clip] >> 16 & 4095) : y0;
    x1 = x1 < cx ? x1 : cx - 1;
    y1 = y1 < cy ? y1 : cy - 1;
    if ((op != 3 && op != 4 && op != 5) || !n || !reach(r, n, x0, y0, x1, y1, &lo, &hi)) {
        pt_vsa100_gpu_flush_for(v, PT_VSA_FLUSH_2D);
        return 0;
    }
    if (op == 5 && cmd >> 24 == 0xcc && !(cmd & (1u << 16)) && !(r[EXTRA] & (2 | 4 | 1u << 28)) &&
        pt_vsa100_gpu_words(v, r[DB] & 0x3ffffff, r[DB] >> 31 ? 0x8000 | (r[DF] & 127) : r[DF] & 0x3fff, n, x0, y0, x1,
                            y1, r[FG]))
        return 1;
    pt_vsa100_gpu_touch_for(v, lo, hi - lo, PT_VSA_FLUSH_2D);
    return 0;
}
/* A 2D register access: the registers as written, and the side effects - a command's start, launch area words, host
 * blit data. dram_port: through I/O register 30h. */
static int access_2d(PtVsa100 *v, uint32_t off, unsigned size, int write, uint32_t *value, int dram_port) {
    uint32_t *r = v->r2;
    if (!size || (size != 1 && size != 2 && size != 4) || off >= 512 || off % size)
        return 0;
    unsigned reg = off / 4, shift = (off & 3) * 8;
    uint32_t mask = UINT32_MAX >> ((4 - size) * 8);
    if (reg < 2 || (reg > CMD && reg < 32))
        return 0;
    int launch = reg >= 32 && reg < 64;
    if (launch && (!write || size != 4))
        return pt_vsa100_reject(v, PT_VSA_2D, off, write);
    if (reg == PA0 || reg == PA1)
        reg = PAT + reg - PA0;
    if (!write) {
        *value = (r[reg] >> shift) & mask;
        return 1;
    }
    uint32_t data = (r[reg] & ~(mask << shift)) | ((*value & mask) << shift);
    if (!launch)
        r[reg] = data;
    unsigned op = r[CMD] & 15;
    if (reg == CMD) {
        v->blt.dram_from_port = dram_port;
        v->blt.active = 0;
        if (op == 8) {
            if (data & 256)
                r[DXY] = r[SXY];
            v->blt.edge_top[0] = r[SXY];
            v->blt.edge_top[1] = r[DXY];
            return 1;
        }
        if (op == 3 || op == 4) {
            host_start(v);
            return 1;
        }
        if (!(data & 256))
            return 1;
    } else if (!launch) {
        if (reg == DS || reg == SS || reg == SF || reg == DF)
            v->blt.active = 0;
        if (reg == SXY || reg == DXY) {
            v->blt.edge_top[reg == DXY] = data;
            v->blt.active = 0;
        }
        return 1;
    }
    if (!op)
        return 1;
    /* An operation reads or writes the memory: the batches that hold its bytes are drawn first, and a fill that only
     * stores a word goes among the batch's records (batches). Drawing every batch here cost Unreal's flyby 60 % of the
     * vCPU (b6-027b sample) and Unreal Tournament in SLI 41 % (b6-135s). */
    if (launch && op == 5)
        r[DXY] = data;
    if (batches(v, op)) {
        advance(r);
        return 1;
    }
    unsigned sf = fmt(r[SF]);
    /* The 1555 path is a post-ROP write mask. Conversion and key comparison lack a 1555 encoding. */
    if (op <= 8 && (r[EXTRA] & (1u << 28)) &&
        (fmt(r[DF]) != 3 || (r[EXTRA] & 2) || (op <= 4 && sf && (sf != 3 || (r[EXTRA] & 1)))))
        return reject(v, off);
    if (op <= 4 && yuv(sf) && (r[EXTRA] & 1))
        return reject(v, off);
    if (r[EXTRA] & 4) {
        if (op == 3 || op == 4)
            return reject(v, off); /* Non-DMA host blits must not wait for vsync. */
        if (!v->blt.wait_vblank) {
            v->blt.wait_retrace = v->retraces;
            v->blt.wait_vblank = 1;
        }
        if (v->retraces == v->blt.wait_retrace && pt_vsa100_retracing(v)) /* no retrace will come: not waited for */
            return PT_VSA_WAIT;
        v->blt.wait_vblank = 0;
    }
    if (op == 3 || op == 4)
        return host_word(v, data) ? 1 : reject(v, off);
    if (op == 13) {
        /* Section 7.4.1: twelve address and two bank pins. The Mac board uses SDRAM. */
        v->dram_mode = r[v->blt.dram_from_port ? SB : FG] & 0x3fff;
        return PT_VSA_OK;
    }
    if (op == 8)
        return polygon(v, data) ? 1 : reject(v, off);
    if (launch)
        r[op <= 2 ? SXY : DXY] = data;
    if (op == 1 || op == 2 || op == 5)
        return rectangle(v, op) ? 1 : reject(v, off);
    if (op == 6 || op == 7)
        return line(v, op == 6) ? 1 : reject(v, off);
    return reject(v, off);
}

/* First issued operation per mode, including independently accepted and rejected attempts. */
static void trace_mode(PtVsa100 *v, uint32_t off, unsigned size, uint32_t data, uint32_t src, uint32_t dst, int rc) {
    const uint32_t *r = v->r2;
    uint32_t cmd = r[CMD], op = cmd & 15;
    uint32_t alignment = op == 3 || op == 4 ? (src & (fmt(r[SF]) ? 3u : 31u)) : 0;
    unsigned pattern = 0;
    if (cmd & (1u << 13)) {
        uint32_t a = r[PAT], b = r[PAT+1];
        pattern = (a == b && !a) ? 1 : (a == b && a == UINT32_MAX) ? 2 :
                  (a == b && (a == 0x55aa55aau || a == 0xaa55aa55u)) ? 3 : 4;
    }
    uint32_t key[] = {cmd & ~(63u << 17), r[EXTRA], (r[EXTRA] & 3) ? r[ROPS] : 0,
                      (r[SF] >> 16 & 255) | (fmt(r[DF]) << 8) | ((r[SB] >> 31) << 12) |
                      ((r[DB] >> 31) << 13) | (alignment << 14) | ((unsigned)(rc + 2) << 19) |
                      (!!v->fifo_dispatch << 22) | (pattern << 23)};
    unsigned bound = sizeof v->blt.seen / sizeof v->blt.seen[0];
    for (unsigned i = 0; i < v->blt.modes; i++)
        if (!memcmp(v->blt.seen[i], key, sizeof key))
            return;
    if (v->blt.modes == bound) {
        fprintf(stderr, "voodoo5 2d-log: chip=%u limit=%u\n", v->raster.chip_id, bound);
        v->blt.trace = 0;
        return;
    }
    memcpy(v->blt.seen[v->blt.modes++], key, sizeof key);
    unsigned clip = cmd & (1u << 23) ? CL1 : CL0;
    unsigned spitch = r[SF] & (r[SB] >> 31 ? 127u : 0x3fffu);
    unsigned dpitch = r[DF] & (r[DB] >> 31 ? 127u : 0x3fffu);
    fprintf(stderr, "voodoo5 2d: ns=%llu chip=%u via=%s rc=%d cmd=%08x op=%u rop=%02x extra=%08x "
            "rops=%08x sb=%08x sf=%08x spitch=%u db=%08x df=%08x dpitch=%u ss=%08x ds=%08x src=%08x dst=%08x "
            "clip=%08x,%08x colors=%08x,%08x pattern=%08x,%08x port=%03x bytes=%u word=%08x\n",
            (unsigned long long)v->now_ns, v->raster.chip_id, v->fifo_dispatch ? "fifo" : "bar", rc, cmd, op,
            cmd >> 24, r[EXTRA], r[ROPS], r[SB], r[SF], spitch, r[DB], r[DF], dpitch, r[SS], r[DS], src, dst,
            r[clip], r[clip + 1], r[BG], r[FG], r[PAT], r[PAT + 1], off, size, data);
}

int pt_vsa100_2d(PtVsa100 *v, uint32_t off, unsigned size, int write, uint32_t *value) {
    int command = off / 4 == CMD;
    int launch = off >= 0x80 && off < 0x100 && size == 4;
    if (!v->blt.trace || !write || (!command && !launch) ||
        (size != 1 && size != 2 && size != 4) || off % size)
        return access_2d(v, off, size, write, value, 0);
    uint32_t data = *value, cmd = v->r2[CMD];
    if (command) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = UINT32_MAX >> ((4 - size) * 8);
        cmd = (cmd & ~(mask << shift)) | ((data & mask) << shift);
    }
    unsigned op = cmd & 15;
    int host = op == 3 || op == 4;
    int immediate = command && (cmd & 256) && !host && op != 8;
    if (!op || op > 8 || (!immediate && !launch) ||
        (host && (v->blt.row || v->blt.used || v->blt.active == 2)))
        return access_2d(v, off, size, write, value, 0);
    uint32_t src = launch && op <= 2 ? data : v->r2[SXY];
    uint32_t dst = launch && op >= 5 && op <= 7 ? data : v->r2[DXY];
    int rc = access_2d(v, off, size, write, value, 0);
    trace_mode(v, off, size, data, src, dst, rc);
    return rc;
}
int pt_vsa100_dram_command(PtVsa100 *v, unsigned lane, unsigned size, int write, uint32_t *value) {
    return access_2d(v, 4 * CMD + lane, size, write, value, 1);
}
