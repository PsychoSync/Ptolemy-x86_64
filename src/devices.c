/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The machine's devices wired together: which interrupt line each one raises, its DBDMA channels, and when each
 * device next needs the CPU owner (pt_devices_deadline). */
#include "devices.h"
#include "atapi.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Board wiring is a physical map, not a second scheduler in each device.
 * CPU ownership covers MMIO, DMA publication, interrupts and guest time. */
static void nd_devices_pulse(PtDevices *d, unsigned source) {
    pt_pic_line(d->pic, source, 1, 1);
    pt_pic_line(d->pic, source, 1, 0);
}
/* A DBDMA channel finished or stopped: raises its device's interrupt line (ATA or audio). */
static void nd_devices_dma_irq(void *opaque) {
    PtDeviceLine *line = opaque;
    PtDevices *d = line->owner;
    unsigned source;
    switch (line->index) {
    case 0x10:
        source = 9;
        break;
    case 0x12:
        source = 10;
        break;
    case 0x16:
        source = 2;
        pt_ata_dma_interrupt(&d->ata[0]);
        break;
    case 0x1a:
        source = 3;
        pt_ata_dma_interrupt(&d->ata[1]);
        break;
    default:
        return;
    }
    nd_devices_pulse(d, source);
}
static void nd_devices_ata_irq(void *opaque, int level) {
    PtDeviceLine *line = opaque;
    pt_pic_line(line->owner->pic, 13 + line->index, 1, level);
}
static void nd_devices_usb_irq(void *opaque, int level) {
    PtDevices *d = opaque;
    pt_pic_line(d->pic, 28, 1, level);
}
static void nd_devices_via_irq(void *opaque, int level) {
    PtDevices *d = opaque;
    pt_pic_line(d->pic, 25, 1, level);
}
static void nd_devices_gpio_irq(void *opaque, unsigned pin, int level) {
    PtDevices *d = opaque;
    pt_pic_line(d->pic, pin == 1 ? 47 : 55, 1, level);
}
int pt_devices_init(PtDevices *d, PtRam ram, PtBus *bus, PtPic *pic, PtEvent *event, _Atomic uint32_t *kick,
                    const char *raw, int audio, uint64_t now, uint32_t seconds) {
    memset(d, 0, sizeof *d);
    d->classic_phys = UINT32_MAX;
    d->pic = pic;
    d->origin = now;
    d->usb_at = now + 1000000;
    d->service_at = UINT64_MAX;
    pt_input_init(&d->input, event, kick);
    for (unsigned k = 0; k < 32; k++) {
        d->dma_lines[k] = (PtDeviceLine){d, k};
        pt_dma_init(&d->dma[k], ram, bus, nd_devices_dma_irq, &d->dma_lines[k]);
    }
    for (unsigned k = 0; k < 3; k++)
        pt_hid_init(&d->hid[k], k);
    pt_gpio_init(&d->gpio, nd_devices_gpio_irq, d);
    pt_pmu_init(&d->pmu, &d->gpio, now, seconds, nd_devices_via_irq, d);
    /* Model: the machine's RAM as PC133 modules in up to four slots, their SPD EEPROMs at 50h.. on port 0 of UniNorth's
     * I2C cell, where a Power Mac G4's are. KeyLargo's cell has no slave yet. */
    unsigned modules[4];
    pt_i2c_init(&d->i2c[0], 0);
    pt_i2c_init(&d->i2c[1], 3);
    (void)pt_spd_modules((unsigned)(ram.size >> 20), modules);
    for (unsigned k = 0; k < 4 && modules[k]; k++) {
        (void)pt_spd_sdram(&d->spd[k], modules[k]);
        d->spd_device[k] = pt_spd_device(&d->spd[k], k);
        (void)pt_i2c_attach(&d->i2c[1], 0, &d->spd_device[k]);
    }
    pt_ohci_init(&d->usb, ram, &d->hid[0], &d->hid[1], &d->hid[2], nd_devices_usb_irq, d);
    pt_usb_msc_init(&d->storage);
    pt_usb_uvc_init(&d->camera);
    d->camera_on = getenv("PT_CAMERA") && atoi(getenv("PT_CAMERA"));
    if (d->camera_on) {
        PtUsbDevice camera = pt_usb_uvc_device(&d->camera);
        pt_ohci_camera(&d->usb, &camera);
    }
    unsigned latency = 25;
    const char *text = getenv("PT_PCM_LATENCY_MS");
    if (text) {
        char *end;
        unsigned long n = strtoul(text, &end, 10);
        if (*text && !*end && n <= 1000)
            latency = (unsigned)n;
    }
    pt_pcm_init(&d->pcm, latency * PT_PCM_RATE / 1000);
    pt_screamer_init(&d->sound, &d->dma[16], &d->pcm);
    {
        const char *dump = getenv("PT_AUDIO_DUMP");
        if (dump && *dump)
            d->sound.dump = fopen(dump, "wb");
    } /* tools/audio-dump-check.py */
    for (unsigned k = 0; k < 2; k++) {
        d->ata_lines[k] = (PtDeviceLine){d, k};
        pt_ata_init(&d->ata[k], NULL, &d->dma[k ? 26 : 22], nd_devices_ata_irq, &d->ata_lines[k]);
    }
    pt_scsi_init(&d->optical, 1);
    pt_atapi_bind(&d->ata[1], &d->optical);
    if (raw) {
        PtBlock *block = pt_block_open(raw, 0, event);
        if (!block) {
            int e = errno;
            pt_devices_close(d);
            return e;
        }
        int e = pt_devices_disk(d, block, kick);
        if (e) {
            pt_block_close(block);
            pt_devices_close(d);
            return e;
        }
    }
    if (audio) {
        int32_t status = 0;
        d->audio = pt_audio_open(&d->pcm, &status);
        if (!d->audio) {
            pt_devices_close(d);
            return status ? EIO : ENODEV;
        }
    }
    return 0;
}
int pt_devices_disk(PtDevices *d, PtBlock *block, _Atomic uint32_t *kick) {
    if (!block || d->block || block == d->optical.block || block == d->storage.scsi.block)
        return EINVAL;
    pt_block_set_kick(block, kick);
    d->block = block;
    pt_ata_init(&d->ata[0], block, &d->dma[22], nd_devices_ata_irq, &d->ata_lines[0]);
    return 0;
}
/* Shuts the peripherals down: the ATA access logs printed (when on), audio (its host stream), then the disks (ATA,
 * SCSI, USB storage) and the HID devices. */
