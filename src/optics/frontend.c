/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ptolemy's Radeon 9700 (R300) device frontend: the include/radeon.h contract. CPU/I/O owner; the CP runs on that owner when WPTR moves, and resumes from the device
 * service when a completion fence it waits on is done. The GPU executor (executor.h) is a per-device instance.
 * With config.cp_thread (the product) the CP runs on its own thread instead, as the hardware CP runs beside the CPU:
 * a WPTR write only wakes it. One device lock serializes it with every entry point (CPU, service, DMA coherence); the CP
 * thread lets a waiting caller in between two packets. RPTR, scratch and RBBM_STATUS then report its real progress.
 *
 * Register facts: AMD R3xx/R100 register references, Linux radeon_reg.h/r300_reg.h, and the register writes of Tiger's
 * ATIRadeon9700 driver recorded in MMIO traces. Where only a trace supports a meaning, the code says so.
 *
 * Implemented: PCI-mirror/ID registers, MM_INDEX/DATA, PLL index/data storage, Bochs-VBE boot mode set and the
 * VGA DAC used by the current OpenBIOS fork, CRTC scanout, memory controller windows (FB, PCI GART at 0x0AB0,
 * AGP through the UniNorth GATT), CP ring with endian handling, indirect buffers (CP_IB_BASE/BUFSZ written from the
 * stream), RPTR and scratch write-back, the 2D memory-to-memory copy and solid fill, 3D draws through the executor.
 * Completion: scratch/SW-interrupt effects are deferred behind their accepted GPU prefix, while CP can continue
 * (RBBM_STATUS reports busy until retirement); GPU-produced colour bytes are exported before CPU/2D/fetch access and a
 * failed export stops the device instead of serving stale bytes. The scanout is published to the UI as immutable
 * frames (native GPU snapshots, or CPU copies of VRAM rows). Device writes to guest RAM are reported to the CPU owner
 * (ram_written). CPU VRAM accesses go to the CPU view of the framebuffer's aperture (fast VRAM: VRAM in the
 * CPU's byte order, granted and taken back per 16 KiB granule); the other aperture and the interpreter trap.
 * Profiles: DEGRADED by default (an unexecuted draw/packet is counted and the CP continues); OPTICS_STRICT=1 stops the CP. */
#include "frontend.h"
#include <time.h>
#include "r300_state.h"
#include "r100.h"
#include "r200.h"
#include "ring.h"
#include "command_stream.h"
#include "foundation/pm4.h"
#include "draw.h"
#include "io.h"
#include "guard.h"
#include "timeline.h"
#include "gui2d.h"
#include <sys/mman.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    MM_INDEX = 0x0000,
    MM_DATA = 0x0004,
    CLOCK_CNTL_INDEX = 0x0008,
    CLOCK_CNTL_DATA = 0x000c,
    GEN_INT_CNTL = 0x0040,
    GEN_INT_STATUS = 0x0044,
    CRTC_STATUS = 0x005c,
    CRTC_GEN_CNTL = 0x0050,
    CONFIG_MEMSIZE = 0x00f8,
    CONFIG_APER_SIZE = 0x0108,
    MC_FB_LOCATION = 0x0148,
    MC_AGP_LOCATION = 0x014c,
    AGP_BASE = 0x0170,
    AIC_CNTL = 0x01d0,
    AIC_PT_BASE = 0x01d8, /* the PCI GART's page table on an R100 (radeon_reg.h); the other cards': PCIGART_PT_BASE */
    AIC_LO_ADDR = 0x01dc,
    AIC_HI_ADDR = 0x01e0,
    CRTC_H_TOTAL_DISP = 0x0200,
    CRTC_V_TOTAL_DISP = 0x0208,
    CRTC_VLINE_CRNT_VLINE = 0x0210,
    CRTC_OFFSET = 0x0224,
    CRTC_OFFSET_CNTL = 0x0228,
    CRTC_PITCH = 0x022c,
    SURFACE_CNTL = 0x0b00, /* NONSURF_AP0/AP1 byte swapping of CPU aperture accesses: bits 20/21, 22/23 */
    PCIGART_PT_BASE = 0x0ab0, /* trace: the driver's PCI GART table base; entries are LE page addresses */
    CP_RB_BASE = 0x0700,
    CP_RB_CNTL = 0x0704,
    CP_RB_RPTR_ADDR = 0x070c,
    CP_RB_RPTR = 0x0710,
    CP_RB_WPTR = 0x0714,
    CP_CSQ_CNTL = 0x0740,
    PM4_FIFO_DATA = 0x1000, /* to 0x13ff: the command queue's data port in the PIO modes */
    CP_IB_BASE = 0x0738,
    CP_IB_BUFSZ = 0x073c,
    SCRATCH_UMSK = 0x0770,
    SCRATCH_ADDR = 0x0774,
    RBBM_STATUS = 0x0e40,
    PCI_MIRROR = 0x0f00,
    DST_OFFSET = 0x1404,
    DST_PITCH = 0x1408,
    SRC_PITCH_OFFSET = 0x1428,
    DST_PITCH_OFFSET = 0x142c,
    SRC_Y_X = 0x1434,
    DST_Y_X = 0x1438,
    DST_HEIGHT_WIDTH = 0x143c,
    DP_GUI_MASTER_CNTL = 0x146c,
    DP_BRUSH_FRGD_CLR = 0x147c,
    SRC_OFFSET = 0x15ac,
    SRC_PITCH = 0x15b0,
    SRC_ENDIAN = 0x15d4, /* trace + reference comment: 2D source endian swap, 0 none / 1 16-bit / 2 32-bit */
    SCRATCH_REG0 = 0x15e0,
    SC_LEFT = 0x1640,
    SC_RIGHT = 0x1644,
    SC_TOP = 0x1648,
    SC_BOTTOM = 0x164c,
    DP_WRITE_MASK = 0x16cc,
    DEFAULT_PITCH_OFFSET = 0x16e0,
    DEFAULT_PITCH = 0x16e4,
    SC_TOP_LEFT = 0x16ec,
    SC_BOTTOM_RIGHT = 0x16f0,
    WAIT_UNTIL = 0x1720,
    REG_BYTES = 0x10000,
    FRAME_SLOTS = 3,
    RING_BUDGET = 4096,
    PIO_WORDS = 256, /* the command queue in the PIO modes: a power of two, at most 512 (CP_CSQ_CNTL's count) */
    IB_DEPTH = 4,
    IB_WORDS = 1u << 20,
    LOG_LIMIT = 32,
};
enum {
    RB_NO_UPDATE = 1u << 27
};
/* Interrupts (radeon_reg.h): GEN_INT_CNTL masks, GEN_INT_STATUS pending bits (write 1 to acknowledge): CRTC_VBLANK bit 0,
 * CRTC2_VBLANK bit 9, SW_INT bit 25 (SW_INT_FIRE bit 26 of a status write raises it). CRTC_STATUS: bit 0 in vertical
 * blank now, bit 1 VBLANK_SAVE latched at each blank (write 1 to clear). */
enum {
    INT_VBLANK = 1u << 0,
    INT_VBLANK2 = 1u << 9,
    INT_SW = 1u << 25,
    INT_SW_FIRE = 1u << 26,
    CRTC_VBLANK_NOW = 1u << 0,
    CRTC_VBLANK_SAVE = 1u << 1
};

/* Scanout publication: the CPU owner fills a slot nobody holds, then publishes it (seq); the UI leases the newest
 * published slot until its presentation completes. The lock guards slot state only, never pixel copies. A slot holds
 * either copied VRAM rows (bytes) or a retained native GPU frame (native/texture). */
typedef struct {
    void *handle;
    uint8_t *bytes;
    size_t capacity;
    void *native, *texture;
    PtRadeonFrame f;
    unsigned refs;
    uint64_t seq;
} Slot;
enum {
    DEFER_MAX = 64
};
typedef struct {
    uint8_t *p;
    size_t n;
    int ram;
} Span;
typedef struct {
    PtR2TimelineToken fence;
    uint32_t a, v;
    unsigned spans;
    Span destination[4]; /* At most four bytes; retain the mapping and write-back enable at acceptance. */
} DeferredCompletion;
struct PtRadeon {
    PtRadeonConfig config;
    uint8_t *vram;
    size_t vram_bytes;
    uint8_t pci[256];
    PtAgp agp;
    uint32_t reg[REG_BYTES / 4], pll[64];
    uint16_t vbe[16];
    unsigned vbe_index;
    uint8_t dac[256][4];
    unsigned dac_write, dac_read, dac_component;
    uint32_t dst_offset, dst_pitch, src_offset, src_pitch;
    unsigned boot_swap;
    int surface_written, in_executor, direction_written;
    PtGui2d g2d; /* the 2D engine's state as its registers were written, for blit_reference */
    struct {
        uint8_t *row;
        uint32_t offset, pitch, dx, dy, w, h, bytes, at, y, clip, left, top, right, bottom;
    } hd; /* host-data blit in progress */
    PtR2Ring ring;
    int ring_ready, ring_stalled, frame_pending;
    _Atomic int cp_wait;
    uint32_t ring_words; /* cp_wait: read by completion threads */
    uint32_t pio[PIO_WORDS], pio_wptr; /* cp_pio: the words written to PM4_FIFO_DATA; the ring object reads them */
    OpticsCommandStream *stream;
    OpticsR300State *r300;
    OpticsR200 *r200; /* PT_RADEON_ID=4966 (--radeon-id): the card is a Radeon 9000, its 3D state is translated (r200.h) */
    OpticsR100 *r100; /* PT_RADEON_ID=5157 or 5144: a Radeon 7500 or the first Radeon; r200 is set too (r100.h) */
    uint32_t r100_format; /* the VC_FORMAT of the R100 draw packet being run */
    void *exec; /* executor instance (create/destroy/reset with this device) */
    /* VRAM page ownership (io: GPU-owned destinations, watched GPU copies, versions) and its 16 KiB groups.
     * direct: the CPU view of aperture fb_ap is mapped (fast VRAM, below; OPTICS_DIRECT_VRAM=0 traps every access). */
    PtR2Io *io;
    PtR2GuardMap *guards;
    int direct;
    /* Fast VRAM: the CPU view of aperture fb_ap. view holds VRAM in the CPU's byte order (its lanes and
     * SURFACE regions applied) and is what the guest maps (direct); per 16 KiB granule view_state 0 = VRAM is current
     * and the view is protected (any access faults), 1 = the view is a current read-only copy, 2 = the CPU writes the
     * view (VRAM is stale until a device access converts it back). Every device use of VRAM bytes syncs first. */
    uint8_t *view, *view_state;
    size_t view_count;
    /* The aperture of the framebuffer and of the view: 0 for 32 bits, 1 for 8 and 16. Tiger's driver sets
     * SURFACE_CNTL to 0x00200001 after every mode switch whatever the depth: aperture 0 swaps 32-bit words, aperture 1
     * stays linear (at 16 bits aperture_xor keeps it swapping). Through aperture 0, 8-bit pixels would land mirrored in
     * groups of four. */
    unsigned fb_ap, classic_bytes;
    /* GPU completion ledger (timeline.c): one sequence per executed GPU job (issued), executor batches submitted and
     * completed against it; deferred guest completions (scratch / SW interrupt writes) wait on its fences, in order. */
    PtR2Timeline *tl;
    uint64_t issued;
    DeferredCompletion defer[DEFER_MAX];
    unsigned defer_head, defer_count;
    int held; /* the CP holds a completion packet (BUSY): counted once per packet as a fence wait */
    uint64_t guest_ns, frame_seq, epoch, published_ns, vblank_ns, vram_writes, published_writes;
    pthread_mutex_t irq_lock; /* leaf lock (order: lock -> irq_lock) for GEN_INT_STATUS / GEN_INT_CNTL */
    uint32_t int_status, int_cntl, crtc_status;
    uint64_t vblank_reads_irq, vblank_acks_irq;
    int irq_level;
    pthread_mutex_t frame_lock;
    pthread_t owner;
    Slot slot[FRAME_SLOTS];
    const uint8_t *monitor; /* pt_radeon_monitor */
    uint32_t monitor_w, monitor_h;
    int monitor_new;
    uint32_t published_mode[5];
    OpticsFrontendStats stats;
    unsigned logged;
    /* OPTICS_RATE=1 (development): per host second, CP time, draw build and executor, GPU work; CP thread: lock hand-overs */
    uint64_t rate_last, rate_cp, rate_build, rate_exec, rate_prev[4], rate_yields, rate_io[2], rate_swap[9];
    int rate_depth;
    uint64_t rate_slow, rate_slow_lock, rate_slow_own;
    uint32_t rate_slow_at; /* OPTICS_RATE: CPU VRAM accesses over 20 us: lock wait, materialize */
    uint64_t zpass;
    unsigned zpass_draws, zpass_empty;
    int zpass_open;
    uint32_t zpass_query; /* occlusion query: open since ZB_ZPASS_DATA, its id */
    struct {
        uint32_t base, pitch, end; /* bytes */
    } macro[8]; /* macro-tiled 32-bit colour targets (macro_tiled), oldest first */
    unsigned macros;
    /* Session log: host time between published new frames (pace), and device entries that waited 10 ms or more for the lock */
    uint64_t pace_ns, pace_gap, pace_frames, pace_time, pace_max, pace_bucket[7], lock_waits, lock_wait_ns,
            lock_wait_max, service_skips;
    struct { /* entries that waited 1 ms or more for the CP, by the entry point's source line */
        uint32_t line;
        uint64_t n, ns, max;
    } wait_site[8];
    /* config.cp_thread: lock guards all of the above; the CP thread holds it while it runs and lets
     * go between packets while want (callers spinning for it) is nonzero. cp_kicked: a WPTR write it has not seen yet;
     * cp_running: inside cp_run; cp_sleeping: waiting on cp_event; cp_progress: packets accepted plus completions published. */
    pthread_mutex_t lock;
    pthread_t cp;
    PtEvent cp_event;
    _Atomic unsigned want;
    _Atomic uint64_t async_wptr_packed; /* bit 32 = pending, low 32 = WPTR written while CP holds lock */
    _Atomic uint64_t rbbm_reads_async;
    _Atomic int cp_running_a, cp_ring_fast;
    int cp_async, cp_quit, cp_kicked, cp_running, cp_sleeping;
    uint64_t cp_progress;
    _Atomic int draw_wait; /* a draw packet waits in the ring for its shader (run_draw), read by compile completions */
    /* engaged: the CP thread waits for the GPU inside a packet with the lock released (optics_frontend_gpu_wait_begin).
     * Until that packet ends only the light accesses run (enter_at): register reads, the kick and interrupt register
     * writes, the service tick without its executor work. Everything else sleeps on settled. gpu_wait: [0] the CP's
     * waits, [1] other threads' (the lock stays held): count, ns, longest. */
    int engaged;
    pthread_cond_t settled;
    pthread_t cp_self;
    uint64_t gpu_wait[2][3], gpu_wait_since;
    /* Stall attribution (session log). cp_ns: the CP thread's time by state (0 idle: nothing pending, 1 a completion
     * fence, 2 a shader compile, 3 running), cp_at: since when it is in cp_kind. mark: the cumulative figures (ledger)
     * at the last published frame; a gap of 100 ms or more while streaming adds its differences to stall_sum, its class
     * (the CP's largest share: idle, fence, shader, executing, GPU wait; [5] idle without a draw) to stall_by, and is
     * kept in stall when among the longest. pending_since: the native frame's GPU copy in flight. */
    uint64_t cp_ns[4], cp_at, entry_wait_ns, pending_since, mark[8], stall_sum[10], stall_by[6];
    int cp_kind;
    struct {
        uint64_t gap, v[9];
    } stall[8];
    /* Immediate-mode primitive through the VAP vertex registers (vtx_write): VAP_VF_CNTL as written, the current
     * attributes (0x2300..0x24ab), the 16-byte groups written since it began, and the vertices emitted so far. */
    uint32_t imm_cntl, imm_attr[(0x24ac - 0x2300) / 4];
    uint32_t imm_groups;
    int imm_open;
    uint32_t *imm_data;
    size_t imm_words, imm_cap;
    uint8_t *imm_edge;
    uint32_t indx_vf; /* a 3D_DRAW_INDX_2 that came without index data: its VF_CNTL, until INDX_BUFFER brings them */
    int indx_pending;
    int imm_edge_seen; /* each vertex's edge flag (VAP_VTX_EDGE_FLAG when it was emitted); seen: written since the begin */
};

static OpticsFrameStorage storage;
static OpticsExecutor exec_ops;
/* Installs the executor that runs draws: Metal's at load time (frontend_metal.mm), a test's own in tests. */
void optics_frontend_set_executor(const OpticsExecutor *e) {
    exec_ops = e ? *e : (OpticsExecutor){0};
}
/* Only while the CP waits on a fence: the kick makes a running vCPU leave to the device service promptly, the event
 * wakes an idle one (MSR.POW). No guest interrupt is raised. A CP thread is woken directly. */
void optics_frontend_wake(PtRadeon *d) { /* any thread */
    if (!d || !(atomic_load(&d->cp_wait) || atomic_load(&d->draw_wait)))
        return;
    if (d->cp_async) {
        pt_event_signal(&d->cp_event);
        return;
    }
    if (d->config.kick)
        atomic_store(d->config.kick, 1u);
    if (d->config.wake)
        pt_event_signal(d->config.wake);
}
/* Device lock (cp_thread only; without it every call below is a no-op). Holds are short: one CP packet or one access,
 * so a caller spins first (the CP thread lets go within microseconds) and blocks only behind a long one (a GPU wait). */
static void relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__)
    __asm__ volatile("pause");
#endif
}
static int try_take_n(PtRadeon *d, unsigned spins) { /* 0: held; otherwise the holder is in a long hold */
    for (unsigned i = 0; i < spins; i++) {
        if (!pthread_mutex_trylock(&d->lock))
            return 0;
        relax();
    }
    return -1;
}
static int try_take(PtRadeon *d) {
    return try_take_n(d, 4096);
}
/* Takes the device lock: a short spin first, then blocks. */
static void take(PtRadeon *d) {
    if (try_take(d))
        pthread_mutex_lock(&d->lock);
}
/* Drains any CP_RB_WPTR written atomically while the CP held d->lock. Caller holds d->lock. */
static void drain_async_wptr(PtRadeon *d) {
    uint64_t p = atomic_exchange_explicit(&d->async_wptr_packed, 0, memory_order_acq_rel);
    if (p) {
        d->reg[CP_RB_WPTR / 4] = (uint32_t)p;
        d->cp_kicked = 1;
    }
}
static uint64_t mono_ns(void);
/* A device entry point, on any thread but the CP thread. light: an access that touches neither the executor nor the
 * CP's ring and stream, so it does not wait for a packet the CP left in a GPU wait (engaged). want stays up while the
 * caller sleeps on settled: the CP hands the lock over right after that packet. */
static void enter_at(PtRadeon *d, uint32_t line, int light) {
    if (!d->cp_async)
        return;
    atomic_fetch_add_explicit(&d->want, 1, memory_order_relaxed);
    int held = !pthread_mutex_trylock(&d->lock);
    if (!held || (!light && d->engaged)) {
        uint64_t t = mono_ns();
        if (!held)
            take(d);
        while (!light && d->engaged)
            pthread_cond_wait(&d->settled, &d->lock);
        t = mono_ns() - t;
        for (unsigned i = 0; t >= 1000000u && i < 8; i++)
            if (d->wait_site[i].line == line || !d->wait_site[i].line) {
                d->wait_site[i].line = line;
                d->wait_site[i].n++;
                d->wait_site[i].ns += t;
                if (t > d->wait_site[i].max)
                    d->wait_site[i].max = t;
                break;
            }
        if (t >= 1000000u)
            d->entry_wait_ns += t;
        if (t >= 10000000u) {
            d->lock_waits++;
            d->lock_wait_ns += t;
            if (t > d->lock_wait_max)
                d->lock_wait_max = t;
        }
    }
    drain_async_wptr(d);
    atomic_fetch_sub_explicit(&d->want, 1, memory_order_relaxed);
}
#define enter(d) enter_at((d), __LINE__, 0)
/* Lets go of the device lock enter() took. */
static void leave(PtRadeon *d) {
    if (d->cp_async)
        pthread_mutex_unlock(&d->lock);
}
/* CP thread between two packets: a waiting caller goes first (it decrements want once it holds the lock, so the CP does
 * not take it back before). 1: the device was reset or is closing meanwhile, the caller's CP state is stale. */
static int cp_yield(PtRadeon *d) {
    if (!d->cp_async || !atomic_load_explicit(&d->want, memory_order_relaxed))
        return 0;
    uint64_t epoch = d->epoch;
    d->rate_yields++;
    pthread_mutex_unlock(&d->lock);
    for (unsigned i = 1; atomic_load_explicit(&d->want, memory_order_relaxed); i++)
        if (i % 1024)
            relax();
        else
            sched_yield();
    take(d);
    return d->epoch != epoch || d->cp_quit;
}
/* The executor is about to block on GPU progress inside a call (io.h: no GPU wait while holding a lock). On the CP
 * thread the device lock is released until optics_frontend_gpu_wait_end (returns 1): light entries run meanwhile, the
 * rest waits for the packet as before. Other threads keep the lock (the caller itself needs the result) and are counted.
 * OPTICS_GPU_WAIT_UNLOCK=0: the CP keeps the lock too (the behaviour before; diagnostic switch). */
static _Atomic int gpu_wait_unlock = -1;
static int gpu_wait_unlock_on(void) {
    int v = atomic_load_explicit(&gpu_wait_unlock, memory_order_acquire);
    if (v < 0) {
        const char *e = getenv("OPTICS_GPU_WAIT_UNLOCK");
        v = !e || atoi(e) != 0;
        atomic_store_explicit(&gpu_wait_unlock, v, memory_order_release);
    }
    return v;
}
int optics_frontend_gpu_wait_begin(PtRadeon *d) {
    int on = gpu_wait_unlock_on();
    d->gpu_wait_since = mono_ns();
    if (!on || !d->cp_async || !pthread_equal(pthread_self(), d->cp_self))
        return 0;
    d->engaged = 1;
    pthread_mutex_unlock(&d->lock);
    return 1;
}
/* Ends a GPU wait: takes the lock back if begin let it go, wakes the entries that waited for the packet, counts the
 * wait. */
void optics_frontend_gpu_wait_end(PtRadeon *d, int released) {
    if (released) {
        take(d);
        d->engaged = 0;
        pthread_cond_broadcast(&d->settled);
    }
    /* counted by thread, not by `released`: with OPTICS_GPU_WAIT_UNLOCK=0 the CP's waits are still the CP's */
    uint64_t t = mono_ns() - d->gpu_wait_since, *w = d->gpu_wait[!(d->cp_async && pthread_equal(pthread_self(), d->cp_self))];
    w[0]++;
    w[1] += t;
    if (t > w[2])
        w[2] = t;
}
/* The host's monotonic clock in nanoseconds. */
static uint64_t mono_ns(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC);
}
/* OPTICS_RATE=1 (development): rate and timing lines - write-backs, work per second, waits. */
static int rate_on(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("OPTICS_RATE") && atoi(getenv("OPTICS_RATE"));
    return on;
}
/* OPTICS_TRACE=1: development traces (first register accesses, CRTC/2D/HOST_DATA, surfaces, per-target statistics). */
int optics_trace(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("OPTICS_TRACE") && atoi(getenv("OPTICS_TRACE"));
    return on;
}
/* OPTICS_REG_LOG=FILE (development): while FILE.on exists (polled every 50 ms), one line per write to the SURFACE and 2D
 * registers (0x0b00..0x0b8c, 0x1400..0x1707 without scratch), per blit with its resolved operands and per 3D draw with
 * RB3D_COLOROFFSET0/PITCH0 and TX_OFFSET/FORMAT0..2 of each enabled unit, per 3D register write (0x1c00..0x4fff: from
 * 0x1c00 the R200's colour target, depth and PP registers) and CPU read (0x2000..0x4fff), per refused packet3 with its
 * words, and for the first 64 refused and 64 executed R200 draws the state they saw ("r200" line);
 * host monotonic seconds; at most 2000000 lines.
 * SURFACE and memory-controller/GART writes (MC_FB/AGP_LOCATION, AGP_BASE, AIC, PCIGART_PT_BASE; rare) are logged from the start. Returns the stream with the time stamp written, or NULL. */
static FILE *reg_log(int always) {
    static FILE *f;
    static int checked, on;
    static char flag[1024];
    static uint64_t next;
    static unsigned long lines;
    if (!checked) {
        const char *e = getenv("OPTICS_REG_LOG");
        checked = 1;
        if (e && *e && strlen(e) < 1000 && (f = fopen(e, "w")))
            snprintf(flag, sizeof flag, "%s.on", e);
    }
    if (!f)
        return NULL;
    uint64_t t = mono_ns();
    if (t >= next) {
        int was = on;
        next = t + 50000000ull;
        on = access(flag, F_OK) == 0;
        if (was && !on)
            fflush(f);
    }
    if ((!on && !always) || lines >= 2000000) {
        if (lines == 2000000) {
            lines++;
            fflush(f);
        }
        return NULL;
    }
    lines++;
    fprintf(f, "%.6f ", t / 1e9);
    return f;
}
/* The device fails (logged once): the command processor stops until a reset. */
static void failed(PtRadeon *d, const char *why) {
    if (!d->stats.failed)
        fprintf(stderr, "optics-frontend: device failed (%s): command processor stopped until reset\n", why);
    d->stats.failed = 1;
}
enum {
    GRANULE = 16384
};
static unsigned aperture_xor(const PtRadeon *d, int ap1);
static unsigned cpu_xor(const PtRadeon *d, int ap1, uint32_t off, int wr);
static int region_in(const PtRadeon *d, uint64_t lo, uint64_t hi) { /* a SURFACE region meets [lo,hi) */
    for (int i = 0; i < 8; i++) {
        uint32_t a = d->reg[(0x0b04 + 16 * i) / 4], b = d->reg[(0x0b08 + 16 * i) / 4];
        if (b > a && a < hi && b >= lo)
            return 1;
    }
    return 0;
}
/* Byte a of the view is VRAM byte a^x, x the lane XOR of aperture fb_ap at a (0, 1 swap16, 3 swap32), in units of 4 bytes. */
static void lanes(uint8_t *view, uint8_t *vram, size_t n, unsigned x, int to_view) {
    uint8_t *dst = to_view ? view : vram;
    const uint8_t *src = to_view ? vram : view;
    if (!x) {
        memcpy(dst, src, n);
        return;
    }
    for (size_t i = 0; i < n; i += 4) {
        uint32_t v;
        memcpy(&v, src + i, 4);
        v = x == 3 ? __builtin_bswap32(v) : (v >> 8 & 0x00ff00ffu) | (v << 8 & 0xff00ff00u);
        memcpy(dst + i, &v, 4);
    }
}
/* Copies one granule between VRAM and the CPU's view of it (to_view: VRAM to view), with the byte lanes of its
 * aperture or SURFACE region - a region's for CPU writes when wr (a Radeon 9000's differ from its reads: cpu_xor). */
static void view_copy(PtRadeon *d, size_t g, int to_view, int wr) {
    uint64_t lo = (uint64_t)g * GRANULE;
    if (!region_in(d, lo, lo + GRANULE)) {
        lanes(d->view + lo, d->vram + lo, GRANULE, aperture_xor(d, (int)d->fb_ap), to_view);
        return;
    }
    for (uint64_t a = lo; a < lo + GRANULE; a += 4)
        lanes(d->view + a, d->vram + a, 4, cpu_xor(d, (int)d->fb_ap, (uint32_t)a, wr), to_view);
}
/* Before a device use of VRAM [off,off+n): each granule the CPU holds comes back - its view protected first, then the
 * CPU's bytes converted to VRAM order with the bookkeeping of a CPU write (versions of GPU copies, republication). */
static int view_sync(PtRadeon *d, uint64_t off, uint64_t n) {
    if (!d->view_count || !n || off >= d->vram_bytes)
        return 0;
    if (n > d->vram_bytes - off)
        n = d->vram_bytes - off;
    for (size_t g = off / GRANULE, last = (off + n - 1) / GRANULE; g <= last; g++) {
        uint8_t st = d->view_state[g];
        if (!st)
            continue;
        if (d->config.vram_protect(d->config.map_opaque, (uint64_t)g * GRANULE, GRANULE, 0)) {
            failed(d, "CPU view protection");
            return -1;
        }
        d->view_state[g] = 0;
        d->view_count--;
        if (st != 2)
            continue;
        view_copy(d, g, 0, 1);
        d->vram_writes++;
        d->stats.guard_groups++;
        if (pt_r2_io_before_physical(d->io, 0, (uint64_t)g * GRANULE, GRANULE, 1) != PT_R2_IO_OK) {
            failed(d, "CPU view write-back");
            return -1;
        }
    }
    return 0;
}
/* Before CPU, 2D, fetch or scanout access to VRAM bytes the GPU may own: the executor writes its results back.
 * 0 = VRAM is current. A failure is never returned as clean data. */
static int own_check(PtRadeon *d, uint64_t off, uint64_t n, int write) {
    if (view_sync(d, off, n))
        return -1;
    if (write)
        d->vram_writes++;
    if (!exec_ops.materialize || !n)
        return 0;
    if (!exec_ops.materialize(d->exec, d, off, off + n, write))
        return 0;
    d->stats.materialize_failures++;
    failed(d, "GPU result export");
    return -1;
}
/* How published frames get their pixel memory (Metal buffers in the product, malloc otherwise). */
void optics_frontend_set_frame_storage(const OpticsFrameStorage *s) {
    storage = s ? *s : (OpticsFrameStorage){0};
}
static OpticsCpuFault cpu_fault; /* HVF route for guarded VRAM faults (cpu_guard.c in the product library) */
void optics_frontend_set_cpu_fault(OpticsCpuFault f) {
    cpu_fault = f;
}
/* The device's VRAM and GART page tracker, for the executor. */
PtR2Io *optics_frontend_io(PtRadeon *d) {
    return d ? d->io : NULL;
}
/* io -> guard groups -> stage-2. Guest RAM is never guarded by this device: such a request fails (io fails closed).
 * Unmapped VRAM needs no protection (every CPU access traps through own_check). */
static int guard_apply(void *ctx, int ram, uint64_t group, size_t granule, PtR2IoGuard mode) {
    PtRadeon *d = ctx;
    if (ram)
        return 0;
    (void)granule; /* the view's own protection covers every guard: a granule the device uses is closed to the CPU */
    if (d->direct && mode != PT_R2_IO_OPEN && group < d->vram_bytes &&
        d->view_state[group / GRANULE]) { /* a user that did not sync */
        size_t g = group / GRANULE;
        if (d->config.vram_protect(d->config.map_opaque, (uint64_t)g * GRANULE, GRANULE, 0))
            return 0;
        if (d->view_state[g] == 2) {
            view_copy(d, g, 0, 1);
            d->vram_writes++;
        }
        d->view_state[g] = 0;
        d->view_count--;
        d->stats.guard_emulated++;
    }
    return 1;
}
/* The CPU's bytes in VRAM [off, off+n) come back from its view (view_sync). */
int optics_frontend_cpu_sync(PtRadeon *d, uint64_t off, uint64_t n) {
    return d ? view_sync(d, off, n) : -1;
}
/* The CPU's stage-2 fault on the view (cpu_guard.c): GPU results exported (a write also drops GPU copies), the granule
 * converted to CPU order and opened - read-only for a read - and the access runs again. 1 = opened, re-run; 2 = it
 * was open for this access already, nothing to grant (re-run: cpu_guard.c counts these); -1 = fatal. */
