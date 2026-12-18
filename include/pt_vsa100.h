/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_VSA100_H
#define PT_VSA100_H
/* The 3dfx VSA-100 model, one chip of a Voodoo 4 or 5 (src/vsa100*.c): PCI configuration, the BARs (registers, 2D and
 * 3D engines, texture memory and the linear frame buffers), the command FIFOs, the display, and the view of its memory
 * that the board maps for the guest. Two chips make a Voodoo 5 (pt_vsa100_pair.h). */
#include "pt_vsa100_2d.h"
#include "pt_vsa100_3d.h"
#include "pt_vsa100_texture.h"
#include <stddef.h>
#include <stdint.h>

enum { PT_VSA_RAM = 32u << 20, PT_VSA_LOG = 128 };
enum { PT_VSA_UNMAPPED = 0, PT_VSA_OK = 1, PT_VSA_WAIT = -1, PT_VSA_REJECT = -2 };
enum {
    PT_VSA_PCI,
    PT_VSA_IO,
    PT_VSA_CMD,
    PT_VSA_2D,
    PT_VSA_3D,
    PT_VSA_TEXTURE,
    PT_VSA_3DLFB,
    PT_VSA_LFB,
    PT_VSA_ROM,
    PT_VSA_BAR0,
    PT_VSA_REGIONS
};
typedef struct {
    uint32_t offset;
    uint8_t region, write;
} PtVsaAccess;
typedef struct {
    uint32_t start, stride, width, height, format;
    uint32_t cursor_start, cursor_color[2];
    int cursor_x, cursor_y;
    unsigned tiled, tile_width_bytes, tile_height, cursor_on, cursor_x11, enabled, clut_bank, clut_bypass,
        half;
    unsigned overlay_enabled, overlay_start, overlay_stride, overlay_format, overlay_filter, overlay_tiled;
    unsigned overlay_filter_estimated; /* Filter precision or weights need a hardware reference. */
    unsigned overlay_point_preview; /* Explicit host option for unresolved four-tap samples. */
} PtVsaDisplay;
typedef struct {
    uint8_t seen[32768]; /* One bit per word in the largest 1 MiB command ring. */
    uint8_t call, fault; /* fault: something of the FIFO was dropped since its reset (it goes on) */
    uint32_t ret, progress;
    uint32_t blocked_at, header, words, wait_bar, wait_addr; /* last incomplete step, wait_bar = BAR + 1 or 0 for data */
    uint64_t ready, hole_time;
    uint32_t stuck_at; /* a counted FIFO's: the marker the harvest stopped at, with a written word after it */
    unsigned stuck;
} PtVsaFifo;
/* The CPU's view of BAR1 (vsa100.c, "the fast linear frame buffer"). */
enum {
    PT_VSA_VIEW_GRANULE = 16384, /* what the board can protect by itself: a page of the Mac */
    PT_VSA_VIEW_HELD = 512
};
/* access: 0 none, 1 read, 3 read and write, for `bytes` of the view from `offset`. 0: done. */
typedef int (*PtVsaViewProtect)(void *ctx, uint32_t offset, uint32_t bytes, unsigned access);
typedef struct {
    uint8_t *bytes; /* BAR1 as the CPU reads it, byte for byte; NULL: no view */
    uint32_t size;
    PtVsaViewProtect protect;
    void *ctx;
    unsigned held, dirty; /* granules open to the CPU; those of them it may have written */
    uint8_t read_only; /* writes trap; reads of plain memory are the guest's own (pt_vsa100_view_fault) */
    struct {
        uint32_t offset, physical; /* in BAR1; in the card's memory */
        uint8_t lane, written;
    } granule[PT_VSA_VIEW_HELD];
    uint16_t open[PT_VSA_RAM / PT_VSA_VIEW_GRANULE]; /* by the card's memory: 1 + the open granule over it, or 0 */
    /* By the card's memory: a granule of a command FIFO that the CPU has for writing (pt_vsa100_view_fault) - its
     * offset in BAR1 | 4 | 8 for a FIFO that counts its writes | byte lane; 0: not lent. */
    uint32_t lent[PT_VSA_RAM / PT_VSA_VIEW_GRANULE];
    unsigned lends, counted;
} PtVsaView;
typedef struct {
    PtVsa100Texture texture;
    PtVsa1003D raster;
    PtVsa1002D blt;
    PtVsaFifo fifo[2];
    uint64_t fifo_seq;
    unsigned fifo_dispatch;
    uint8_t *ram;
    const uint8_t *rom, *edid;
    size_t rom_size, edid_size;
    uint32_t pci[64], io[64], r2[128], r3[256], cmd[128], palette[512];
    uint32_t tile_ctrl, tile_compare, tile_select, intr, strap1;
    unsigned preview_filter4; /* Opt in only for presentation. Leave zero for reference comparisons. */
    uint16_t dram_mode; /* SDRAM mode pins latched by 2D command 13. */
    uint8_t crtc[256], seq[8], gfx[16], attr[32], vgamisc, vga_enable, vga_feature, ci, si, gi, ai, attr_data;
    uint8_t dac_ri, dac_wi, dac_rpart, dac_wpart, dac_state, dac_mask;
    uint8_t ddc_state, ddc_count, ddc_byte, ddc_low, ddc_next, ddc_ack, ddc_offset;
    uint64_t now_ns, phase, fraction, retraces;
    unsigned clock_started;
    uint64_t unknown[PT_VSA_REGIONS];
    PtVsaAccess log[PT_VSA_LOG];
    unsigned log_count;
    struct PtVsaGpu *gpu; /* triangles in batches (pt_vsa100_gpu.h); NULL: every triangle walks on the CPU */
    PtVsaView view;
} PtVsa100;
/* PCI transfers use little-endian numeric values. The caller serializes calls and retains the buffers. */
int pt_vsa100_init(PtVsa100 *, uint8_t *ram, size_t ram_size, const uint8_t *rom, size_t rom_size,
                   const uint8_t *edid, size_t edid_size);