int pt_devices_close(PtDevices *d) {
    pt_ata_log(&d->ata[0], 0);
    pt_ata_log(&d->ata[1], 1);
    /* A failed audio stop must not strand writes in the disk worker. */
    int error = d->audio && pt_audio_close(d->audio) ? EIO : 0;
    if (!error)
        d->audio = NULL;
    PtBlock *blocks[] = {d->block, d->optical.block, d->storage.scsi.block};
    for (unsigned k = 0; k < 3; k++)
        if (blocks[k]) {
            int e = pt_block_close(blocks[k]);
            if (!error)
                error = e;
        }
    d->block = d->optical.block = d->storage.scsi.block = NULL;
    pt_usb_uvc_close(&d->camera);
    for (unsigned k = 0; k < 3; k++)
        pt_hid_destroy(&d->hid[k]);
    return error;
}
/* Inserts, replaces or removes the SCSI disk; the old block device is returned for the caller to close. */
int pt_devices_storage(PtDevices *d, PtBlock *block, int read_only, PtBlock **old) {
    if (old)
        *old = NULL;
    if (block && block == d->storage.scsi.block)
        return EALREADY;
    if (block && (block == d->block || block == d->optical.block))
        return EINVAL;
    if (!pt_usb_msc_quiescent(&d->storage))
        return EBUSY;
    int e = pt_scsi_media(&d->storage.scsi, block, read_only, old);
    if (e)
        return e;
    PtUsbDevice device = pt_usb_msc_device(&d->storage);
    pt_ohci_storage(&d->usb, block ? &device : NULL);
    d->service_requested = 1;
    return 0;
}
/* Inserts, replaces or ejects the optical medium; the old block device is returned for the caller to close. */
int pt_devices_optical(PtDevices *d, PtBlock *block, PtBlock **old) {
    if (old)
        *old = NULL;
    if (block && block == d->optical.block)
        return EALREADY;
    if (block && (block == d->block || block == d->storage.scsi.block))
        return EINVAL;
    /* While Tiger holds the tray locked (PREVENT, a mounted disc) the drive refuses a swap, as a locked tray does: a disc
     * swapped under a mounted volume left Tiger reading the new image through the old file system. */
    if (d->optical.locked && d->optical.present && d->optical.block)
        return EPERM;
    if (d->ata[1].busy)
        return EBUSY;
    int e = pt_scsi_media(&d->optical, block, 1, old);
    if (!e)
        d->service_requested = 1;
    return e;
}
/* Routes accesses inside the mac-io block to its devices: GPIO, DBDMA channels, the audio codec, the PMU's VIA and
 * the ATA controllers; the I2C cell. */