int optics_frontend_cpu_grant(PtRadeon *d, uint64_t off, int write) {
    if (!d || off >= d->vram_bytes)
        return -1;
    enter(d);
    size_t g = off / GRANULE;
    uint64_t lo = (uint64_t)g * GRANULE;
    uint8_t st = d->direct ? d->view_state[g] : 0;
    int r = 2;
    if (!d->direct)
        r = -1;
    else if (st != 2 && (st != 1 || write)) {
        r = 1;
        if (own_check(d, lo, GRANULE, write))
            r = -1; /* also takes a read copy back first (1 -> 0) */
        else {
            view_copy(d, g, 1, write); /* a granule opened for writing round-trips with the write lanes */
            if (d->config.vram_protect(d->config.map_opaque, lo, GRANULE, write ? 3u : 1u))
                r = -1;
            else {
                d->view_count++;
                d->view_state[g] = (uint8_t)(write ? 2 : 1);
                d->stats.guard_faults++;
            }
        }
    }
    leave(d);
    return r;
}
static void io_written(void *ctx, int ram, uint64_t physical, size_t n) { /* bytes written by an export */
    PtRadeon *d = ctx;
    if (ram) {
        if (d->config.ram_written)
            d->config.ram_written(d->config.map_opaque, physical, n);
    } else
        d->vram_writes++;
}
/* Withdraws the CPU view: VRAM accesses trap again. */
static void view_unmap(PtRadeon *d) {
    d->config.vram_guard(d->config.map_opaque, NULL, NULL);
    d->config.direct_map(d->config.map_opaque, NULL, 0, 0);
    d->direct = 0;
}
/* Fast VRAM: the guest maps the CPU view of the framebuffer's aperture (fb_ap) whenever the board offers the mapping,
 * the protection and the fault route (diagnostic switch OPTICS_DIRECT_VRAM=0: every access traps). Lanes, SURFACE regions
 * and the CP thread need no exception: the view is in the CPU's byte order and the device lock covers the fault route. Only the opt-in render-owner path
 * and OPTICS_DEPTH_IO=2 keep every access trapped. Mapped all closed. */
static void direct_update(PtRadeon *d) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("OPTICS_DIRECT_VRAM");
        on = !v || atoi(v) != 0;
    }
    static int trapped = -1;
    if (trapped < 0) {
        const char *split = getenv("OPTICS_RENDER_OWNER"), *depth = getenv("OPTICS_DEPTH_IO");
        trapped = (split && atoi(split) != 0) || (depth && atoi(depth) == 2);
    } /* OPTICS_DEPTH_IO=2: depth I/O with every access trapped (diagnostic) */
    int want = on && !trapped && cpu_fault && d->config.direct_map && d->config.vram_protect && d->config.vram_guard;
    if (want == d->direct)
        return;
    d->stats.direct_switches++;
    if (want) {
        if (!d->view) {
            uint8_t *v = mmap(NULL, d->vram_bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            uint8_t *st = calloc(d->vram_bytes / GRANULE, 1);
            if (v == MAP_FAILED || !st) {
                if (v != MAP_FAILED)
                    munmap(v, d->vram_bytes);
                free(st);
                fprintf(stderr, "optics-frontend: no memory for the CPU view, VRAM accesses trap\n");
                return;
            }
            d->view = v;
            d->view_state = st;
        }
        d->config.direct_map(d->config.map_opaque, d->view, d->vram_bytes, 2 + (int)d->fb_ap);
        if (d->config.vram_protect(d->config.map_opaque, 0, d->vram_bytes, 0)) {
            d->config.direct_map(d->config.map_opaque, NULL, 0, 0);
            fprintf(stderr, "optics-frontend: CPU view: protection failed, VRAM accesses trap\n");
            return;
        }
        d->config.vram_guard(d->config.map_opaque, cpu_fault, d);
        d->direct = 1;
        static unsigned shown;
        if (shown++ < 4)
            fprintf(stderr, "optics-frontend: fast VRAM: the CPU view of aperture %u is mapped\n", d->fb_ap);
        return;
    }
    view_sync(d, 0, d->vram_bytes);
    view_unmap(d);
}
/* CPU owner: the VRAM BAR moved (the board withdraws its mapping): the CPU's bytes come back, the view is mapped anew. */
void pt_radeon_remap(PtRadeon *d) {
    if (!d)
        return;
    enter(d);
    if (d->direct) {
        view_sync(d, 0, d->vram_bytes);
        view_unmap(d);
        direct_update(d);
    }
    leave(d);
}

/* Loads a little-endian word. */
static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
/* Stores a little-endian word. */
static void wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
/* One development line on stderr, at most LOG_LIMIT of them. */
static void note(PtRadeon *d, const char *fmt, uint32_t a, uint32_t b) {
    if (d->logged++ < LOG_LIMIT) {
        fprintf(stderr, "optics-frontend: ");
        fprintf(stderr, fmt, a, b);
        fputc('\n', stderr);
    }
}

/* ---- Memory controller: GPU address -> host bytes. FB first, then PCI GART, then AGP via the UniNorth GATT. ---- */
static int window(uint32_t location, uint64_t *base, uint64_t *length) {
    return optics_r300_memory_window(location, base, length);
}
/* Guest RAM at a physical address, or NULL when [pa, pa+n) is not all RAM. */
static uint8_t *ram_at(PtRadeon *d, uint64_t pa, size_t n) {
    PtRam r = d->config.ram;
    return pa <= r.size && n <= r.size - pa ? r.bytes + pa : NULL;
}
/* Translates a GPU address to guest memory: inside the frame-buffer window it is VRAM, inside the AGP window it
 * goes through the GART table to guest RAM. */
static int translate(PtRadeon *d, uint64_t gpu, Span *s) {
    uint64_t base, len;
    if (window(d->reg[MC_FB_LOCATION / 4], &base, &len) && gpu >= base && gpu - base < len) {
        uint64_t off = gpu - base;
        if (off >= d->vram_bytes)
            return 0;
        *s = (Span){d->vram + off, (size_t)(len - off < d->vram_bytes - off ? len - off : d->vram_bytes - off), 0};
        return 1;
    }
    uint32_t lo = d->reg[AIC_LO_ADDR / 4], hi = d->reg[AIC_HI_ADDR / 4];
    if ((d->reg[AIC_CNTL / 4] & 1) && gpu >= lo && gpu <= hi) {
        /* Mac OS X 10.1's ATIRadeon keeps its sequence numbers' page there: AIC_PT_BASE 0x003eb000, a window of one
         * page at 0x06000000 (b6-013a D). With the table taken from 0x0ab0 - 0 on that card - the numbers went to
         * the page that physical address 0 named, and every wait for one ran out its 20 million turns. */
        const uint8_t *e =
                ram_at(d, (uint64_t)d->reg[(d->r100 ? AIC_PT_BASE : PCIGART_PT_BASE) / 4] + ((gpu - lo) >> 12) * 4, 4);
        if (!e)
            return 0;
        uint64_t pa = (rd32le(e) & ~0xfffu) | (gpu & 0xfff);
        uint8_t *p = ram_at(d, pa, 1);
        if (!p)
            return 0;
        *s = (Span){
                p,
                (size_t)((uint64_t)hi - gpu + 1 < 4096 - (gpu & 0xfff) ? (uint64_t)hi - gpu + 1 : 4096 - (gpu & 0xfff)),
                1};
        return 1;
    }
    if (window(d->reg[MC_AGP_LOCATION / 4], &base, &len) && gpu >= base && gpu - base < len) {
        uint64_t bus = gpu - base + d->reg[AGP_BASE / 4], aperture = d->agp.aperture;
        if (bus < aperture)
            return 0;
        const uint8_t *e = ram_at(d, (uint64_t)(d->agp.gart & ~0xfffu) + ((bus - aperture) >> 12) * 4, 4);
        if (!e)
            return 0;
        uint32_t entry = rd32le(e);
        if (!(entry & 1))
            return 0;
        uint64_t pa = (entry & ~0xfffu) | (bus & 0xfff);
        uint8_t *p = ram_at(d, pa, 1);
        if (!p)
            return 0;
        *s = (Span){p, (size_t)(len - (gpu - base) < 4096 - (bus & 0xfff) ? len - (gpu - base) : 4096 - (bus & 0xfff)),
                    1};
        return 1;
    }
    return 0;
}
/* Copy across page/window boundaries; lane_xor 0 raw, 2 swap16, 3 swap32 applied per aligned unit by the caller. */
static int gpu_copy(PtRadeon *d, uint64_t gpu, void *buf, size_t n, int write) {
    if ((!buf && n) || n > UINT64_MAX - gpu)
        return 0;
    /* A missing later page/window must not leave a partial device write. */
    if (write)
        for (size_t done = 0; done < n;) {
            Span span;
            if (!translate(d, gpu + done, &span) || !span.n) {
                d->stats.translate_faults++;
                d->stats.last_fault_address = (uint32_t)(gpu + done);
                return 0;
            }
            size_t part = span.n < n - done ? span.n : n - done;
            done += part;
        }
    uint8_t *b = buf;
    while (n) {
        Span s;
        if (!translate(d, gpu, &s)) {
            d->stats.translate_faults++;
            d->stats.last_fault_address = (uint32_t)gpu;
            return 0;
        }
        size_t k = s.n < n ? s.n : n;
        if (!s.ram && (d->in_executor ? view_sync(d, (uint64_t)(s.p - d->vram), k)
                                      : own_check(d, (uint64_t)(s.p - d->vram), k, write)))
            return 0;
        if (write)
            memcpy(s.p, b, k);
        else
            memcpy(b, s.p, k);
        /* A device write to guest RAM: the CPU owner's reservation/coherence protocol hears about it. */
        if (write && s.ram && d->config.ram_written)
            d->config.ram_written(d->config.map_opaque, (uint64_t)(s.p - d->config.ram.bytes), k);
        gpu += k;
        b += k;
        n -= k;
    }
    return 1;
}
static void cp_swap(const PtRadeon *d, uint8_t *p, size_t n) {
    optics_unswap(d->reg[CP_RB_CNTL / 4] >> 16 & 3, p, n);
} /* CP_RB_CNTL BUF_SWAP: 0 none, 1 16-bit, 2 32-bit */
/* Device write into guest RAM through the GPU address space (little-endian dword, as the CP writes it). */
static OpticsWritebackHook wb_hook;
static void *wb_opaque;
void optics_frontend_set_writeback_hook(OpticsWritebackHook h, void *opaque) {
    wb_hook = h;
    wb_opaque = opaque;
}
/* Writes a word into GPU memory as the CP does (RPTR, scratch, fences), after its earlier writes, and tells the
 * write-back hook. */
static void writeback(PtRadeon *d, uint32_t gpu, uint32_t value) {
    /* A CP thread's earlier device writes become visible to a guest polling this value in RAM no later than it. */
    atomic_thread_fence(memory_order_release);
    uint8_t b[4];
    wr32le(b, value);
    Span s;
    if (!gpu_copy(d, gpu, b, 4, 1))
        return;
    d->stats.writebacks++;
    if (wb_hook && translate(d, gpu, &s))
        wb_hook(wb_opaque, s.ram ? (uint64_t)(s.p - d->config.ram.bytes) : UINT64_MAX, value);
}

/* Reads GPU memory (VRAM, PCI GART or AGP) with GPU results exported first. 0: an address is not mapped. */
int optics_frontend_gpu_read(PtRadeon *d, uint64_t gpu, void *buf, size_t n) {
    return gpu_copy(d, gpu, buf, n, 0);
}
/* Writes GPU memory; nothing is written unless every page of it is mapped. 0: not written. */
int optics_frontend_gpu_write(PtRadeon *d, uint64_t gpu, const void *buf, size_t n) {
    return gpu_copy(d, gpu, (void *)buf, n, 1);
}
/* CPU aperture byte lanes: 32-bit swap XORs the byte address with 3, 16-bit swap with 1. */
static unsigned aperture_xor(const PtRadeon *d, int ap1) {
    /* A fixed Classic framebuffer still needs its depth's lanes after an ATI reset. */
    if (!ap1 && d->classic_bytes)
        return d->classic_bytes - 1;
    if (!d->surface_written)
        return ap1 ? 0 : d->boot_swap;
    /* A 16-bit display through aperture 1 keeps the swap pt_radeon_display_mode gave it: Tiger's driver then writes
     * SURFACE_CNTL 0x00200001 (aperture 1 linear), which left the CPU's pixels big-endian beside the little-endian ones
     * its GPU composites (Age of Empires' intro movie in Classic: black as dark green, colours in noise). */
    if (ap1 && d->fb_ap == 1 &&
        ((d->reg[CRTC_GEN_CNTL / 4] >> 8 & 7) == 3 || (d->reg[CRTC_GEN_CNTL / 4] >> 8 & 7) == 4))
        return 1;
    uint32_t s = d->reg[SURFACE_CNTL / 4] >> (ap1 ? 22 : 20) & 3;
    return s & 2 ? 3 : s & 1 ? 1 : 0;
}

/* SURFACE0..7 regions (LOWER_BOUND 0x0b04+16n and UPPER_BOUND 0x0b08+16n, inclusive VRAM offsets; INFO
 * 0x0b0c+16n): a CPU aperture access inside a region takes the region's AP0/AP1 swap (INFO bits 20/21, 22/23), not
 * SURFACE_CNTL's NONSURF one. Tiger's driver programs no-swap regions around its uploads; Doom 3's vertex arrays
 * in VRAM came out byte-swapped without this. The region's tiling translation is not modelled: VRAM stays linear for the
 * CPU and the GPU alike. */
static int cpu_region(const PtRadeon *d, uint32_t off) {
    for (int i = 0; i < 8; i++) {
        uint32_t lo = d->reg[(0x0b04 + 16 * i) / 4], hi = d->reg[(0x0b08 + 16 * i) / 4];
        if (hi > lo && off >= lo && off <= hi)
            return i;
    }
    return -1;
}
/* The byte-lane XOR for a CPU access (wr: a write) at VRAM offset off: its SURFACE region's swap, else the aperture's. */
static unsigned cpu_xor(const PtRadeon *d, int ap1, uint32_t off, int wr) {
    int i = cpu_region(d, off);
    if (i < 0)
        return aperture_xor(d, ap1);
    /* A Radeon 9000's CPU reads take aperture 0's swap from INFO bits 23:22 and aperture 1's from 21:20, the other way
     * round from SURFACE_CNTL: Tiger's RV250 driver reads its colour targets back (glReadPixels) through aperture 0
     * inside a region with INFO 0x00800000 and expects big-endian ARGB words (u398, u399; u758zzt2: 0 of 96 gl-features
     * cases with SURFACE_CNTL's order). Its CPU writes keep SURFACE_CNTL's order: Mac OS 9's ATI QuickTime path writes
     * 2vuy frames through aperture 0 into a region with INFO 0x00410020 and needs them raw (u758zzt0: luma and chroma
     * exchanged with 23:22). Measured on aperture 0 only. The R300 keeps the SURFACE_CNTL order both ways. A Radeon
     * 7500's (R100) take aperture 0's from 23:22 both ways: Mac OS X 10.1's ATIRadeon draws into a region after the
     * screen (INFO 0x00830000) through aperture 0 and blits it onto the screen; in SURFACE_CNTL's order or the 9000's,
     * the desktop came out violet - R and G exchanged, blue full (b6-029b R0/R2; 23:22 both ways, R1: Aqua's colours). */
    unsigned shift = d->r100 ? (ap1 ? 20 : 22) : (ap1 != 0) != (d->r200 != NULL && !wr) ? 22 : 20;
    uint32_t s = d->reg[(0x0b0c + 16 * i) / 4] >> shift & 3;
    return s & 2 ? 3 : s & 1 ? 1 : 0;
}

/* ---- Scanout ---- */
static unsigned crtc_bpp(uint32_t gen) {
    switch (gen >> 8 & 7) {
    case 2:
        return 8;
    case 3:
    case 4:
        return 16;
    case 5:
        return 24;
    case 6:
        return 32;
    default:
        return 0;
    }
}
/* Where the screen starts in VRAM, in the boot mode and every mode the display NDRV sets: 0x8000, where Ptolemy's Open
 * Firmware display (ptolemy-radeon.fs, pmd-fb-offset) puts "address" and frame-buffer-adr, so Open Firmware's console,
 * BootX, the kernel's boot and shutdown screens, the installers and Mac OS 9 draw there too (b6-c178: until then the
 * fork's vga_config_cb never loaded that FCode, u559). Not 0: Mac OS X 10.2's ATIRadeon8500 (set_display_mode_and_vram,
 * disassembled in u495) takes a CRTC_OFFSET equal to the one it last programmed itself (0 at start) for its own buffer,
 * keeps a screen of 0 bytes and puts window surfaces over the picture. PT_SCREEN_AT (development) moves it. */
static uint32_t screen_at(void) {
    static long at = -1;
    if (at < 0) {
        const char *v = getenv("PT_SCREEN_AT");
        at = v ? (long)(strtoul(v, NULL, 0) & 0xfffff000u) : 0x8000;
    }
    return (uint32_t)at;
}
#define SCREEN_AT screen_at()
/* Boot display mode: linear at SCREEN_AT (pitch_pixels 0 = tight). The host sets it for Ptolemy's Open Firmware display
 * (ptolemy-radeon.fs ABI 1: XRGB32, CPU view big-endian through aperture 0, GPU storage native ARGB8888) at create and
 * reset; Bochs VBE register writes set it again through vbe_mode. */
static void boot_mode(PtRadeon *d, unsigned w, unsigned h, unsigned bpp, unsigned pitch_pixels) {
    view_sync(d, 0, d->vram_bytes); /* the swap below changes */
    unsigned format = bpp == 8 ? 2 : bpp == 15 ? 3 : bpp == 16 ? 4 : bpp == 24 ? 5 : 6;
    d->reg[CRTC_GEN_CNTL / 4] = (1u << 25) | (1u << 24) | (format << 8); /* CRTC_EN, CRTC_EXT_DISP_EN, pixel width */
    d->reg[CRTC_H_TOTAL_DISP / 4] = ((w / 8) - 1) << 16;
    d->reg[CRTC_V_TOTAL_DISP / 4] = (h - 1) << 16;
    if (!pitch_pixels)
        pitch_pixels = w;
    d->reg[CRTC_PITCH / 4] = (pitch_pixels + 7) / 8;
    d->reg[CRTC_OFFSET / 4] = SCREEN_AT;
    /* Boot console programs the aperture swap for its depth, as Apple's ATI FCode does before drawing; the driver later
     * writes the same setting. Without it, boot pixels would be in the wrong byte order for the native scanout. */
    d->boot_swap = bpp == 32 ? 3 : bpp == 16 || bpp == 15 ? 1 : 0;
    d->surface_written = 0; /* in effect until the driver writes SURFACE_CNTL */
    /* The register holds the same setting, as it does after the card's own firmware: a driver that reads it, changes
     * another bit and writes it back keeps the swap. Panther's ATIRadeon9700 does that (setup_R300_internal_space
     * clears SURF_TRANSLATION_DIS); reading 0 here, it wrote 0, and the scanout turned big-endian under little-endian
     * pixels: grey as yellow. */
    d->reg[SURFACE_CNTL / 4] = (d->reg[SURFACE_CNTL / 4] & ~(3u << 20)) | (bpp == 32 ? 2u : d->boot_swap) << 20;
    if (d->direct && d->fb_ap)
        view_unmap(d);
    d->fb_ap = d->classic_bytes = 0;
    direct_update(d);
}
/* Bochs VBE: an enabled mode with a size becomes the boot display mode. */
static void vbe_mode(PtRadeon *d) {
    if ((d->vbe[4] & 1) && d->vbe[1] && d->vbe[2])
        boot_mode(d, d->vbe[1], d->vbe[2], d->vbe[3], d->vbe[6]);
}
/* The display NDRV's mode switch and colour table (guest/ndrv/display.c, hypercall ops 3 and 4). The CRTC
 * gets what a driver programs for the mode: geometry, pixel width (8 indexed, 16 = 1555 as Mac OS uses it, 32), rows
 * of whole 256 bytes (Tiger's ATI driver draws with that pitch: 16 bits at 1472 wide is 1536 pixels; with 64-pixel rows
 * Age of Empires' intro was sheared 64 pixels a row), scanout at SCREEN_AT. The framebuffer's aperture gets the
 * byte swap of the depth, so CPU pixels land in the order the scanout reads: aperture 0 for 32 bits, aperture 1 for 8 and
 * 16, which Tiger's driver leaves linear (fb_ap); *fb_offset is its offset in the BAR, the base the NDRV reports.
 * depth | 0x100: every depth in aperture 0, with that depth's swap - for the NDRV under Mac OS X 10.0/10.1, whose
 * IONDRVFramebuffer takes the reported base as a kernel address (pmap_extract) and found aperture 1's physical address
 * mapped onto aperture 0: 16-bit pixels went through the 32-bit swap, every two exchanged (u758zzqz). */
int pt_radeon_display_mode(PtRadeon *d, unsigned w, unsigned h, unsigned depth, uint32_t *fb_offset) {
    unsigned one = depth >> 8 & 1;
    depth &= 0xff;
    if (!d || (depth != 8 && depth != 16 && depth != 32))
        return EINVAL;
    const char *driver = getenv("PT_DISPLAY_NDRV"), *fixed = getenv("PT_OS9_FIXED_FB");
    int keep = driver && !strcmp(driver, "classic") && fixed && !strcmp(fixed, "1") && d->r200 && !d->r100;
    if (keep)
        one = 1; /* open9 measures both addresses, so vpBaseOffset will be zero. */
    unsigned pitch = depth == 32 && w == d->config.width && h == d->config.height
                             ? w
                             : (w * (depth / 8) + 255) / 256 * 256 / (depth / 8); /* the boot mode keeps its pitch */
    if (w < 320 || w > 4096 || w % 8 || h < 200 || h > 4096 ||
        SCREEN_AT + (uint64_t)pitch * (depth / 8) * h > d->vram_bytes)
        return EINVAL;
    enter(d);
    if (view_sync(d, 0, d->vram_bytes)) {
        leave(d);
        return EIO;
    } /* the CPU's bytes did not come back: no new lanes or mode */
    d->reg[CRTC_GEN_CNTL / 4] = (d->reg[CRTC_GEN_CNTL / 4] & ~(7u << 8)) | (1u << 25) | (1u << 24) |
                                ((depth == 8    ? 2u
                                  : depth == 16 ? 3u
                                                : 6u)
                                 << 8);
    d->reg[CRTC_H_TOTAL_DISP / 4] = ((w / 8) - 1) << 16;
    d->reg[CRTC_V_TOTAL_DISP / 4] = (h - 1) << 16;
    d->reg[CRTC_PITCH / 4] = pitch / 8;
    d->reg[CRTC_OFFSET / 4] = SCREEN_AT;
    unsigned ap = depth != 32 && !one, at = ap ? 22 : 20; /* 8 and 16 bits through aperture 1 (fb_ap), unless one */
    d->reg[SURFACE_CNTL / 4] = (d->reg[SURFACE_CNTL / 4] & ~(3u << at)) | (depth == 32   ? 2u
                                                                           : depth == 16 ? 1u
                                                                                         : 0u)
                                                                                  << at;
    d->surface_written = 1;
    if (d->direct && d->fb_ap != ap)
        view_unmap(d);
    d->fb_ap = ap;
    d->classic_bytes = keep && depth != 32 ? depth / 8 : 0;
    direct_update(d);
    leave(d);
    if (fb_offset)
        *fb_offset = (ap ? (uint32_t)d->vram_bytes : 0) + SCREEN_AT;
    static unsigned shown;
    if (shown++ < 32)
        fprintf(stderr, "optics-frontend: display mode %ux%u, %u bits, pitch %u, AP%u fixed %d\n", w, h, depth,
                pitch, ap, keep);
    return 0;
}
int pt_radeon_palette(PtRadeon *d, unsigned start, unsigned count, const uint32_t *rgb) { /* rgb: 0x00RRGGBB */
    if (!d || !rgb || start > 255 || count > 256 - start)
        return EINVAL;
    enter(d);
    for (unsigned i = 0; i < count; i++) {
        uint8_t *p = d->dac[start + i];
        p[0] = (uint8_t)(rgb[i] >> 16);
        p[1] = (uint8_t)(rgb[i] >> 8);
        p[2] = (uint8_t)rgb[i];
        p[3] = 255;
    }
    d->vram_writes++;
    leave(d);
    return 0; /* a new colour table republishes the frame */
}
/* The scanout the CRTC shows: size, bits, pitch in bytes and VRAM offset from its registers. 0: off or outside
 * VRAM. */
static int scanout_mode(const PtRadeon *d, uint32_t *w, uint32_t *h, uint32_t *bpp, uint32_t *line, uint32_t *offset) {
    uint32_t gen = d->reg[CRTC_GEN_CNTL / 4];
    *bpp = crtc_bpp(gen);
    if (!(gen & (1u << 25)) || !*bpp)
        return 0; /* VRAM holds GPU-native bytes; the frame says which order */
    *w = ((d->reg[CRTC_H_TOTAL_DISP / 4] >> 16 & 0x1ff) + 1) * 8;
    *h = (d->reg[CRTC_V_TOTAL_DISP / 4] >> 16 & 0xfff) + 1;
    *line = (d->reg[CRTC_PITCH / 4] & 0x7ff) * 8 * (*bpp / 8);
    *offset = d->reg[CRTC_OFFSET / 4] & 0x7ffffff;
    return *line && (uint64_t)*w * (*bpp / 8) <= *line && (uint64_t)*offset + (uint64_t)*line * (*h) <= d->vram_bytes;
}

/* ---- 2D engine: memory-to-memory copy and solid fill, CPU reference execution on VRAM/GART bytes. ---- */
static unsigned dst_bytes(unsigned datatype) {
    return datatype == 2 || datatype == 7 ? 1 : datatype == 3 || datatype == 4 ? 2 : datatype == 6 ? 4 : 0;
}
static int strict(void);
/* OPTICS_2D_CONTRACT=1 (development): the 2D engine checks its operands against the acceleration guide's contract. */
static int exact_2d(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("OPTICS_2D_CONTRACT");
        on = v && atoi(v) != 0;
    }
    return on;
}
/* A 2D operation that was not executed: counted, written to the register log; with OPTICS_STRICT the device fails. */
static void blit_refused(PtRadeon *d, const char *reason) {
    d->stats.blits_refused++;
    d->stats.last_refused_gmc = d->reg[DP_GUI_MASTER_CNTL / 4];
    {
        FILE *f = reg_log(0);
        if (f)
            fprintf(f, "2D refused (%s) gmc %08x hw %08x dp_cntl %08x\n", reason, d->reg[DP_GUI_MASTER_CNTL / 4],
                    d->reg[DST_HEIGHT_WIDTH / 4], d->reg[0x16c0 / 4]);
    }
    if (strict())
        failed(d, reason);
}
/* OPTICS_DIAG=1 (development): is the linear VRAM of this model exact? VRAM is linear here for the CPU, the 2D engine
 * and the 3D engine alike, which is exact while whoever writes a surface and whoever reads it name the same tiling: the
 * card's permutation of the bytes is then seen by no one. A surface written with one tiling and read with another is
 * where a real tile layout would be needed. tiling: bit 0 macro, bit 1 micro.
 * Writers, by the surface's first 4 KiB page of VRAM (the last one wins): a draw's colour target (RB3D_COLORPITCH0 bit
 * 16, bits 18:17), the 2D engine's destination, and the CPU through a SURFACE region (INFO bits 16, 17; every page of
 * the region that no GPU write claimed). Readers: a texture (TX_OFFSET bit 2, bits 4:3), a 2D source, and a SURFACE
 * region opened over a surface the GPU wrote. The 2D engine's tiling is what the driver named last: PITCH_OFFSET bits
 * 30, 31, or DST_TILE 0x1700 / SRC_TILE 0x1704, which Apple's drivers write beside DST/SRC_OFFSET and _PITCH (the
 * kext's ATIR300Surface::write_2dblit_cmds_for_copy_buffer_using_DMA, the GL driver's texture upload; SRC_TILE is 0
 * or 1 there, so a source named through it compares as tiled or not). Unverified: that DST_TILE's two low bits are
 * macro and micro in this order.
 * A page nobody is seen writing holds the CPU's bytes from outside every region - linear on a real card too, so a
 * tiled read of it is a difference. The CPU's direct writes are not seen (no trap): a page keeps a stale writer after
 * its memory was reused, so a difference is a place to look at, not a verdict.
 * The first sixteen differences are printed; all are counted (frontend.h, the exit statistics). */
enum {
    DIAG_NOBODY,
    DIAG_DRAW,
    DIAG_2D,
    DIAG_HOST,
    DIAG_CPU,
    DIAG_WRITERS,
    DIAG_BOOL = 4 /* with a reader's tiling: tiled or not is all it names */
};
static const char *const diag_by[DIAG_WRITERS] = {"nobody seen", "a draw", "the 2D engine", "2D host data",
                                                  "the CPU in a SURFACE region"};
static uint8_t diag_page[1 << 16]; /* per 4 KiB page of VRAM (256 MiB): writer << 2 | tiling */
static uint8_t diag_dst, diag_src; /* the 2D engine's tiling as named last (diag_src: DIAG_BOOL through SRC_TILE) */
static int diag_on(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("OPTICS_DIAG") && atoi(getenv("OPTICS_DIAG"));
    return on;
}
/* OPTICS_DIAG: records a writer's tiling for a 4 KiB page of VRAM, or compares a reader's with it. */
static void surface_use(PtRadeon *d, uint64_t off, unsigned tiling, unsigned writer, const char *who) {
    static unsigned printed;
    if (off >> 12 >= sizeof diag_page)
        return;
    uint8_t *s = &diag_page[off >> 12];
    unsigned was = *s >> 2;
    if (writer && (writer != DIAG_CPU || was == DIAG_NOBODY || was == DIAG_CPU)) {
        *s = (uint8_t)(writer << 2 | (tiling & 3));
        return;
    }
    d->stats.diag_reads[was]++;
    if ((tiling & DIAG_BOOL) ? ((*s & 3) != 0) != ((tiling & 3) != 0) : (*s & 3u) != (tiling & 3)) {
        d->stats.diag_differs[was]++;
        if (printed++ < 16)
            fprintf(stderr, "optics-diag: %s at VRAM %#llx names tiling %u%s, last written by %s with %u\n", who,
                    (unsigned long long)off, tiling & 3, (tiling & DIAG_BOOL) ? " (tiled or not)" : "", diag_by[was],
                    *s & 3u);
    }
}
/* OPTICS_DIAG for a GPU address: surface_use in VRAM; in GART only counts tiled reads. */
static void surface_gpu(PtRadeon *d, uint32_t gpu, unsigned tiling, unsigned writer, const char *who) {
    uint64_t off;
    if (!diag_on())
        return;
    if (optics_frontend_vram_offset(d, gpu, &off))
        surface_use(d, off, tiling, writer, who);
    else if (!writer) /* GART: the driver's own memory, no tiling expected */
        d->stats.diag_gart_tiled += (tiling & 3) != 0;
}
static void diag_write(PtRadeon *d, uint32_t a, uint32_t v) { /* a register write, before the value is stored */
    if (a == DST_PITCH_OFFSET)
        diag_dst = (uint8_t)(v >> 30);
    else if (a == 0x1700)
        diag_dst = v & 3;
    else if (a == SRC_PITCH_OFFSET)
        diag_src = (uint8_t)(v >> 30);
    else if (a == 0x1704)
        diag_src = (uint8_t)(DIAG_BOOL | (v & 3));
    else if (a >= 0x0b0c && a < 0x0b8c && (a - 0x0b0c) % 16 == 0) { /* SURFACE INFO, written after the bounds */
        uint32_t lo = d->reg[(a - 8) / 4], hi = d->reg[(a - 4) / 4];
        if (hi <= lo)
            return;
        surface_use(d, lo, v >> 16, DIAG_CPU, "a SURFACE region");
        for (uint64_t p = (lo >> 12) + 1; p <= hi >> 12 && p < sizeof diag_page; p++)
            if (diag_page[p] >> 2 == DIAG_NOBODY || diag_page[p] >> 2 == DIAG_CPU)
                diag_page[p] = (uint8_t)(DIAG_CPU << 2 | (v >> 16 & 3));
    }
}
/* The register-driven 2D operations blit() does not implement itself - the other raster operations, pattern brushes,
 * clipping, colour compare, write masks - run in the reference engine (gui2d.c) on a private copy of the two
 * rectangles moved to the origin, with the clip rectangles and the brush phase moved with them. Returns 0 when the
 * reference engine refuses too (nothing is written then).
 * ponytail: the source is a snapshot, so an overlapping copy behaves as a move whatever DP_CNTL says; host-data
 * sources and byte swaps stay with blit(). CP rectangles (9Bh, 92h: QuickDraw's CopyBits modes other than srcCopy on
 * Mac OS 9, c241) come here already cut to their clip, their corner the top left. Track DP_CNTL per pixel if a guest relies on a smear. */