/* The 640 x 480 mode the card's own FCode sets before Open Firmware's console; the board calls it once, on the chip
 * that drives the monitor. */
void pt_vsa100_boot_display(PtVsa100 *);
/* PCI configuration space, at a byte offset. */
int pt_vsa100_config(PtVsa100 *, unsigned offset, unsigned size, int write, uint32_t *value);
/* An access to BAR `bar` at `offset`: 0 the register space (I/O and command FIFO registers, 2D, 3D, texture and
 * 3D LFB apertures, planar VGA writes), 1 the linear frame buffer, 2 the I/O registers, 6 the expansion ROM.
 * PT_VSA_WAIT: the card has no room yet - service it and run the access again. */
int pt_vsa100_mmio(PtVsa100 *, unsigned bar, uint32_t offset, unsigned size, int write, uint32_t *value);
/* An access to the I/O BAR (the I/O registers, VGA ports at B0h-DFh); unmapped while the command register's I/O bit is
 * off. */
int pt_vsa100_io(PtVsa100 *, unsigned offset, unsigned size, int write, uint32_t *value);
/* Display time to now_ns: scan-out position, retrace, the vertical-sync interrupt, and the swaps that wait for it. */
void pt_vsa100_clock(PtVsa100 *, uint64_t now_ns);
/* Hole-count timeout (cmdHoleInt, 84h): while a FIFO has holes, memory clocks count up to the threshold, then the
 * timeout interrupt is raised if enabled. */
void pt_vsa100_fifo_clock(PtVsa100 *, uint64_t ns, uint64_t mclk_hz);
/* The command FIFOs at reset: registers cleared, words lent to the CPU taken back. */
void pt_vsa100_fifo_reset(PtVsa100 *);
/* An access to the command FIFO registers (cmdBaseAddr, cmdBaseSize, bump, pointers, depth, holes) of either FIFO. */
int pt_vsa100_fifo_reg(PtVsa100 *, uint32_t, unsigned, int, uint32_t *);
/* The CPU wrote these bytes of the card's memory: a word inside a FIFO that counts its writes is counted (holes
 * filled); other writes are ignored. */