int pt_devices_macio(PtDevices *d, uint32_t at, uint8_t *p, unsigned n, int write, uint64_t now) {
    if (!p || !n || n > 8)
        return EINVAL;
    if (at >= 0x50 && at < 0x7c && n == 1) {
        if (write)
            pt_gpio_write(&d->gpio, at - 0x50, p[0]);
        else
            p[0] = pt_gpio_read(&d->gpio, at - 0x50);
        return 0;
    }
    if (at >= 0x18000 && at < 0x18080)
        return pt_i2c_access(&d->i2c[0], at - 0x18000, p, n, write);
    if (at >= 0x16000 && at < 0x18000 && n == 1) {
        if (write) {
            pt_pmu_write(&d->pmu, at - 0x16000, p[0], now);
            d->service_requested = 1;
        } else
            p[0] = pt_pmu_read(&d->pmu, at - 0x16000, now);
        return 0;
    }
    /* The KeyLargo counter, 64 bits at 18.432 MHz from machine start, low word at 0x15038, high word at 0x1503c. Without it
     * AppleKeyLargo's timebase calibration read 0 and the kernel panicked "invalid constant 0 / 1". */
    if ((at == 0x15038 || at == 0x1503c) && n == 4 && !write) {
        uint64_t ticks = (uint64_t)((unsigned __int128)(now - d->origin) * 18432000u / 1000000000u);
        pt_write_le(p, 4, at == 0x15038 ? (uint32_t)ticks : (uint32_t)(ticks >> 32));
        return 0;
    }
    if (at >= 0x8000 && at < 0x9000 && n == 4 && !(at & 3)) {
        unsigned index = (at - 0x8000) / 128, reg = (at - 0x8000) % 128;
        if (index == 16)
            pt_screamer_service(&d->sound, now);
        if (index == 18) /* the driver polls this channel's status with nothing else running */
            (void)pt_screamer_input(&d->sound, &d->dma[18], now);
        if (write) {
            pt_dma_write(&d->dma[index], reg, (uint32_t)pt_read_le(p, 4));
            if (index == 16)
                pt_screamer_service(&d->sound, now);
            d->service_requested = 1;
        } else
            pt_write_le(p, 4, pt_dma_read(&d->dma[index], reg));
        return 0;
    }
    if (at >= 0x14000 && at <= 0x14050 && n == 4 && !(at & 15)) {
        if (write) {
            pt_screamer_write(&d->sound, at - 0x14000, (uint32_t)pt_read_le(p, 4), now);
            d->service_requested = 1;
        } else
            pt_write_le(p, 4, pt_screamer_read(&d->sound, at - 0x14000, now));
        return 0;
    }
    if (at >= 0x20000 && at < 0x22000) {
        PtAta *ata = &d->ata[(at - 0x20000) / 4096];
        uint32_t reg = at & 4095;
        int e = pt_ata_mmio(ata, reg, p, n, write);
        if (reg != 0 || write || ata->position == 0 || ata->position >= ata->buffer_size)
            d->service_requested = 1;
        return e;
    }
    return ENOENT;
}
/* The cursor globals of a running classic Mac OS (logical 0x800..0x8ff), or NULL. Its low memory stays where it was
 * first found: asked again while the CPU is in the nanokernel (translation off, another address space), the CPU's
 * translation of logical 0 is not low memory (u291: every step after the first lost the globals). */
