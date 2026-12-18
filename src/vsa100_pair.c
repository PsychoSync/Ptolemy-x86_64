/* SPDX-License-Identifier: GPL-2.0-or-later */
/* 3dfx Napalm r1.13, sections 16.24-30, 21.7 and 23. Two functions in one PCI slot. */
#include "pt_vsa100_pair.h"

static int pair_mmio(PtVsa100Pair *, unsigned fn, unsigned bar, uint32_t a, unsigned n, int wr, uint32_t *value);

int pt_vsa100_pair_attach(PtVsa100Pair *p, PtVsa100 *master, PtVsa100 *slave) {
    if (!p || !master || !slave || !master->ram || !slave->ram)
        return 0;
    uintptr_t m = (uintptr_t)master->ram, s = (uintptr_t)slave->ram;
    if ((m < s ? s - m : m - s) < PT_VSA_RAM)
        return 0;
    *p = (PtVsa100Pair){{master, slave}, 0};
    master->raster.chip_id = 0;
    slave->raster.chip_id = 1;
    master->strap1 |= 1u << 19;
    slave->strap1 |= (1u << 10) | (1u << 15) | (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21);
    master->pci[0x40 / 4] |= 1u << 28;
    slave->pci[0x40 / 4] |= 1u << 28;
    slave->pci[8 / 4] = 0x04000000 | (slave->pci[8 / 4] & 255);
    slave->io[0x28 / 4] |= 1u << 1;
    return 1;
}
int pt_vsa100_pair_config(PtVsa100Pair *p, unsigned fn, unsigned off, unsigned n, int wr, uint32_t *val) {
    if (!p || fn > 1)
        return PT_VSA_UNMAPPED;
    if (!val || !(n == 1 || n == 2 || n == 4) || (off & (n - 1)))
        return PT_VSA_REJECT;
    if (fn && !p->chip[fn]->rom_size && (off & ~3u) == 0x30) {
        if (!wr)
            *val = 0;
        return PT_VSA_OK;
    }
    return pt_vsa100_config(p->chip[fn], off, n, wr, val);
}
static unsigned aperture_mask(unsigned field) {
    static const unsigned megs[] = {128, 256, 512, 1024, 64, 32, 16, 8, 4};
    return field < 9 ? ((megs[field] << 20) - 1) : 0;
}
static int snooped(const PtVsa100Pair *p, unsigned bar, uint32_t a, unsigned *remote) {
    const PtVsa100 *m = p->chip[0], *s = p->chip[1];
    unsigned init = s->pci[0x40 / 4], decode = s->pci[0x48 / 4];
    if (bar > 1 || !(m->pci[4 / 4] & 2) || !(s->pci[4 / 4] & 2) || !(m->pci[0x40 / 4] & (1u << 11)) ||
        !(init & (1u << 11)) || !(init & (1u << 14)) || !(init & (1u << (12 + bar))))
        return 0;
    unsigned cm = aperture_mask((m->pci[0x48 / 4] >> (bar * 4)) & 15);
    unsigned mask = aperture_mask((decode >> (10 + bar * 4)) & 15);
    if (!cm || !mask || a > cm)
        return 0;
    uint32_t src = (m->pci[4 + bar] & ~cm) + a;
    uint32_t match = (bar ? decode >> 18 : init >> 15) & 1023;
    if ((src & ~mask) != ((match << 22) & ~mask))
        return 0;
    *remote = src & mask;
    return 1;
}
/* The fast linear frame buffer of function 0 (pt_vsa100_view_fault). A write that the other chip takes as well is
 * not memory of this one alone: it traps, as before. */