void pt_vsa100_fifo_written(PtVsa100 *, uint32_t, unsigned);
int pt_vsa100_fifo_holds(const PtVsa100 *, uint32_t address, uint32_t bytes);
int pt_vsa100_fifo_lends(const PtVsa100 *, uint32_t address, uint32_t bytes);
int pt_vsa100_fifo_counts(const PtVsa100 *, uint32_t address, uint32_t bytes);
/* The words the CPU wrote into a counted FIFO's lent granules, counted as if each had trapped (vsa100_fifo.c). */
void pt_vsa100_fifo_harvest(PtVsa100 *);
uint32_t pt_vsa100_fifo_mark(uint32_t address);
int pt_vsa100_fifo_busy(const PtVsa100 *);
/* Runs up to `budget` commands from the two FIFOs, the one with words ready first going first; returns how many ran. */
unsigned pt_vsa100_fifo_service(PtVsa100 *, unsigned);
/* pt_vsa100_fifo_service after the CPU's words are counted and the lent granules taken back. */
unsigned pt_vsa100_service(PtVsa100 *, unsigned budget);
/* The interrupt line: enabled (PCIINIT bit 18) and an enabled interrupt pending. */
int pt_vsa100_irq_line(const PtVsa100 *);
/* The pixel clock the PLL register sets (14.31818 MHz reference). */
uint64_t pt_vsa100_pixel_hz(const PtVsa100 *);
/* What the display registers show now: desktop surface, overlay, cursor, palette state. */
void pt_vsa100_display(const PtVsa100 *, PtVsaDisplay *);
/* A linear frame buffer write that reaches both chips (master's address, slave's remote address), as SLI's broadcast
 * does. */
int pt_vsa100_lfb_pair_write(PtVsa100 *, PtVsa100 *, uint32_t, uint32_t, unsigned, uint32_t);
/* A linear frame buffer read, resolved in the card's own byte order before the PCI endian aperture; with a peer, from
 * the chip that owns the line. */
int pt_vsa100_lfb_read(PtVsa100 *, PtVsa100 *peer, uint32_t offset, uint32_t peer_offset, unsigned size,
                       uint32_t *value);
/* The fast linear frame buffer: the board maps `bytes` as the guest's BAR1, closed, and sends the CPU's faults on
 * it to pt_vsa100_view_fault - 1: the granule is open now, run the access again; 2: it was open for this access
 * already; 0: these bytes are not plain memory (the access goes through pt_vsa100_mmio as before); -1: the board
 * could not change the protection. Every call that works on the card takes the granules back by itself; a reader of
 * the card's memory that makes none (the display, a hash) calls pt_vsa100_view_reclaim first. */
void pt_vsa100_view(PtVsa100 *, uint8_t *bytes, uint32_t size, PtVsaViewProtect, void *ctx);
int pt_vsa100_view_fault(PtVsa100 *, uint32_t offset, int write);
void pt_vsa100_view_reclaim(PtVsa100 *);
/* What the CPU wrote through the view back into the card's memory; granules it only read stay open. For readers of
 * the memory that change nothing (the display, a hash). */
void pt_vsa100_view_sync(PtVsa100 *);
/* A command FIFO's granules lent to the CPU (pt_vsa100_view_fault): the word at `address` of the card's memory, as
 * the CPU has it now, into the memory - the FIFO's reader calls it for every word it runs; all of them back and
 * closed - when the FIFO or BAR1 changes. */
void pt_vsa100_view_fetch(PtVsa100 *, uint32_t address);
void pt_vsa100_view_store(PtVsa100 *, uint32_t address, uint32_t word); /* the card's word, and in a lent granule */
void pt_vsa100_view_unlend(PtVsa100 *);
/* The 3D LFB (BAR0 + 16 MiB) as memory of the guest for raw writes (the board's vsa_lfb3d): lfbMode format 0 (565, two
 * pixels a word) without the pixel pipeline or lane swaps, a 16-bit colour buffer, no AA, no rotation, no swap waited
 * on, this chip's writes not masked. The board closes the granules before a command FIFO runs - a counted FIFO's words
 * harvested first, as pt_vsa100_service does (b6-089a: Carmageddon 2's FIFO counts its writes).
 * pt_vsa100_lfb3d_peek: `n` bytes from `at` (within the 16 MiB) as the CPU would write them to leave the colour buffer
 * as it is - each halfword the pixel there, in the write's byte order; 0: not such a mode. pt_vsa100_lfb3d_replay: the
 * halfwords of `now` that differ from `was`, written as trapped 2-byte stores would have been, under one state; 0: not
 * such a mode now - nothing written. */