static uint8_t *nd_classic_low800(PtDevices *d) {
    int32_t dx, dy;
    uint8_t *low = d->classic_phys > UINT32_MAX - 0x900
                           ? NULL
                           : pt_ram_use(d->dma[0].ram, d->classic_phys + 0x800, 0x100, 1, NULL);
    if (low && pt_classic_step(low, 0, 0, 16, &dx, &dy) >= 0)
        return low;
    uint32_t at = d->classic_low ? d->classic_low(d->classic_opaque) : UINT32_MAX;
    low = at > UINT32_MAX - 0x900 ? NULL : pt_ram_use(d->dma[0].ram, at + 0x800, 0x100, 1, NULL);
    if (!low || pt_classic_step(low, 0, 0, 16, &dx, &dy) < 0)
        return NULL;
    d->classic_phys = at;
    return low;
}
static int nd_classic_log(void) {
    static int log = -1;
    if (log < 0) log = pt_env_flag("PT_CLASSIC_LOG");
    return log;
}
/* View > Voodoo5 Screen (firmware.c): the screen the window shows, width << 16 | height, 0 the main one. */
static _Atomic uint32_t classic_screen;
void pt_devices_classic_screen(unsigned width, unsigned height) {
    atomic_store_explicit(&classic_screen, width && height ? (width & 0xffff) << 16 | (height & 0xffff) : 0,
                          memory_order_relaxed);
}
/* Forgets the classic pointer's steps toward a target and releases the guest mouse's buttons if any went out. */
static void nd_classic_reset(PtDevices *d) {
    if (d->classic_on || d->classic_sent || d->classic_queued)
        pt_hid_release(&d->hid[1]);
    d->classic_on = d->classic_queued = d->classic_sent = d->classic_buttons = 0;
    d->classic_next = d->classic_since = d->classic_moved = 0;
    d->classic_best = UINT32_MAX;
}
/* Mac OS 9 counts HideCursor in CrsrState (0x8d0) and clears CrsrCouple (0x8cf) while the cursor does not follow the
 * mouse: a game that reads the mouse itself. Steering the cursor then sends the game endless motion and holds its
 * clicks until the cursor arrives, which it never does (Quake 3, 13.12). After 150 ms of it - QuickDraw hides the cursor
 * for a moment while it draws under it - the classic pointer lets go, and the window is told so that it captures the
 * pointer and the game gets the mouse's own motion. */
static int nd_classic_hidden(PtDevices *d, uint64_t now) {
    uint8_t *low = d->classic_phys > UINT32_MAX - 0x900
                           ? NULL
                           : pt_ram_use(d->dma[0].ram, d->classic_phys + 0x800, 0x100, 1, NULL);
    if (!low)
        return 0;
    int hidden = pt_read_be(low + 0xd0, 2) != 0 || low[0xcf] != 0xff;
    if (!hidden)
        d->classic_hidden_since = 0;
    else if (!d->classic_hidden_since)
        d->classic_hidden_since = now;
    hidden = hidden && now - d->classic_hidden_since >= 150000000;
    if (hidden != d->classic_hidden && nd_classic_log())
        fprintf(stderr, "classic pointer: %.3f s cursor %s (CrsrState %d, CrsrCouple %02x)\n", now / 1e9,
                hidden ? "hidden" : "shown", (int16_t)pt_read_be(low + 0xd0, 2), low[0xcf]);
    if (d->classic_cursor && (hidden != d->classic_hidden || now - d->classic_cursor_at >= 20000000)) {
        d->classic_cursor_at = now;
        d->classic_cursor(hidden);
    }
    return hidden;
}
/* An absolute event for classic Mac OS becomes the pointer's target; so does a relative one (capture) while the cursor
 * shows: the cursor moves as many pixels as the Mac pointer, not through Mac OS 9's acceleration, which takes 1-8 counts
 * an event at 0.14-0.54 pixels a count (u556: a trackpad's slow motion left the cursor in place). 0: not such a guest, or
 * a hidden cursor (a game reads the mouse itself) - the tablet or the mouse takes the event. */