int pt_vsa100_pair_view_fault(PtVsa100Pair *p, uint32_t offset, int write) {
    unsigned remote;
    if (!p || (write && snooped(p, 1, offset, &remote)))
        return 0;
    return pt_vsa100_view_fault(p->chip[0], offset, write);
}
int pt_vsa100_pair_mmio(PtVsa100Pair *p, unsigned fn, unsigned bar, uint32_t a, unsigned n, int wr,
                        uint32_t *value) {
    int rc = pair_mmio(p, fn, bar, a, n, wr, value);
    /* The card runs what software bumps (cmdBump0/1) as it comes: here now, not at the board's next service. Mac OS
     * 9's 3dfx 2D driver reads its room from cmdRdPtrL alone - a read pointer not above its own is a FIFO free to its
     * end - so after a lap written with the reader still at the base it writes over the words not run. A guest whose
     * FIFO writes do not trap (pt_vsa100_view_fault) writes a lap of a window's pixels between two services:
     * u758zzm8e - the reader ran the next lap's first packet, 16 339 words, on the last lap's depth and stopped on a
     * pixel at 0x10f4c with 62 943 words left; the desktop stood. No ring holds more packets than 256 pages of
     * words; one that waits (a retrace) leaves the rest to the service, as before. */
    if (bar == 0 && ((a & ~3u) == 0x80028 || (a & ~3u) == 0x80058))
        pt_vsa100_pair_service(p, 256 * 1024);
    return rc;
}
static int pair_mmio(PtVsa100Pair *p, unsigned fn, unsigned bar, uint32_t a, unsigned n, int wr, uint32_t *value) {
    if (!p || fn > 1)
        return PT_VSA_UNMAPPED;
    if (!value || (n != 1 && n != 2 && n != 4) || (a & (n - 1)))
        return PT_VSA_REJECT;
    PtVsa100 *m = p->chip[0], *s = p->chip[1];
    if (fn) {
        if ((bar == 6 && !s->rom_size) ||
            (bar == 1 && (s->pci[0x40 / 4] & 0x6800) == 0x6800 && (s->pci[0x8c / 4] & 0x1c000000)))
            return PT_VSA_UNMAPPED;
        return pt_vsa100_mmio(s, bar, a, n, wr, value);
    }
    unsigned remote;
    if (!snooped(p, bar, a, &remote))
        return pt_vsa100_mmio(m, bar, a, n, wr, value);
    if (bar == 1)
        return wr ? pt_vsa100_lfb_pair_write(m, s, a, remote, n, *value)
                  : pt_vsa100_lfb_read(m, s, a, remote, n, value);
    if (wr) {
        /* Napalm snoops BAR1 writes. BAR0 has a separate enable (the slave's cfgInitEnable bit 30): the init registers
         * and everything past the I/O page - command FIFO, 2D, 3D and texture registers; the video registers stay each
         * chip's own. Mac OS 9's Glide 2.61 sets up the SLI slave's command FIFO only through it and then waits for
         * the slave's read pointer: with the init registers alone Unreal Tournament stopped Mac OS 9 at "Linking all
         * objects..." polling it (b6-134u; beta 6 the same, b6-134w). */
        int init = bar == 0 && (a >= 0x80000 || ((a & 255) >= 4 && (a & 255) < 0x5c));
        if (init && (s->pci[0x40 / 4] & (1u << 30))) {
            int rc = pt_vsa100_mmio(s, bar, remote, n, 1, value);
            if (rc != PT_VSA_OK)
                return rc;
        }
    }
    return pt_vsa100_mmio(m, bar, a, n, wr, value);
}
void pt_vsa100_pair_clock(PtVsa100Pair *p, uint64_t ns) {
    pt_vsa100_clock(p->chip[0], ns);
    pt_vsa100_clock(p->chip[1], ns);
}
unsigned pt_vsa100_pair_service(PtVsa100Pair *p, unsigned budget) {
    unsigned done = 0;
    while (done < budget) {
        unsigned fn = p->next;
        if (!pt_vsa100_service(p->chip[fn], 1)) {
            fn ^= 1;
            if (!pt_vsa100_service(p->chip[fn], 1))
                break;
        }
        p->next = fn ^ 1;
        ++done;
    }
    return done;
}
int pt_vsa100_pair_irq_line(const PtVsa100Pair *p) {
    return pt_vsa100_irq_line(p->chip[0]) || pt_vsa100_irq_line(p->chip[1]);
}
/* Beside a card that has the Mac's screen: this one's picture goes to the window while it is Glide's full screen -
 * the overlay on and the card's desktop off (vidProcCfg bits 8 and 7). The 3dfx driver's mode set, and its release of
 * the board when the game ends or steps aside (hrmReleaseExclusiveMode: DMSetDisplayMode of the saved mode), go
 * through "no desktop, no overlay" and end with the desktop on; a video in a window of the card's desktop has the
 * overlay with the desktop. show (PT_SHOW): "v5" always, "radeon" never, anything else ("auto") the rule. */