static int blit_reference(PtRadeon *d, uint32_t gmc, unsigned bpp, uint32_t w, uint32_t h, uint32_t dx, uint32_t dy,
                          uint32_t sx, uint32_t sy, uint32_t doff, uint32_t dpitch, uint32_t soff, uint32_t spitch,
                          uint32_t def, int cp_rectangle) {
    PtGui2d g = d->g2d;
    PtGui2dRect dirty;
    /* The source is read only when the operation uses it, as gui2d.c decides: Mac OS 9's ATI Accelerator fills
     * (PATCOPY, solid brush) under a write mask with DP_SRC_SOURCE left at memory and SRC_OFFSET outside every
     * aperture (0x12220020, pitch 0) - 84 such fills refused in MacBench's Publishing Graphics, u758zzk6. */
    uint32_t rop = gmc >> 16 & 0xff, select = g.cmp >> 24 & 3;
    int from_memory = (gmc >> 24 & 7) == 2 && (((rop ^ (rop >> 2)) & 0x33) || ((select == 1 || select == 2) && (g.cmp & 7)));
    size_t row = (size_t)w * bpp, size = row * h;
    if (w > 0x1fff || h > 0x1fff || size > (32u << 20))
        return 0;
    if (!cp_rectangle && exact_2d() && d->direction_written) { /* DP_CNTL names the corner: move to the top left */
        if (!(g.direction & 1)) {
            if (dx + 1 < w || (from_memory && sx + 1 < w))
                return 0;
            dx -= w - 1;
            sx -= from_memory ? w - 1 : 0;
        }
        if (!(g.direction & 2)) {
            if (dy + 1 < h || (from_memory && sy + 1 < h))
                return 0;
            dy -= h - 1;
            sy -= from_memory ? h - 1 : 0;
        }
    }
    uint8_t *m = calloc(2, size);
    if (!m)
        return 0;
    int left = (int)(g.clip_tl & 0x3fff) - (int)dx, top = (int)(g.clip_tl >> 16 & 0x3fff) - (int)dy,
        right = (int)(g.clip_br & 0x3fff) - (int)dx, bottom = (int)(g.clip_br >> 16 & 0x3fff) - (int)dy,
        src_right = (int)(g.src_br & 0x3fff) - (int)sx, src_bottom = (int)(g.src_br >> 16 & 0x3fff) - (int)sy;
#define INSIDE(v, limit) ((uint32_t)((v) < 0 ? 0 : (v) > (int)(limit) ? (int)(limit) : (v)))
    g.clip_tl = INSIDE(top, h) << 16 | INSIDE(left, w);
    g.clip_br = INSIDE(bottom, h) << 16 | INSIDE(right, w);
    g.src_br = INSIDE(src_bottom, h) << 16 | INSIDE(src_right, w);
#undef INSIDE
    g.brush_xy = ((g.brush_xy + dx) & 7) | (((g.brush_xy >> 8) + dy) & 7) << 8;
    g.dst = (PtGui2dSurface){0, (uint32_t)row, 0};
    g.src = (PtGui2dSurface){(uint32_t)size, (uint32_t)row, 0};
    g.direction = 3;
    g.dst_xy = g.src_xy = 0;
    g.extent = 0;
    if (from_memory)
        surface_gpu(d, soff, (gmc & 1) ? diag_src : def >> 30, 0, "a 2D source");
    surface_gpu(d, doff, (gmc & 2) ? diag_dst : def >> 30, DIAG_2D, "2D destination");
    int ok = 1;
    for (uint32_t y = 0; ok && y < h; y++) {
        ok = gpu_copy(d, (uint64_t)doff + (uint64_t)(dy + y) * dpitch + (uint64_t)dx * bpp, m + y * row, row, 0);
        if (ok && from_memory)
            ok = gpu_copy(d, (uint64_t)soff + (uint64_t)(sy + y) * spitch + (uint64_t)sx * bpp, m + size + y * row,
                          row, 0);
    }
    ok = ok && !pt_gui2d_write(&g, (PtGui2dMemory){m, 2 * size, !exact_2d()}, DST_HEIGHT_WIDTH, h << 16 | w, &dirty);
    for (int y = 0; ok && y < dirty.height; y++) {
        size_t at = (size_t)(dirty.y + y) * row + (size_t)dirty.x * bpp, n = (size_t)dirty.width * bpp;
        ok = gpu_copy(d, (uint64_t)doff + (uint64_t)(dy + dirty.y + y) * dpitch + (uint64_t)(dx + dirty.x) * bpp,
                      m + at, n, 1);
        d->stats.blit_bytes += ok ? n : 0;
    }
    free(m);
    if (ok)
        d->stats.blits++;
    return ok;
}
/* Executes a 2D engine operation (the registers' or a CP rectangle): solid fills, screen-to-screen copies and host-
 * data uploads with raster op, brush, clipping and byte swapping. */
static void blit(PtRadeon *d, int cp_rectangle) {
    uint32_t gmc = d->reg[DP_GUI_MASTER_CNTL / 4], rop = gmc >> 16 & 0xff, src_source = gmc >> 24 & 7,
             brush = gmc >> 4 & 15;
    unsigned bpp = dst_bytes(gmc >> 8 & 15), swap = d->reg[SRC_ENDIAN / 4] & 3;
    uint32_t hw = d->reg[DST_HEIGHT_WIDTH / 4], dyx = d->reg[DST_Y_X / 4], syx = d->reg[SRC_Y_X / 4];
    uint32_t h = hw >> 16 & 0x3fff, w = hw & 0x3fff, dy = dyx >> 16 & 0x3fff, dx = dyx & 0x3fff,
             sy = syx >> 16 & 0x3fff, sx = syx & 0x3fff;
    int encoded = cp_rectangle || exact_2d();
    uint32_t def = d->reg[DEFAULT_PITCH_OFFSET / 4], default_offset = (def & 0x3fffffu) << 10,
             default_pitch = (def >> 22 & 255) * 64;
    uint32_t doff = (gmc & 2) ? d->dst_offset
                    : encoded ? default_offset
                              : def,
             dpitch = (gmc & 2) ? d->dst_pitch
                      : encoded ? default_pitch
                                : d->reg[DEFAULT_PITCH / 4];
    uint32_t soff = (gmc & 1) ? d->src_offset
                    : encoded ? default_offset
                              : def,
             spitch = (gmc & 1) ? d->src_pitch
                      : encoded ? default_pitch
                                : d->reg[DEFAULT_PITCH / 4];
    /* CP BITBLT rectangles are logical video pixels, independent of the host-upload swap latch. */
    if (cp_rectangle)
        swap = 0;
    /* DST_ENDIAN 0x15d0 (same codes) swaps at the bus: applied only where the destination is system memory. Apple's
     * kext reads a window back to the PCI GART with SRC_ENDIAN 0, DST_ENDIAN 2 and sends it up again with SRC_ENDIAN 2;
     * DST_ENDIAN stays 2 through the uploads into VRAM that follow, which come out right. Unapplied, Leopard's System
     * Preferences cross-fades came out lavender (u330: big-endian ARGB sampled as BGRA - R and G swapped, blue full). */
    uint64_t at;
    unsigned dswap = cp_rectangle || optics_frontend_vram_offset(d, doff, &at) ? 0 : d->reg[0x15d0 / 4] & 3;
    /* SRC_ENDIAN swaps at the bus as well: a source in VRAM holds what its writer left there in the card's order (the
     * CPU through the aperture, swapped uploads, 3D targets - whose colour endian is not stored either) and is read as
     * stored. Tiger's RV250 driver flushes its screen from its 3D target (COLOR_ENDIAN 2) with SRC_ENDIAN 2; swapped,
     * the desktop came out with red and green exchanged and blue full (R73). */
    if (src_source == 2 && optics_frontend_vram_offset(d, soff, &at))
        swap = 0;
    /* An operation that does not read its source (a fill: PATCOPY and the like, no source colour compare) has no
     * source byte order either: Mac OS 9's ATI Accelerator fills with SRC_ENDIAN left by an earlier copy and SRC_OFFSET
     * outside every aperture, and the swap kept them from the reference engine (u758zzk2d: 84 refused with b6-c281). */
    uint32_t cmp = d->g2d.cmp, select = cmp >> 24 & 3;
    if (!((rop ^ (rop >> 2)) & 0x33) && !((select == 1 || select == 2) && (cmp & 7)))
        swap = 0;
    /* Host data (DP_SRC_SOURCE 3), colour source: the CPU sends the pixels after DST_HEIGHT_WIDTH through HOST_DATA0-7
     * and HOST_DATA_LAST (hostdata_word). Leopard's window server uploads its 8-bit glyph masks this way (7-11 pixels a
     * side, into a 320-wide atlas); unexecuted, System Preferences showed its text as black boxes. Observed: one
     * stream of pixels, rows not padded, the first pixel in a word's high byte (the glyphs come out only in this order).
     * SRC_ENDIAN does not apply: Leopard's uploads (type-0 packets) never write it and run with whatever the previous
     * copy left, 0 or 2, both in this byte order ("Show All" and the search field were garbled while 2 reversed
     * the bytes). Destination clipping (GMC bit 3): SC_TOP_LEFT/SC_BOTTOM_RIGHT, right and bottom exclusive.
     * 16 bpp: hostdata_word. Unverified at 32 bpp; mono sources (glyph expansion) stay refused. tu-turu-tutu */
    if (src_source == 3 && rop == 0xcc && (gmc >> 12 & 3) == 3 && !(gmc & 4) && bpp && w && h) {
        free(d->hd.row);
        memset(&d->hd, 0, sizeof d->hd);
        if (!(d->hd.row = malloc((size_t)w * bpp))) {
            blit_refused(d, "2D host data allocation failed");
            return;
        }
        surface_gpu(d, doff, (gmc & 2) ? diag_dst : def >> 30, DIAG_HOST, "2D host data");
        d->hd.offset = doff;
        d->hd.pitch = dpitch;
        d->hd.dx = dx;
        d->hd.dy = dy;
        d->hd.w = w;
        d->hd.h = h;
        d->hd.bytes = bpp;
        if (gmc & 8) {
            uint32_t tl = d->reg[SC_TOP_LEFT / 4], br = d->reg[SC_BOTTOM_RIGHT / 4];
            d->hd.clip = 1;
            d->hd.left = tl & 0x3fff;
            d->hd.top = tl >> 16 & 0x3fff;
            d->hd.right = br & 0x3fff;
            d->hd.bottom = br >> 16 & 0x3fff;
        }
        return;
    }
    /* A rectangle without rows or columns draws nothing. Apple's GL driver sends one with every small buffer upload:
     * the full rows first, 0 of them, then the last partial row (the upload beside gldAllocVertexBuffer). Not a
     * refusal: four of them in a Leopard session were its whole count of refused blits. */
    if (!w || !h)
        return;
    /* Destination clipping (GMC bit 3; Tiger's RV250 driver flushes its screen with it, R72): the rectangle cut to
     * SC_TOP_LEFT/SC_BOTTOM_RIGHT, right and bottom exclusive, the source moved with it. */
    if ((gmc & 8) && !cp_rectangle && !(exact_2d() && d->direction_written)) {
        uint32_t tl = d->reg[SC_TOP_LEFT / 4], br = d->reg[SC_BOTTOM_RIGHT / 4];
        uint32_t l = tl & 0x3fff, t = tl >> 16 & 0x3fff, r = br & 0x3fff, b = br >> 16 & 0x3fff;
        uint32_t x0 = dx > l ? dx : l, y0 = dy > t ? dy : t, x1 = dx + w < r ? dx + w : r, y1 = dy + h < b ? dy + h : b;
        if (x1 <= x0 || y1 <= y0)
            return;
        sx += x0 - dx, sy += y0 - dy, dx = x0, dy = y0, w = x1 - x0, h = y1 - y0;
        gmc &= ~8u;
    }
    int copy = rop == 0xcc && src_source == 2, fill = (rop == 0xf0 && brush == 13) || rop == 0x00 || rop == 0xff;
    if (!bpp || !w || !h || !(copy || fill) || (gmc & 0xc) || (swap && bpp != 4 && !(swap == 1 && bpp == 2)) ||
        (d->reg[DP_WRITE_MASK / 4] != 0xffffffffu && bpp == 4)) {
        if (bpp && src_source != 3 && !swap &&
            blit_reference(d, gmc, bpp, w, h, dx, dy, sx, sy, doff, dpitch, soff, spitch, def, cp_rectangle))
            return;
        blit_refused(d, "unsupported 2D operation");
        if (d->logged++ < LOG_LIMIT)
            fprintf(stderr,
                    "optics-frontend: 2D refused: GMC %08x HW %08x at %08x from %08x, %#x pitch %u <- %#x pitch %u%s\n",
                    gmc, hw, dyx, syx, doff, dpitch, soff, spitch, cp_rectangle ? " (CP rectangle)" : "");
        return;
    }
    uint64_t to;
    uint32_t sw, sh, sbpp, sline, soffset; /* a frame put on screen by the 2D engine (frontend.h: screen_copies) */
    if (copy && (uint64_t)w * h >= 64 * 64 && optics_frontend_vram_offset(d, doff, &to) &&
        scanout_mode(d, &sw, &sh, &sbpp, &sline, &soffset) && to + (uint64_t)dy * dpitch >= soffset &&
        to + (uint64_t)dy * dpitch < soffset + (uint64_t)sline * sh) {
        d->stats.screen_copies++;
        if ((uint64_t)w * h > (uint64_t)d->stats.screen_copy_width * d->stats.screen_copy_height) {
            d->stats.screen_copy_width = w;
            d->stats.screen_copy_height = h;
        }
    }
    uint32_t direction = d->reg[0x16c0 / 4];
    int down = direction & 2, explicit_direction = exact_2d() && d->direction_written && !cp_rectangle;
    if (explicit_direction) {
        if (((gmc & 2) && d->reg[DST_PITCH_OFFSET / 4] >> 30) ||
            (copy && (gmc & 1) && d->reg[SRC_PITCH_OFFSET / 4] >> 30)) {
            blit_refused(d, "2D tiled layout is not implemented");
            return;
        }
        if (!(direction & 1)) {
            if (dx + 1 < w || (copy && sx + 1 < w)) {
                blit_refused(d, "2D reverse X rectangle underflow");
                return;
            }
            dx -= w - 1;
            if (copy)
                sx -= w - 1;
        }
        if (!down && (dy + 1 < h || (copy && sy + 1 < h))) {
            blit_refused(d, "2D reverse Y rectangle underflow");
            return;
        }
    }
    if (optics_trace() && (uint64_t)w * h >= 64 * 64 &&
        (!copy || soff < 0x10000000u)) { /* development trace: 2D fills and VRAM-sourced copies, first per pair */
        static uint32_t seen[160][2];
        static unsigned n;
        unsigned k = 0;
        while (k < n && (seen[k][0] != soff || seen[k][1] != doff))
            k++;
        if (k == n && n < 160) {
            seen[n][0] = soff;
            seen[n][1] = doff;
            n++;
            fprintf(stderr, "optics-frontend: 2D %s %#x(%u,%u) -> %#x(%u,%u) %ux%u pitch %u/%u bpp %u\n",
                    copy ? "copy" : "fill", soff, sx, sy, doff, dx, dy, w, h, spitch, dpitch, bpp);
        }
    }
    {
        FILE *f = reg_log(0);
        if (f) {
            fprintf(f, "2D %s %#x(%u,%u) -> %#x(%u,%u) %ux%u pitch %u/%u bpp %u gmc %08x dp_cntl %08x swap %u%s",
                    copy ? "copy" : "fill", soff, sx, sy, doff, dx, dy, w, h, spitch, dpitch, bpp, gmc,
                    d->reg[0x16c0 / 4], swap, cp_rectangle ? " cp" : "");
            uint8_t first[32];
            size_t k = (size_t)w * bpp < sizeof first ? (size_t)w * bpp
                                                      : sizeof first; /* the first source rows' bytes, as stored */
            for (uint32_t y = 0; copy && y < h && y < 4; y++)
                if (gpu_copy(d, (uint64_t)soff + (uint64_t)(sy + y) * spitch + (uint64_t)sx * bpp, first, k, 0)) {
                    fputs(" src", f);
                    for (size_t i = 0; i < k; i++)
                        fprintf(f, "%s%02x", i % 4 ? "" : " ", first[i]);
                }
            fputc('\n', f);
        }
    }
    if (copy)
        surface_gpu(d, soff, (gmc & 1) ? diag_src : def >> 30, 0, "a 2D source");
    surface_gpu(d, doff, (gmc & 2) ? diag_dst : def >> 30, DIAG_2D, "2D destination");
    uint32_t color = rop == 0xff ? 0xffffffffu : rop == 0 ? 0 : d->reg[DP_BRUSH_FRGD_CLR / 4];
    /* GPU-resident 2D blit fast path: keeps owned 32-bit targets (including scanout) on the GPU without readback,
     * including SRC_ENDIAN-swapped GART-to-VRAM uploads. */
    if (exec_ops.blit && bpp == 4 && !dswap && (!explicit_direction || (down && (direction & 1)))) {
        uint8_t fill_px[4] = {0};
        if (!copy) {
            if (exact_2d() || d->r200) {
                fill_px[0] = (uint8_t)color;
                fill_px[1] = (uint8_t)(color >> 8);
                fill_px[2] = (uint8_t)(color >> 16);
                fill_px[3] = (uint8_t)(color >> 24);
            } else {
                fill_px[0] = (uint8_t)(color >> 24);
                fill_px[1] = (uint8_t)(color >> 16);
                fill_px[2] = (uint8_t)(color >> 8);
                fill_px[3] = (uint8_t)color;
            }
        }
        d->in_executor = 1;
        int handled = exec_ops.blit(d->exec, d, doff, dpitch, dx, dy, w, h, copy, soff, spitch, sx, sy, swap, fill_px);
        d->in_executor = 0;
        if (handled < 0) {
            failed(d, "GPU 2D blit");
            return;
        }
        if (handled > 0) {
            d->stats.blit_bytes += (uint64_t)w * h * 4;
            d->stats.blits++;
            return;
        }
    }
    size_t row = (size_t)w * bpp;
    /* Hoist VRAM ownership/view sync out of the per-row loop for contiguous VRAM rectangles. */
    uint64_t src_vram_base = 0, dst_vram_base = 0;
    int src_in_vram = 0, dst_in_vram = 0;
    if (copy && optics_frontend_vram_offset(d, soff, &src_vram_base)) {
        uint32_t sy_min = (explicit_direction && !down) ? sy - (h - 1) : sy;
        uint32_t sy_max = (explicit_direction && !down) ? sy : sy + (h - 1);
        uint64_t lo = src_vram_base + (uint64_t)sy_min * spitch + (uint64_t)sx * bpp;
        uint64_t hi = src_vram_base + (uint64_t)sy_max * spitch + (uint64_t)sx * bpp + row;
        if (lo <= hi && hi <= d->vram_bytes) {
            if (own_check(d, lo, hi - lo, 0)) {
                blit_refused(d, "2D source export failed");
                return;
            }
            src_in_vram = 1;
        }
    }
    if (optics_frontend_vram_offset(d, doff, &dst_vram_base)) {
        uint32_t dy_min = (explicit_direction && !down) ? dy - (h - 1) : dy;
        uint32_t dy_max = (explicit_direction && !down) ? dy : dy + (h - 1);
        uint64_t lo = dst_vram_base + (uint64_t)dy_min * dpitch + (uint64_t)dx * bpp;
        uint64_t hi = dst_vram_base + (uint64_t)dy_max * dpitch + (uint64_t)dx * bpp + row;
        if (lo <= hi && hi <= d->vram_bytes) {
            if (own_check(d, lo, hi - lo, 1)) {
                blit_refused(d, "2D destination export failed");
                return;
            }
            dst_in_vram = 1;
        }
    }
    size_t allocation = cp_rectangle ? row * h : row;
    if (allocation > (64u << 20)) {
        blit_refused(d, "2D rectangle snapshot exceeds budget");
        return;
    }
    uint8_t *tmp = malloc(allocation);
    if (!tmp) {
        blit_refused(d, "2D row allocation failed");
        return;
    }
    if (cp_rectangle) {
        for (uint32_t y = 0; y < h; y++) {
            if (src_in_vram)
                memcpy(tmp + y * row, d->vram + src_vram_base + (uint64_t)(sy + y) * spitch + (uint64_t)sx * bpp, row);
            else if (!gpu_copy(d, (uint64_t)soff + (uint64_t)(sy + y) * spitch + (uint64_t)sx * bpp, tmp + y * row,
                               row, 0)) {
                free(tmp);
                blit_refused(d, "CP rectangle source mapping failed");
                return;
            }
        }
    } else if (!copy) {
        for (uint32_t j = 0; j < w; j++) { /* brush colour is a register value; VRAM pixels are big-endian */
            /* A Radeon 9000's fills land little-endian, as its 3D results do: Tiger's RV250 driver clears its colour
             * targets with them and reads them back through a swapped region (u399: gl-features' clear colour). */
            if (exact_2d() || d->r200)
                for (unsigned byte = 0; byte < bpp; byte++)
                    tmp[bpp * j + byte] = (uint8_t)(color >> (8 * byte));
            else if (bpp == 4) {
                tmp[4 * j] = (uint8_t)(color >> 24);
                tmp[4 * j + 1] = (uint8_t)(color >> 16);
                tmp[4 * j + 2] = (uint8_t)(color >> 8);
                tmp[4 * j + 3] = (uint8_t)color;
            } else if (bpp == 2) {
                tmp[2 * j] = (uint8_t)(color >> 8);
                tmp[2 * j + 1] = (uint8_t)color;
            } else
                tmp[j] = (uint8_t)color;
        }
        if (dswap)
            optics_unswap(dswap, tmp, row);
    }
    /* Overlap-safe order: copy rows bottom-up when the destination starts later in the same surface. */
    int up = copy && doff == soff && (dy > sy || (dy == sy && dx > sx));
    for (uint32_t k = 0; k < h; k++) {
        uint32_t i = up ? h - 1 - k : k;
        uint32_t dst_y = explicit_direction ? (down ? dy + k : dy - k) : dy + i;
        uint64_t dst = (uint64_t)doff + (uint64_t)dst_y * dpitch + (uint64_t)dx * bpp;
        if (copy) {
            uint32_t src_y = explicit_direction ? (down ? sy + k : sy - k) : sy + i;
            uint64_t src = (uint64_t)soff + (uint64_t)src_y * spitch + (uint64_t)sx * bpp;
            if (!cp_rectangle) {
                if (src_in_vram) {
                    if (dst_in_vram && !swap && !dswap) {
                        memmove(d->vram + dst_vram_base + (uint64_t)dst_y * dpitch + (uint64_t)dx * bpp,
                                d->vram + src_vram_base + (uint64_t)src_y * spitch + (uint64_t)sx * bpp, row);
                        d->stats.blit_bytes += row;
                        continue;
                    }
                    memcpy(tmp, d->vram + src_vram_base + (uint64_t)src_y * spitch + (uint64_t)sx * bpp, row);
                } else if (!gpu_copy(d, src, tmp, row, 0)) {
                    free(tmp);
                    blit_refused(d, "2D source mapping failed");
                    return;
                }
            }
            if (swap == 2)
                optics_unswap(2, tmp, row);
            if (swap == 1)
                for (size_t j = 0; j + 2 <= row; j += 2) {
                    uint8_t t = tmp[j];
                    tmp[j] = tmp[j + 1];
                    tmp[j + 1] = t;
                }
            if (dswap)
                optics_unswap(dswap, tmp, row);
        }
        if (dst_in_vram) {
            memcpy(d->vram + dst_vram_base + (uint64_t)dst_y * dpitch + (uint64_t)dx * bpp,
                   tmp + (cp_rectangle ? i * row : 0), row);
        } else if (!gpu_copy(d, dst, tmp + (cp_rectangle ? i * row : 0), row, 1)) {
            free(tmp);
            blit_refused(d, "2D destination mapping failed");
            return;
        }
        d->stats.blit_bytes += row;
    }
    free(tmp);
    d->stats.blits++;
}

/* At 16 bpp the word's low half is the first pixel (each pixel's bytes as at 8 bpp, high first): Mac OS 9's ATI RAVE
 * uploads UT's and Terminus's ARGB1555 textures through HOST_DATA (u758zzk3: 128 CPU writes past 8 MiB in a UT run, no
 * 2D packet), and their texel pairs came out exchanged in VRAM (u753) - the menu text torn, "(" and ")" swapped. */
static void hostdata_word(PtRadeon *d, uint32_t v) { /* the next 4 bytes of a host-data blit's pixel stream (blit) */
    size_t n = (size_t)d->hd.w * d->hd.bytes;
    for (int k = 0; k < 4 && d->hd.row; k++) {
        d->hd.row[d->hd.at++] = (uint8_t)(v >> (24 - 8 * (d->hd.bytes == 2 ? k ^ 2 : k)));
        if (d->hd.at < n)
            continue;
        uint32_t y = d->hd.dy + d->hd.y, x0 = d->hd.dx, x1 = d->hd.dx + d->hd.w;
        d->hd.at = 0;
        if (d->hd.clip) {
            if (x0 < d->hd.left)
                x0 = d->hd.left;
            if (x1 > d->hd.right)
                x1 = d->hd.right;
            if (y < d->hd.top || y >= d->hd.bottom)
                x1 = x0;
        }
        if (x0 < x1) {
            size_t k0 = (size_t)(x0 - d->hd.dx) * d->hd.bytes, len = (size_t)(x1 - x0) * d->hd.bytes;
            if (!gpu_copy(d, (uint64_t)d->hd.offset + (uint64_t)y * d->hd.pitch + (uint64_t)x0 * d->hd.bytes,
                          d->hd.row + k0, len, 1)) {
                blit_refused(d, "2D host data destination mapping failed");
                free(d->hd.row);
                d->hd.row = NULL;
                return;
            }
            d->stats.blit_bytes += len;
        }
        if (++d->hd.y == d->hd.h) {
            free(d->hd.row);
            d->hd.row = NULL;
            d->stats.blits++;
        }
    }
}

/* ---- Registers ---- */
static int cp_launch_ib(PtRadeon *d);
static int optics_ring_read(void *, uint32_t, uint32_t, void *);
static int cp_execute(void *, const PtR2Pm4Packet *);
/* CP_CSQ_CNTL 31:28 selects where the command processor takes its primary stream: odd values are the PIO modes
 * (radeon_reg.h: 1 PRIPIO_INDDIS, 3 PRIPIO_INDBM, 15 PRIPIO_INDPIO), in which the driver writes the packet words to
 * PM4_FIFO_DATA and reads the queue's free entries from CP_CSQ_CNTL's low bits. Apple's ATIRadeon8500 (R200, RV250;
 * 10.2 to 10.4) works only this way: start_promo4_engine writes mode << 28, submit_buffer waits for six free entries
 * ((CP_CSQ_CNTL & 0x1ff) >= 6) and writes six words to 0x1000..0x1014 - CP_IB_BASE and CP_IB_BUFSZ, SCRATCH_REG0 (its
 * sequence number) and a type-2 filler. The queue is the ring object over a private buffer, so the packets and the
 * indirect buffers they launch run in the order written, as from the ring. Unverified: the real queue's depth (the
 * driver asks only for six entries) and how far the data port's decode reaches (it writes up to 0x1014; the 2D
 * registers begin at 0x1400). */
static int cp_pio(const PtRadeon *d) {
    return d->reg[CP_CSQ_CNTL / 4] >> 28 & 1;
}
static void cp_kick(PtRadeon *d);
/* A word for the PIO command queue (CP_CSQ_CNTL in a PIO mode) into its private ring for the CP thread. A write the
 * driver did not wait room for stops the queue. */
static void pio_write(PtRadeon *d, uint32_t v) {
    if (!d->ring_ready || d->ring_stalled)
        return;
    if (((d->pio_wptr + 1 - d->ring.rptr) & (PIO_WORDS - 1)) == 0) { /* the driver did not wait for a free entry */
        d->ring_stalled = 1;
        note(d, "PIO command queue overrun (wptr %u, rptr %u)", d->pio_wptr, d->ring.rptr);
        return;
    }
    d->pio[d->pio_wptr] = v;
    d->pio_wptr = (d->pio_wptr + 1) & (PIO_WORDS - 1);
    cp_kick(d);
}
/* The driver programmed CP_RB_CNTL, or changed between the ring and the PIO queue: (re)creates the command ring with
 * its new size and base. */
static void rb_setup(PtRadeon *d) {
    atomic_store_explicit(&d->cp_ring_fast, 0, memory_order_release);
    atomic_store_explicit(&d->async_wptr_packed, 0, memory_order_relaxed);
    unsigned exponent = cp_pio(d) ? (unsigned)__builtin_ctz(PIO_WORDS) - 1 : d->reg[CP_RB_CNTL / 4] & 0x3f;
    if (d->ring_ready)
        pt_r2_ring_destroy(&d->ring);
    d->ring_ready = 0;
    d->ring_stalled = 0;
    d->ring_words = 0;
    d->draw_wait = 0;
    d->reg[CP_RB_RPTR / 4] = 0;
    d->pio_wptr = 0;
    if (exponent > 19)
        return;
    uint32_t words = 1u << (exponent + 1);
    if (!pt_r2_ring_init(&d->ring, words, 0, optics_ring_read, cp_execute, d)) {
        d->ring_ready = 1;
        d->ring_words = words;
        if (d->cp_async && !cp_pio(d) && !d->cp_quit)
            atomic_store_explicit(&d->cp_ring_fast, 1, memory_order_release);
    }
}
/* Writes the ring's read pointer to its write-back address, unless the driver turned that off. */
static void cp_writeback_rptr(PtRadeon *d) {
    if (!cp_pio(d) && !(d->reg[CP_RB_CNTL / 4] & RB_NO_UPDATE) && d->reg[CP_RB_RPTR_ADDR / 4]) {
        /* The address's low two bits are RB_RPTR_SWAP: how the read pointer's bytes land in memory. Panther's
         * ATIRadeon9700 asks for the 32-bit swap (start_promo4_engine: address | 2) and reads the word big-endian in
         * submit_buffer; unswapped, it saw no ring space and timed out on every buffer. 1 and 3 by the encoding ATI
         * uses for its other swap fields (16-bit, half-word). */
        uint32_t v = d->reg[CP_RB_RPTR / 4], swap = d->reg[CP_RB_RPTR_ADDR / 4] & 3;
        if (swap & 1)
            v = swap == 1 ? (v & 0x00ff00ffu) << 8 | (v >> 8 & 0x00ff00ffu) : v << 16 | v >> 16;
        else if (swap)
            v = v << 24 | (v & 0xff00u) << 8 | (v >> 8 & 0xff00u) | v >> 24;
        writeback(d, d->reg[CP_RB_RPTR_ADDR / 4] & ~3u, v);
    }
}
static void cp_run(PtRadeon *d, int kicked);
/* New words for the command processor (a WPTR write, a word in the PIO queue): runs it, or wakes its thread. */
static void cp_kick(PtRadeon *d) {
    if (!d->cp_async) {
        cp_run(d, 1);
        return;
    }
    d->cp_kicked = 1; /* a running CP sees cp_kicked before it sleeps */
    if (d->cp_sleeping)
        pt_event_signal(&d->cp_event);
}
/* Raises or lowers the interrupt line from the pending and enabled sources (VBLANK, VBLANK2, software).
 * Caller holds d->irq_lock. */
static void irq_update_locked(PtRadeon *d) {
    int level = (d->int_status & d->int_cntl & (INT_VBLANK | INT_VBLANK2 | INT_SW)) != 0;
    if (level != d->irq_level) {
        d->irq_level = level;
        if (d->config.irq)
            d->config.irq(d->config.irq_opaque, level);
    }
}
static uint32_t irq_get_cntl(PtRadeon *d) {
    pthread_mutex_lock(&d->irq_lock);
    uint32_t v = d->int_cntl;
    pthread_mutex_unlock(&d->irq_lock);
    return v;
}
static void irq_set_cntl(PtRadeon *d, uint32_t v) {
    pthread_mutex_lock(&d->irq_lock);
    d->int_cntl = v;
    irq_update_locked(d);
    pthread_mutex_unlock(&d->irq_lock);
}
static uint32_t irq_read_status(PtRadeon *d) {
    pthread_mutex_lock(&d->irq_lock);
    d->vblank_reads_irq++;
    uint32_t v = d->int_status;
    pthread_mutex_unlock(&d->irq_lock);
    return v;
}
static void irq_write_status(PtRadeon *d, uint32_t v) {
    pthread_mutex_lock(&d->irq_lock);
    if (v & (INT_VBLANK | INT_VBLANK2))
        d->vblank_acks_irq++;
    d->int_status &= ~(v & (INT_VBLANK | INT_VBLANK2 | INT_SW));
    if (v & INT_SW_FIRE)
        d->int_status |= INT_SW;
    irq_update_locked(d);
    pthread_mutex_unlock(&d->irq_lock);
}
static void cp_run(PtRadeon *d, int kicked);
static int cp_pending(const PtRadeon *d);
static int cp_busy(const PtRadeon *d);
/* Occlusion queries (glGetQueryObjectivARB -> the ATI driver's gldGetQueryInfo; Halo polls them every frame).
 * The driver begins with ZB_ZPASS_DATA = 0 and ends with, per pixel pipe i, SU_REG_DEST = 1 << i and ZB_ZPASS_ADDR = the
 * address of that pipe's result word, which it set to -1 and polls until every word changed (then SU_REG_DEST = 0xF);
 * it reads the words with lwz and sums them. The draws in between carry the query's id; the executor counts the samples
 * that pass depth and stencil (Metal visibility results). Pipe 0's word is written at once when the GPU is already done,
 * otherwise as a deferred completion; the other pipes' words are 0 at once. The words lie in GART pages that the driver
 * recycles once it sees a later SCRATCH stamp, so while such a write is pending every later completion (SCRATCH, software
 * interrupt) is deferred behind it instead of published early (admit_completion): a word written after its page was
 * recycled left Halo waiting forever. Without an executor query hook (tests) the count is the draws' on-screen area,
 * with no depth test (Halo's engine glows then showed through its ship's hull). */