static int nd_classic_take(PtDevices *d, const PtInputEvent *e, uint64_t now) {
    uint8_t *low = nd_classic_low800(d);
    uint32_t x = (uint32_t)e->x, y = (uint32_t)e->y;
    uint64_t pin = low ? pt_read_be(low + 0x34, 8) : 0;
    if (d->classic_pin != pin)
        nd_classic_reset(d);
    int tracked = low != NULL && !d->classic_hidden;
    if (tracked && e->type == PT_INPUT_ABSOLUTE && e->classic_axis_x && e->classic_axis_y) {
        x = e->classic_axis_x - 1;
        y = e->classic_axis_y - 1;
    }
    if (tracked && e->type == PT_INPUT_RELATIVE) {
        x = d->classic_x;
        y = d->classic_y;
        uint32_t screen = atomic_load_explicit(&classic_screen, memory_order_relaxed);
        tracked = pt_classic_move_on(low, screen >> 16, screen & 0xffff, d->classic_on, e->x, e->y, &x, &y) == 0;
    }
    unsigned route = (e->type == PT_INPUT_ABSOLUTE ? 1u : 2u) + (tracked ? 0u : 2u);
    if (nd_classic_log() && (d->classic_route != route || d->classic_pin != pin))
        fprintf(stderr, "classic pointer: %s -> %s pin L,T,R,B %d,%d,%d,%d Mouse %d,%d\n",
                e->type == PT_INPUT_ABSOLUTE ? "abs" : "rel", tracked ? "classic" : route == 3 ? "tablet" : "mouse",
                (int16_t)(pin >> 32), (int16_t)(pin >> 48), (int16_t)pin, (int16_t)(pin >> 16),
                low ? (int16_t)pt_read_be(low + 0x32, 2) : -1, low ? (int16_t)pt_read_be(low + 0x30, 2) : -1);
    if (!tracked && d->classic_route && d->classic_route <= 2)
        nd_classic_reset(d);
    d->classic_route = route;
    d->classic_pin = pin;
    if (!tracked) {
        if (route == 4)
            d->classic_sent = d->classic_buttons = e->buttons;
        return 0;
    }
    if (!d->classic_on) {
        d->classic_on = 1;
        d->classic_gain = 16;
        d->classic_ex = d->classic_ey = 0;
        d->classic_mouse = d->classic_best = UINT32_MAX;
    }
    if (e->buttons != d->classic_buttons) {
        unsigned n = d->classic_queued;
        if (n == sizeof d->classic_queue / sizeof *d->classic_queue) {
            nd_classic_reset(d);
            d->classic_buttons = e->buttons;
            return 1;
        }
        if (!n) {
            d->classic_since = now;
            d->classic_best = UINT32_MAX;
        }
        d->classic_queue[n].x = x;
        d->classic_queue[n].y = y;
        d->classic_queue[n].buttons = e->buttons;
        d->classic_queued++;
    }
    if (!d->classic_queued && (d->classic_x != x || d->classic_y != y))
        d->classic_best = UINT32_MAX;
    d->classic_x = x;
    d->classic_y = y;
    d->classic_buttons = e->buttons;
    return 1;
}
/* At eight pixels the near controller sends at most four counts. Grow continuously from there when replacing an
 * unread report: a small host movement across that boundary must not immediately double its HID velocity. */
static int nd_classic_retarget_delta(int step, int error) {
    int extent = abs(error);
    if (extent <= 8) return step;
    int limit = extent - 4;
    return step > limit ? limit : step < -limit ? -limit : step;
}
/* Ptolemy Tools Classic places the cursor itself (PTA_CLASSIC_POINTER, about 60 times a second): where the classic
 * pointer is going - a queued button edge's own position first - in Mac OS 9's global pixels, for its cursor device's
 * CursorDeviceMoveTo, as a tablet's driver moves the cursor: at once, without the steps through Mac OS 9's acceleration
 * that take the last few pixels a frame each (b6-125k: 181 ms to stop on a target). While these calls come, the classic
 * pointer only sends the buttons, each once the cursor shows at its edge's position. 0: nowhere to go - no target, a
 * hidden cursor (a game reads the mouse), or a button not yet read by the guest, which must find the cursor where the
 * edge was before it moves on. */
int pt_devices_classic_target(PtDevices *d, uint64_t now, int32_t *h, int32_t *v) {
    int32_t ex, ey;
    d->classic_placed_at = now;
    if (!d->classic_on || d->classic_hidden || d->hid[1].count)
        return 0;
    uint8_t *low = nd_classic_low800(d);
    if (!low)
        return 0;
    uint32_t x = d->classic_queued ? d->classic_queue[0].x : d->classic_x;
    uint32_t y = d->classic_queued ? d->classic_queue[0].y : d->classic_y;
    if (pt_classic_error_on(low, d->classic_screen >> 16, d->classic_screen & 0xffff, x, y, &ex, &ey) < 0)
        return 0;
    *h = (int16_t)pt_read_be(low + 0x32, 2) + ex;
    *v = (int16_t)pt_read_be(low + 0x30, 2) + ey;
    if (nd_classic_log() && (ex || ey))
        fprintf(stderr, "classic pointer: %.3f s target %u,%u mouse %d,%d placed %d,%d\n", now / 1e9, x, y,
                (int16_t)pt_read_be(low + 0x32, 2), (int16_t)pt_read_be(low + 0x30, 2), *h, *v);
    return 1;
}
/* One step toward the classic pointer's target through the relative mouse, once the guest shows the last one (or 28 ms
 * passed); far steps are scaled by the gain the guest showed on the last one (its acceleration). The buttons go once the
 * cursor is at each button edge's own position. Cancel a stalled edge instead of clicking elsewhere. */
