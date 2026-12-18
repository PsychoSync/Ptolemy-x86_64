/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_DEVICES_H
#define PT_DEVICES_H
#include "ata.h"
#include "input.h"
#include "ohci.h"
#include "usb_msc.h"
#include "usb_uvc.h"
#include "audio.h"
#include "pmu.h"
#include "i2c.h"
typedef struct PtDevices PtDevices;
typedef struct {
    PtDevices *owner;
    unsigned index;
} PtDeviceLine;
struct PtDevices {
    int native_usb_clock;
    PtInputQueue input;
    PtPic *pic;
    PtGpio gpio;
    PtPmu pmu;
    PtI2cCell i2c[2]; /* KeyLargo's (mac-io + 18000h), UniNorth's (f8001000h) */
    PtSpd spd[4];     /* the memory modules, on port 0 of UniNorth's cell */
    PtI2cDevice spd_device[4];
    uint64_t origin;
    PtDma dma[32];
    PtDeviceLine dma_lines[32], ata_lines[2];
    PtAta ata[2];
    PtBlock *block;
    PtScsi optical;
    PtUsbMsc storage;
    PtUsbUvc camera; /* PT_CAMERA=1: on the fifth port of the root hub; otherwise not attached */
    int camera_on;
    PtHid hid[3];
    PtOhci usb;
    PtPcm pcm;
    PtScreamer sound;
    PtAudioHost *audio;
    int service_requested;
    uint64_t usb_at, service_at;
    /* The physical address of a running classic Mac OS guest's low memory (its logical 0), UINT32_MAX for any other
     * guest: the board answers from the CPU's translation. Unset: no such guest. */
    uint32_t (*classic_low)(void *);
    void *classic_opaque;
    /* Told every 20 ms whether a classic Mac OS guest keeps its cursor hidden (a game reads the mouse itself), so the
     * window can capture the pointer as it does on the Mac OS X agent's report. Unset: nobody listens. */
    void (*classic_cursor)(int hidden);
    /* The absolute pointer of classic Mac OS (pt_classic_step): the asked position and buttons, the buttons the mouse
     * reported, the cursor seen at the last step and that step, the guest's gain (x16), when the buttons last changed, the
     * next step's time. */
    uint32_t classic_x, classic_y, classic_mouse, classic_phys; /* classic_phys: where low memory was found */
    uint8_t classic_buttons, classic_sent;
    struct { uint16_t x, y; uint8_t buttons; } classic_queue[16];
    unsigned classic_best, classic_route;
    uint32_t classic_report_x, classic_report_y;
    uint64_t classic_pin;
    unsigned classic_queued;
    int classic_on, classic_gain, classic_ex, classic_ey;
    uint32_t classic_screen; /* pt_devices_classic_screen: the screen the cursor was sent to last */
    uint64_t classic_since, classic_next, classic_moved; /* moved: the guest's cursor last moved */
    uint64_t classic_hidden_since, classic_cursor_at; /* nd_classic_hidden */
    uint64_t classic_placed_at; /* pt_devices_classic_target: when Ptolemy Tools Classic last asked where to place it */
    int classic_hidden;
    uint64_t audio_last_ns, audio_max_gap_ns, audio_gaps_5ms; /* service gaps while PCM plays */
};
/* Disk is deliberately read-only in this harness. Write-capable ATA is tested
 * on private fixtures; production snapshot selection is a separate caller. */
int pt_devices_init(PtDevices *, PtRam, PtBus *, PtPic *, PtEvent *, _Atomic uint32_t *kick, const char *raw, int audio,
                    uint64_t now_ns, uint32_t unix_seconds);
/* CPU must be stopped and input producers detached. Close drains all owned
 * block workers; buffers, wake and kick stay alive until this returns.
 * On failure retain this object and its wake/kick storage until process exit. */
/* Writable system disk (a cloned snapshot), before the CPU runs and only when init got no disk. */
int pt_devices_disk(PtDevices *, PtBlock *, _Atomic uint32_t *kick);
int pt_devices_close(PtDevices *);
/* CPU owner attaches a prepared backend. Success transfers ownership to
 * PtDevices and returns a retired backend to close OFF the CPU thread.
 * Failure leaves ownership with caller. Each backend has one controller. */
int pt_devices_storage(PtDevices *, PtBlock *, int read_only, PtBlock **old);
int pt_devices_optical(PtDevices *, PtBlock *, PtBlock **old);
/* Fixed logical macio offsets; board PCI routing supplies the physical BAR. */
int pt_devices_macio(PtDevices *, uint32_t offset, uint8_t *, unsigned, int write, uint64_t now_ns);
void pt_devices_service(PtDevices *, uint64_t now_ns);
/* Any thread: the screen the classic Mac OS pointer works on (View > Voodoo5 Screen): 0 the main one, else one of
 * width x height to its right. */
void pt_devices_classic_screen(unsigned width, unsigned height);
int pt_devices_classic_target(PtDevices *, uint64_t now, int32_t *h, int32_t *v);
uint64_t pt_devices_deadline(PtDevices *);
void pt_devices_audio_stats(PtDevices *); /* one line of audio deltas since the last call (PT_STATS) */
#endif