enum {
    SU_REG_DEST = 0x42c8,
    ZB_ZPASS_DATA = 0x4f58,
    ZB_ZPASS_ADDR = 0x4f5c
};
static int defer_query(PtRadeon *d, uint32_t address, uint32_t query);
/* Diagnostic switch OPTICS_QUERY_GPU=0: the on-screen area as the count, written at once, instead of the executor's count. */
static int query_gpu(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("OPTICS_QUERY_GPU");
        v = !e || atoi(e) != 0;
    }
    return v && exec_ops.query;
}
/* Occlusion query: counts the samples a draw would pass, for the driver's ZPASS read-back (at most 256 draws per
 * query). */
static void zpass_draw(PtRadeon *d, const OpticsDraw *dr) {
    if (!d->zpass_open || d->zpass_draws++ >= 256 || !dr->vertices)
        return;
    OpticsVertexOut *vo = malloc(sizeof *vo * dr->vertices);
    const char *why = NULL;
    if (vo && optics_draw_vertices(dr, vo, &why)) {
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        for (uint32_t i = 0; i < dr->vertices; i++) {
            const float *w = vo[i].window;
            if (!(w[3] > 0))
                continue; /* behind the eye */
            if (w[0] < x0)
                x0 = w[0];
            if (w[0] > x1)
                x1 = w[0];
            if (w[1] < y0)
                y0 = w[1];
            if (w[1] > y1)
                y1 = w[1];
        }
        if (x0 < dr->scissor[0])
            x0 = (float)dr->scissor[0];
        if (y0 < dr->scissor[1])
            y0 = (float)dr->scissor[1];
        if (x1 > dr->scissor[2])
            x1 = (float)dr->scissor[2];
        if (y1 > dr->scissor[3])
            y1 = (float)dr->scissor[3];
        if (x1 > x0 && y1 > y0)
            d->zpass += (uint64_t)((x1 - x0) * (y1 - y0) + 0.5f);
    }
    free(vo);
}
/* Logs an occlusion query's result: the first six, then one in 65536. */
static void query_counted(PtRadeon *d, uint32_t id, uint64_t n) {
    static unsigned shown, total, seen;
    total++;
    seen += n != 0;
    if (shown < 6 || !(total & 65535)) {
        shown++;
        fprintf(stderr,
                "optics-frontend: occlusion query %u: %llu samples passed (%u of %u queries saw samples, %u had no draw)\n",
                id, (unsigned long long)n, seen, total, d->zpass_empty);
    }
}
/* Ends an occlusion query: writes the sample count to guest memory where the driver expects it. */
static void zpass_end(PtRadeon *d, uint32_t address) {
    uint32_t pipes = d->reg[SU_REG_DEST / 4] & 15;
    int first = !pipes || (pipes & 1);
    uint64_t c = first ? d->zpass : 0;
    d->zpass_open = 0;
    if (first)
        d->zpass_empty += !d->zpass_draws;
    if (first &&
        query_gpu()) { /* from the CP the GPU is done here (execute holds the packet until then); by MMIO maybe not */
        int r = exec_ops.fence ? exec_ops.fence(d->exec, d) : OPTICS_FENCE_DONE;
        if (r == OPTICS_FENCE_FAILED) {
            failed(d, "GPU work before an occlusion query failed");
            return;
        }
        if (r == OPTICS_FENCE_DONE && !d->defer_count) {
            c = 0;
            if (exec_ops.query(d->exec, d, d->zpass_query, &c))
                c = 0;
            query_counted(d, d->zpass_query, c);
        } else if (!defer_query(d, address, d->zpass_query))
            return;
    }
    uint32_t n = (uint32_t)(c < 0xfffffffeu ? c : 0xfffffffeu);
    writeback(d, address & ~3u,
              __builtin_bswap32(n)); /* Unverified: the GPU writes these words in the order lwz reads */
    static unsigned shown;
    if (shown < 4 && first && !query_gpu()) {
        shown++;
        fprintf(stderr, "optics-frontend: occlusion query: %u pixels (on-screen area, depth not tested) to %#x\n", n,
                address);
    }
}
/* One register write, from MMIO or from a type-0 packet. 3D-space words also feed the owned state shadow. */
static int run_draw(PtRadeon *d, uint8_t opcode, const uint32_t *payload, uint32_t words, const uint8_t *edge,
                    int defer);
/* Immediate-mode primitives through the VAP vertex registers: Tiger's driver draws polygons in glPolygonMode line and
 * point modes so (with edge flags). VAP_VF_CNTL written as a register begins one (its primitive type); VAP_VTX_*
 * 0x2300..0x23ff hold the current attributes in 16-byte groups (POS_0 at 0x2300, COLOR_0 at 0x2320: what it writes);
 * POS_0's W (0x230c) emits a vertex of the groups written since the begin, in address order, VAP_VTX_SIZE dwords as an
 * IMMD_2 packet lays them out; VAP_VTX_END_OF_PKT (0x24ac) draws them as that packet would. Unverified beyond Tiger's
 * polygon modes: the layout for other attribute sets. VAP_VTX_EDGE_FLAG (0x245c) written before a vertex is its edge flag
 * (bit 0), for the polygon modes (draw.h polyline). */
static void vtx_write(PtRadeon *d, uint32_t a, uint32_t v, int from_cp) {
    if (a == 0x2084) {
        d->imm_cntl = v;
        d->imm_open = 1;
        d->imm_groups = 0;
        d->imm_words = 0;
        d->imm_edge_seen = 0;
        return;
    }
    if (!d->imm_open)
        return;
    uint32_t size = d->reg[0x20b4 / 4] & 0x7f; /* VAP_VTX_SIZE */
    if (a < 0x24ac) {
        d->imm_attr[(a - 0x2300) / 4] = v;
        if (a < 0x2400)
            d->imm_groups |= 1u << ((a - 0x2300) / 16);
        if (a == 0x245c)
            d->imm_edge_seen = 1;
        if (a != 0x230c)
            return;
        if (!size || d->imm_words + size > (size_t)65535 * size) {
            d->imm_open = 0;
            return;
        }
        if (d->imm_words + size > d->imm_cap) {
            size_t cap = d->imm_cap ? d->imm_cap * 2 : 1024;
            while (cap < d->imm_words + size)
                cap *= 2;
            uint32_t *p = realloc(d->imm_data, cap * 4);
            if (!p) {
                d->imm_open = 0;
                return;
            }
            d->imm_data = p;
            uint8_t *e = realloc(d->imm_edge, cap);
            if (!e) {
                d->imm_open = 0;
                return;
            }
            d->imm_edge = e;
            d->imm_cap = cap;
        }
        d->imm_edge[d->imm_words / size] = (uint8_t)(d->imm_attr[(0x245c - 0x2300) / 4] & 1);
        uint32_t n = 0;
        for (unsigned g = 0; g < 16 && n < size; g++)
            if (d->imm_groups >> g & 1)
                for (unsigned c = 0; c < 4 && n < size; c++)
                    d->imm_data[d->imm_words + n++] = d->imm_attr[4 * g + c];
        while (n < size)
            d->imm_data[d->imm_words + n++] = 0;
        d->imm_words += size;
        return;
    }
    d->imm_open = 0;
    uint32_t count = size ? (uint32_t)(d->imm_words / size) : 0; /* 0x24ac: END_OF_PKT */
    if (!count)
        return;
    if (!from_cp) {
        static unsigned shown;
        if (shown++ < 4)
            fprintf(stderr, "optics-frontend: immediate primitive written through MMIO, not drawn\n");
        return;
    }
    uint32_t *payload = malloc((1 + (size_t)count * size) * 4);
    if (!payload)
        return;
    payload[0] = (d->imm_cntl & 15) | 3u << 4 | count << 16; /* VF_CNTL: its primitive, the vertices in the packet */
    memcpy(payload + 1, d->imm_data, (size_t)count * size * 4);
    (void)run_draw(d, 0x35, payload, 1 + count * size, d->imm_edge_seen ? d->imm_edge : NULL, 0);
    free(payload);
}
/* A register write from the CPU or the command processor: updates the register file and starts what the write
 * triggers (ring, 2D engine, interrupts, CRTC, pipe flushes). */
static void reg_write(PtRadeon *d, uint32_t a, uint32_t v, int from_cp) {
    if (a >= REG_BYTES || (a & 3)) {
        d->stats.unknown_writes++;
        return;
    }
    if (a >= PCI_MIRROR && a < PCI_MIRROR + 256)
        return; /* read-only mirror */
    if (a >= PM4_FIFO_DATA && a < PM4_FIFO_DATA + 0x400) {
        if (cp_pio(d) && !from_cp)
            pio_write(d, v);
        return;
    }
    if (a == CP_CSQ_CNTL && !from_cp && (v >> 28 & 1) != (unsigned)cp_pio(d)) { /* between the ring and the PIO queue */
        d->reg[a / 4] = v;
        rb_setup(d);
        return;
    }
    if (a >= 0x1400 && a < 0x17c0) { /* state only: without memory the reference engine draws nothing */
        PtGui2dRect unused;
        (void)pt_gui2d_write(&d->g2d, (PtGui2dMemory){0}, a, v, &unused);
    }
    if (optics_trace() &&
        (a < 0x2000 || a >= 0x5000)) { /* development trace: first write of each non-3D register (value, MMIO or CP) */
        static uint8_t seen[0x10000 / 4 / 8];
        unsigned i = a / 4;
        if (!(seen[i / 8] >> (i & 7) & 1)) {
            seen[i / 8] |= (uint8_t)(1u << (i & 7));
            fprintf(stderr, "optics-frontend: first write %#06x = %08x%s\n", a, v, from_cp ? " (CP)" : "");
        }
    }
    if (diag_on())
        diag_write(d, a, v);
    if (a == 0x50 || a == 0x54 || (a >= 0x0200 && a < 0x0400 && (a & 0xf0) != 0x60) /* CRTC, CRTC2, panel */ ||
        (a >= 0x0b00 && a < 0x0b90) || (a >= 0x1400 && a < 0x1708 && (a < SCRATCH_REG0 || a >= SCRATCH_REG0 + 32)) ||
        a == MC_FB_LOCATION || a == MC_AGP_LOCATION || a == AGP_BASE || (a >= AIC_CNTL && a < AIC_CNTL + 0x18) ||
        a == PCIGART_PT_BASE) {
        FILE *f = reg_log(a < 0x1400);
        if (f)
            fprintf(f, "w %#06x %08x%s\n", a, v, from_cp ? " cp" : "");
    }
    if (d->hd.row && a >= 0x17c0 && a <= 0x17e0)
        hostdata_word(d, v); /* HOST_DATA0-7, HOST_DATA_LAST */
    if (optics_trace() && a >= 0x17c0 &&
        a < 0x1800) { /* development trace: HOST_DATA (CPU-fed 2D) writes, which this 2D engine does not execute */
        static uint64_t n;
        n++;
        if (n <= 16 || !(n & 0xfffff))
            fprintf(stderr, "optics-frontend: HOST_DATA write #%llu at %#x (GMC %08x)\n", (unsigned long long)n, a,
                    d->reg[DP_GUI_MASTER_CNTL / 4]);
    }
    if (optics_trace() && ((a >= 0x200 && a < 0x240) || (a >= 0x300 && a < 0x400) || a == 0x50 || a == 0x54) &&
        d->reg[a / 4] != v) { /* development trace: CRTC */
        static unsigned n;
        if (n++ < 96)
            fprintf(stderr, "optics-frontend: display %#x %#x -> %#x%s\n", a, d->reg[a / 4], v, from_cp ? " (CP)" : "");
    }
    /* The driver's first SURFACE_CNTL write ends the boot console's lanes whatever value it writes (aperture_xor). */
    if (d->view_count && (d->reg[a / 4] != v || (a == SURFACE_CNTL && !d->surface_written))) {
        /* lanes change: the CPU's bytes there go back with the old lanes first */
        if (a == SURFACE_CNTL)
            view_sync(d, 0, d->vram_bytes);
        else if (a >= 0x0b04 && a < 0x0b84 &&
                 (a - 0x0b04) % 16 < 12) { /* SURFACE region bounds/info: the old and the new range */
            unsigned i = (a - 0x0b04) / 16;
            uint32_t lo = d->reg[(0x0b04 + 16 * i) / 4], hi = d->reg[(0x0b08 + 16 * i) / 4];
            if (hi > lo)
                view_sync(d, lo, (uint64_t)hi - lo + 1);
            uint32_t nlo = a == 0x0b04 + 16 * i ? v : lo, nhi = a == 0x0b08 + 16 * i ? v : hi;
            if (nhi > nlo)
                view_sync(d, nlo, (uint64_t)nhi - nlo + 1);
        }
    }
    if (a == CRTC_OFFSET && d->reg[a / 4] != v) /* frontend.h: how the guest ends its frames */
        d->stats.flips++;
    else if ((a == 0x4e28 || a == 0x1c40) && d->reg[a / 4] != v) /* RB3D_COLOROFFSET0 (R300), RB3D_COLOROFFSET */
        d->stats.target_changes++;
    else if (a == WAIT_UNTIL) {
        d->stats.wait_untils++;
        d->stats.wait_until_bits |= v;
    }
    if (d->r200 && a >= 0x1c00 && a < 0x5000 && d->reg[a / 4] != v && a != 0x2084 && !(a >= 0x2300 && a <= 0x24ac) &&
        !(a >= 0x20c8 && a < 0x2124 && (a - 0x20c4) % 12)) /* not VF_CNTL (the draw's key), vertex data, array addresses */
        optics_r200_changed(d->r200);
    d->reg[a / 4] = v;
    switch (a) {
    /* ATI RAVE sets a window clip in packed form and resets individual edges
     * for a texture upload. HOST_DATA and the reference blitter share the clip. */
    case SC_LEFT:
    case SC_TOP:
        d->reg[SC_TOP_LEFT / 4] = d->g2d.clip_tl;
        break;
    case SC_RIGHT:
    case SC_BOTTOM:
        d->reg[SC_BOTTOM_RIGHT / 4] = d->g2d.clip_br;
        break;
    case SC_TOP_LEFT:
        d->reg[SC_LEFT / 4] = v & 0x3fff;
        d->reg[SC_TOP / 4] = v >> 16 & 0x3fff;
        break;
    case SC_BOTTOM_RIGHT:
        d->reg[SC_RIGHT / 4] = v & 0x3fff;
        d->reg[SC_BOTTOM / 4] = v >> 16 & 0x3fff;
        break;
    case MM_DATA:
        if (d->reg[MM_INDEX / 4] < REG_BYTES && (d->reg[MM_INDEX / 4] & ~3u) != MM_DATA)
            reg_write(d, d->reg[MM_INDEX / 4] & ~3u, v, from_cp);
        break;
    case CLOCK_CNTL_DATA:
        if (d->reg[CLOCK_CNTL_INDEX / 4] & 0x80)
            d->pll[d->reg[CLOCK_CNTL_INDEX / 4] & 63] = v;
        break;
    case 0x00b4: /* PALETTE_DATA (0x00RRGGBB) and PALETTE_30_DATA (10 bits a component, the top 8 kept): the colour at
                  * PALETTE_INDEX's write index, which then advances. Linux's radeonfb sets its console's colours here at
                  * 8 bits a pixel; the Mac drivers use the VGA DAC ports or the display driver's call (pt_radeon_palette).
                  * DAC_CNTL2 bit 5 selects CRTC2's palette, which no output of this card shows.
                  * ponytail: writes only; a read of PALETTE_DATA returns the last value written. */
    case 0x00b8:
        if (!(d->reg[0x007c / 4] & 0x20)) {
            uint8_t *p = d->dac[d->reg[0x00b0 / 4] & 255];
            p[0] = (uint8_t)(a == 0x00b8 ? v >> 22 : v >> 16);
            p[1] = (uint8_t)(a == 0x00b8 ? v >> 12 : v >> 8);
            p[2] = (uint8_t)(a == 0x00b8 ? v >> 2 : v);
            p[3] = 255;
            d->vram_writes++; /* a new colour table republishes the frame */
        }
        d->reg[0x00b0 / 4] = (d->reg[0x00b0 / 4] & ~255u) | ((d->reg[0x00b0 / 4] + 1) & 255);
        break;
    case CP_RB_BASE:
    case CP_RB_CNTL:
        if (!from_cp && !cp_pio(d)) /* the command processor does not re-create the ring it is reading a packet from */
            rb_setup(d);
        break;
    case CP_RB_RPTR_ADDR:
        cp_writeback_rptr(d);
        break;
    case GEN_INT_CNTL:
        irq_set_cntl(d, v);
        break;
    case GEN_INT_STATUS:
        irq_write_status(d, v);
        break;
    case CRTC_STATUS:
        pthread_mutex_lock(&d->irq_lock);
        d->crtc_status &= ~(v & CRTC_VBLANK_SAVE);
        pthread_mutex_unlock(&d->irq_lock);
        break;
    case CP_RB_WPTR:
        if (!from_cp && !cp_pio(d)) /* the PIO queue has its own write pointer */
            cp_kick(d);
        break;
    case CP_IB_BUFSZ:
        cp_launch_ib(d);
        break;
    case DST_OFFSET:
        d->dst_offset = v;
        break;
    case DST_PITCH:
        d->dst_pitch = v;
        break;
    case SRC_OFFSET:
        d->src_offset = v;
        break;
    case SRC_PITCH:
        d->src_pitch = v;
        break;
    case DST_PITCH_OFFSET:
        d->dst_offset = (v & 0x3fffff) << 10;
        d->dst_pitch = (v >> 22 & 0xff) * 64;
        break; /* Unverified: R100 alias */
    case SRC_PITCH_OFFSET:
        d->src_offset = (v & 0x3fffff) << 10;
        d->src_pitch = (v >> 22 & 0xff) * 64;
        break;
    case DST_HEIGHT_WIDTH:
        blit(d, 0);
        break;
    case 0x1590: /* SRC_X_Y, DST_X_Y and DST_WIDTH_HEIGHT: the X_Y forms of SRC_Y_X, DST_Y_X and DST_HEIGHT_WIDTH (the */
    case 0x1594: /* same registers; DST_WIDTH_HEIGHT starts the rectangle). Tiger's RV250 driver flushes its screen this */
    case 0x1598: /* way (R71: 64 x 67 at 752,687 from its composited surface); unexecuted, the boot picture stayed. */
        d->reg[(a == 0x1590 ? SRC_Y_X : a == 0x1594 ? DST_Y_X : DST_HEIGHT_WIDTH) / 4] = v << 16 | v >> 16;
        if (a == 0x1598)
            blit(d, 0);
        break;
    case 0x140c: /* DST_WIDTH starts a rectangle of DST_X/Y, SRC_X/Y and DST_HEIGHT (0x141c, 0x1420, 0x1414, 0x1418,
                  * 0x1410): Apple's kext copies between a surface and its backing store this way
                  * (ATIR300Surface::write_2dblit_cmds_for_copy_buffer_using_DMA: X and DST_HEIGHT once, then SRC_Y,
                  * DST_Y and DST_WIDTH per rectangle - so nothing advances by itself). Executed as the same rectangle
                  * through DST_Y_X, SRC_Y_X and DST_HEIGHT_WIDTH (DST endian 0x15d0: blit). */
        if (optics_trace() && d->logged++ < LOG_LIMIT)
            fprintf(stderr,
                    "optics-frontend: 2D DST_WIDTH %u x %u at %u,%u from %u,%u, GMC %08x, %#x pitch %u <- %#x pitch "
                    "%u, tile %x <- %x, endian %x <- %x%s\n",
                    v, d->reg[0x1410 / 4], d->reg[0x141c / 4], d->reg[0x1420 / 4], d->reg[0x1414 / 4],
                    d->reg[0x1418 / 4], d->reg[DP_GUI_MASTER_CNTL / 4], d->dst_offset, d->dst_pitch, d->src_offset,
                    d->src_pitch, d->reg[0x1700 / 4], d->reg[0x1704 / 4], d->reg[0x15d0 / 4], d->reg[SRC_ENDIAN / 4],
                    from_cp ? " (CP)" : "");
        d->reg[DST_Y_X / 4] = (d->reg[0x1420 / 4] & 0x3fff) << 16 | (d->reg[0x141c / 4] & 0x3fff);
        d->reg[SRC_Y_X / 4] = (d->reg[0x1418 / 4] & 0x3fff) << 16 | (d->reg[0x1414 / 4] & 0x3fff);
        d->reg[DST_HEIGHT_WIDTH / 4] = (d->reg[0x1410 / 4] & 0x3fff) << 16 | (v & 0x3fff);
        blit(d, 0);
        break;
    case 0x16c0:
        d->direction_written = 1;
        break;
    case SURFACE_CNTL:
        d->surface_written = 1;
        direct_update(d);
        break;
    default:
        if (a >= 0x0b04 && a < 0x0b84 && v) {
            static unsigned shown;
            if (shown++ < 32)
                fprintf(stderr, "optics-frontend: SURFACE%u region register %#x = %08x\n", (a - 0x0b04) / 16, a, v);
        }
        if (a >= 0x0b04 && a < 0x0b84)
            direct_update(d);
        if (a >= SCRATCH_REG0 && a < SCRATCH_REG0 + 32) {
            unsigned i = (a - SCRATCH_REG0) / 4;
            FILE *f = d->r100 ? reg_log(0) : NULL; /* OPTICS_REG_LOG: an R100 driver's sequence numbers */
            if (f)
                fprintf(f, "scratch %u %08x%s\n", i, v, d->reg[SCRATCH_UMSK / 4] >> i & 1 ? " written back" : "");
            if (d->reg[SCRATCH_UMSK / 4] >> i & 1)
                writeback(d, d->reg[SCRATCH_ADDR / 4] + 4 * i, v);
        } else if (a >= 0x1c00 && a < 0x2000) {
            FILE *f = reg_log(0);
            if (f)
                fprintf(f, "3d %04x %08x%s\n", a, v, from_cp ? "" : " mmio"); /* OPTICS_REG_LOG: R200 target, depth, PP */
            if (d->r200 && (a == 0x1cc8 || a == 0x1ccc))
                optics_r200_write(d->r200, a, v); /* RE_STIPPLE_ADDR/DATA */
            if (d->r200 && a == 0x1c20) { /* RB3D_BLENDCNTL, the R100's: sets both R200 halves, RB3D_CBLENDCNTL and */
                if (d->reg[0x3220 / 4] != v || d->reg[0x321c / 4] != v)
                    optics_r200_changed(d->r200);
                d->reg[0x3220 / 4] = d->reg[0x321c / 4] = v; /* ABLENDCNTL (ATI RAVE and OpenGL in Mac OS 9 write only it, u730) */
            }
        } else if (a >= 0x2000 && a < 0x5000) {
            {
                FILE *f = reg_log(0);
                if (f)
                    fprintf(f, "3d %04x %08x%s\n", a, v, from_cp ? "" : " mmio");
            } /* OPTICS_REG_LOG: every 3D register write */
            if (a == 0x2084 || (a >= 0x2300 && a <= 0x24ac))
                vtx_write(d, a, v, from_cp);
            if (a == ZB_ZPASS_DATA) {
                d->zpass = v;
                d->zpass_draws = 0;
                d->zpass_open = 1;
                if (!++d->zpass_query)
                    d->zpass_query = 1;
            } else if (a == ZB_ZPASS_ADDR)
                zpass_end(d, v);
            if (d->r300)
                (void)optics_r300_write(d->r300, a, v);
            if (d->r100)
                optics_r100_write(d->r100, a, v); /* the TCL ports under the R200's indices */
            else if (d->r200)
                optics_r200_write(d->r200, a, v);
        }
    }
}
static uint32_t reg_read_value(PtRadeon *d, uint32_t a);
static uint32_t reg_read(PtRadeon *d, uint32_t a) { /* development trace: first read of each register, with the value */
    uint32_t v = reg_read_value(d, a);
    if (a >= 0x2000 && a < 0x5000) {
        FILE *f = reg_log(0);
        if (f)
            fprintf(f, "r %04x %08x\n", a, v);
    } /* OPTICS_REG_LOG: CPU reads of 3D registers */
    if (optics_trace() && a < REG_BYTES) {
        static uint8_t seen[0x10000 / 4 / 8];
        unsigned i = a / 4;
        if (!(seen[i / 8] >> (i & 7) & 1)) {
            seen[i / 8] |= (uint8_t)(1u << (i & 7));
            fprintf(stderr, "optics-frontend: first read %#06x = %08x\n", a, v);
        }
    }
    return v;
}
static uint64_t
vline(const PtRadeon *d) { /* the beam's line: the visible lines, then 38 of blank, at 60 Hz guest time */
    return d->guest_ns % 16666667 * ((d->reg[CRTC_V_TOTAL_DISP / 4] >> 16 & 0xfff) + 1 + 38) / 16666667;
}
/* Value of a register read: live status registers (engine idle, CP pointers, vblank) are computed, the rest come
 * from the register file. */
static uint32_t reg_read_value(PtRadeon *d, uint32_t a) {
    if (a >= REG_BYTES)
        return 0;
    if (a == PCI_MIRROR + 0x5c)
        return rd32le(d->pci + 0x5c) & ~4u; /* AGP status: 1x/2x only (an observed value the driver accepts) */
    if (a >= PCI_MIRROR && a < PCI_MIRROR + 256)
        return rd32le(d->pci + (a - PCI_MIRROR));
    switch (a & ~3u) {
    case MM_DATA:
        return d->reg[MM_INDEX / 4] < REG_BYTES && (d->reg[MM_INDEX / 4] & ~3u) != MM_DATA
                       ? reg_read_value(d, d->reg[MM_INDEX / 4] & ~3u)
                       : 0;
    case CLOCK_CNTL_DATA:
        return d->pll[d->reg[CLOCK_CNTL_INDEX / 4] & 63];
    case CONFIG_MEMSIZE:
        return (uint32_t)(d->vram_bytes -
                          (4u << 20)); /* Unverified: 4 MiB less than the VRAM, an observed value the driver accepts */
    case 0x0100: /* CONFIG_APER_0_BASE, CONFIG_APER_1_BASE: where the two CPU apertures are in the GPU's space. A Mac's
                  * firmware puts the VRAM there at its PCI address, so the card's PCI address and this agree; here
                  * MC_FB_LOCATION starts at 0 until a driver moves it (Mac OS 9's classic NDRV does, to the PCI address),
                  * and this follows it: Mac OS 9's OpenGLRendererATI places its colour targets at this base plus their
                  * offset (u719: refused "outside GPU memory" while this read 0 and the VRAM sat at a0000000), and ATI's
                  * Resource Manager puts the AGP window after the second aperture. */
    case 0x0104:
        /* The first Radeons (R100): the CPU's addresses of the apertures as a Mac's firmware leaves them - at the PCI
         * BAR, aperture 0 linear and aperture 1 (the frame buffer's) swapped. Ptolemy keeps its frame buffer view in
         * aperture 0 (the ROM's SURFACE_CNTL swaps 32-bit words there; cpu_xor's R100 rule reads a region's INFO 23:22
         * for it for the same reason), so the Mac's linear aperture 0 is Ptolemy's aperture 1: APER_0 names BAR + VRAM,
         * APER_1 the BAR. Mac OS X 10.0.3's ATIRadeon maps all of its VRAM with withPhysicalAddress(CONFIG_APER_0_BASE,
         * CONFIG_MEMSIZE) (set_display_mode_and_vram, disassembly): at the GPU's 0 its surfaces were guest RAM - a
         * 400x304 YUV frame went over the kernel's BSS at 0x31a000 and Cheetah panicked (b6-133j, b6-133m); through the
         * swapping aperture the Setup Assistant movie's yuvs frames reached the GPU as 2vuy, green and magenta
         * (b6-133t); through the linear one its colours are right (b6-133w). 10.1's driver does not read these. */
        if (d->r100)
            return (rd32le(d->pci + 0x10) & ~0xfu) + ((a & 4) ? 0 : (uint32_t)d->vram_bytes);
        return (d->reg[MC_FB_LOCATION / 4] << 16) + ((a & 4) ? (uint32_t)d->vram_bytes : 0);
    case CONFIG_APER_SIZE: /* each of the two CPU apertures holds all of the VRAM. Linux's radeon takes its visible VRAM
                            * from this (r100_get_accessible_vram); 0 left it none: "Fatal error during GPU init", -12 */
        return (uint32_t)d->vram_bytes;
    case CP_CSQ_CNTL: /* PIO modes: the queue's free entries in the low bits (cp_pio) */
        if (cp_pio(d) && d->ring_ready) {
            uint32_t free = PIO_WORDS - 1 - ((d->pio_wptr - d->ring.rptr) & (PIO_WORDS - 1));
            /* An R100's three counts are a byte each (radeon_reg.h CSQ_CNT_PRIMARY 7:0, INDIRECT 15:8, INDIRECT2
             * 23:16). Mac OS X 10.1's submit_buffer waits for six in the first, 10.0.3's in the second - it read
             * CP_CSQ_CNTL nine million times there, nine waits run out (b6-013a E). All three report the queue. */
            if (d->r100)
                return (d->reg[a / 4] & 0xff000000u) | (free > 255 ? 255 : free) * 0x010101u;
            return (d->reg[a / 4] & ~0x1ffu) | free;
        }
        return d->reg[a / 4];
    case RBBM_STATUS: /* GUI_ACTIVE (bit 31, radeon_reg.h RBBM_ACTIVE) until the CP and every earlier GPU command are done */
        if (!d->cp_async && cp_pending(d))
            cp_run(d, 0); /* a CP thread reports its progress instead */
        d->stats.rbbm_reads++;
        return cp_busy(d) || (exec_ops.fence && exec_ops.fence(d->exec, d) != OPTICS_FENCE_DONE)
                       ? 0x80000040u
                       : 0x40u; /* 64 FIFO entries */
    case WAIT_UNTIL: /* a read: 2D_IDLECLEAN and 3D_IDLECLEAN (bits 16, 17) are status - the engines idle and their
                      * caches clean - once RBBM_STATUS is idle. ATI's drivers wait for both (disassembled: Leopard's
                      * ATIRadeon9700 spins up to 1001 polls; Mac OS 9's OpenGL renderer polls 100 times 1 ms apart, so
                      * a 0 here cost each glReadPixels 120 ms - Terminus' sun glare, 5 fps; b6-072a). */
        return reg_read_value(d, RBBM_STATUS) >> 31 ? 0 : 0x00030000u;
    case CRTC_VLINE_CRNT_VLINE:
        d->stats.vblank_reads++;
        return (uint32_t)vline(d) << 16;
    case GEN_INT_CNTL:
        return irq_get_cntl(d);
    case GEN_INT_STATUS:
        return irq_read_status(d);
    case CRTC_STATUS: {
        d->stats.vblank_reads++;
        pthread_mutex_lock(&d->irq_lock);
        uint32_t cs = d->crtc_status;
        pthread_mutex_unlock(&d->irq_lock);
        return cs | (vline(d) >= (d->reg[CRTC_V_TOTAL_DISP / 4] >> 16 & 0xfff) + 1
                             ? CRTC_VBLANK_NOW
                             : 0); /* in blank while the CRTC_VLINE model is past the visible lines */
    }
    case CP_RB_RPTR:
        return d->reg[CP_RB_RPTR / 4];
    default:
        return d->reg[(a & ~3u) / 4];
    }
}