static void nd_classic_pointer(PtDevices *d, uint64_t now) {
    uint32_t screen = atomic_load_explicit(&classic_screen, memory_order_relaxed);
    if (screen != d->classic_screen && !(screen && d->classic_screen)) { /* the window shows the other screen: the cursor
                                                                         * goes there at once, buttons held (a drag) */
        if (!d->classic_on && nd_classic_low800(d)) {
            d->classic_on = 1;
            d->classic_gain = 16;
            d->classic_ex = d->classic_ey = 0;
            d->classic_mouse = d->classic_best = UINT32_MAX;
        }
        d->classic_best = UINT32_MAX;
    }
    d->classic_screen = screen;
    if (!d->classic_on) return;
    if (d->classic_hidden) {
        nd_classic_reset(d);
        return;
    }
    uint8_t *low = nd_classic_low800(d);
    if (!low || pt_read_be(low + 0x34, 8) != d->classic_pin ||
        (d->classic_route == 2 && pt_read_be(low + 0xd0, 2))) {
        nd_classic_reset(d);
        return;
    }
    uint32_t x = d->classic_queued ? d->classic_queue[0].x : d->classic_x;
    uint32_t y = d->classic_queued ? d->classic_queue[0].y : d->classic_y;
    int32_t dx, dy, ex, ey;
    int r = pt_classic_error_on(low, screen >> 16, screen & 0xffff, x, y, &ex, &ey);
    if (r < 0) {
        nd_classic_reset(d);
        return;
    }
    unsigned distance = abs(ex) > abs(ey) ? (unsigned)abs(ex) : (unsigned)abs(ey);
    if (distance < d->classic_best) {
        d->classic_best = distance;
        d->classic_since = now;
    }
    if (r && now - d->classic_since >= 1000000000) {
        if (nd_classic_log()) fprintf(stderr, "classic pointer: stalled, cancelled %u button edges, error %d,%d\n",
                                      d->classic_queued, ex, ey);
        nd_classic_reset(d);
        return;
    }
    int placed = now - d->classic_placed_at < 100000000; /* Ptolemy Tools Classic places the cursor */
    if (d->hid[1].count && !placed) {
        /* The host can cross several pixels before the guest polls USB. Replace only our unread motion.
         * A queued button edge must keep the movement which puts it at its own coordinates. */
        if (!d->classic_queued && (x != d->classic_report_x || y != d->classic_report_y)) {
            pt_classic_step_by(ex, ey, d->classic_gain, &dx, &dy);
            dx = nd_classic_retarget_delta(dx, ex);
            dy = nd_classic_retarget_delta(dy, ey);
            if (pt_hid_retarget(&d->hid[1], d->classic_sent, d->classic_ex, d->classic_ey, dx, dy)) {
                d->classic_report_x = x;
                d->classic_report_y = y;
                d->classic_ex = dx;
                d->classic_ey = dy;
                d->classic_mouse = (uint32_t)pt_read_be(low + 0x30, 4);
            }
        }
        return;
    }
    if (now < d->classic_next) return;
    if (d->classic_queued && !r) {
        d->classic_sent = d->classic_queue[0].buttons;
        d->classic_queued--;
        memmove(d->classic_queue, d->classic_queue + 1, d->classic_queued * sizeof *d->classic_queue);
        pt_hid_pointer(&d->hid[1], d->classic_sent, 0, 0, 0);
        if (nd_classic_log())
            fprintf(stderr, "classic pointer: %.3f s buttons %u (there) Mouse %d,%d\n", now / 1e9, d->classic_sent,
                    (int16_t)pt_read_be(low + 0x32, 2), (int16_t)pt_read_be(low + 0x30, 2));
        d->classic_best = UINT32_MAX;
        return;
    }
    if (!r) {
        d->classic_on = d->classic_queued != 0;
        return;
    }
    if (placed)
        return; /* Ptolemy Tools Classic moves the cursor there itself */
    uint32_t mouse = (uint32_t)pt_read_be(low + 0x30, 4);
    if (mouse == d->classic_mouse && now < d->classic_next + 27000000)
        return; /* the guest has not shown the last step yet: its poll and its next frame can take 27 ms */
    int h = abs(d->classic_ex) >= abs(d->classic_ey), asked = h ? d->classic_ex : d->classic_ey;
    if (d->classic_mouse != UINT32_MAX && (asked > 1 || asked < -1)) { /* what the last step did: Mouse is v, h */
        int moved = h ? (int16_t)mouse - (int16_t)d->classic_mouse : (int16_t)(mouse >> 16) - (int16_t)(d->classic_mouse >> 16);
        int g = moved * 16 / asked;
        d->classic_gain = g < 16 ? 16 : g > 256 ? 256 : g;
    }
    pt_classic_step_by(ex, ey, d->classic_gain, &dx, &dy);
    /* Some Classic mouse drivers round isolated single counts to zero. Nudge the same axis only after no motion: one
     * count more for every two frames without it (b6-125c: waiting 100 ms per count left a quarter of the last few pixels
     * taking 150 ms or more, the cursor creeping onto its target). Counted from the cursor's last move, not from the
     * nearest approach: so counted, every nudge grew past the target and back (b6-125h: 4, 5, 6, 7, 9 counts, the
     * cursor swinging round it for 300 ms). */
    if (mouse != d->classic_mouse)
        d->classic_moved = now;
    if (distance <= 4 && mouse == d->classic_mouse && now - d->classic_moved >= 34000000) {
        int extra = (int)((now - d->classic_moved) / 34000000);
        if (extra > 7) extra = 7;
        if (ex && abs(ex) <= 4) dx = ex + (ex > 0 ? extra : -extra);
        if (ey && abs(ey) <= 4) dy = ey + (ey > 0 ? extra : -extra);
    }
    pt_hid_pointer(&d->hid[1], d->classic_sent, dx, dy, 0);
    if (nd_classic_log())
        fprintf(stderr, "classic pointer: %.3f s target %u,%u mouse %d,%d step %d,%d gain16 %d\n", now / 1e9, x,
                y, (int16_t)mouse, (int16_t)(mouse >> 16), dx, dy, d->classic_gain);
    d->classic_report_x = x;
    d->classic_report_y = y;
    d->classic_ex = dx;
    d->classic_ey = dy;
    d->classic_mouse = mouse;
    /* The next step may go as soon as the guest shows this one. Waiting 8 ms more made a step miss the guest's next
     * poll before its next frame about one time in ten (b6-125c: the cursor stood still for a frame, 37 ms between moves
     * at the 90th percentile on the Radeon desktop); while a step waits unread, the code above retargets it. */
    d->classic_next = now + 1000000;
}
/* Periodic device work: queued host input to the HID devices, then the PMU, ATA, USB (mass storage, the camera, OHCI
 * frames), DMA and audio. */