int pt_vsa100_pair_shows(const PtVsa100Pair *p, const char *show) {
    if (show && (show[0] == 'v' || show[0] == 'r'))
        return show[0] == 'v';
    return (p->chip[0]->io[92 / 4] & 0x180) == 0x100;
}
static int matches(unsigned y, unsigned mask_pair, unsigned invert) {
    return ((y & (mask_pair & 255)) == ((mask_pair >> 8) & 255)) ^ (int)(invert & 1);
}
int pt_vsa100_pair_rgba(const PtVsa100Pair *p, uint8_t *dst, size_t bytes, size_t pitch) {
    if (!p || !dst)
        return 0;
    const PtVsa100 *master = p->chip[0], *slave = p->chip[1];
    unsigned mc = master->pci[0x80 / 4], sc = slave->pci[0x80 / 4];
    if (!(mc & 1))
        return pt_vsa100_rgba(master, dst, bytes, pitch);
    PtVsaDisplay d;
    pt_vsa100_display(master, &d);
    if (!d.width || !d.height || !d.enabled || pitch < 4 * d.width || bytes < 4 * d.width ||
        (d.height > 1 && pitch > (bytes - 4 * d.width) / (d.height - 1)))
        return 0;
    unsigned divider = (mc >> 12) & 7;
    if ((mc & 2) || divider > 5)
        return 0;
    /* A line of each chip at a time (pt_vsa100_line): pixel by pixel the two chips' pictures were 100 ms and more of
     * the CPU a frame, and Glide's full screen on two chips changes with every swap. */
    static _Thread_local unsigned local[4096][3], other[4096][3];
    unsigned row[2] = {0, 0}, probe[3];
    for (unsigned y = 0; y < d.height; y++) {
        int fetch[2] = {matches(y, master->pci[0x84 / 4], mc >> 8),
                        matches(y, slave->pci[0x84 / 4], sc >> 8)};
        int wants_aa = matches(y, master->pci[0x88 / 4], mc >> 10);
        unsigned mux = (mc >> (wants_aa ? 4 : 6)) & 3;
        int wire = (sc & 3) == 3 && (matches(y, slave->pci[0x88 / 4], sc >> 10) || (sc & (1u << 15)));
        int crt = matches(y, master->pci[0x84 / 4] >> 16, mc >> 9);
        if (crt && (mux == 3 || (mux != 2 && !fetch[0]) || (mux && (!wire || !fetch[1]))))
            return 0;
        if (crt && ((mux != 2 && !pt_vsa100_line(master, row[0], y, d.width, local)) ||
                    (mux && !pt_vsa100_line(slave, row[1], y, d.width, other)) ||
                    !pt_vsa100_cursor(master, (unsigned)d.cursor_x, y, probe))) /* its pattern not in the memory */
            return 0;
        for (unsigned x = 0; x < d.width; x++) {
            unsigned rgb[3] = {0};
            if (crt) {
                for (unsigned c = 0; c < 3; c++) {
                    unsigned level = ((mux != 2 ? local[x][c] : 0) + (mux ? other[x][c] : 0)) >> divider;
                    rgb[c] = level > 255 ? 255 : level;
                }
                if (x - (unsigned)d.cursor_x < 64 && y - (unsigned)d.cursor_y < 64)
                    pt_vsa100_cursor(master, x, y, rgb);
            }
            uint8_t *q = dst + y * pitch + 4 * x;
            q[0] = rgb[0];
            q[1] = rgb[1];
            q[2] = rgb[2];
            q[3] = 255;
        }
        row[0] += fetch[0];
        row[1] += fetch[1];
    }
    return 1;
}