/* ---- Command processor ---- */
static int optics_ring_read(void *o, uint32_t first, uint32_t words, void *le) {
    PtRadeon *d = o;
    if (cp_pio(d)) { /* the words as the driver wrote them to the data port */
        for (uint32_t k = 0; k < words; k++)
            for (unsigned b = 0; b < 4; b++)
                ((uint8_t *)le)[4 * k + b] = (uint8_t)(d->pio[(first + k) & (PIO_WORDS - 1)] >> (8 * b));
        return 0;
    }
    if (!gpu_copy(d, (uint64_t)d->reg[CP_RB_BASE / 4] + 4ull * first, le, 4ull * words, 0))
        return -1;
    cp_swap(d, le, 4ull * words);
    return 0;
}
/* Reads indirect-buffer words for the command stream, swapped as CP_RB_CNTL asks. */
static PtR2IoResult ib_read(void *o, uint64_t a, void *le, size_t n) {
    PtRadeon *d = o;
    if (!gpu_copy(d, a, le, n, 0))
        return PT_R2_IO_MAPPING;
    cp_swap(d, le, n);
    return PT_R2_IO_OK;
}
/* The draw builder's reads of vertices and indices from GPU memory. */
static int fetch_gpu(void *o, uint64_t gpu, void *buf, size_t n) {
    return gpu_copy(o, gpu, buf, n, 0);
}
/* Registers whose CP write tells the guest that earlier GPU work is complete: the scratch registers (and their
 * memory write-back) and the software interrupt. Completion effects are queued once, behind an accepted GPU prefix;
 * only capacity/backpressure holds the whole packet unexecuted. Later GPU work is ordered on the same Metal queue.
 * Other WAIT_UNTIL conditions are not modelled by this GPU-idle completion contract. */
static int completion_register(uint32_t a, uint32_t v) {
    return (a >= SCRATCH_REG0 && a < SCRATCH_REG0 + 32) || (a == GEN_INT_STATUS && (v & INT_SW_FIRE));
}
/* A later CP acknowledge must not overtake the SW interrupt it acknowledges. */
static int ordered_completion(uint32_t a, uint32_t v) {
    return completion_register(a, v) || a == GEN_INT_STATUS;
}
/* OPTICS_STRICT=1 (development): any refused packet, draw or blit fails the device instead of being skipped. */
static int strict(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("OPTICS_STRICT") && atoi(getenv("OPTICS_STRICT"));
    return on;
}
/* R3xx-R5xx Acceleration Guide 1.5, sections 6.2.2 and 6.2.2.9.
 * This profile uses the renderer's canonical linear VRAM for macro-only surfaces;
 * physical tile reinterpretation, microtiles, clipping and other ROPs are refused. */
/* 0x1B (BITBLT_MULTI without CNTL) carries rectangles only and uses the 2D state in force, as the preceding CNTL
 * packet left it: DP_GUI_MASTER_CNTL and the pitch/offset it selected (one or two follow each 0x9B). */
/* Destination clipping (GMC bit 3): the rectangle cut to the scissor tl/br (right and bottom exclusive), the source
 * moved with it; 0 when nothing is left. Leopard's window server sends clipped copies (the owner's session: 47 refused). */
static int clip_copy(uint32_t g, uint32_t tl, uint32_t br, unsigned *sx, unsigned *sy, unsigned *dx, unsigned *dy,
                     unsigned *w, unsigned *h) {
    if (!(g & 8))
        return 1;
    unsigned l = tl & 0x3fff, t = tl >> 16 & 0x3fff, r = br & 0x3fff, b = br >> 16 & 0x3fff;
    if (*dx < l) {
        unsigned c = l - *dx;
        if (c >= *w)
            return 0;
        *sx += c;
        *dx += c;
        *w -= c;
    }
    if (*dy < t) {
        unsigned c = t - *dy;
        if (c >= *h)
            return 0;
        *sy += c;
        *dy += c;
        *h -= c;
    }
    if (*dx + *w > r) {
        if (r <= *dx)
            return 0;
        *w = r - *dx;
    }
    if (*dy + *h > b) {
        if (b <= *dy)
            return 0;
        *h = b - *dy;
    }
    return 1;
}
/* Source clipping (GMC bit 2, CNTL packets only): the rectangle cut to SRC_SC_BOTTOM_RIGHT (right and bottom exclusive,
 * as the destination's), the destination cut with it; 0 when nothing is left. Mac OS 9's OpenGLRendererATI presents its
 * back buffer with it on the Radeon 9000 (u715: 9 words, GMC 52cc36ff). */
static int clip_source(uint32_t g, uint32_t sbr, unsigned sx, unsigned sy, unsigned *w, unsigned *h) {
    unsigned r = sbr & 0x3fff, b = sbr >> 16 & 0x3fff;
    if (!(g & 4))
        return 1;
    if (sx >= r || sy >= b)
        return 0;
    if (sx + *w > r)
        *w = r - sx;
    if (sy + *h > b)
        *h = b - sy;
    return 1;
}
/* CNTL_PAINT_MULTI (packet3 0x9A): the Radeon 9000 driver clears a GL colour buffer with it (u378: GMC 02f036da,
 * DST_PITCH_OFFSET, SC_TOP_LEFT and SC_BOTTOM_RIGHT, the brush colour, then x << 16 | y and w << 16 | h a rectangle).
 * Solid-colour PATCOPY only; each rectangle, clipped, is one 2D fill. Without GMC bit 1 the destination is
 * DEFAULT_PITCH_OFFSET: Jaguar's window server fills its desktop and what a moved window uncovers so (u497, GMC
 * 52f036d0); refused, the boot console stayed behind the installer and windows left trails. Bit 30 (WR_MSK_DIS)
 * writes DP_WRITE_MASK as in bitblt_multi. 0: not taken (the caller refuses the packet). */
static int paint_multi(PtRadeon *d, const PtR2Pm4Packet *p) {
    uint32_t g, dst = d->reg[DEFAULT_PITCH_OFFSET / 4], tl = d->reg[SC_TOP_LEFT / 4], br = d->reg[SC_BOTTOM_RIGHT / 4], col;
    unsigned k = 1;
    if (!pt_r2_pm4_word(p, 0, &g) || (g & 0x88000005u) || (g >> 4 & 15) != 13 || (g >> 16 & 255) != 0xf0 ||
        !dst_bytes(g >> 8 & 15))
        return 0;
    if ((g & 2) && !pt_r2_pm4_word(p, k++, &dst))
        return 0;
    if ((g & 8) && (!pt_r2_pm4_word(p, k++, &tl) || !pt_r2_pm4_word(p, k++, &br)))
        return 0;
    if (!pt_r2_pm4_word(p, k++, &col) || k >= p->words || (p->words - k) % 2 || dst & 0x80000000u || !(dst >> 22 & 255))
        return 0;
    for (unsigned j = k; j < p->words; j += 2) {
        uint32_t xy, wh;
        pt_r2_pm4_word(p, j, &xy);
        pt_r2_pm4_word(p, j + 1, &wh);
        if (!(wh >> 16) || !(wh & 65535) || xy >> 16 > 8191 || (xy & 65535) > 8191 || wh >> 16 > 16383 ||
            (wh & 65535) > 16383)
            return 0;
    }
    uint32_t held = d->reg[DST_PITCH_OFFSET / 4]; /* the destination goes in as if GMC bit 1 named it */
    reg_write(d, DP_GUI_MASTER_CNTL, (g | 2) & ~8u, 1);
    reg_write(d, DST_PITCH_OFFSET, dst, 1);
    reg_write(d, DP_BRUSH_FRGD_CLR, col, 1);
    if (g & (1u << 30))
        reg_write(d, DP_WRITE_MASK, 0xffffffffu, 1);
    if (g & 8) {
        reg_write(d, SC_TOP_LEFT, tl, 1);
        reg_write(d, SC_BOTTOM_RIGHT, br, 1);
    }
    int ok = 1;
    for (unsigned j = k; j < p->words && ok; j += 2) {
        uint32_t xy, wh;
        pt_r2_pm4_word(p, j, &xy);
        pt_r2_pm4_word(p, j + 1, &wh);
        unsigned x = xy >> 16, y = xy & 65535, w = wh >> 16, h = wh & 65535, sx = x, sy = y;
        if (!clip_copy(g, tl, br, &sx, &sy, &x, &y, &w, &h))
            continue;
        d->reg[DST_Y_X / 4] = y << 16 | x;
        d->reg[DST_HEIGHT_WIDTH / 4] = h << 16 | w;
        uint64_t refused = d->stats.blits_refused;
        blit(d, 0); /* a fill: blit's CP rectangle mode reads its rows from a copy's source */
        ok = d->stats.blits_refused == refused;
    }
    d->reg[DP_GUI_MASTER_CNTL / 4] = g; /* the state in force is the packet's GMC */
    if (!(g & 2))
        reg_write(d, DST_PITCH_OFFSET, held, 1); /* not the packet's to change */
    return ok;
}
/* Mac OS 9's ATI Graphics Accelerator (Radeon 9000, u718) draws QuickDraw with three more CNTL packets, executed here
 * on the CPU, a row at a time through gpu_copy:
 * - 91h CNTL_PAINT: GMC, [DST_PITCH_OFFSET], [SC_TOP_LEFT, SC_BOTTOM_RIGHT], the brush, then the corners y << 16 | x,
 *   the bottom-right one exclusive (its low half reaches 1024: it is x). The brush is a colour (datatype 13) or an
 *   8x8 pattern of one bit: the background and the foreground (datatype 0) or the foreground alone, the destination
 *   left where the pattern is 0 (datatype 1), then two words of rows and, with GMC bit 31, BRUSH_Y_X. The
 *   Accelerator (disassembled: its two pattern fills) stores QuickDraw's eight pattern bytes in their order, the
 *   bits of each reversed: row 0 is the low byte of the first word, bit 0 the left pixel. Its BRUSH_Y_X is
 *   portBits.bounds.left & 7 (accl 4 at 45e1ch: lha 0x6e, the value it subtracts from the local corners), y 0:
 *   QuickDraw lays a pattern from the local origin, so the card's column is (x + BRUSH_X) & 7 and its row
 *   (y + BRUSH_Y) & 7 (MacBench's arcs: 22.8M packets refused before c241). Any ROP3 of brush and destination: PATCOPY f0h fills; 50h with a grey pattern and white inverts every other pixel -
 *   QuickDraw's outline of a window being dragged (u718, 142 packets a session);
 * - 94h CNTL_HOSTDATA_BLT: GMC, [DST_PITCH_OFFSET], [SC_TOP_LEFT, SC_BOTTOM_RIGHT], foreground, background, DST_Y_X,
 *   DST_HEIGHT_WIDTH, the count of data words, the data. Colour: a pixel a word, in hostdata_word's byte order. Mono:
 *   one stream of bits across the rows (a 16x16 mask is 8 words), each word swapped, bit 31 first (an icon mask's rows
 *   come out round only so), foreground and background (datatype 0) or the foreground over the destination (1). ATI's
 *   scissor words carry left and right only (top and bottom 0): a scissor without rows clips no rows;
 * - 9Ch CNTL_TRANS_BITBLT: GMC, SRC_PITCH_OFFSET, DST_PITCH_OFFSET, CLR_CMP_CNTL, CLR_CMP_CLR_SRC, CLR_CMP_MASK, then as
 *   in 9Bh x << 16 | y source and destination and w << 16 | h (the startup screen's extension icons land in a row at
 *   y 728, 40 apart). CLR_CMP_CNTL 01000004 (source, equal): a source pixel equal to the colour under the mask is
 *   skipped. At 16 bits as well: Combat Mission's text over its 3D view (GMC 42cc33f3, key 0, 8x1 rows; 34 packets refused
 *   in a session of the owner's, 7.12).
 * 94h and 9Ch take any ROP3 of source and destination (QuickDraw's srcOr, srcXor, srcBic, notSrc... in MacBench's
 * CopyBits tests; before c241 only CCh, the rest dropped unseen). DP_WRITE_MASK applies unless GMC bit 30 (an icon's colour goes in under 00ffffff, its mask kept in the alpha). Anything
 * else (other depths, ROPs, brushes, source clipping, tiled surfaces) is refused as before. 0: not taken. */
static int cntl_word(const PtR2Pm4Packet *p, unsigned *k, uint32_t *v) {
    return pt_r2_pm4_word(p, (*k)++, v);
}
/* A ROP3 without a source: its bit P << 2 | D (and the twin for S = 1), for each bit of brush P and destination D. */
static uint32_t cntl_rop(unsigned rop, uint32_t p, uint32_t d) {
    return (rop & 1 ? ~p & ~d : 0) | (rop & 2 ? ~p & d : 0) | (rop & 16 ? p & ~d : 0) | (rop & 32 ? p & d : 0);
}
/* A ROP3 without a brush (P = 0): its bit S << 1 | D. */
static uint32_t cntl_rop_sd(unsigned rop, uint32_t s, uint32_t d) {
    return (rop & 1 ? ~s & ~d : 0) | (rop & 2 ? ~s & d : 0) | (rop & 4 ? s & ~d : 0) | (rop & 8 ? s & d : 0);
}
static uint32_t px_rd(const uint8_t *q, unsigned bpp) { /* a pixel of 4, 2 or 1 bytes, little-endian in VRAM */
    return bpp == 4 ? rd32le(q) : bpp == 2 ? (uint32_t)(q[0] | q[1] << 8) : q[0];
}
/* A pixel of 4, 2 or 1 bytes, little-endian in VRAM (px_rd's other half). */
static void px_wr(uint8_t *q, unsigned bpp, uint32_t v) {
    if (bpp == 4)
        wr32le(q, v);
    else if (bpp == 2)
        q[0] = (uint8_t)v, q[1] = (uint8_t)(v >> 8);
    else
        q[0] = (uint8_t)v;
}
/* CNTL_PAINT (91h), CNTL_HOSTDATA_BLT (94h) and CNTL_TRANS_BITBLT (9Ch) - the 2D packets of Mac OS 9's ATI Graphics
 * Accelerator - in the forms that driver sends, at 32, 16 or 8 bits a pixel. 0: another form; the caller handles the
 * packet as before. */
static int cntl_2d(PtRadeon *d, const PtR2Pm4Packet *p) {
    uint32_t g, src = d->reg[DEFAULT_PITCH_OFFSET / 4], dst = src, tl = 0, br = 0, a, b, c;
    unsigned k = 1, op = p->opcode, dt, bpp, type; /* also 16 bits (ARGB1555, RGB565: UT on ATI RAVE) and 8 bits */
    if (!pt_r2_pm4_word(p, 0, &g) || (g & 0x08004004u) || (g >> 31 && op != 0x91))
        return 0;
    /* 8 bits: Mac OS 9 in 256 colours (b6-125i: every fill and upload of the screen was refused, 1127 packets in a
     * minute, and the windows lost their pictures) */
    type = g >> 8 & 15;
    if (type != 6 && type != 4 && type != 3 && type != 2)
        return 0;
    bpp = dst_bytes(type);
    dt = g >> 12 & 3;
    if (op == 0x91 ? (((g >> 4 & 15) != 13 && (g >> 4 & 15) > 1) || (g >> 18 & 0x33) != (g >> 16 & 0x33) || (g & 1))
        : op == 0x94 ? ((g >> 4 & 15) != 15 || ((g >> 16 ^ g >> 20) & 15) || (g >> 24 & 7) != 3 || dt == 2 || (g & 1))
                     : ((g >> 4 & 15) != 15 || ((g >> 16 ^ g >> 20) & 15) || (g >> 24 & 7) != 2 || dt != 3 || (g & (1u << 28))))
        return 0;
    if (((g & 1) && !cntl_word(p, &k, &src)) || ((g & 2) && !cntl_word(p, &k, &dst)) ||
        ((g & 8) && (!cntl_word(p, &k, &tl) || !cntl_word(p, &k, &br))) || ((src | dst) & 0xc0000000u))
        return 0;
    uint64_t soff = (uint64_t)(src & 0x3fffffu) << 10, doff = (uint64_t)(dst & 0x3fffffu) << 10;
    unsigned sp = (src >> 22 & 255) * 64, dp = (dst >> 22 & 255) * 64;
    unsigned cl = 0, ct = 0, cr = 16384, cb = 16384; /* the scissor: x left/right, y top/bottom (exclusive) */
    if (g & 8) {
        cl = tl & 0x3fff, cr = br & 0x3fff;
        if ((br >> 16 & 0x3fff) > (tl >> 16 & 0x3fff))
            ct = tl >> 16 & 0x3fff, cb = br >> 16 & 0x3fff;
    }
    uint32_t full = bpp == 4 ? 0xffffffffu : (1u << 8 * bpp) - 1, mask = (g & (1u << 30)) ? full : d->reg[DP_WRITE_MASK / 4] & full;
    uint8_t *row = NULL, *srcbuf = NULL;
    int ok = 0;
    if (!dp)
        return 0;
    if (op == 0x91) { /* the brush, then the corners */
        uint32_t col, back = 0, pat[2] = {0xffffffffu, 0xffffffffu}, origin = 0;
        unsigned rop = g >> 16 & 255, brush = g >> 4 & 15;
        int read = mask != full || brush == 1 || (rop >> 1 & 0x55) != (rop & 0x55); /* the destination counts */
        if ((!brush && !cntl_word(p, &k, &back)) || !cntl_word(p, &k, &col) ||
            (brush != 13 && (!cntl_word(p, &k, &pat[0]) || !cntl_word(p, &k, &pat[1]))) ||
            (g >> 31 && !cntl_word(p, &k, &origin)) || !cntl_word(p, &k, &a) || !cntl_word(p, &k, &b) ||
            k != p->words)
            return 0;
        unsigned x0 = a & 0x3fff, y0 = a >> 16 & 0x3fff, x1 = b & 0x3fff, y1 = b >> 16 & 0x3fff;
        x0 = x0 > cl ? x0 : cl, y0 = y0 > ct ? y0 : ct, x1 = x1 < cr ? x1 : cr, y1 = y1 < cb ? y1 : cb;
        if (x1 <= x0 || y1 <= y0)
            return 1;
        if ((uint64_t)x1 * bpp > dp || !(row = malloc((size_t)(x1 - x0) * bpp)))
            return 0;
        for (unsigned y = y0; y < y1; y++) {
            uint64_t at = doff + (uint64_t)y * dp + (uint64_t)x0 * bpp;
            unsigned py = (y + (origin >> 8)) & 7, bits = pat[py >> 2] >> (py & 3) * 8 & 255; /* the pattern's row */
            if (read && !gpu_copy(d, at, row, (size_t)(x1 - x0) * bpp, 0))
                goto out;
            for (unsigned x = x0; x < x1; x++) {
                uint8_t *q = row + bpp * (x - x0);
                uint32_t old = read ? px_rd(q, bpp) : 0, on = bits >> ((x + origin) & 7) & 1;
                if (on || !brush)
                    px_wr(q, bpp, (old & ~mask) | (cntl_rop(rop, on ? col : back, old) & mask));
            }
            if (!gpu_copy(d, at, row, (size_t)(x1 - x0) * bpp, 1))
                goto out;
        }
        d->stats.blit_bytes += (uint64_t)(x1 - x0) * (y1 - y0) * bpp;
        ok = 1;
    } else if (op == 0x94) { /* foreground, background, DST_Y_X, DST_HEIGHT_WIDTH, count, data */
        uint32_t fg, bg, n, m = mask, rop = g >> 16 & 15;
        if (!cntl_word(p, &k, &fg) || !cntl_word(p, &k, &bg) || !cntl_word(p, &k, &a) || !cntl_word(p, &k, &b) ||
            !cntl_word(p, &k, &n))
            return 0;
        unsigned dx = a & 0x3fff, dy = a >> 16 & 0x3fff, w = b & 0x3fff, h = b >> 16 & 0x3fff;
        /* colour data: a pixel a word at 32 bits, two at 16, four at 8 (the first in the high part), as one stream */
        uint64_t need = dt == 3 ? ((uint64_t)w * h * bpp + 3) / 4 : ((uint64_t)w * h + 31) / 32;
        if (!w || !h || n != need || k + n != p->words)
            return 0;
        unsigned x0 = dx > cl ? dx : cl, x1 = dx + w < cr ? dx + w : cr;
        if (x1 <= x0)
            return 1;
        if ((uint64_t)x1 * bpp > dp || !(row = malloc((size_t)(x1 - x0) * bpp)))
            return 0;
        for (unsigned y = 0; y < h; y++) {
            if (dy + y < ct || dy + y >= cb)
                continue;
            uint64_t at = doff + (uint64_t)(dy + y) * dp + (uint64_t)x0 * bpp;
            if ((m != full || dt == 1 || rop != 12) && !gpu_copy(d, at, row, (size_t)(x1 - x0) * bpp, 0))
                goto out;
            for (unsigned x = x0; x < x1; x++) {
                uint64_t i = (uint64_t)y * w + (x - dx);
                uint8_t *q = row + bpp * (x - x0);
                uint32_t v, px, old = m != full || dt == 1 || rop != 12 ? px_rd(q, bpp) : 0;
                pt_r2_pm4_word(p, k + (unsigned)(dt == 3 ? i * bpp / 4 : i / 32), &v);
                if (dt == 3)
                    px = __builtin_bswap32(v) >> (32 - 8 * bpp * (1 + i % (4 / bpp))) & full; /* the first the highest */
                else if (__builtin_bswap32(v) >> (31 - i % 32) & 1)
                    px = fg;
                else if (dt == 0)
                    px = bg;
                else
                    continue;
                px_wr(q, bpp, (old & ~m) | (cntl_rop_sd(rop, px, old) & m));
            }
            if (!gpu_copy(d, at, row, (size_t)(x1 - x0) * bpp, 1))
                goto out;
        }
        d->stats.blit_bytes += (uint64_t)(x1 - x0) * h * bpp;
        ok = 1;
    } else { /* CLR_CMP_CNTL, its colour and mask, then rectangles */
        uint32_t cmp, ref, cm;
        if (!sp || !cntl_word(p, &k, &cmp) || !cntl_word(p, &k, &ref) || !cntl_word(p, &k, &cm) || cmp != 0x01000004u ||
            k >= p->words || (p->words - k) % 3)
            return 0;
        for (ok = 1; ok && k < p->words;) {
            cntl_word(p, &k, &a), cntl_word(p, &k, &b), cntl_word(p, &k, &c);
            unsigned sx = a >> 16, sy = a & 0xffff, dx = b >> 16, dy = b & 0xffff, w = c >> 16, h = c & 0xffff;
            if (!w || !h || w > 4096 || h > 4096 || (uint64_t)(sx + w) * bpp > sp || (uint64_t)(dx + w) * bpp > dp) {
                ok = 0;
                break;
            }
            free(srcbuf);
            free(row);
            row = NULL;
            if (!(srcbuf = malloc((size_t)w * h * bpp)) || !(row = malloc((size_t)w * bpp))) {
                ok = 0;
                break;
            }
            for (unsigned y = 0; y < h && ok; y++) /* the whole source first: the two may share a surface */
                ok = gpu_copy(d, soff + (uint64_t)(sy + y) * sp + (uint64_t)sx * bpp, srcbuf + (size_t)y * w * bpp, (size_t)w * bpp, 0);
            for (unsigned y = 0; y < h && ok; y++) {
                if (dy + y < ct || dy + y >= cb)
                    continue;
                unsigned x0 = dx > cl ? dx : cl, x1 = dx + w < cr ? dx + w : cr;
                if (x1 <= x0)
                    break;
                uint64_t at = doff + (uint64_t)(dy + y) * dp + (uint64_t)x0 * bpp;
                if (!(ok = gpu_copy(d, at, row, (size_t)(x1 - x0) * bpp, 0)))
                    break;
                for (unsigned x = x0; x < x1; x++) {
                    uint32_t s = px_rd(srcbuf + ((size_t)y * w + (x - dx)) * bpp, bpp), old = px_rd(row + bpp * (x - x0), bpp);
                    if ((s & cm) != (ref & cm))
                        px_wr(row + bpp * (x - x0), bpp, (old & ~mask) | (cntl_rop_sd(g >> 16 & 15, s, old) & mask));
                }
                ok = gpu_copy(d, at, row, (size_t)(x1 - x0) * bpp, 1);
                d->stats.blit_bytes += (uint64_t)(x1 - x0) * bpp;
            }
        }
    }
    if (ok)
        d->stats.blits++;
out:
    free(row);
    free(srcbuf);
    return ok;
}
/* PM4 BITBLT_MULTI: several screen-to-screen rectangles in one packet, clipped to the scissor. */
static int bitblt_multi(PtRadeon *d, const PtR2Pm4Packet *p) {
    int cntl = p->opcode & 0x80;
    uint32_t g, src, dst, tl = d->reg[SC_TOP_LEFT / 4], br = d->reg[SC_BOTTOM_RIGHT / 4], sbr = 0;
    unsigned k = cntl ? 1 : 0;
    if (!cntl)
        g = d->reg[DP_GUI_MASTER_CNTL / 4];
    else if (!pt_r2_pm4_word(p, 0, &g))
        return 0;
    if ((g >> 12 & 3) != 3 || (g >> 4 & 15) != 15 || (g & 0x88000000u) || ((g & 4) && !cntl) ||
        ((g >> 16 ^ g >> 20) & 15) || (g >> 24 & 7) != 2) /* any ROP3 of source and destination (c241) */
        return 0;
    src = dst = d->reg[DEFAULT_PITCH_OFFSET / 4];
    if (g & 1) {
        if (!cntl)
            src = d->reg[SRC_PITCH_OFFSET / 4];
        else if (!pt_r2_pm4_word(p, k++, &src))
            return 0;
    }
    if (g & 2) {
        if (!cntl)
            dst = d->reg[DST_PITCH_OFFSET / 4];
        else if (!pt_r2_pm4_word(p, k++, &dst))
            return 0;
    }
    if ((g & 4) && !pt_r2_pm4_word(p, k++, &sbr))
        return 0;
    if ((g & 8) && cntl && (!pt_r2_pm4_word(p, k++, &tl) || !pt_r2_pm4_word(p, k++, &br)))
        return 0;
    unsigned bytes = dst_bytes(g >> 8 & 15);
    if (!bytes || (src | dst) & 0x80000000u || k >= p->words || (p->words - k) % 3)
        return 0;
    uint32_t so = (src & 0x3fffffu) << 10, sp = (src >> 22 & 255) * 64, doff = (dst & 0x3fffffu) << 10,
             dp = (dst >> 22 & 255) * 64;
    if (!sp || !dp)
        return 0;
    for (unsigned j = k; j < p->words; j += 3) {
        uint32_t s, t, wh;
        pt_r2_pm4_word(p, j, &s);
        pt_r2_pm4_word(p, j + 1, &t);
        pt_r2_pm4_word(p, j + 2, &wh);
        unsigned sx = s >> 16, sy = s & 65535, dx = t >> 16, dy = t & 65535, w = wh >> 16, h = wh & 65535;
        if (!w || !h || sx > 8191 || sy > 8191 || dx > 8191 || dy > 8191 || w > 16383 || h > 16383)
            return 0;
        if (!clip_source(g, sbr, sx, sy, &w, &h) || !clip_copy(g, tl, br, &sx, &sy, &dx, &dy, &w, &h))
            continue;
        if ((uint64_t)(sx + w) * bytes > sp || (uint64_t)(dx + w) * bytes > dp || (uint64_t)w * h * bytes > (64u << 20))
            return 0;
        /* All spans must be VRAM in the canonical profile; no GART remap can redirect a copy. */
        uint64_t s0, t0, s1, t1;
        if (!optics_frontend_vram_offset(d, (uint64_t)so + (uint64_t)sy * sp + sx * bytes, &s0) ||
            !optics_frontend_vram_offset(d, (uint64_t)doff + (uint64_t)dy * dp + dx * bytes, &t0) ||
            !optics_frontend_vram_offset(d, (uint64_t)so + (uint64_t)(sy + h - 1) * sp + (sx + w) * bytes - 1, &s1) ||
            !optics_frontend_vram_offset(d, (uint64_t)doff + (uint64_t)(dy + h - 1) * dp + (dx + w) * bytes - 1, &t1))
            return 0;
    }
    /* blit() itself refuses clipping: the rectangles arrive cut, and GMC bit 3 is dropped for them. */
    if (cntl) {
        reg_write(d, DP_GUI_MASTER_CNTL, g & ~0xcu, 1);
        if (g & 1)
            reg_write(d, SRC_PITCH_OFFSET, src, 1);
        if (g & 2)
            reg_write(d, DST_PITCH_OFFSET, dst, 1);
        if (g & (1u << 30))
            reg_write(d, DP_WRITE_MASK, 0xffffffffu, 1);
        if (g & 8) {
            reg_write(d, SC_TOP_LEFT, tl, 1);
            reg_write(d, SC_BOTTOM_RIGHT, br, 1);
        }
    } else if (g & 8)
        d->reg[DP_GUI_MASTER_CNTL / 4] = g & ~8u;
    int ok = 1;
    for (unsigned j = k; j < p->words && ok; j += 3) {
        uint32_t s, t, wh;
        pt_r2_pm4_word(p, j, &s);
        pt_r2_pm4_word(p, j + 1, &t);
        pt_r2_pm4_word(p, j + 2, &wh);
        unsigned sx = s >> 16, sy = s & 65535, dx = t >> 16, dy = t & 65535, w = wh >> 16, h = wh & 65535;
        if (!clip_source(g, sbr, sx, sy, &w, &h) || !clip_copy(g, tl, br, &sx, &sy, &dx, &dy, &w, &h))
            continue;
        d->reg[SRC_Y_X / 4] = sy << 16 | sx;
        d->reg[DST_Y_X / 4] = dy << 16 | dx;
        d->reg[DST_HEIGHT_WIDTH / 4] = h << 16 | w;
        uint64_t refused = d->stats.blits_refused;
        blit(d, 1);
        ok = d->stats.blits_refused == refused;
    }
    if (g & 8)
        d->reg[DP_GUI_MASTER_CNTL / 4] = g; /* the state in force keeps its clipping bit */
    return ok;
}
/* Deferred guest completion: a completion write whose earlier GPU work still runs is recorded with a timeline fence
 * covering every job issued so far, and published (reg_write: register, scratch write-back, SW interrupt) in order once
 * that work completed successfully; a failed batch never publishes and fails the device. The CP meanwhile continues:
 * later GPU work is ordered after it on the same queue, its inputs are snapshots taken at decode, and every CPU, 2D,
 * fetch or scanout consumer of GPU-produced bytes materializes them first. RPTR is acceptance, not completion. */
static void publish_completions(PtRadeon *d) {
    if (!d->defer_count)
        return;
    if (exec_ops.poll && exec_ops.poll(d->exec, d)) {
        failed(d, "GPU completion poll");
        return;
    }
    while (d->defer_count) {
        unsigned i = d->defer_head;
        PtR2TimelineResult r = pt_r2_fence_poll(d->tl, d->defer[i].fence);
        if (r == PT_R2_PENDING)
            break;
        (void)pt_r2_fence_release(d->tl, d->defer[i].fence);
        d->defer_head = (i + 1) % DEFER_MAX;
        d->defer_count--;
        d->cp_progress++;
        if (r != PT_R2_READY) {
            failed(d, "GPU work before a completion fence failed");
            d->defer_count = 0;
            break;
        }
        DeferredCompletion *c = &d->defer[i];
        int query = c->a == ZB_ZPASS_ADDR;
        uint32_t value = c->v;
        if (query) { /* the executor's count for query c->v, in the order the driver's lwz reads (unverified) */
            uint64_t n = 0;
            if (exec_ops.query(d->exec, d, c->v, &n))
                n = 0;
            value = __builtin_bswap32((uint32_t)(n < 0xfffffffeu ? n : 0xfffffffeu));
            query_counted(d, c->v, n);
        }
        if (query || (c->a >= SCRATCH_REG0 && c->a < SCRATCH_REG0 + 32)) {
            /* Validate ownership before the first byte changes, including a split mapping. */
            for (unsigned k = 0; k < c->spans; k++)
                if (!c->destination[k].ram &&
                    own_check(d, (uint64_t)(c->destination[k].p - d->vram), c->destination[k].n, 1))
                    return;
            uint8_t bytes[4];
            wr32le(bytes, value);
            size_t at = 0;
            atomic_thread_fence(memory_order_release);
            for (unsigned k = 0; k < c->spans; k++) {
                Span s = c->destination[k];
                memcpy(s.p, bytes + at, s.n);
                at += s.n;
                if (s.ram && d->config.ram_written)
                    d->config.ram_written(d->config.map_opaque, (uint64_t)(s.p - d->config.ram.bytes), s.n);
            }
            if (c->spans) {
                d->stats.writebacks++;
                if (wb_hook)
                    wb_hook(wb_opaque,
                            c->destination[0].ram ? (uint64_t)(c->destination[0].p - d->config.ram.bytes) : UINT64_MAX,
                            value);
            }
            if (!query)
                d->reg[c->a / 4] = c->v;
        } else
            reg_write(d, c->a, c->v, 1);
    }
    d->cp_wait = d->defer_count != 0 || d->held;
}
static void defer_completion(PtRadeon *d, uint32_t a, uint32_t v) { /* capacity checked by admit_completion */
    unsigned i = (d->defer_head + d->defer_count) % DEFER_MAX;
    DeferredCompletion c = {.a = a, .v = v};
    if (a >= SCRATCH_REG0 && a < SCRATCH_REG0 + 32 && (d->reg[SCRATCH_UMSK / 4] >> ((a - SCRATCH_REG0) / 4) & 1)) {
        uint64_t gpu = (uint64_t)d->reg[SCRATCH_ADDR / 4] + a - SCRATCH_REG0;
        for (size_t left = 4; left;) {
            Span s;
            if (!translate(d, gpu, &s) || !s.n) {
                failed(d, "completion write-back mapping");
                return;
            }
            if (s.n > left)
                s.n = left;
            c.destination[c.spans++] = s;
            gpu += s.n;
            left -= s.n;
        }
    }
    if (pt_r2_fence_create(d->tl, d->issued, &c.fence) != PT_R2_READY) {
        failed(d, "completion ledger");
        return;
    }
    d->defer[i] = c;
    d->defer_count++;
    d->stats.completions_deferred++;
    d->cp_wait = 1;
}
/* An occlusion query's result word, published once the fence over its draws completed. 0 = queued; nonzero: the caller
 * writes the estimate now (queue full, no timeline, unmapped address). */