void pt_devices_service(PtDevices *d, uint64_t now) {
    PtInputEvent event;
    d->classic_hidden = nd_classic_hidden(d, now);
    for (unsigned budget = 0; budget < 128 && pt_input_take(&d->input, &event); budget++) {
        if (event.type == PT_INPUT_KEY)
            pt_hid_key(&d->hid[0], event.usage, event.pressed);
        else if (event.type == PT_INPUT_RELATIVE || event.type == PT_INPUT_ABSOLUTE) {
            if (!nd_classic_take(d, &event, now))
                pt_hid_pointer(&d->hid[event.type == PT_INPUT_RELATIVE ? 1 : 2], event.buttons, event.x, event.y, 0);
            pt_hid_scroll(&d->hid[1], event.wheel, event.pan); /* the Mighty Mouse scrolls, also for the tablet */
        }
        else if (event.type == PT_INPUT_RELEASE) {
            nd_classic_reset(d);
            for (unsigned k = 0; k < 3; k++)
                pt_hid_release(&d->hid[k]);
        }
    }
    nd_classic_pointer(d, now);
    pt_pmu_service(&d->pmu, now);
    int retry = pt_ata_service(&d->ata[0]) | pt_ata_service(&d->ata[1]) | pt_usb_msc_service(&d->storage);
    /* Control descriptors (NOP, STORE/LOAD QUAD, STOP, waits) run on every active channel, not only inside an ATA transfer
     * (otherwise "AppleMacIO self test fails"); stream descriptors stay parked until their controller takes them. Audio TX
     * (channel 16) has its own owner; audio RX (18) is fed below. */
    for (unsigned k = 0; k < 32; k++)
        if (k != 16 && (d->dma[k].regs[1] & PT_DMA_ACTIVE)) {
            PtDmaSlice slice;
            int ready = pt_dma_next(&d->dma[k], &slice);
            if ((d->dma[k].regs[1] & PT_DMA_ACTIVE) && ready != 1)
                retry = 1;
        }
    int clock = pt_ohci_needs_clock(&d->usb);
    if (!clock || !d->native_usb_clock)
        d->usb_at = now + 1000000;
    d->native_usb_clock = clock;
    if (clock && now >= d->usb_at) {
        uint64_t count = (now - d->usb_at) / 1000000 + 1;
        d->usb_at += count * 1000000;
        if (count > 64)
            count = 64;
        while (count--) {
            pt_ohci_frame(&d->usb);
            if (d->camera_on)
                pt_usb_uvc_tick(&d->camera);
        }
    }
    pt_screamer_service(&d->sound, now);
    uint64_t input_at = pt_screamer_input(&d->sound, &d->dma[18], now);
    if (!d->audio)
        pt_pcm_drain(&d->pcm);
    if (d->dma[16].regs[1] & PT_DMA_ACTIVE) {
        if (d->audio_last_ns) {
            uint64_t gap = now - d->audio_last_ns;
            if (gap > d->audio_max_gap_ns)
                d->audio_max_gap_ns = gap;
            if (gap > 5000000)
                d->audio_gaps_5ms++;
        }
        d->audio_last_ns = now;
    } else
        d->audio_last_ns = 0;
    d->service_at = retry ? now + 100000 : input_at;
    if (d->classic_on && d->service_at > now + 4000000)
        d->service_at = now + 4000000; /* the next step of the classic pointer */
    d->service_requested = 0;
}
uint64_t pt_devices_deadline(PtDevices *d) {
    uint64_t at = pt_pmu_deadline(&d->pmu);
    if (d->service_at < at)
        at = d->service_at;
    if ((pt_ohci_needs_clock(&d->usb) || (d->dma[16].regs[1] & PT_DMA_ACTIVE)) && d->usb_at < at) {
        /* A bus with nothing to do, no sound and no report waiting in a HID device: its frames run seven late, eight in
         * one service (the catch-up above) - an interrupt endpoint is polled every 8 ms, and input wakes the CPU by
         * itself (pt_input_send). Otherwise an idle CPU wakes every millisecond for frames that do nothing. A camera
         * that is attached but not streaming is as quiet as the rest: its clock ticks once a frame in the catch-up. */
        static int on = -1; /* PT_DEVICE_LATE=0: every frame in its millisecond, as before */
        if (on < 0)
            on = !(getenv("PT_DEVICE_LATE") && !atoi(getenv("PT_DEVICE_LATE")));
        int late = on && pt_ohci_quiet(&d->usb) && !(d->dma[16].regs[1] & PT_DMA_ACTIVE) && !d->camera.open &&
                   !(d->hid[0].count | d->hid[1].count | d->hid[2].count);
        if (d->usb_at + late * 7000000ull < at)
            at = d->usb_at + late * 7000000ull;
    }
    return at;
}
void pt_devices_audio_stats(PtDevices *d) {
    fprintf(stderr,
            "audio: frames=%llu underruns=%llu missing=%llu dropped=%llu skipped=%llu gaps5ms=%llu max_gap_ns=%llu trim_ppm=%d peak=%d/%d mute=%d\n",
            (unsigned long long)atomic_load(&d->pcm.frames), (unsigned long long)atomic_load(&d->pcm.underruns),
            (unsigned long long)atomic_load(&d->pcm.missing_frames), (unsigned long long)atomic_load(&d->pcm.dropped),
            (unsigned long long)d->sound.skipped, (unsigned long long)d->audio_gaps_5ms,
            (unsigned long long)d->audio_max_gap_ns, d->sound.trim_ppm, d->sound.peak[0], d->sound.peak[1],
            d->sound.codec[1] >> 7 & 1);
    d->sound.peak[0] = d->sound.peak[1] = 0;
    /* Development (A1, Mac OS 9 without sound): where the output channel and the play head stand. */
    const PtDma *o = &d->dma[16];
    const PtScreamer *s = &d->sound;
    fprintf(stderr,
            "audio out: dma control %08x status %08x cmdptr %08x, descriptor %08x command %04x count %u done %u address "
            "%08x branch %08x loaded %d; screamer regs %08x %08x %08x %08x %08x %08x codec %03x %03x %03x %03x %03x %03x "
            "%03x %03x; rate %u, play head %s, consumed %llu starved %llu\n",
            o->regs[0], o->regs[1], o->regs[3], o->descriptor, o->command, o->count, o->done, o->address, o->dependency,
            o->loaded, s->regs[0], s->regs[1], s->regs[2], s->regs[3], s->regs[4], s->regs[5], s->codec[0], s->codec[1],
            s->codec[2], s->codec[3], s->codec[4], s->codec[5], s->codec[6], s->codec[7], s->rate, s->ph_ns ? "running" : "stopped",
            (unsigned long long)s->consumed, (unsigned long long)s->starved);
}