int pt_vsa100_lfb3d_peek(PtVsa100 *, uint32_t at, uint8_t *to, uint32_t n);
int pt_vsa100_lfb3d_replay(PtVsa100 *, uint32_t at, const uint8_t *now, const uint8_t *was, uint32_t n);
/* Why pt_vsa100_lfb3d_peek would refuse now (0: it would not): bit 0 not format 0, 1 the pixel pipeline, 2 lane swaps,
 * 3 not a 16-bit colour buffer, 4 rotation, 5 AA, 6 this chip masked, 7 the pixel state, 8 a swap waited on. */
unsigned pt_vsa100_lfb3d_why(PtVsa100 *);
/* The displayed pixel at x and a scan line (physical_y in memory, screen_y on the screen), overlay included; 0 outside
 * the picture or for an overlay mode not modelled. */
int pt_vsa100_sample(const PtVsa100 *, unsigned x, unsigned physical_y, unsigned screen_y, unsigned rgb[3]);
/* The first `width` pixels of a scan line, each as pt_vsa100_sample gives it; 0 when it gives none for one of them. */
int pt_vsa100_line(const PtVsa100 *, unsigned physical_y, unsigned screen_y, unsigned width, unsigned (*rgb)[3]);
/* The hardware cursor drawn over rgb (the pixel under it) at screen x, y; 0 only when its pattern is not in the
 * card's memory. */
int pt_vsa100_cursor(const PtVsa100 *, unsigned x, unsigned y, unsigned rgb[3]);
/* The whole displayed picture as RGBA rows of `pitch` bytes; 0 when the display is off or the buffer is too small. */
int pt_vsa100_rgba(const PtVsa100 *, uint8_t *dst, size_t bytes, size_t pitch);
/* Whether retraces come as the display's time passes (pt_vsa100_clock): the video processor on and out of reset, its
 * vertical sync inside the frame. */
int pt_vsa100_retracing(const PtVsa100 *);
/* Queued buffer swaps whose time has come take effect: a synchronized one after its interval of retraces - at once
 * when none will come: a swap that waits holds every command behind it, and the guest that waits for those. */
void pt_vsa100_swap_tick(PtVsa100 *);
/* An access to the 3D registers, or to the texture download aperture (pt_vsa100_texture_access). */
int pt_vsa100_3d(PtVsa100 *, uint32_t offset, unsigned size, int write, uint32_t *value);
/* I/O register 30h (dramCommand): the 2D engine's command register, at byte lane `lane`. */
int pt_vsa100_dram_command(PtVsa100 *, unsigned lane, unsigned size, int write, uint32_t *value);
/* An access to the 2D registers. A write to the command register with bit 8 (start) set, or into the launch area
 * (80h-FFh), starts an operation. */
int pt_vsa100_2d(PtVsa100 *, uint32_t offset, unsigned size, int write, uint32_t *value);
/* Counts and logs an access the model does not implement; returns PT_VSA_REJECT. */
int pt_vsa100_reject(PtVsa100 *, unsigned region, uint32_t offset, int write);
/* A texture unit register write, to the units in `mask` (bit 0 TMU0, bit 1 TMU1). */
int pt_vsa100_texture_reg(PtVsa100 *, unsigned, unsigned, uint32_t);
/* A write to the texture download aperture: texels into the unit's level as its registers place them. */
int pt_vsa100_texture_access(PtVsa100 *, uint32_t, unsigned, int, uint32_t *);
int pt_vsa100_texture_sample(PtVsa100 *, const int64_t[2][3], const int64_t[2][2][3], unsigned, unsigned,
                             uint32_t, uint32_t *);
void pt_vsa100_texture_state(const PtVsa100 *, PtVsaState *);
#endif