static int defer_query(PtRadeon *d, uint32_t address, uint32_t query) {
    if (!d->tl || d->defer_count >= DEFER_MAX)
        return 1;
    DeferredCompletion c = {.a = ZB_ZPASS_ADDR, .v = query};
    uint64_t gpu = address & ~3u;
    for (size_t left = 4; left;) {
        Span s;
        if (!translate(d, gpu, &s) || !s.n)
            return 1;
        if (s.n > left)
            s.n = left;
        c.destination[c.spans++] = s;
        gpu += s.n;
        left -= s.n;
    }
    if (exec_ops.fence && exec_ops.fence(d->exec, d) == OPTICS_FENCE_FAILED) {
        failed(d, "GPU work before an occlusion query failed");
        return 0;
    } /* commits them */
    if (pt_r2_fence_create(d->tl, d->issued, &c.fence) != PT_R2_READY)
        return 1;
    unsigned i = (d->defer_head + d->defer_count) % DEFER_MAX;
    d->defer[i] = c;
    d->defer_count++;
    d->cp_wait = 1;
    return 0;
}
/* OPTICS_EARLY_FENCE=0 (diagnostic): completions wait for the GPU instead of being published when the CP reaches
 * them. */
static int early_completion(void) {
    static int early = -1;
    if (early < 0) {
        const char *v = getenv("OPTICS_EARLY_FENCE");
        early = !v || atoi(v) != 0;
        if (!early)
            fprintf(stderr, "optics-frontend: OPTICS_EARLY_FENCE=0: completion waits for the GPU\n");
    }
    return early;
}
/* ring/IB execute codes: 0 admitted (publish now), 3 admitted with deferred completion writes, 1 busy, 2 failed */
static int admit_completion(PtRadeon *d, unsigned writes) {
    /* Completion is published when the CP reaches it (as AMD's CP does for SCRATCH: "the CP got here"),
     * not when Metal finished. Sound by the contract above: the GPU work before it is already decoded with snapshot
     * inputs, ordered on one queue, and every consumer of GPU-produced bytes materializes them (commit + wait) first.
     * That holds while the GPU writes guest RAM (GART) only synchronously: a target there is written back before its draw
     * returns (frontend_metal.mm import_ram), since no CPU read of guest RAM traps. The executor then commits per batch
     * (OPTICS_COMMIT_DRAWS), at scanout and at materialize, not per guest fence (Xbench Spinning Squares: one fence and one
     * Metal commit per draw kept four batches in flight, about 24 fps). Diagnostic switches: OPTICS_EARLY_FENCE=0 restores
     * the deferred completion; OPTICS_FENCE_BLOCK=1 holds the CP at the packet until the GPU completed. */
    static int block = -1;
    int early = early_completion();
    if (block < 0) {
        block = getenv("OPTICS_FENCE_BLOCK") && atoi(getenv("OPTICS_FENCE_BLOCK"));
        if (block)
            fprintf(stderr, "optics-frontend: OPTICS_FENCE_BLOCK diagnostic: the CP waits at completion packets\n");
    }
    if (!exec_ops.fence || (early && !d->defer_count))
        return 0; /* behind a deferred write (a query word): keep the order */
    /* Arm before submission/poll: a fast callback must not fall between observing PENDING and enabling its wake. */
    int was_held = d->held;
    d->held = 1;
    d->cp_wait = 1;
    int r = exec_ops.fence(d->exec, d); /* commits the covered prefix */
    if (r == OPTICS_FENCE_FAILED) {
        failed(d, "GPU work before a completion fence failed");
        return 2;
    }
    publish_completions(d);
    if (d->stats.failed)
        return 2;
    if (r == OPTICS_FENCE_DONE && !d->defer_count) {
        d->held = 0;
        d->cp_wait = 0;
        return 0;
    }
    if (writes > DEFER_MAX) {
        failed(d, "completion packet exceeds deferred queue capacity");
        return 2;
    }
    if (!block && d->tl && DEFER_MAX - d->defer_count >= writes) {
        d->held = 0;
        return 3;
    } /* defer_completion keeps cp_wait */
    if (!was_held)
        d->stats.fence_waits++;
    d->held = 1;
    d->cp_wait = 1;
    return 1; /* the whole packet stays in the ring/IB, unexecuted */
}
/* One draw: built from the packet payload (IMMD_2/VBUF_2/INDX_2 words) against the register state and run by the
 * executor. 0, or 2 to stop the CP (a GPU failure; OPTICS_STRICT=1 also for a refused draw); with defer (a whole draw
 * packet), 1 while its shader compiles: the packet stays and the CP waits on cp_wait without the lock. */
/* A macro-tiled surface is stored in tiles of 8 rows; VRAM here is linear, row after row. The driver names a part of a
 * tiled surface by its tiled address: Tiger's window server samples a 2560-pixel-wide target as two textures (R300 reads
 * at most 2048 texels a row), the right one at +0x8000 = two tiles of 2048 bytes x 8 rows = x 1024. Read linearly that is
 * row 3, x 512: right of x 1024 the screen showed the picture moved by (+512, -3) (GitHub report, u252c-u253). A
 * macro-tiled 32-bit texture inside a macro-tiled 32-bit colour target of the same pitch moves to the linear address of
 * the same pixel. Unverified: tiles of 8 rows for the other pixel sizes; whole-tile offsets only (the driver's splits). */
static void macro_tiled(PtRadeon *d, OpticsDraw *w) {
    for (unsigned u = 0; u < OPTICS_DRAW_TEXTURES; u++) {
        OpticsTexture *t = &w->texture[u];
        if (!(w->texture_mask >> u & 1) || t->absent || t->tile != 1 || t->bpp != 4)
            continue;
        uint32_t p = t->pitch * 4;
        for (unsigned i = 0; i < d->macros; i++)
            if (d->macro[i].pitch == p && t->offset > d->macro[i].base && t->offset < d->macro[i].end) {
                uint32_t at = t->offset - d->macro[i].base, rem = at % (8 * p);
                if (!(rem & 7))
                    t->offset += rem / 8 - rem; /* rem / 8: the x in bytes, in the first row of its tile row */
                break;
            }
    }
    if (!(d->reg[0x4e38 / 4] >> 16 & 1) || w->cb_bpp != 4) /* RB3D_COLORPITCH0 bit 16: macro tile */
        return;
    uint32_t b = w->cb_offset, p = w->cb_pitch * 4, end = b + p * ((w->height + 7) & ~7u);
    for (unsigned i = 0; i < d->macros;)
        if (d->macro[i].base < end && b < d->macro[i].end) { /* the same target again, or memory used anew */
            if (d->macro[i].base == b && d->macro[i].pitch == p && d->macro[i].end > end)
                end = d->macro[i].end;
            memmove(&d->macro[i], &d->macro[i + 1], (--d->macros - i) * sizeof d->macro[0]);
        } else
            i++;
    if (d->macros == 8)
        memmove(&d->macro[0], &d->macro[1], --d->macros * sizeof d->macro[0]);
    d->macro[d->macros].base = b;
    d->macro[d->macros].pitch = p;
    d->macro[d->macros++].end = end;
}
/* Builds one draw from the registers and the packet's vertices or indices and hands it to the executor. 1: busy, a
 * shader still compiles (the packet comes again); 2: the device failed; 0: drawn, or refused and counted. */
static int run_draw(PtRadeon *d, uint8_t opcode, const uint32_t *payload, uint32_t words, const uint8_t *edge,
                    int defer) {
    if (defer && d->draw_wait && exec_ops.compiling && exec_ops.compiling(d->exec))
        return 1; /* still compiling: no rebuild per wake */
    OpticsDraw draw;
    const char *why = "no draw executor installed";
    /* Vertex arrays: VAP_VTX_NUM_ARRAYS, then per pair VAP_VTX_AOS_ATTR (comps|stride<<8, two halves) and two addresses. */
    OpticsAos aos = {0};
    aos.count = d->reg[0x20c0 / 4] & 31;
    if (aos.count > 16)
        aos.count = 16;
    for (uint32_t k = 0; k < aos.count; k++) {
        uint32_t attr = d->reg[(0x20c4 + 12 * (k / 2)) / 4] >> (16 * (k & 1));
        aos.array[k].components = attr & 0x7f;
        aos.array[k].stride = attr >> 8 & 0x7f;
        aos.array[k].offset = d->reg[(0x20c8 + 12 * (k / 2) + 4 * (k & 1)) / 4];
        uint64_t vo;
        if (optics_frontend_vram_offset(d, aos.array[k].offset, &vo))
            aos.local |= 1u << k;
    }
    /* glPolygonMode with a mode per face: polygons the build classifies (draw.h polyline) come as the front faces, then
     * are built again for the back faces */
    uint32_t pm = d->reg[0x4288 / 4];
    int split = (pm & 1) && (pm >> 4 & 7) != (pm >> 7 & 7);
    aos.edge = edge;
    aos.faces = split ? 1 : 0;
    uint64_t t0 = rate_on() ? mono_ns() : 0;
    /* A Radeon 9000: its R200 state as an R300 image (r200.h). The R300 colour target, depth buffer and texture unit 0
     * registers, which the R200 driver never writes, are mirrored into the register file for what reads them after the build. */
    const uint32_t *reg3 = d->reg;
    const struct OpticsR300State *st3 = d->r300;
    int built = 0;
    if (payload && d->r200) {
        const uint32_t *rv = d->reg; /* what the translator reads: the register file, or a Radeon 7500's as an R200's */
        d->reg[0x2084 / 4] = payload[0]; /* SE_VF_CNTL: the packet's VF_CNTL, as the CP writes it (the colour order) */
        if (d->r100)
            rv = optics_r100_image(d->r100, d->reg, d->r100_format, payload[0], &why);
        if (rv && optics_r200_translate(d->r200, rv, opcode, &reg3, &st3, &why)) {
            static const uint16_t mirror[] = {0x4e28, 0x4e38, 0x4104, 0x4480, 0x44c0, 0x4500, 0x4540,
                                              0x4f10, 0x4f20, 0x4f24, 0x4f28}; /* the depth buffer's format, place, pitch, clear value */
            for (unsigned i = 0; i < sizeof mirror / sizeof mirror[0]; i++)
                d->reg[mirror[i] / 4] = reg3[mirror[i] / 4];
            for (unsigned n = 1; n < 6; n++) /* texture units 1-5 (phase 2), as unit 0 */
                for (uint32_t ra = 0x4480; ra <= 0x4540; ra += 0x40)
                    d->reg[(ra + 4 * n) / 4] = reg3[(ra + 4 * n) / 4];
            built = optics_draw_build(&draw, reg3, st3, opcode, payload, words, &aos, fetch_gpu, d, &why);
            if (built) {
                optics_draw_r200_sampler(&draw, rv[0x1c54 / 4]);
                optics_draw_r200_rect(&draw, payload[0]);
            }
            if (built && (rv[0x1c50 / 4] & 1) && !draw.lines && !draw.sprite) { /* RE_CNTL STIPPLE_ENABLE */
                draw.poly_stipple = 1;
                memcpy(draw.stipple_rows, optics_r200_stipple(d->r200), sizeof draw.stipple_rows);
            }
            /* RE_CNTL PATTERN_ENABLE (bit 2), RE_LINE_PATTERN (0x1cd0): the pattern 15:0 from bit 0 (BIG_BIT_ORDER 28 not
             * seen), REPEAT_COUNT 23:16 = GL's factor, AUTO_RESET 29 (u423: e0020f35 for glLineStipple(2, 0x0F35)). As the
             * R300's line stuffing: one more varying whose t is the major-axis length / factor, restarted each line of a
             * list and each strip (the strip's packet). */
            if (built && (rv[0x1c50 / 4] & 4) && draw.lines && !draw.stuff && draw.varyings < 8) {
                uint32_t lp = rv[0x1cd0 / 4], k = draw.varyings++, repeat = lp >> 16 & 0xff;
                draw.pvs_output[k] = (uint8_t)draw.position_output;
                draw.us_input[k] = 0;
                draw.component[k][0] = 4, draw.component[k][1] = 1, draw.component[k][2] = 4, draw.component[k][3] = 5;
                draw.stuff = 1;
                draw.stuffed[k] = 1;
                draw.line_s[0] = draw.line_s[1] = 0;
                draw.stipple_reset = (payload[0] & 15) == 3 ? 2 : 1;
                draw.stipple_scale = 1.0f / (12.0f * (float)(repeat ? repeat : 1));
                draw.poly_stipple = 2;
                draw.stipple_rows[0] = lp & 0xffff;
            }
        } else
            memset(&draw, 0, sizeof draw); /* freed below with the payload, as a failed build is (u371: abort) */
    } else
        built = payload && optics_draw_build(&draw, d->reg, d->r300, opcode, payload, words, &aos, fetch_gpu, d, &why);
    uint64_t t1 = t0 ? mono_ns() : 0;
    d->rate_build += t1 - t0;
    draw.query = d->zpass_open ? d->zpass_query : 0;
    if (built)
        macro_tiled(d, &draw);
    d->in_executor = 1;
    int result = OPTICS_EXEC_REFUSED;
    if (built && exec_ops.draw && draw.polyline && split) {
        result = exec_ops.draw(d->exec, d, &draw, &why);
        if (result == OPTICS_EXEC_DONE) {
            OpticsDraw back;
            aos.faces = 2;
            if (optics_draw_build(&back, reg3, st3, opcode, payload, words, &aos, fetch_gpu, d, &why)) {
                if (d->r200)
                    optics_draw_r200_sampler(&back, d->reg[0x1c54 / 4]);
                back.query = draw.query;
                macro_tiled(d, &back);
                result = exec_ops.draw(d->exec, d, &back, &why);
                optics_draw_free(&back);
            } else
                result = OPTICS_EXEC_REFUSED;
        }
    } else if (built && exec_ops.draw && draw.poly_front != draw.poly_back && !draw.lines && !draw.sprite) {
        /* glPolygonMode with different modes per face: the front faces in theirs (back faces culled), then the back
         * faces in theirs. Approximation: a face in point mode beside another mode is drawn as lines. */
        OpticsDraw *back = malloc(sizeof *back);
        if (back) {
            memcpy(back, &draw, sizeof draw); /* shares the arrays: the original alone is freed */
            draw.cull |= 2;
            draw.fill = draw.poly_front != 2;
            back->cull |= 1;
            back->fill = back->poly_back != 2;
            if (!draw.poly_front || !draw.poly_back)
                draw.approx |= OPTICS_APPROX_FIXED;
            result = exec_ops.draw(d->exec, d, &draw, &why);
            if (result == OPTICS_EXEC_DONE)
                result = exec_ops.draw(d->exec, d, back, &why);
            free(back);
        }
    } else if (built && exec_ops.draw) {
        /* 2: frames are streaming (one shown within 100 ms, the one before it too), so the executor may skip a draw whose
         * shader still compiles (async shaders, frontend_metal.mm); 1 (a still picture, a one-shot render read back):
         * the draw waits as before. */
        draw.defer = (uint8_t)(defer ? 1 + (d->pace_gap && d->pace_gap < 100000000u && mono_ns() - d->pace_ns < 100000000u) : 0);
        result = exec_ops.draw(d->exec, d, &draw, &why);
    }
    d->in_executor = 0;
    if (result == OPTICS_EXEC_BUSY) {
        if (payload)
            optics_draw_free(&draw);
        d->draw_wait = 1;
        return 1;
    }
    d->draw_wait = 0;
    if (t1)
        d->rate_exec += mono_ns() - t1;
    if (result == OPTICS_EXEC_DONE) {
        (void)optics_frontend_job(d);
        if (!query_gpu())
            zpass_draw(d, &draw);
        else
            d->zpass_draws += d->zpass_open;
        d->stats.approx_mip += draw.approx & OPTICS_APPROX_MIP ? 1 : 0;
        d->stats.approx_border += draw.approx & OPTICS_APPROX_BORDER ? 1 : 0;
        d->stats.approx_aniso += draw.approx & OPTICS_APPROX_ANISO ? 1 : 0;
        d->stats.approx_tiled += draw.approx & OPTICS_APPROX_TILED ? 1 : 0;
        d->stats.approx_signed += draw.approx & OPTICS_APPROX_SIGNED ? 1 : 0;
        d->stats.approx_yuv += draw.approx & OPTICS_APPROX_YUV601 ? 1 : 0;
        d->stats.approx_wide += draw.approx & OPTICS_APPROX_WIDE ? 1 : 0;
        d->stats.approx_fixed += draw.approx & OPTICS_APPROX_FIXED ? 1 : 0;
        for (unsigned u = 0; u < OPTICS_DRAW_TEXTURES; u++)
            if ((draw.texture_mask >> u & 1) && !draw.texture[u].absent) {
                unsigned t = draw.texture[u].tile;
                surface_gpu(d, draw.texture[u].offset, (t & 1) | (t >> 1 ? 2 : 0), 0, "a texture");
            }
        { /* RB3D_COLORPITCH0 */
            uint32_t p = d->reg[0x4e38 / 4];
            surface_gpu(d, draw.cb_offset, (p >> 16 & 1) | ((p >> 17 & 3) ? 2 : 0), DIAG_DRAW, "colour target");
        }
    }
    if (payload)
        optics_draw_free(&draw); /* the builder zeroes first: a failed build is freed too */
    if (result == OPTICS_EXEC_FAILED) {
        failed(d, why);
        return 2;
    }
    int done = result == OPTICS_EXEC_DONE;
    if (done)
        d->stats.draws++;
    else {
        static unsigned shown; /* the first LOG_LIMIT; counts per reason: OPTICS_DRAW_LOG */
        if (shown++ < LOG_LIMIT)
            fprintf(stderr, "optics-frontend: draw refused (opcode %02x): %s\n", opcode, why);
        d->stats.draws_refused++;
    }
    if (done)
        why = "executed";
    {
        FILE *f = reg_log(0);
        if (f) {
            uint32_t en = d->reg[0x4104 / 4] & 0xffff;
            fprintf(f, "draw %02x %s approx %x cb %08x pitch %08x tx_enable %04x", opcode, why, built ? draw.approx : 0,
                    d->reg[0x4e28 / 4], d->reg[0x4e38 / 4], en);
            for (unsigned u = 0; u < 16; u++)
                if (en >> u & 1)
                    fprintf(f, " | t%u off %08x f0 %08x f1 %08x f2 %08x", u, d->reg[(0x4540 + 4 * u) / 4],
                            d->reg[(0x4480 + 4 * u) / 4], d->reg[(0x44c0 + 4 * u) / 4], d->reg[(0x4500 + 4 * u) / 4]);
            fputc('\n', f);
            static unsigned dumped[2]; /* the R200 state of the first 64 refused and 64 executed draws, non-zero registers */
            static const uint32_t span[][2] = {{0x1c00, 0x1e00}, {0x2000, 0x2400}, {0x2c00, 0x2e00}, {0x2f00, 0x3000}, {0x3200, 0x3300}};
            static long match[3] = {-1, 0, 0}; /* OPTICS_REG_LOG_MATCH=ADDR:MASK:VALUE (development): only such draws */
            if (match[0] < 0) {
                const char *m = getenv("OPTICS_REG_LOG_MATCH");
                match[0] = 0;
                if (m && sscanf(m, "%lx:%lx:%lx", &match[0], &match[1], &match[2]) != 3)
                    match[0] = 0;
            }
            if (d->r200 && dumped[done] < 64 &&
                (!match[0] || (long)(d->reg[(match[0] / 4) & 0x3fff] & (uint32_t)match[1]) == match[2]) &&
                (f = reg_log(0))) {
                dumped[done]++;
                fputs("r200", f);
                for (unsigned k = 0; k < sizeof span / sizeof span[0]; k++)
                    for (uint32_t a = span[k][0]; a < span[k][1]; a += 4)
                        if (d->reg[a / 4])
                            fprintf(f, " %04x=%08x", a, d->reg[a / 4]);
                fprintf(f, "\npayload %02x %u:", opcode, words); /* the packet's first words (decoding 0x29, u384) */
                for (uint32_t k = 0; payload && k < words && k < 24; k++)
                    fprintf(f, " %08x", payload[k]);
                fputc('\n', f);
                for (unsigned k = 0; k < aos.count && k < 8; k++) { /* the arrays' first two vertices, as fetched (u451) */
                    uint32_t v[16];
                    unsigned n = 2 * aos.array[k].stride < 16 ? 2 * aos.array[k].stride : 16;
                    if (n && fetch_gpu(d, aos.array[k].offset, v, 4 * n)) {
                        fprintf(f, "array %u %08x:", k, (uint32_t)aos.array[k].offset);
                        for (unsigned i = 0; i < n; i++)
                            fprintf(f, " %08x", v[i]);
                        fputc('\n', f);
                    }
                }
            }
        }
    }
    static FILE *log;
    static int checked;
    static const char *reasons[64];
    static uint64_t counts[64];
    if (!checked) {
        checked = 1;
        const char *e = getenv("OPTICS_DRAW_LOG");
        if (e)
            log = fopen(e, "w");
    }
    if (log) { /* OPTICS_DRAW_LOG=FILE: counts per refusal reason (development), rewritten every 4096 draws */
        unsigned k = 0;
        while (k < 64 && reasons[k] && strcmp(reasons[k], why))
            k++;
        int fresh = k < 64 && !reasons[k];
        if (k < 64) {
            if (!reasons[k])
                reasons[k] = why;
            counts[k]++;
        }
        if (fresh || ((d->stats.draws + d->stats.draws_refused) & 255) == 0) {
            rewind(log);
            for (unsigned i = 0; i < 64 && reasons[i]; i++)
                fprintf(log, "%12llu %s\n", (unsigned long long)counts[i], reasons[i]);
            fprintf(log, "blits %llu refused %llu (last GMC %08x); packets refused %llu (last opcode %02x)\n",
                    (unsigned long long)d->stats.blits, (unsigned long long)d->stats.blits_refused,
                    d->stats.last_refused_gmc, (unsigned long long)d->stats.packets_refused,
                    d->stats.last_refused_opcode);
            fflush(log);
        }
    }
    if (done)
        return 0;
    if (strict())
        return 2; /* OPTICS_STRICT=1: an unexecuted draw stops the CP instead of the DEGRADED default */
    d->stats.last_refused_opcode = opcode;
    return 0;
}
/* A Radeon 7500's draw packet (R100 family; r100.h) run as the R200's. 3D_RNDR_GEN_PRIM (0x25: every draw of Mac OS
 * X 10.1's driver but two) and 3D_DRAW_IMMD (0x29): VC_FORMAT, VC_CNTL, the vertices -> IMMD_2. 3D_DRAW_VBUF (0x28)
 * and 3D_DRAW_INDX (0x2a): VC_FORMAT, VC_CNTL and the indices, over the arrays of 3D_LOAD_VBPNTR -> VBUF_2, INDX_2.
 * 3D_RNDR_GEN_INDX_PRIM (0x23): the address of a buffer of whole vertices, their number, VC_FORMAT, VC_CNTL and, with
 * PRIM_WALK_IND (VC_CNTL 5:4 = 1), 16-bit indices two a dword - fetched (in system memory under SE_CNTL_STATUS's
 * VC_SWAP, as index buffers are) and run as IMMD_2. VC_CNTL has VF_CNTL's fields. Unverified: 0x28, 0x2a and 0x23 are
 * from the public register lists alone; the first index of a pair in the low half. -1: not such a packet, or one
 * that the caller refuses with its words. */
static int r100_draw(PtRadeon *d, const PtR2Pm4Packet *p) {
    unsigned head = p->opcode == 0x23 ? 4 : 2;
    if ((p->opcode != 0x23 && p->opcode != 0x25 && p->opcode != 0x28 && p->opcode != 0x29 && p->opcode != 0x2a) ||
        p->words < head)
        return -1;
    uint32_t *w = malloc((p->words + p->words / 3 + 2) * 4u); /* room for optics_r200_primitive */
    if (!w)
        return -1;
    for (uint32_t i = 0; i < p->words; i++)
        pt_r2_pm4_word(p, i, &w[i]);
    uint32_t format = w[head - 2], cntl = w[head - 1], count = cntl >> 16;
    unsigned size = optics_r100_vertex_dwords(format), walk = cntl >> 4 & 3;
    int r = -1;
    d->r100_format = format;
    if (p->opcode == 0x28)
        r = run_draw(d, 0x34, &w[1], 1, NULL, 1);
    else if (p->opcode == 0x2a)
        r = run_draw(d, 0x36, &w[1], p->words - 1, NULL, 1);
    else if (p->opcode != 0x23) {
        if (size && walk == 3 && p->words - 2 >= (uint64_t)count * size) {
            optics_r100_vertices(format, w + 2, count);
            r = run_draw(d, 0x35, &w[1], optics_r200_primitive(&w[1], p->words - 1), NULL, 1);
        }
    } else if (size && (walk == 1 || walk == 2) && count && w[1] && w[1] <= 65536 && /* 16-bit indices */
               (walk == 2 || p->words - 4 >= (count + 1) / 2)) {
        size_t bytes = (size_t)w[1] * size * 4;
        uint8_t *b = malloc(bytes);
        uint32_t *v = malloc((1 + (size_t)count * size + count * size / 3 + 2) * 4);
        if (b && v && fetch_gpu(d, w[0], b, bytes)) {
            uint64_t local;
            if (!optics_frontend_vram_offset(d, w[0], &local))
                optics_unswap(d->reg[0x2140 / 4] & 3, b, bytes);
            int ok = walk == 1 || count <= w[1];
            for (uint32_t i = 0; ok && i < count; i++) {
                uint32_t k = walk == 2 ? i : w[4 + i / 2] >> (16 * (i & 1)) & 0xffff;
                if (k >= w[1])
                    ok = 0;
                else
                    for (unsigned c = 0; c < size; c++)
                        v[1 + i * size + c] = rd32le(b + ((size_t)k * size + c) * 4);
            }
            if (ok) {
                v[0] = cntl | 0x30; /* PRIM_WALK_RING: the vertices follow */
                optics_r100_vertices(format, v + 1, count);
                r = run_draw(d, 0x35, v, optics_r200_primitive(v, 1 + count * size), NULL, 1);
            }
        }
        free(b);
        free(v);
    }
    free(w);
    return r;
}
/* Executes one PM4 packet from the ring or an indirect buffer: register writes (type 0) and the 2D/3D packets (type
 * 3). */
static int execute(PtRadeon *d, const PtR2Pm4Packet *p) {
    if (d->stats.failed)
        return 2;
    if (p->type != 3 || p->opcode != 0x33)
        d->indx_pending = 0; /* only the packet right after a 3D_DRAW_INDX_2 without indices is its INDX_BUFFER */
    if (p->type == 0) {
        unsigned writes = 0;
        int defer = 0; /* early completion admits every packet at once: nothing to count (one pass, not two) */
        if (exec_ops.fence && (!early_completion() || d->defer_count))
            for (uint32_t i = 0; i < p->words; i++) {
                uint32_t a, v;
                if (pt_r2_pm4_write(p, i, &a, &v) && ordered_completion(a, v))
                    writes++;
            }
        if (writes) {
            int r = admit_completion(d, writes);
            if (r == 1 || r == 2)
                return r;
            defer = r == 3;
        }
        d->stats.packets++;
        for (uint32_t i = 0; i < p->words; i++) {
            uint32_t a, v;
            if (pt_r2_pm4_write(p, i, &a, &v)) {
                if (defer && ordered_completion(a, v))
                    defer_completion(d, a, v);
                else
                    reg_write(d, a, v, 1);
                d->stats.type0_words++;
            }
        }
        return d->stats.failed ? 2 : 0;
    }
    d->stats.packets++;
    if (p->type == 2 || (p->type == 3 && p->opcode == 0x10))
        return 0; /* filler, NOP */
    if (p->type == 3 && (p->opcode == 0x9b || p->opcode == 0x1b || p->opcode == 0x92)) {
        /* CNTL_BITBLT (0x92) is one rectangle in 0x9B's layout: Leopard's Preview scrolls its window with it, inside one
         * surface (t847). Diagnostic switch OPTICS_BITBLT_MULTI=0 refuses 0x9B/0x1B/0x92. */
        static int on = -1;
        if (on < 0) {
            const char *v = getenv("OPTICS_BITBLT_MULTI");
            on = !v || atoi(v) != 0;
        }
        if (on && bitblt_multi(d, p))
            return 0;
    }
    if (p->type == 3 && (p->opcode == 0x91 || p->opcode == 0x94 || p->opcode == 0x9c) && cntl_2d(d, p))
        return 0; /* CNTL_PAINT, CNTL_HOSTDATA_BLT, CNTL_TRANS_BITBLT (Mac OS 9's ATI Graphics Accelerator) */
    if (p->type == 3 && p->opcode == 0x9a) { /* CNTL_PAINT_MULTI, under the same diagnostic switch */
        const char *v = getenv("OPTICS_BITBLT_MULTI");
        if ((!v || atoi(v) != 0) && paint_multi(d, p))
            return 0;
    }
    if (p->type == 3 && p->opcode == 0x26)
        return 0; /* WAIT_FOR_IDLE (R100/R200; the Radeon 9000 driver after a clear): packets run in order here */
    OpticsStateEffect effect = OPTICS_EFFECT_NONE;
    if (d->r300)
        (void)optics_r300_packet(d->r300, p, &effect);
    if (d->r100 && p->type == 3) {
        int r = r100_draw(d, p);
        if (r >= 0)
            return r;
        if (effect == OPTICS_EFFECT_DRAW)
            effect = OPTICS_EFFECT_NONE; /* refused below with its words, not run as the R200's packet of this number */
    }
    /* HyperZ / colour-compression fast clears (r300_reg.h: 3D_CLEAR_ZMASK 0x32, 3D_CLEAR_HIZ 0x37, 3D_CLEAR_CMASK 0x38;
     * payload: first dword, dword count, value). This GPU model keeps no compression masks, so a mask cleared to 0 is
     * executed as what it stands for: every tile of the depth buffer at ZB_DEPTHOFFSET (colour buffer RB3D_COLOROFFSET0)
     * reads the clear value. The hardware reads ZB_DEPTHCLEARVALUE / RB3D_COLOR_CLEAR_VALUE when a cleared tile is
     * used, not when the mask is written, so the executor applies the clear lazily with the values in force at that
     * use. HiZ is a conservative acceleration structure: its clear has no visible effect here. Unverified: the mask covers
     * the whole buffer (count = its 8x8 tiles at 4 bits each, as observed for 1088x768). The range may start past 0: the
     * driver gives each buffer its own part of the mask RAM (UT2004: dword 0x6000, 0x600 dwords = every tile of 1024x768);
     * u069 refused 24076 of those, so the depth buffer kept the last frame's values. */
    if (p->type == 3 && (p->opcode == 0x32 || p->opcode == 0x37 || p->opcode == 0x38) && p->words == 3) {
        uint32_t w[3];
        for (uint32_t i = 0; i < 3; i++)
            pt_r2_pm4_word(p, i, &w[i]);
        if (p->opcode == 0x37)
            return 0;
        /* An R100's mask words are not 0 for a cleared tile (Tiger's driver on a Radeon 7500 clears a 128 x 128
         * buffer with first 0, count 0x80, value 0x3f803f80: two tiles a dword, b6-013a F - 306 refused). Taken as
         * the same clear of the whole depth buffer; unverified: the value's fields. */
        if ((!w[2] || (d->r100 && p->opcode == 0x32)) && exec_ops.clear &&
            !exec_ops.clear(d->exec, d, /* a Radeon 9000's depth buffer is at its own RB3D_DEPTHOFFSET */
                            (p->opcode == 0x32 ? d->reg[(d->r200 ? 0x1c24 : 0x4f20) / 4] : d->reg[0x4e28 / 4]) & ~31u,
                            p->opcode == 0x32 ? 2 : 1))
            return 0;
    }
    if (p->type == 3 && p->opcode == 0x2f) { /* 3D_LOAD_VBPNTR writes the VAP_VTX_NUM_ARRAYS / AOS registers */
        uint32_t w[1 + 3 * 8] = {0}, n = p->words < 25 ? p->words : 25;
        for (uint32_t i = 0; i < n; i++)
            pt_r2_pm4_word(p, i, &w[i]);
        reg_write(d, 0x20c0, w[0], 1);
        for (uint32_t i = 1; i < n; i++)
            reg_write(d, 0x20c4 + 4 * (i - 1), w[i], 1);
        return 0;
    }
    /* Indices from a buffer, as Mesa's r300 draws (OS X's driver sends them in the packet): 3D_DRAW_INDX_2 with the
     * VF_CNTL word alone, then INDX_BUFFER - ONE_REG_WR | VAP_PORT_IDX0 >> 2, the indices' GPU address, their number
     * of dwords. They are fetched here and the pair runs as the INDX_2 draw it stands for. As for vertex arrays
     * (draw.c), dwords in system memory take VAP_CNTL_STATUS's VC_SWAP and those in VRAM are read as stored
     * (unverified for indices). */
    if (p->type == 3 && p->opcode == 0x36 && p->words == 1) {
        uint32_t vf = 0;
        pt_r2_pm4_word(p, 0, &vf);
        if ((vf >> 4 & 3) == 1 && vf >> 16) {
            d->indx_vf = vf;
            d->indx_pending = 1;
            return 0;
        }
    }
    if (p->type == 3 && p->opcode == 0x33 && p->words == 3 && d->indx_pending) {
        uint32_t w[3] = {0, 0, 0}, vf = d->indx_vf, count = vf >> 16, need = vf >> 11 & 1 ? count : (count + 1) / 2;
        for (uint32_t i = 0; i < 3; i++)
            pt_r2_pm4_word(p, i, &w[i]);
        /* SKIP_COUNT (bits 18:16) dwords are discarded at the start of the buffer, whose base is dword-aligned
         * (BUFFER_BASE[31:2]); R5xx Acceleration 1.5, 6.2.3.11. Leopard's driver sends a 16-bit run starting at a
         * buffer's second halfword as base + 2 with one dword more ("for misaligned data, this number must be increased
         * by 1"), and an offset of one 32-bit index as SKIP_COUNT 1 (u195: cf-elements-short-vbo, cf-elements-int-vbo). */
        uint32_t off = (w[1] & 3) + 4 * (w[0] >> 16 & 7), bytes = (vf >> 11 & 1 ? 4 : 2) * count,
                 all = (off + bytes + 3) & ~3u;
        uint8_t *b = (w[0] & ~(7u << 16)) == 0x80000810 && off + bytes <= 4 * (uint64_t)w[2] ? calloc(1, all + 4) : NULL;
        uint32_t *payload = b ? malloc((1 + (size_t)need) * 4) : NULL;
        d->indx_pending = 0;
        if (payload && fetch_gpu(d, w[1] & ~3u, b, all)) {
            uint64_t local;
            if (!optics_frontend_vram_offset(d, w[1], &local))
                optics_unswap(d->reg[0x2140 / 4] & 3, b, all);
            for (uint32_t i = 0; i < need; i++)
                payload[1 + i] = rd32le(b + off + 4 * i); /* past the last index: zeros (calloc) */
            payload[0] = vf;
            int r = run_draw(d, 0x36, payload, 1 + need, NULL, 1);
            free(payload);
            free(b);
            d->indx_pending = r == 1; /* its shader compiles: this packet comes again */
            return r;
        }
        free(payload); /* another form, too few dwords or indices outside GPU memory: refused below, with its words */
        free(b);
    }
    if (effect == OPTICS_EFFECT_DRAW) {
        uint32_t *payload = malloc((p->words + p->words / 3 + 1) * 4u); /* room for optics_r200_primitive */
        if (payload)
            for (uint32_t i = 0; i < p->words; i++)
                pt_r2_pm4_word(p, i, &payload[i]);
        /* 3D_DRAW_IMMD (0x29) of the Radeon 9000 driver: a word the card does not use (it was 0, 1 or SE_VTX_FMT_0),
         * then IMMD_2's VF_CNTL and the vertices laid out by the SE_VTX_FMT registers (u387: 7, 8 and 11 dwords a vertex
         * for formats 1801, 1803 and 5803). Run as IMMD_2. */
        unsigned skip = d->r200 && p->opcode == 0x29 && p->words > 2 && payload ? 1 : 0;
        unsigned words = p->words - skip;
        if (d->r200 && !d->r100 && payload && p->opcode == 0x35)
            optics_r200_rect_copy(d->reg, payload, words);
        if (d->r200 && payload && (skip || p->opcode == 0x35) && words > 1)
            words = optics_r200_primitive(payload + skip, words); /* three-vertex lines as a line list */
        int r = run_draw(d, skip ? 0x35 : p->opcode, payload ? payload + skip : NULL, words, NULL, 1);
        free(payload);
        return r;
    }
    d->stats.packets_refused++;
    d->stats.last_refused_opcode = p->opcode;
    {
        static uint32_t seen[48][2]; /* the first of each opcode and first word (a CNTL packet's GMC), all its words */
        static unsigned shown;
        uint32_t w0 = 0;
        unsigned i = 0;
        pt_r2_pm4_word(p, 0, &w0);
        while (i < shown && (seen[i][0] != p->opcode || seen[i][1] != w0))
            i++;
        if (i == shown && shown < 48) {
            seen[shown][0] = p->opcode, seen[shown++][1] = w0;
            fprintf(stderr, "optics-frontend: packet3 %02x refused (%u words:", p->opcode, p->words);
            for (uint32_t j = 0; j < p->words && j < 12; j++) {
                uint32_t v = 0;
                pt_r2_pm4_word(p, j, &v);
                fprintf(stderr, " %08x", v);
            }
            fprintf(stderr, "): not executed by the own frontend\n");
        }
        {
            FILE *f = reg_log(0);
            if (f) {
                fprintf(f, "p3 %02x refused %u words:", p->opcode, p->words); /* OPTICS_REG_LOG: every word, up to 16 */
                for (uint32_t i = 0; i < p->words && i < 16; i++) {
                    uint32_t v = 0;
                    pt_r2_pm4_word(p, i, &v);
                    fprintf(f, " %08x", v);
                }
                fputc('\n', f);
            }
        }
    }
    /* DEGRADED default: the CP progresses past the refusal, which is counted and logged, never reported as executed. */
    return strict() ? 2 : 0;
}
/* Executes one ring or indirect-buffer packet and counts the CP's progress. */
static int cp_execute(void *o, const PtR2Pm4Packet *p) {
    int r = execute(o, p);
    if (!r)
        ((PtRadeon *)o)->cp_progress++;
    return r;
} /* ring and IB packets */
static int cp_launch_ib(PtRadeon *d) {
    uint32_t words = d->reg[CP_IB_BUFSZ / 4] & 0xfffff;
    if (!words)
        return 0;
    if (!d->stream)
        d->stream = optics_stream_create(IB_DEPTH, IB_WORDS, ib_read, cp_execute, d);
    PtR2IoResult r = d->stream ? optics_stream_push(d->stream, d->reg[CP_IB_BASE / 4] & ~3u, words) : PT_R2_IO_CAPACITY;
    if (r != PT_R2_IO_OK) {
        d->stats.packets_refused++;
        note(d, "IB at %08x (%u words) refused", d->reg[CP_IB_BASE / 4], words);
        return -1;
    }
    d->stats.ib_launches++;
    return 0;
}
static void cp_state(PtRadeon *d, int kind) { /* the CP changes state: its time so far goes to the state it leaves */
    uint64_t now = mono_ns();
    d->cp_ns[d->cp_kind] += now - d->cp_at;
    d->cp_at = now;
    d->cp_kind = kind;
}
/* The cumulative figures a stall is explained with: the CP's time idle, at a fence, at a shader, running; of the running
 * time its GPU waits; other threads' GPU waits; entries' waits for the CP (1 ms or more); draws executed. */
static void ledger(const PtRadeon *d, uint64_t now, uint64_t v[8]) {
    memcpy(v, d->cp_ns, sizeof d->cp_ns);
    v[d->cp_kind] += now - d->cp_at;
    v[4] = d->gpu_wait[0][1];
    v[5] = d->gpu_wait[1][1];
    v[6] = d->entry_wait_ns;
    v[7] = d->stats.draws;
}
void (*optics_frontend_stall_hook)(uint64_t gap_ns);
/* A frame came 100 ms or more after the one before it: what the device was busy with meanwhile is kept for the exit
 * report. */
static void stall_note(PtRadeon *d, uint64_t now, uint64_t gap, const uint64_t v[8]) {
    uint64_t dv[9];
    for (int k = 0; k < 8; k++)
        dv[k] = v[k] - d->mark[k];
    dv[3] -= dv[3] < dv[4] ? dv[3] : dv[4]; /* running without its GPU waits: executing */
    dv[8] = d->pending_since ? now - d->pending_since : 0;
    int top = 0;
    for (int k = 1; k < 5; k++)
        if (dv[k] > dv[top])
            top = k;
    d->stall_by[top]++;
    d->stall_by[5] += !top && !dv[7];
    d->stall_sum[9] += gap;
    for (int k = 0; k < 9; k++)
        d->stall_sum[k] += dv[k];
    unsigned least = 0;
    for (unsigned i = 1; i < 8; i++)
        if (d->stall[i].gap < d->stall[least].gap)
            least = i;
    if (gap > d->stall[least].gap) {
        d->stall[least].gap = gap;
        memcpy(d->stall[least].v, dv, sizeof dv);
    }
}
/* kicked: a WPTR write (the RPTR write-back follows every kick, as before); a resumed CP writes RPTR back only when it moved. */
static void cp_run_body(PtRadeon *d, int kicked);
/* Runs the command processor over the ring (and the IBs it launches), timed with OPTICS_RATE. */
static void cp_run(PtRadeon *d, int kicked) {
    cp_state(d, 3);
    if (!rate_on() || d->rate_depth)
        cp_run_body(d, kicked);
    else {
        d->rate_depth = 1;
        uint64_t t = mono_ns();
        cp_run_body(d, kicked);
        d->rate_cp += mono_ns() - t;
        d->rate_depth = 0;
    }
    cp_state(d, d->draw_wait ? 2 : d->cp_wait ? 1 : 0);
}
/* PMD_RATE: once a second, prints the frontend's work rates (draws, deferred completions, batches, GPU time). */
static void rate_tick(PtRadeon *d) {
    uint64_t now = mono_ns();
    if (!d->rate_last) {
        d->rate_last = now;
        return;
    }
    if (now - d->rate_last < 1000000000ull)
        return;
    OpticsStatus g = {0};
    if (exec_ops.status)
        exec_ops.status(d->exec, d, &g);
    uint64_t cur[4] = {d->stats.draws, d->stats.completions_deferred, g.metric[OPTICS_BATCHES],
                       g.metric[OPTICS_GPU_NS]},
             dv[4];
    for (int i = 0; i < 4; i++) {
        dv[i] = cur[i] - d->rate_prev[i];
        d->rate_prev[i] = cur[i];
    }
    double s = (now - d->rate_last) / 1e9;
    PtR2IoStats io;
    pt_r2_io_stats(d->io, &io);
    fprintf(stderr,
            "optics-rate: %.2f s: draws %llu, CP %.1f ms (build %.1f, executor %.1f), deferred %llu, waits %llu, batches %llu, GPU %.1f ms; "
            "CPU VRAM reads %llu writes %llu (over 20 us: %llu, lock %.1f ms, materialize %.1f ms, last at %#x), CP hand-overs %llu\n",
            s, (unsigned long long)dv[0], d->rate_cp / 1e6, d->rate_build / 1e6, d->rate_exec / 1e6,
            (unsigned long long)dv[1], (unsigned long long)d->stats.fence_waits, (unsigned long long)dv[2], dv[3] / 1e6,
            (unsigned long long)(io.cpu_reads - d->rate_io[0]), (unsigned long long)(io.cpu_writes - d->rate_io[1]),
            (unsigned long long)d->rate_slow, d->rate_slow_lock / 1e6, d->rate_slow_own / 1e6, d->rate_slow_at,
            (unsigned long long)d->rate_yields);
    /* the frame limiter's design data: what ends a frame in this guest, how often, and what the driver waits for */
    uint64_t vb_acks = d->stats.vblank_acks, vb_reads = d->stats.vblank_reads;
    pthread_mutex_lock(&d->irq_lock);
    vb_acks += d->vblank_acks_irq;
    vb_reads += d->vblank_reads_irq;
    uint32_t int_cntl_snap = d->int_cntl;
    pthread_mutex_unlock(&d->irq_lock);
    uint64_t swap[9] = {d->stats.frames,      d->stats.flips,       d->stats.screen_copies,
                        d->stats.target_changes, d->stats.wait_untils, d->stats.writebacks,
                        vb_acks,  vb_reads, d->stats.ib_launches},
             ds[9];
    for (int i = 0; i < 9; i++) {
        ds[i] = swap[i] - d->rate_swap[i];
        d->rate_swap[i] = swap[i];
    }
    fprintf(stderr,
            "optics-swap: %.2f s: published %llu; flips %llu, screen copies %llu (largest %ux%u), colour target "
            "changes %llu; WAIT_UNTIL %llu (bits %08x), write-backs %llu, vblank acknowledged %llu read %llu "
            "(GEN_INT_CNTL %08x); IBs %llu\n",
            s, (unsigned long long)ds[0], (unsigned long long)ds[1], (unsigned long long)ds[2],
            d->stats.screen_copy_width, d->stats.screen_copy_height, (unsigned long long)ds[3],
            (unsigned long long)ds[4], d->stats.wait_until_bits, (unsigned long long)ds[5], (unsigned long long)ds[6],
            (unsigned long long)ds[7], int_cntl_snap, (unsigned long long)ds[8]);
    d->stats.screen_copy_width = d->stats.screen_copy_height = d->stats.wait_until_bits = 0;
    d->rate_last = now;
    d->rate_cp = d->rate_build = d->rate_exec = d->rate_yields = 0;
    d->rate_slow = d->rate_slow_lock = d->rate_slow_own = 0;
    d->rate_io[0] = io.cpu_reads;
    d->rate_io[1] = io.cpu_writes;
}
/* Command processor step: reads new packets between the read and write pointers, executes them and publishes
 * completions. */
static void cp_run_body(PtRadeon *d, int kicked) {
    uint32_t rptr = d->ring.rptr;
    drain_async_wptr(d);
    publish_completions(d);
    if (!d->ring_ready || d->ring_stalled || d->stats.failed)
        return;
    if (pt_r2_ring_wptr(&d->ring, cp_pio(d) ? d->pio_wptr : d->reg[CP_RB_WPTR / 4] & (d->ring_words - 1))) {
        d->ring_stalled = 1;
        note(d, "WPTR %u beyond free ring space (rptr %u)", d->reg[CP_RB_WPTR / 4], d->ring.rptr);
        return;
    }
    /* A CP thread takes one IB packet per step, so a waiting caller gets the device between two packets. */
    unsigned slice = d->cp_async ? 1 : 1u << 20;
    for (unsigned guard = 0; guard < RING_BUDGET; guard++) {
        if (cp_yield(d))
            return; /* reset or close meanwhile: nothing of the old run is touched again */
        if (!d->ring_ready)
            break; /* the ring was reprogrammed meanwhile */
        if (atomic_load_explicit(&d->async_wptr_packed, memory_order_acquire)) {
            drain_async_wptr(d);
            kicked = 1;
            if (pt_r2_ring_wptr(&d->ring, cp_pio(d) ? d->pio_wptr : d->reg[CP_RB_WPTR / 4] & (d->ring_words - 1))) {
                d->ring_stalled = 1;
                note(d, "WPTR %u beyond free ring space (rptr %u)", d->reg[CP_RB_WPTR / 4], d->ring.rptr);
                return;
            }
        }
        if (d->stream) { /* an indirect buffer in progress completes before the next root packet */
            unsigned n;
            OpticsStreamResult r = optics_stream_pump(d->stream, slice, &n);
            if (r == OPTICS_STREAM_BUSY)
                break; /* a completion fence is pending: resumes at the same packet */
            if (r == OPTICS_STREAM_BUDGET)
                continue;
            if (r != OPTICS_STREAM_EMPTY) {
                note(d, "IB stream stopped (%u), %u packets", r, n);
                optics_stream_reset(d->stream);
                d->draw_wait = 0;
                if (d->stats.failed || strict()) {
                    d->ring_stalled = 1;
                    break;
                } /* DEGRADED default: the root ring continues */
            }
        }
        uint32_t n;
        PtR2RingResult r = pt_r2_ring_pump(&d->ring, 1, &n); /* one root packet, then its IBs depth-first */
        d->reg[CP_RB_RPTR / 4] = d->ring.rptr;
        if (n)
            continue;
        if (r == PT_R2_RING_EMPTY || r == PT_R2_RING_MORE || r == PT_R2_RING_BUSY)
            break;
        d->ring_stalled = 1;
        note(d, "ring stopped (%u) at rptr %u", r, d->ring.rptr);
        break;
    }
    if (kicked || d->ring.rptr != rptr)
        cp_writeback_rptr(d);
}
/* Work for the CP: a WPTR write it has not seen, a held/deferred completion, ring words or an unfinished IB. */
static int cp_pending(const PtRadeon *d) {
    return d->cp_kicked || d->cp_wait || atomic_load_explicit(&d->async_wptr_packed, memory_order_acquire) != 0 ||
           (d->ring_ready && !d->ring_stalled && (d->ring.rptr != d->ring.wptr || optics_stream_pending(d->stream)));
}
/* Is the CP running or has it work left? RBBM_STATUS GUI_ACTIVE. */
static int cp_busy(const PtRadeon *d) {
    return d->cp_running || cp_pending(d);
} /* RBBM_STATUS GUI_ACTIVE */
/* The CP thread: runs while there is work and it progresses; sleeps on cp_event otherwise (an idle ring, a partial
 * packet, a completion fence), woken by a WPTR write, a GPU completion (optics_frontend_wake) or the service tick. */
static void *cp_main(void *o) {
    PtRadeon *d = o;
    pthread_setname_np("org.ptolemy.radeon-cp");
    take(d);
    d->cp_self = pthread_self();
    while (!d->cp_quit) {
        uint64_t g = pt_event_generation(&d->cp_event), before = d->cp_progress;
        drain_async_wptr(d);
        if (cp_pending(d)) {
            int kicked = d->cp_kicked;
            d->cp_kicked = 0;
            d->cp_running = 1;
            atomic_store_explicit(&d->cp_running_a, 1, memory_order_release);
            cp_run(d, kicked);
            atomic_store_explicit(&d->cp_running_a, 0, memory_order_release);
            d->cp_running = 0;
        }
        drain_async_wptr(d);
        if (d->cp_quit || ((d->cp_progress != before || d->cp_kicked) && cp_pending(d)))
            continue;
        d->cp_sleeping = 1;
        pthread_mutex_unlock(&d->lock);
        pt_event_wait(&d->cp_event, g, UINT64_MAX);
        take(d);
        d->cp_sleeping = 0;
    }
    pthread_mutex_unlock(&d->lock);
    return NULL;
}

/* ---- include/radeon.h ---- */
int pt_radeon_create(PtRadeon **out, const PtRadeonConfig *c) {
    if (!out || !c || !c->ram.bytes)
        return EINVAL;
    unsigned mb = c->vram_mb ? c->vram_mb : 128;
    if (mb != 64 && mb != 128 && mb != 256)
        return EINVAL;
    PtRadeon *d = calloc(1, sizeof *d);
    if (!d)
        return ENOMEM;
    pt_gui2d_init(&d->g2d, NULL, 0);
    d->config = *c;
    d->vram_bytes = (size_t)mb << 20;
    d->vram = mmap(NULL, d->vram_bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1,
                   0); /* zeroed, page (16 KiB) aligned */
    if (d->vram == MAP_FAILED)
        d->vram = NULL;
    d->r300 = optics_r300_state_create(1); /* explicit virtual zero reset of 3D state, not a physical claim */
    {
        const char *id = getenv("PT_RADEON_ID");
        int r100 = id && (!strcmp(id, "5157") || !strcmp(id, "5144"));
        if (id && (r100 || !strcmp(id, "4966")))
            d->r200 = optics_r200_create();
        if (r100 && d->r200)
            d->r100 = optics_r100_create(d->r200);
    }
    d->guards = pt_r2_guard_create(16384, 1u << 16, guard_apply, d);
    PtR2IoConfig ic = {
            .address = {.fb_length = d->vram_bytes, .generation = 1, .vram = d->vram, .vram_bytes = d->vram_bytes},
            .pages = 1u << 16,
            .transfers = 4096,
            .snapshot_bytes = 64u << 20,
            .protect = pt_r2_guard_set,
            .context = d,
            .written = io_written,
            .protect_context = d->guards};
    d->io = d->vram && d->guards ? pt_r2_io_create(&ic) : NULL;
    d->tl = pt_r2_timeline_create(64, DEFER_MAX);
    if (!d->vram || !d->r300 || !d->io || !d->tl) {
        pt_r2_timeline_destroy(d->tl);
        pt_r2_io_destroy(d->io);
        pt_r2_guard_destroy(d->guards);
        if (d->vram)
            munmap(d->vram, d->vram_bytes);
        optics_r300_state_destroy(d->r300);
        free(d);
        return ENOMEM;
    }
    d->reg[MC_FB_LOCATION / 4] = (uint32_t)(((d->vram_bytes >> 16) - 1) << 16); /* until the driver programs the MC */
    d->reg[DP_WRITE_MASK / 4] = 0xffffffffu;
    d->epoch = 1;
    d->cp_at = mono_ns();
    if (pthread_mutex_init(&d->frame_lock, NULL) || pthread_mutex_init(&d->irq_lock, NULL)) {
        pt_r2_timeline_destroy(d->tl);
        pt_r2_io_destroy(d->io);
        pt_r2_guard_destroy(d->guards);
        optics_r300_state_destroy(d->r300);
        munmap(d->vram, d->vram_bytes);
        free(d);
        return ENOMEM;
    }
    d->owner = pthread_self();
    d->exec = exec_ops.create ? exec_ops.create(d) : NULL;
    if (c->cp_thread && !pthread_mutex_init(&d->lock, NULL)) {
        pthread_cond_init(&d->settled, NULL);
        pt_event_init(&d->cp_event);
        d->cp_async = 1;
    } /* direct VRAM stays off */
    if (c->width && c->height)
        boot_mode(d, c->width, c->height, 32, 0);
    if (d->cp_async) {
        pthread_attr_t attr;
        int e = pthread_attr_init(&attr);
        /* at least the vCPU's class: the GPU's CP must not be left to the efficiency cores */
        if (!e) {
            qos_class_t q = qos_class_self();
            pthread_attr_set_qos_class_np(&attr, q > QOS_CLASS_USER_INITIATED ? q : QOS_CLASS_USER_INITIATED, 0);
        }
        if (!e) {
            e = pthread_create(&d->cp, &attr, cp_main, d);
            pthread_attr_destroy(&attr);
        }
        if (e) {
            fprintf(stderr, "optics-frontend: no CP thread, the CP runs on the CPU owner\n");
            d->cp_async = 0;
            pt_event_destroy(&d->cp_event);
            pthread_cond_destroy(&d->settled);
            pthread_mutex_destroy(&d->lock);
            direct_update(d);
        }
    }
    *out = d;
    return 0;
}
/* The board's PCI configuration and AGP state, as the device sees them. */
void pt_radeon_config(PtRadeon *d, const uint8_t pci[256], const PtAgp *agp) {
    if (d) {
        enter(d);
        memcpy(d->pci, pci, 256);
        if (agp)
            d->agp = *agp;
        leave(d);
    }
}
/* CPU access to the Radeon's register BAR (1, 2 or 4 bytes). */
int pt_radeon_mmio(PtRadeon *d, uint32_t off, uint8_t *b, unsigned n, int wr) {
    if (!d || !b || (n != 1 && n != 2 && n != 4) || off >= REG_BYTES || off + n > REG_BYTES || (off & 3) + n > 4)
        return EINVAL;
    uint32_t a = off & ~3u, shift = (off & 3) * 8;
    /* Fast non-blocking MMIO paths when the CP thread is active (preserves OPTICS_GPU_WAIT_UNLOCK=0 negative control):
     * - GEN_INT_STATUS / GEN_INT_CNTL use the leaf irq_lock (never blocked by CP draws/blits/readbacks).
     * - CP_RB_WPTR publishes atomically to async_wptr_packed if the CP thread is currently holding d->lock.
     * - RBBM_STATUS / WAIT_UNTIL reads report GUI_ACTIVE immediately while the CP thread is running. */
    if (d->cp_async && gpu_wait_unlock_on() && n == 4 && !diag_on() && !optics_trace()) {
        if (a == GEN_INT_STATUS) {
            if (wr)
                irq_write_status(d, rd32le(b));
            else
                wr32le(b, irq_read_status(d));
            return 0;
        }
        if (a == GEN_INT_CNTL) {
            if (wr)
                irq_set_cntl(d, rd32le(b));
            else
                wr32le(b, irq_get_cntl(d));
            return 0;
        }
        if (wr && a == CP_RB_WPTR) {
            uint32_t v = rd32le(b);
            if (!pthread_mutex_trylock(&d->lock)) {
                drain_async_wptr(d);
                reg_write(d, a, v, 0);
                pthread_mutex_unlock(&d->lock);
                return 0;
            }
            if (atomic_load_explicit(&d->cp_running_a, memory_order_acquire) &&
                atomic_load_explicit(&d->cp_ring_fast, memory_order_acquire)) {
                atomic_store_explicit(&d->async_wptr_packed, (UINT64_C(1) << 32) | v, memory_order_release);
                pt_event_signal(&d->cp_event);
                return 0;
            }
        }
        if (!wr && (a == RBBM_STATUS || a == WAIT_UNTIL) &&
            atomic_load_explicit(&d->cp_running_a, memory_order_acquire)) {
            atomic_fetch_add_explicit(&d->rbbm_reads_async, 1, memory_order_relaxed);
            wr32le(b, a == RBBM_STATUS ? 0x80000040u : 0u);
            return 0;
        }
    }
    /* Light: every read (RBBM_STATUS reports busy from cp_running, no executor call, while the CP is engaged) and the
     * writes that only store, kick the CP or acknowledge interrupts. */
    enter_at(d, __LINE__, !wr || a == CP_RB_WPTR || a == GEN_INT_CNTL || a == GEN_INT_STATUS || a == CRTC_STATUS);
    if (wr) {
        uint32_t v = n == 4 ? rd32le(b) : n == 2 ? (uint32_t)(b[0] | b[1] << 8) : b[0];
        if (n != 4) {
            uint32_t mask = (n == 2 ? 0xffffu : 0xffu) << shift;
            v = (d->reg[a / 4] & ~mask) | (v << shift & mask);
        }
        reg_write(d, a, v, 0);
    } else {
        uint32_t v = reg_read(d, a) >> shift;
        for (unsigned i = 0; i < n; i++)
            b[i] = (uint8_t)(v >> 8 * i);
    }
    leave(d);
    return 0;
}
/* CPU access to the VRAM apertures; the second aperture is the same VRAM with its own byte swapping. */
int pt_radeon_vram(PtRadeon *d, uint32_t off, uint8_t *b, unsigned n, int wr) {
    if (!d || !b)
        return EFAULT;
    int ap1 = off >= d->vram_bytes;
    if (ap1)
        off -= (uint32_t)d->vram_bytes; /* second aperture aliases VRAM with its own swap */
    if (off >= d->vram_bytes || n > d->vram_bytes - off)
        return EFAULT;
    uint64_t t0 = rate_on() ? mono_ns() : 0, t1 = 0;
    enter(d);
    if (t0)
        t1 = mono_ns();
    if (ap1 == (int)d->fb_ap && d->view_count &&
        off % GRANULE + n <= GRANULE) { /* a granule the CPU holds: its view (interpreter) */
        uint8_t st = d->view_state[off / GRANULE];
        if (st == 2 || (st == 1 && !wr)) {
            if (wr)
                memcpy(d->view + off, b, n);
            else
                memcpy(b, d->view + off, n);
            leave(d);
            return 0;
        }
    }
    if (own_check(d, off, n, wr)) {
        leave(d);
        return EIO;
    } /* GPU-produced bytes could not be exported: never serve stale ones */
    if (t0) {
        uint64_t t2 = mono_ns();
        if (t2 - t0 > 20000) {
            d->rate_slow++;
            d->rate_slow_lock += t1 - t0;
            d->rate_slow_own += t2 - t1;
            d->rate_slow_at = off;
        }
    }
    /* The checked copy: no GPU writer may remain, a write invalidates watched GPU copies (versions), lanes per aperture. */
    unsigned x = cpu_xor(d, ap1, off, wr);
    PtR2IoResult r = wr ? pt_r2_io_cpu_write(d->io, off, b, n, x) : pt_r2_io_cpu_read(d->io, off, b, n, x);
    d->stats.cpu_vram_accesses++;
    d->stats.cpu_vram_bytes += n;
    if (wr && x != aperture_xor(d, ap1)) {
        static unsigned shown;
        if (shown++ < 16)
            fprintf(stderr,
                    "optics-frontend: CPU write at VRAM %#x (aperture %d) in SURFACE%d: lanes xor %u instead of %u\n",
                    off, ap1, cpu_region(d, off), x, aperture_xor(d, ap1));
    }
    leave(d);
    if (r != PT_R2_IO_OK) {
        static unsigned shown;
        if (shown++ < 8)
            fprintf(stderr, "optics-frontend: VRAM %s at %#x: %s\n", wr ? "write" : "read", off, pt_r2_io_result(r));
        return EIO;
    }
    return 0;
}
/* Boot interface of the OpenBIOS fork (Bochs VBE index/data and the VGA DAC). */
static int port_access(PtRadeon *d, unsigned port, uint8_t *b, unsigned n, int wr);
int pt_radeon_port(PtRadeon *d, unsigned port, uint8_t *b, unsigned n, int wr) {
    if (!d || !b || !n)
        return EINVAL;
    enter(d);
    int r = port_access(d, port, b, n, wr);
    leave(d);
    return r;
}
/* The Radeon's legacy I/O ports (index/data access to the registers and VGA ports). */
static int port_access(PtRadeon *d, unsigned port, uint8_t *b, unsigned n, int wr) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n && i < 4; i++)
        v |= (uint32_t)b[i] << 8 * i;
    switch (port) {
    case 0x1ce:
        if (wr)
            d->vbe_index = v & 15;
        else {
            b[0] = (uint8_t)d->vbe_index;
            if (n > 1)
                b[1] = 0;
        }
        return 0;
    case 0x1cf:
    case 0x1d0:
        if (wr) {
            d->vbe[d->vbe_index] = (uint16_t)v;
            if (d->vbe_index == 4 || d->vbe_index <= 3)
                vbe_mode(d);
        } else {
            uint16_t r = d->vbe_index == 0    ? 0xb0c5
                         : d->vbe_index == 10 ? (uint16_t)(d->vram_bytes >> 16)
                                              : d->vbe[d->vbe_index];
            b[0] = (uint8_t)r;
            if (n > 1)
                b[1] = (uint8_t)(r >> 8);
        }
        return 0;
    case 0x3c8:
        if (wr) {
            d->dac_write = v & 255;
            d->dac_component = 0;
        } else
            b[0] = (uint8_t)d->dac_write;
        return 0;
    case 0x3c7:
        if (wr) {
            d->dac_read = v & 255;
            d->dac_component = 0;
        }
        return 0;
    case 0x3c9:
        if (wr) {
            d->dac[d->dac_write][d->dac_component] = (uint8_t)v;
            if (++d->dac_component == 3) {
                d->dac[d->dac_write][3] = 255;
                d->dac_component = 0;
                d->dac_write = (d->dac_write + 1) & 255;
            }
        } else {
            b[0] = d->dac[d->dac_read][d->dac_component];
            if (++d->dac_component == 3) {
                d->dac_component = 0;
                d->dac_read = (d->dac_read + 1) & 255;
            }
        }
        return 0;
    default:
        if (!wr)
            memset(b, 0, n);
        return 0; /* legacy VGA ports without a modelled effect read as zero */
    }
}
/* ---- Scanout publication (CPU owner fills, UI leases; the UI never reads VRAM or the renderer) ---- */
static void slot_drop(Slot *s) {
    if (s->native && exec_ops.frame_release)
        exec_ops.frame_release(s->native);
    s->native = s->texture = NULL;
}
/* Frees a frame slot's pixel memory and its native frame. */
static void slot_free(Slot *s) {
    slot_drop(s);
    if (s->handle) {
        if (storage.destroy)
            storage.destroy(storage.opaque, s->handle);
    } else
        free(s->bytes);
    s->handle = NULL;
    s->bytes = NULL;
    s->capacity = 0;
}
/* A slot the UI does not hold and that is not the newest published frame (which stays available); unpublished while
 * it is refilled. NULL when the UI holds every other slot. */
static Slot *slot_take(PtRadeon *d) {
    Slot *best = NULL;
    uint64_t newest = 0;
    pthread_mutex_lock(&d->frame_lock);
    for (unsigned i = 0; i < FRAME_SLOTS; i++)
        if (d->slot[i].seq > newest)
            newest = d->slot[i].seq;
    for (unsigned i = 0; i < FRAME_SLOTS; i++) {
        Slot *s = &d->slot[i];
        if (!s->refs && (!newest || s->seq != newest) && (!best || s->seq < best->seq))
            best = s;
    }
    if (best)
        best->seq = 0;
    pthread_mutex_unlock(&d->frame_lock);
    return best;
}
/* force: a pixel copy now (CPU-owner screenshots), materializing GPU-owned scanout bytes if needed. Returns 1 when a
 * frame was published, -1 while a native frame is in flight (retry at the next service tick). */
static int publish_scanout(PtRadeon *d, int force) {
    uint32_t w = d->monitor_w, h = d->monitor_h, bpp = 32, line = w * 4, offset = 0;
    const uint8_t *monitor = d->monitor; /* another card's picture (pt_radeon_monitor), published once as it comes */
    if (monitor && !d->monitor_new)
        return 0;
    d->monitor_new = 0;
    if (!monitor && !scanout_mode(d, &w, &h, &bpp, &line, &offset))
        return 0;
    if (!monitor && view_sync(d, offset, (uint64_t)line * h))
        return 0; /* CPU pixels of the view, also for a native frame */
    uint32_t mode[5] = {offset, w, h, bpp, line};
    void *native = NULL, *texture = NULL;
    int kind = OPTICS_FRAME_NONE;
    if (!monitor && !force && exec_ops.frame && bpp == 32)
        kind = exec_ops.frame(d->exec, d, offset, w, h, line, &native, &texture);
    if (kind == OPTICS_FRAME_PENDING)
        return -1;
    if (kind == OPTICS_FRAME_SAME)
        return 0;
    if (kind == OPTICS_FRAME_FAILED) {
        failed(d, "native scanout frame");
        return 0;
    }
    if (kind == OPTICS_FRAME_NONE && !monitor) {
        /* CPU-drawn scanout: copy VRAM rows, only when something wrote VRAM since */
        /* (direct VRAM: CPU writes are not seen, copy at every display period) */
        if (!force && !d->direct && d->frame_seq && d->published_writes == d->vram_writes &&
            !memcmp(mode, d->published_mode, sizeof mode))
            return 0;
        if (own_check(d, offset, (uint64_t)line * h, 0))
            return 0;
    }
    Slot *s = slot_take(d);
    if (!s) {
        if (native && exec_ops.frame_release)
            exec_ops.frame_release(native);
        return 0;
    }
    slot_drop(s);
    PtRadeonFrame r = {0};
    if (kind == OPTICS_FRAME_READY) {
        s->native = native;
        s->texture = texture;
        r.metal_texture = texture;
        d->stats.native_frames++;
    } else {
        size_t need = (size_t)line * h;
        if (s->capacity < need) {
            slot_free(s);
            if (storage.create)
                s->handle = storage.create(storage.opaque, need, &s->bytes);
            else
                s->bytes = malloc(need);
            if (!s->bytes) {
                s->handle = NULL;
                return 0;
            }
            s->capacity = need;
        }
        memcpy(s->bytes, monitor ? monitor : d->vram + offset, (size_t)line * h);
        r.metal_buffer = s->handle;
        r.pixels = s->bytes;
        d->published_writes = d->vram_writes;
        d->stats.copied_frames++;
    }
    r.width = w;
    r.height = h;
    r.bpp = bpp == 16 && !monitor && (d->reg[CRTC_GEN_CNTL / 4] >> 8 & 7) == 3 ? 15 : bpp;
    r.line = line; /* 15: 1555 */
    memcpy(r.palette, d->dac, sizeof r.palette);
    unsigned x = aperture_xor(d, (int)d->fb_ap);
    r.big_endian = !monitor && !(bpp == 32 && x == 3) && !(bpp == 16 && x == 1);
    memcpy(d->published_mode, mode, sizeof mode);
    pthread_mutex_lock(&d->frame_lock);
    r.ticket = (PtGpuTicket){d->epoch, ++d->frame_seq};
    r.slot = (unsigned)(s - d->slot);
    s->f = r;
    s->seq = d->frame_seq;
    pthread_mutex_unlock(&d->frame_lock);
    /* pace: gaps while frames stream (the one before came within 100 ms); 100 ms or more is a stall the user sees */
    uint64_t now = mono_ns(), gap = now - d->pace_ns, v[8];
    d->pace_ns = now;
    ledger(d, now, v);
    if (d->pace_gap && d->pace_gap < 100000000u && gap >= 100000000u && gap < 1000000000u) {
        stall_note(d, now, gap, v);
        if (optics_frontend_stall_hook)
            optics_frontend_stall_hook(gap);
    }
    memcpy(d->mark, v, sizeof v);
    d->pending_since = 0;
    if (d->pace_gap && d->pace_gap < 100000000u && gap < 1000000000u) {
        static const uint32_t bound[] = {20, 34, 50, 100, 250, 500};
        unsigned b = 0;
        while (b < 6 && gap >= bound[b] * 1000000ull)
            b++;
        d->pace_bucket[b]++;
        d->pace_frames++;
        d->pace_time += gap;
        if (gap > d->pace_max)
            d->pace_max = gap;
    }
    d->pace_gap = gap;
    d->stats.frames++;
    return 1;
}
/* CPU owner, about every millisecond: VBL, a CP waiting on a completion fence (or with packets left by its budget),
 * and at the display period the scanout publication. */
static void service(PtRadeon *d, uint64_t guest_ns);
/* Latches 60 Hz VBL under leaf irq_lock so VBL delivery never stalls when the CP thread holds d->lock. */
static uint64_t latch_vblank(PtRadeon *d, uint64_t guest_ns) {
    pthread_mutex_lock(&d->irq_lock);
    uint64_t vb = d->vblank_ns;
    if (guest_ns - vb >= 16666667u) {
        vb = guest_ns - guest_ns % 16666667u;
        d->vblank_ns = vb;
        d->int_status |= INT_VBLANK;
        d->crtc_status |= CRTC_VBLANK_SAVE;
        uint32_t icntl = d->int_cntl;
        irq_update_locked(d);
        pthread_mutex_unlock(&d->irq_lock);
        static unsigned shown;
        if (icntl && shown++ < 4)
            fprintf(stderr, "optics-frontend: vblank with GEN_INT_CNTL %08x\n", icntl);
        return vb;
    }
    pthread_mutex_unlock(&d->irq_lock);
    return vb;
}
/* The CPU owner does not wait behind a long CP hold (a GPU wait): it latches VBL under irq_lock, skips the rest of the
 * tick and runs the guest; scanout publication and CP wake follow on a later tick. */
uint64_t pt_radeon_service(PtRadeon *d, uint64_t guest_ns) {
    if (!d)
        return UINT64_MAX;
    uint64_t vb = latch_vblank(d, guest_ns);
    if (d->cp_async) {
        atomic_fetch_add_explicit(&d->want, 1, memory_order_relaxed);
        int busy = try_take_n(d, 256);
        atomic_fetch_sub_explicit(&d->want, 1, memory_order_relaxed);
        if (busy) {
            d->service_skips++; /* the caller's thread only */
            return guest_ns + 1000000;
        }
        drain_async_wptr(d);
    }
    service(d, guest_ns);
    uint64_t next = vb + 16666667u, publish = d->published_ns + 16666667u;
    if (publish > guest_ns && publish < next)
        next = publish;
    if (cp_pending(d) || d->engaged || d->frame_pending || rate_on())
        next = guest_ns + 1000000;
    leave(d);
    return next;
}
/* Periodic device work in guest time: CP wake, deferred completions, and 60 Hz scanout publication. */
static void service(PtRadeon *d, uint64_t guest_ns) {
    d->guest_ns = guest_ns;
    if (cp_pending(d)) {
        if (!d->cp_async)
            cp_run(d, 0);
        else if (d->cp_sleeping)
            pt_event_signal(&d->cp_event);
    } /* a missed wake costs one tick */
    if (d->engaged)
        return; /* the executor is inside the CP's packet: statistics and the scanout publication follow on a later tick */
    if (rate_on())
        rate_tick(d);
    if (d->frame_pending)
        d->frame_pending = publish_scanout(d, 0) < 0;
    uint32_t w, h, bpp, line, offset;
    if (guest_ns - d->published_ns >= 16666667u && scanout_mode(d, &w, &h, &bpp, &line, &offset)) {
        static uint32_t last[4];
        static unsigned shown; /* development trace: scanout geometry changes */
        if (optics_trace() && (last[0] != offset || last[1] != line || last[2] != w || last[3] != h) && shown++ < 32) {
            fprintf(stderr, "optics-frontend: scanout %#x %ux%u line %u bpp %u\n", offset, w, h, line, bpp);
            last[0] = offset;
            last[1] = line;
            last[2] = w;
            last[3] = h;
        }
        d->published_ns = guest_ns;
        if (!d->frame_pending) {
            d->frame_pending = publish_scanout(d, 0) < 0;
            d->pending_since = d->frame_pending ? mono_ns() : 0;
        }
        /* development: OPTICS_SURFACE_DUMP, by host seconds since the first service call (the input script's clock is the
         * host's; guest time runs at its own rate), from 55 s every 3 s, 12 dumps */
        static const char *dir;
        static int checked;
        static uint64_t t0, next;
        static unsigned n;
        uint64_t host = mono_ns();
        if (!checked) {
            checked = 1;
            dir = getenv("OPTICS_SURFACE_DUMP");
            t0 = host;
            next = t0 + 55000000000ull;
        }
        if (dir && exec_ops.dump && host >= next && n < 12) {
            next = host + 3000000000ull;
            exec_ops.dump(d->exec, d, dir, n++);
        }
    }
}
/* Capability/status record (diagnostics.h, ABI 1) as English JSON: what this run actually wired and used. */
static void status(PtRadeon *d, OpticsStatus *out);
void optics_frontend_status(PtRadeon *d, OpticsStatus *out) {
    if (!out)
        return;
    if (!d) {
        *out = (OpticsStatus){.state = OPTICS_DISABLED};
        return;
    }
    enter(d);
    status(d, out);
    leave(d);
}
/* Fills the Optics status (state, features, I/O and executor metrics) for diagnostics. */
static void status(PtRadeon *d, OpticsStatus *out) {
    OpticsStatus s = {.state = d->stats.failed ? OPTICS_FAILED : OPTICS_READY, .features = OPTICS_HARDWARE_FRONTEND};
    if (exec_ops.status)
        exec_ops.status(d->exec, d, &s);
    PtR2IoStats io;
    pt_r2_io_stats(d->io, &io);
    s.features |= OPTICS_MEMORY_IO;
    if (io.fatal)
        s.state = OPTICS_FAILED;
    if (d->stats.native_frames)
        s.features |= OPTICS_HOST_FRAMES;
    if (d->stats.direct_switches)
        s.features |= OPTICS_CPU_GUARDS; /* guarded direct VRAM was mapped at least once this run */
    const unsigned index[] = {OPTICS_HOST_NS,     OPTICS_RUN_EPOCH,   OPTICS_GPU_DONE,      OPTICS_CPU_GUARD_FAULTS,
                              OPTICS_UNSUPPORTED, OPTICS_IO_READS,    OPTICS_IO_WRITES,     OPTICS_INVALIDATIONS,
                              OPTICS_IO_BUSY,     OPTICS_GUARD_CALLS, OPTICS_WATCHED_PAGES, OPTICS_IO_SNAPSHOT_BYTES};
    const uint64_t value[] = {mono_ns(),
                              d->epoch,
                              pt_r2_timeline_gpu_done(d->tl),
                              d->stats.guard_faults,
                              d->stats.draws_refused + d->stats.packets_refused + d->stats.blits_refused,
                              io.cpu_reads,
                              io.cpu_writes,
                              io.invalidations,
                              io.busy,
                              io.guard_calls,
                              io.pages,
                              io.snapshot_bytes};
    for (unsigned i = 0; i < sizeof index / sizeof *index; i++) {
        s.metric[index[i]] = value[i];
        s.known |= UINT64_C(1) << index[i];
    }
    *out = s;
}
/* Prints the frontend's statistics at exit. */
void pt_radeon_stats(PtRadeon *d, FILE *f) {
    if (!d || !f)
        return;
    enter(d);
    OpticsFrontendStats s = d->stats;
    s.rbbm_reads += atomic_load_explicit(&d->rbbm_reads_async, memory_order_relaxed);
    pthread_mutex_lock(&d->irq_lock);
    s.vblank_reads += d->vblank_reads_irq;
    s.vblank_acks += d->vblank_acks_irq;
    pthread_mutex_unlock(&d->irq_lock);
    int direct = d->direct;
    uint64_t pf = d->pace_frames, pt = d->pace_time, pm = d->pace_max, pb[7], lw = d->lock_waits, ln = d->lock_wait_ns,
             lm = d->lock_wait_max, sk = d->service_skips, gw[2][3];
    memcpy(pb, d->pace_bucket, sizeof pb);
    memcpy(gw, d->gpu_wait, sizeof gw);
    uint64_t cp[8], ss[10], sb[6];
    ledger(d, mono_ns(), cp);
    memcpy(ss, d->stall_sum, sizeof ss);
    memcpy(sb, d->stall_by, sizeof sb);
    char longest[640] = "";
    for (unsigned i = 0, k = 0; i < 8 && k < sizeof longest; i++)
        if (d->stall[i].gap) {
            const uint64_t *x = d->stall[i].v;
            k += (unsigned)snprintf(longest + k, sizeof longest - k, " %.0f: %.0f/%.0f/%.0f/%.0f/%.0f | %.0f, %.0f, %.0f, %llu;",
                                    d->stall[i].gap / 1e6, x[3] / 1e6, x[4] / 1e6, x[2] / 1e6, x[1] / 1e6, x[0] / 1e6,
                                    x[5] / 1e6, x[6] / 1e6, x[8] / 1e6, (unsigned long long)x[7]);
        }
    char sites[512] = "";
    for (unsigned i = 0, k = 0; i < 8 && d->wait_site[i].line && k < sizeof sites; i++)
        k += (unsigned)snprintf(sites + k, sizeof sites - k, " line %u: %llu (%.2f s, longest %.1f ms);", d->wait_site[i].line,
                                (unsigned long long)d->wait_site[i].n, d->wait_site[i].ns / 1e9, d->wait_site[i].max / 1e6);
    leave(d);
    if (sites[0])
        fprintf(f, "device entries that waited 1 ms or more for the CP, by entry (frontend.c line):%s\n", sites);
    fprintf(f,
            "GPU waits inside executor calls: the CP thread %llu (%.2f s, longest %.1f ms; the device lock %s), other "
            "threads %llu holding it (%.2f s, longest %.1f ms)\n",
            (unsigned long long)gw[0][0], gw[0][1] / 1e9, gw[0][2] / 1e6,
            gpu_wait_unlock_on() ? "released" : "held: OPTICS_GPU_WAIT_UNLOCK=0", (unsigned long long)gw[1][0], gw[1][1] / 1e9,
            gw[1][2] / 1e6);
    fprintf(f,
            "CP thread over the session: running %.1f s (of it GPU waits %.1f s), waiting for a shader %.1f s, for a "
            "completion fence %.1f s, idle %.1f s\n",
            cp[3] / 1e9, cp[4] / 1e9, cp[2] / 1e9, cp[1] / 1e9, cp[0] / 1e9);
    fprintf(f,
            "stalls of 100 ms or more while streaming: %llu, %.2f s; the CP thread in them: executing %.2f s, GPU waits "
            "%.2f s, shader %.2f s, fence %.2f s, idle %.2f s; other threads' GPU waits %.2f s, entries waiting for the CP "
            "%.2f s, the frame's GPU copy in flight %.2f s, draws %llu; by the CP's largest share: executing %llu, GPU wait "
            "%llu, shader %llu, fence %llu, idle %llu (without a single draw: %llu)\n",
            (unsigned long long)(sb[0] + sb[1] + sb[2] + sb[3] + sb[4]), ss[9] / 1e9, ss[3] / 1e9, ss[4] / 1e9,
            ss[2] / 1e9, ss[1] / 1e9, ss[0] / 1e9, ss[5] / 1e9, ss[6] / 1e9, ss[8] / 1e9, (unsigned long long)ss[7],
            (unsigned long long)sb[3], (unsigned long long)sb[4], (unsigned long long)sb[2], (unsigned long long)sb[1],
            (unsigned long long)sb[0], (unsigned long long)sb[5]);
    if (longest[0])
        fprintf(f,
                "the longest stalls, ms (gap: CP executing/GPU wait/shader/fence/idle | other threads' GPU waits, entry "
                "waits, frame copy in flight, draws):%s\n",
                longest);
    fprintf(f,
            "frame pacing: %llu frames while streaming, %.1f s (%.1f fps); gaps <20 ms %llu, <34 %llu, <50 %llu, <100 %llu, stalls <250 ms %llu, <500 %llu, <1 s %llu, longest %.0f ms; "
            "device entries that waited 10 ms or more for the CP: %llu (%.2f s, longest %.0f ms); service ticks skipped behind the CP: %llu\n",
            (unsigned long long)pf, pt / 1e9, pt ? pf * 1e9 / pt : 0.0, (unsigned long long)pb[0],
            (unsigned long long)pb[1], (unsigned long long)pb[2], (unsigned long long)pb[3], (unsigned long long)pb[4],
            (unsigned long long)pb[5], (unsigned long long)pb[6], pm / 1e6, (unsigned long long)lw, ln / 1e9, lm / 1e6, (unsigned long long)sk);
    fprintf(f,
            "optics-frontend: draws %llu packets %llu type0 %llu IBs %llu blits %llu (%llu bytes) refused: draws %llu packets %llu blits %llu; "
            "faults %llu (last %08x) writebacks %llu frames %llu (native %llu copied %llu) fence waits %llu completions deferred %llu RBBM reads %llu export failures %llu; "
            "VRAM %s (switches %llu), CPU view faults %llu (late syncs %llu, written granules returned %llu); approximated draws: mip %llu border %llu aniso %llu tiled %llu signed %llu yuv %llu wide %llu fixed %llu%s%s\n",
            (unsigned long long)s.draws, (unsigned long long)s.packets, (unsigned long long)s.type0_words,
            (unsigned long long)s.ib_launches, (unsigned long long)s.blits, (unsigned long long)s.blit_bytes,
            (unsigned long long)s.draws_refused, (unsigned long long)s.packets_refused,
            (unsigned long long)s.blits_refused, (unsigned long long)s.translate_faults, s.last_fault_address,
            (unsigned long long)s.writebacks, (unsigned long long)s.frames, (unsigned long long)s.native_frames,
            (unsigned long long)s.copied_frames, (unsigned long long)s.fence_waits,
            (unsigned long long)s.completions_deferred, (unsigned long long)s.rbbm_reads,
            (unsigned long long)s.materialize_failures, direct ? "CPU view" : "trapped",
            (unsigned long long)s.direct_switches, (unsigned long long)s.guard_faults,
            (unsigned long long)s.guard_emulated, (unsigned long long)s.guard_groups, (unsigned long long)s.approx_mip,
            (unsigned long long)s.approx_border, (unsigned long long)s.approx_aniso, (unsigned long long)s.approx_tiled,
            (unsigned long long)s.approx_signed, (unsigned long long)s.approx_yuv, (unsigned long long)s.approx_wide,
            (unsigned long long)s.approx_fixed, s.failed ? "; FAILED" : "",
            strict() ? "; strict" : "; DEGRADED (refusals continue)");
    if (diag_on()) {
        fprintf(f, "optics-diag: reads by the surface's last writer (all/naming another tiling):");
        for (int i = 0; i < DIAG_WRITERS; i++)
            fprintf(f, " %s %llu/%llu,", diag_by[i], (unsigned long long)s.diag_reads[i],
                    (unsigned long long)s.diag_differs[i]);
        fprintf(f, " tiled reads of GART %llu\n", (unsigned long long)s.diag_gart_tiled);
    }
}
static int reset(PtRadeon *d);
int pt_radeon_reset(PtRadeon *d) {
    if (!d)
        return EINVAL;
    enter(d);
    int r = reset(d);
    leave(d);
    return r;
}
/* Resets the GPU state (driver reset or reboot): returns the CPU view of VRAM, waits for frames still in use and
 * clears registers and rings. */
static int reset(PtRadeon *d) {
    view_sync(d, 0, d->vram_bytes); /* the CPU's bytes go back before the registers (and lanes) are cleared */
    pthread_mutex_lock(&d->frame_lock);
    int held = 0;
    for (unsigned i = 0; i < FRAME_SLOTS; i++)
        held |= d->slot[i].refs != 0;
    if (!held)
        for (unsigned i = 0; i < FRAME_SLOTS; i++)
            d->slot[i].seq = 0; /* no frame of the previous run is shown again */
    pthread_mutex_unlock(&d->frame_lock);
    if (held)
        return EBUSY;
    for (unsigned i = 0; i < FRAME_SLOTS; i++)
        slot_drop(&d->slot[i]);
    /* GPU-owned results go back to VRAM and every executor resource of the old run is dropped (its epoch ends). */
    int executor_failed = exec_ops.reset && exec_ops.reset(d->exec, d);
    if (executor_failed)
        fprintf(stderr, "optics-frontend: executor reset could not export every GPU result\n");
    /* Every page open and every token of the old run stale (CPU stopped); a protection failure leaves the device failed. */
    if (pt_r2_io_reset(d->io) != PT_R2_IO_OK)
        failed(d, "VRAM guard reset");
    if (d->ring_ready)
        pt_r2_ring_destroy(&d->ring);
    (void)pt_r2_timeline_reset(d->tl);
    atomic_store_explicit(&d->cp_ring_fast, 0, memory_order_release);
    atomic_store_explicit(&d->async_wptr_packed, 0, memory_order_relaxed);
    d->issued = 0;
    d->defer_head = d->defer_count = 0;
    d->held = 0;
    d->ring_ready = 0;
    d->cp_wait = 0;
    d->draw_wait = 0;
    d->cp_kicked = 0;
    d->ring_stalled = 0;
    d->frame_pending = 0;
    pthread_mutex_lock(&d->irq_lock);
    d->int_status = 0;
    d->int_cntl = 0;
    irq_update_locked(d);
    pthread_mutex_unlock(&d->irq_lock);
    if (d->stream)
        optics_stream_reset(d->stream);
    optics_r300_state_reset(d->r300);
    uint32_t fb = (uint32_t)(((d->vram_bytes >> 16) - 1) << 16);
    memset(d->reg, 0, sizeof d->reg);
    d->reg[MC_FB_LOCATION / 4] = fb;
    d->macros = 0;
    d->reg[DP_WRITE_MASK / 4] = 0xffffffffu;
    d->direction_written = 0;
    pt_gui2d_init(&d->g2d, NULL, 0);
    d->epoch++;
    PtR2IoStats is;
    pt_r2_io_stats(d->io, &is);
    d->stats.failed = executor_failed || is.fatal;
    if (d->config.width && d->config.height)
        boot_mode(d, d->config.width, d->config.height, 32, 0);
    else
        direct_update(d);
    return d->stats.failed ? EIO : 0;
}
/* UI (any thread): the newest published immutable frame, leased until pt_radeon_frame_release. On the CPU owner (screen
 * shots) a pixel copy of the current scanout is published first. */
int pt_radeon_frame_acquire(PtRadeon *d, PtRadeonFrame *f) {
    if (!d || !f)
        return 0;
    if (pthread_equal(pthread_self(), d->owner)) {
        enter(d);
        publish_scanout(d, 1);
        leave(d);
    }
    pthread_mutex_lock(&d->frame_lock);
    Slot *best = NULL;
    for (unsigned i = 0; i < FRAME_SLOTS; i++)
        if (d->slot[i].seq && (!best || d->slot[i].seq > best->seq))
            best = &d->slot[i];
    if (best) {
        best->refs++;
        *f = best->f;
    }
    pthread_mutex_unlock(&d->frame_lock);
    return best != NULL;
}
/* CPU owner (radeon.h): the frames published are this picture's until NULL gives the monitor back. */
void pt_radeon_monitor(PtRadeon *d, const uint32_t *pixels, unsigned width, unsigned height) {
    if (!d)
        return;
    enter(d);
    d->monitor = (const uint8_t *)pixels;
    d->monitor_w = width;
    d->monitor_h = height;
    d->monitor_new = 1;
    (void)publish_scanout(d, !pixels); /* back to the card's own scanout: a pixel copy now, whatever was published last */
    leave(d);
}
void pt_radeon_frame_release(PtRadeon *d, const PtRadeonFrame *f) {
    if (!d || !f || f->slot >= FRAME_SLOTS)
        return;
    pthread_mutex_lock(&d->frame_lock);
    if (d->slot[f->slot].refs)
        d->slot[f->slot].refs--;
    pthread_mutex_unlock(&d->frame_lock);
}
/* CPU stopped, UI detached and its last presentation drained (radeon.h): the executor drains its GPU work first. */
void pt_radeon_close(PtRadeon *d) {
    if (!d)
        return;
    if (d->cp_async) { /* the CP thread stops between two packets; from here on the caller is the only owner */
        enter(d);
        atomic_store_explicit(&d->cp_ring_fast, 0, memory_order_release);
        d->cp_quit = 1;
        leave(d);
        pt_event_signal(&d->cp_event);
        pthread_join(d->cp, NULL);
        d->cp_async = 0;
        pt_event_destroy(&d->cp_event);
        pthread_cond_destroy(&d->settled);
        pthread_mutex_destroy(&d->lock);
    }
    pt_radeon_stats(d, stderr); /* one line at exit: executed/refused work, fences, frames, failures */
    OpticsStatus s;
    optics_frontend_status(d, &s);
    char text[2048];
    if (optics_status_json(&s, text, sizeof text))
        fprintf(stderr, "optics-status: %s", text);
    if (exec_ops.destroy)
        exec_ops.destroy(d->exec, d);
    d->exec = NULL;
    if (d->direct) {
        d->config.vram_guard(d->config.map_opaque, NULL, NULL);
        d->config.direct_map(d->config.map_opaque, NULL, 0, 0);
        d->direct = 0;
    } /* before freeing VRAM */
    if (d->view) {
        munmap(d->view, d->vram_bytes);
        free(d->view_state);
    }
    pt_r2_io_destroy(d->io);
    pt_r2_guard_destroy(d->guards);
    pt_r2_timeline_destroy(d->tl);
    for (unsigned i = 0; i < FRAME_SLOTS; i++)
        slot_free(&d->slot[i]);
    if (d->ring_ready)
        pt_r2_ring_destroy(&d->ring);
    pthread_mutex_destroy(&d->irq_lock);
    pthread_mutex_destroy(&d->frame_lock);
    optics_stream_destroy(d->stream);
    optics_r300_state_destroy(d->r300);
    optics_r100_destroy(d->r100);
    optics_r200_destroy(d->r200);
    munmap(d->vram, d->vram_bytes);
    free(d->imm_data);
    free(d->imm_edge);
    free(d->hd.row);
    free(d);
}
void optics_frontend_stats(const PtRadeon *d, OpticsFrontendStats *s) {
    if (d && s) {
        PtRadeon *m = (PtRadeon *)d;
        *s = d->stats;
        s->rbbm_reads += atomic_load_explicit(&m->rbbm_reads_async, memory_order_relaxed);
        pthread_mutex_lock(&m->irq_lock);
        s->vblank_reads += d->vblank_reads_irq;
        s->vblank_acks += d->vblank_acks_irq;
        pthread_mutex_unlock(&m->irq_lock);
    }
}
void optics_frontend_cpu_vram(const PtRadeon *d, uint64_t *accesses, uint64_t *bytes) {
    *accesses = d ? d->stats.cpu_vram_accesses : 0;
    *bytes = d ? d->stats.cpu_vram_bytes : 0;
}
uint32_t optics_frontend_register(const PtRadeon *d, uint32_t a) {
    return d && a < REG_BYTES ? d->reg[a / 4] : 0;
}
int optics_frontend_r200(const PtRadeon *d) {
    return d && d->r200;
}
size_t optics_frontend_scanout(PtRadeon *d, uint8_t *out, size_t cap, uint32_t *w, uint32_t *h, uint32_t *bpp,
                               uint32_t *line) {
    uint32_t offset;
    if (!d || !scanout_mode(d, w, h, bpp, line, &offset))
        return 0;
    if (own_check(d, offset, (uint64_t)*line * *h, 0))
        return 0;
    size_t row = (size_t)*w * (*bpp / 8), n = row * (*h);
    if (n > cap)
        return 0;
    for (uint32_t y = 0; y < *h; y++)
        memcpy(out + y * row, d->vram + offset + (size_t)y * (*line), row);
    return n;
}
unsigned optics_frontend_cpu_view_xor(const PtRadeon *d) {
    return d ? aperture_xor(d, (int)d->fb_ap) : 0;
}
/* Issues the next timeline job (a draw's GPU work) and remembers it as the newest. */
uint64_t optics_frontend_job(PtRadeon *d) {
    uint64_t s = d && d->tl ? pt_r2_timeline_issue(d->tl) : 0;
    if (s)
        d->issued = s;
    return s;
}
/* The executor submits the newest job's GPU work. Nonzero: accepted. */
int optics_frontend_timeline_submit(PtRadeon *d, PtR2TimelineToken *t) {
    return d && d->tl && pt_r2_timeline_submit(d->tl, d->issued, t) == PT_R2_READY;
}
/* The GPU finished a job (success or not). */
void optics_frontend_timeline_complete(PtRadeon *d, PtR2TimelineToken t, int success) {
    if (d && d->tl)
        (void)pt_r2_timeline_complete(d->tl, t, success);
}
/* Is the CP idle (no work queued or running)? */
int optics_frontend_idle(PtRadeon *d) {
    if (!d)
        return 0;
    enter(d);
    int idle = !cp_busy(d);
    leave(d);
    return idle;
}
/* Another device's DMA reaches guest RAM [at, at+n): GPU ownership first. Any CPU-side thread; 0, EAGAIN (the GPU
 * still owns it: retry later) or EIO. */
int optics_frontend_ram_before(PtRadeon *d, uint64_t at, size_t n, int write) {
    if (!pt_r2_io_ram_tracked(d->io, at, n))
        return 0; /* no GPU page there: nothing to wait for or invalidate, so no wait behind the CP's lock either */
    enter(d);
    PtR2IoResult r = pt_r2_io_before_physical(d->io, 1, at, n, write);
    leave(d);
    return r == PT_R2_IO_OK ? 0 : r == PT_R2_IO_BUSY ? EAGAIN : EIO;
}
/* A GPU address inside the frame-buffer window: its VRAM offset in *off. 0: not VRAM. */
int optics_frontend_vram_offset(const PtRadeon *d, uint64_t gpu, uint64_t *off) {
    uint64_t base, len;
    if (!optics_r300_memory_window(d->reg[MC_FB_LOCATION / 4], &base, &len) || gpu < base || gpu - base >= len ||
        gpu - base >= d->vram_bytes)
        return 0;
    *off = gpu - base;
    return 1;
}
