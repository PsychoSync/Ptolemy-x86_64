/* SPDX-License-Identifier: GPL-2.0-or-later */
/* PowerPC G3/G4 -> x86_64 userspace dynamic binary translator.
 *
 * Host ABI and reserved registers inside JIT code:
 *   RBP : CPU *c
 *   R12 : X64Tlb *tlb
 *   R13 : int64_t execution budget (blocks/back-edges before IRQ & SMP yield)
 *   RBX, R14, R15, R8, R9, R10 : per-block cached guest GPRs
 *   RAX, RCX, RDX, RSI, RDI, R11 : scratch / ABI / multiply-divide / TLB temps
 *   RSP : 16-byte aligned before any C helper call
 */
#if defined(__x86_64__)
#include "exec_backend.h"
#include "smp.h"
#include "x86_64_emit.h"
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    X64_CODE_BYTES = 512u << 20,
    X64_HT_SIZE = 1u << 21,
    X64_HT_PROBES = 16,
    X64_MAX_BLOCKS = 1u << 20,
    X64_TLB_ENTRIES = 16384,
    X64_BUDGET = 32768,
    X64_HVF_BUDGET = 65536,
    X64_MAX_STUBS = 512,
    X64_DEFAULT_MAXBLK = 128
};

enum {
    X64_EXIT_LINK_MISS = 1,
    X64_EXIT_IND = 2,
    X64_EXIT_INTERP = 3,
    X64_EXIT_FAULT = 4,
    X64_EXIT_BUDGET = 5,
    X64_EXIT_SO = 6,
    X64_EXIT_MMIO_BURST = 7
};

#define CPU_OFF(f) ((int32_t)offsetof(CPU, f))

typedef struct {
    _Atomic uint64_t tag;
    intptr_t delta; /* host_page - (ea & ~0xFFF) */
} X64TlbEntry;
_Static_assert(sizeof(X64TlbEntry) == 16 && offsetof(X64TlbEntry, tag) == 0 && offsetof(X64TlbEntry, delta) == 8, "X64TlbEntry layout");

typedef struct {
    X64SharedArea sh;
    X64TlbEntry rd[X64_TLB_ENTRIES];
    X64TlbEntry wr[X64_TLB_ENTRIES];
} X64Tlb;

_Static_assert(offsetof(X64Tlb, sh) == 0, "X64SharedArea must lead X64Tlb");
_Static_assert(offsetof(X64Tlb, sh) == 0 && sizeof(X64SharedArea) <= 0x40000u, "X64SharedArea > 256 KiB");
_Static_assert(offsetof(X64SharedArea, vmx) == 32, "X64SharedArea vmx offset mismatch");
_Static_assert((offsetof(X64SharedArea, vs_sr) & 15u) == 0, "X64SharedArea vs_sr must be 16-byte aligned");
_Static_assert((offsetof(X64SharedArea, vmx) + offsetof(X64VmxConsts, sign64)) % 16 == 0,
               "X64VmxConsts.sign64 must be 16-byte aligned");

#define TLB_OFF(f) ((int32_t)offsetof(X64Tlb, f))
#define SHARED_OFF(f) ((int32_t)offsetof(X64SharedArea, f))

typedef struct {
    uint32_t pc;
    uint32_t phys_page;
    uint32_t mode;
    uint32_t gen;
    uint8_t *code;
} X64Block;

typedef struct {
    CPU *cpu;
    X64Tlb *tlb;
    uint32_t last_xgen;
    uint32_t last_bgen;
    uint32_t last_srgen;
    uint32_t last_cgen;
    uint32_t last_mode_mmu;
    uint64_t last_prot_gen;
    uint64_t last_flush_gen;
    uint32_t l1_mmu_gen;
    uint32_t l2_gen;
    uint32_t next_asid_epoch;
    uint64_t asid_tick;
    uint64_t asid_used[X64_HV_DR1_SLOTS];
    _Atomic uint64_t pending_tlbie_mask;
    _Atomic int pending_tlbie_all;
    _Atomic int in_guest;
    X64L2Entry *l2_tab;
    uint64_t l2_gva;
    uint32_t l2_victim;
    uint64_t blocks;
    uint64_t tlb_misses;
    uint64_t ind_exits;
    uint64_t interp_fallbacks;
    uint64_t vcpu_loop_ticks;
    uint64_t compile_ticks;
    uint64_t sync_ticks;
    uint64_t interp_ticks;
    void *hv_shared;
    int active;
    int has_stats;
} X64CpuState;

static _Thread_local X64CpuState *tls_cpu_state;

enum {
    STUB_SLOW_LD = 1,
    STUB_SLOW_ST,
    STUB_LINK_EXIT,
    STUB_IND_EXIT,
    STUB_INTERP_EXIT,
    STUB_SO_EXIT,
    STUB_FP_SGL_LOAD_NAN,
    STUB_FP_SGL_STORE_DENORM,
    STUB_FP_HELPER_SIDE,
    STUB_FP_ARITH_COLD,
    STUB_SRAW_GT31,
    STUB_VMX_HELPER,
    STUB_VEC_SLOW_LD,
    STUB_VEC_SLOW_ST,
    STUB_SLOW_STWCX
};

typedef struct {
    int kind;
    size_t jcc1, jcc2;
    int has_jcc2;
    uint8_t *resume;
    uint32_t cur_pc;
    uint32_t tgt_pc;
    uint32_t icount_done;
    uint32_t insn;
    int bytes;
    int sign_ext;
    int byte_rev;
    int is_fp;
    int fp_reg;
    int upd_reg;
    int dst_reg;
    int l1_kind;
    int exit_why;
    uint8_t keep_rdi;
    int8_t fp_xa, fp_xb, fp_xc, fp_xd;
    uint8_t fp_next_mode, fp_had_en_chk, fp_n_sgl_dbl;
    uint8_t *fp_hot_commit;
    size_t fp_j_cold_fpscr, fp_j_hot_zero, fp_j_hot_range, fp_j_sgl_dbl[6];
    uint8_t snap_guest[6];
    uint8_t snap_dirty[6];
    int8_t snap_vr_guest[X64_VR_CACHE_SLOTS];
    uint8_t snap_vr_dirty[X64_VR_CACHE_SLOTS];
    uint8_t snap_xmm_is_fpr;
} X64Stub;

static const int kPool[6] = {X64_RBX, X64_R14, X64_R15, X64_R8, X64_R9, X64_R10};

typedef struct {
    X64Buf b;
    uint32_t cur_pc;
    uint32_t start_pc;
    uint32_t phys_page;
    uint32_t so;
    int fp_checked;
    int vec_checked;
    uint8_t fp_enables_ok;
    uint8_t xmm_is_fpr;
    int pr;
    int ir;
    int dr;
    int sys;
    int has_vec;
    int is_7447a;
    int target_7447a;
    uint32_t msr_mask;
    uint32_t insns;
    int slot_guest[6];
    int slot_dirty[6];
    uint32_t slot_age[6];
    uint32_t tick;
    int8_t vr_slot_guest[X64_VR_CACHE_SLOTS];
    uint8_t vr_slot_dirty[X64_VR_CACHE_SLOTS];
    uint32_t vr_slot_age[X64_VR_CACHE_SLOTS];
    uint32_t vr_tick;
    X64Stub stubs[X64_MAX_STUBS];
    int nstubs;
    X64MemSite mem_sites[256];
    int n_mem_sites;
    /* Self-loop register residency: pass 1 records the cache state at the first branch back to start_pc
     * (loop_seen); pass 2 preloads that state before loop_top and every back-edge reconciles to it, adds its
     * icount, re-checks budget/IRQ and jumps to loop_top without flushing. */
    int loop_ok;
    int loop_seen;
    uint8_t *loop_top;
    uint8_t loop_guest[6];
    uint8_t loop_dirty[6];
    int8_t loop_vr_guest[X64_VR_CACHE_SLOTS];
    uint8_t loop_vr_dirty[X64_VR_CACHE_SLOTS];
    uint8_t loop_xmm_is_fpr;
    /* code position right after a cmp/Rc=1 CR store whose signed CR value is still live in RAX */
    const uint8_t *cr_rax_pos;
    int cr_rax_f;
} X64Ctx;

/* Runtime code buffer, tables, stats, and trampolines (protected by engine lock on translation). */
static X64Buf code_buf;
static uint8_t *code_start;
static int (*enter_fn)(CPU *c, X64Tlb *tlb, void *code, int64_t budget);
static uint8_t *exit_common_fn;
static uint8_t *ras_return_fn;
static uint8_t *l1_lookup_fn;
static uint8_t *l2_lookup_fn;
static uint8_t *ras_clear_fn;
static uint8_t *exit_fault_fn;
static uint8_t *exit_interp_fn;
static uint8_t *exit_budget_fn;
static uint8_t *srsw_fn;
static uint8_t *jump_dyn_fn;
static uint8_t *fp_settle_fn;
static uint8_t *fp_settle_fprf_fn;
static uint8_t *code_reset_ptr;
static int hvf_mode;
static int hvf_invpcid;
static int64_t jit_hv_delta;

/* Fault-site table: host-only metadata, lazily committed. Sized from the code cache (one site per
 * 32 code bytes) so code_full always triggers before sites_full on real workloads. */
enum { X64_MIN_MEM_SITES = 1048576, X64_CODE_BYTES_PER_SITE = 32 };
static X64MemSite *g_mem_sites;
static size_t g_max_mem_sites;
static _Atomic size_t g_n_mem_sites;

/* After an HVF TLBIE/MTDBAT vmcall (or the userspace helper call): run the host-requested in-guest INVPCID,
 * then leave ZF clear iff the block must exit (X64_TLBIE_RET_EXIT). */
static void emit_hvf_tlb_result_test(X64Buf *b) {
    if (!hvf_mode || !hvf_invpcid) {
        x64_test_rr32(b, X64_RAX, X64_RAX);
        return;
    }
    x64_test_al_i8(b, X64_TLBIE_RET_INVPCID);
    size_t j_noinv = x64_jcc_rel8(b, X64_CC_E, 0);
    x64_mov_rm32(b, X64_R11, X64_R12, SHARED_OFF(invpcid_type));
    x64_invpcid(b, X64_R11, X64_R12, SHARED_OFF(invpcid_desc));
    x64_patch_rel8(b, j_noinv, b->p);
    x64_test_al_i8(b, X64_TLBIE_RET_EXIT);
}

typedef struct {
    uint8_t *code;
    uint8_t *dead_exit;
    uint32_t pc;
    uint32_t phys_page;
    uint32_t ht_idx;
    uint16_t ppc_bytes;
    uint8_t isdead;
    int32_t ppnext;
    uint64_t code_sum;
} X64BlockMeta;

static X64Block ht[X64_HT_SIZE];
static X64BlockMeta blk_meta[X64_MAX_BLOCKS];
static uint32_t nblk;
static int32_t pp_head[1 << 20];
static uint32_t pp_gen[1 << 20];
static uint8_t codemap[1 << 20];
enum { X64_CODE_SET_CAP = 64 };
typedef struct {
    uint32_t ea_page;
    uint32_t sr_val;
    uint32_t phys_page;
    uint8_t pr;
} X64CodeXl;
static X64CodeXl code_xl[64][X64_CODE_SET_CAP];
static uint8_t code_xl_n[64];
static uint32_t code_gen = 1;
static _Atomic uint64_t global_flush_gen = 1;
static _Atomic uint32_t l2_gen = 1;

static X64CpuState cpu_states[8];
static pthread_mutex_t tlb_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t jit_compile_lock = PTHREAD_MUTEX_INITIALIZER;

int jit_stats_on = 0;
static int jit_inited = 0;
static int maxblk = X64_DEFAULT_MAXBLK;
static int nolink = 0;
static int loop_on = 1;
static int64_t hvf_budget = X64_HVF_BUDGET;

static void ras_clear_shared(X64SharedArea *sh) {
    if (!sh)
        return;
    memset(sh->ras_pc, 0, sizeof sh->ras_pc);
    memset(sh->ras_host, 0, sizeof sh->ras_host);
    sh->ras_idx = 0;
}

static void ras_clear_all(void) {
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        if (cpu_states[i].tlb)
            ras_clear_shared(&cpu_states[i].tlb->sh);
        if (cpu_states[i].hv_shared)
            ras_clear_shared((X64SharedArea *)cpu_states[i].hv_shared);
    }
}

static _Atomic uint64_t st_compiled, st_flushes, st_links, st_icbi_kept, st_icbi_killed, st_loop_blocks;
static _Atomic uint64_t st_exits[8];
static _Atomic uint64_t st_flush_code_full, st_flush_sites_full, st_flush_icbi, st_flush_xgen, st_flush_bgen,
        st_flush_explicit;
static int pt_profile_on = 0;
static mach_timebase_info_data_t jit_tb_info;

static inline double jit_ticks_to_ms(uint64_t ticks) {
    if (!jit_tb_info.denom)
        return (double)ticks / 1e6;
    uint64_t ns = (uint64_t)((unsigned __int128)ticks * jit_tb_info.numer / jit_tb_info.denom);
    return ns / 1e6;
}

enum { X64_FPROF_SIZE = 1024 };
static int fallback_prof_on = 0;
static struct {
    _Atomic uint64_t key; /* 0 = empty; key = (op<<21)|(xo<<11)|(spr<<1)|1 */
    _Atomic uint64_t count;
} fprof_tab[X64_FPROF_SIZE];

static void fprof_record(CPU *c) {
    uint32_t in = 0;
    if (ppc_peek_insn32(c, c->pc, &in) != 0)
        return;
    uint32_t op = in >> 26;
    uint32_t xo = (op == 19 || op == 31 || op == 59 || op == 63) ? ((in >> 1) & 0x3FFu)
                : (op == 4) ? (((in & 63u) >= 32u && (in & 63u) < 48u) ? (in & 63u) : (in & 0x7FFu))
                            : 0u;
    uint32_t spr = (op == 31 && (xo == 339 || xo == 371 || xo == 467))
                         ? (((in >> 16) & 31u) | (((in >> 11) & 31u) << 5))
                         : 0u;
    uint64_t key = ((uint64_t)op << 22) | ((uint64_t)xo << 11) | ((uint64_t)spr << 1) | 1ULL;
    uint32_t h = (uint32_t)((key ^ (key >> 17)) * 0x9E3779B1u) & (X64_FPROF_SIZE - 1u);
    for (uint32_t k = 0; k < X64_FPROF_SIZE; k++) {
        uint32_t idx = (h + k) & (X64_FPROF_SIZE - 1u);
        uint64_t cur = atomic_load_explicit(&fprof_tab[idx].key, memory_order_relaxed);
        if (cur == key) {
            atomic_fetch_add_explicit(&fprof_tab[idx].count, 1, memory_order_relaxed);
            return;
        }
        if (cur == 0) {
            uint64_t exp = 0;
            if (atomic_compare_exchange_strong(&fprof_tab[idx].key, &exp, key) || exp == key) {
                atomic_fetch_add_explicit(&fprof_tab[idx].count, 1, memory_order_relaxed);
                return;
            }
        }
    }
}

/* External interpreter / CPU helpers declared in ppc.h */
extern uint32_t ppc_mask(int mb, int me);

static uint64_t host_sgl2dbl(uint32_t w) {
    if ((w >> 23 & 0xff) == 0xff)
        return (uint64_t)(w >> 31) << 63 | 0x7FF0000000000000ull | (uint64_t)(w & 0x7fffff) << 29;
    float x;
    memcpy(&x, &w, 4);
    double d = (double)x;
    uint64_t b;
    memcpy(&b, &d, 8);
    return b;
}

static uint32_t host_dbl2sgl(const CPU *c, uint64_t b) {
    int e = (int)(b >> 52 & 0x7ff);
    if (pvr_7447a(c) && e < 874 && (b << 1)) {
        if (!e)
            b |= 1ull << 52;
        return (uint32_t)(b >> 62) << 30 | (uint32_t)(b >> 29 & 0x3FFFFFFFu);
    }
    if (e > 896 || !(b << 1))
        return (uint32_t)(b >> 62) << 30 | (uint32_t)(b >> 29 & 0x3FFFFFFF);
    if (e >= 874) {
        uint64_t frac = (1ull << 52 | (b & 0xFFFFFFFFFFFFFull)) >> (897 - e);
        return (uint32_t)(b >> 63) << 31 | (uint32_t)(frac >> 29 & 0x7FFFFF);
    }
    return (uint32_t)(b >> 63) << 31;
}

/* PT_INTERP_RANGE=lo-hi (hex, whole pages): interpret user-mode pages [lo, hi) without translating them. */
static uint32_t range_lo, range_hi;
static _Atomic uint64_t range_steps;
static int range_parse(const char *s) {
    range_lo = range_hi = 0;
    if (!s || !*s || !strcmp(s, "0"))
        return 1;
    char *e1 = NULL, *e2 = NULL;
    if (*s == '-' || *s == '+')
        return 0;
    unsigned long long a = strtoull(s, &e1, 16);
    if (e1 == s || *e1 != '-' || e1[1] == '-' || e1[1] == '+')
        return 0;
    unsigned long long b = strtoull(e1 + 1, &e2, 16);
    if (e2 == e1 + 1 || *e2 || a >= b || b > 0x100000000ull || ((a | b) & 0xfffu))
        return 0;
    range_lo = (uint32_t)a;
    range_hi = (uint32_t)b;
    return 1;
}
static inline int in_range(const CPU *c) {
    return range_hi && (c->msr & MSR_PR) && c->pc >= range_lo && c->pc < range_hi;
}

static void invalidate_all_tlbs(void) {
    pthread_mutex_lock(&tlb_reg_lock);
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        if (cpu_states[i].active && cpu_states[i].tlb) {
            X64Tlb *t = cpu_states[i].tlb;
            __atomic_store_n(&t->sh.vs_ok, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&t->sh.real_cr3, 0ULL, __ATOMIC_RELEASE);
            atomic_store_explicit(&t->sh.rd_gen, 0, memory_order_release);
            atomic_store_explicit(&t->sh.wr_gen, 0, memory_order_release);
        }
    }
    pthread_mutex_unlock(&tlb_reg_lock);
}

static X64Tlb *alloc_tlb(void) {
    X64Tlb *t = mmap(NULL, sizeof(X64Tlb), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (t == MAP_FAILED) {
        perror("mmap X64Tlb");
        exit(1);
    }
    pt_x64_init_vmx_consts(&t->sh.vmx);
    t->sh.mxcsr_default = 0x1F80u;
    t->sh.mxcsr_rm[0] = 0x1F80u;
    t->sh.mxcsr_rm[1] = 0x7F80u;
    t->sh.mxcsr_rm[2] = 0x5F80u;
    t->sh.mxcsr_rm[3] = 0x3F80u;
    return t;
}

static uint64_t alloc_asid_epoch(X64CpuState *st) {
    uint32_t e = ++st->next_asid_epoch;
    if (!e) {
        memset(st->tlb->rd, 0, sizeof st->tlb->rd);
        memset(st->tlb->wr, 0, sizeof st->tlb->wr);
        st->tlb->sh.vs_ok = 0ULL;
        memset(st->asid_used, 0, sizeof st->asid_used);
        st->tlb->sh.real_cr3 = 0;
        e = st->next_asid_epoch = 1;
    }
    return (uint64_t)e << 32;
}

static void us_tlb_reset_all(X64CpuState *st) {
    st->tlb->sh.vs_ok = 0ULL;
    memset(st->asid_used, 0, sizeof st->asid_used);
    uint64_t r = alloc_asid_epoch(st);
    st->tlb->sh.real_cr3 = r;
    atomic_store_explicit(&st->tlb->sh.rd_gen, r, memory_order_release);
    atomic_store_explicit(&st->tlb->sh.wr_gen, r, memory_order_release);
}

static void us_tlb_select_asid(const CPU *c, X64CpuState *st) {
    X64SharedArea *sh = &st->tlb->sh;
    if (!sh->real_cr3)
        us_tlb_reset_all(st);
    if (!(c->msr & MSR_DR)) {
        uint64_t ep = sh->real_cr3;
        atomic_store_explicit(&sh->rd_gen, ep, memory_order_release);
        atomic_store_explicit(&sh->wr_gen, ep, memory_order_release);
        return;
    }
    uint32_t pr = !!(c->msr & MSR_PR);
    uint64_t ok = sh->vs_ok;
    int best = -1;
    uint64_t best_tick = UINT64_MAX;
    for (int i = 0; i < X64_HV_DR1_SLOTS; i++) {
        if ((ok & (1ULL << i)) && sh->vs_pr[i] == pr && memcmp(sh->vs_sr[i], c->sr, 64) == 0) {
            st->asid_used[i] = ++st->asid_tick;
            uint64_t ep = sh->vs_cr3[i];
            atomic_store_explicit(&sh->rd_gen, ep, memory_order_release);
            atomic_store_explicit(&sh->wr_gen, ep, memory_order_release);
            sh->srgen_ok = c->srgen;
            return;
        }
        uint64_t tick = (ok & (1ULL << i)) ? st->asid_used[i] : 0;
        if (best < 0 || tick < best_tick) {
            best = i;
            best_tick = tick;
        }
    }
    uint64_t ep = alloc_asid_epoch(st);
    sh->vs_pr[best] = pr;
    memcpy(sh->vs_sr[best], c->sr, 64);
    sh->vs_cr3[best] = ep;
    st->asid_used[best] = ++st->asid_tick;
    sh->vs_ok |= (1ULL << best);
    sh->srgen_ok = c->srgen;
    atomic_store_explicit(&sh->rd_gen, ep, memory_order_release);
    atomic_store_explicit(&sh->wr_gen, ep, memory_order_release);
}

static void tlb_invalidate_set(X64Tlb *t, uint32_t set) {
    uint32_t s = set & 63u;
    for (uint32_t i = s; i < X64_TLB_ENTRIES; i += 64u) {
        atomic_store_explicit(&t->rd[i].tag, 0, memory_order_relaxed);
        atomic_store_explicit(&t->wr[i].tag, 0, memory_order_relaxed);
    }
}

static void tlb_invalidate_range(X64Tlb *t, uint32_t base_page, uint32_t npages) {
    if (npages >= X64_TLB_ENTRIES) {
        memset(t->rd, 0, sizeof t->rd);
        memset(t->wr, 0, sizeof t->wr);
        return;
    }
    for (uint32_t i = 0; i < npages; i++) {
        uint32_t idx = (base_page + i) & (X64_TLB_ENTRIES - 1u);
        atomic_store_explicit(&t->rd[idx].tag, 0, memory_order_relaxed);
        atomic_store_explicit(&t->wr[idx].tag, 0, memory_order_relaxed);
    }
}

static void drain_us_pending_tlbie(X64CpuState *st) {
    int all = atomic_exchange_explicit(&st->pending_tlbie_all, 0, memory_order_seq_cst);
    uint64_t mask = atomic_exchange_explicit(&st->pending_tlbie_mask, 0, memory_order_seq_cst);
    if (all) {
        us_tlb_reset_all(st);
    } else if (mask) {
        while (mask) {
            uint32_t set = (uint32_t)__builtin_ctzll(mask);
            mask &= mask - 1ULL;
            tlb_invalidate_set(st->tlb, set);
        }
    }
}

static void queue_us_tlbie(const CPU *sender, uint32_t set, int all) {
    if (pt_smp_cpus() <= 1)
        return;
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        X64CpuState *peer = &cpu_states[i];
        if (!peer->active || peer->cpu == sender)
            continue;
        if (all)
            atomic_store_explicit(&peer->pending_tlbie_all, 1, memory_order_seq_cst);
        else
            atomic_fetch_or_explicit(&peer->pending_tlbie_mask, 1ULL << (set & 63u), memory_order_seq_cst);
    }
}

static X64CpuState *get_cpu_state(CPU *c) {
    pthread_mutex_lock(&tlb_reg_lock);
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        if (cpu_states[i].active && cpu_states[i].cpu == c) {
            pthread_mutex_unlock(&tlb_reg_lock);
            return &cpu_states[i];
        }
    }
    size_t l2_sz = (size_t)X64_L2_SETS * X64_L2_WAYS * sizeof(X64L2Entry);
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        if (!cpu_states[i].active) {
            cpu_states[i].cpu = c;
            if (!cpu_states[i].tlb)
                cpu_states[i].tlb = alloc_tlb();
            else {
                memset(cpu_states[i].tlb->sh.l1, 0, sizeof cpu_states[i].tlb->sh.l1);
                memset(cpu_states[i].tlb->rd, 0, sizeof cpu_states[i].tlb->rd);
                memset(cpu_states[i].tlb->wr, 0, sizeof cpu_states[i].tlb->wr);
            }
            cpu_states[i].tlb->sh.tlbie_sync_needed = 0;
            cpu_states[i].tlb->sh.vs_ok = 0;
            cpu_states[i].tlb->sh.real_cr3 = 0;
            cpu_states[i].tlb->sh.rd_gen = 0;
            cpu_states[i].tlb->sh.wr_gen = 0;
            cpu_states[i].last_xgen = c->xgen;
            cpu_states[i].last_bgen = c->bgen;
            cpu_states[i].last_srgen = c->srgen;
            cpu_states[i].last_cgen = c->cgen;
            cpu_states[i].last_flush_gen = atomic_load(&global_flush_gen);
            cpu_states[i].last_prot_gen = pt_hv_prot_gen();
            cpu_states[i].last_mode_mmu = ~0u;
            cpu_states[i].l1_mmu_gen = 1;
            cpu_states[i].l2_gen = 1;
            cpu_states[i].next_asid_epoch = 0;
            cpu_states[i].asid_tick = 0;
            memset(cpu_states[i].asid_used, 0, sizeof cpu_states[i].asid_used);
            atomic_store_explicit(&cpu_states[i].pending_tlbie_mask, 0, memory_order_relaxed);
            atomic_store_explicit(&cpu_states[i].pending_tlbie_all, 0, memory_order_relaxed);
            atomic_store_explicit(&cpu_states[i].in_guest, 0, memory_order_relaxed);
            cpu_states[i].l2_victim = 0;
            cpu_states[i].hv_shared = NULL;
            if (hvf_mode) {
                (void)pt_x64_hvf_shared_gva(c, &cpu_states[i].hv_shared);
                if (cpu_states[i].hv_shared) {
                    memset(((X64SharedArea *)cpu_states[i].hv_shared)->l1, 0,
                           sizeof((X64SharedArea *)cpu_states[i].hv_shared)->l1);
                    ((X64SharedArea *)cpu_states[i].hv_shared)->tlbie_sync_needed = 0;
                }
                cpu_states[i].l2_tab = (X64L2Entry *)pt_x64_hvf_l2_buf(c, &cpu_states[i].l2_gva);
                if (!cpu_states[i].l2_tab) {
                    fprintf(stderr, "jit_x86_64: missing HVF L2 buffer\n");
                    exit(1);
                }
                memset(cpu_states[i].l2_tab, 0, l2_sz);
            } else {
                if (!cpu_states[i].l2_tab) {
                    cpu_states[i].l2_tab = mmap(NULL, l2_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                    if (cpu_states[i].l2_tab == MAP_FAILED) {
                        perror("mmap x86_64 L2 jump cache");
                        exit(1);
                    }
                } else {
                    memset(cpu_states[i].l2_tab, 0, l2_sz);
                }
                cpu_states[i].l2_gva = (uint64_t)(uintptr_t)cpu_states[i].l2_tab;
                us_tlb_reset_all(&cpu_states[i]);
            }
            cpu_states[i].has_stats = 1;
            cpu_states[i].active = 1;
            pthread_mutex_unlock(&tlb_reg_lock);
            return &cpu_states[i];
        }
    }
    pthread_mutex_unlock(&tlb_reg_lock);
    fprintf(stderr, "jit_x86_64: CPU table full\n");
    exit(1);
}

static void emit_trampolines(void) {
    X64Buf *b = &code_buf;
    b->p = code_start;
    enter_fn = (int (*)(CPU *, X64Tlb *, void *, int64_t))(void *)b->p;

    /* System V ABI: RDI=c, RSI=tlb, RDX=entry, RCX=budget */
    x64_push_r64(b, X64_RBX);
    x64_push_r64(b, X64_RBP);
    x64_push_r64(b, X64_R12);
    x64_push_r64(b, X64_R13);
    x64_push_r64(b, X64_R14);
    x64_push_r64(b, X64_R15);
    x64_sub_ri64(b, X64_RSP, 8); /* 16-byte stack alignment inside JIT code */
    x64_mov_rr64(b, X64_RBP, X64_RDI);
    x64_mov_rr64(b, X64_R12, X64_RSI);
    x64_mov_rr64(b, X64_R13, X64_RCX);
    x64_jmp_r64(b, X64_RDX);

    exit_common_fn = b->p;
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(jit_exit));
    x64_add_ri64(b, X64_RSP, 8);
    x64_pop_r64(b, X64_R15);
    x64_pop_r64(b, X64_R14);
    x64_pop_r64(b, X64_R13);
    x64_pop_r64(b, X64_R12);
    x64_pop_r64(b, X64_RBP);
    x64_pop_r64(b, X64_RBX);
    x64_ret(b);
}

static void emit_exit_l1_rax(X64Buf *b);

static inline uint32_t l2_hash(uint32_t pc, uint32_t key_hi) {
    return ((pc >> 2) ^ (pc >> 17) ^ key_hi ^ (key_hi >> 15)) & (X64_L2_SETS - 1u);
}

static void emit_runtime_helpers(X64Buf *b) {
    /* 1a. ras_return_fn: EAX = aligned LR target PC. Pops RAS on match, else falls through to l1_lookup_fn. */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    ras_return_fn = b->p;
    x64_mov_rr32(b, X64_RDX, X64_RAX);
    x64_mov_rm32(b, X64_RAX, X64_R12, SHARED_OFF(ras_idx));
    x64_add_ri32(b, X64_RAX, -1);
    x64_and_ri32(b, X64_RAX, 15);
    x64_rex(b, 0, X64_RDX, X64_RAX, X64_R12);
    x64_emit8(b, 0x39);
    x64_modrm_sib(b, X64_RDX, X64_R12, X64_RAX, 2, SHARED_OFF(ras_pc));
    size_t j_ras_pc_miss = x64_jcc_rel32(b, X64_CC_NE);
    x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RAX, 3, SHARED_OFF(ras_host));
    x64_test_rr64(b, X64_R11, X64_R11);
    size_t j_ras_host_miss = x64_jcc_rel32(b, X64_CC_Z);
    x64_mov_mr32(b, X64_R12, SHARED_OFF(ras_idx), X64_RAX);
    x64_jmp_r64(b, X64_R11);
    x64_patch_rel32(b, j_ras_pc_miss, b->p);
    x64_patch_rel32(b, j_ras_host_miss, b->p);
    x64_mov_rr32(b, X64_RAX, X64_RDX);

    /* 1b. l1_lookup_fn: RAX = aligned 32-bit pc. Probes 8192-entry L1 table, falls through to l2_lookup_fn on miss. */
    l1_lookup_fn = b->p;
    x64_mov_rr32(b, X64_RDX, X64_RAX);
    x64_shr_ri32(b, X64_RDX, 2);
    x64_mov_rr32(b, X64_RSI, X64_RAX);
    x64_shr_ri32(b, X64_RSI, 15);
    x64_xor_rr32(b, X64_RDX, X64_RSI);
    x64_and_ri32(b, X64_RDX, X64_L1_ENTRIES - 1);
    x64_shl_ri32(b, X64_RDX, 4);
    x64_mov_rr64(b, X64_RSI, X64_RAX);
    x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(l1_epoch));
    /* cmp qword [r12 + rdx + SHARED_OFF(l1)], rsi */
    x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
    x64_emit8(b, 0x39);
    x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, SHARED_OFF(l1));
    size_t j_l1_miss = x64_jcc_rel32(b, X64_CC_NE);
    x64_jmp_sib64(b, X64_R12, X64_RDX, 0, SHARED_OFF(l1) + 8);
    x64_patch_rel32(b, j_l1_miss, b->p);

    /* 1c. l2_lookup_fn: RAX=aligned 32-bit pc, RSI=(pc | l1_epoch), RDX=(l1_idx << 4). Probes 4-way 32768-set L2. */
    l2_lookup_fn = b->p;
    x64_push_r64(b, X64_RDX);
    x64_push_r64(b, X64_RSI);
    x64_mov_rr64(b, X64_RSI, X64_RAX);
    x64_mov_rm64(b, X64_R11, X64_R12, SHARED_OFF(l2_epoch));
    x64_or_rr64(b, X64_RSI, X64_R11); /* key_lo = pc | l2_epoch */
    x64_xor_rr32(b, X64_RDI, X64_RDI);
    x64_mov_rr64(b, X64_RDX, X64_R11);
    x64_shr_ri64(b, X64_RDX, 32); /* bit 32 == MSR_IR */
    x64_test_ri32(b, X64_RDX, 1);
    size_t j_l2_nodr = x64_jcc_rel32(b, X64_CC_Z);
    x64_mov_rr32(b, X64_RDX, X64_RAX);
    x64_shr_ri32(b, X64_RDX, 28);
    x64_shl_ri32(b, X64_RDX, 2);
    x64_mov_sib_rm32(b, X64_RDI, X64_RBP, X64_RDX, 0, CPU_OFF(sr));
    x64_patch_rel32(b, j_l2_nodr, b->p);

    x64_mov_rr32(b, X64_RCX, X64_RAX);
    x64_shr_ri32(b, X64_RCX, 2);
    x64_mov_rr32(b, X64_RDX, X64_RAX);
    x64_shr_ri32(b, X64_RDX, 17);
    x64_xor_rr32(b, X64_RCX, X64_RDX);
    x64_xor_rr32(b, X64_RCX, X64_RDI);
    x64_mov_rr32(b, X64_RDX, X64_RDI);
    x64_shr_ri32(b, X64_RDX, 15);
    x64_xor_rr32(b, X64_RCX, X64_RDX);
    x64_and_ri32(b, X64_RCX, X64_L2_SETS - 1);
    x64_shl_ri32(b, X64_RCX, 7); /* 4 ways * 32 bytes = 128 bytes/set */
    x64_add_rm64(b, X64_RCX, X64_R12, SHARED_OFF(l2_base));

    size_t j_l2_hit[X64_L2_WAYS];
    int n_l2_hit = 0;
    size_t j_prev_miss[3] = {0, 0, 0};
    for (int w = 0; w < X64_L2_WAYS; w++) {
        if (w > 0) {
            x64_patch_rel32(b, j_prev_miss[0], b->p);
            x64_patch_rel32(b, j_prev_miss[1], b->p);
            x64_patch_rel32(b, j_prev_miss[2], b->p);
        }
        int32_t off = w * 32;
        x64_cmp_mr64(b, X64_RCX, off, X64_RSI);
        j_prev_miss[0] = x64_jcc_rel32(b, X64_CC_NE);
        x64_cmp_mr32(b, X64_RCX, off + 8, X64_RDI);
        j_prev_miss[1] = x64_jcc_rel32(b, X64_CC_NE);
        x64_mov_rm64(b, X64_R11, X64_RCX, off + 16);
        x64_test_rr64(b, X64_R11, X64_R11);
        j_prev_miss[2] = x64_jcc_rel32(b, X64_CC_Z);
        if (w + 1 < X64_L2_WAYS)
            j_l2_hit[n_l2_hit++] = x64_jmp_rel32(b);
    }

    for (int k = 0; k < n_l2_hit; k++)
        x64_patch_rel32(b, j_l2_hit[k], b->p);
    x64_pop_r64(b, X64_RSI);
    x64_pop_r64(b, X64_RDX);
    x64_mov_sib_mr64(b, X64_R12, X64_RDX, 0, SHARED_OFF(l1) + 8, X64_R11);
    x64_mov_sib_mr64(b, X64_R12, X64_RDX, 0, SHARED_OFF(l1), X64_RSI);
    x64_jmp_r64(b, X64_R11);

    x64_patch_rel32(b, j_prev_miss[0], b->p);
    x64_patch_rel32(b, j_prev_miss[1], b->p);
    x64_patch_rel32(b, j_prev_miss[2], b->p);
    x64_pop_r64(b, X64_RSI);
    x64_pop_r64(b, X64_RDX);
    x64_mov_mr32(b, X64_RBP, CPU_OFF(pc), X64_RAX);
    x64_xor_rr32(b, X64_RDX, X64_RDX);
    x64_mov_mr64(b, X64_RBP, CPU_OFF(jit_link), X64_RDX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_IND);
    x64_jmp_to(b, exit_common_fn);

    /* 1d. ras_clear_fn: clears all 16 RAS slots + ras_idx; preserves RAX, RSI, RDI, R11, cached GPRs, XMMs. */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    ras_clear_fn = b->p;
    x64_xor_rr32(b, X64_RCX, X64_RCX);
    x64_xor_rr32(b, X64_RDX, X64_RDX);
    uint8_t *ras_clr_loop = b->p;
    x64_mov_sib_mr32(b, X64_R12, X64_RCX, 2, SHARED_OFF(ras_pc), X64_RDX);
    x64_mov_sib_mr64(b, X64_R12, X64_RCX, 3, SHARED_OFF(ras_host), X64_RDX);
    x64_add_ri32(b, X64_RCX, 1);
    x64_cmp_ri32(b, X64_RCX, 16);
    size_t j_ras_clr = x64_jcc_rel32(b, X64_CC_B);
    x64_patch_rel32(b, j_ras_clr, ras_clr_loop);
    x64_mov_mr32(b, X64_R12, SHARED_OFF(ras_idx), X64_RDX);
    x64_ret(b);

    /* 1e. Compact shared exit helpers (shrinks per-block cold stubs & dead_exit). */
    exit_fault_fn = b->p;
    x64_add_mr64(b, X64_RBP, CPU_OFF(icount), X64_RAX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_FAULT);
    x64_jmp_to(b, exit_common_fn);

    exit_interp_fn = b->p;
    x64_mov_mr32(b, X64_RBP, CPU_OFF(pc), X64_RAX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_INTERP);
    x64_jmp_to(b, exit_common_fn);

    exit_budget_fn = b->p;
    x64_mov_mr32(b, X64_RBP, CPU_OFF(pc), X64_RAX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_BUDGET);
    x64_jmp_to(b, exit_common_fn);

    /* 2. srsw_fn: ESI = target PR (0/1). Preserves cached GPRs and XMM6..XMM15.
     * Returns CR3 in RAX and slot index in RCX on hit, RAX = 0 on miss. */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    srsw_fn = b->p;
    x64_mov_rm64(b, X64_RDI, X64_R12, SHARED_OFF(vs_ok));
    x64_test_rr64(b, X64_RDI, X64_RDI);
    size_t j_srsw_empty = x64_jcc_rel32(b, X64_CC_Z);
    x64_movdqu_xm(b, X64_XMM0, X64_RBP, CPU_OFF(sr));
    x64_movdqu_xm(b, X64_XMM1, X64_RBP, CPU_OFF(sr) + 16);
    x64_movdqu_xm(b, X64_XMM2, X64_RBP, CPU_OFF(sr) + 32);
    x64_movdqu_xm(b, X64_XMM3, X64_RBP, CPU_OFF(sr) + 48);
    uint8_t *srsw_loop = b->p;
    x64_bsf_rr64(b, X64_RCX, X64_RDI);
    x64_mov_sib_rm32(b, X64_RDX, X64_R12, X64_RCX, 2, SHARED_OFF(vs_pr));
    x64_cmp_rr32(b, X64_RDX, X64_RSI);
    size_t j_srsw_next = x64_jcc_rel32(b, X64_CC_NE);
    x64_mov_rr32(b, X64_RDX, X64_RCX);
    x64_shl_ri32(b, X64_RDX, 6);
    x64_add_rr64(b, X64_RDX, X64_R12);
    x64_movdqa_xx(b, X64_XMM4, X64_XMM0);
    x64_pcmpeqd_xm(b, X64_XMM4, X64_RDX, SHARED_OFF(vs_sr));
    x64_movdqa_xx(b, X64_XMM5, X64_XMM1);
    x64_pcmpeqd_xm(b, X64_XMM5, X64_RDX, SHARED_OFF(vs_sr) + 16);
    x64_pand_xx(b, X64_XMM4, X64_XMM5);
    x64_movdqa_xx(b, X64_XMM5, X64_XMM2);
    x64_pcmpeqd_xm(b, X64_XMM5, X64_RDX, SHARED_OFF(vs_sr) + 32);
    x64_pand_xx(b, X64_XMM4, X64_XMM5);
    x64_movdqa_xx(b, X64_XMM5, X64_XMM3);
    x64_pcmpeqd_xm(b, X64_XMM5, X64_RDX, SHARED_OFF(vs_sr) + 48);
    x64_pand_xx(b, X64_XMM4, X64_XMM5);
    x64_pmovmskb_rx(b, X64_RAX, X64_XMM4);
    x64_cmp_ri32(b, X64_RAX, 0xFFFF);
    size_t j_srsw_hit = x64_jcc_rel32(b, X64_CC_E);
    x64_patch_rel32(b, j_srsw_next, b->p);
    x64_mov_rr64(b, X64_RDX, X64_RDI);
    x64_sub_ri64(b, X64_RDX, 1);
    x64_and_rr64(b, X64_RDI, X64_RDX);
    size_t j_srsw_loop = x64_jcc_rel32(b, X64_CC_NZ);
    x64_patch_rel32(b, j_srsw_loop, srsw_loop);
    x64_patch_rel32(b, j_srsw_empty, b->p);
    x64_xor_rr32(b, X64_RAX, X64_RAX);
    x64_ret(b);
    x64_patch_rel32(b, j_srsw_hit, b->p);
    x64_mov_sib_rm64(b, X64_RAX, X64_R12, X64_RCX, 3, SHARED_OFF(vs_cr3));
    x64_ret(b);

    /* 3. jump_dyn_fn: EAX = aligned target PC, ECX = new MSR. Updates tag8 in l1/l2 epochs and jumps via L1->L2. */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    jump_dyn_fn = b->p;
    x64_mov_rm32(b, X64_RDI, X64_R12, SHARED_OFF(const_tag_bits));
    x64_mov_rr32(b, X64_RDX, X64_RCX);
    x64_shr_ri32(b, X64_RDX, 5);
    x64_and_ri32(b, X64_RDX, 1); /* IR */
    x64_or_rr32(b, X64_RDI, X64_RDX);
    x64_mov_rr32(b, X64_RDX, X64_RCX);
    x64_shr_ri32(b, X64_RDX, 3);
    x64_and_ri32(b, X64_RDX, 2); /* DR */
    x64_or_rr32(b, X64_RDI, X64_RDX);
    x64_mov_rr32(b, X64_RDX, X64_RCX);
    x64_shr_ri32(b, X64_RDX, 12);
    x64_and_ri32(b, X64_RDX, 4); /* PR */
    x64_or_rr32(b, X64_RDI, X64_RDX);
    x64_shl_ri64(b, X64_RDI, 32);
    x64_mov_ri64(b, X64_RCX, UINT64_C(0xFFFFFF0000000000));
    x64_mov_rm64(b, X64_RSI, X64_R12, SHARED_OFF(l1_epoch));
    x64_and_rr64(b, X64_RSI, X64_RCX);
    x64_or_rr64(b, X64_RSI, X64_RDI);
    x64_mov_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RSI);
    x64_mov_rm64(b, X64_RDX, X64_R12, SHARED_OFF(l2_epoch));
    x64_and_rr64(b, X64_RDX, X64_RCX);
    x64_or_rr64(b, X64_RDX, X64_RDI);
    x64_mov_mr64(b, X64_R12, SHARED_OFF(l2_epoch), X64_RDX);
    emit_exit_l1_rax(b);

    /* 4. fp_eval_fn: EDI = fs_kind & 0x3F. Evaluates XMM0 from fs_x[0..2]; preserves RCX, RSI, RDI, R11, cached GPRs, XMM6..15. */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    uint8_t *fp_eval_fn = b->p;
    x64_movsd_xm(b, X64_XMM3, X64_RBP, CPU_OFF(fs_x) + 0);
    x64_movsd_xm(b, X64_XMM4, X64_RBP, CPU_OFF(fs_x) + 8);
    x64_movsd_xm(b, X64_XMM5, X64_RBP, CPU_OFF(fs_x) + 16);
    x64_mov_rr32(b, X64_RAX, X64_RDI);
    x64_and_ri32(b, X64_RAX, 31);
    x64_test_ri32(b, X64_RDI, 0x20);
    size_t j_ev_dbl = x64_jcc_rel32(b, X64_CC_Z);
    {
        size_t je[8], nje = 0;
        x64_cmp_ri32(b, X64_RAX, 21);
        size_t j_add = x64_jcc_rel32(b, X64_CC_NE);
        x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM3);
        x64_cvtsd2ss_xx(b, X64_XMM1, X64_XMM4);
        x64_addss_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_add, b->p);
        x64_cmp_ri32(b, X64_RAX, 20);
        size_t j_sub = x64_jcc_rel32(b, X64_CC_NE);
        x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM3);
        x64_cvtsd2ss_xx(b, X64_XMM1, X64_XMM4);
        x64_subss_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_sub, b->p);
        x64_cmp_ri32(b, X64_RAX, 25);
        size_t j_mul = x64_jcc_rel32(b, X64_CC_NE);
        x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM3);
        x64_cvtsd2ss_xx(b, X64_XMM2, X64_XMM5);
        x64_mulss_xx(b, X64_XMM0, X64_XMM2);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_mul, b->p);
        x64_cmp_ri32(b, X64_RAX, 18);
        size_t j_div = x64_jcc_rel32(b, X64_CC_NE);
        x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM3);
        x64_cvtsd2ss_xx(b, X64_XMM1, X64_XMM4);
        x64_divss_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_div, b->p);
        x64_cmp_ri32(b, X64_RAX, 24);
        size_t j_fres = x64_jcc_rel32(b, X64_CC_NE);
        x64_cvtsd2ss_xx(b, X64_XMM1, X64_XMM4);
        x64_mov_ri32(b, X64_RAX, 0x3F800000u);
        x64_movd_xr(b, X64_XMM0, X64_RAX);
        x64_divss_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_fres, b->p);
        if (b->has_fma3) {
            x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM3);
            x64_cvtsd2ss_xx(b, X64_XMM1, X64_XMM4);
            x64_cvtsd2ss_xx(b, X64_XMM2, X64_XMM5);
            x64_cmp_ri32(b, X64_RAX, 29);
            size_t j1 = x64_jcc_rel32(b, X64_CC_E);
            x64_cmp_ri32(b, X64_RAX, 31);
            size_t j2 = x64_jcc_rel32(b, X64_CC_NE);
            x64_patch_rel32(b, j1, b->p);
            x64_vfmadd213ss_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
            je[nje++] = x64_jmp_rel32(b);
            x64_patch_rel32(b, j2, b->p);
            x64_vfmsub213ss_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
        }
        for (size_t k = 0; k < nje; k++)
            x64_patch_rel32(b, je[k], b->p);
        x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
        x64_ret(b);
    }
    x64_patch_rel32(b, j_ev_dbl, b->p);
    {
        x64_movsd_xx(b, X64_XMM0, X64_XMM3);
        x64_movsd_xx(b, X64_XMM1, X64_XMM4);
        x64_movsd_xx(b, X64_XMM2, X64_XMM5);
        size_t je[8], nje = 0;
        x64_cmp_ri32(b, X64_RAX, 21);
        size_t j_add = x64_jcc_rel32(b, X64_CC_NE);
        x64_addsd_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_add, b->p);
        x64_cmp_ri32(b, X64_RAX, 20);
        size_t j_sub = x64_jcc_rel32(b, X64_CC_NE);
        x64_subsd_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_sub, b->p);
        x64_cmp_ri32(b, X64_RAX, 25);
        size_t j_mul = x64_jcc_rel32(b, X64_CC_NE);
        x64_mulsd_xx(b, X64_XMM0, X64_XMM2);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_mul, b->p);
        x64_cmp_ri32(b, X64_RAX, 18);
        size_t j_div = x64_jcc_rel32(b, X64_CC_NE);
        x64_divsd_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_div, b->p);
        x64_cmp_ri32(b, X64_RAX, 26);
        size_t j_rsq = x64_jcc_rel32(b, X64_CC_NE);
        x64_sqrtsd_xx(b, X64_XMM1, X64_XMM1);
        x64_mov_ri64(b, X64_RAX, UINT64_C(0x3FF0000000000000));
        x64_movq_xr(b, X64_XMM0, X64_RAX);
        x64_divsd_xx(b, X64_XMM0, X64_XMM1);
        je[nje++] = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_rsq, b->p);
        if (b->has_fma3) {
            x64_cmp_ri32(b, X64_RAX, 29);
            size_t j1 = x64_jcc_rel32(b, X64_CC_E);
            x64_cmp_ri32(b, X64_RAX, 31);
            size_t j2 = x64_jcc_rel32(b, X64_CC_NE);
            x64_patch_rel32(b, j1, b->p);
            x64_vfmadd213sd_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
            je[nje++] = x64_jmp_rel32(b);
            x64_patch_rel32(b, j2, b->p);
            x64_vfmsub213sd_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
        }
        for (size_t k = 0; k < nje; k++)
            x64_patch_rel32(b, je[k], b->p);
        x64_ret(b);
    }

    /* 5. fp_settle_fn: settles owed c->fs_kind (FR, FI, FPRF) inline with zero VMCALLs.
     * Preserves cached GPRs, RBP, R12, R13, and XMM6..XMM15. */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    fp_settle_fn = b->p;
    x64_movzx_r32_m16(b, X64_RSI, X64_RBP, CPU_OFF(fs_kind));
    x64_test_rr32(b, X64_RSI, X64_RSI);
    size_t j_fs_empty = x64_jcc_rel32(b, X64_CC_NZ);
    x64_ret(b);
    x64_patch_rel32(b, j_fs_empty, b->p);
    x64_mov_rr32(b, X64_RDI, X64_RSI);
    x64_and_ri32(b, X64_RDI, 0x3F);
    x64_shr_ri32(b, X64_RSI, 8);
    x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
    x64_call_to(b, fp_eval_fn);
    x64_stmxcsr_m(b, X64_RBP, CPU_OFF(jit_tmp));
    x64_mov_rr32(b, X64_RAX, X64_RDI);
    x64_and_ri32(b, X64_RAX, 31);
    x64_cmp_ri32(b, X64_RAX, 26);
    size_t j_no_rsq_narrow = x64_jcc_rel32(b, X64_CC_NE);
    x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM0);
    x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
    x64_patch_rel32(b, j_no_rsq_narrow, b->p);
    x64_movq_rx(b, X64_RCX, X64_XMM0);
    x64_xor_rr32(b, X64_R11, X64_R11);
    x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x20);
    size_t j_settle_exact = x64_jcc_rel32(b, X64_CC_Z);
    x64_or_ri32(b, X64_R11, 0x00020000); /* FI */
    x64_mov_rr32(b, X64_RAX, X64_RDI);
    x64_and_ri32(b, X64_RAX, 31);
    x64_cmp_ri32(b, X64_RAX, 24);
    size_t j_est1 = x64_jcc_rel32(b, X64_CC_E);
    x64_cmp_ri32(b, X64_RAX, 26);
    size_t j_est2 = x64_jcc_rel32(b, X64_CC_E);
    x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm) + 4);
    x64_call_to(b, fp_eval_fn);
    x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
    x64_movq_rx(b, X64_RAX, X64_XMM0);
    x64_shl_ri64(b, X64_RAX, 1);
    x64_mov_rr64(b, X64_RDX, X64_RCX);
    x64_shl_ri64(b, X64_RDX, 1);
    x64_cmp_rr64(b, X64_RDX, X64_RAX);
    size_t j_no_fr_s = x64_jcc_rel32(b, X64_CC_BE);
    x64_or_ri32(b, X64_R11, 0x00040000); /* FR */
    x64_patch_rel32(b, j_no_fr_s, b->p);
    x64_patch_rel32(b, j_est1, b->p);
    x64_patch_rel32(b, j_est2, b->p);
    x64_patch_rel32(b, j_settle_exact, b->p);

    x64_mov_rr32(b, X64_RAX, X64_RDI);
    x64_and_ri32(b, X64_RAX, 31);
    x64_cmp_ri32(b, X64_RAX, 30);
    size_t j_no_neg_s = x64_jcc_rel32(b, X64_CC_B);
    x64_mov_ri64(b, X64_RDX, UINT64_C(0x8000000000000000));
    x64_xor_rr64(b, X64_RCX, X64_RDX);
    x64_patch_rel32(b, j_no_neg_s, b->p);

    x64_mov_rr64(b, X64_RDX, X64_RCX);
    x64_shl_ri64(b, X64_RDX, 1);
    size_t j_fprf_z = x64_jcc_rel32(b, X64_CC_Z);
    x64_mov_ri32(b, X64_RAX, 0x04000);
    x64_mov_ri32(b, X64_RDX, 0x08000);
    x64_test_rr64(b, X64_RCX, X64_RCX);
    x64_cmovcc_rr32(b, X64_CC_S, X64_RAX, X64_RDX);
    size_t j_fprf_done = x64_jmp_rel32(b);
    x64_patch_rel32(b, j_fprf_z, b->p);
    x64_mov_ri32(b, X64_RAX, 0x02000);
    x64_mov_ri32(b, X64_RDX, 0x12000);
    x64_test_rr64(b, X64_RCX, X64_RCX);
    x64_cmovcc_rr32(b, X64_CC_S, X64_RAX, X64_RDX);
    x64_patch_rel32(b, j_fprf_done, b->p);
    x64_or_rr32(b, X64_R11, X64_RAX);

    x64_mov_ri32(b, X64_RDX, 0x0007F000);
    x64_mov_ri32(b, X64_RAX, 0x00070000);
    x64_test_rr32(b, X64_RSI, X64_RSI);
    x64_cmovcc_rr32(b, X64_CC_NZ, X64_RDX, X64_RAX);
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_and_rr32(b, X64_R11, X64_RDX);
    x64_not_r32(b, X64_RDX);
    x64_and_rr32(b, X64_RAX, X64_RDX);
    x64_or_rr32(b, X64_RAX, X64_R11);
    x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
    x64_ret(b);

    /* 6. fp_settle_fprf_fn: settles ONLY FPRF (or bit 16 C if fcmp ran) for fctiw/fctiwz.
     * Host MXCSR is already RN=0 whenever fs_kind != 0, so ZERO ldmxcsr/stmxcsr needed! */
    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    fp_settle_fprf_fn = b->p;
    x64_movzx_r32_m16(b, X64_RSI, X64_RBP, CPU_OFF(fs_kind));
    x64_test_rr32(b, X64_RSI, X64_RSI);
    size_t j_fprf_empty = x64_jcc_rel32(b, X64_CC_NZ);
    x64_ret(b);
    x64_patch_rel32(b, j_fprf_empty, b->p);
    x64_mov_rr32(b, X64_RDI, X64_RSI);
    x64_and_ri32(b, X64_RDI, 0x3F);
    x64_shr_ri32(b, X64_RSI, 8);
    x64_call_to(b, fp_eval_fn);
    x64_movq_rx(b, X64_RCX, X64_XMM0);
    x64_mov_rr32(b, X64_RAX, X64_RDI);
    x64_and_ri32(b, X64_RAX, 31);
    x64_cmp_ri32(b, X64_RAX, 30);
    size_t j_fprf_noneg = x64_jcc_rel32(b, X64_CC_B);
    x64_mov_ri64(b, X64_RDX, UINT64_C(0x8000000000000000));
    x64_xor_rr64(b, X64_RCX, X64_RDX);
    x64_patch_rel32(b, j_fprf_noneg, b->p);
    x64_mov_rr64(b, X64_RDX, X64_RCX);
    x64_shl_ri64(b, X64_RDX, 1);
    size_t j_fprf2_z = x64_jcc_rel32(b, X64_CC_Z);
    x64_mov_ri32(b, X64_R11, 0x04000);
    x64_mov_ri32(b, X64_RDX, 0x08000);
    x64_test_rr64(b, X64_RCX, X64_RCX);
    x64_cmovcc_rr32(b, X64_CC_S, X64_R11, X64_RDX);
    size_t j_fprf2_done = x64_jmp_rel32(b);
    x64_patch_rel32(b, j_fprf2_z, b->p);
    x64_mov_ri32(b, X64_R11, 0x02000);
    x64_mov_ri32(b, X64_RDX, 0x12000);
    x64_test_rr64(b, X64_RCX, X64_RCX);
    x64_cmovcc_rr32(b, X64_CC_S, X64_R11, X64_RDX);
    x64_patch_rel32(b, j_fprf2_done, b->p);
    x64_mov_ri32(b, X64_RDX, 0x0001F000);
    x64_mov_ri32(b, X64_RAX, 0x00010000);
    x64_test_rr32(b, X64_RSI, X64_RSI);
    x64_cmovcc_rr32(b, X64_CC_NZ, X64_RDX, X64_RAX);
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_and_rr32(b, X64_R11, X64_RDX);
    x64_not_r32(b, X64_RDX);
    x64_and_rr32(b, X64_RAX, X64_RDX);
    x64_or_rr32(b, X64_RAX, X64_R11);
    x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
    x64_ret(b);

    while (((uintptr_t)b->p & 15u) != 0)
        x64_nop(b);
    code_reset_ptr = b->p;
}

static void init_jit(void) {
    if (jit_inited)
        return;
    jit_inited = 1;
    hvf_mode = pt_x64_hvf_active();
    jit_stats_on = env_on("PT_STATS");
    pt_profile_on = env_on("PT_PROFILE");
    if (pt_profile_on && !jit_tb_info.denom)
        mach_timebase_info(&jit_tb_info);
    fallback_prof_on = env_on("PT_X64_FALLBACK_PROF") || pt_profile_on;
    nolink = env_on("PT_NOLINK");
    const char *lp = getenv("PT_X64_LOOP");
    loop_on = !nolink && !(lp && *lp == '0');
    const char *mb = getenv("PT_MAXBLK");
    if (mb && *mb) {
        int v = atoi(mb);
        maxblk = v < 1 ? 1 : (v > 256 ? 256 : v);
    }
    const char *hb = getenv("PT_X64_HVF_BUDGET");
    if (hb && *hb) {
        int64_t v = atoll(hb);
        if (v >= 1)
            hvf_budget = v;
    }
    if (!range_parse(getenv("PT_INTERP_RANGE")) || (range_hi && env_on("PT_CHECK"))) {
        fprintf(stderr, "PT_INTERP_RANGE: expected lo-hi, hex, whole pages, without PT_CHECK\n");
        exit(1);
    }
    if (range_hi)
        fprintf(stderr, "ptolemy: interpreter pages %08x-%08x user only\n", range_lo, range_hi);
    if (hvf_mode) {
        size_t sz = 0;
        void *mem = pt_x64_hvf_code_buf(&sz, &jit_hv_delta);
        if (!mem) {
            fprintf(stderr, "jit_x86_64: missing HVF code buffer\n");
            exit(1);
        }
        code_start = (uint8_t *)mem;
        x64_buf_init(&code_buf, mem, sz);
        code_buf.has_fma3 = pt_x64_hvf_has_fma3();
        hvf_invpcid = pt_x64_hvf_has_invpcid();
        exit_common_fn = code_buf.p;
        x64_xor_rr32(&code_buf, X64_R11, X64_R11); /* X64_VMCALL_EXIT = 0 */
        x64_vmcall(&code_buf);
        if (hvf_invpcid) {
            /* arm_guest_flush can restart this at any instruction boundary. Save R11
             * first and touch no other GPR, flags or stack. */
            uint8_t *tp = code_buf.p;
            x64_mov_mr64(&code_buf, X64_R12, SHARED_OFF(tramp_r11), X64_R11);
            x64_mov_rm64(&code_buf, X64_R11, X64_R12, SHARED_OFF(tramp_type));
            x64_invpcid(&code_buf, X64_R11, X64_R12, SHARED_OFF(tramp_desc));
            x64_mov_mi32(&code_buf, X64_R12, SHARED_OFF(tramp_pending), 0);
            x64_mov_rm64(&code_buf, X64_R11, X64_R12, SHARED_OFF(tramp_r11));
            x64_jmp_m64(&code_buf, X64_R12, SHARED_OFF(tramp_rip));
            pt_x64_hvf_set_flush_tramp((uint64_t)((int64_t)(uintptr_t)tp + jit_hv_delta),
                                       (uint32_t)(code_buf.p - tp));
        }
        emit_runtime_helpers(&code_buf);
    } else {
        jit_hv_delta = 0;
        void *mem = mmap(NULL, X64_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (mem == MAP_FAILED)
            mem = mmap(NULL, X64_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mem == MAP_FAILED) {
            perror("mmap x86_64 JIT code cache");
            exit(1);
        }
        code_start = (uint8_t *)mem;
        x64_buf_init(&code_buf, mem, X64_CODE_BYTES);
        if (env_on("PT_NO_FMA3"))
            code_buf.has_fma3 = 0;
        emit_trampolines();
        emit_runtime_helpers(&code_buf);
        pt_hv_set_protect_cb(invalidate_all_tlbs);
    }
    size_t code_bytes = (size_t)(code_buf.end - code_start);
    g_max_mem_sites = code_bytes / X64_CODE_BYTES_PER_SITE;
    if (g_max_mem_sites < X64_MIN_MEM_SITES)
        g_max_mem_sites = X64_MIN_MEM_SITES;
    const char *ms_env = getenv("PT_X64_MAX_MEM_SITES");
    if (ms_env && *ms_env) {
        long long v = atoll(ms_env);
        if (v >= 4096)
            g_max_mem_sites = (size_t)v;
    }
    void *sites = mmap(NULL, g_max_mem_sites * sizeof(X64MemSite), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                       -1, 0);
    if (sites == MAP_FAILED) {
        perror("mmap x86_64 JIT mem-site table");
        exit(1);
    }
    g_mem_sites = (X64MemSite *)sites;
}

static void bump_l2_gen_locked(void) {
    uint32_t ng = atomic_load_explicit(&l2_gen, memory_order_relaxed) + 1u;
    if (ng >= (1u << 24)) {
        ng = 1;
        for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
            if (cpu_states[i].l2_tab)
                memset(cpu_states[i].l2_tab, 0, (size_t)X64_L2_SETS * X64_L2_WAYS * sizeof(X64L2Entry));
        }
    }
    atomic_store_explicit(&l2_gen, ng, memory_order_release);
}

static inline uint64_t x64_code_sum(const uint8_t *p, uint32_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

static void kill_phys_locked(CPU *c, uint32_t q, uint32_t *killed_out) {
    uint32_t killed_before = *killed_out;
    codemap[q] = 0;
    if (pp_gen[q] != code_gen)
        return;
    const uint8_t *m = pmem(c, q << 12, 0x1000u);
    int32_t keep = -1;
    for (int32_t bi = pp_head[q], next; bi >= 0; bi = next) {
        next = blk_meta[bi].ppnext;
        if (blk_meta[bi].isdead)
            continue;
        if (m && x64_code_sum(m + (blk_meta[bi].pc & 0xFFFu), blk_meta[bi].ppc_bytes) == blk_meta[bi].code_sum) {
            blk_meta[bi].ppnext = keep;
            keep = bi;
            atomic_fetch_add(&st_icbi_kept, 1);
            continue;
        }
        blk_meta[bi].isdead = 1;
        uint8_t *jp = blk_meta[bi].code;
        int32_t rel = (int32_t)(blk_meta[bi].dead_exit - (jp + 5));
        jp[0] = 0xE9;
        memcpy(jp + 1, &rel, 4);
        uint32_t hidx = blk_meta[bi].ht_idx;
        if (ht[hidx].gen == code_gen && ht[hidx].code == jp)
            ht[hidx].gen = 0;
        atomic_fetch_add(&st_icbi_killed, 1);
        (*killed_out)++;
    }
    pp_head[q] = keep;
    if (keep >= 0)
        codemap[q] = 1;
    if (*killed_out != killed_before)
        ras_clear_all();
}

static void flush_all_if_gen(uint32_t expected_gen) {
    init_jit();
    pt_smp_stop_world();
    pthread_mutex_lock(&jit_compile_lock);
    if (!expected_gen || code_gen == expected_gen) {
        if (!++code_gen) {
            memset(ht, 0, sizeof ht);
            memset(pp_gen, 0, sizeof pp_gen);
            code_gen = 1;
        }
        nblk = 0;
        memset(codemap, 0, sizeof codemap);
        memset(code_xl_n, 0, sizeof code_xl_n);
        atomic_store_explicit(&g_n_mem_sites, 0, memory_order_release);
        code_buf.p = code_reset_ptr;
        code_buf.overflow = 0;
        bump_l2_gen_locked();
        atomic_fetch_add(&global_flush_gen, 1);
        invalidate_all_tlbs();
        ras_clear_all();
        st_flushes++;
    }
    pthread_mutex_unlock(&jit_compile_lock);
    pt_smp_start_world();
}

static void flush_all(void) {
    flush_all_if_gen(0);
}

void pt_x64_jit_flush(void) {
    atomic_fetch_add(&st_flush_explicit, 1);
    if (hvf_mode)
        pt_x64_hvf_notify_mmu(NULL, 1, 0);
    flush_all();
    pthread_mutex_lock(&tlb_reg_lock);
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        if (cpu_states[i].tlb)
            memset(cpu_states[i].tlb->sh.l1, 0, sizeof cpu_states[i].tlb->sh.l1);
        if (cpu_states[i].hv_shared)
            memset(((X64SharedArea *)cpu_states[i].hv_shared)->l1, 0,
                   sizeof((X64SharedArea *)cpu_states[i].hv_shared)->l1);
        cpu_states[i].last_mode_mmu = ~0u;
        cpu_states[i].l2_gen = 0;
        cpu_states[i].hv_shared = NULL;
        cpu_states[i].active = 0;
    }
    pthread_mutex_unlock(&tlb_reg_lock);
}

void pt_x64_jit_get_icbi_stats(uint64_t *flushes, uint64_t *kept, uint64_t *killed) {
    if (flushes)
        *flushes = atomic_load(&st_flushes);
    if (kept)
        *kept = atomic_load(&st_icbi_kept);
    if (killed)
        *killed = atomic_load(&st_icbi_killed);
}

void pt_x64_jit_stats(void) {
    uint64_t tot_blocks = 0, tot_ind = 0, tot_fallbacks = 0, tot_misses = 0;
    uint64_t tot_vcpu = 0, tot_compile = 0, tot_sync = 0, tot_interp = 0;
    int active_n = 0;
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        if (!cpu_states[i].has_stats)
            continue;
        active_n++;
        tot_blocks += cpu_states[i].blocks;
        tot_ind += cpu_states[i].ind_exits;
        tot_fallbacks += cpu_states[i].interp_fallbacks;
        tot_misses += cpu_states[i].tlb_misses;
        tot_vcpu += cpu_states[i].vcpu_loop_ticks;
        tot_compile += cpu_states[i].compile_ticks;
        tot_sync += cpu_states[i].sync_ticks;
        tot_interp += cpu_states[i].interp_ticks;
    }
    fprintf(stderr,
            "ptolemy: x86_64 jit (%s): blocks=%llu compiled=%llu flushes=%llu links=%llu ind_exits=%llu "
            "interp_fallbacks=%llu tlb_misses=%llu code_kb=%zu mem_sites=%zu loops=%llu (movbe=%d)\n",
            hvf_mode ? "hvf" : "userspace", (unsigned long long)tot_blocks,
            (unsigned long long)atomic_load(&st_compiled), (unsigned long long)atomic_load(&st_flushes),
            (unsigned long long)atomic_load(&st_links), (unsigned long long)tot_ind,
            (unsigned long long)tot_fallbacks, (unsigned long long)tot_misses,
            (size_t)(code_buf.p - code_reset_ptr) >> 10, (size_t)atomic_load(&g_n_mem_sites),
            (unsigned long long)atomic_load(&st_loop_blocks), code_buf.has_movbe);
    if (pt_smp_cpus() > 1 && active_n > 1) {
        for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
            if (!cpu_states[i].has_stats)
                continue;
            fprintf(stderr,
                    "  cpu%zu: blocks=%llu tlb_misses=%llu ind=%llu fallbacks=%llu vcpu=%.1f ms compile=%.1f ms "
                    "sync=%.1f ms interp=%.1f ms\n",
                    i, (unsigned long long)cpu_states[i].blocks, (unsigned long long)cpu_states[i].tlb_misses,
                    (unsigned long long)cpu_states[i].ind_exits,
                    (unsigned long long)cpu_states[i].interp_fallbacks,
                    jit_ticks_to_ms(cpu_states[i].vcpu_loop_ticks),
                    jit_ticks_to_ms(cpu_states[i].compile_ticks),
                    jit_ticks_to_ms(cpu_states[i].sync_ticks),
                    jit_ticks_to_ms(cpu_states[i].interp_ticks));
        }
    }
    if (fallback_prof_on) {
        fprintf(stderr,
                "ptolemy: x86_64 exits: link_miss=%llu ind=%llu interp=%llu fault=%llu budget=%llu so=%llu mmio_burst=%llu\n",
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_LINK_MISS]),
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_IND]),
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_INTERP]),
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_FAULT]),
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_BUDGET]),
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_SO]),
                (unsigned long long)atomic_load(&st_exits[X64_EXIT_MMIO_BURST]));
        fprintf(stderr,
                "ptolemy: x86_64 flush causes: code_full=%llu sites_full=%llu icbi=%llu (kept=%llu killed=%llu) xgen=%llu bgen=%llu explicit=%llu\n",
                (unsigned long long)atomic_load(&st_flush_code_full),
                (unsigned long long)atomic_load(&st_flush_sites_full),
                (unsigned long long)atomic_load(&st_flush_icbi),
                (unsigned long long)atomic_load(&st_icbi_kept),
                (unsigned long long)atomic_load(&st_icbi_killed),
                (unsigned long long)atomic_load(&st_flush_xgen),
                (unsigned long long)atomic_load(&st_flush_bgen),
                (unsigned long long)atomic_load(&st_flush_explicit));
        if (pt_profile_on) {
            fprintf(stderr,
                    "ptolemy: x86_64 jit profile: vcpu_loop=%.1f ms, compile=%.1f ms, sync=%.1f ms, interp=%.1f ms\n",
                    jit_ticks_to_ms(tot_vcpu), jit_ticks_to_ms(tot_compile), jit_ticks_to_ms(tot_sync),
                    jit_ticks_to_ms(tot_interp));
        }
        struct {
            uint64_t key, count;
        } top[20] = {{0, 0}};
        for (size_t i = 0; i < X64_FPROF_SIZE; i++) {
            uint64_t k = atomic_load(&fprof_tab[i].key);
            uint64_t n = atomic_load(&fprof_tab[i].count);
            if (!k || !n)
                continue;
            for (int j = 0; j < 20; j++) {
                if (n > top[j].count) {
                    for (int m = 19; m > j; m--)
                        top[m] = top[m - 1];
                    top[j].key = k;
                    top[j].count = n;
                    break;
                }
            }
        }
        fprintf(stderr, "ptolemy: x86_64 top-20 fallback opcodes:\n");
        for (int j = 0; j < 20 && top[j].count; j++) {
            uint64_t k = top[j].key;
            uint32_t op = (uint32_t)(k >> 22);
            uint32_t xo = (uint32_t)((k >> 11) & 0x7FFu);
            uint32_t spr = (uint32_t)((k >> 1) & 0x3FFu);
            fprintf(stderr, "  #%2d: count=%10llu  op=%2u xo=%4u (0x%03x) spr=%u\n", j + 1,
                    (unsigned long long)top[j].count, op, xo, xo, spr);
        }
    }
}

void jit_snap(void) {
    /* firmware.c calls pt_hv_stats() immediately after jit_snap(), and pt_hv_stats() prints pt_x64_jit_stats(). */
}

void jit_prof_stall(uint64_t gap_ns) {
    (void)gap_ns;
}

void jit_prof_session(void) {
    if ((pt_profile_on || fallback_prof_on) && !jit_stats_on)
        pt_hv_stats();
}

/* --- Slow-path C memory helpers (never cache MMIO, ROM writes, page-crossers, or guarded pages) --- */
static uint64_t read_be_buf(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++)
        v = (v << 8) | p[i];
    return v;
}

static void write_be_buf(uint8_t *p, int n, uint64_t v) {
    for (int i = n - 1; i >= 0; i--, v >>= 8)
        p[i] = (uint8_t)v;
}

static inline void tlb_miss_inc(void) {
    if (tls_cpu_state)
        tls_cpu_state->tlb_misses++;
}

static int x64_slow_ld(CPU *c, X64Tlb *tlb, uint32_t ea, int bytes, uint64_t *out) {
    tlb_miss_inc();
    int lock_smp = (!hvf_mode && pt_smp_cpus() > 1);
    if ((c->msr & MSR_DR) && ((ea & 0xFFFu) + (uint32_t)bytes > 0x1000u)) {
        if (lock_smp) pt_smp_run_end(0);
        int rc = ppc_ld(c, ea, bytes, out);
        if (lock_smp) pt_smp_run_begin();
        return rc;
    }

    uint32_t ra = ea;
    int wr = 1;
    if (c->msr & MSR_DR) {
        uint32_t why = pt_xlate(c, ea, 0, !!(c->msr & MSR_PR), &ra, &wr);
        if (why) {
            ppc_mmu_fault(c, ea, 0, why);
            return 1;
        }
    }

    uint32_t ra_page = ra & ~0xFFFu;
    uint32_t ea_page = ea & ~0xFFFu;
    int has_reg = pt_hv_has_regions();
    uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
    unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
    int guarded = has_reg && !(prot & 1u);

    if (guarded) {
        if (lock_smp) pt_smp_run_end(0);
        if (c->env_guard) {
            int gr = c->env_guard(c, ra, ea, 0, 0, 0);
            if (gr < 0) {
                c->halted = 1;
                c->exit_code = 1;
                if (lock_smp) pt_smp_run_begin();
                return 1;
            }
        }
        uint8_t buf[8];
        uint8_t *p = pmem_at(c, ra, (uint32_t)bytes, 0);
        if (p)
            *out = read_be_buf(p, bytes);
        else if (c->env_mmio) {
            c->env_mmio(c, ra, buf, bytes, 0);
            *out = read_be_buf(buf, bytes);
        } else {
            *out = bytes == 1 ? 0xFFu : bytes == 2 ? 0xFFFFu : bytes == 4 ? 0xFFFFFFFFu : UINT64_MAX;
        }
        if (lock_smp) pt_smp_run_begin();
        return 0; /* Never cache protected VRAM pages in fast TLB. */
    }

    if ((ea & 0xFFFu) + (uint32_t)bytes <= 0x1000u) {
        uint8_t *page_host = pmem_at(c, ra_page, 4096, 0);
        if (page_host) {
            uint64_t rgen = atomic_load_explicit(&tlb->sh.rd_gen, memory_order_acquire);
            if (rgen != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
                uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
                tlb->rd[idx].delta = (intptr_t)page_host - (intptr_t)ea_page;
                atomic_store_explicit(&tlb->rd[idx].tag, (uint64_t)(ea >> 12) | rgen, memory_order_release);
            }
            *out = read_be_buf(page_host + (ra & 0xFFFu), bytes);
            return 0;
        }
    }

    if (lock_smp) pt_smp_run_end(0);
    uint8_t buf[8];
    uint8_t *p = pmem_at(c, ra, (uint32_t)bytes, 0);
    if (p)
        *out = read_be_buf(p, bytes);
    else if (c->env_mmio) {
        c->env_mmio(c, ra, buf, bytes, 0);
        *out = read_be_buf(buf, bytes);
    } else
        *out = bytes == 1 ? 0xFFu : bytes == 2 ? 0xFFFFu : bytes == 4 ? 0xFFFFFFFFu : UINT64_MAX;
    if (lock_smp) pt_smp_run_begin();
    return 0;
}

static int x64_slow_st(CPU *c, X64Tlb *tlb, uint32_t ea, int bytes, uint64_t val) {
    tlb_miss_inc();
    int lock_smp = (!hvf_mode && pt_smp_cpus() > 1);
    if ((c->msr & MSR_DR) && ((ea & 0xFFFu) + (uint32_t)bytes > 0x1000u)) {
        if (lock_smp) pt_smp_run_end(0);
        int rc = ppc_st(c, ea, bytes, val);
        if (lock_smp) pt_smp_run_begin();
        return rc;
    }

    uint32_t ra = ea;
    int wr = 1;
    if (c->msr & MSR_DR) {
        uint32_t why = pt_xlate(c, ea, 1, !!(c->msr & MSR_PR), &ra, &wr);
        if (why) {
            ppc_mmu_fault(c, ea, 1, why);
            return 1;
        }
    }

    uint32_t ra_page = ra & ~0xFFFu;
    uint32_t ea_page = ea & ~0xFFFu;
    int has_reg = pt_hv_has_regions();
    uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
    unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
    int guarded = has_reg && !(prot & 2u);

    if (guarded) {
        uint8_t buf[8];
        write_be_buf(buf, bytes, val);
        if (lock_smp) pt_smp_run_end(0);
        if (c->env_guard) {
            int gr = c->env_guard(c, ra, ea, 1, 0, 0);
            if (gr < 0) {
                c->halted = 1;
                c->exit_code = 1;
                if (lock_smp) pt_smp_run_begin();
                return 1;
            }
            if (gr > 0) {
                uint8_t *p = pmem_at(c, ra, (uint32_t)bytes, 1);
                if (p)
                    memcpy(p, buf, (size_t)bytes);
                else if (c->env_mmio)
                    c->env_mmio(c, ra, buf, bytes, 1);
                if (lock_smp) pt_smp_run_begin();
                return 0;
            }
        }
        uint8_t *p = pmem_at(c, ra, (uint32_t)bytes, 1);
        if (p)
            memcpy(p, buf, (size_t)bytes);
        else if (c->env_mmio)
            c->env_mmio(c, ra, buf, bytes, 1);
        if (lock_smp) pt_smp_run_begin();
        return 0; /* Never cache write-protected pages in fast TLB. */
    }

    if ((ea & 0xFFFu) + (uint32_t)bytes <= 0x1000u) {
        uint8_t *page_host = pmem_at(c, ra_page, 4096, 1);
        if (page_host) {
            uint64_t wgen = atomic_load_explicit(&tlb->sh.wr_gen, memory_order_acquire);
            if (wgen != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
                uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
                tlb->wr[idx].delta = (intptr_t)page_host - (intptr_t)ea_page;
                atomic_store_explicit(&tlb->wr[idx].tag, (uint64_t)(ea >> 12) | wgen, memory_order_release);
            }
            write_be_buf(page_host + (ra & 0xFFFu), bytes, val);
            return 0;
        }
    }

    if (lock_smp) pt_smp_run_end(0);
    uint8_t buf[8];
    write_be_buf(buf, bytes, val);
    uint8_t *p = pmem_at(c, ra, (uint32_t)bytes, 1);
    if (p)
        memcpy(p, buf, (size_t)bytes);
    else if (c->env_mmio)
        c->env_mmio(c, ra, buf, bytes, 1);
    if (lock_smp) pt_smp_run_begin();
    return 0;
}

static int x64_slow_vec_ld(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t d) {
    tlb_miss_inc();
    int lock_smp = (!hvf_mode && pt_smp_cpus() > 1);
    ea &= ~15u;
    uint32_t ra = ea;
    int wr = 1;
    if (c->msr & MSR_DR) {
        uint32_t why = pt_xlate(c, ea, 0, !!(c->msr & MSR_PR), &ra, &wr);
        if (why) {
            ppc_mmu_fault(c, ea, 0, why);
            return 1;
        }
    }
    uint32_t ra_page = ra & ~0xFFFu;
    uint32_t ea_page = ea & ~0xFFFu;
    int has_reg = pt_hv_has_regions();
    uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
    unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
    int guarded = has_reg && !(prot & 1u);
    if (!guarded) {
        uint8_t *page_host = pmem_at(c, ra_page, 4096, 0);
        if (page_host) {
            uint64_t rgen = atomic_load_explicit(&tlb->sh.rd_gen, memory_order_acquire);
            if (rgen != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
                uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
                tlb->rd[idx].delta = (intptr_t)page_host - (intptr_t)ea_page;
                atomic_store_explicit(&tlb->rd[idx].tag, (uint64_t)(ea >> 12) | rgen, memory_order_release);
            }
            memcpy(c->vr[d], page_host + (ra & 0xFFFu), 16);
            return 0;
        }
    }
    if (lock_smp) pt_smp_run_end(0);
    if (guarded && c->env_guard) {
        int gr = c->env_guard(c, ra, ea, 0, 0, 0);
        if (gr < 0) {
            c->halted = 1;
            c->exit_code = 1;
            if (lock_smp) pt_smp_run_begin();
            return 1;
        }
    }
    uint8_t *p = pmem_at(c, ra, 16, 0);
    if (p)
        memcpy(c->vr[d], p, 16);
    else if (c->env_mmio) {
        c->env_mmio(c, ra, c->vr[d], 8, 0);
        c->env_mmio(c, ra + 8, c->vr[d] + 8, 8, 0);
    } else
        memset(c->vr[d], 0xFF, 16);
    if (lock_smp) pt_smp_run_begin();
    return 0;
}

static int x64_slow_vec_st(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t d) {
    tlb_miss_inc();
    int lock_smp = (!hvf_mode && pt_smp_cpus() > 1);
    ea &= ~15u;
    uint32_t ra = ea;
    int wr = 1;
    if (c->msr & MSR_DR) {
        uint32_t why = pt_xlate(c, ea, 1, !!(c->msr & MSR_PR), &ra, &wr);
        if (why) {
            ppc_mmu_fault(c, ea, 1, why);
            return 1;
        }
    }
    uint32_t ra_page = ra & ~0xFFFu;
    uint32_t ea_page = ea & ~0xFFFu;
    int has_reg = pt_hv_has_regions();
    uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
    unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
    int guarded = has_reg && !(prot & 2u);
    if (!guarded) {
        uint8_t *page_host = pmem_at(c, ra_page, 4096, 1);
        if (page_host) {
            uint64_t wgen = atomic_load_explicit(&tlb->sh.wr_gen, memory_order_acquire);
            if (wgen != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
                uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
                tlb->wr[idx].delta = (intptr_t)page_host - (intptr_t)ea_page;
                atomic_store_explicit(&tlb->wr[idx].tag, (uint64_t)(ea >> 12) | wgen, memory_order_release);
            }
            memcpy(page_host + (ra & 0xFFFu), c->vr[d], 16);
            return 0;
        }
    }
    if (lock_smp) pt_smp_run_end(0);
    if (guarded && c->env_guard) {
        int gr = c->env_guard(c, ra, ea, 1, 0, 0);
        if (gr < 0) {
            c->halted = 1;
            c->exit_code = 1;
            if (lock_smp) pt_smp_run_begin();
            return 1;
        }
    }
    uint8_t *p = pmem_at(c, ra, 16, 1);
    if (p)
        memcpy(p, c->vr[d], 16);
    else if (c->env_mmio) {
        c->env_mmio(c, ra, c->vr[d], 8, 1);
        c->env_mmio(c, ra + 8, c->vr[d] + 8, 8, 1);
    }
    if (lock_smp) pt_smp_run_begin();
    return 0;
}

void pt_x64_jit_mtdec(CPU *c, uint32_t val) {
    ppc_timer_spr(c, SPR_DEC, 1, val);
}

static void x64_us_mtdec(CPU *c, uint32_t val) {
    int lock_smp = (pt_smp_cpus() > 1);
    if (lock_smp) pt_smp_run_end(0);
    pt_x64_jit_mtdec(c, val);
    if (lock_smp) pt_smp_run_begin();
}

static int x64_slow_stwcx(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t val) {
    tlb_miss_inc();
    if (ea & 3u)
        return -2;
    uint32_t ra = ea;
    int wr = 1;
    if (c->msr & MSR_DR) {
        uint32_t why = pt_xlate(c, ea, 1, !!(c->msr & MSR_PR), &ra, &wr);
        if (why) {
            ppc_mmu_fault(c, ea, 1, why);
            return -1;
        }
    }
    uint32_t ra_page = ra & ~0xFFFu;
    uint32_t ea_page = ea & ~0xFFFu;
    int has_reg = pt_hv_has_regions();
    uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
    unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
    int guarded = has_reg && !(prot & 2u);
    uint8_t *page_host = !guarded ? pmem_at(c, ra_page, 4096, 1) : NULL;
    if (!page_host) {
        int lock_smp = (!hvf_mode && pt_smp_cpus() > 1);
        if (lock_smp) pt_smp_run_end(0);
        int r = ppc_st_cond(c, ea, c->reserve_val, val);
        if (lock_smp) pt_smp_run_begin();
        return (r == 1) ? -1 : (r == 0 ? 1 : 0);
    }
    uint64_t wgen = atomic_load_explicit(&tlb->sh.wr_gen, memory_order_acquire);
    if (wgen != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
        uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
        tlb->wr[idx].delta = (intptr_t)page_host - (intptr_t)ea_page;
        atomic_store_explicit(&tlb->wr[idx].tag, (uint64_t)(ea >> 12) | wgen, memory_order_release);
    }
    uint32_t exp_be = __builtin_bswap32(c->reserve_val);
    uint32_t val_be = __builtin_bswap32(val);
    int ok = __atomic_compare_exchange_n((uint32_t *)(page_host + (ra & 0xFFFu)), &exp_be, val_be, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return ok ? 1 : 0;
}

static int lswx_run(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t d) {
    int n = (int)(c->xer_bc & 127u);
    if (n <= 0)
        return 0;
    uint8_t m[128];
    int got = 0;
    if ((ea & 0xFFFu) + (uint32_t)n <= 0x1000u) {
        if (tlb) {
            uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
            uint64_t rgen = atomic_load_explicit(&tlb->sh.rd_gen, memory_order_acquire);
            uint64_t tag = (uint64_t)(ea >> 12) | rgen;
            if (!rgen || atomic_load_explicit(&tlb->rd[idx].tag, memory_order_acquire) != tag) {
                tlb_miss_inc();
                uint32_t ra = ea;
                int wr = 1;
                if (c->msr & MSR_DR) {
                    uint32_t why = pt_xlate(c, ea, 0, !!(c->msr & MSR_PR), &ra, &wr);
                    if (why) {
                        ppc_mmu_fault(c, ea, 0, why);
                        return 1;
                    }
                }
                uint32_t ra_page = ra & ~0xFFFu;
                int has_reg = pt_hv_has_regions();
                uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
                unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
                if (!has_reg || (prot & 1u)) {
                    uint8_t *page_host = pmem_at(c, ra_page, 4096, 0);
                    if (page_host) {
                        memcpy(m, page_host + (ra & 0xFFFu), (size_t)n);
                        got = 1;
                        uint64_t rgen2 = atomic_load_explicit(&tlb->sh.rd_gen, memory_order_acquire);
                        if (rgen2 != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
                            tlb->rd[idx].delta = (intptr_t)page_host - (intptr_t)(ea & ~0xFFFu);
                            atomic_store_explicit(&tlb->rd[idx].tag, (uint64_t)(ea >> 12) | rgen2,
                                                  memory_order_release);
                        }
                    }
                }
            } else {
                memcpy(m, (const uint8_t *)(tlb->rd[idx].delta + (intptr_t)ea), (size_t)n);
                got = 1;
            }
        } else {
            uint32_t ra = ea;
            int wr = 1;
            if (c->msr & MSR_DR) {
                uint32_t why = pt_xlate(c, ea, 0, !!(c->msr & MSR_PR), &ra, &wr);
                if (why) {
                    ppc_mmu_fault(c, ea, 0, why);
                    return 1;
                }
            }
            int has_reg = pt_hv_has_regions();
            unsigned prot = has_reg ? pt_hv_page_prot(ra & ~0xFFFu) : 3u;
            uint8_t *p = (!has_reg || (prot & 1u)) ? pmem_at(c, ra, (uint32_t)n, 0) : NULL;
            if (p) {
                memcpy(m, p, (size_t)n);
                got = 1;
            }
        }
    }
    if (!got) {
        int lock_smp = (tlb != NULL && !hvf_mode && pt_smp_cpus() > 1);
        if (lock_smp) pt_smp_run_end(0);
        for (int i = 0; i < n; i++) {
            uint64_t v = 0;
            if (ppc_ld(c, ea + (uint32_t)i, 1, &v)) {
                if (lock_smp) pt_smp_run_begin();
                return 1;
            }
            m[i] = (uint8_t)v;
        }
        if (lock_smp) pt_smp_run_begin();
    }
    for (int i = 0; i < n; i += 4) {
        uint32_t v = 0;
        for (int k = 0; k < 4; k++)
            v = (v << 8) | (i + k < n ? m[i + k] : 0u);
        c->gpr[(d + (uint32_t)(i >> 2)) & 31u] = v;
    }
    return 0;
}

static int stswx_run(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t d) {
    int n = (int)(c->xer_bc & 127u);
    if (n <= 0)
        return 0;
    uint8_t m[128];
    for (int i = 0; i < n; i++)
        m[i] = (uint8_t)(c->gpr[(d + (uint32_t)(i >> 2)) & 31u] >> (24 - 8 * (i & 3)));
    if ((ea & 0xFFFu) + (uint32_t)n <= 0x1000u) {
        if (tlb) {
            uint32_t idx = (ea >> 12) & (X64_TLB_ENTRIES - 1);
            uint64_t wgen = atomic_load_explicit(&tlb->sh.wr_gen, memory_order_acquire);
            uint64_t tag = (uint64_t)(ea >> 12) | wgen;
            if (!wgen || atomic_load_explicit(&tlb->wr[idx].tag, memory_order_acquire) != tag) {
                tlb_miss_inc();
                uint32_t ra = ea;
                int wr = 1;
                if (c->msr & MSR_DR) {
                    uint32_t why = pt_xlate(c, ea, 1, !!(c->msr & MSR_PR), &ra, &wr);
                    if (why) {
                        ppc_mmu_fault(c, ea, 1, why);
                        return 1;
                    }
                }
                uint32_t ra_page = ra & ~0xFFFu;
                int has_reg = pt_hv_has_regions();
                uint64_t pg0 = has_reg ? pt_hv_prot_gen() : 0;
                unsigned prot = has_reg ? pt_hv_page_prot(ra_page) : 3u;
                if (!has_reg || (prot & 2u)) {
                    uint8_t *page_host = pmem_at(c, ra_page, 4096, 1);
                    if (page_host) {
                        memcpy(page_host + (ra & 0xFFFu), m, (size_t)n);
                        uint64_t wgen2 = atomic_load_explicit(&tlb->sh.wr_gen, memory_order_acquire);
                        if (wgen2 != 0 && (!has_reg || pt_hv_prot_gen() == pg0)) {
                            tlb->wr[idx].delta = (intptr_t)page_host - (intptr_t)(ea & ~0xFFFu);
                            atomic_store_explicit(&tlb->wr[idx].tag, (uint64_t)(ea >> 12) | wgen2,
                                                  memory_order_release);
                        }
                        return 0;
                    }
                }
            } else {
                memcpy((uint8_t *)(tlb->wr[idx].delta + (intptr_t)ea), m, (size_t)n);
                return 0;
            }
        } else {
            uint32_t ra = ea;
            int wr = 1;
            if (c->msr & MSR_DR) {
                uint32_t why = pt_xlate(c, ea, 1, !!(c->msr & MSR_PR), &ra, &wr);
                if (why) {
                    ppc_mmu_fault(c, ea, 1, why);
                    return 1;
                }
            }
            int has_reg = pt_hv_has_regions();
            unsigned prot = has_reg ? pt_hv_page_prot(ra & ~0xFFFu) : 3u;
            uint8_t *p = (!has_reg || (prot & 2u)) ? pmem_at(c, ra, (uint32_t)n, 1) : NULL;
            if (p) {
                memcpy(p, m, (size_t)n);
                return 0;
            }
        }
    }
    int lock_smp = (tlb != NULL && !hvf_mode && pt_smp_cpus() > 1);
    if (lock_smp) pt_smp_run_end(0);
    for (int i = 0; i < n; i++) {
        if (ppc_st(c, ea + (uint32_t)i, 1, m[i])) {
            if (lock_smp) pt_smp_run_begin();
            return 1;
        }
    }
    if (lock_smp) pt_smp_run_begin();
    return 0;
}

static int x64_fast_lswx(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t d) {
    return lswx_run(c, tlb, ea, d);
}

static int x64_fast_stswx(CPU *c, X64Tlb *tlb, uint32_t ea, uint32_t d) {
    return stswx_run(c, tlb, ea, d);
}

int pt_x64_jit_lswx(CPU *c, uint32_t ea, uint32_t d) {
    return lswx_run(c, NULL, ea, d);
}

int pt_x64_jit_stswx(CPU *c, uint32_t ea, uint32_t d) {
    return stswx_run(c, NULL, ea, d);
}

static _Atomic uint64_t st_fp_helper, st_fp_sgl2dbl, st_fp_dbl2sgl;
static _Atomic uint64_t st_fp_helper_op[64];

static void x64_fp_helper(CPU *c, uint32_t in) {
    atomic_fetch_add_explicit(&st_fp_helper, 1, memory_order_relaxed);
    unsigned idx = ((in >> 26) == 59 ? 32u : 0u) | ((in >> 1) & 31u);
    atomic_fetch_add_explicit(&st_fp_helper_op[idx], 1, memory_order_relaxed);
    ppc_fp_settle(c);
    ppc_fp_execute(c, in);
}

int pt_x64_jit_vmx_helper(CPU *c, uint32_t in) {
    return ppc_altivec(c, in);
}

void pt_x64_jit_fp_helper(CPU *c, uint32_t in) {
    x64_fp_helper(c, in);
}

uint64_t pt_x64_jit_sgl2dbl(uint32_t w) {
    atomic_fetch_add_explicit(&st_fp_sgl2dbl, 1, memory_order_relaxed);
    return host_sgl2dbl(w);
}

uint32_t pt_x64_jit_dbl2sgl(const CPU *c, uint64_t b) {
    atomic_fetch_add_explicit(&st_fp_dbl2sgl, 1, memory_order_relaxed);
    return host_dbl2sgl(c, b);
}

void pt_x64_fp_stats(void) {
    uint64_t h = atomic_load_explicit(&st_fp_helper, memory_order_relaxed);
    uint64_t s = atomic_load_explicit(&st_fp_sgl2dbl, memory_order_relaxed);
    uint64_t d = atomic_load_explicit(&st_fp_dbl2sgl, memory_order_relaxed);
    uint64_t top_n = 0;
    unsigned top_k = 0;
    for (unsigned k = 0; k < 64; k++) {
        uint64_t n = atomic_load_explicit(&st_fp_helper_op[k], memory_order_relaxed);
        if (n > top_n) {
            top_n = n;
            top_k = k;
        }
    }
    if (h)
        fprintf(stderr, "FP helper exits: fp_helper=%llu (top op=%u xo5=%u n=%llu) sgl2dbl=%llu dbl2sgl=%llu\n",
                (unsigned long long)h, top_k >= 32 ? 59u : 63u, top_k & 31u, (unsigned long long)top_n,
                (unsigned long long)s, (unsigned long long)d);
    else
        fprintf(stderr, "FP helper exits: fp_helper=0 sgl2dbl=%llu dbl2sgl=%llu\n",
                (unsigned long long)s, (unsigned long long)d);
}

static int cmp_mem_site(const void *k, const void *elem) {
    uint64_t rip = *(const uint64_t *)k;
    const X64MemSite *m = (const X64MemSite *)elem;
    if (rip < m->rip)
        return -1;
    if (rip > m->rip)
        return 1;
    return 0;
}

const X64MemSite *pt_x64_jit_find_mem_site(uint64_t rip) {
    size_t n = atomic_load_explicit(&g_n_mem_sites, memory_order_acquire);
    return (const X64MemSite *)bsearch(&rip, g_mem_sites, n, sizeof g_mem_sites[0], cmp_mem_site);
}

uint32_t pt_x64_jit_code_gen(void) {
    return code_gen;
}

uint32_t pt_x64_jit_mftb(CPU *c, int spr) {
    return ppc_timer_spr(c, spr, 0, 0);
}

static uint32_t x64_us_mftb(CPU *c, int spr) {
    int lock_smp = (pt_smp_cpus() > 1);
    if (lock_smp) pt_smp_run_end(0);
    uint32_t r = pt_x64_jit_mftb(c, spr);
    if (lock_smp) pt_smp_run_begin();
    return r;
}

static inline uint32_t x64_be32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

static int code_xl_check_set_locked(const CPU *c, uint32_t set) {
    uint32_t n = code_xl_n[set];
    if (n == 0)
        return 0;
    if (n > X64_CODE_SET_CAP)
        return 1;
    for (uint32_t k = 0; k < n; k++) {
        const X64CodeXl *e = &code_xl[set][k];
        uint32_t ea = e->ea_page, pr = e->pr;
        int bat = 0;
        for (unsigned bi = 0; bi < ppc_bat_count(c) && !bat; bi++) {
            unsigned bs = 528u + 2u * bi + (bi >= 4 ? 24u : 0u);
            uint32_t u = c->spr[bs], l = c->spr[bs + 1];
            uint32_t m = ppc_bat_mask(c, u);
            if ((pr ? (u & 1u) : (u & 2u)) && (ea & ~m) == (u & ~m & 0xFFFE0000u)) {
                if ((ppc_has_vec(c) && (l & 8u)) || !(l & 3u) ||
                    (((l & ~m & 0xFFFE0000u) | (ea & m & ~0xFFFu)) >> 12) != e->phys_page)
                    return 1;
                bat = 1;
            }
        }
        if (bat)
            continue;
        uint32_t srv = e->sr_val;
        if ((srv >> 31) || (srv & 0x10000000u))
            return 1;
        uint32_t vsid = srv & 0xFFFFFFu;
        uint32_t pi = (ea >> 12) & 0xFFFFu;
        uint32_t h = (vsid & 0x7FFFFu) ^ pi;
        uint32_t key = pr ? ((srv >> 29) & 1u) : ((srv >> 30) & 1u);
        uint32_t sdr1 = c->spr[SPR_SDR1], hi = (sdr1 >> 16) & 0x1FFu, mask = sdr1 & 0x1FFu;
        int found = 0;
        for (int sec = 0; sec < 2 && !found; sec++, h = ~h & 0x7FFFFu) {
            uint32_t pteg = (sdr1 & 0xFE000000u) | ((hi | ((h >> 10) & mask)) << 16) | ((h & 0x3FFu) << 6);
            for (int j = 0; j < 8 && !found; j++) {
                const uint8_t *p = pmem((CPU *)c, pteg + 8u * (uint32_t)j, 8);
                if (!p)
                    continue;
                if (x64_be32(p) != (0x80000000u | (vsid << 7) | ((uint32_t)sec << 6) | (pi >> 10)))
                    continue;
                uint32_t w1 = x64_be32(p + 4), pp = w1 & 3u;
                if (!(w1 & 0x100u) || (w1 >> 12) != e->phys_page || (key && !pp) ||
                    (ppc_has_vec(c) && (w1 & 8u)))
                    return 1;
                found = 1;
            }
        }
        if (!found)
            return 1;
    }
    return 0;
}

int pt_x64_jit_tlbie_code_check(CPU *c, uint32_t ea) {
    if (ppc_7447a(c) && (c->spr[1008] & HID0_STEN)) {
        pthread_mutex_lock(&jit_compile_lock);
        memset(code_xl_n, 0, sizeof code_xl_n);
        bump_l2_gen_locked();
        pthread_mutex_unlock(&jit_compile_lock);
        if (hvf_mode)
            pt_x64_hvf_queue_tlbie(c, 0, 1);
        else
            queue_us_tlbie(c, 0, 1);
        return 1;
    }
    uint32_t set = (ea >> 12) & 63u;
    if (__atomic_load_n(&code_xl_n[set], __ATOMIC_ACQUIRE) == 0)
        return 0;
    pthread_mutex_lock(&jit_compile_lock);
    int mismatch = code_xl_check_set_locked(c, set);
    if (mismatch) {
        memset(code_xl_n, 0, sizeof code_xl_n);
        bump_l2_gen_locked();
    }
    pthread_mutex_unlock(&jit_compile_lock);
    if (mismatch) {
        if (hvf_mode)
            pt_x64_hvf_queue_tlbie(c, set, 1);
        else
            queue_us_tlbie(c, set, 1);
    }
    return mismatch;
}

int pt_x64_jit_apply_mtdbat(CPU *c, uint32_t spr, uint32_t s, uint32_t *b0, uint32_t *n0, uint32_t *b1,
                            uint32_t *n1) {
    *b0 = *n0 = *b1 = *n1 = 0;
    if (ppc_7447a(c) && !(spr & 1u) && !c->xbsen)
        s &= ~0x1e000u;
    if (c->spr[spr] == s)
        return 0;
    uint32_t u = spr & ~1u;
    uint32_t v[2] = {c->spr[u], spr == u ? s : c->spr[u]};
    for (int k = 0; k < 2 - (v[0] == v[1]); k++) {
        if (!(v[k] & 3u))
            continue;
        uint32_t m = ppc_bat_mask(c, v[k]);
        uint32_t bp = (v[k] & ~m & 0xFFFE0000u) >> 12;
        uint32_t n = (m >> 12) + 1u;
        if (k == 0) {
            *b0 = bp;
            *n0 = n;
        } else {
            *b1 = bp;
            *n1 = n;
        }
    }
    c->spr[spr] = s;
    return 0;
}

static int x64_fast_tlbie(CPU *c, X64Tlb *tlb, uint32_t ea) {
    ppc_tlb_invalidate(c, ea);
    c->icbi_lea = 0;
    uint32_t set = (ea >> 12) & 63u;
    tlb_invalidate_set(tlb, set);
    if (pt_smp_cpus() > 1) {
        queue_us_tlbie(c, set, 0);
        tlb->sh.tlbie_sync_needed = 1;
    }
    int need = pt_x64_jit_tlbie_code_check(c, ea);
    if (!need && tls_cpu_state && c->xgen != tls_cpu_state->last_xgen)
        need = 1;
    return need;
}

static void x64_fast_tlbsync(CPU *c, X64Tlb *tlb) {
    (void)c;
    if (pt_smp_cpus() <= 1)
        return;
    tlb->sh.tlbie_sync_needed = 0;
    X64CpuState *me = tls_cpu_state;
    if (me)
        drain_us_pending_tlbie(me);
    for (size_t i = 0; i < sizeof cpu_states / sizeof cpu_states[0]; i++) {
        X64CpuState *peer = &cpu_states[i];
        if (!peer->active || peer == me)
            continue;
        uint32_t spins = 0;
        while (atomic_load_explicit(&peer->in_guest, memory_order_seq_cst) &&
               (atomic_load_explicit(&peer->pending_tlbie_all, memory_order_seq_cst) ||
                atomic_load_explicit(&peer->pending_tlbie_mask, memory_order_seq_cst))) {
            if ((spins & 63u) == 0u && peer->cpu)
                atomic_store_explicit(&peer->cpu->irq, 1, memory_order_release);
            if (me)
                drain_us_pending_tlbie(me);
            spins++;
            __asm__ volatile("pause");
            if ((spins & 255u) == 0u)
                sched_yield();
        }
    }
}

static int x64_fast_mtdbat(CPU *c, X64Tlb *tlb, uint32_t spr, uint32_t s) {
    uint32_t b0 = 0, n0 = 0, b1 = 0, n1 = 0;
    int large = pt_x64_jit_apply_mtdbat(c, spr, s, &b0, &n0, &b1, &n1);
    if (large)
        return 1;
    if (n0)
        tlb_invalidate_range(tlb, b0, n0);
    if (n1)
        tlb_invalidate_range(tlb, b1, n1);
    return 0;
}

static void record_mem_site(X64Ctx *ctx, const uint8_t *before, const uint8_t *after, int is_load, int bytes,
                            int sign_ext, int byte_rev, int is_fp, int fp_reg, int is_rmw) {
    if (!hvf_mode || ctx->n_mem_sites >= (int)(sizeof ctx->mem_sites / sizeof ctx->mem_sites[0])) {
        if (hvf_mode)
            ctx->b.overflow = 1;
        return;
    }
    X64MemSite *ms = &ctx->mem_sites[ctx->n_mem_sites++];
    ms->rip = (uint64_t)((int64_t)(uintptr_t)before + jit_hv_delta);
    ms->insn_len = (uint8_t)(after - before);
    ms->is_load = (uint8_t)(is_load != 0);
    ms->bytes = (uint8_t)bytes;
    ms->sign_ext = (uint8_t)(sign_ext != 0);
    ms->byte_rev = (uint8_t)(byte_rev != 0);
    ms->is_fp = (uint8_t)(is_fp != 0);
    ms->fp_reg = (uint8_t)fp_reg;
    ms->is_rmw = (uint8_t)(is_rmw != 0);
    ms->ppc_pc = ctx->cur_pc;
    ms->icount_done = ctx->insns;
    for (int i = 0; i < 6; i++) {
        ms->slot_guest[i] = (int8_t)ctx->slot_guest[i];
        ms->slot_dirty[i] = (uint8_t)ctx->slot_dirty[i];
    }
    uint8_t any_vr = 0;
    for (int i = 0; i < X64_VR_CACHE_SLOTS; i++) {
        ms->vr_slot_guest[i] = ctx->vr_slot_guest[i];
        ms->vr_slot_dirty[i] = ctx->vr_slot_dirty[i];
        if (ctx->vr_slot_guest[i] >= 0 && ctx->vr_slot_dirty[i])
            any_vr = 1;
    }
    ms->vr_has_dirty = any_vr;
    ms->xmm_is_fpr = ctx->xmm_is_fpr;
}

/* --- Per-block register cache --- */
static void ctx_init(X64Ctx *ctx, X64Buf b, const CPU *c, uint32_t pc, uint32_t phys_page) {
    memset(ctx, 0, sizeof *ctx);
    ctx->b = b;
    ctx->start_pc = pc;
    ctx->cur_pc = pc;
    ctx->phys_page = phys_page;
    ctx->so = c->so;
    ctx->pr = !!(c->msr & MSR_PR);
    ctx->ir = !!(c->msr & MSR_IR);
    ctx->dr = !!(c->msr & MSR_DR);
    ctx->sys = c->sys;
    ctx->has_vec = ppc_has_vec(c);
    ctx->is_7447a = ppc_7447a(c);
    ctx->target_7447a = pvr_7447a(c);
    ctx->msr_mask = ppc_msr_mask(c);
    for (int i = 0; i < 6; i++)
        ctx->slot_guest[i] = -1;
    for (int i = 0; i < X64_VR_CACHE_SLOTS; i++)
        ctx->vr_slot_guest[i] = -1;
}

static int rc_find(const X64Ctx *ctx, int g) {
    for (int i = 0; i < 6; i++)
        if (ctx->slot_guest[i] == g)
            return i;
    return -1;
}

static int rc_alloc_slot(X64Ctx *ctx) {
    for (int i = 0; i < 6; i++)
        if (ctx->slot_guest[i] < 0)
            return i;
    int best = 0;
    for (int i = 1; i < 6; i++)
        if (ctx->slot_age[i] < ctx->slot_age[best])
            best = i;
    if (ctx->slot_dirty[best])
        x64_mov_mr32(&ctx->b, X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[best], kPool[best]);
    ctx->slot_guest[best] = -1;
    ctx->slot_dirty[best] = 0;
    return best;
}

static int rc_read(X64Ctx *ctx, int g) {
    int s = rc_find(ctx, g);
    if (s >= 0) {
        ctx->slot_age[s] = ++ctx->tick;
        return kPool[s];
    }
    s = rc_alloc_slot(ctx);
    x64_mov_rm32(&ctx->b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * g);
    ctx->slot_guest[s] = g;
    ctx->slot_dirty[s] = 0;
    ctx->slot_age[s] = ++ctx->tick;
    return kPool[s];
}

static int rc_write(X64Ctx *ctx, int g) {
    int s = rc_find(ctx, g);
    if (s < 0)
        s = rc_alloc_slot(ctx);
    ctx->slot_guest[s] = g;
    ctx->slot_dirty[s] = 1;
    ctx->slot_age[s] = ++ctx->tick;
    return kPool[s];
}

static int rc_rw(X64Ctx *ctx, int g) {
    int r = rc_read(ctx, g);
    int s = rc_find(ctx, g);
    ctx->slot_dirty[s] = 1;
    return r;
}

static X64Stub *add_stub(X64Ctx *ctx, int kind);
static int emit_require_vec(X64Ctx *ctx);

/* rd = ra + imm (32-bit, zero-extended); avoids the mov+add pair. */
static void emit_add_imm32(X64Buf *b, int rd, int ra, int32_t imm) {
    if (rd == ra) {
        if (imm)
            x64_add_ri32(b, rd, imm);
        else
            x64_mov_rr32(b, rd, ra); /* keep the explicit zero-extension */
    } else if (imm) {
        x64_lea_rm32(b, rd, ra, imm);
    } else {
        x64_mov_rr32(b, rd, ra);
    }
}

static void emit_ea_disp(X64Ctx *ctx, int a, int32_t simm) {
    if (a == 0) {
        x64_mov_ri32(&ctx->b, X64_RDI, (uint32_t)simm);
    } else {
        int ra = rc_read(ctx, a);
        if (simm)
            x64_lea_rm32(&ctx->b, X64_RDI, ra, simm);
        else
            x64_mov_rr32(&ctx->b, X64_RDI, ra);
    }
}

static void emit_ea_idx(X64Ctx *ctx, int a, int breg) {
    int rb = rc_read(ctx, breg);
    if (a == 0) {
        x64_mov_rr32(&ctx->b, X64_RDI, rb);
    } else {
        int ra = rc_read(ctx, a);
        x64_lea_sib32(&ctx->b, X64_RDI, ra, rb, 0, 0);
    }
}

#include "vmx_x86_64.h"

static void rc_flush_all(X64Ctx *ctx) {
    vr_flush_all(ctx);
    for (int s = 0; s < 6; s++) {
        if (ctx->slot_guest[s] >= 0 && ctx->slot_dirty[s]) {
            x64_mov_mr32(&ctx->b, X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s], kPool[s]);
            ctx->slot_dirty[s] = 0;
        }
    }
}

static void rc_snapshot_take(const X64Ctx *ctx, uint8_t guest[6], uint8_t dirty[6]) {
    for (int s = 0; s < 6; s++) {
        guest[s] = (uint8_t)(ctx->slot_guest[s] < 0 ? 0xff : ctx->slot_guest[s]);
        dirty[s] = (uint8_t)ctx->slot_dirty[s];
    }
}

static void emit_flush_snapshot(X64Buf *b, const uint8_t guest[6], const uint8_t dirty[6]) {
    for (int s = 0; s < 6; s++)
        if (guest[s] != 0xff && dirty[s])
            x64_mov_mr32(b, X64_RBP, CPU_OFF(gpr) + 4 * guest[s], kPool[s]);
}

static void emit_reload_snapshot(X64Buf *b, const uint8_t guest[6]) {
    for (int s = 0; s < 6; s++)
        if (guest[s] != 0xff)
            x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * guest[s]);
}

static X64Stub *add_stub(X64Ctx *ctx, int kind) {
    if (ctx->nstubs >= X64_MAX_STUBS)
        return NULL;
    X64Stub *st = &ctx->stubs[ctx->nstubs++];
    memset(st, 0, sizeof *st);
    st->kind = kind;
    st->cur_pc = ctx->cur_pc;
    st->icount_done = ctx->insns;
    rc_snapshot_take(ctx, st->snap_guest, st->snap_dirty);
    vr_snapshot_take(ctx, st->snap_vr_guest, st->snap_vr_dirty);
    st->snap_xmm_is_fpr = ctx->xmm_is_fpr;
    return st;
}

static void emit_icount_add(X64Buf *b, uint32_t n) {
    if (n)
        x64_add_mi64(b, X64_RBP, CPU_OFF(icount), (int32_t)n);
}

static int emit_require_fp(X64Ctx *ctx) {
    if (!ctx->sys || ctx->fp_checked)
        return 0;
    X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
    if (!st)
        return -1;
    x64_mov_rm32(&ctx->b, X64_RAX, X64_RBP, CPU_OFF(msr));
    x64_test_ri32(&ctx->b, X64_RAX, MSR_FP);
    st->jcc1 = x64_jcc_rel32(&ctx->b, X64_CC_Z);
    ctx->fp_checked = 1;
    return 0;
}

static int emit_require_vec(X64Ctx *ctx) {
    if (!ctx->has_vec)
        return -1;
    if (!ctx->sys || ctx->vec_checked)
        return 0;
    X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
    if (!st)
        return -1;
    x64_mov_rm32(&ctx->b, X64_RAX, X64_RBP, CPU_OFF(msr));
    x64_test_ri32(&ctx->b, X64_RAX, MSR_VEC);
    st->jcc1 = x64_jcc_rel32(&ctx->b, X64_CC_Z);
    ctx->vec_checked = 1;
    return 0;
}

/* Indirect jump through shared 8192-entry L1 table; aligned target already in RAX. */
static void emit_exit_l1_rax(X64Buf *b) {
    x64_jmp_to(b, l1_lookup_fn);
}

static uint8_t *emit_link_site(X64Ctx *ctx, uint32_t target) {
    X64Buf *b = &ctx->b;
    if (!nolink && (!ctx->ir || ((target ^ ctx->start_pc) >> 12) == 0)) {
        while (((uintptr_t)b->p & 3u) != 3u)
            x64_nop(b);
        uint8_t *site = b->p;
        uint8_t *disp_ptr = b->p + 1;
        size_t jmp_off = x64_jmp_rel32(b);
        uint8_t *miss = b->p;
        x64_patch_rel32(b, jmp_off, miss);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), target);
        x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)disp_ptr);
        x64_mov_mr64(b, X64_RBP, CPU_OFF(jit_link), X64_RAX);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_LINK_MISS);
        x64_jmp_to(b, exit_common_fn);
        return site;
    }
    uint8_t *site = b->p;
    x64_mov_ri32(b, X64_RAX, target);
    emit_exit_l1_rax(b);
    return site;
}

static void emit_exit_direct_or_link(X64Ctx *ctx, uint32_t target, uint32_t done) {
    emit_icount_add(&ctx->b, done);
    emit_link_site(ctx, target);
}

/* Indirect branch: aligned target already in RAX. */
static void emit_exit_ind_rax(X64Ctx *ctx, uint32_t done) {
    X64Buf *b = &ctx->b;
    emit_icount_add(b, done);
    emit_exit_l1_rax(b);
}

static uint8_t *emit_ras_push(X64Ctx *ctx, uint32_t guest_return) {
    X64Buf *b = &ctx->b;
    x64_mov_rm32(b, X64_RAX, X64_R12, SHARED_OFF(ras_idx));
    x64_and_ri32(b, X64_RAX, 15);
    x64_mov_ri32(b, X64_RDX, guest_return);
    x64_mov_sib_mr32(b, X64_R12, X64_RAX, 2, SHARED_OFF(ras_pc), X64_RDX);
    x64_rex(b, 1, 0, 0, X64_R11);
    x64_emit8(b, 0xB8 + (X64_R11 & 7));
    uint8_t *host_imm = b->p;
    x64_emit64(b, 0);
    x64_mov_sib_mr64(b, X64_R12, X64_RAX, 3, SHARED_OFF(ras_host), X64_R11);
    x64_add_ri32(b, X64_RAX, 1);
    x64_and_ri32(b, X64_RAX, 15);
    x64_mov_mr32(b, X64_R12, SHARED_OFF(ras_idx), X64_RAX);
    return host_imm;
}

static void emit_ras_return(X64Buf *b) {
    x64_jmp_to(b, ras_return_fn);
}

static void emit_ras_clear(X64Buf *b) {
    x64_call_to(b, ras_clear_fn);
}

/* --- Self-loop back-edges (branch to the block's own start_pc) --- */
static int loop_backedge(const X64Ctx *ctx, uint32_t tgt) {
    return loop_on && tgt == ctx->start_pc;
}

/* Pass 1: the cache state at the first back-edge becomes the loop-top state of pass 2. */
static void loop_note(X64Ctx *ctx) {
    if (ctx->loop_ok || ctx->loop_seen)
        return;
    ctx->loop_seen = 1;
    rc_snapshot_take(ctx, ctx->loop_guest, ctx->loop_dirty);
    vr_snapshot_take(ctx, ctx->loop_vr_guest, ctx->loop_vr_dirty);
    ctx->loop_xmm_is_fpr = ctx->xmm_is_fpr;
}

/* Pass 2, after the entry budget/IRQ check: load the loop-top state; loop_top follows. A slot marked dirty here
 * still equals memory on entry (an exit before its first write stores the same value). */
static void loop_prologue(X64Ctx *ctx) {
    X64Buf *b = &ctx->b;
    for (int s = 0; s < 6; s++) {
        if (ctx->loop_guest[s] == 0xff)
            continue;
        x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->loop_guest[s]);
        ctx->slot_guest[s] = ctx->loop_guest[s];
        ctx->slot_dirty[s] = ctx->loop_dirty[s];
        ctx->slot_age[s] = ++ctx->tick;
    }
    ctx->xmm_is_fpr = ctx->loop_xmm_is_fpr;
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
        if (ctx->loop_vr_guest[s] < 0)
            continue;
        xmm_load_slot(b, ctx->xmm_is_fpr, kVrPool[s], ctx->loop_vr_guest[s]);
        ctx->vr_slot_guest[s] = ctx->loop_vr_guest[s];
        ctx->vr_slot_dirty[s] = ctx->loop_vr_dirty[s];
        ctx->vr_slot_age[s] = ++ctx->vr_tick;
    }
    ctx->loop_top = b->p;
}

static int loop_can_backedge(const X64Ctx *ctx) {
    return ctx->loop_ok && ctx->loop_top && ctx->nstubs < X64_MAX_STUBS;
}

/* Pass 2 taken back-edge: reconcile the cache to the loop-top state (moves only, EFLAGS untouched until the
 * icount add), count the `done` instructions of this iteration, then the block-entry budget/IRQ check (exit at
 * start_pc with the loop-top state flushed) and jump to loop_top. Emits nothing and returns -1 without a stub. */
static int emit_loop_backedge(X64Ctx *ctx, uint32_t done) {
    X64Buf *b = &ctx->b;
    if (!loop_can_backedge(ctx))
        return -1;
    X64Stub *st = add_stub(ctx, STUB_SO_EXIT);
    if (!st)
        return -1;
    int same_mode = ctx->xmm_is_fpr == ctx->loop_xmm_is_fpr;
    for (int s = 0; s < 6; s++) {
        int cur = ctx->slot_guest[s];
        int want = ctx->loop_guest[s] == 0xff ? -1 : ctx->loop_guest[s];
        if (cur >= 0 && ctx->slot_dirty[s] && (cur != want || !ctx->loop_dirty[s]))
            x64_mov_mr32(b, X64_RBP, CPU_OFF(gpr) + 4 * cur, kPool[s]);
    }
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
        int cur = ctx->vr_slot_guest[s], want = ctx->loop_vr_guest[s];
        if (cur >= 0 && ctx->vr_slot_dirty[s] && (!same_mode || cur != want || !ctx->loop_vr_dirty[s]))
            xmm_store_slot(b, ctx->xmm_is_fpr, cur, kVrPool[s]);
    }
    for (int s = 0; s < 6; s++) {
        int want = ctx->loop_guest[s] == 0xff ? -1 : ctx->loop_guest[s];
        if (want >= 0 && ctx->slot_guest[s] != want)
            x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * want);
    }
    for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
        int want = ctx->loop_vr_guest[s];
        if (want >= 0 && (!same_mode || ctx->vr_slot_guest[s] != want))
            xmm_load_slot(b, ctx->loop_xmm_is_fpr, kVrPool[s], want);
    }
    emit_icount_add(b, done);
    x64_sub_ri64(b, X64_R13, 1);
    st->jcc1 = x64_jcc_rel32(b, X64_CC_LE);
    x64_cmp_mi32(b, X64_RBP, CPU_OFF(irq), 0);
    st->has_jcc2 = 1;
    st->jcc2 = x64_jcc_rel32(b, X64_CC_NE);
    x64_jmp_to(b, ctx->loop_top);
    memcpy(st->snap_guest, ctx->loop_guest, sizeof st->snap_guest);
    memcpy(st->snap_dirty, ctx->loop_dirty, sizeof st->snap_dirty);
    memcpy(st->snap_vr_guest, ctx->loop_vr_guest, sizeof st->snap_vr_guest);
    memcpy(st->snap_vr_dirty, ctx->loop_vr_dirty, sizeof st->snap_vr_dirty);
    st->snap_xmm_is_fpr = ctx->loop_xmm_is_fpr;
    st->icount_done = 0;
    st->tgt_pc = ctx->start_pc;
    st->exit_why = X64_EXIT_BUDGET;
    ctx->loop_seen++;
    return 0;
}

/* --- CR field update helpers --- */
/* Updates c->cr[f] from 64-bit signed CR-value already in RAX. Uses RDX, RCX, RSI if so==1. */
static void emit_cr_store_rax(X64Ctx *ctx, int f) {
    X64Buf *b = &ctx->b;
    int32_t off = CPU_OFF(cr) + 8 * f;
    if (!ctx->so) {
        x64_mov_mr64(b, X64_RBP, off, X64_RAX);
        return;
    }
    x64_mov_ri64(b, X64_RDX, cr_make(0, 0, 1, 1)); /* EQ, SO=1 */
    x64_mov_ri64(b, X64_RCX, cr_make(1, 0, 0, 1)); /* LT, SO=1 */
    x64_mov_ri64(b, X64_RSI, cr_make(0, 1, 0, 1)); /* GT, SO=1 */
    x64_test_rr64(b, X64_RAX, X64_RAX);
    x64_cmovcc_rr64(b, X64_CC_L, X64_RDX, X64_RCX);
    x64_cmovcc_rr64(b, X64_CC_G, X64_RDX, X64_RSI);
    x64_mov_mr64(b, X64_RBP, off, X64_RDX);
}

/*
 * RAX holds a sign-carrying CR value (a 64-bit compare difference or a sign-extended Rc=1 result)
 * that was just stored to CR[f]. A bc translated with nothing emitted in between may test RAX
 * directly: LT <=> RAX<0, GT <=> RAX>0, EQ <=> RAX==0. Any emitted code invalidates the note.
 */
static void emit_cr_note_rax(X64Ctx *ctx, int f) {
    ctx->cr_rax_pos = ctx->b.p;
    ctx->cr_rax_f = f;
}

static void emit_cr0_from_r32(X64Ctx *ctx, int r32) {
    x64_movsxd_r64_r32(&ctx->b, X64_RAX, r32);
    emit_cr_store_rax(ctx, 0);
    emit_cr_note_rax(ctx, 0);
}

/* Sets EFLAGS bits (ZF/NZ/G/L) for bit (bi & 3) of CR[bi>>2] == expected. */
static int emit_test_cr_bit_cc(X64Buf *b, int bi, int expected) {
    int f = bi >> 2, sub = bi & 3;
    int32_t off = CPU_OFF(cr) + 8 * f;
    if (sub == 0) { /* LT: bit 62 */
        x64_mov_rm64(b, X64_RAX, X64_RBP, off);
        x64_shr_ri64(b, X64_RAX, 62);
        x64_test_ri32(b, X64_RAX, 1);
        return expected ? X64_CC_NZ : X64_CC_Z;
    } else if (sub == 1) { /* GT: (int64)V > 0 */
        x64_cmp_mi64(b, X64_RBP, off, 0);
        return expected ? X64_CC_G : X64_CC_LE;
    } else if (sub == 2) { /* EQ: (uint32)V == 0 */
        x64_cmp_mi32(b, X64_RBP, off, 0);
        return expected ? X64_CC_E : X64_CC_NE;
    } else { /* SO: (V >> 61 ^ V >> 63) & 1 */
        x64_mov_rm64(b, X64_RAX, X64_RBP, off);
        x64_mov_rr64(b, X64_RDX, X64_RAX);
        x64_shr_ri64(b, X64_RAX, 61);
        x64_shr_ri64(b, X64_RDX, 63);
        x64_xor_rr32(b, X64_RAX, X64_RDX);
        x64_test_ri32(b, X64_RAX, 1);
        return expected ? X64_CC_NZ : X64_CC_Z;
    }
}

/* Leaves CR bit (0 or 1) in RAX & 1; uses RDX if SO bit. */
static void emit_read_cr_bit_al(X64Buf *b, int bi) {
    int cc = emit_test_cr_bit_cc(b, bi, 1);
    x64_setcc_r8(b, cc, X64_RAX);
    x64_movzx_r32_r8(b, X64_RAX, X64_RAX);
}

/* Sets bit (bi & 3) of CR[bi>>2] to low bit of reg32 (`bit` in EAX, 0 or 1). Preserves other bits of field. */
static void emit_write_cr_bit_eax(X64Ctx *ctx, int bi) {
    X64Buf *b = &ctx->b;
    int f = bi >> 2, sub = bi & 3;
    int32_t off = CPU_OFF(cr) + 8 * f;
    /* Extract all 4 bits into EDI (bit 3=LT, 2=GT, 1=EQ, 0=SO), replace bit (3 - sub), pack with cr_make! */
    x64_mov_rr32(b, X64_R11, X64_RAX); /* save new bit in R11 */
    x64_mov_rm64(b, X64_RSI, X64_RBP, off);
    /* LT -> bit 3 */
    x64_mov_rr64(b, X64_RCX, X64_RSI);
    x64_shr_ri64(b, X64_RCX, 59);
    x64_and_ri32(b, X64_RCX, 8);
    /* GT -> bit 2 */
    x64_test_rr64(b, X64_RSI, X64_RSI);
    x64_setcc_r8(b, X64_CC_G, X64_RDX);
    x64_movzx_r32_r8(b, X64_RDX, X64_RDX);
    x64_shl_ri32(b, X64_RDX, 2);
    x64_or_rr32(b, X64_RCX, X64_RDX);
    /* EQ -> bit 1 */
    x64_test_rr32(b, X64_RSI, X64_RSI);
    x64_setcc_r8(b, X64_CC_Z, X64_RDX);
    x64_movzx_r32_r8(b, X64_RDX, X64_RDX);
    x64_shl_ri32(b, X64_RDX, 1);
    x64_or_rr32(b, X64_RCX, X64_RDX);
    /* SO -> bit 0 */
    x64_mov_rr64(b, X64_RDX, X64_RSI);
    x64_shr_ri64(b, X64_RSI, 61);
    x64_shr_ri64(b, X64_RDX, 63);
    x64_xor_rr32(b, X64_RSI, X64_RDX);
    x64_and_ri32(b, X64_RSI, 1);
    x64_or_rr32(b, X64_RCX, X64_RSI);
    /* Replace nibble bit */
    x64_and_ri32(b, X64_RCX, ~(1 << (3 - sub)));
    x64_and_ri32(b, X64_R11, 1);
    if (3 - sub)
        x64_shl_ri32(b, X64_R11, (uint8_t)(3 - sub));
    x64_or_rr32(b, X64_RCX, X64_R11);
    /* Lookup precomputed crtab[16] stored in CPU struct! */
    x64_shl_ri32(b, X64_RCX, 3);
    x64_rex(b, 1, X64_RAX, X64_RCX, X64_RBP);
    x64_emit8(b, 0x8B);
    x64_modrm_sib(b, X64_RAX, X64_RBP, X64_RCX, 0, CPU_OFF(crtab));
    x64_mov_mr64(b, X64_RBP, off, X64_RAX);
}

/* --- Guest Load/Store Emission (Inline 4 KiB software TLB in userspace; direct guest-EA MOVBE in HVF) --- */
/* EA must already be zero-extended in X64_RDI (EDI). */
static int emit_guest_load(X64Ctx *ctx, int bytes, int sign_ext, int byte_rev, int is_fp, int dst_reg, int upd_reg) {
    X64Buf *b = &ctx->b;
    X64Stub *st = NULL;
    int fp_slot = -1, fp_xd = -1;
    if (is_fp)
        fp_xd = fpr_write_nodirty(ctx, dst_reg, &fp_slot);
    if (!hvf_mode || bytes > 1) {
        st = add_stub(ctx, STUB_SLOW_LD);
        if (!st)
            return -1;
        st->bytes = bytes;
        st->sign_ext = sign_ext;
        st->byte_rev = byte_rev;
        st->is_fp = is_fp;
        if (is_fp)
            st->fp_reg = dst_reg;
        else
            st->dst_reg = dst_reg;
        st->upd_reg = upd_reg;
    }

    if (bytes > 1) {
        x64_mov_rr32(b, X64_RAX, X64_RDI);
        x64_and_ri32(b, X64_RAX, 0xFFF);
        x64_cmp_ri32(b, X64_RAX, 4096 - bytes);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_A);
        st->has_jcc2 = !hvf_mode;
    }

    if (hvf_mode) {
        const uint8_t *before = b->p;
        if (!is_fp) {
            if (bytes == 1)
                x64_movzx_r32_m8(b, X64_RAX, X64_RDI, 0);
            else if (bytes == 2) {
                if (byte_rev)
                    x64_movzx_r32_m16(b, X64_RAX, X64_RDI, 0);
                else
                    x64_movbe_load16_m(b, X64_RAX, X64_RDI, 0);
            } else {
                if (byte_rev)
                    x64_mov_rm32(b, X64_RAX, X64_RDI, 0);
                else
                    x64_movbe_load32(b, X64_RAX, X64_RDI, 0);
            }
            record_mem_site(ctx, before, b->p, 1, bytes, sign_ext, byte_rev, 0, 0, 0);
            if (bytes == 2) {
                if (sign_ext)
                    x64_movsx_r32_r16(b, X64_RAX, X64_RAX);
                else
                    x64_movzx_r32_r16(b, X64_RAX, X64_RAX);
            }
            if (st)
                st->resume = b->p;
            int dreg = rc_write(ctx, dst_reg);
            x64_mov_rr32(b, dreg, X64_RAX);
        } else if (bytes == 8) {
            x64_movbe_load64_m(b, X64_RAX, X64_RDI, 0);
            record_mem_site(ctx, before, b->p, 1, 8, 0, 0, 1, dst_reg, 0);
            x64_movq_xr(b, fp_xd, X64_RAX);
            if (st)
                st->resume = b->p;
            ctx->vr_slot_dirty[fp_slot] = 1;
        } else {
            x64_movbe_load32(b, X64_RAX, X64_RDI, 0);
            record_mem_site(ctx, before, b->p, 1, 4, 0, 0, 1, dst_reg, 0);
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            x64_shl_ri32(b, X64_RCX, 1);
            x64_cmp_ri32(b, X64_RCX, (int32_t)0xFF000000u);
            size_t jinf_nan = x64_jcc_rel32(b, X64_CC_AE);
            x64_movd_xr(b, X64_XMM0, X64_RAX);
            x64_cvtss2sd_xx(b, fp_xd, X64_XMM0);
            size_t jdone = x64_jmp_rel32(b);
            x64_patch_rel32(b, jinf_nan, b->p);
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            x64_and_ri32(b, X64_RAX, 0x7FFFFF);
            x64_shl_ri64(b, X64_RAX, 29);
            x64_shr_ri32(b, X64_RCX, 31);
            x64_shl_ri64(b, X64_RCX, 63);
            x64_or_rr64(b, X64_RAX, X64_RCX);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0x7FF0000000000000));
            x64_or_rr64(b, X64_RAX, X64_RDX);
            x64_movq_xr(b, fp_xd, X64_RAX);
            x64_patch_rel32(b, jdone, b->p);
            if (st)
                st->resume = b->p;
            ctx->vr_slot_dirty[fp_slot] = 1;
        }
        if (upd_reg >= 0) {
            int ureg = rc_write(ctx, upd_reg);
            x64_mov_rr32(b, ureg, X64_RDI);
        }
        return 0;
    }

    x64_mov_rr32(b, X64_RDX, X64_RDI);
    x64_shr_ri32(b, X64_RDX, 12);
    x64_mov_rr64(b, X64_RSI, X64_RDX);
    x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
    x64_shl_ri32(b, X64_RDX, 4);
    x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(rd_gen));
    /* cmp [r12 + rdx + TLB_OFF(rd)], rsi */
    x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
    x64_emit8(b, 0x39);
    x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(rd));
    size_t miss = x64_jcc_rel32(b, X64_CC_NE);
    if (st->has_jcc2)
        st->jcc2 = miss;
    else
        st->jcc1 = miss;

    /* R11 = host delta */
    x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(rd) + 8);
    if (!is_fp) {
        if (bytes == 1)
            x64_movzx_r32_sib8(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
        else if (bytes == 2) {
            if (byte_rev) {
                if (sign_ext)
                    x64_movsx_r32_sib16(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
                else
                    x64_movzx_r32_sib16(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
            } else {
                if (sign_ext)
                    x64_movbe_load16s_sib(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
                else
                    x64_movbe_load16u_sib(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
            }
        } else {
            if (byte_rev)
                x64_mov_sib_rm32(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
            else
                x64_movbe_load32_sib(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
        }
        st->resume = b->p;
        int dreg = rc_write(ctx, dst_reg);
        x64_mov_rr32(b, dreg, X64_RAX);
    } else if (bytes == 8) {
        x64_movbe_load64_sib(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
        x64_movq_xr(b, fp_xd, X64_RAX);
        st->resume = b->p;
        ctx->vr_slot_dirty[fp_slot] = 1;
    } else {
        /* lfs: check exp == 0xff cleanly so Inf/SNaN preserve exact sgl2dbl payload */
        x64_movbe_load32_sib(b, X64_RAX, X64_R11, X64_RDI, 0, 0);
        x64_mov_rr32(b, X64_RCX, X64_RAX);
        x64_shl_ri32(b, X64_RCX, 1);
        x64_cmp_ri32(b, X64_RCX, (int32_t)0xFF000000u);
        size_t jinf_nan = x64_jcc_rel32(b, X64_CC_AE);
        x64_movd_xr(b, X64_XMM0, X64_RAX);
        x64_cvtss2sd_xx(b, fp_xd, X64_XMM0);
        size_t jdone = x64_jmp_rel32(b);
        x64_patch_rel32(b, jinf_nan, b->p);
        /* Bitwise sgl2dbl: sign << 63 | 0x7FF0000000000000 | ((w & 0x7FFFFF) << 29) */
        x64_mov_rr32(b, X64_RCX, X64_RAX);
        x64_and_ri32(b, X64_RAX, 0x7FFFFF);
        x64_shl_ri64(b, X64_RAX, 29);
        x64_shr_ri32(b, X64_RCX, 31);
        x64_shl_ri64(b, X64_RCX, 63);
        x64_or_rr64(b, X64_RAX, X64_RCX);
        x64_mov_ri64(b, X64_RDX, UINT64_C(0x7FF0000000000000));
        x64_or_rr64(b, X64_RAX, X64_RDX);
        x64_movq_xr(b, fp_xd, X64_RAX);
        x64_patch_rel32(b, jdone, b->p);
        st->resume = b->p;
        ctx->vr_slot_dirty[fp_slot] = 1;
    }

    if (upd_reg >= 0) {
        int ureg = rc_write(ctx, upd_reg);
        x64_mov_rr32(b, ureg, X64_RDI);
    }
    return 0;
}

/* EA in X64_RDI (zero-extended 32-bit); value in X64_RCX (32 or 64-bit). */
static int emit_guest_store(X64Ctx *ctx, int bytes, int byte_rev, int is_fp, int upd_reg) {
    X64Buf *b = &ctx->b;
    X64Stub *st = NULL;
    if (!hvf_mode || bytes > 1) {
        st = add_stub(ctx, STUB_SLOW_ST);
        if (!st)
            return -1;
        st->bytes = bytes;
        st->byte_rev = byte_rev;
        st->is_fp = is_fp;
        st->upd_reg = upd_reg;
    }

    if (bytes > 1) {
        x64_mov_rr32(b, X64_RAX, X64_RDI);
        x64_and_ri32(b, X64_RAX, 0xFFF);
        x64_cmp_ri32(b, X64_RAX, 4096 - bytes);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_A);
        st->has_jcc2 = !hvf_mode;
    }

    if (hvf_mode) {
        const uint8_t *before = b->p;
        if (bytes == 1)
            x64_mov_mr8(b, X64_RDI, 0, X64_RCX);
        else if (bytes == 2) {
            if (byte_rev)
                x64_mov_mr16(b, X64_RDI, 0, X64_RCX);
            else
                x64_movbe_store16_m(b, X64_RDI, 0, X64_RCX, X64_RAX);
        } else if (bytes == 4) {
            if (byte_rev)
                x64_mov_mr32(b, X64_RDI, 0, X64_RCX);
            else
                x64_movbe_store32_m(b, X64_RDI, 0, X64_RCX, X64_RAX);
        } else {
            x64_movbe_store64_m(b, X64_RDI, 0, X64_RCX, X64_RAX);
        }
        record_mem_site(ctx, before, b->p, 0, bytes, 0, byte_rev, is_fp, 0, 0);
        if (st)
            st->resume = b->p;
        if (upd_reg >= 0) {
            int ureg = rc_write(ctx, upd_reg);
            x64_mov_rr32(b, ureg, X64_RDI);
        }
        return 0;
    }

    x64_mov_rr32(b, X64_RDX, X64_RDI);
    x64_shr_ri32(b, X64_RDX, 12);
    x64_mov_rr64(b, X64_RSI, X64_RDX);
    x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
    x64_shl_ri32(b, X64_RDX, 4);
    x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(wr_gen));
    x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
    x64_emit8(b, 0x39);
    x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(wr));
    size_t miss = x64_jcc_rel32(b, X64_CC_NE);
    if (st->has_jcc2)
        st->jcc2 = miss;
    else
        st->jcc1 = miss;

    x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(wr) + 8);
    if (bytes == 1)
        x64_mov_sib_mr8(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
    else if (bytes == 2) {
        if (byte_rev)
            x64_mov_sib_mr16(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
        else
            x64_movbe_store16_sib(b, X64_R11, X64_RDI, 0, 0, X64_RCX, X64_RAX);
    } else if (bytes == 4) {
        if (byte_rev)
            x64_mov_sib_mr32(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
        else
            x64_movbe_store32_sib(b, X64_R11, X64_RDI, 0, 0, X64_RCX, X64_RAX);
    } else {
        x64_movbe_store64_sib(b, X64_R11, X64_RDI, 0, 0, X64_RCX, X64_RAX);
    }
    st->resume = b->p;

    if (upd_reg >= 0) {
        int ureg = rc_write(ctx, upd_reg);
        x64_mov_rr32(b, ureg, X64_RDI);
    }
    return 0;
}

/* --- Emit queued cold stubs after main block --- */
static void emit_fp_rc1(X64Buf *b);
static void emit_fp_commit_rn_nonzero(X64Buf *b, int xd, int allow_fr);
static void emit_fp_arith_op(X64Buf *b, int sgl, int xo5, int xa, int xb, int xc);

static void emit_stubs(X64Ctx *ctx) {
    X64Buf *b = &ctx->b;
    for (int i = 0; i < ctx->nstubs; i++) {
        X64Stub *st = &ctx->stubs[i];
        if (st->kind == STUB_FP_ARITH_COLD) {
            uint32_t in = st->insn;
            int op = in >> 26, sgl = (op == 59), xo5 = (in >> 1) & 31, rc = in & 1;
            int is_fma = (xo5 >= 28 && xo5 <= 31), is_neg = (xo5 == 30 || xo5 == 31);
            int xa = st->fp_xa, xb = st->fp_xb, xc = st->fp_xc, xd = st->fp_xd;
            int addsub = (xo5 == 20 || xo5 == 21);
            int lo_exp = sgl ? (addsub ? 897 : 898) : (addsub ? 1 : 2);
            int hi_exp = sgl ? 1150 : 2046;
            size_t jf[16];
            int n_jf = 0;
            size_t jok_list[4];
            int n_jok = 0;

            /* 1. Hot zero path (from hot XX==1 && RN==0 path): validate exact 0.0 -> jmp fp_hot_commit */
            x64_patch_rel32(b, st->fp_j_hot_zero, b->p);
            if (xo5 == 18) {
                x64_movq_rx(b, X64_RSI, xa);
                x64_shl_ri64(b, X64_RSI, 1);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
                x64_jmp_to(b, st->fp_hot_commit);
            } else if (xo5 == 25) {
                x64_movq_rx(b, X64_RSI, xa);
                x64_shl_ri64(b, X64_RSI, 1);
                size_t z1 = x64_jcc_rel32(b, X64_CC_Z);
                x64_movq_rx(b, X64_RSI, xc);
                x64_shl_ri64(b, X64_RSI, 1);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
                x64_patch_rel32(b, z1, b->p);
                x64_jmp_to(b, st->fp_hot_commit);
            } else if (is_fma) {
                x64_movq_rx(b, X64_RSI, xa);
                x64_shl_ri64(b, X64_RSI, 1);
                size_t z1 = x64_jcc_rel32(b, X64_CC_Z);
                x64_movq_rx(b, X64_RSI, xc);
                x64_shl_ri64(b, X64_RSI, 1);
                size_t z2 = x64_jcc_rel32(b, X64_CC_Z);
                x64_movq_rx(b, X64_RSI, xb);
                x64_shr_ri64(b, X64_RSI, 52);
                x64_and_ri32(b, X64_RSI, 0x7FF);
                x64_cmp_ri32(b, X64_RSI, sgl ? 947 : 109);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_B);
                x64_patch_rel32(b, z1, b->p);
                x64_patch_rel32(b, z2, b->p);
                x64_jmp_to(b, st->fp_hot_commit);
            } else {
                x64_jmp_to(b, st->fp_hot_commit);
            }

            /* 2. Cold FPSCR path (XX==0 || RN!=0; EAX holds fpscr & 0x02000003) */
            x64_patch_rel32(b, st->fp_j_cold_fpscr, b->p);
            x64_and_ri32(b, X64_RAX, 3);
            x64_ldmxcsr_sib(b, X64_R12, X64_RAX, 2, SHARED_OFF(mxcsr_rm));
            emit_fp_arith_op(b, sgl, xo5, xa, xb, xc);
            x64_stmxcsr_m(b, X64_RBP, CPU_OFF(jit_tmp));
            x64_test_rr32(b, X64_RAX, X64_RAX);
            size_t j_c_rn0 = x64_jcc_rel32(b, X64_CC_Z);
            x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
            x64_patch_rel32(b, j_c_rn0, b->p);

            if (sgl)
                x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
            x64_movq_rx(b, X64_RCX, X64_XMM0);
            x64_mov_rr64(b, X64_R11, X64_RCX);
            x64_shr_ri64(b, X64_R11, 63); /* pre-negation sign bit for FR under RN=2/3 */
            if (is_neg) {
                x64_mov_ri64(b, X64_RDX, UINT64_C(0x8000000000000000));
                x64_xor_rr64(b, X64_RCX, X64_RDX);
            }
            x64_mov_rr64(b, X64_RSI, X64_RCX);
            x64_shl_ri64(b, X64_RSI, 1);
            size_t j_cold_zero = x64_jcc_rel32(b, X64_CC_Z);
            x64_shr_ri64(b, X64_RSI, 53);
            x64_sub_ri32(b, X64_RSI, lo_exp);
            x64_cmp_ri32(b, X64_RSI, hi_exp - lo_exp);
            size_t j_cold_range = x64_jcc_rel32(b, X64_CC_A);
            size_t j_cold_ok = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_cold_zero, b->p);
            if (xo5 == 18) {
                x64_movq_rx(b, X64_RSI, xa);
                x64_shl_ri64(b, X64_RSI, 1);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
            } else if (xo5 == 25) {
                x64_movq_rx(b, X64_RSI, xa);
                x64_shl_ri64(b, X64_RSI, 1);
                size_t z1 = x64_jcc_rel32(b, X64_CC_Z);
                x64_movq_rx(b, X64_RSI, xc);
                x64_shl_ri64(b, X64_RSI, 1);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
                x64_patch_rel32(b, z1, b->p);
            } else if (is_fma) {
                x64_movq_rx(b, X64_RSI, xa);
                x64_shl_ri64(b, X64_RSI, 1);
                size_t z1 = x64_jcc_rel32(b, X64_CC_Z);
                x64_movq_rx(b, X64_RSI, xc);
                x64_shl_ri64(b, X64_RSI, 1);
                size_t z2 = x64_jcc_rel32(b, X64_CC_Z);
                x64_movq_rx(b, X64_RSI, xb);
                x64_shr_ri64(b, X64_RSI, 52);
                x64_and_ri32(b, X64_RSI, 0x7FF);
                x64_cmp_ri32(b, X64_RSI, sgl ? 947 : 109);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_B);
                x64_patch_rel32(b, z1, b->p);
                x64_patch_rel32(b, z2, b->p);
            }

            x64_patch_rel32(b, j_cold_ok, b->p);
            x64_test_rr32(b, X64_RAX, X64_RAX);
            size_t j_rn_nz = x64_jcc_rel32(b, X64_CC_NZ);
            /* XX==0 && RN==0: latch XX|FX if PE set in jit_tmp, put post-neg RCX in XMM0, and reuse hot commit */
            x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x20);
            size_t j_exact = x64_jcc_rel32(b, X64_CC_Z);
            x64_or_mi32(b, X64_RBP, CPU_OFF(fpscr), (int32_t)0x82000000u);
            x64_patch_rel32(b, j_exact, b->p);
            if (is_neg)
                x64_movq_xr(b, X64_XMM0, X64_RCX);
            x64_jmp_to(b, st->fp_hot_commit);

            x64_patch_rel32(b, j_rn_nz, b->p);
            x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x1F);
            jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
            emit_fp_commit_rn_nonzero(b, xd, 1);
            if (rc)
                emit_fp_rc1(b);
            jok_list[n_jok++] = x64_jmp_rel32(b);

            if (sgl) {
                jf[n_jf++] = st->fp_j_hot_range;
                jf[n_jf++] = j_cold_range;
                if (st->fp_n_sgl_dbl > 0) {
                    for (uint8_t k = 0; k < st->fp_n_sgl_dbl; k++)
                        x64_patch_rel32(b, st->fp_j_sgl_dbl[k], b->p);
                    x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xFB); /* RN != 0 or any FP enable set -> helper */
                    jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
                    emit_fp_arith_op(b, 0, xo5, xa, xb, xc);
                    x64_movq_rx(b, X64_RDX, X64_XMM0);
                    if (is_neg) {
                        x64_mov_ri64(b, X64_RSI, UINT64_C(0x8000000000000000));
                        x64_xor_rr64(b, X64_RDX, X64_RSI);
                    }
                    x64_mov_rr32(b, X64_RSI, X64_RDX);
                    x64_and_ri32(b, X64_RSI, 0x1FFFFFFF);
                    jf[n_jf++] = x64_jcc_rel32(b, X64_CC_Z);
                    x64_cmp_ri32(b, X64_RSI, 0x10000000);
                    jf[n_jf++] = x64_jcc_rel32(b, X64_CC_E);
                    x64_mov_rr64(b, X64_RCX, X64_RDX);
                    x64_shr_ri64(b, X64_RCX, 52);
                    x64_and_ri32(b, X64_RCX, 0x7FF);
                    x64_sub_ri32(b, X64_RCX, 898);
                    x64_cmp_ri32(b, X64_RCX, 1150 - 898);
                    jf[n_jf++] = x64_jcc_rel32(b, X64_CC_A);
                    x64_movq_xr(b, X64_XMM0, X64_RDX);
                    x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM0);
                    x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
                    x64_movq_rx(b, X64_RCX, X64_XMM0);
                    x64_mov_rr64(b, X64_R11, X64_RCX);
                    x64_shr_ri64(b, X64_R11, 52);
                    x64_and_ri32(b, X64_R11, 0x7FF);
                    x64_cmp_ri32(b, X64_R11, 1150);
                    jf[n_jf++] = x64_jcc_rel32(b, X64_CC_A);
                    x64_mov_ri32(b, X64_R11, 0x00024000);
                    x64_mov_ri32(b, X64_RAX, 0x00028000);
                    x64_test_rr64(b, X64_RCX, X64_RCX);
                    x64_cmovcc_rr32(b, X64_CC_S, X64_R11, X64_RAX);
                    x64_cmp_ri32(b, X64_RSI, 0x10000000);
                    size_t j_sgl_no_fr = x64_jcc_rel32(b, X64_CC_B);
                    x64_or_ri32(b, X64_R11, 0x00040000);
                    x64_patch_rel32(b, j_sgl_no_fr, b->p);
                    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                    x64_test_ri32(b, X64_RAX, 0x02000000);
                    size_t j_sgl_xx1 = x64_jcc_rel32(b, X64_CC_NZ);
                    x64_or_ri32(b, X64_R11, (int32_t)0x82000000u);
                    x64_patch_rel32(b, j_sgl_xx1, b->p);
                    x64_and_ri32(b, X64_RAX, ~0x0007F000);
                    x64_or_rr32(b, X64_RAX, X64_R11);
                    x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
                    x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
                    x64_movq_xr(b, xd, X64_RCX);
                    if (rc)
                        emit_fp_rc1(b);
                    jok_list[n_jok++] = x64_jmp_rel32(b);
                }
            } else {
                x64_patch_rel32(b, st->fp_j_hot_range, b->p);
                x64_patch_rel32(b, j_cold_range, b->p);
                x64_mov_rr64(b, X64_RSI, X64_RCX);
                x64_shl_ri64(b, X64_RSI, 1);
                x64_mov_ri64(b, X64_RDX, UINT64_C(0xFFE0000000000000));
                x64_cmp_rr64(b, X64_RSI, X64_RDX);
                jf[n_jf++] = x64_jcc_rel32(b, X64_CC_A);
                size_t j_res_inf = x64_jcc_rel32(b, X64_CC_E);
                size_t j_commit_cls = 0;
                if (is_fma) {
                    x64_movq_rx(b, X64_RSI, xa);
                    x64_shl_ri64(b, X64_RSI, 1);
                    size_t j_za = x64_jcc_rel32(b, X64_CC_Z);
                    x64_movq_rx(b, X64_RSI, xc);
                    x64_shl_ri64(b, X64_RSI, 1);
                    jf[n_jf++] = x64_jcc_rel32(b, X64_CC_NZ);
                    x64_patch_rel32(b, j_za, b->p);
                    x64_mov_rr64(b, X64_RDX, X64_RCX);
                    x64_shr_ri64(b, X64_RDX, 52);
                    x64_and_ri32(b, X64_RDX, 0x7FF);
                    x64_mov_ri32(b, X64_RSI, 0x04000);
                    x64_mov_ri32(b, X64_R11, 0x08000);
                    x64_test_rr32(b, X64_RDX, X64_RDX);
                    size_t j_norm = x64_jcc_rel32(b, X64_CC_NZ);
                    x64_mov_ri32(b, X64_RSI, 0x14000);
                    x64_mov_ri32(b, X64_R11, 0x18000);
                    x64_patch_rel32(b, j_norm, b->p);
                    j_commit_cls = x64_jmp_rel32(b);
                } else {
                    jf[n_jf++] = x64_jmp_rel32(b);
                }
                x64_patch_rel32(b, j_res_inf, b->p);
                int src_xmms[3] = {xa, xb, xc};
                size_t j_inf_op[3];
                int n_inf_op = 0;
                for (int k = 0; k < 3; k++) {
                    if (src_xmms[k] < 0)
                        continue;
                    x64_movq_rx(b, X64_RSI, src_xmms[k]);
                    x64_shl_ri64(b, X64_RSI, 1);
                    x64_cmp_rr64(b, X64_RSI, X64_RDX);
                    j_inf_op[n_inf_op++] = x64_jcc_rel32(b, X64_CC_E);
                }
                jf[n_jf++] = x64_jmp_rel32(b);
                for (int k = 0; k < n_inf_op; k++)
                    x64_patch_rel32(b, j_inf_op[k], b->p);
                x64_mov_ri32(b, X64_RSI, 0x05000);
                x64_mov_ri32(b, X64_R11, 0x09000);
                if (is_fma)
                    x64_patch_rel32(b, j_commit_cls, b->p);
                x64_test_rr64(b, X64_RCX, X64_RCX);
                x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_and_ri32(b, X64_RAX, ~0x0007F000);
                x64_or_rr32(b, X64_RAX, X64_RSI);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
                x64_movq_xr(b, xd, X64_RCX);
                if (rc)
                    emit_fp_rc1(b);
                jok_list[n_jok++] = x64_jmp_rel32(b);
            }

            uint8_t *slow_bridge = b->p;
            if (st->fp_had_en_chk)
                x64_patch_rel32(b, st->jcc1, slow_bridge);
            for (int k = 0; k < n_jf; k++)
                x64_patch_rel32(b, jf[k], slow_bridge);
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            x64_mov_ri32(b, X64_RSI, st->insn);
            if (hvf_mode) {
                x64_mov_ri32(b, X64_R11, X64_VMCALL_FP_HELPER);
                x64_vmcall(b);
            } else {
                x64_mov_rr64(b, X64_RDI, X64_RBP);
                x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_fp_helper);
                x64_call_r64(b, X64_R11);
            }
            emit_reload_snapshot(b, st->snap_guest);
            emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            for (int k = 0; k < n_jok; k++)
                x64_patch_rel32(b, jok_list[k], b->p);
            x64_jmp_to(b, st->resume);
            continue;
        }
        x64_patch_rel32(b, st->jcc1, b->p);
        if (st->has_jcc2)
            x64_patch_rel32(b, st->jcc2, b->p);

        if (st->kind == STUB_SLOW_LD || st->kind == STUB_SLOW_ST) {
            int is_load = (st->kind == STUB_SLOW_LD);
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            if (st->upd_reg >= 0 || st->keep_rdi)
                x64_mov_mr32(b, X64_RBP, CPU_OFF(jit_tmp), X64_RDI);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), st->cur_pc);
            if (!is_load) {
                if (st->byte_rev) {
                    if (st->bytes == 4)
                        x64_bswap32(b, X64_RCX);
                    else if (st->bytes == 2)
                        x64_rol_ri16(b, X64_RCX, 8);
                }
                x64_mov_rr64(b, X64_R8, X64_RCX); /* arg5: val */
            }
            if (hvf_mode) {
                /* HVF VMCALL: RDI=ea, RSI=bytes, RDX=cur_pc, R8=val */
                x64_mov_ri32(b, X64_RSI, (uint32_t)st->bytes);
                x64_mov_ri32(b, X64_RDX, st->cur_pc);
                x64_mov_ri32(b, X64_R11, is_load ? X64_VMCALL_SLOW_LD : X64_VMCALL_SLOW_ST);
                x64_vmcall(b);
            } else {
                x64_mov_rr32(b, X64_RDX, X64_RDI);     /* arg3: ea */
                x64_mov_rr64(b, X64_RDI, X64_RBP);     /* arg1: CPU * */
                x64_mov_rr64(b, X64_RSI, X64_R12);     /* arg2: X64Tlb * */
                x64_mov_ri32(b, X64_RCX, (uint32_t)st->bytes); /* arg4: bytes */
                if (is_load)
                    x64_lea_rm64(b, X64_R8, X64_RBP, CPU_OFF(jit_link)); /* arg5: &c->jit_link */
                x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)(is_load ? (void *)x64_slow_ld : (void *)x64_slow_st));
                x64_call_r64(b, X64_R11);
            }
            x64_test_rr32(b, X64_RAX, X64_RAX);
            size_t jfault = x64_jcc_rel32(b, X64_CC_NZ);

            /* Success path: reload live cached GPRs, convert result if load, restore EDI if update, jump resume */
            emit_reload_snapshot(b, st->snap_guest);
            if (!is_load || !st->is_fp)
                emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            if (st->upd_reg >= 0 || st->keep_rdi)
                x64_mov_rm32(b, X64_RDI, X64_RBP, CPU_OFF(jit_tmp));
            if (is_load) {
                if (st->is_fp) {
                    if (st->bytes == 8) {
                        x64_mov_rm64(b, X64_RAX, X64_RBP, CPU_OFF(jit_link));
                        x64_mov_mr64(b, X64_RBP, CPU_OFF(fpr) + 8 * st->fp_reg, X64_RAX);
                        emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
                    } else {
                        x64_mov_rm32(b, X64_RDI, X64_RBP, CPU_OFF(jit_link));
                        if (hvf_mode) {
                            x64_mov_ri32(b, X64_R11, X64_VMCALL_SGL2DBL);
                            x64_vmcall(b);
                        } else {
                            x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)host_sgl2dbl);
                            x64_call_r64(b, X64_R11);
                        }
                        x64_mov_mr64(b, X64_RBP, CPU_OFF(fpr) + 8 * st->fp_reg, X64_RAX);
                        emit_reload_snapshot(b, st->snap_guest);
                        emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
                        if (st->upd_reg >= 0 || st->keep_rdi)
                            x64_mov_rm32(b, X64_RDI, X64_RBP, CPU_OFF(jit_tmp));
                    }
                } else {
                    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(jit_link));
                    if (st->byte_rev) {
                        if (st->bytes == 4)
                            x64_bswap32(b, X64_RAX);
                        else if (st->bytes == 2)
                            x64_rol_ri16(b, X64_RAX, 8);
                    }
                    if (st->bytes == 2 && st->sign_ext)
                        x64_movsx_r32_r16(b, X64_RAX, X64_RAX);
                }
            }
            x64_jmp_to(b, st->resume);

            /* Fault path: DSI already delivered by x64_slow_ld/st; instruction itself counted in icount */
            x64_patch_rel32(b, jfault, b->p);
            x64_mov_ri32(b, X64_RAX, st->icount_done + 1);
            x64_jmp_to(b, exit_fault_fn);
        } else if (st->kind == STUB_LINK_EXIT) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            emit_icount_add(b, st->icount_done);
            if (!nolink && (!ctx->ir || ((st->tgt_pc ^ ctx->start_pc) >> 12) == 0)) {
                while (((uintptr_t)b->p & 3u) != 3u)
                    x64_nop(b);
                uint8_t *disp_ptr = b->p + 1;
                size_t joff = x64_jmp_rel32(b);
                x64_patch_rel32(b, joff, b->p);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), st->tgt_pc);
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)disp_ptr);
                x64_mov_mr64(b, X64_RBP, CPU_OFF(jit_link), X64_RAX);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_LINK_MISS);
                x64_jmp_to(b, exit_common_fn);
            } else {
                x64_mov_ri32(b, X64_RAX, st->tgt_pc);
                emit_exit_l1_rax(b);
            }
        } else if (st->kind == STUB_SO_EXIT) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            emit_icount_add(b, st->icount_done);
            int why = st->exit_why ? st->exit_why : X64_EXIT_SO;
            if (why == X64_EXIT_BUDGET) {
                x64_mov_ri32(b, X64_RAX, st->tgt_pc);
                x64_jmp_to(b, exit_budget_fn);
            } else {
                if (why != X64_EXIT_FAULT)
                    x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), st->tgt_pc);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), why);
                x64_jmp_to(b, exit_common_fn);
            }
        } else if (st->kind == STUB_INTERP_EXIT) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            emit_icount_add(b, st->icount_done);
            x64_mov_ri32(b, X64_RAX, st->cur_pc);
            x64_jmp_to(b, exit_interp_fn);
        } else if (st->kind == STUB_FP_HELPER_SIDE) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            x64_mov_ri32(b, X64_RSI, st->insn);
            if (hvf_mode) {
                x64_mov_ri32(b, X64_R11, X64_VMCALL_FP_HELPER);
                x64_vmcall(b);
            } else {
                x64_mov_rr64(b, X64_RDI, X64_RBP);
                x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_fp_helper);
                x64_call_r64(b, X64_R11);
            }
            emit_reload_snapshot(b, st->snap_guest);
            emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            x64_jmp_to(b, st->resume);
        } else if (st->kind == STUB_FP_SGL_STORE_DENORM) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(jit_tmp), X64_RDI);
            if (hvf_mode) {
                x64_mov_rm64(b, X64_RDI, X64_RBP, CPU_OFF(fpr) + 8 * st->fp_reg);
                x64_mov_ri32(b, X64_R11, X64_VMCALL_DBL2SGL);
                x64_vmcall(b);
            } else {
                x64_mov_rr64(b, X64_RDI, X64_RBP);
                x64_mov_rm64(b, X64_RSI, X64_RBP, CPU_OFF(fpr) + 8 * st->fp_reg);
                x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)host_dbl2sgl);
                x64_call_r64(b, X64_R11);
            }
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            emit_reload_snapshot(b, st->snap_guest);
            emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            x64_mov_rm32(b, X64_RDI, X64_RBP, CPU_OFF(jit_tmp));
            x64_jmp_to(b, st->resume);
        } else if (st->kind == STUB_VEC_SLOW_LD || st->kind == STUB_VEC_SLOW_ST) {
            int is_load = (st->kind == STUB_VEC_SLOW_LD);
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            if (!is_load)
                x64_movdqa_mx(b, X64_RBP, VR_OFF(st->dst_reg), X64_XMM0);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), st->cur_pc);
            x64_mov_rr32(b, X64_RDX, X64_RDI);
            x64_mov_rr64(b, X64_RDI, X64_RBP);
            x64_mov_rr64(b, X64_RSI, X64_R12);
            x64_mov_ri32(b, X64_RCX, (uint32_t)st->dst_reg);
            x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)(is_load ? (void *)x64_slow_vec_ld : (void *)x64_slow_vec_st));
            x64_call_r64(b, X64_R11);
            x64_test_rr32(b, X64_RAX, X64_RAX);
            size_t jfault = x64_jcc_rel32(b, X64_CC_NZ);
            emit_reload_snapshot(b, st->snap_guest);
            emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            if (is_load)
                x64_movdqa_xm(b, X64_XMM0, X64_RBP, VR_OFF(st->dst_reg));
            x64_jmp_to(b, st->resume);
            x64_patch_rel32(b, jfault, b->p);
            x64_mov_ri32(b, X64_RAX, st->icount_done + 1);
            x64_jmp_to(b, exit_fault_fn);
        } else if (st->kind == STUB_SLOW_STWCX) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), st->cur_pc);
            x64_mov_rr32(b, X64_RDX, X64_RDI); /* arg3: ea */
            x64_mov_rr64(b, X64_RDI, X64_RBP); /* arg1: CPU * */
            x64_mov_rr64(b, X64_RSI, X64_R12); /* arg2: X64Tlb * */
            /* ECX already holds arg4: rs */
            x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_slow_stwcx);
            x64_call_r64(b, X64_R11);
            x64_cmp_ri32(b, X64_RAX, 0);
            size_t j_neg = x64_jcc_rel32(b, X64_CC_L);
            emit_reload_snapshot(b, st->snap_guest);
            emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            x64_jmp_to(b, st->resume);
            x64_patch_rel32(b, j_neg, b->p);
            x64_cmp_ri32(b, X64_RAX, -1);
            size_t j_misalign = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_ri32(b, X64_RAX, st->icount_done + 1);
            x64_jmp_to(b, exit_fault_fn);
            x64_patch_rel32(b, j_misalign, b->p);
            emit_icount_add(b, st->icount_done);
            x64_mov_ri32(b, X64_RAX, st->cur_pc);
            x64_jmp_to(b, exit_interp_fn);
        } else if (st->kind == STUB_VMX_HELPER) {
            emit_flush_snapshot(b, st->snap_guest, st->snap_dirty);
            emit_vr_flush_snapshot(b, st->snap_vr_guest, st->snap_vr_dirty, st->snap_xmm_is_fpr);
            x64_mov_ri32(b, X64_RSI, st->insn);
            if (hvf_mode) {
                x64_mov_ri32(b, X64_R11, X64_VMCALL_VMX_HELPER);
                x64_vmcall(b);
            } else {
                x64_mov_rr64(b, X64_RDI, X64_RBP);
                x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)pt_x64_jit_vmx_helper);
                x64_call_r64(b, X64_R11);
            }
            x64_test_rr32(b, X64_RAX, X64_RAX);
            size_t j_ill = x64_jcc_rel32(b, X64_CC_Z);
            emit_reload_snapshot(b, st->snap_guest);
            emit_vr_reload_snapshot(b, st->snap_vr_guest, st->snap_xmm_is_fpr);
            x64_jmp_to(b, st->resume);
            x64_patch_rel32(b, j_ill, b->p);
            emit_icount_add(b, st->icount_done);
            x64_mov_ri32(b, X64_RAX, st->cur_pc);
            x64_jmp_to(b, exit_interp_fn);
        }
    }
}

static int is_supported_fp_insn(uint32_t in) {
    int op = in >> 26;
    int xo5 = (in >> 1) & 31;
    int xo = (in >> 1) & 0x3ff;
    if (op == 59)
        return xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 24 || xo5 == 25 || (xo5 >= 28 && xo5 <= 31);
    if (op == 63) {
        if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 23 || xo5 == 25 || xo5 == 26 || (xo5 >= 28 && xo5 <= 31))
            return 1;
        return xo == 0 || xo == 12 || xo == 14 || xo == 15 || xo == 32 || xo == 38 || xo == 40 || xo == 64 ||
               xo == 70 || xo == 72 || xo == 134 || xo == 136 || xo == 264 || xo == 583 || xo == 711;
    }
    return 0;
}

static void emit_call_fp_helper(X64Ctx *ctx, uint32_t in) {
    X64Buf *b = &ctx->b;
    rc_flush_all(ctx);
    x64_mov_ri32(b, X64_RSI, in);
    if (hvf_mode) {
        x64_mov_ri32(b, X64_R11, X64_VMCALL_FP_HELPER);
        x64_vmcall(b);
    } else {
        x64_mov_rr64(b, X64_RDI, X64_RBP);
        x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_fp_helper);
        x64_call_r64(b, X64_R11);
    }
    /* Reload live cached slots since R8-R10 and XMM6..XMM15 are caller-saved across C calls */
    for (int s = 0; s < 6; s++)
        if (ctx->slot_guest[s] >= 0)
            x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s]);
    emit_vr_reload_snapshot(b, ctx->vr_slot_guest, ctx->xmm_is_fpr);
    ctx->fp_enables_ok = 0;
}

static void emit_fp_settle_inline(X64Buf *b) {
    x64_movzx_r32_m16(b, X64_RAX, X64_RBP, CPU_OFF(fs_kind));
    x64_test_rr32(b, X64_RAX, X64_RAX);
    size_t j_skip = x64_jcc_rel32(b, X64_CC_Z);
    x64_call_to(b, fp_settle_fn);
    x64_patch_rel32(b, j_skip, b->p);
}

static void emit_fp_settle_fprf_inline(X64Buf *b) {
    x64_movzx_r32_m16(b, X64_RAX, X64_RBP, CPU_OFF(fs_kind));
    x64_test_rr32(b, X64_RAX, X64_RAX);
    size_t j_skip = x64_jcc_rel32(b, X64_CC_Z);
    x64_call_to(b, fp_settle_fprf_fn);
    x64_patch_rel32(b, j_skip, b->p);
}

static void emit_fp_rc1(X64Buf *b) {
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_shr_ri32(b, X64_RAX, 28);
    x64_shl_ri32(b, X64_RAX, 3);
    x64_rex(b, 1, X64_RAX, X64_RAX, X64_RBP);
    x64_emit8(b, 0x8B);
    x64_modrm_sib(b, X64_RAX, X64_RBP, X64_RAX, 0, CPU_OFF(crtab));
    x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8, X64_RAX);
}

/* Prepare host MXCSR: skip when XX==1 && RN==0; else load mxcsr_rm[RN] (clears PE and sets RC). */
static void emit_fp_prep_mxcsr(X64Buf *b) {
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_and_ri32(b, X64_RAX, 0x02000003);
    x64_cmp_ri32(b, X64_RAX, 0x02000000);
    size_t j_skip = x64_jcc_rel32(b, X64_CC_E);
    x64_and_ri32(b, X64_RAX, 3);
    x64_ldmxcsr_sib(b, X64_R12, X64_RAX, 2, SHARED_OFF(mxcsr_rm));
    x64_patch_rel32(b, j_skip, b->p);
}

/* Finish host MXCSR immediately after op: skip if XX==1 && RN==0; else save jit_tmp and restore RN=0. */
static void emit_fp_finish_mxcsr(X64Buf *b) {
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_and_ri32(b, X64_RAX, 0x02000003);
    x64_cmp_ri32(b, X64_RAX, 0x02000000);
    size_t j_skip = x64_jcc_rel32(b, X64_CC_E);
    x64_stmxcsr_m(b, X64_RBP, CPU_OFF(jit_tmp));
    x64_test_ri32(b, X64_RAX, 3);
    size_t j_rn0 = x64_jcc_rel32(b, X64_CC_Z);
    x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
    x64_patch_rel32(b, j_rn0, b->p);
    x64_patch_rel32(b, j_skip, b->p);
}

/* Commit direct RN != 0 FPSCR update (jit_tmp must have PE/exceptions, pre-neg sign in R11 bit 0, result in RCX). */
static void emit_fp_commit_rn_nonzero(X64Buf *b, int xd, int allow_fr) {
    x64_xor_rr32(b, X64_RDX, X64_RDX);
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x20);
    size_t j_ex = x64_jcc_rel32(b, X64_CC_Z);
    x64_or_ri32(b, X64_RDX, 0x00020000); /* FI */
    x64_test_ri32(b, X64_RAX, 0x02000000);
    size_t j_xx1 = x64_jcc_rel32(b, X64_CC_NZ);
    x64_or_ri32(b, X64_RDX, (int32_t)0x82000000u); /* FX | XX */
    x64_patch_rel32(b, j_xx1, b->p);
    if (allow_fr) {
        x64_mov_rr32(b, X64_RSI, X64_RAX);
        x64_and_ri32(b, X64_RSI, 3);
        x64_cmp_ri32(b, X64_RSI, 2);
        size_t j_nfr1 = x64_jcc_rel32(b, X64_CC_B);
        x64_and_ri32(b, X64_RSI, 1);
        x64_cmp_rr32(b, X64_RSI, X64_R11);
        size_t j_nfr2 = x64_jcc_rel32(b, X64_CC_NE);
        x64_or_ri32(b, X64_RDX, 0x00040000); /* FR */
        x64_patch_rel32(b, j_nfr1, b->p);
        x64_patch_rel32(b, j_nfr2, b->p);
    }
    x64_patch_rel32(b, j_ex, b->p);
    /* FPRF on post-negation RCX */
    x64_mov_rr64(b, X64_RSI, X64_RCX);
    x64_shl_ri64(b, X64_RSI, 1);
    size_t j_fz = x64_jcc_rel32(b, X64_CC_Z);
    x64_mov_ri32(b, X64_RSI, 0x04000);
    x64_mov_ri32(b, X64_R11, 0x08000);
    x64_test_rr64(b, X64_RCX, X64_RCX);
    x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
    size_t j_fzd = x64_jmp_rel32(b);
    x64_patch_rel32(b, j_fz, b->p);
    x64_mov_ri32(b, X64_RSI, 0x02000);
    x64_mov_ri32(b, X64_R11, 0x12000);
    x64_test_rr64(b, X64_RCX, X64_RCX);
    x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
    x64_patch_rel32(b, j_fzd, b->p);
    x64_and_ri32(b, X64_RAX, ~0x0007F000);
    x64_or_rr32(b, X64_RAX, X64_RDX);
    x64_or_rr32(b, X64_RAX, X64_RSI);
    x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
    x64_movq_xr(b, xd, X64_RCX);
}

static void emit_fp_mxcsr_latch_xx(X64Buf *b) {
    x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0x02000000);
    size_t j_xx1 = x64_jcc_rel32(b, X64_CC_NZ);
    x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x20);
    size_t j_exact = x64_jcc_rel32(b, X64_CC_Z);
    x64_or_mi32(b, X64_RBP, CPU_OFF(fpscr), (int32_t)0x82000000u);
    x64_patch_rel32(b, j_exact, b->p);
    x64_patch_rel32(b, j_xx1, b->p);
}

static void emit_fp_arith_op(X64Buf *b, int sgl, int xo5, int xa, int xb, int xc) {
    int use_b = (xb >= 0), use_c = (xc >= 0);
    if (sgl) {
        x64_cvtsd2ss_xx(b, X64_XMM0, xa);
        if (use_b)
            x64_cvtsd2ss_xx(b, X64_XMM1, xb);
        if (use_c)
            x64_cvtsd2ss_xx(b, X64_XMM2, xc);
        if (xo5 == 21)
            x64_addss_xx(b, X64_XMM0, X64_XMM1);
        else if (xo5 == 20)
            x64_subss_xx(b, X64_XMM0, X64_XMM1);
        else if (xo5 == 25)
            x64_mulss_xx(b, X64_XMM0, X64_XMM2);
        else if (xo5 == 18)
            x64_divss_xx(b, X64_XMM0, X64_XMM1);
        else if (xo5 == 29 || xo5 == 31)
            x64_vfmadd213ss_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
        else
            x64_vfmsub213ss_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
    } else {
        if (b->has_fma3) {
            if (xo5 == 21)
                x64_vaddsd_xxx(b, X64_XMM0, xa, xb);
            else if (xo5 == 20)
                x64_vsubsd_xxx(b, X64_XMM0, xa, xb);
            else if (xo5 == 25)
                x64_vmulsd_xxx(b, X64_XMM0, xa, xc);
            else if (xo5 == 18)
                x64_vdivsd_xxx(b, X64_XMM0, xa, xb);
            else {
                x64_vmovsd_xxx(b, X64_XMM0, xa, xa);
                if (xo5 == 29 || xo5 == 31)
                    x64_vfmadd213sd_xxx(b, X64_XMM0, xc, xb);
                else
                    x64_vfmsub213sd_xxx(b, X64_XMM0, xc, xb);
            }
        } else {
            x64_movsd_xx(b, X64_XMM0, xa);
            if (use_b)
                x64_movsd_xx(b, X64_XMM1, xb);
            if (use_c)
                x64_movsd_xx(b, X64_XMM2, xc);
            if (xo5 == 21)
                x64_addsd_xx(b, X64_XMM0, X64_XMM1);
            else if (xo5 == 20)
                x64_subsd_xx(b, X64_XMM0, X64_XMM1);
            else if (xo5 == 25)
                x64_mulsd_xx(b, X64_XMM0, X64_XMM2);
            else if (xo5 == 18)
                x64_divsd_xx(b, X64_XMM0, X64_XMM1);
            else if (xo5 == 29 || xo5 == 31)
                x64_vfmadd213sd_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
            else
                x64_vfmsub213sd_xxx(b, X64_XMM0, X64_XMM2, X64_XMM1);
        }
    }
}

/* Classify upcoming instructions within the same page/block for lazy fs_kind elision:
 * 1 = guaranteed fast-path FP op that unconditionally overwrites FR|FI|FPRF (skip fs_x & fs_kind),
 * 2 = fctiw/fctiwz (inline 5-bit FPRF directly and clear fs_kind = 0 so fctiw skips settling),
 * 0 = default (record fs_x + fs_kind). */
static int fp_next_fs_mode(const X64Ctx *ctx, const uint8_t *page_host, int rem) {
    if (rem <= 1 || ctx->nstubs + 2 >= X64_MAX_STUBS)
        return 0;
    int max_ahead = rem - 1;
    if (max_ahead > 8)
        max_ahead = 8;
    for (int step = 1; step <= max_ahead; step++) {
        uint32_t npc = ctx->cur_pc + (uint32_t)step * 4u;
        if ((npc >> 12) != (ctx->cur_pc >> 12))
            return 0;
        uint32_t nin = x64_be32(page_host + (npc & 0xFFFu));
        int nop = nin >> 26;
        if (nop == 59) {
            int nxo5 = (nin >> 1) & 31;
            if (nxo5 == 18 || nxo5 == 20 || nxo5 == 21 || nxo5 == 24 || nxo5 == 25 ||
                (ctx->b.has_fma3 && nxo5 >= 28 && nxo5 <= 31))
                return 1;
            return 0;
        }
        if (nop == 63) {
            int nxo5 = (nin >> 1) & 31;
            int nxo = (nin >> 1) & 0x3FF;
            if (nxo5 == 18 || nxo5 == 20 || nxo5 == 21 || nxo5 == 25 || nxo5 == 26 ||
                (ctx->b.has_fma3 && nxo5 >= 28 && nxo5 <= 31) || nxo == 12)
                return 1;
            if (nxo == 14 || nxo == 15)
                return 2;
            if (!(nin & 1) && (nxo == 72 || nxo == 40 || nxo == 264 || nxo == 136 || nxo5 == 23))
                continue; /* pure FP move/fsel with Rc=0 does not inspect FPSCR */
            return 0;
        }
        /* Pure non-faulting, non-branching, non-FPSCR integer ALU/compare/rotate ops: keep scanning. */
        if (nop == 7 || nop == 8 || nop == 10 || nop == 11 || nop == 12 || nop == 13 || nop == 14 || nop == 15 ||
            nop == 20 || nop == 21 || nop == 23 || (nop >= 24 && nop <= 29))
            continue;
        if (nop == 31) {
            int nxo = (nin >> 1) & 0x3FF;
            switch (nxo) {
            case 0: case 8: case 10: case 11: case 24: case 26: case 28: case 32: case 40: case 60: case 75:
            case 104: case 124: case 136: case 138: case 200: case 202: case 232: case 234: case 235: case 266:
            case 284: case 316: case 412: case 444: case 476: case 536: case 792: case 824: case 922: case 954:
                continue;
            default:
                return 0;
            }
        }
        return 0;
    }
    return 0;
}

/* Emits fast SSE2/FMA3 double or single arithmetic (+,-,*,/,fmadd,fmsub,fnmadd,fnmsub)
 * when (fpscr & 0xF8) == 0 (enables=0; NI ignored per interp.c) across RN=0..3, XX=0/1, Rc=0/1.
 * Cold handlers (XX==0 || RN!=0, subnormal/overflow/Inf, sgl-with-double operands, slow VM-exit)
 * are emitted out-of-line in STUB_FP_ARITH_COLD to keep the hot loop compact and XMM-resident. */
static int emit_fp_arith_fast(X64Ctx *ctx, uint32_t in, const uint8_t *page_host, int rem) {
    X64Buf *b = &ctx->b;
    int op = in >> 26, sgl = (op == 59);
    int d = (in >> 21) & 31, a = (in >> 16) & 31, breg = (in >> 11) & 31, C = (in >> 6) & 31;
    int xo5 = (in >> 1) & 31, rc = in & 1;
    int is_fma = (xo5 >= 28 && xo5 <= 31);
    if (!is_fma && xo5 != 21 && xo5 != 20 && xo5 != 25 && xo5 != 18)
        return 0;
    if (is_fma && !b->has_fma3)
        return 0;

    int use_b = (xo5 != 25);
    int use_c = (xo5 == 25 || is_fma);
    int is_neg = (xo5 == 30 || xo5 == 31);
    int next_mode = fp_next_fs_mode(ctx, page_host, rem);

    int xa = fpr_read(ctx, a);
    int xb = use_b ? fpr_read(ctx, breg) : -1;
    int xc = use_c ? fpr_read(ctx, C) : -1;
    int d_slot = -1;
    int xd = fpr_write_nodirty(ctx, d, &d_slot);

    X64Stub *st = add_stub(ctx, STUB_FP_ARITH_COLD);
    if (!st)
        return -1;
    st->insn = in;
    st->fp_xa = (int8_t)xa;
    st->fp_xb = (int8_t)xb;
    st->fp_xc = (int8_t)xc;
    st->fp_xd = (int8_t)xd;
    st->fp_next_mode = (uint8_t)next_mode;

    int had_enables_check = !ctx->fp_enables_ok;
    st->fp_had_en_chk = (uint8_t)had_enables_check;
    if (had_enables_check) {
        x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xF8);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
        ctx->fp_enables_ok = 1;
    }

    int src_xmms[3] = {xa, xb, xc};
    uint8_t n_sgl_dbl = 0;
    for (int k = 0; sgl && k < 3; k++) {
        if (src_xmms[k] < 0)
            continue;
        x64_movq_rx(b, X64_RDX, src_xmms[k]);
        x64_mov_rr64(b, X64_RCX, X64_RDX);
        x64_shl_ri64(b, X64_RCX, 1);
        size_t jz = x64_jcc_rel32(b, X64_CC_Z);
        x64_test_ri32(b, X64_RDX, 0x1FFFFFFF);
        st->fp_j_sgl_dbl[n_sgl_dbl++] = x64_jcc_rel32(b, X64_CC_NZ);
        x64_shr_ri64(b, X64_RCX, 53);
        x64_sub_ri32(b, X64_RCX, 897);
        x64_cmp_ri32(b, X64_RCX, 1150 - 897);
        st->fp_j_sgl_dbl[n_sgl_dbl++] = x64_jcc_rel32(b, X64_CC_A);
        x64_patch_rel32(b, jz, b->p);
    }
    st->fp_n_sgl_dbl = n_sgl_dbl;

    /* Fast path for XX==1 && RN==0 (EAX==0x02000000); cold path out-of-line handles XX==0 || RN!=0. */
    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
    x64_and_ri32(b, X64_RAX, 0x02000003);
    x64_cmp_ri32(b, X64_RAX, 0x02000000);
    st->fp_j_cold_fpscr = x64_jcc_rel32(b, X64_CC_NE);

    emit_fp_arith_op(b, sgl, xo5, xa, xb, xc);
    if (sgl)
        x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
    if (is_neg)
        x64_xorpd_xm(b, X64_XMM0, X64_R12, SHARED_OFF(vmx) + (int32_t)offsetof(X64VmxConsts, sign64));
    x64_movq_rx(b, X64_RCX, X64_XMM0);

    int addsub = (xo5 == 20 || xo5 == 21);
    int lo_exp = sgl ? (addsub ? 897 : 898) : (addsub ? 1 : 2);
    int hi_exp = sgl ? 1150 : 2046;

    x64_mov_rr64(b, X64_RSI, X64_RCX);
    x64_shl_ri64(b, X64_RSI, 1);
    st->fp_j_hot_zero = x64_jcc_rel32(b, X64_CC_Z);
    x64_shr_ri64(b, X64_RSI, 53);
    x64_sub_ri32(b, X64_RSI, lo_exp);
    x64_cmp_ri32(b, X64_RSI, hi_exp - lo_exp);
    st->fp_j_hot_range = x64_jcc_rel32(b, X64_CC_A);

    st->fp_hot_commit = b->p;
    if (next_mode == 0) {
        x64_movsd_mx(b, X64_RBP, CPU_OFF(fs_x) + 0, xa);
        if (use_b)
            x64_movsd_mx(b, X64_RBP, CPU_OFF(fs_x) + 8, xb);
        if (use_c)
            x64_movsd_mx(b, X64_RBP, CPU_OFF(fs_x) + 16, xc);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), (uint32_t)((sgl ? 0x20 : 0) | xo5));
    } else if (next_mode == 2) {
        /* Next op is fctiw/fctiwz: inline 5-bit FPRF from RCX and clear fs_kind = 0 */
        x64_mov_rr64(b, X64_RSI, X64_RCX);
        x64_shl_ri64(b, X64_RSI, 1);
        size_t j_fz = x64_jcc_rel32(b, X64_CC_Z);
        x64_mov_ri32(b, X64_RSI, 0x04000);
        x64_mov_ri32(b, X64_RDX, 0x08000);
        x64_test_rr64(b, X64_RCX, X64_RCX);
        x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_RDX);
        size_t j_fzd = x64_jmp_rel32(b);
        x64_patch_rel32(b, j_fz, b->p);
        x64_mov_ri32(b, X64_RSI, 0x02000);
        x64_mov_ri32(b, X64_RDX, 0x12000);
        x64_test_rr64(b, X64_RCX, X64_RCX);
        x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_RDX);
        x64_patch_rel32(b, j_fzd, b->p);
        x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(fpscr));
        x64_and_ri32(b, X64_RDX, ~0x0001F000);
        x64_or_rr32(b, X64_RDX, X64_RSI);
        x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RDX);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
    }
    x64_movsd_xx(b, xd, X64_XMM0);
    if (rc)
        emit_fp_rc1(b);
    st->resume = b->p;
    ctx->vr_slot_dirty[d_slot] = 1;
    return 1;
}

/* Fast-path helpers shared by sc / rfi / mtmsr / mtsr / mtsrin / lswi / stswi */
static void emit_exit_ind_cur(X64Buf *b, int tgt_from_srr0, uint32_t imm_tgt) {
    if (tgt_from_srr0) {
        x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(spr) + 4 * SPR_SRR0);
        x64_and_ri32(b, X64_RAX, ~3);
    } else {
        x64_mov_ri32(b, X64_RAX, imm_tgt);
    }
    x64_mov_mr32(b, X64_RBP, CPU_OFF(pc), X64_RAX);
    x64_xor_rr32(b, X64_RDX, X64_RDX);
    x64_mov_mr64(b, X64_RBP, CPU_OFF(jit_link), X64_RDX);
    x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_IND);
    x64_jmp_to(b, exit_common_fn);
}

/* Consume the srsw_fn hit. A cleared NOFLUSH bit requests a one-shot flush of this
 * PCID. Restore the hint only after MOV CR3, and keep cur_cr3 in canonical form. */
static void emit_hvf_switch_slot(X64Buf *b) {
    x64_mov_cr3_r64(b, X64_RAX);
    if (hvf_invpcid && pt_x64_hvf_has_pcid()) {
        x64_test_rr64(b, X64_RAX, X64_RAX);
        size_t clean = x64_jcc_rel8(b, X64_CC_S, 0);
        x64_mov_ri64(b, X64_RDX, X64_CR3_NOFLUSH);
        x64_or_rr64(b, X64_RAX, X64_RDX);
        x64_mov_sib_mr64(b, X64_R12, X64_RCX, 3, SHARED_OFF(vs_cr3), X64_RAX);
        x64_patch_rel8(b, clean, b->p);
    }
    x64_mov_mr64(b, X64_R12, SHARED_OFF(cur_cr3), X64_RAX);
}

/* tgt_mode: 0 = imm_tgt, 1 = SRR0 & ~3, 2 = 0xC00 | (new_msr & MSR_IP ? 0xFFF00000 : 0).
 * EAX holds new_msr (already stored to c->msr); dirty cached state flushed and icount incremented. */
static void emit_switch_mmu_and_jump(X64Ctx *ctx, int tgt_mode, uint32_t imm_tgt) {
    X64Buf *b = &ctx->b;
    size_t j_miss[4];
    int n_miss = 0;

    if (hvf_mode) {
        if (tgt_mode == 2) {
            if (ctx->dr) {
                x64_mov_rm64(b, X64_RDX, X64_R12, SHARED_OFF(real_cr3));
                x64_mov_cr3_r64(b, X64_RDX);
                x64_mov_mr64(b, X64_R12, SHARED_OFF(cur_cr3), X64_RDX);
            }
        } else {
            x64_test_ri32(b, X64_RAX, MSR_DR);
            size_t j_dr0 = x64_jcc_rel32(b, X64_CC_Z);

            x64_mov_rr32(b, X64_RSI, X64_RAX);
            x64_shr_ri32(b, X64_RSI, 14);
            x64_and_ri32(b, X64_RSI, 1); /* target PR */
            size_t j_skip1 = 0, j_skip2 = 0;
            if (ctx->dr) {
                x64_cmp_ri32(b, X64_RSI, ctx->pr);
                j_skip1 = x64_jcc_rel32(b, X64_CC_NE);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
                x64_cmp_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
                j_skip2 = x64_jcc_rel32(b, X64_CC_E);
                x64_patch_rel32(b, j_skip1, b->p);
            }
            x64_call_to(b, srsw_fn);
            x64_test_rr64(b, X64_RAX, X64_RAX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_Z);
            x64_cmp_mr64(b, X64_R12, SHARED_OFF(cur_cr3), X64_RAX);
            size_t j_same_cr3 = x64_jcc_rel32(b, X64_CC_E);
            emit_hvf_switch_slot(b);
            x64_patch_rel32(b, j_same_cr3, b->p);
            x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
            x64_cmp_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            size_t j_sr_same = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
            x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_C);
            size_t j_skip_done = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_dr0, b->p);
            x64_mov_rm64(b, X64_RDX, X64_R12, SHARED_OFF(real_cr3));
            x64_cmp_mr64(b, X64_R12, SHARED_OFF(cur_cr3), X64_RDX);
            size_t j_real_same = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_cr3_r64(b, X64_RDX);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(cur_cr3), X64_RDX);
            x64_patch_rel32(b, j_real_same, b->p);
            x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
            x64_cmp_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            size_t j_real_sr_same = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
            x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_C);

            uint8_t *ready = b->p;
            if (ctx->dr)
                x64_patch_rel32(b, j_skip2, ready);
            x64_patch_rel32(b, j_sr_same, ready);
            x64_patch_rel32(b, j_skip_done, ready);
            x64_patch_rel32(b, j_real_sr_same, ready);
        }
    } else {
        if (tgt_mode == 2) {
            x64_mov_rm64(b, X64_RDX, X64_R12, SHARED_OFF(real_cr3));
            x64_test_rr64(b, X64_RDX, X64_RDX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(rd_gen), X64_RDX);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(wr_gen), X64_RDX);
        } else {
            x64_test_ri32(b, X64_RAX, MSR_DR);
            size_t j_dr0 = x64_jcc_rel32(b, X64_CC_Z);

            x64_mov_rr32(b, X64_RSI, X64_RAX);
            x64_shr_ri32(b, X64_RSI, 14);
            x64_and_ri32(b, X64_RSI, 1); /* target PR */
            size_t j_skip1 = 0, j_skip2 = 0, j_zero1 = 0;
            if (ctx->dr) {
                x64_cmp_mi64(b, X64_R12, SHARED_OFF(rd_gen), 0);
                j_zero1 = x64_jcc_rel32(b, X64_CC_E);
                x64_cmp_ri32(b, X64_RSI, ctx->pr);
                j_skip1 = x64_jcc_rel32(b, X64_CC_NE);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
                x64_cmp_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
                j_skip2 = x64_jcc_rel32(b, X64_CC_E);
                x64_patch_rel32(b, j_skip1, b->p);
                x64_patch_rel32(b, j_zero1, b->p);
            }
            x64_call_to(b, srsw_fn);
            x64_test_rr64(b, X64_RAX, X64_RAX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(rd_gen), X64_RAX);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(wr_gen), X64_RAX);
            x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
            x64_cmp_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            size_t j_sr_same = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
            x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_C);
            size_t j_skip_done = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_dr0, b->p);
            x64_mov_rm64(b, X64_RDX, X64_R12, SHARED_OFF(real_cr3));
            x64_test_rr64(b, X64_RDX, X64_RDX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(rd_gen), X64_RDX);
            x64_mov_mr64(b, X64_R12, SHARED_OFF(wr_gen), X64_RDX);
            x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
            x64_cmp_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            size_t j_real_sr_same = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
            x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
            j_miss[n_miss++] = x64_jcc_rel32(b, X64_CC_C);

            uint8_t *ready = b->p;
            if (ctx->dr)
                x64_patch_rel32(b, j_skip2, ready);
            x64_patch_rel32(b, j_sr_same, ready);
            x64_patch_rel32(b, j_real_sr_same, ready);
            x64_patch_rel32(b, j_skip_done, ready);
        }
    }

    x64_mov_rm32(b, X64_RCX, X64_RBP, CPU_OFF(msr));
    if (tgt_mode == 1) {
        x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(spr) + 4 * SPR_SRR0);
        x64_and_ri32(b, X64_RAX, ~3);
    } else if (tgt_mode == 2) {
        x64_mov_ri32(b, X64_RAX, 0xC00u);
        x64_mov_ri32(b, X64_RDX, 0xFFF00C00u);
        x64_test_ri32(b, X64_RCX, MSR_IP);
        x64_cmovcc_rr32(b, X64_CC_NZ, X64_RAX, X64_RDX);
    } else {
        x64_mov_ri32(b, X64_RAX, imm_tgt);
    }
    x64_jmp_to(b, jump_dyn_fn);

    if (n_miss > 0) {
        for (int k = 0; k < n_miss; k++)
            x64_patch_rel32(b, j_miss[k], b->p);
        if (tgt_mode == 2) {
            x64_mov_rm32(b, X64_RCX, X64_RBP, CPU_OFF(msr));
            x64_mov_ri32(b, X64_RAX, 0xC00u);
            x64_mov_ri32(b, X64_RDX, 0xFFF00C00u);
            x64_test_ri32(b, X64_RCX, MSR_IP);
            x64_cmovcc_rr32(b, X64_CC_NZ, X64_RAX, X64_RDX);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(pc), X64_RAX);
            x64_xor_rr32(b, X64_RDX, X64_RDX);
            x64_mov_mr64(b, X64_RBP, CPU_OFF(jit_link), X64_RDX);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_IND);
            x64_jmp_to(b, exit_common_fn);
        } else {
            emit_exit_ind_cur(b, tgt_mode == 1, imm_tgt);
        }
    }
}

static int emit_string_word_imm(X64Ctx *ctx, int is_load, int d, int a, int breg) {
    X64Buf *b = &ctx->b;
    int n = breg ? breg : 32;
    if (hvf_mode && ctx->n_mem_sites + 10 > 256)
        return -1;
    emit_ea_disp(ctx, a, 0);
    X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
    if (!st)
        return -1;
    x64_mov_rr32(b, X64_RAX, X64_RDI);
    x64_and_ri32(b, X64_RAX, 0xFFF);
    x64_cmp_ri32(b, X64_RAX, 4096 - n);
    st->jcc1 = x64_jcc_rel32(b, X64_CC_A);
    if (!hvf_mode) {
        x64_mov_rr32(b, X64_RDX, X64_RDI);
        x64_shr_ri32(b, X64_RDX, 12);
        x64_mov_rr64(b, X64_RSI, X64_RDX);
        x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
        x64_shl_ri32(b, X64_RDX, 4);
        x64_or_rm64(b, X64_RSI, X64_R12, is_load ? SHARED_OFF(rd_gen) : SHARED_OFF(wr_gen));
        x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
        x64_emit8(b, 0x39);
        x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, is_load ? TLB_OFF(rd) : TLB_OFF(wr));
        st->has_jcc2 = 1;
        st->jcc2 = x64_jcc_rel32(b, X64_CC_NE);
        x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, (is_load ? TLB_OFF(rd) : TLB_OFF(wr)) + 8);
    }

    for (int i = 0; i < n; i += 4) {
        int rem = n - i;
        if (rem > 4)
            rem = 4;
        int reg = (d + (i >> 2)) & 31;
        if (is_load) {
            if (rem == 4) {
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movbe_load32(b, X64_RAX, X64_RDI, i);
                    record_mem_site(ctx, before, b->p, 1, 4, 0, 0, 0, 0, 0);
                } else {
                    x64_movbe_load32_sib(b, X64_RAX, X64_R11, X64_RDI, 0, i);
                }
            } else if (rem == 2) {
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movbe_load16_m(b, X64_RAX, X64_RDI, i);
                    record_mem_site(ctx, before, b->p, 1, 2, 0, 0, 0, 0, 0);
                } else {
                    x64_movbe_load16u_sib(b, X64_RAX, X64_R11, X64_RDI, 0, i);
                }
                x64_movzx_r32_r16(b, X64_RAX, X64_RAX);
                x64_shl_ri32(b, X64_RAX, 16);
            } else if (rem == 1) {
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movzx_r32_m8(b, X64_RAX, X64_RDI, i);
                    record_mem_site(ctx, before, b->p, 1, 1, 0, 0, 0, 0, 0);
                } else {
                    x64_movzx_r32_sib8(b, X64_RAX, X64_R11, X64_RDI, 0, i);
                }
                x64_shl_ri32(b, X64_RAX, 24);
            } else {
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movbe_load16_m(b, X64_RAX, X64_RDI, i);
                    record_mem_site(ctx, before, b->p, 1, 2, 0, 0, 0, 0, 0);
                } else {
                    x64_movbe_load16u_sib(b, X64_RAX, X64_R11, X64_RDI, 0, i);
                }
                x64_movzx_r32_r16(b, X64_RSI, X64_RAX);
                x64_shl_ri32(b, X64_RSI, 16);
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movzx_r32_m8(b, X64_RAX, X64_RDI, i + 2);
                    record_mem_site(ctx, before, b->p, 1, 1, 0, 0, 0, 0, 0);
                } else {
                    x64_movzx_r32_sib8(b, X64_RAX, X64_R11, X64_RDI, 0, i + 2);
                }
                x64_shl_ri32(b, X64_RAX, 8);
                x64_or_rr32(b, X64_RAX, X64_RSI);
            }
            int rd = rc_write(ctx, reg);
            x64_mov_rr32(b, rd, X64_RAX);
        } else {
            int rs = rc_read(ctx, reg);
            if (rem == 4) {
                x64_mov_rr32(b, X64_RCX, rs);
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movbe_store32_m(b, X64_RDI, i, X64_RCX, X64_RAX);
                    record_mem_site(ctx, before, b->p, 0, 4, 0, 0, 0, 0, 0);
                } else {
                    x64_movbe_store32_sib(b, X64_R11, X64_RDI, 0, i, X64_RCX, X64_RAX);
                }
            } else if (rem == 2) {
                x64_mov_rr32(b, X64_RCX, rs);
                x64_shr_ri32(b, X64_RCX, 16);
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movbe_store16_m(b, X64_RDI, i, X64_RCX, X64_RAX);
                    record_mem_site(ctx, before, b->p, 0, 2, 0, 0, 0, 0, 0);
                } else {
                    x64_movbe_store16_sib(b, X64_R11, X64_RDI, 0, i, X64_RCX, X64_RAX);
                }
            } else if (rem == 1) {
                x64_mov_rr32(b, X64_RCX, rs);
                x64_shr_ri32(b, X64_RCX, 24);
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_mov_mr8(b, X64_RDI, i, X64_RCX);
                    record_mem_site(ctx, before, b->p, 0, 1, 0, 0, 0, 0, 0);
                } else {
                    x64_mov_sib_mr8(b, X64_R11, X64_RDI, 0, i, X64_RCX);
                }
            } else {
                x64_mov_rr32(b, X64_RCX, rs);
                x64_shr_ri32(b, X64_RCX, 16);
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_movbe_store16_m(b, X64_RDI, i, X64_RCX, X64_RAX);
                    record_mem_site(ctx, before, b->p, 0, 2, 0, 0, 0, 0, 0);
                } else {
                    x64_movbe_store16_sib(b, X64_R11, X64_RDI, 0, i, X64_RCX, X64_RAX);
                }
                x64_mov_rr32(b, X64_RCX, rs);
                x64_shr_ri32(b, X64_RCX, 8);
                if (hvf_mode) {
                    const uint8_t *before = b->p;
                    x64_mov_mr8(b, X64_RDI, i + 2, X64_RCX);
                    record_mem_site(ctx, before, b->p, 0, 1, 0, 0, 0, 0, 0);
                } else {
                    x64_mov_sib_mr8(b, X64_R11, X64_RDI, 0, i + 2, X64_RCX);
                }
            }
        }
    }
    ctx->insns++;
    return 0;
}

/* --- One Instruction Translator --- */
/* Returns: 0 = continue block, 1 = block ended cleanly, -1 = cannot translate here (stop before it). */
static int translate_one(X64Ctx *ctx, uint32_t in, const uint8_t *page_host, int remaining) {
    X64Buf *b = &ctx->b;
    uint32_t pc = ctx->cur_pc;
    int op = in >> 26, d = (in >> 21) & 31, a = (in >> 16) & 31, breg = (in >> 11) & 31, rc = in & 1;
    int32_t simm = (int16_t)in;
    uint32_t uimm = in & 0xffff;

    switch (op) {
    case 4:
        return vmx_translate_op4(ctx, in);
    case 7: { /* mulli */
        int ra = rc_read(ctx, a);
        int rd = rc_write(ctx, d);
        x64_imul_rri32(b, rd, ra, simm);
        ctx->insns++;
        return 0;
    }
    case 8: { /* subfic */
        int ra = rc_read(ctx, a);
        x64_mov_ri32(b, X64_RAX, (uint32_t)simm);
        x64_sub_rr32(b, X64_RAX, ra);
        x64_setcc_r8(b, X64_CC_NC, X64_RDX);
        x64_movzx_r32_r8(b, X64_RDX, X64_RDX);
        x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RDX);
        int rd = rc_write(ctx, d);
        x64_mov_rr32(b, rd, X64_RAX);
        ctx->insns++;
        return 0;
    }
    case 10: /* cmpli */
    case 11: /* cmpi */ {
        int f = d >> 2;
        int is_signed = (op == 11);
        int ra = rc_read(ctx, a);
        if (is_signed) {
            x64_movsxd_r64_r32(b, X64_RAX, ra);
            if (simm)
                x64_sub_ri64(b, X64_RAX, simm);
        } else {
            x64_mov_rr32(b, X64_RAX, ra);
            if (uimm)
                x64_sub_ri64(b, X64_RAX, (int32_t)uimm);
        }
        emit_cr_store_rax(ctx, f);
        emit_cr_note_rax(ctx, f);
        ctx->insns++;

        /* Try cmpi/cmpli + immediate bc fusion within same 4 KiB page */
        if (remaining >= 2 && ((pc + 4) & 0xFFFu) != 0) {
            uint32_t next_in = be32(page_host + ((pc + 4) & 0xFFFu));
            if ((next_in >> 26) == 16) {
                int bo = (next_in >> 21) & 31, bi = (next_in >> 16) & 31, lk = next_in & 1;
                if ((bo & 4) && !(bo & 16) && (bi >> 2) == f && (bi & 3) != 3) {
                    uint32_t bc_pc = pc + 4;
                    uint32_t tgt = ((next_in & 2) ? 0u : bc_pc) + (uint32_t)(int32_t)(int16_t)(next_in & 0xFFFCu);
                    if (lk)
                        x64_mov_mi32(b, X64_RBP, CPU_OFF(lr), bc_pc + 4);
                    ra = rc_read(ctx, a);
                    if (is_signed)
                        x64_cmp_ri32(b, ra, simm);
                    else
                        x64_cmp_ri32(b, ra, (int32_t)uimm);
                    int exp = (bo >> 3) & 1;
                    int sub = bi & 3;
                    int cc;
                    if (is_signed)
                        cc = sub == 0 ? (exp ? X64_CC_L : X64_CC_GE)
                           : sub == 1 ? (exp ? X64_CC_G : X64_CC_LE)
                                      : (exp ? X64_CC_E : X64_CC_NE);
                    else
                        cc = sub == 0 ? (exp ? X64_CC_B : X64_CC_AE)
                           : sub == 1 ? (exp ? X64_CC_A : X64_CC_BE)
                                      : (exp ? X64_CC_E : X64_CC_NE);
                    ctx->cur_pc = bc_pc;
                    ctx->insns++;
                    if (!lk && loop_backedge(ctx, tgt)) {
                        if (loop_can_backedge(ctx)) {
                            size_t j_skip = x64_jcc_rel32(b, cc ^ 1);
                            emit_loop_backedge(ctx, ctx->insns);
                            x64_patch_rel32(b, j_skip, b->p);
                            return 0;
                        }
                        loop_note(ctx);
                    }
                    X64Stub *st = add_stub(ctx, STUB_LINK_EXIT);
                    if (!st) {
                        /* Fallback without consuming bc if stub table is full */
                        ctx->insns--;
                        ctx->cur_pc = pc;
                        return 0;
                    }
                    st->tgt_pc = tgt;
                    st->jcc1 = x64_jcc_rel32(b, cc);
                    return 0;
                }
            }
        }
        return 0;
    }
    case 12: /* addic */
    case 13: /* addic. */ {
        int ra = rc_read(ctx, a);
        x64_mov_rr32(b, X64_RAX, ra);
        x64_add_ri32(b, X64_RAX, simm);
        x64_setcc_r8(b, X64_CC_C, X64_RDX);
        x64_movzx_r32_r8(b, X64_RDX, X64_RDX);
        x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RDX);
        int rd = rc_write(ctx, d);
        x64_mov_rr32(b, rd, X64_RAX);
        if (op == 13)
            emit_cr0_from_r32(ctx, rd);
        ctx->insns++;
        return 0;
    }
    case 14: /* addi */ {
        if (a == 0) {
            int rd = rc_write(ctx, d);
            x64_mov_ri32(b, rd, (uint32_t)simm);
        } else {
            int ra = rc_read(ctx, a);
            int rd = rc_write(ctx, d);
            emit_add_imm32(b, rd, ra, simm);
        }
        ctx->insns++;
        return 0;
    }
    case 15: /* addis */ {
        uint32_t val = uimm << 16;
        if (a == 0) {
            int rd = rc_write(ctx, d);
            x64_mov_ri32(b, rd, val);
        } else {
            int ra = rc_read(ctx, a);
            int rd = rc_write(ctx, d);
            emit_add_imm32(b, rd, ra, (int32_t)val);
        }
        ctx->insns++;
        return 0;
    }
    case 18: { /* b/ba/bl/bla */
        int32_t li = ((int32_t)(in << 6) >> 6) & ~3;
        uint32_t tgt = ((in & 2) ? 0u : pc) + (uint32_t)li;
        int lk = in & 1;
        if (!lk && tgt == pc)
            return -1; /* `b .` goes to interpreter idle/stand halt */
        if (lk)
            x64_mov_mi32(b, X64_RBP, CPU_OFF(lr), pc + 4);
        uint8_t *ras_host_imm = lk && !nolink ? emit_ras_push(ctx, pc + 4) : NULL;
        ctx->insns++;
        if (!lk && loop_backedge(ctx, tgt)) {
            if (emit_loop_backedge(ctx, ctx->insns) == 0)
                return 1;
            loop_note(ctx);
        }
        rc_flush_all(ctx);
        if (!ras_host_imm) {
            emit_exit_direct_or_link(ctx, tgt, ctx->insns);
            return 1;
        }
        emit_icount_add(b, ctx->insns);
        emit_link_site(ctx, tgt);
        uint8_t *return_site = emit_link_site(ctx, pc + 4);
        uint64_t guest_site = (uint64_t)((int64_t)(uintptr_t)return_site + jit_hv_delta);
        memcpy(ras_host_imm, &guest_site, sizeof guest_site);
        return 1;
    }
    case 16: { /* bc */
        int bo = d, bi = a, lk = in & 1;
        uint32_t tgt = ((in & 2) ? 0u : pc) + (uint32_t)(int32_t)(int16_t)(in & 0xFFFCu);
        int cr_in_rax = ctx->cr_rax_pos == b->p && ctx->cr_rax_f == (bi >> 2) && (bi & 3) != 3;
        if (lk)
            x64_mov_mi32(b, X64_RBP, CPU_OFF(lr), pc + 4);
        if ((bo & 20) == 20) {
            if (tgt == pc + 4) {
                ctx->insns++;
                return 0;
            }
            ctx->insns++;
            if (loop_backedge(ctx, tgt)) {
                if (emit_loop_backedge(ctx, ctx->insns) == 0)
                    return 1;
                loop_note(ctx);
            }
            rc_flush_all(ctx);
            emit_exit_direct_or_link(ctx, tgt, ctx->insns);
            return 1;
        }
        size_t j_not_ctr = 0, j_not_cr = 0;
        int has_ctr = !(bo & 4), has_cr = !(bo & 16);
        if (ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        if (has_ctr) {
            x64_sub_mi32(b, X64_RBP, CPU_OFF(ctr), 1);
            j_not_ctr = x64_jcc_rel32(b, ((bo >> 1) & 1) ? X64_CC_NZ : X64_CC_Z);
        }
        if (has_cr) {
            int cc_false;
            if (cr_in_rax) {
                int want = !((bo >> 3) & 1), sub = bi & 3;
                x64_test_rr64(b, X64_RAX, X64_RAX);
                cc_false = sub == 0 ? (want ? X64_CC_L : X64_CC_GE)
                         : sub == 1 ? (want ? X64_CC_G : X64_CC_LE)
                                    : (want ? X64_CC_E : X64_CC_NE);
            } else {
                cc_false = emit_test_cr_bit_cc(b, bi, !((bo >> 3) & 1));
            }
            j_not_cr = x64_jcc_rel32(b, cc_false);
        }
        ctx->insns++;
        int looped = 0;
        if (loop_backedge(ctx, tgt)) {
            looped = emit_loop_backedge(ctx, ctx->insns) == 0;
            if (!looped)
                loop_note(ctx);
        }
        if (!looped) {
            X64Stub *st = add_stub(ctx, STUB_LINK_EXIT);
            if (!st) {
                ctx->insns--;
                return -1;
            }
            st->tgt_pc = tgt;
            st->jcc1 = x64_jmp_rel32(b);
        }
        if (has_ctr)
            x64_patch_rel32(b, j_not_ctr, b->p);
        if (has_cr)
            x64_patch_rel32(b, j_not_cr, b->p);
        return 0;
    }
    case 17: { /* sc */
        if (ctx->sys != 2 || ctx->nstubs >= X64_MAX_STUBS)
            return -1;
        uint32_t poff = pc & 0xFFFu;
        if (poff < 12 || (x64_be32(page_host + poff - 12) == 0x3860000cu &&
                          x64_be32(page_host + poff - 8) == 0x38800001u &&
                          x64_be32(page_host + poff - 4) == 0x3800002eu))
            return -1;
        X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
        if (!st)
            return -1;
        x64_cmp_mi32(b, X64_RBP, CPU_OFF(icbi_n), 0);
        st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
        x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(msr));
        x64_test_ri32(b, X64_RDX, MSR_ILE);
        st->has_jcc2 = 1;
        st->jcc2 = x64_jcc_rel32(b, X64_CC_NZ);

        rc_flush_all(ctx);
        emit_ras_clear(b);
        emit_icount_add(b, ctx->insns + 1);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(reserve), 0);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(icbi_lea), 0);
        x64_mov_mi32(b, X64_RBP, CPU_OFF(spr) + 4 * SPR_SRR0, pc + 4);
        x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(msr));
        x64_mov_rr32(b, X64_RAX, X64_RDX);
        x64_and_ri32(b, X64_RAX, (int32_t)(0xFF77u | (ctx->has_vec ? MSR_VEC : 0u)));
        x64_mov_mr32(b, X64_RBP, CPU_OFF(spr) + 4 * SPR_SRR1, X64_RAX);
        x64_mov_rr32(b, X64_RAX, X64_RDX);
        x64_and_ri32(b, X64_RAX, (int32_t)(MSR_ME | MSR_IP));
        x64_mov_mr32(b, X64_RBP, CPU_OFF(msr), X64_RAX);
        emit_switch_mmu_and_jump(ctx, 2, 0);
        return 1;
    }
    case 19: {
        int xo = (in >> 1) & 0x3FF;
        int bo = d, bi = a, lk = in & 1;
        if (xo == 16 || xo == 528) { /* bclr / bcctr */
            int is_ctr = (xo == 528);
            /* Always latch target BEFORE modifying LR in bclrl */
            x64_mov_rm32(b, X64_RAX, X64_RBP, is_ctr ? CPU_OFF(ctr) : CPU_OFF(lr));
            x64_and_ri32(b, X64_RAX, ~3);
            if (!(bo & 4))
                x64_sub_mi32(b, X64_RBP, CPU_OFF(ctr), 1);
            size_t j_not_ctr = 0, j_not_cr = 0;
            int has_ctr = !(bo & 4), has_cr = !(bo & 16);
            if (has_ctr)
                j_not_ctr = x64_jcc_rel32(b, ((bo >> 1) & 1) ? X64_CC_NZ : X64_CC_Z);
            if (has_cr) {
                /* preserve RAX across emit_test_cr_bit_cc! Note emit_test_cr_bit_cc clobbers RAX/RDX! */
                x64_mov_mr32(b, X64_RBP, CPU_OFF(jit_tmp), X64_RAX);
                int cc_false = emit_test_cr_bit_cc(b, bi, !((bo >> 3) & 1));
                j_not_cr = x64_jcc_rel32(b, cc_false);
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(jit_tmp));
            }
            if (lk)
                x64_mov_mi32(b, X64_RBP, CPU_OFF(lr), pc + 4);
            ctx->insns++;
            if (!is_ctr && !lk && bo == 20 && !nolink) {
                rc_flush_all(ctx);
                emit_icount_add(b, ctx->insns);
                emit_ras_return(b);
                return 1;
            }
            if (has_ctr || has_cr) {
                uint8_t sg[6], sd[6];
                int8_t vsg[X64_VR_CACHE_SLOTS];
                uint8_t vsd[X64_VR_CACHE_SLOTS];
                rc_snapshot_take(ctx, sg, sd);
                vr_snapshot_take(ctx, vsg, vsd);
                emit_flush_snapshot(b, sg, sd);
                emit_vr_flush_snapshot(b, vsg, vsd, ctx->xmm_is_fpr);
                emit_exit_ind_rax(ctx, ctx->insns);
                uint8_t *fall = b->p;
                if (has_ctr)
                    x64_patch_rel32(b, j_not_ctr, fall);
                if (has_cr)
                    x64_patch_rel32(b, j_not_cr, fall);
                if (lk)
                    x64_mov_mi32(b, X64_RBP, CPU_OFF(lr), pc + 4);
                return 0;
            }
            rc_flush_all(ctx);
            emit_exit_ind_rax(ctx, ctx->insns);
            return 1;
        }
        if (xo == 0) { /* mcrf */
            x64_mov_rm64(b, X64_RAX, X64_RBP, CPU_OFF(cr) + 8 * (a >> 2));
            x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8 * (d >> 2), X64_RAX);
            ctx->insns++;
            return 0;
        }
        if (xo == 257 || xo == 449 || xo == 193 || xo == 225 || xo == 33 || xo == 289 || xo == 129 || xo == 417) {
            emit_read_cr_bit_al(b, a);
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            emit_read_cr_bit_al(b, breg);
            if (xo == 257)
                x64_and_rr32(b, X64_RAX, X64_RCX); /* crand */
            else if (xo == 449)
                x64_or_rr32(b, X64_RAX, X64_RCX); /* cror */
            else if (xo == 193)
                x64_xor_rr32(b, X64_RAX, X64_RCX); /* crxor */
            else if (xo == 225) {
                x64_and_rr32(b, X64_RAX, X64_RCX);
                x64_xor_ri32(b, X64_RAX, 1); /* crnand */
            } else if (xo == 33) {
                x64_or_rr32(b, X64_RAX, X64_RCX);
                x64_xor_ri32(b, X64_RAX, 1); /* crnor */
            } else if (xo == 289) {
                x64_xor_rr32(b, X64_RAX, X64_RCX);
                x64_xor_ri32(b, X64_RAX, 1); /* creqv */
            } else if (xo == 129) {
                x64_xor_ri32(b, X64_RAX, 1);
                x64_and_rr32(b, X64_RAX, X64_RCX); /* crandc */
            } else {
                x64_xor_ri32(b, X64_RAX, 1);
                x64_or_rr32(b, X64_RAX, X64_RCX); /* crorc */
            }
            emit_write_cr_bit_eax(ctx, d);
            ctx->insns++;
            return 0;
        }
        if (xo == 150) { /* isync */
            X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
            if (!st)
                return -1;
            x64_cmp_mi32(b, X64_RBP, CPU_OFF(icbi_n), 0);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
            x64_lfence(b);
            ctx->insns++;
            return 0;
        }
        if (xo == 50) { /* rfi */
            if (ctx->pr || ctx->sys < 1 || ctx->nstubs >= X64_MAX_STUBS)
                return -1;
            X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
            if (!st)
                return -1;
            uint32_t allow = MSR_EE | MSR_FP | MSR_ME | MSR_FE0 | MSR_FE1 | MSR_RI | MSR_IP | MSR_PMM |
                             MSR_IR | MSR_DR | MSR_PR | MSR_VEC;
            x64_cmp_mi32(b, X64_RBP, CPU_OFF(icbi_n), 0);
            size_t j_f1 = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(spr) + 4 * SPR_SRR1);
            x64_and_ri32(b, X64_RAX, (int32_t)(ctx->msr_mask & ~(uint32_t)MSR_POW));
            x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(msr));
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            x64_xor_rr32(b, X64_RCX, X64_RDX);
            x64_test_ri32(b, X64_RCX, (int32_t)~allow);
            size_t j_f2 = x64_jcc_rel32(b, X64_CC_NZ);
            x64_not_r32(b, X64_RDX);
            x64_and_rr32(b, X64_RDX, X64_RAX);
            x64_test_ri32(b, X64_RDX, MSR_EE);
            size_t j_no_ee = x64_jcc_rel32(b, X64_CC_Z);
            size_t j_f3 = 0;
            if (ctx->sys == 2) {
                x64_cmp_mi32(b, X64_RBP, CPU_OFF(pend_masked), 0);
                j_f3 = x64_jcc_rel32(b, X64_CC_NE);
            } else {
                j_f3 = x64_jmp_rel32(b);
            }
            size_t j_ok = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_f1, b->p);
            x64_patch_rel32(b, j_f2, b->p);
            x64_patch_rel32(b, j_f3, b->p);
            st->jcc1 = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_no_ee, b->p);
            x64_patch_rel32(b, j_ok, b->p);
            rc_flush_all(ctx);
            emit_ras_clear(b);
            emit_icount_add(b, ctx->insns + 1);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(reserve), 0);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(icbi_lea), 0);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(msr), X64_RAX);
            emit_switch_mmu_and_jump(ctx, 1, 0);
            return 1;
        }
        return -1; /* unknown */
    }
    case 20: { /* rlwimi */
        int sh = breg, mb = (in >> 6) & 31, me = (in >> 1) & 31;
        uint32_t m = ppc_mask(mb, me);
        int rs = rc_read(ctx, d);
        x64_mov_rr32(b, X64_RAX, rs);
        if (sh)
            x64_rol_ri32(b, X64_RAX, (uint8_t)sh);
        x64_and_ri32(b, X64_RAX, (int32_t)m);
        int ra = rc_rw(ctx, a);
        x64_and_ri32(b, ra, (int32_t)~m);
        x64_or_rr32(b, ra, X64_RAX);
        if (rc)
            emit_cr0_from_r32(ctx, ra);
        ctx->insns++;
        return 0;
    }
    case 21: { /* rlwinm */
        int sh = breg, mb = (in >> 6) & 31, me = (in >> 1) & 31;
        uint32_t m = ppc_mask(mb, me);
        int rs = rc_read(ctx, d);
        int ra = rc_write(ctx, a);
        if (ra != rs || (!sh && m == 0xFFFFFFFFu))
            x64_mov_rr32(b, ra, rs);
        if (sh)
            x64_rol_ri32(b, ra, (uint8_t)sh);
        if (m != 0xFFFFFFFFu)
            x64_and_ri32(b, ra, (int32_t)m);
        if (rc)
            emit_cr0_from_r32(ctx, ra);
        ctx->insns++;
        return 0;
    }
    case 23: { /* rlwnm */
        int mb = (in >> 6) & 31, me = (in >> 1) & 31;
        uint32_t m = ppc_mask(mb, me);
        int rs = rc_read(ctx, d);
        int rb = rc_read(ctx, breg);
        x64_mov_rr32(b, X64_RAX, rs);
        x64_mov_rr32(b, X64_RCX, rb);
        x64_rol_cl32(b, X64_RAX); /* x86 masks CL with 31 */
        if (m != 0xFFFFFFFFu)
            x64_and_ri32(b, X64_RAX, (int32_t)m);
        int ra = rc_write(ctx, a);
        x64_mov_rr32(b, ra, X64_RAX);
        if (rc)
            emit_cr0_from_r32(ctx, ra);
        ctx->insns++;
        return 0;
    }
    case 24: /* ori */
    case 25: /* oris */
    case 26: /* xori */
    case 27: /* xoris */
    case 28: /* andi. */
    case 29: /* andis. */ {
        uint32_t imm = (op & 1) ? (uimm << 16) : uimm;
        int rs = rc_read(ctx, d);
        int ra = rc_write(ctx, a);
        if (ra != rs || (op <= 27 && !imm))
            x64_mov_rr32(b, ra, rs);
        if (op <= 25) {
            if (imm)
                x64_or_ri32(b, ra, (int32_t)imm);
        } else if (op <= 27) {
            if (imm)
                x64_xor_ri32(b, ra, (int32_t)imm);
        } else {
            x64_and_ri32(b, ra, (int32_t)imm);
            emit_cr0_from_r32(ctx, ra);
        }
        ctx->insns++;
        return 0;
    }
    case 32:
    case 33: /* lwz/lwzu */
    case 34:
    case 35: /* lbz/lbzu */
    case 40:
    case 41: /* lhz/lhzu */
    case 42:
    case 43: /* lha/lhau */ {
        int upd = op & 1;
        int bytes = (op <= 33) ? 4 : (op <= 35) ? 1 : 2;
        int sx = (op >= 42);
        emit_ea_disp(ctx, a, simm);
        if (emit_guest_load(ctx, bytes, sx, 0, 0, d, upd ? a : -1))
            return -1;
        ctx->insns++;
        return 0;
    }
    case 36:
    case 37: /* stw/stwu */
    case 38:
    case 39: /* stb/stbu */
    case 44:
    case 45: /* sth/sthu */ {
        int upd = op & 1;
        int bytes = (op <= 37) ? 4 : (op <= 39) ? 1 : 2;
        int rs = rc_read(ctx, d);
        x64_mov_rr32(b, X64_RCX, rs);
        emit_ea_disp(ctx, a, simm);
        if (emit_guest_store(ctx, bytes, 0, 0, upd ? a : -1))
            return -1;
        ctx->insns++;
        return 0;
    }
    case 46: /* lmw */
    case 47: /* stmw */ {
        int nw = 32 - d;
        if (ctx->nstubs + nw > X64_MAX_STUBS || (hvf_mode && ctx->n_mem_sites + nw > 256))
            return -1;
        emit_ea_disp(ctx, a, simm);
        x64_mov_mr32(b, X64_RBP, CPU_OFF(jit_tmp), X64_RDI);
        for (int r = d; r < 32; r++) {
            if (r > d) {
                x64_mov_rm32(b, X64_RDI, X64_RBP, CPU_OFF(jit_tmp));
                x64_add_ri32(b, X64_RDI, (r - d) * 4);
            }
            if (op == 46) {
                if (emit_guest_load(ctx, 4, 0, 0, 0, r, -1))
                    return -1;
            } else {
                int rs = rc_read(ctx, r);
                x64_mov_rr32(b, X64_RCX, rs);
                if (emit_guest_store(ctx, 4, 0, 0, -1))
                    return -1;
            }
        }
        ctx->insns++;
        return 0;
    }
    case 48:
    case 49: /* lfs/lfsu */
    case 50:
    case 51: /* lfd/lfdu */ {
        if (emit_require_fp(ctx) < 0)
            return -1;
        int upd = op & 1;
        int bytes = (op >= 50) ? 8 : 4;
        emit_ea_disp(ctx, a, simm);
        if (emit_guest_load(ctx, bytes, 0, 0, 1, d, upd ? a : -1))
            return -1;
        ctx->insns++;
        return 0;
    }
    case 52:
    case 53: /* stfs/stfsu */
    case 54:
    case 55: /* stfd/stfdu */ {
        if (emit_require_fp(ctx) < 0)
            return -1;
        int upd = op & 1;
        emit_ea_disp(ctx, a, simm);
        if (op >= 54) {
            int xs = fpr_read(ctx, d);
            x64_movq_rx(b, X64_RCX, xs);
            if (emit_guest_store(ctx, 8, 0, 1, upd ? a : -1))
                return -1;
        } else {
            /* Bitwise dbl2sgl fast path for normal exponent > 896 or exact +-0.0 */
            int xs = fpr_read(ctx, d);
            X64Stub *st = add_stub(ctx, STUB_FP_SGL_STORE_DENORM);
            if (!st)
                return -1;
            st->fp_reg = d;
            x64_movq_rx(b, X64_RAX, xs);
            x64_mov_rr64(b, X64_RDX, X64_RAX);
            x64_shl_ri64(b, X64_RDX, 1);
            size_t jzero = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_rr64(b, X64_RDX, X64_RAX);
            x64_shr_ri64(b, X64_RDX, 52);
            x64_and_ri32(b, X64_RDX, 0x7FF);
            x64_cmp_ri32(b, X64_RDX, 896);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_LE);
            x64_patch_rel32(b, jzero, b->p);
            /* Fast slice: (b >> 62) << 30 | ((b >> 29) & 0x3FFFFFFF) */
            x64_mov_rr64(b, X64_RCX, X64_RAX);
            x64_shr_ri64(b, X64_RCX, 62);
            x64_shl_ri32(b, X64_RCX, 30);
            x64_shr_ri64(b, X64_RAX, 29);
            x64_and_ri32(b, X64_RAX, 0x3FFFFFFF);
            x64_or_rr32(b, X64_RCX, X64_RAX);
            st->resume = b->p;
            if (emit_guest_store(ctx, 4, 0, 1, upd ? a : -1))
                return -1;
        }
        ctx->insns++;
        return 0;
    }
    case 31: {
        int vmrc = vmx_translate_mem(ctx, in);
        if (vmrc <= 0)
            return vmrc;
        int xo = (in >> 1) & 0x3FF;
        int xo9 = (in >> 1) & 0x1FF;
        int oe = (in >> 10) & 1;

        /* Compares */
        if (xo == 0 || xo == 32) {
            int f = d >> 2;
            int is_signed = (xo == 0);
            int ra = rc_read(ctx, a);
            int rb = rc_read(ctx, breg);
            if (is_signed) {
                x64_movsxd_r64_r32(b, X64_RAX, ra);
                x64_movsxd_r64_r32(b, X64_RDX, rb);
                x64_sub_rr64(b, X64_RAX, X64_RDX);
            } else {
                x64_mov_rr32(b, X64_RAX, ra);
                x64_mov_rr32(b, X64_RDX, rb);
                x64_sub_rr64(b, X64_RAX, X64_RDX);
            }
            emit_cr_store_rax(ctx, f);
            emit_cr_note_rax(ctx, f);
            ctx->insns++;

            if (remaining >= 2 && ((pc + 4) & 0xFFFu) != 0) {
                uint32_t next_in = be32(page_host + ((pc + 4) & 0xFFFu));
                if ((next_in >> 26) == 16) {
                    int bo = (next_in >> 21) & 31, bi = (next_in >> 16) & 31, lk = next_in & 1;
                    if ((bo & 4) && !(bo & 16) && (bi >> 2) == f && (bi & 3) != 3) {
                        uint32_t bc_pc = pc + 4;
                        uint32_t tgt = ((next_in & 2) ? 0u : bc_pc) + (uint32_t)(int32_t)(int16_t)(next_in & 0xFFFCu);
                        if (lk)
                            x64_mov_mi32(b, X64_RBP, CPU_OFF(lr), bc_pc + 4);
                        ra = rc_read(ctx, a);
                        rb = rc_read(ctx, breg);
                        x64_cmp_rr32(b, ra, rb);
                        int exp = (bo >> 3) & 1;
                        int sub = bi & 3;
                        int cc;
                        if (is_signed)
                            cc = sub == 0 ? (exp ? X64_CC_L : X64_CC_GE)
                               : sub == 1 ? (exp ? X64_CC_G : X64_CC_LE)
                                          : (exp ? X64_CC_E : X64_CC_NE);
                        else
                            cc = sub == 0 ? (exp ? X64_CC_B : X64_CC_AE)
                               : sub == 1 ? (exp ? X64_CC_A : X64_CC_BE)
                                          : (exp ? X64_CC_E : X64_CC_NE);
                        ctx->cur_pc = bc_pc;
                        ctx->insns++;
                        if (loop_backedge(ctx, tgt)) {
                            if (loop_can_backedge(ctx)) {
                                size_t j_skip = x64_jcc_rel32(b, cc ^ 1);
                                emit_loop_backedge(ctx, ctx->insns);
                                x64_patch_rel32(b, j_skip, b->p);
                                return 0;
                            }
                            loop_note(ctx);
                        }
                        X64Stub *st = add_stub(ctx, STUB_LINK_EXIT);
                        if (!st) {
                            ctx->insns--;
                            ctx->cur_pc = pc;
                            return 0;
                        }
                        st->tgt_pc = tgt;
                        st->jcc1 = x64_jcc_rel32(b, cc);
                        return 0;
                    }
                }
            }
            return 0;
        }

        /* add / subf (no OE) and and / or / xor / mr: compute in place, no RAX staging */
        if (((xo9 == 266 || xo9 == 40) && !oe) || xo == 28 || xo == 444 || xo == 316) {
            int arith = (xo9 == 266 || xo9 == 40) && !oe;
            int s1 = rc_read(ctx, arith ? a : d);
            int s2 = rc_read(ctx, breg);
            int dst = rc_write(ctx, arith ? d : a);
            if (xo9 == 40 && arith) { /* subf: dst = s2 - s1 */
                if (dst == s2) {
                    x64_sub_rr32(b, dst, s1);
                } else if (dst == s1) {
                    x64_neg_r32(b, dst);
                    x64_add_rr32(b, dst, s2);
                } else {
                    x64_mov_rr32(b, dst, s2);
                    x64_sub_rr32(b, dst, s1);
                }
            } else if (s1 == s2 && xo9 != 266 && xo != 316) { /* and/or rA,rS,rS == mr */
                if (dst != s1)
                    x64_mov_rr32(b, dst, s1);
            } else if (xo9 == 266 && arith && dst != s1 && dst != s2) {
                x64_lea_sib32(b, dst, s1, s2, 0, 0);
            } else {
                int src = s2;
                if (dst != s1) {
                    if (dst == s2) {
                        src = s1; /* all four ops are commutative */
                    } else {
                        x64_mov_rr32(b, dst, s1);
                    }
                }
                if (xo9 == 266)
                    x64_add_rr32(b, dst, src);
                else if (xo == 28)
                    x64_and_rr32(b, dst, src);
                else if (xo == 444)
                    x64_or_rr32(b, dst, src);
                else
                    x64_xor_rr32(b, dst, src);
            }
            if (rc)
                emit_cr0_from_r32(ctx, dst);
            ctx->insns++;
            return 0;
        }

        /* XO arithmetic */
        if (xo9 == 266 || xo9 == 10 || xo9 == 138 || xo9 == 202 || xo9 == 234 ||
            xo9 == 40 || xo9 == 8 || xo9 == 136 || xo9 == 200 || xo9 == 232 ||
            xo9 == 104 || xo9 == 235 || (xo == 75) || (xo == 11) || xo9 == 491 || xo9 == 459) {
            int ra = rc_read(ctx, a);
            int rb = (xo9 == 202 || xo9 == 234 || xo9 == 200 || xo9 == 232 || xo9 == 104) ? 0 : rc_read(ctx, breg);
            int has_ca = (xo9 == 10 || xo9 == 138 || xo9 == 202 || xo9 == 234 ||
                          xo9 == 8 || xo9 == 136 || xo9 == 200 || xo9 == 232);

            if (xo9 == 266) { /* add */
                x64_mov_rr32(b, X64_RAX, ra);
                x64_add_rr32(b, X64_RAX, rb);
            } else if (xo9 == 10) { /* addc */
                x64_mov_rr32(b, X64_RAX, ra);
                x64_add_rr32(b, X64_RAX, rb);
                x64_setcc_r8(b, X64_CC_C, X64_RCX);
            } else if (xo9 == 138) { /* adde */
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_neg_r32(b, X64_RDX);
                x64_mov_rr32(b, X64_RAX, ra);
                x64_adc_rr32(b, X64_RAX, rb);
                x64_setcc_r8(b, X64_CC_C, X64_RCX);
            } else if (xo9 == 202) { /* addze */
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_neg_r32(b, X64_RDX);
                x64_mov_rr32(b, X64_RAX, ra);
                x64_adc_ri32(b, X64_RAX, 0);
                x64_setcc_r8(b, X64_CC_C, X64_RCX);
            } else if (xo9 == 234) { /* addme */
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_neg_r32(b, X64_RDX);
                x64_mov_rr32(b, X64_RAX, ra);
                x64_adc_ri32(b, X64_RAX, -1);
                x64_setcc_r8(b, X64_CC_C, X64_RCX);
            } else if (xo9 == 40) { /* subf: rb - ra */
                x64_mov_rr32(b, X64_RAX, rb);
                x64_sub_rr32(b, X64_RAX, ra);
            } else if (xo9 == 8) { /* subfc */
                x64_mov_rr32(b, X64_RAX, rb);
                x64_sub_rr32(b, X64_RAX, ra);
                x64_setcc_r8(b, X64_CC_NC, X64_RCX);
            } else if (xo9 == 136) { /* subfe */
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_xor_ri32(b, X64_RDX, 1);
                x64_neg_r32(b, X64_RDX);
                x64_mov_rr32(b, X64_RAX, rb);
                x64_sbb_rr32(b, X64_RAX, ra);
                x64_setcc_r8(b, X64_CC_NC, X64_RCX);
            } else if (xo9 == 200) { /* subfze */
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_xor_ri32(b, X64_RDX, 1);
                x64_neg_r32(b, X64_RDX);
                x64_mov_ri32(b, X64_RAX, 0); /* mov preserves CF = !CA into sbb */
                x64_sbb_rr32(b, X64_RAX, ra);
                x64_setcc_r8(b, X64_CC_NC, X64_RCX);
            } else if (xo9 == 232) { /* subfme */
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_xor_ri32(b, X64_RDX, 1);
                x64_neg_r32(b, X64_RDX);
                x64_mov_ri32(b, X64_RAX, 0xFFFFFFFFu);
                x64_sbb_rr32(b, X64_RAX, ra);
                x64_setcc_r8(b, X64_CC_NC, X64_RCX);
            } else if (xo9 == 104) { /* neg */
                x64_mov_rr32(b, X64_RAX, ra);
                x64_neg_r32(b, X64_RAX);
            } else if (xo9 == 235) { /* mullw */
                x64_movsxd_r64_r32(b, X64_RAX, ra);
                x64_movsxd_r64_r32(b, X64_RDX, rb);
                x64_imul_rr64(b, X64_RAX, X64_RDX);
                if (oe) {
                    x64_movsxd_r64_r32(b, X64_RDX, X64_RAX);
                    x64_cmp_rr64(b, X64_RAX, X64_RDX);
                    x64_setcc_r8(b, X64_CC_NE, X64_RDX);
                }
            } else if (xo == 75) { /* mulhw */
                x64_movsxd_r64_r32(b, X64_RAX, ra);
                x64_movsxd_r64_r32(b, X64_RDX, rb);
                x64_imul_rr64(b, X64_RAX, X64_RDX);
                x64_shr_ri64(b, X64_RAX, 32);
            } else if (xo == 11) { /* mulhwu */
                x64_mov_rr32(b, X64_RAX, ra);
                x64_mov_rr32(b, X64_RDX, rb);
                x64_imul_rr64(b, X64_RAX, X64_RDX);
                x64_shr_ri64(b, X64_RAX, 32);
            } else if (xo9 == 491) { /* divw */
                x64_mov_rr32(b, X64_RSI, rb);
                x64_mov_rr32(b, X64_RAX, ra);
                x64_xor_rr32(b, X64_R11, X64_R11); /* ov */
                x64_test_rr32(b, X64_RSI, X64_RSI);
                size_t jz = x64_jcc_rel32(b, X64_CC_Z);
                x64_cmp_ri32(b, X64_RSI, -1);
                size_t jn1 = x64_jcc_rel32(b, X64_CC_NE);
                x64_cmp_ri32(b, X64_RAX, (int32_t)0x80000000u);
                size_t jmin = x64_jcc_rel32(b, X64_CC_E);
                x64_patch_rel32(b, jn1, b->p);
                x64_cdq(b);
                x64_idiv_r32(b, X64_RSI);
                size_t jok = x64_jmp_rel32(b);
                x64_patch_rel32(b, jz, b->p);
                x64_xor_rr32(b, X64_RAX, X64_RAX);
                x64_patch_rel32(b, jmin, b->p);
                x64_mov_ri32(b, X64_R11, 1);
                x64_patch_rel32(b, jok, b->p);
            } else { /* divwu */
                x64_mov_rr32(b, X64_RSI, rb);
                x64_mov_rr32(b, X64_RAX, ra);
                x64_xor_rr32(b, X64_R11, X64_R11);
                x64_test_rr32(b, X64_RSI, X64_RSI);
                size_t jz = x64_jcc_rel32(b, X64_CC_Z);
                x64_xor_rr32(b, X64_RDX, X64_RDX);
                x64_div_r32(b, X64_RSI);
                size_t jok = x64_jmp_rel32(b);
                x64_patch_rel32(b, jz, b->p);
                x64_xor_rr32(b, X64_RAX, X64_RAX);
                x64_mov_ri32(b, X64_R11, 1);
                x64_patch_rel32(b, jok, b->p);
            }

            if (oe && xo9 != 235 && xo9 != 491 && xo9 != 459) {
                /* Must capture OF BEFORE mov_mr32 doesn't touch OF anyway, wait seto first */
                x64_setcc_r8(b, X64_CC_O, X64_R11);
            }
            if (has_ca) {
                x64_movzx_r32_r8(b, X64_RCX, X64_RCX);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RCX);
            }

            int rd = rc_write(ctx, d);
            x64_mov_rr32(b, rd, X64_RAX);

            if (oe) {
                if (xo9 == 235) {
                    x64_movzx_r32_r8(b, X64_RDX, X64_RDX);
                } else if (xo9 == 491 || xo9 == 459) {
                    x64_mov_rr32(b, X64_RDX, X64_R11);
                } else {
                    x64_movzx_r32_r8(b, X64_RDX, X64_R11);
                }
                x64_mov_mr32(b, X64_RBP, CPU_OFF(ov), X64_RDX);
                x64_or_mr32(b, X64_RBP, CPU_OFF(so), X64_RDX);
                if (!ctx->so) {
                    /* Must record cr0 using new SO bit if ov==1, and switch to SO=1 variant */
                    x64_test_rr32(b, X64_RDX, X64_RDX);
                    size_t j_no_so = x64_jcc_rel32(b, X64_CC_Z);
                    if (rc) {
                        /* New SO=1: compute cr_make(..., 1) */
                        x64_movsxd_r64_r32(b, X64_RAX, rd);
                        x64_mov_ri64(b, X64_RDX, cr_make(0, 0, 1, 1));
                        x64_mov_ri64(b, X64_RCX, cr_make(1, 0, 0, 1));
                        x64_mov_ri64(b, X64_RSI, cr_make(0, 1, 0, 1));
                        x64_test_rr64(b, X64_RAX, X64_RAX);
                        x64_cmovcc_rr64(b, X64_CC_L, X64_RDX, X64_RCX);
                        x64_cmovcc_rr64(b, X64_CC_G, X64_RDX, X64_RSI);
                        x64_mov_mr64(b, X64_RBP, CPU_OFF(cr), X64_RDX);
                    }
                    ctx->insns++;
                    X64Stub *sst = add_stub(ctx, STUB_SO_EXIT);
                    if (sst) {
                        sst->tgt_pc = pc + 4;
                        sst->jcc1 = x64_jmp_rel32(b);
                    }
                    x64_patch_rel32(b, j_no_so, b->p);
                    if (rc)
                        emit_cr0_from_r32(ctx, rd);
                    return 0;
                }
            }
            if (rc)
                emit_cr0_from_r32(ctx, rd);
            ctx->insns++;
            return 0;
        }

        /* Logical / Ext / Shift / Count leading zeros (target is rA) */
        if (xo == 28 || xo == 60 || xo == 444 || xo == 412 || xo == 316 || xo == 476 || xo == 124 ||
            xo == 284 || xo == 954 || xo == 922 || xo == 26 || xo == 24 || xo == 536 || xo == 792 || xo == 824) {
            int rs = rc_read(ctx, d);
            if (xo == 954) {
                x64_movsx_r32_r8(b, X64_RAX, rs);
            } else if (xo == 922) {
                x64_movsx_r32_r16(b, X64_RAX, rs);
            } else if (xo == 26) { /* cntlzw */
                x64_mov_ri32(b, X64_RCX, 32);
                x64_bsr_rr32(b, X64_RAX, rs);
                size_t jz = x64_jcc_rel32(b, X64_CC_Z);
                x64_xor_ri32(b, X64_RAX, 31);
                x64_mov_rr32(b, X64_RCX, X64_RAX);
                x64_patch_rel32(b, jz, b->p);
                x64_mov_rr32(b, X64_RAX, X64_RCX);
            } else if (xo == 824) { /* srawi */
                int n = breg;
                x64_mov_rr32(b, X64_RAX, rs);
                if (n == 0) {
                    x64_mov_mi32(b, X64_RBP, CPU_OFF(ca), 0);
                } else {
                    x64_mov_rr32(b, X64_RDX, X64_RAX);
                    x64_sar_ri32(b, X64_RAX, (uint8_t)n);
                    uint32_t lowmask = (1u << n) - 1u;
                    x64_test_ri32(b, X64_RDX, lowmask);
                    x64_setcc_r8(b, X64_CC_NZ, X64_RCX);
                    x64_movzx_r32_r8(b, X64_RCX, X64_RCX);
                    x64_shr_ri32(b, X64_RDX, 31);
                    x64_and_rr32(b, X64_RCX, X64_RDX);
                    x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RCX);
                }
            } else if (xo == 24 || xo == 536 || xo == 792) {
                int rb = rc_read(ctx, breg);
                x64_mov_rr32(b, X64_RAX, rs);
                x64_mov_rr32(b, X64_RCX, rb);
                x64_and_ri32(b, X64_RCX, 63);
                if (xo == 24) { /* slw */
                    x64_shl_cl64(b, X64_RAX);
                    /* EAX is naturally 0 if shift was 32..63! */
                } else if (xo == 536) { /* srw */
                    x64_shr_cl64(b, X64_RAX);
                } else { /* sraw */
                    x64_cmp_ri32(b, X64_RCX, 31);
                    size_t jgt = x64_jcc_rel32(b, X64_CC_A);
                    x64_mov_rr32(b, X64_RDX, X64_RAX);
                    x64_sar_cl32(b, X64_RAX);
                    x64_mov_ri32(b, X64_RSI, 1);
                    x64_shl_cl32(b, X64_RSI);
                    x64_sub_ri32(b, X64_RSI, 1);
                    x64_test_rr32(b, X64_RDX, X64_RSI);
                    x64_setcc_r8(b, X64_CC_NZ, X64_RCX);
                    x64_movzx_r32_r8(b, X64_RCX, X64_RCX);
                    x64_shr_ri32(b, X64_RDX, 31);
                    x64_and_rr32(b, X64_RCX, X64_RDX);
                    x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RCX);
                    size_t jend = x64_jmp_rel32(b);
                    x64_patch_rel32(b, jgt, b->p);
                    x64_sar_ri32(b, X64_RAX, 31);
                    x64_mov_rr32(b, X64_RCX, X64_RAX);
                    x64_and_ri32(b, X64_RCX, 1);
                    x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RCX);
                    x64_patch_rel32(b, jend, b->p);
                }
            } else {
                int rb = rc_read(ctx, breg);
                x64_mov_rr32(b, X64_RAX, rs);
                if (xo == 28)
                    x64_and_rr32(b, X64_RAX, rb);
                else if (xo == 60) {
                    x64_mov_rr32(b, X64_RDX, rb);
                    x64_not_r32(b, X64_RDX);
                    x64_and_rr32(b, X64_RAX, X64_RDX);
                } else if (xo == 444)
                    x64_or_rr32(b, X64_RAX, rb);
                else if (xo == 412) {
                    x64_mov_rr32(b, X64_RDX, rb);
                    x64_not_r32(b, X64_RDX);
                    x64_or_rr32(b, X64_RAX, X64_RDX);
                } else if (xo == 316)
                    x64_xor_rr32(b, X64_RAX, rb);
                else if (xo == 476) {
                    x64_and_rr32(b, X64_RAX, rb);
                    x64_not_r32(b, X64_RAX);
                } else if (xo == 124) {
                    x64_or_rr32(b, X64_RAX, rb);
                    x64_not_r32(b, X64_RAX);
                } else {
                    x64_xor_rr32(b, X64_RAX, rb);
                    x64_not_r32(b, X64_RAX);
                }
            }
            int ra_dst = rc_write(ctx, a);
            x64_mov_rr32(b, ra_dst, X64_RAX);
            if (rc)
                emit_cr0_from_r32(ctx, ra_dst);
            ctx->insns++;
            return 0;
        }

        /* mfcr */
        if (xo == 19) {
            x64_xor_rr32(b, X64_RDX, X64_RDX); /* accumulator in EDX */
            for (int f = 0; f < 8; f++) {
                int32_t off = CPU_OFF(cr) + 8 * f;
                x64_mov_rm64(b, X64_RSI, X64_RBP, off);
                /* bit 3: LT */
                x64_mov_rr64(b, X64_RAX, X64_RSI);
                x64_shr_ri64(b, X64_RAX, 59);
                x64_and_ri32(b, X64_RAX, 8);
                /* bit 2: GT */
                x64_test_rr64(b, X64_RSI, X64_RSI);
                x64_setcc_r8(b, X64_CC_G, X64_RCX);
                x64_movzx_r32_r8(b, X64_RCX, X64_RCX);
                x64_shl_ri32(b, X64_RCX, 2);
                x64_or_rr32(b, X64_RAX, X64_RCX);
                /* bit 1: EQ */
                x64_test_rr32(b, X64_RSI, X64_RSI);
                x64_setcc_r8(b, X64_CC_Z, X64_RCX);
                x64_movzx_r32_r8(b, X64_RCX, X64_RCX);
                x64_shl_ri32(b, X64_RCX, 1);
                x64_or_rr32(b, X64_RAX, X64_RCX);
                /* bit 0: SO */
                x64_mov_rr64(b, X64_RCX, X64_RSI);
                x64_shr_ri64(b, X64_RSI, 61);
                x64_shr_ri64(b, X64_RCX, 63);
                x64_xor_rr32(b, X64_RSI, X64_RCX);
                x64_and_ri32(b, X64_RSI, 1);
                x64_or_rr32(b, X64_RAX, X64_RSI);
                x64_shl_ri32(b, X64_RDX, 4);
                x64_or_rr32(b, X64_RDX, X64_RAX);
            }
            int rd = rc_write(ctx, d);
            x64_mov_rr32(b, rd, X64_RDX);
            ctx->insns++;
            return 0;
        }

        /* mtcrf */
        if (xo == 144) {
            int crm = (in >> 12) & 0xFF;
            int rs = rc_read(ctx, d);
            for (int f = 0; f < 8; f++) {
                if (crm & (0x80 >> f)) {
                    x64_mov_rr32(b, X64_RCX, rs);
                    int sh = 28 - 4 * f;
                    if (sh)
                        x64_shr_ri32(b, X64_RCX, (uint8_t)sh);
                    x64_and_ri32(b, X64_RCX, 15);
                    x64_shl_ri32(b, X64_RCX, 3);
                    x64_rex(b, 1, X64_RAX, X64_RCX, X64_RBP);
                    x64_emit8(b, 0x8B);
                    x64_modrm_sib(b, X64_RAX, X64_RBP, X64_RCX, 0, CPU_OFF(crtab));
                    x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8 * f, X64_RAX);
                }
            }
            ctx->insns++;
            return 0;
        }

        /* mfmsr */
        if (xo == 83) {
            if (ctx->pr)
                return -1;
            int rd = rc_write(ctx, d);
            x64_mov_rm32(b, rd, X64_RBP, CPU_OFF(msr));
            ctx->insns++;
            return 0;
        }

        /* mtmsr */
        if (xo == 146) {
            if (ctx->pr || ctx->nstubs >= X64_MAX_STUBS)
                return -1;
            int rs = rc_read(ctx, d);
            X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
            if (!st)
                return -1;
            uint8_t sg[6], sd[6];
            int8_t vsg[X64_VR_CACHE_SLOTS];
            uint8_t vsd[X64_VR_CACHE_SLOTS];
            rc_snapshot_take(ctx, sg, sd);
            vr_snapshot_take(ctx, vsg, vsd);
            uint32_t allow = MSR_EE | MSR_FP | MSR_ME | MSR_FE0 | MSR_FE1 | MSR_RI | MSR_IP | MSR_PMM |
                             MSR_IR | MSR_DR | MSR_PR | MSR_VEC | MSR_POW;
            x64_mov_rr32(b, X64_RAX, rs);
            x64_and_ri32(b, X64_RAX, (int32_t)ctx->msr_mask);
            x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(msr));
            x64_mov_rr32(b, X64_RCX, X64_RAX);
            x64_xor_rr32(b, X64_RCX, X64_RDX);
            x64_test_ri32(b, X64_RCX, (int32_t)~allow);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
            /* Fast IRQ/POW exit when MSR_POW is set or EE 0->1 has a pending masked IRQ (or sys != 2). */
            x64_test_ri32(b, X64_RAX, MSR_POW);
            size_t j_pow = x64_jcc_rel32(b, X64_CC_NZ);
            x64_not_r32(b, X64_RDX);
            x64_and_rr32(b, X64_RDX, X64_RAX);
            x64_test_ri32(b, X64_RDX, MSR_EE);
            size_t j_no_ee = x64_jcc_rel32(b, X64_CC_Z);
            size_t j_irq_exit = 0;
            if (ctx->sys == 2) {
                x64_cmp_mi32(b, X64_RBP, CPU_OFF(pend_masked), 0);
                j_irq_exit = x64_jcc_rel32(b, X64_CC_NE);
            } else {
                j_irq_exit = x64_jmp_rel32(b);
            }
            size_t j_ee_ok = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_pow, b->p);
            x64_patch_rel32(b, j_irq_exit, b->p);
            emit_flush_snapshot(b, sg, sd);
            emit_vr_flush_snapshot(b, vsg, vsd, ctx->xmm_is_fpr);
            emit_icount_add(b, ctx->insns + 1);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(msr), X64_RAX);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(irq), 1);
            x64_mov_ri32(b, X64_RAX, pc + 4);
            x64_jmp_to(b, exit_budget_fn);

            x64_patch_rel32(b, j_no_ee, b->p);
            x64_patch_rel32(b, j_ee_ok, b->p);
            x64_test_ri32(b, X64_RCX, ~(uint32_t)(MSR_EE | MSR_ME | MSR_RI | MSR_FP | MSR_VEC));
            size_t j_inline = x64_jcc_rel32(b, X64_CC_Z);

            /* Mode-switching mtmsr (preserves c->reserve). */
            emit_flush_snapshot(b, sg, sd);
            emit_vr_flush_snapshot(b, vsg, vsd, ctx->xmm_is_fpr);
            emit_icount_add(b, ctx->insns + 1);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(msr), X64_RAX);
            emit_switch_mmu_and_jump(ctx, 0, pc + 4);

            x64_patch_rel32(b, j_inline, b->p);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(msr), X64_RAX);
            ctx->fp_checked = 0;
            ctx->vec_checked = 0;
            ctx->insns++;
            return 0;
        }

        /* mtsr / mtsrin */
        if (xo == 210 || xo == 242) {
            if (ctx->pr)
                return -1;
            int rs = rc_read(ctx, d);
            int rb = (xo == 242) ? rc_read(ctx, breg) : -1;
            uint8_t sg[6], sd[6];
            int8_t vsg[X64_VR_CACHE_SLOTS];
            uint8_t vsd[X64_VR_CACHE_SLOTS];
            rc_snapshot_take(ctx, sg, sd);
            vr_snapshot_take(ctx, vsg, vsd);
            size_t j_same = 0;
            if (xo == 210) {
                int seg = a & 15;
                x64_cmp_mr32(b, X64_RBP, CPU_OFF(sr) + 4 * seg, rs);
                j_same = x64_jcc_rel32(b, X64_CC_E);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(sr) + 4 * seg, rs);
                x64_mov_ri32(b, X64_RDX, (uint32_t)seg);
            } else {
                x64_mov_rr32(b, X64_RDX, rb);
                x64_shr_ri32(b, X64_RDX, 28);
                x64_mov_sib_rm32(b, X64_RAX, X64_RBP, X64_RDX, 2, CPU_OFF(sr));
                x64_cmp_rr32(b, X64_RAX, rs);
                j_same = x64_jcc_rel32(b, X64_CC_E);
                x64_mov_sib_mr32(b, X64_RBP, X64_RDX, 2, CPU_OFF(sr), rs);
            }
            x64_add_mi32(b, X64_RBP, CPU_OFF(srgen), 1);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(icbi_lea), 0);
            if (!ctx->dr && !ctx->ir) {
                x64_patch_rel32(b, j_same, b->p);
                ctx->insns++;
                return 0;
            }
            size_t j_cold[5];
            int n_cold = 0;
            x64_cmp_ri32(b, X64_RDX, (int32_t)(pc >> 28));
            j_cold[n_cold++] = x64_jcc_rel32(b, X64_CC_E);
            if (!ctx->dr) {
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
                x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
                x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
                x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
                j_cold[n_cold++] = x64_jcc_rel32(b, X64_CC_C);
            } else if (hvf_mode) {
                x64_mov_ri32(b, X64_RSI, (uint32_t)ctx->pr);
                x64_call_to(b, srsw_fn);
                x64_test_rr64(b, X64_RAX, X64_RAX);
                j_cold[n_cold++] = x64_jcc_rel32(b, X64_CC_Z);
                emit_hvf_switch_slot(b);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
                x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
                x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
                x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
                j_cold[n_cold++] = x64_jcc_rel32(b, X64_CC_C);
            } else {
                x64_mov_ri32(b, X64_RSI, (uint32_t)ctx->pr);
                x64_call_to(b, srsw_fn);
                x64_test_rr64(b, X64_RAX, X64_RAX);
                j_cold[n_cold++] = x64_jcc_rel32(b, X64_CC_Z);
                x64_mov_mr64(b, X64_R12, SHARED_OFF(rd_gen), X64_RAX);
                x64_mov_mr64(b, X64_R12, SHARED_OFF(wr_gen), X64_RAX);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(srgen));
                x64_mov_mr32(b, X64_R12, SHARED_OFF(srgen_ok), X64_RDX);
                x64_mov_ri64(b, X64_RCX, UINT64_C(0x10000000000));
                x64_add_mr64(b, X64_R12, SHARED_OFF(l1_epoch), X64_RCX);
                j_cold[n_cold++] = x64_jcc_rel32(b, X64_CC_C);
            }
            size_t j_cont = x64_jmp_rel32(b);
            for (int k = 0; k < n_cold; k++)
                x64_patch_rel32(b, j_cold[k], b->p);
            emit_flush_snapshot(b, sg, sd);
            emit_vr_flush_snapshot(b, vsg, vsd, ctx->xmm_is_fpr);
            emit_icount_add(b, ctx->insns + 1);
            emit_exit_ind_cur(b, 0, pc + 4);
            x64_patch_rel32(b, j_same, b->p);
            x64_patch_rel32(b, j_cont, b->p);
            ctx->insns++;
            return 0;
        }

        /* mfsr / mfsrin */
        if (xo == 595 || xo == 659) {
            if (ctx->pr)
                return -1;
            if (xo == 595) {
                int rd = rc_write(ctx, d);
                x64_mov_rm32(b, rd, X64_RBP, CPU_OFF(sr) + 4 * (a & 15));
            } else {
                int rb = rc_read(ctx, breg);
                x64_mov_rr32(b, X64_RAX, rb);
                x64_shr_ri32(b, X64_RAX, 28);
                x64_shl_ri32(b, X64_RAX, 2);
                x64_rex(b, 0, X64_RAX, X64_RAX, X64_RBP);
                x64_emit8(b, 0x8B);
                x64_modrm_sib(b, X64_RAX, X64_RBP, X64_RAX, 0, CPU_OFF(sr));
                int rd = rc_write(ctx, d);
                x64_mov_rr32(b, rd, X64_RAX);
            }
            ctx->insns++;
            return 0;
        }

        /* icbi: skip 127/128 same-page hits when c->icbi_lea matches ((ea & ~0xFFF) | (dr << 1) | 1). */
        if (xo == 982) {
            if (ctx->nstubs >= X64_MAX_STUBS)
                return -1;
            emit_ea_idx(ctx, a, breg);
            X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
            if (!st)
                return -1;
            x64_and_ri32(b, X64_RDI, (int32_t)~0xFFFu);
            x64_or_ri32(b, X64_RDI, (ctx->dr ? 2 : 0) | 1);
            x64_cmp_mr32(b, X64_RBP, CPU_OFF(icbi_lea), X64_RDI);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
            ctx->insns++;
            return 0;
        }

        /* mftb (371) / mfspr (339) */
        if (xo == 339 || xo == 371) {
            int spr = a | (breg << 5);
            if (xo == 371) {
                if (spr != 268 && spr != 269)
                    return -1;
            } else if (ctx->pr && (spr & 16)) {
                return -1;
            }
            if (spr == 268 || spr == 269 || (spr == 22 && ctx->sys == 2 && !ctx->pr)) {
                if (ctx->sys == 2) {
                    if (ctx->nstubs >= X64_MAX_STUBS)
                        return -1;
                    X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
                    if (!st)
                        return -1;
                    x64_cmp_mi64(b, X64_R12, SHARED_OFF(tsc_to_mat_mul), 0);
                    st->jcc1 = x64_jcc_rel32(b, X64_CC_E);
                    if (spr == 22) {
                        x64_cmp_mi64(b, X64_RBP, CPU_OFF(tb_m), 0);
                        st->has_jcc2 = 1;
                        st->jcc2 = x64_jcc_rel32(b, X64_CC_E);
                    }
                    x64_rdtsc(b);
                    x64_shl_ri64(b, X64_RDX, 32);
                    x64_or_rr64(b, X64_RAX, X64_RDX);
                    x64_xor_rr32(b, X64_RSI, X64_RSI);
                    x64_sub_rm64(b, X64_RAX, X64_R12, SHARED_OFF(tsc_base));
                    x64_cmovcc_rr64(b, X64_CC_B, X64_RAX, X64_RSI);
                    x64_mul_rm64(b, X64_R12, SHARED_OFF(tsc_to_mat_mul));
                    x64_shrd_r64_imm(b, X64_RAX, X64_RDX, 32);
                    x64_add_rm64(b, X64_RAX, X64_R12, SHARED_OFF(mat_base));
                    x64_mul_rm64(b, X64_RBP, CPU_OFF(tb_m));
                    x64_shrd_r64_imm(b, X64_RAX, X64_RDX, 32);
                    x64_add_rm64(b, X64_RAX, X64_RBP, CPU_OFF(tb_a));
                    if (spr == 269) {
                        x64_shr_ri64(b, X64_RAX, 32);
                    } else if (spr == 22) {
                        x64_sub_rm64(b, X64_RAX, X64_RBP, CPU_OFF(dec_tbw));
                        x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(dec_w));
                        x64_sub_rr32(b, X64_RDX, X64_RAX);
                        x64_mov_rr32(b, X64_RAX, X64_RDX);
                    }
                    int rd = rc_write(ctx, d);
                    x64_mov_rr32(b, rd, X64_RAX);
                    ctx->insns++;
                    return 0;
                }
                rc_flush_all(ctx);
                x64_mov_ri32(b, X64_RSI, (uint32_t)spr);
                if (hvf_mode) {
                    x64_mov_ri32(b, X64_R11, X64_VMCALL_MFTB);
                    x64_vmcall(b);
                } else {
                    x64_mov_rr64(b, X64_RDI, X64_RBP);
                    x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_us_mftb);
                    x64_call_r64(b, X64_R11);
                }
                for (int s = 0; s < 6; s++)
                    if (ctx->slot_guest[s] >= 0)
                        x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s]);
                emit_vr_reload_snapshot(b, ctx->vr_slot_guest, ctx->xmm_is_fpr);
                int rd = rc_write(ctx, d);
                x64_mov_rr32(b, rd, X64_RAX);
                ctx->insns++;
                return 0;
            }
            if (spr == 8 || spr == 9) {
                int rd = rc_write(ctx, d);
                x64_mov_rm32(b, rd, X64_RBP, spr == 8 ? CPU_OFF(lr) : CPU_OFF(ctr));
                ctx->insns++;
                return 0;
            }
            if (spr == 1) {
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(so));
                x64_shl_ri32(b, X64_RAX, 31);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ov));
                x64_shl_ri32(b, X64_RDX, 30);
                x64_or_rr32(b, X64_RAX, X64_RDX);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(ca));
                x64_shl_ri32(b, X64_RDX, 29);
                x64_or_rr32(b, X64_RAX, X64_RDX);
                x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(xer_bc));
                x64_and_ri32(b, X64_RDX, ctx->target_7447a ? 0xFF7F : 0x7F);
                x64_or_rr32(b, X64_RAX, X64_RDX);
                int rd = rc_write(ctx, d);
                x64_mov_rr32(b, rd, X64_RAX);
                ctx->insns++;
                return 0;
            }
            if (spr == 18 || spr == 19 || spr == 25 || spr == 26 || spr == 27 ||
                (spr >= 272 && spr <= 275) || spr == 287 ||
                (spr >= 528 && spr <= 543) || spr == 1008 || spr == 1009 || spr == 1017 ||
                (ctx->has_vec && (spr == 256 || spr == 1014 || spr == 1023)) ||
                (ctx->is_7447a && ((spr >= 560 && spr <= 575) || spr == 1018))) {
                int rd = rc_write(ctx, d);
                x64_mov_rm32(b, rd, X64_RBP, CPU_OFF(spr) + 4 * spr);
                ctx->insns++;
                return 0;
            }
            return -1;
        }
        if (xo == 467) {
            int spr = a | (breg << 5);
            if (ctx->pr && (spr & 16))
                return -1;
            if (spr == 8 || spr == 9) {
                int rs = rc_read(ctx, d);
                x64_mov_mr32(b, X64_RBP, spr == 8 ? CPU_OFF(lr) : CPU_OFF(ctr), rs);
                ctx->insns++;
                return 0;
            }
            if (spr == 1) { /* mtxer */
                if (ctx->nstubs >= X64_MAX_STUBS)
                    return -1;
                int rs = rc_read(ctx, d);
                x64_mov_rr32(b, X64_RAX, rs);
                x64_shr_ri32(b, X64_RAX, 30);
                x64_and_ri32(b, X64_RAX, 1);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(ov), X64_RAX);
                x64_mov_rr32(b, X64_RAX, rs);
                x64_shr_ri32(b, X64_RAX, 29);
                x64_and_ri32(b, X64_RAX, 1);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(ca), X64_RAX);
                x64_mov_rr32(b, X64_RAX, rs);
                x64_and_ri32(b, X64_RAX, ctx->target_7447a ? 0xFF7F : 0x7F);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(xer_bc), X64_RAX);
                x64_mov_rr32(b, X64_RAX, rs);
                x64_shr_ri32(b, X64_RAX, 31);
                x64_cmp_ri32(b, X64_RAX, (int32_t)ctx->so);
                size_t j_same_so = x64_jcc_rel32(b, X64_CC_E);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(so), X64_RAX);
                ctx->insns++;
                X64Stub *sst = add_stub(ctx, STUB_SO_EXIT);
                sst->tgt_pc = pc + 4;
                sst->jcc1 = x64_jmp_rel32(b);
                x64_patch_rel32(b, j_same_so, b->p);
                return 0;
            }
            if (spr == 18 || spr == 19 || spr == 26 || spr == 27 ||
                (spr >= 272 && spr <= 275) || (ctx->has_vec && (spr == 256 || spr == 1014))) {
                int rs = rc_read(ctx, d);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(spr) + 4 * spr, rs);
                ctx->insns++;
                return 0;
            }
            if (spr == 22) { /* mtdec */
                if (ctx->nstubs >= X64_MAX_STUBS)
                    return -1;
                int rs = rc_read(ctx, d);
                x64_mov_rr32(b, X64_RSI, rs);
                rc_flush_all(ctx);
                if (hvf_mode) {
                    x64_mov_ri32(b, X64_R11, X64_VMCALL_MTDEC);
                    x64_vmcall(b);
                } else {
                    x64_mov_rr64(b, X64_RDI, X64_RBP);
                    x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_us_mtdec);
                    x64_call_r64(b, X64_R11);
                    for (int s = 0; s < 6; s++)
                        if (ctx->slot_guest[s] >= 0)
                            x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s]);
                    emit_vr_reload_snapshot(b, ctx->vr_slot_guest, ctx->xmm_is_fpr);
                }
                X64Stub *st = add_stub(ctx, STUB_SO_EXIT);
                if (!st)
                    return -1;
                st->icount_done = ctx->insns + 1;
                st->tgt_pc = pc + 4;
                st->exit_why = X64_EXIT_BUDGET;
                x64_cmp_mi32(b, X64_RBP, CPU_OFF(irq), 0);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
                ctx->insns++;
                return 0;
            }
            if (spr >= 536 && spr <= 543) { /* mtdbat0..3: targeted range invalidation */
                if (ctx->nstubs >= X64_MAX_STUBS)
                    return -1;
                int rs = rc_read(ctx, d);
                x64_mov_rr32(b, X64_RAX, rs);
                if (ctx->is_7447a && !(spr & 1)) {
                    x64_cmp_mi32(b, X64_RBP, CPU_OFF(xbsen), 0);
                    size_t j_xbsen = x64_jcc_rel32(b, X64_CC_NE);
                    x64_and_ri32(b, X64_RAX, (int32_t)~0x1e000u);
                    x64_patch_rel32(b, j_xbsen, b->p);
                }
                /* Fast inline no-op / inactive-BAT path: skip VMCALL when value is unchanged or BAT is invalid. */
                x64_cmp_mr32(b, X64_RBP, CPU_OFF(spr) + 4 * spr, X64_RAX);
                size_t j_same = x64_jcc_rel32(b, X64_CC_E);
                size_t j_inact = 0;
                if (spr & 1) {
                    x64_test_mi32(b, X64_RBP, CPU_OFF(spr) + 4 * (spr & ~1), 3);
                    j_inact = x64_jcc_rel32(b, X64_CC_Z);
                } else {
                    x64_mov_rm32(b, X64_RDX, X64_RBP, CPU_OFF(spr) + 4 * spr);
                    x64_or_rr32(b, X64_RDX, X64_RAX);
                    x64_test_ri32(b, X64_RDX, 3);
                    j_inact = x64_jcc_rel32(b, X64_CC_Z);
                }
                uint8_t sg[6], sd[6];
                int8_t vsg[X64_VR_CACHE_SLOTS];
                uint8_t vsd[X64_VR_CACHE_SLOTS];
                rc_snapshot_take(ctx, sg, sd);
                vr_snapshot_take(ctx, vsg, vsd);
                if (hvf_mode) {
                    x64_mov_ri32(b, X64_RDI, (uint32_t)spr);
                    x64_mov_rr32(b, X64_RSI, X64_RAX);
                    emit_flush_snapshot(b, sg, sd);
                    emit_vr_flush_snapshot(b, vsg, vsd, ctx->xmm_is_fpr);
                    x64_mov_ri32(b, X64_R11, X64_VMCALL_MTDBAT);
                    x64_vmcall(b);
                } else {
                    x64_mov_rr32(b, X64_RCX, X64_RAX);
                    emit_flush_snapshot(b, sg, sd);
                    emit_vr_flush_snapshot(b, vsg, vsd, ctx->xmm_is_fpr);
                    x64_mov_rr64(b, X64_RDI, X64_RBP);
                    x64_mov_rr64(b, X64_RSI, X64_R12);
                    x64_mov_ri32(b, X64_RDX, (uint32_t)spr);
                    x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_fast_mtdbat);
                    x64_call_r64(b, X64_R11);
                    emit_reload_snapshot(b, sg);
                    emit_vr_reload_snapshot(b, vsg, ctx->xmm_is_fpr);
                }
                X64Stub *st = add_stub(ctx, STUB_SO_EXIT);
                if (!st)
                    return -1;
                st->icount_done = ctx->insns + 1;
                st->tgt_pc = pc + 4;
                st->exit_why = X64_EXIT_BUDGET;
                emit_hvf_tlb_result_test(b);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                size_t j_done = x64_jmp_rel32(b);
                x64_patch_rel32(b, j_inact, b->p);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(spr) + 4 * spr, X64_RAX);
                x64_patch_rel32(b, j_same, b->p);
                x64_patch_rel32(b, j_done, b->p);
                ctx->insns++;
                return 0;
            }
            if (spr == 1008) { /* mtspr HID0 */
                if (!ctx->is_7447a) {
                    int rs = rc_read(ctx, d);
                    x64_mov_mr32(b, X64_RBP, CPU_OFF(spr) + 4 * 1008, rs);
                    ctx->insns++;
                    return 0;
                }
                if (ctx->nstubs >= X64_MAX_STUBS)
                    return -1;
                int rs = rc_read(ctx, d);
                X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
                if (!st)
                    return -1;
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(spr) + 4 * 1008);
                x64_xor_rr32(b, X64_RAX, rs);
                x64_mov_rr32(b, X64_RDX, rs);
                x64_and_ri32(b, X64_RDX, HID0_XBSEN);
                x64_or_rr32(b, X64_RAX, X64_RDX);
                x64_test_ri32(b, X64_RAX, HID0_HIGH_BAT | HID0_XBSEN | HID0_STEN);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(spr) + 4 * 1008, rs);
                ctx->insns++;
                return 0;
            }
            return -1; /* TB/DEC, BAT, SDR1, SR -> interpreter */
        }

        /* Indexed loads */
        if (xo == 23 || xo == 55 || xo == 87 || xo == 119 || xo == 279 || xo == 311 || xo == 343 || xo == 375 ||
            xo == 534 || xo == 790) {
            int upd = (xo & 32) && xo != 534 && xo != 790;
            int rev = (xo == 534 || xo == 790);
            int bytes = (xo == 87 || xo == 119) ? 1 : (xo == 279 || xo == 311 || xo == 343 || xo == 375 || xo == 790) ? 2 : 4;
            int sx = (xo == 343 || xo == 375);
            emit_ea_idx(ctx, a, breg);
            if (emit_guest_load(ctx, bytes, sx, rev, 0, d, upd ? a : -1))
                return -1;
            ctx->insns++;
            return 0;
        }

        /* Indexed stores */
        if (xo == 151 || xo == 183 || xo == 215 || xo == 247 || xo == 407 || xo == 439 || xo == 662 || xo == 918) {
            int upd = (xo & 32) && xo != 662 && xo != 918;
            int rev = (xo == 662 || xo == 918);
            int bytes = (xo == 215 || xo == 247) ? 1 : (xo == 407 || xo == 439 || xo == 918) ? 2 : 4;
            int rs = rc_read(ctx, d);
            x64_mov_rr32(b, X64_RCX, rs);
            emit_ea_idx(ctx, a, breg);
            if (emit_guest_store(ctx, bytes, rev, 0, upd ? a : -1))
                return -1;
            ctx->insns++;
            return 0;
        }

        /* Indexed FP loads / stores */
        if (xo == 535 || xo == 567 || xo == 599 || xo == 631) {
            if (emit_require_fp(ctx) < 0)
                return -1;
            int upd = (xo & 32) != 0;
            int bytes = (xo >= 599) ? 8 : 4;
            emit_ea_idx(ctx, a, breg);
            if (emit_guest_load(ctx, bytes, 0, 0, 1, d, upd ? a : -1))
                return -1;
            ctx->insns++;
            return 0;
        }
        if (xo == 727 || xo == 759 || xo == 983) {
            if (emit_require_fp(ctx) < 0)
                return -1;
            int upd = (xo == 759);
            int bytes = (xo == 983) ? 4 : 8;
            int xs = fpr_read(ctx, d);
            if (xo == 983) /* stfiwx: raw low 32 bits as big-endian word */
                x64_movd_rx(b, X64_RCX, xs);
            else
                x64_movq_rx(b, X64_RCX, xs);
            emit_ea_idx(ctx, a, breg);
            if (emit_guest_store(ctx, bytes, 0, 1, upd ? a : -1))
                return -1;
            ctx->insns++;
            return 0;
        }
        if (xo == 663 || xo == 695) { /* stfsx / stfsux */
            if (emit_require_fp(ctx) < 0)
                return -1;
            int upd = (xo & 32) != 0;
            int xs = fpr_read(ctx, d);
            emit_ea_idx(ctx, a, breg);
            X64Stub *st = add_stub(ctx, STUB_FP_SGL_STORE_DENORM);
            if (!st)
                return -1;
            st->fp_reg = d;
            x64_movq_rx(b, X64_RAX, xs);
            x64_mov_rr64(b, X64_RDX, X64_RAX);
            x64_shl_ri64(b, X64_RDX, 1);
            size_t jzero = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_rr64(b, X64_RDX, X64_RAX);
            x64_shr_ri64(b, X64_RDX, 52);
            x64_and_ri32(b, X64_RDX, 0x7FF);
            x64_cmp_ri32(b, X64_RDX, 896);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_LE);
            x64_patch_rel32(b, jzero, b->p);
            x64_mov_rr64(b, X64_RCX, X64_RAX);
            x64_shr_ri64(b, X64_RCX, 62);
            x64_shl_ri32(b, X64_RCX, 30);
            x64_shr_ri64(b, X64_RAX, 29);
            x64_and_ri32(b, X64_RAX, 0x3FFFFFFF);
            x64_or_rr32(b, X64_RCX, X64_RAX);
            st->resume = b->p;
            if (emit_guest_store(ctx, 4, 0, 1, upd ? a : -1))
                return -1;
            ctx->insns++;
            return 0;
        }

        /* dcbz: zero aligned 32-byte cache line */
        if (xo == 1014) {
            if ((hvf_mode && ctx->n_mem_sites + 4 > 256) || (!hvf_mode && ctx->nstubs + 4 > X64_MAX_STUBS))
                return -1;
            emit_ea_idx(ctx, a, breg);
            x64_and_ri32(b, X64_RDI, ~31);
            if (hvf_mode) {
                x64_xor_rr32(b, X64_RCX, X64_RCX);
                for (int k = 0; k < 4; k++) {
                    if (k > 0)
                        x64_add_ri32(b, X64_RDI, 8);
                    const uint8_t *before = b->p;
                    x64_mov_mr64(b, X64_RDI, 0, X64_RCX);
                    record_mem_site(ctx, before, b->p, 0, 8, 0, 0, 0, 0, 0);
                }
            } else {
                x64_mov_mr32(b, X64_RBP, CPU_OFF(jit_tmp), X64_RDI);
                for (int k = 0; k < 4; k++) {
                    if (k > 0) {
                        x64_mov_rm32(b, X64_RDI, X64_RBP, CPU_OFF(jit_tmp));
                        x64_add_ri32(b, X64_RDI, k * 8);
                    }
                    x64_xor_rr32(b, X64_RCX, X64_RCX);
                    if (emit_guest_store(ctx, 8, 0, 0, -1))
                        return -1;
                }
            }
            ctx->insns++;
            return 0;
        }

        /* Cache & TSO memory barriers (sync -> mfence; lwsync/eieio/dcb* -> TSO no-op) */
        if (xo == 598 || xo == 854 || xo == 54 || xo == 86 || xo == 246 || xo == 278) {
            if (xo == 598 && (((in >> 21) & 3) == 0))
                x64_mfence(b);
            ctx->insns++;
            return 0;
        }

        /* tlbie (306): 64-set targeted invalidation without stopping peer CPU */
        if (xo == 306) {
            if (ctx->pr)
                return -1;
            if (ctx->nstubs >= X64_MAX_STUBS)
                return -1;
            int rb = rc_read(ctx, breg);
            if (hvf_mode) {
                x64_mov_rr32(b, X64_RDI, rb);
                rc_flush_all(ctx);
                x64_mov_ri32(b, X64_R11, X64_VMCALL_TLBIE);
                x64_vmcall(b);
            } else {
                x64_mov_rr32(b, X64_RDX, rb);
                rc_flush_all(ctx);
                x64_mov_rr64(b, X64_RDI, X64_RBP);
                x64_mov_rr64(b, X64_RSI, X64_R12);
                x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_fast_tlbie);
                x64_call_r64(b, X64_R11);
                for (int s = 0; s < 6; s++)
                    if (ctx->slot_guest[s] >= 0)
                        x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s]);
                emit_vr_reload_snapshot(b, ctx->vr_slot_guest, ctx->xmm_is_fpr);
            }
            X64Stub *st = add_stub(ctx, STUB_SO_EXIT);
            if (!st)
                return -1;
            st->icount_done = ctx->insns + 1;
            st->tgt_pc = pc + 4;
            st->exit_why = X64_EXIT_BUDGET;
            emit_hvf_tlb_result_test(b);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
            ctx->insns++;
            return 0;
        }

        /* dcbi (470): supervisor no-op */
        if (xo == 470) {
            if (ctx->pr)
                return -1;
            ctx->insns++;
            return 0;
        }

        /* tlbsync (566): synchronize pending peer TLB set invalidations under SMP */
        if (xo == 566) {
            if (ctx->pr)
                return -1;
            if (pt_smp_cpus() > 1) {
                rc_flush_all(ctx);
                x64_cmp_mi32(b, X64_R12, SHARED_OFF(tlbie_sync_needed), 0);
                size_t j_skip = x64_jcc_rel32(b, X64_CC_E);
                if (hvf_mode) {
                    x64_mov_ri32(b, X64_R11, X64_VMCALL_TLBSYNC);
                    x64_vmcall(b);
                } else {
                    x64_mov_rr64(b, X64_RDI, X64_RBP);
                    x64_mov_rr64(b, X64_RSI, X64_R12);
                    x64_mov_ri64(b, X64_R11, (uint64_t)(uintptr_t)x64_fast_tlbsync);
                    x64_call_r64(b, X64_R11);
                    for (int s = 0; s < 6; s++)
                        if (ctx->slot_guest[s] >= 0)
                            x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s]);
                    emit_vr_reload_snapshot(b, ctx->vr_slot_guest, ctx->xmm_is_fpr);
                }
                x64_patch_rel32(b, j_skip, b->p);
            }
            ctx->insns++;
            return 0;
        }

        /* lswi (597) / stswi (725) */
        if (xo == 597 || xo == 725)
            return emit_string_word_imm(ctx, xo == 597, d, a, breg);

        /* lswx (533) / stswx (661) */
        if (xo == 533 || xo == 661) {
            if (ctx->nstubs >= X64_MAX_STUBS)
                return -1;
            int is_load = (xo == 533);
            emit_ea_idx(ctx, a, breg);
            rc_flush_all(ctx);
            x64_test_mi32(b, X64_RBP, CPU_OFF(xer_bc), 0x7F);
            size_t j_zero = x64_jcc_rel32(b, X64_CC_Z);
            if (hvf_mode) {
                x64_mov_ri32(b, X64_RSI, (uint32_t)d);
                x64_mov_ri32(b, X64_RDX, pc);
                x64_mov_ri32(b, X64_R11, is_load ? X64_VMCALL_LSWX : X64_VMCALL_STSWX);
                x64_vmcall(b);
            } else {
                x64_mov_mi32(b, X64_RBP, CPU_OFF(pc), pc);
                x64_mov_rr32(b, X64_RDX, X64_RDI); /* arg3: ea */
                x64_mov_rr64(b, X64_RDI, X64_RBP); /* arg1: CPU * */
                x64_mov_rr64(b, X64_RSI, X64_R12); /* arg2: X64Tlb * */
                x64_mov_ri32(b, X64_RCX, (uint32_t)d); /* arg4: d */
                x64_mov_ri64(b, X64_R11,
                             (uint64_t)(uintptr_t)(is_load ? (void *)x64_fast_lswx : (void *)x64_fast_stswx));
                x64_call_r64(b, X64_R11);
            }
            X64Stub *st = add_stub(ctx, STUB_SO_EXIT);
            if (!st)
                return -1;
            st->icount_done = ctx->insns + 1;
            st->exit_why = X64_EXIT_FAULT;
            x64_test_rr32(b, X64_RAX, X64_RAX);
            st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
            for (int s = 0; s < 6; s++)
                if (ctx->slot_guest[s] >= 0)
                    x64_mov_rm32(b, kPool[s], X64_RBP, CPU_OFF(gpr) + 4 * ctx->slot_guest[s]);
            if (!hvf_mode)
                emit_vr_reload_snapshot(b, ctx->vr_slot_guest, ctx->xmm_is_fpr);
            x64_patch_rel32(b, j_zero, b->p);
            ctx->insns++;
            return 0;
        }

        /* lwarx */
        if (xo == 20) {
            emit_ea_idx(ctx, a, breg);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(jit_tmp), X64_RDI);
            if (emit_guest_load(ctx, 4, 0, 0, 0, d, -1))
                return -1;
            int rd = rc_read(ctx, d);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(jit_tmp));
            x64_mov_mi32(b, X64_RBP, CPU_OFF(reserve), 1);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(reserve_addr), X64_RAX);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(reserve_val), rd);
            ctx->insns++;
            return 0;
        }

        /* stwcx. */
        if (xo == 150) {
            int rs = rc_read(ctx, d);
            x64_mov_rr32(b, X64_RCX, rs);
            emit_ea_idx(ctx, a, breg);
            x64_cmp_mi32(b, X64_RBP, CPU_OFF(reserve), 0);
            size_t j_nores1 = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(reserve_addr));
            x64_cmp_rr32(b, X64_RAX, X64_RDI);
            size_t j_nores2 = x64_jcc_rel32(b, X64_CC_NE);

            if (pt_smp_cpus() > 1) {
                if (hvf_mode) {
                    X64Stub *st = add_stub(ctx, STUB_INTERP_EXIT);
                    if (!st)
                        return -1;
                    x64_test_ri32(b, X64_RDI, 3);
                    st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                    x64_bswap32(b, X64_RCX);
                    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(reserve_val));
                    x64_bswap32(b, X64_RAX);
                    const uint8_t *before = b->p;
                    x64_lock_cmpxchg_mr32(b, X64_RDI, 0, X64_RCX);
                    record_mem_site(ctx, before, b->p, 0, 4, 0, 0, 0, 0, 1);
                    x64_setcc_r8(b, X64_CC_E, X64_RAX);
                    x64_movzx_r32_r8(b, X64_RAX, X64_RAX);
                } else {
                    if (ctx->nstubs + 2 > X64_MAX_STUBS)
                        return -1;
                    X64Stub *st_align = add_stub(ctx, STUB_INTERP_EXIT);
                    X64Stub *st_tlb = add_stub(ctx, STUB_SLOW_STWCX);
                    x64_test_ri32(b, X64_RDI, 3);
                    st_align->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                    x64_mov_rr32(b, X64_RDX, X64_RDI);
                    x64_shr_ri32(b, X64_RDX, 12);
                    x64_mov_rr64(b, X64_RSI, X64_RDX);
                    x64_and_ri32(b, X64_RDX, X64_TLB_ENTRIES - 1);
                    x64_shl_ri32(b, X64_RDX, 4);
                    x64_or_rm64(b, X64_RSI, X64_R12, SHARED_OFF(wr_gen));
                    x64_rex(b, 1, X64_RSI, X64_RDX, X64_R12);
                    x64_emit8(b, 0x39);
                    x64_modrm_sib(b, X64_RSI, X64_R12, X64_RDX, 0, TLB_OFF(wr));
                    st_tlb->jcc1 = x64_jcc_rel32(b, X64_CC_NE);
                    x64_mov_sib_rm64(b, X64_R11, X64_R12, X64_RDX, 0, TLB_OFF(wr) + 8);
                    x64_bswap32(b, X64_RCX);
                    x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(reserve_val));
                    x64_bswap32(b, X64_RAX);
                    x64_lock_cmpxchg_sib32(b, X64_R11, X64_RDI, 0, 0, X64_RCX);
                    x64_setcc_r8(b, X64_CC_E, X64_RAX);
                    x64_movzx_r32_r8(b, X64_RAX, X64_RAX);
                    st_tlb->resume = b->p;
                }
            } else {
                if (emit_guest_store(ctx, 4, 0, 0, -1))
                    return -1;
                x64_mov_ri32(b, X64_RAX, 1);
            }
            size_t j_done = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_nores1, b->p);
            x64_patch_rel32(b, j_nores2, b->p);
            x64_xor_rr32(b, X64_RAX, X64_RAX);
            x64_patch_rel32(b, j_done, b->p);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(reserve), 0);
            x64_mov_ri64(b, X64_RDX, cr_make(0, 0, 0, ctx->so));
            x64_mov_ri64(b, X64_RSI, cr_make(0, 0, 1, ctx->so));
            x64_test_rr32(b, X64_RAX, X64_RAX);
            x64_cmovcc_rr64(b, X64_CC_NZ, X64_RDX, X64_RSI);
            x64_mov_mr64(b, X64_RBP, CPU_OFF(cr), X64_RDX);
            ctx->insns++;
            return 0;
        }
        return -1;
    }
    case 59:
    case 63: {
        if (!is_supported_fp_insn(in) || emit_require_fp(ctx) < 0)
            return -1;
        int xo = (in >> 1) & 0x3FF;
        int C = (in >> 6) & 31;

        /* Bit-preserving moves (Rc=0/1), staying in XMM to avoid GPR domain crossing */
        if (op == 63 && (xo == 72 || xo == 40 || xo == 264 || xo == 136)) {
            int xb = fpr_read(ctx, breg);
            int xd = fpr_write(ctx, d);
            if (xd != xb)
                x64_movsd_xx(b, xd, xb);
            if (xo == 40) /* fneg */
                x64_xorpd_xm(b, xd, X64_R12, SHARED_OFF(vmx) + (int32_t)offsetof(X64VmxConsts, sign64));
            else if (xo == 264) /* fabs */
                x64_andpd_xm(b, xd, X64_R12, SHARED_OFF(vmx) + (int32_t)offsetof(X64VmxConsts, abs64));
            else if (xo == 136) /* fnabs */
                x64_orpd_xm(b, xd, X64_R12, SHARED_OFF(vmx) + (int32_t)offsetof(X64VmxConsts, sign64));
            if (rc)
                emit_fp_rc1(b);
            ctx->insns++;
            return 0;
        }
        if (op == 63 && ((in >> 1) & 31) == 23) { /* fsel[.] */
            int xa = fpr_read(ctx, a);
            int xc = fpr_read(ctx, C);
            int xb = fpr_read(ctx, breg);
            int xd = fpr_write(ctx, d);
            x64_xorpd_xx(b, X64_XMM1, X64_XMM1);
            x64_ucomisd_xx(b, xa, X64_XMM1);
            x64_movq_rx(b, X64_RAX, xc);
            x64_movq_rx(b, X64_RDX, xb);
            x64_cmovcc_rr64(b, X64_CC_B, X64_RAX, X64_RDX); /* CF=1 for negative or NaN */
            x64_movq_xr(b, xd, X64_RAX);
            if (rc)
                emit_fp_rc1(b);
            ctx->insns++;
            return 0;
        }
        if (op == 63 && (xo == 0 || xo == 32)) { /* fcmpu / fcmpo fast ordered + QNaN compare */
            int xa = fpr_read(ctx, a);
            int xb = fpr_read(ctx, breg);
            X64Stub *st = add_stub(ctx, STUB_FP_HELPER_SIDE);
            if (!st)
                return -1;
            st->insn = in;
            x64_ucomisd_xx(b, xa, xb);
            size_t j_unord = x64_jcc_rel32(b, X64_CC_P);
            /* Ordered: n=8 (CF), n=2 (ZF), n=4 (!CF && !ZF) */
            x64_mov_ri32(b, X64_RCX, 4);
            x64_mov_ri32(b, X64_RDX, 8);
            x64_mov_ri32(b, X64_RSI, 2);
            x64_cmovcc_rr32(b, X64_CC_B, X64_RCX, X64_RDX);
            x64_cmovcc_rr32(b, X64_CC_Z, X64_RCX, X64_RSI);
            size_t j_commit_cmp = x64_jmp_rel32(b);

            /* Unordered (NaN): handle QNaN inline when VE==0 (for fcmpo), bail to helper on SNaN. */
            x64_patch_rel32(b, j_unord, b->p);
            size_t j_snan[3];
            int n_snan = 0;
            if (xo == 32) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0x80); /* VE */
                j_snan[n_snan++] = x64_jcc_rel32(b, X64_CC_NZ);
            }
            x64_mov_ri64(b, X64_RSI, UINT64_C(0xFFE0000000000000));
            x64_mov_ri64(b, X64_R11, UINT64_C(0x0008000000000000));
            int cmpx[2] = {xa, xb};
            for (int k = 0; k < 2; k++) {
                x64_movq_rx(b, X64_RAX, cmpx[k]);
                x64_mov_rr64(b, X64_RDX, X64_RAX);
                x64_shl_ri64(b, X64_RDX, 1);
                x64_cmp_rr64(b, X64_RDX, X64_RSI);
                size_t j_not_nan = x64_jcc_rel32(b, X64_CC_BE);
                x64_test_rr64(b, X64_RAX, X64_R11);
                j_snan[n_snan++] = x64_jcc_rel32(b, X64_CC_Z); /* SNaN -> helper */
                x64_patch_rel32(b, j_not_nan, b->p);
            }
            if (xo == 32) {
                /* fcmpo QNaN with VE==0: raise VXVC (0x00080000), VX (0x20000000), FX (0x80000000 if new) */
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_test_ri32(b, X64_RAX, 0x00080000);
                size_t j_vxvc_was = x64_jcc_rel32(b, X64_CC_NZ);
                x64_or_ri32(b, X64_RAX, (int32_t)0xA0080000u);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
                x64_patch_rel32(b, j_vxvc_was, b->p);
            }
            x64_mov_ri32(b, X64_RCX, 1); /* UN */
            size_t j_unord_commit = x64_jmp_rel32(b);
            for (int k = 0; k < n_snan; k++)
                x64_patch_rel32(b, j_snan[k], b->p);
            st->jcc1 = x64_jmp_rel32(b);

            x64_patch_rel32(b, j_commit_cmp, b->p);
            x64_patch_rel32(b, j_unord_commit, b->p);
            /* Update CR[d>>2] cleanly using crtab */
            x64_mov_rr32(b, X64_RAX, X64_RCX);
            x64_shl_ri32(b, X64_RAX, 3);
            x64_rex(b, 1, X64_RAX, X64_RAX, X64_RBP);
            x64_emit8(b, 0x8B);
            x64_modrm_sib(b, X64_RAX, X64_RBP, X64_RAX, 0, CPU_OFF(crtab));
            x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8 * (d >> 2), X64_RAX);
            /* Update FPSCR[12..15] = n << 12; if fs_kind != 0 set fs_kind |= 0x100 */
            x64_shl_ri32(b, X64_RCX, 12);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0xF000);
            x64_or_rr32(b, X64_RAX, X64_RCX);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            x64_movzx_r32_m16(b, X64_RAX, X64_RBP, CPU_OFF(fs_kind));
            x64_test_rr32(b, X64_RAX, X64_RAX);
            size_t jno = x64_jcc_rel32(b, X64_CC_Z);
            x64_or_ri32(b, X64_RAX, 0x100);
            x64_mov_mr16(b, X64_RBP, CPU_OFF(fs_kind), X64_RAX);
            x64_patch_rel32(b, jno, b->p);
            st->resume = b->p;
            ctx->insns++;
            return 0;
        }
        if (op == 63 && (xo == 583 || xo == 711 || xo == 134 || xo == 38 || xo == 70 || xo == 64)) {
            if ((xo == 38 || xo == 70) && (d == 1 || d == 2)) {
                if (rc)
                    emit_fp_rc1(b);
                ctx->insns++;
                return 0;
            }
            if (xo == 711 && (((in >> 17) & 0x18u) == 0x18u))
                x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
            else
                emit_fp_settle_inline(b);

            if (xo == 583) { /* mffs[.] */
                int xd = fpr_write(ctx, d);
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_mov_rr32(b, X64_RAX, X64_RAX);
                x64_mov_ri64(b, X64_RDX, UINT64_C(0xFFF8000000000000));
                x64_or_rr64(b, X64_RAX, X64_RDX);
                x64_movq_xr(b, xd, X64_RAX);
                if (rc)
                    emit_fp_rc1(b);
                ctx->insns++;
                return 0;
            }
            if (xo == 64) { /* mcrfs */
                int s4 = 28 - 4 * (a >> 2);
                uint32_t clr_mask = (0xFu << s4) & 0x9FF80700u; /* FX | EXC */
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_mov_rr32(b, X64_RCX, X64_RAX);
                if (s4)
                    x64_shr_ri32(b, X64_RCX, (uint8_t)s4);
                x64_and_ri32(b, X64_RCX, 15);
                x64_shl_ri32(b, X64_RCX, 3);
                x64_rex(b, 1, X64_RCX, X64_RCX, X64_RBP);
                x64_emit8(b, 0x8B);
                x64_modrm_sib(b, X64_RCX, X64_RBP, X64_RCX, 0, CPU_OFF(crtab));
                x64_mov_mr64(b, X64_RBP, CPU_OFF(cr) + 8 * (d >> 2), X64_RCX);
                if (clr_mask)
                    x64_and_ri32(b, X64_RAX, (int32_t)~clr_mask);
            } else {
                uint32_t m = 0, v = 0;
                if (xo == 711) {
                    int fm = (in >> 17) & 0xFF;
                    for (int i = 0; i < 8; i++)
                        if (fm & (0x80 >> i))
                            m |= 0xFu << (28 - 4 * i);
                } else if (xo == 134) {
                    int shift = 28 - 4 * (d >> 2);
                    m = 0xFu << shift;
                    v = (uint32_t)((breg >> 1) & 15) << shift;
                } else {
                    m = 0x80000000u >> d;
                    v = (xo == 38) ? m : 0;
                }
                m &= ctx->target_7447a ? ~0x60000800u : ~0x60000000u;
                if (m & 0xF8u)
                    ctx->fp_enables_ok = 0;
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                if (xo == 38 && (m & 0x1FF80700u)) {
                    /* fp_raise: if bit wasn't already set in EXC, set FX */
                    x64_test_ri32(b, X64_RAX, (int32_t)m);
                    size_t j_already = x64_jcc_rel32(b, X64_CC_NZ);
                    x64_or_ri32(b, X64_RAX, (int32_t)0x80000000u);
                    x64_patch_rel32(b, j_already, b->p);
                }
                x64_and_ri32(b, X64_RAX, (int32_t)~m);
                if (xo == 711) {
                    int xb = fpr_read(ctx, breg);
                    x64_movd_rx(b, X64_RDX, xb);
                    x64_and_ri32(b, X64_RDX, (int32_t)m);
                    x64_or_rr32(b, X64_RAX, X64_RDX);
                } else if (v & m) {
                    x64_or_ri32(b, X64_RAX, (int32_t)(v & m));
                }
            }
            /* Recompute VX (bit 29) and FEX (bit 30) summary bits matching fp_summ() */
            x64_and_ri32(b, X64_RAX, ctx->target_7447a ? ~0x60000800 : ~0x60000000);
            x64_test_ri32(b, X64_RAX, 0x01F80700);
            size_t j_no_vx = x64_jcc_rel32(b, X64_CC_Z);
            x64_or_ri32(b, X64_RAX, 0x20000000);
            x64_patch_rel32(b, j_no_vx, b->p);
            x64_mov_rr32(b, X64_RDX, X64_RAX);
            x64_shr_ri32(b, X64_RDX, 22);
            x64_and_rr32(b, X64_RDX, X64_RAX);
            x64_test_ri32(b, X64_RDX, 0xF8);
            size_t j_no_fex = x64_jcc_rel32(b, X64_CC_Z);
            x64_or_ri32(b, X64_RAX, 0x40000000);
            x64_patch_rel32(b, j_no_fex, b->p);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            if (rc && xo != 64)
                emit_fp_rc1(b);
            ctx->insns++;
            return 0;
        }
        if (op == 63 && xo == 12) { /* frsp[.] across RN=0..3 */
            int xb = fpr_read(ctx, breg);
            int d_slot = -1;
            int xd = fpr_write_nodirty(ctx, d, &d_slot);
            X64Stub *st = add_stub(ctx, STUB_FP_HELPER_SIDE);
            if (!st)
                return -1;
            st->insn = in;
            int had_enables_check = !ctx->fp_enables_ok;
            if (had_enables_check) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xF8);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                ctx->fp_enables_ok = 1;
            }
            x64_movq_rx(b, X64_RDX, xb);
            x64_mov_rr64(b, X64_RAX, X64_RDX);
            x64_shl_ri64(b, X64_RAX, 1);
            x64_mov_ri64(b, X64_RSI, UINT64_C(0xFFE0000000000000));
            x64_cmp_rr64(b, X64_RAX, X64_RSI);
            size_t j_infnan = x64_jcc_rel32(b, X64_CC_AE);
            x64_test_rr64(b, X64_RAX, X64_RAX);
            size_t j_in_zero = x64_jcc_rel32(b, X64_CC_Z);
            /* If RN != 0, load mxcsr_rm[RN], execute cvtsd2ss, check exceptions and restore RN=0 */
            x64_mov_rm32(b, X64_R11, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_R11, 3);
            size_t j_frsp_rn0_a = x64_jcc_rel32(b, X64_CC_Z);
            x64_ldmxcsr_sib(b, X64_R12, X64_R11, 2, SHARED_OFF(mxcsr_rm));
            x64_cvtsd2ss_xx(b, X64_XMM0, xb);
            x64_stmxcsr_m(b, X64_RBP, CPU_OFF(jit_tmp));
            x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
            size_t j_frsp_cvt_done = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_frsp_rn0_a, b->p);
            x64_cvtsd2ss_xx(b, X64_XMM0, xb);
            x64_patch_rel32(b, j_frsp_cvt_done, b->p);
            x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
            x64_movq_rx(b, X64_RCX, X64_XMM0);
            size_t j_bad_exc = 0;
            x64_test_rr32(b, X64_R11, X64_R11);
            size_t j_frsp_rn0_b = x64_jcc_rel32(b, X64_CC_Z);
            x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x1F);
            j_bad_exc = x64_jcc_rel32(b, X64_CC_NZ);
            x64_patch_rel32(b, j_frsp_rn0_b, b->p);
            x64_mov_rr64(b, X64_RSI, X64_RCX);
            x64_shr_ri64(b, X64_RSI, 52);
            x64_and_ri32(b, X64_RSI, 0x7FF);
            x64_sub_ri32(b, X64_RSI, 897);
            x64_cmp_ri32(b, X64_RSI, 1150 - 897);
            size_t j_bad = x64_jcc_rel32(b, X64_CC_A);
            x64_mov_ri32(b, X64_R11, 0x04000);
            x64_mov_ri32(b, X64_RSI, 0x08000);
            x64_test_rr64(b, X64_RCX, X64_RCX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_R11, X64_RSI);
            x64_cmp_rr64(b, X64_RCX, X64_RDX);
            size_t j_exact = x64_jcc_rel32(b, X64_CC_E);
            x64_or_ri32(b, X64_R11, 0x00020000);
            x64_mov_rr64(b, X64_RSI, X64_RCX);
            x64_shl_ri64(b, X64_RSI, 1);
            x64_cmp_rr64(b, X64_RSI, X64_RAX);
            size_t j_no_fr = x64_jcc_rel32(b, X64_CC_BE);
            x64_or_ri32(b, X64_R11, 0x00040000);
            x64_patch_rel32(b, j_no_fr, b->p);
            x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0x02000000);
            size_t j_xx1 = x64_jcc_rel32(b, X64_CC_NZ);
            x64_or_ri32(b, X64_R11, (int32_t)0x82000000u);
            x64_patch_rel32(b, j_xx1, b->p);
            x64_patch_rel32(b, j_exact, b->p);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_rr32(b, X64_RAX, X64_R11);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            size_t j_zero_ok = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_in_zero, b->p);
            x64_mov_rr64(b, X64_RCX, X64_RDX);
            x64_mov_ri32(b, X64_R11, 0x02000);
            x64_mov_ri32(b, X64_RSI, 0x12000);
            x64_test_rr64(b, X64_RCX, X64_RCX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_R11, X64_RSI);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_rr32(b, X64_RAX, X64_R11);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            size_t j_inf_done = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_infnan, b->p);
            size_t j_frsp_nan = x64_jcc_rel32(b, X64_CC_A); /* NaN -> helper */
            x64_mov_rr64(b, X64_RCX, X64_RDX);
            x64_mov_ri32(b, X64_R11, 0x05000);
            x64_mov_ri32(b, X64_RSI, 0x09000);
            x64_test_rr64(b, X64_RCX, X64_RCX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_R11, X64_RSI);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_rr32(b, X64_RAX, X64_R11);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            x64_patch_rel32(b, j_zero_ok, b->p);
            x64_patch_rel32(b, j_inf_done, b->p);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
            x64_movq_xr(b, xd, X64_RCX);
            if (rc)
                emit_fp_rc1(b);
            size_t jok = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_frsp_nan, b->p);
            x64_patch_rel32(b, j_bad_exc, b->p);
            x64_patch_rel32(b, j_bad, b->p);
            if (had_enables_check) {
                st->has_jcc2 = 1;
                st->jcc2 = x64_jmp_rel32(b);
            } else {
                st->jcc1 = x64_jmp_rel32(b);
            }
            x64_patch_rel32(b, jok, b->p);
            st->resume = b->p;
            ctx->vr_slot_dirty[d_slot] = 1;
            ctx->insns++;
            return 0;
        }
        if (op == 63 && (xo == 14 || xo == 15)) { /* fctiw[.] / fctiwz[.] */
            int xb = fpr_read(ctx, breg);
            int d_slot = -1;
            int xd = fpr_write_nodirty(ctx, d, &d_slot);
            X64Stub *st = add_stub(ctx, STUB_FP_HELPER_SIDE);
            if (!st)
                return -1;
            st->insn = in;
            int had_enables_check = !ctx->fp_enables_ok;
            if (had_enables_check) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xF8);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                ctx->fp_enables_ok = 1;
            }
            emit_fp_settle_fprf_inline(b);
            if (xo == 15) {
                x64_cvttsd2si32(b, X64_RCX, xb);
            } else {
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_and_ri32(b, X64_RAX, 3);
                size_t j_rn0_a = x64_jcc_rel32(b, X64_CC_Z);
                x64_ldmxcsr_sib(b, X64_R12, X64_RAX, 2, SHARED_OFF(mxcsr_rm));
                x64_patch_rel32(b, j_rn0_a, b->p);
                x64_cvtsd2si32(b, X64_RCX, xb);
                x64_test_rr32(b, X64_RAX, X64_RAX);
                size_t j_rn0_b = x64_jcc_rel32(b, X64_CC_Z);
                x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
                x64_patch_rel32(b, j_rn0_b, b->p);
            }
            x64_cmp_ri32(b, X64_RCX, (int32_t)0x80000000u);
            size_t j_inv = x64_jcc_rel32(b, X64_CC_E);
            x64_and_mi32(b, X64_RBP, CPU_OFF(fpscr), ~0x00060000);
            x64_cvtsi2sd32(b, X64_XMM1, X64_RCX);
            x64_ucomisd_xx(b, xb, X64_XMM1);
            size_t j_exact = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_ri32(b, X64_RDX, 0x00020000); /* FI */
            if (xo == 14) {
                x64_movq_rx(b, X64_RAX, X64_XMM1);
                x64_shl_ri64(b, X64_RAX, 1);
                x64_movq_rx(b, X64_RSI, xb);
                x64_shl_ri64(b, X64_RSI, 1);
                x64_cmp_rr64(b, X64_RAX, X64_RSI);
                size_t j_nfr = x64_jcc_rel32(b, X64_CC_BE);
                x64_or_ri32(b, X64_RDX, 0x00040000); /* FR */
                x64_patch_rel32(b, j_nfr, b->p);
            }
            x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0x02000000);
            size_t j_xx1 = x64_jcc_rel32(b, X64_CC_NZ);
            x64_or_ri32(b, X64_RDX, (int32_t)0x82000000u);
            x64_patch_rel32(b, j_xx1, b->p);
            x64_or_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RDX);
            x64_patch_rel32(b, j_exact, b->p);
            x64_mov_rr32(b, X64_RCX, X64_RCX);
            if (ctx->target_7447a) {
                x64_test_rr32(b, X64_RCX, X64_RCX);
                size_t j_nz = x64_jcc_rel32(b, X64_CC_NZ);
                x64_movq_rx(b, X64_RAX, xb);
                x64_shr_ri64(b, X64_RAX, 63);
                x64_shl_ri64(b, X64_RAX, 32);
                x64_or_rr64(b, X64_RCX, X64_RAX);
                x64_patch_rel32(b, j_nz, b->p);
            }
            x64_mov_ri64(b, X64_RDX, UINT64_C(0xFFF8000000000000));
            x64_or_rr64(b, X64_RCX, X64_RDX);
            x64_movq_xr(b, xd, X64_RCX);
            if (rc)
                emit_fp_rc1(b);
            size_t jok = x64_jmp_rel32(b);
            /* Cold inline path for 0x80000000: exact -2^31, QNaN, >=2^31/+Inf, or <=-2^31-1/-Inf. */
            x64_patch_rel32(b, j_inv, b->p);
            x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xF8); /* if any enable (e.g. VE) is set, defer to helper */
            size_t j_en_fct = x64_jcc_rel32(b, X64_CC_NZ);
            x64_movq_rx(b, X64_RAX, xb);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0xC1E0000000000000)); /* -2147483648.0 */
            x64_cmp_rr64(b, X64_RAX, X64_RDX);
            size_t j_exact_min = x64_jcc_rel32(b, X64_CC_E);
            x64_mov_ri64(b, X64_RSI, UINT64_C(0xC1E0000000200000)); /* -2147483649.0 */
            size_t j_not_edge = 0;
            /* If (-2147483649.0, -2147483648.0): signed-magnitude bit compare RAX in (0xC1E0000000000000, 0xC1E0000000200000) */
            size_t j_helper_edge = 0;
            x64_cmp_rr64(b, X64_RAX, X64_RDX);
            j_not_edge = x64_jcc_rel32(b, X64_CC_B);
            x64_cmp_rr64(b, X64_RAX, X64_RSI);
            j_helper_edge = x64_jcc_rel32(b, X64_CC_B);
            x64_patch_rel32(b, j_not_edge, b->p);
            /* Check NaN: bail on SNaN, saturate QNaN to 0x80000000 with VXCVI */
            x64_mov_rr64(b, X64_RDX, X64_RAX);
            x64_shl_ri64(b, X64_RDX, 1);
            x64_mov_ri64(b, X64_RSI, UINT64_C(0xFFE0000000000000));
            x64_cmp_rr64(b, X64_RDX, X64_RSI);
            size_t j_finite_ovf = x64_jcc_rel32(b, X64_CC_BE);
            x64_mov_ri64(b, X64_RSI, UINT64_C(0x0008000000000000));
            x64_test_rr64(b, X64_RAX, X64_RSI);
            size_t j_snan_fct = x64_jcc_rel32(b, X64_CC_Z);
            x64_mov_ri32(b, X64_RCX, 0x80000000u);
            size_t j_raise_vxcvi = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_finite_ovf, b->p);
            x64_mov_ri32(b, X64_RCX, 0x7FFFFFFFu);
            x64_mov_ri32(b, X64_RDX, 0x80000000u);
            x64_test_rr64(b, X64_RAX, X64_RAX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_RCX, X64_RDX);
            x64_patch_rel32(b, j_raise_vxcvi, b->p);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0x00060000);
            x64_test_ri32(b, X64_RAX, 0x00000100); /* VXCVI */
            size_t j_vxcvi_was = x64_jcc_rel32(b, X64_CC_NZ);
            x64_or_ri32(b, X64_RAX, (int32_t)0xA0000100u); /* FX | VX | VXCVI */
            x64_patch_rel32(b, j_vxcvi_was, b->p);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            size_t j_sat_store = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_exact_min, b->p);
            x64_and_mi32(b, X64_RBP, CPU_OFF(fpscr), ~0x00060000);
            x64_mov_ri32(b, X64_RCX, 0x80000000u);
            x64_patch_rel32(b, j_sat_store, b->p);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0xFFF8000000000000));
            x64_or_rr64(b, X64_RCX, X64_RDX);
            x64_movq_xr(b, xd, X64_RCX);
            if (rc)
                emit_fp_rc1(b);
            size_t jok_sat = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_en_fct, b->p);
            x64_patch_rel32(b, j_helper_edge, b->p);
            x64_patch_rel32(b, j_snan_fct, b->p);
            if (had_enables_check) {
                st->has_jcc2 = 1;
                st->jcc2 = x64_jmp_rel32(b);
            } else {
                st->jcc1 = x64_jmp_rel32(b);
            }
            x64_patch_rel32(b, jok, b->p);
            x64_patch_rel32(b, jok_sat, b->p);
            st->resume = b->p;
            ctx->vr_slot_dirty[d_slot] = 1;
            ctx->insns++;
            return 0;
        }
        if (op == 59 && ((in >> 1) & 31) == 24) { /* fres[.] */
            int xb = fpr_read(ctx, breg);
            int d_slot = -1;
            int xd = fpr_write_nodirty(ctx, d, &d_slot);
            X64Stub *st = add_stub(ctx, STUB_FP_HELPER_SIDE);
            if (!st)
                return -1;
            st->insn = in;
            int had_enables_check = !ctx->fp_enables_ok;
            if (had_enables_check) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xF8);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                ctx->fp_enables_ok = 1;
            }
            x64_movq_rx(b, X64_RDX, xb);
            x64_test_ri32(b, X64_RDX, 0x1FFFFFFF);
            size_t j_b0 = x64_jcc_rel32(b, X64_CC_NZ);
            x64_mov_rr64(b, X64_RCX, X64_RDX);
            x64_shr_ri64(b, X64_RCX, 52);
            x64_and_ri32(b, X64_RCX, 0x7FF);
            x64_sub_ri32(b, X64_RCX, 897);
            x64_cmp_ri32(b, X64_RCX, 1150 - 897);
            size_t j_special = x64_jcc_rel32(b, X64_CC_A);
            if (ctx->target_7447a) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 3);
                size_t j_rn0_a = x64_jcc_rel32(b, X64_CC_Z);
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_and_ri32(b, X64_RAX, 3);
                x64_ldmxcsr_sib(b, X64_R12, X64_RAX, 2, SHARED_OFF(mxcsr_rm));
                x64_patch_rel32(b, j_rn0_a, b->p);
            } else {
                emit_fp_prep_mxcsr(b);
            }
            x64_cvtsd2ss_xx(b, X64_XMM1, xb);
            x64_mov_ri32(b, X64_RAX, 0x3F800000u);
            x64_movd_xr(b, X64_XMM0, X64_RAX);
            x64_divss_xx(b, X64_XMM0, X64_XMM1);
            if (ctx->target_7447a) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 3);
                size_t j_rn0_b = x64_jcc_rel32(b, X64_CC_Z);
                x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
                x64_patch_rel32(b, j_rn0_b, b->p);
            } else {
                emit_fp_finish_mxcsr(b);
            }
            x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
            x64_movq_rx(b, X64_RCX, X64_XMM0);
            x64_mov_rr64(b, X64_RSI, X64_RCX);
            x64_shr_ri64(b, X64_RSI, 52);
            x64_and_ri32(b, X64_RSI, 0x7FF);
            x64_sub_ri32(b, X64_RSI, 898);
            x64_cmp_ri32(b, X64_RSI, 1150 - 898);
            size_t j_b2 = x64_jcc_rel32(b, X64_CC_A);
            size_t jok1 = 0, jok2 = 0, j_b3 = 0;
            if (ctx->target_7447a) {
                /* On 7447A, regular finite fres leaves sticky flags intact and clears FR|FI. */
                x64_mov_ri32(b, X64_RSI, 0x04000);
                x64_mov_ri32(b, X64_R11, 0x08000);
                x64_test_rr64(b, X64_RCX, X64_RCX);
                x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_and_ri32(b, X64_RAX, ~0x0007F000);
                x64_or_rr32(b, X64_RAX, X64_RSI);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
                x64_movsd_xx(b, xd, X64_XMM0);
                jok1 = x64_jmp_rel32(b);
            } else {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 3);
                size_t j_rn_nz = x64_jcc_rel32(b, X64_CC_NZ);
                emit_fp_mxcsr_latch_xx(b);
                x64_movsd_mx(b, X64_RBP, CPU_OFF(fs_x) + 8, xb);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0x20 | 24);
                x64_movq_xr(b, xd, X64_RCX);
                jok1 = x64_jmp_rel32(b);
                x64_patch_rel32(b, j_rn_nz, b->p);
                x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x1F);
                j_b3 = x64_jcc_rel32(b, X64_CC_NZ);
                emit_fp_commit_rn_nonzero(b, xd, 0);
                jok2 = x64_jmp_rel32(b);
            }
            /* Inline +-0.0 -> +-Inf (ZX) and +-Inf -> +-0.0 */
            x64_patch_rel32(b, j_special, b->p);
            x64_mov_rr64(b, X64_RAX, X64_RDX);
            x64_shl_ri64(b, X64_RAX, 1);
            size_t j_not_z = x64_jcc_rel32(b, X64_CC_NZ);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x7FF0000000000000));
            x64_or_rr64(b, X64_RCX, X64_RDX);
            x64_mov_ri32(b, X64_RSI, 0x05000);
            x64_mov_ri32(b, X64_R11, 0x09000);
            x64_test_rr64(b, X64_RDX, X64_RDX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_test_ri32(b, X64_RAX, 0x04000000);
            size_t j_zx_was = x64_jcc_rel32(b, X64_CC_NZ);
            x64_or_ri32(b, X64_RAX, (int32_t)0x84000000u);
            x64_patch_rel32(b, j_zx_was, b->p);
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_rr32(b, X64_RAX, X64_RSI);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
            x64_movq_xr(b, xd, X64_RCX);
            size_t jok3 = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_not_z, b->p);
            x64_mov_ri64(b, X64_RSI, UINT64_C(0xFFE0000000000000));
            x64_cmp_rr64(b, X64_RAX, X64_RSI);
            size_t j_not_inf = x64_jcc_rel32(b, X64_CC_NE);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x8000000000000000));
            x64_and_rr64(b, X64_RCX, X64_RDX);
            x64_mov_ri32(b, X64_RSI, 0x02000);
            x64_mov_ri32(b, X64_R11, 0x12000);
            x64_test_rr64(b, X64_RDX, X64_RDX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_rr32(b, X64_RAX, X64_RSI);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
            x64_movq_xr(b, xd, X64_RCX);
            size_t jok4 = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_b0, b->p);
            x64_patch_rel32(b, j_not_inf, b->p);
            x64_patch_rel32(b, j_b2, b->p);
            if (!ctx->target_7447a)
                x64_patch_rel32(b, j_b3, b->p);
            if (had_enables_check) {
                st->has_jcc2 = 1;
                st->jcc2 = x64_jmp_rel32(b);
            } else {
                st->jcc1 = x64_jmp_rel32(b);
            }
            x64_patch_rel32(b, jok1, b->p);
            if (!ctx->target_7447a)
                x64_patch_rel32(b, jok2, b->p);
            x64_patch_rel32(b, jok3, b->p);
            x64_patch_rel32(b, jok4, b->p);
            if (rc)
                emit_fp_rc1(b);
            st->resume = b->p;
            ctx->vr_slot_dirty[d_slot] = 1;
            ctx->insns++;
            return 0;
        }
        if (op == 63 && ((in >> 1) & 31) == 26) { /* frsqrte[.] */
            int xb = fpr_read(ctx, breg);
            int d_slot = -1;
            int xd = fpr_write_nodirty(ctx, d, &d_slot);
            X64Stub *st = add_stub(ctx, STUB_FP_HELPER_SIDE);
            if (!st)
                return -1;
            st->insn = in;
            int had_enables_check = !ctx->fp_enables_ok;
            if (had_enables_check) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 0xF8);
                st->jcc1 = x64_jcc_rel32(b, X64_CC_NZ);
                ctx->fp_enables_ok = 1;
            }
            x64_movq_rx(b, X64_RDX, xb);
            x64_mov_rr64(b, X64_RAX, X64_RDX);
            x64_shr_ri64(b, X64_RAX, 52);
            x64_sub_ri32(b, X64_RAX, 1);
            x64_cmp_ri32(b, X64_RAX, 2045);
            size_t j_special = x64_jcc_rel32(b, X64_CC_A);
            if (ctx->target_7447a) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 3);
                size_t j_rn0_a = x64_jcc_rel32(b, X64_CC_Z);
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_and_ri32(b, X64_RAX, 3);
                x64_ldmxcsr_sib(b, X64_R12, X64_RAX, 2, SHARED_OFF(mxcsr_rm));
                x64_patch_rel32(b, j_rn0_a, b->p);
            } else {
                emit_fp_prep_mxcsr(b);
            }
            x64_sqrtsd_xx(b, X64_XMM1, xb);
            x64_mov_ri64(b, X64_RAX, UINT64_C(0x3FF0000000000000));
            x64_movq_xr(b, X64_XMM0, X64_RAX);
            x64_divsd_xx(b, X64_XMM0, X64_XMM1);
            if (ctx->target_7447a) {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 3);
                size_t j_rn0_b = x64_jcc_rel32(b, X64_CC_Z);
                x64_ldmxcsr_m(b, X64_R12, SHARED_OFF(mxcsr_rm));
                x64_patch_rel32(b, j_rn0_b, b->p);
            } else {
                emit_fp_finish_mxcsr(b); /* captures double PE and restores host RN=0 before float cast */
            }
            x64_cvtsd2ss_xx(b, X64_XMM0, X64_XMM0);
            x64_cvtss2sd_xx(b, X64_XMM0, X64_XMM0);
            x64_movq_rx(b, X64_RCX, X64_XMM0);
            x64_mov_rr64(b, X64_RSI, X64_RCX);
            x64_shr_ri64(b, X64_RSI, 52);
            x64_and_ri32(b, X64_RSI, 0x7FF);
            x64_sub_ri32(b, X64_RSI, 898);
            x64_cmp_ri32(b, X64_RSI, 1150 - 898);
            size_t j_bad_out = x64_jcc_rel32(b, X64_CC_A);
            size_t jok1 = 0, jok2 = 0, j_bad_exc = 0;
            if (ctx->target_7447a) {
                /* On 7447A, regular finite positive frsqrte leaves sticky flags intact and clears FR|FI. */
                x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
                x64_and_ri32(b, X64_RAX, ~0x0007F000);
                x64_or_ri32(b, X64_RAX, 0x04000);
                x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
                x64_movsd_xx(b, xd, X64_XMM0);
                jok1 = x64_jmp_rel32(b);
            } else {
                x64_test_mi32(b, X64_RBP, CPU_OFF(fpscr), 3);
                size_t j_rn_nz = x64_jcc_rel32(b, X64_CC_NZ);
                emit_fp_mxcsr_latch_xx(b);
                x64_movsd_mx(b, X64_RBP, CPU_OFF(fs_x) + 8, xb);
                x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 26);
                x64_movq_xr(b, xd, X64_RCX);
                jok1 = x64_jmp_rel32(b);
                x64_patch_rel32(b, j_rn_nz, b->p);
                x64_test_mi32(b, X64_RBP, CPU_OFF(jit_tmp), 0x1F);
                j_bad_exc = x64_jcc_rel32(b, X64_CC_NZ);
                emit_fp_commit_rn_nonzero(b, xd, 0);
                jok2 = x64_jmp_rel32(b);
            }
            /* Inline +-0.0 -> +-Inf (ZX) and +Inf -> +0.0 */
            x64_patch_rel32(b, j_special, b->p);
            x64_mov_rr64(b, X64_RAX, X64_RDX);
            x64_shl_ri64(b, X64_RAX, 1);
            size_t j_not_z = x64_jcc_rel32(b, X64_CC_NZ);
            x64_mov_ri64(b, X64_RCX, UINT64_C(0x7FF0000000000000));
            x64_or_rr64(b, X64_RCX, X64_RDX);
            x64_mov_ri32(b, X64_RSI, 0x05000);
            x64_mov_ri32(b, X64_R11, 0x09000);
            x64_test_rr64(b, X64_RDX, X64_RDX);
            x64_cmovcc_rr32(b, X64_CC_S, X64_RSI, X64_R11);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_test_ri32(b, X64_RAX, 0x04000000);
            size_t j_zx_was = x64_jcc_rel32(b, X64_CC_NZ);
            x64_or_ri32(b, X64_RAX, (int32_t)0x84000000u);
            x64_patch_rel32(b, j_zx_was, b->p);
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_rr32(b, X64_RAX, X64_RSI);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
            x64_movq_xr(b, xd, X64_RCX);
            size_t jok3 = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_not_z, b->p);
            x64_mov_ri64(b, X64_RSI, UINT64_C(0x7FF0000000000000));
            x64_cmp_rr64(b, X64_RDX, X64_RSI);
            size_t j_not_pinf = x64_jcc_rel32(b, X64_CC_NE);
            x64_xor_rr32(b, X64_RCX, X64_RCX);
            x64_mov_rm32(b, X64_RAX, X64_RBP, CPU_OFF(fpscr));
            x64_and_ri32(b, X64_RAX, ~0x0007F000);
            x64_or_ri32(b, X64_RAX, 0x02000);
            x64_mov_mr32(b, X64_RBP, CPU_OFF(fpscr), X64_RAX);
            x64_mov_mi32(b, X64_RBP, CPU_OFF(fs_kind), 0);
            x64_movq_xr(b, xd, X64_RCX);
            size_t jok4 = x64_jmp_rel32(b);
            x64_patch_rel32(b, j_not_pinf, b->p);
            x64_patch_rel32(b, j_bad_out, b->p);
            if (!ctx->target_7447a)
                x64_patch_rel32(b, j_bad_exc, b->p);
            if (had_enables_check) {
                st->has_jcc2 = 1;
                st->jcc2 = x64_jmp_rel32(b);
            } else {
                st->jcc1 = x64_jmp_rel32(b);
            }
            x64_patch_rel32(b, jok1, b->p);
            if (!ctx->target_7447a)
                x64_patch_rel32(b, jok2, b->p);
            x64_patch_rel32(b, jok3, b->p);
            x64_patch_rel32(b, jok4, b->p);
            if (rc)
                emit_fp_rc1(b);
            st->resume = b->p;
            ctx->vr_slot_dirty[d_slot] = 1;
            ctx->insns++;
            return 0;
        }
        int fast = emit_fp_arith_fast(ctx, in, page_host, remaining);
        if (fast < 0)
            return -1;
        if (fast == 0)
            emit_call_fp_helper(ctx, in);
        ctx->insns++;
        return 0;
    }
    default:
        return -1;
    }
}

static uint32_t ht_evict;

static inline uint32_t ht_hash(uint32_t pc, uint32_t phys_page, uint32_t mode) {
    uint32_t h = pc ^ (phys_page * 0x9E3779B1u) ^ (mode * 0x85EBCA6Bu);
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    return h & (X64_HT_SIZE - 1u);
}

static inline uint32_t current_mode(const CPU *c) {
    return (c->msr & (MSR_IR | MSR_DR | MSR_PR)) | ((uint32_t)(c->sys & 3u) << 16) |
           ((uint32_t)(c->so ? 1u : 0u) << 18) | ((uint32_t)(ppc_has_vec(c) ? 1u : 0u) << 19) |
           ((uint32_t)(pvr_7447a(c) ? 1u : 0u) << 20);
}

static void update_l1_epoch(const CPU *c, X64CpuState *st, int bump_gen) {
    X64SharedArea *sh = hvf_mode ? (X64SharedArea *)st->hv_shared : &st->tlb->sh;
    if (bump_gen) {
        if (++st->l1_mmu_gen >= (1u << 24)) {
            st->l1_mmu_gen = 1;
            if (sh)
                memset(sh->l1, 0, sizeof sh->l1);
        }
    }
    uint32_t const_bits = (uint32_t)((!!pvr_7447a(c) << 3) | (!!c->sys << 5) | (!!c->so << 6) | (!!ppc_has_vec(c) << 7));
    uint32_t tag8 = (uint32_t)((!!(c->msr & MSR_IR) << 0) | (!!(c->msr & MSR_DR) << 1) |
                               (!!(c->msr & MSR_PR) << 2) | const_bits);
    uint64_t epoch = ((uint64_t)st->l1_mmu_gen << 40) | ((uint64_t)tag8 << 32);
    uint32_t lg = atomic_load_explicit(&l2_gen, memory_order_relaxed);
    uint64_t l2ep = ((uint64_t)lg << 40) | ((uint64_t)tag8 << 32);
    st->l2_gen = lg;
    st->tlb->sh.l1_epoch = epoch;
    st->tlb->sh.l2_epoch = l2ep;
    st->tlb->sh.l2_base = (uint64_t)(uintptr_t)st->l2_tab;
    st->tlb->sh.const_tag_bits = const_bits;
    if (!hvf_mode) {
        pt_x64_hvf_get_tsc_cal(&st->tlb->sh.tsc_base, &st->tlb->sh.mat_base, &st->tlb->sh.tsc_to_mat_mul);
    }
    if (st->hv_shared) {
        X64SharedArea *hvsh = (X64SharedArea *)st->hv_shared;
        hvsh->l1_epoch = epoch;
        hvsh->l2_epoch = l2ep;
        hvsh->l2_base = st->l2_gva;
        hvsh->const_tag_bits = const_bits;
    }
}

static void sync_cpu_state(CPU *c, X64CpuState *st) {
    if (!c->crtab[1]) {
        for (int i = 0; i < 16; i++)
            c->crtab[i] = cr_make((i >> 3) & 1, (i >> 2) & 1, (i >> 1) & 1, i & 1);
    }
    X64SharedArea *sh = hvf_mode ? (X64SharedArea *)st->hv_shared : &st->tlb->sh;
    int bump_l1 = 0;
    if (!hvf_mode)
        drain_us_pending_tlbie(st);
    if (sh) {
        uint32_t guest_gen = (uint32_t)(sh->l1_epoch >> 40);
        if (guest_gen == 0 || guest_gen >= (1u << 24)) {
            st->l1_mmu_gen = (1u << 24) - 1;
            bump_l1 = 1;
        } else if (guest_gen > st->l1_mmu_gen) {
            st->l1_mmu_gen = guest_gen;
        }
        if (sh->srgen_ok == c->srgen)
            st->last_srgen = c->srgen;
    }
    if (!st->l1_mmu_gen)
        st->l1_mmu_gen = 1;
    update_l1_epoch(c, st, 0);

    uint64_t fgen = atomic_load(&global_flush_gen);
    if (fgen != st->last_flush_gen) {
        if (!hvf_mode)
            us_tlb_reset_all(st);
        bump_l1 = 1;
        st->last_flush_gen = fgen;
    }

    uint64_t pgen = pt_hv_prot_gen();
    if (pgen != st->last_prot_gen) {
        if (!hvf_mode)
            us_tlb_reset_all(st);
        st->last_prot_gen = pgen;
    }

    if (c->cgen != st->last_cgen) {
        uint32_t n = c->icbi_n;
        c->icbi_n = 0;
        c->icbi_lea = 0;
        st->last_cgen = c->cgen;
        if (n > 64) {
            atomic_fetch_add(&st_flush_icbi, 1);
            flush_all();
            bump_l1 = 1;
        } else {
            int any_hit = 0;
            for (uint32_t i = 0; i < n; i++) {
                if (codemap[(c->icbi_ea[i] >> 12) & 0xFFFFFu]) {
                    any_hit = 1;
                    break;
                }
            }
            if (any_hit) {
                uint32_t killed_now = 0;
                pt_smp_stop_world();
                pthread_mutex_lock(&jit_compile_lock);
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t q = (c->icbi_ea[i] >> 12) & 0xFFFFFu;
                    if (codemap[q])
                        kill_phys_locked(c, q, &killed_now);
                }
                if (killed_now > 0) {
                    bump_l2_gen_locked();
                    bump_l1 = 1;
                }
                pthread_mutex_unlock(&jit_compile_lock);
                pt_smp_start_world();
            }
        }
    }
    if (c->xgen != st->last_xgen) {
        atomic_fetch_add(&st_flush_xgen, 1);
        flush_all();
        if (hvf_mode)
            pt_x64_hvf_notify_mmu(c, 1, 0);
        else
            us_tlb_reset_all(st);
        st->last_xgen = c->xgen;
        c->icbi_lea = 0;
        bump_l1 = 1;
    }
    if (c->bgen != st->last_bgen) {
        atomic_fetch_add(&st_flush_bgen, 1);
        flush_all();
        if (hvf_mode)
            pt_x64_hvf_notify_mmu(c, 0, 0);
        else
            us_tlb_reset_all(st);
        st->last_bgen = c->bgen;
        c->icbi_lea = 0;
        bump_l1 = 1;
    }
    if (c->srgen != st->last_srgen) {
        st->last_srgen = c->srgen;
        c->icbi_lea = 0;
        bump_l1 = 1;
    }
    if (c->tlbie_n) {
        int need_code_flush = (c->tlbie_n > 512u);
        if (!need_code_flush) {
            pthread_mutex_lock(&jit_compile_lock);
            for (uint32_t i = 0; i < c->tlbie_n; i++) {
                uint32_t entry = c->tlbie_ea[i];
                if (entry & 1u)
                    continue;
                uint32_t set = (entry >> 12) & 63u;
                if (ppc_7447a(c) && (c->spr[1008] & HID0_STEN)) {
                    need_code_flush = 1;
                    break;
                }
                if (code_xl_check_set_locked(c, set)) {
                    need_code_flush = 1;
                    break;
                }
            }
            if (need_code_flush)
                memset(code_xl_n, 0, sizeof code_xl_n);
            pthread_mutex_unlock(&jit_compile_lock);
        } else {
            pthread_mutex_lock(&jit_compile_lock);
            memset(code_xl_n, 0, sizeof code_xl_n);
            pthread_mutex_unlock(&jit_compile_lock);
        }
        if (need_code_flush) {
            bump_l2_gen_locked();
            bump_l1 = 1;
        }
        if (hvf_mode) {
            pt_x64_hvf_notify_mmu(c, 0, 1);
        } else if (c->tlbie_n > 64) {
            us_tlb_reset_all(st);
            queue_us_tlbie(c, 0, 1);
        } else {
            for (uint32_t i = 0; i < c->tlbie_n; i++) {
                uint32_t entry = c->tlbie_ea[i];
                if (entry & 1u) {
                    tlb_invalidate_range(st->tlb, entry >> 12, 1);
                } else {
                    uint32_t set = (entry >> 12) & 63u;
                    tlb_invalidate_set(st->tlb, set);
                    queue_us_tlbie(c, set, 0);
                    st->tlb->sh.tlbie_sync_needed = 1;
                }
            }
        }
        c->tlbie_n = 0;
        c->icbi_lea = 0;
    }

    if (!hvf_mode)
        us_tlb_select_asid(c, st);

    uint32_t mode = current_mode(c);
    int mode_changed = (mode != st->last_mode_mmu);
    if (mode_changed) {
        st->last_mode_mmu = mode;
        c->icbi_lea = 0;
    }
    int l2_changed = (st->l2_gen != atomic_load_explicit(&l2_gen, memory_order_relaxed));
    if (bump_l1 || mode_changed || l2_changed)
        update_l1_epoch(c, st, bump_l1 || l2_changed);
}

/* One translation pass over the block at ctx->start_pc into ctx->b; 0 = ok. */
static int compile_pass(X64Ctx *ctx, const uint8_t *page_host, uint8_t **out_entry, uint8_t **out_dead) {
    uint32_t pc = ctx->start_pc;
    while (((uintptr_t)ctx->b.p & 15u) != 0)
        x64_nop(&ctx->b);
    uint8_t *entry = ctx->b.p;

    x64_sub_ri64(&ctx->b, X64_R13, 1);
    size_t jbudget = x64_jcc_rel32(&ctx->b, X64_CC_LE);
    x64_cmp_mi32(&ctx->b, X64_RBP, CPU_OFF(irq), 0);
    size_t jirq = x64_jcc_rel32(&ctx->b, X64_CC_NE);
    if (ctx->loop_ok)
        loop_prologue(ctx);

    int ended = 0;
    for (int i = 0; i < maxblk && ((ctx->cur_pc >> 12) == (pc >> 12)); i++) {
        uint32_t in = x64_be32(page_host + (ctx->cur_pc & 0xFFFu));
        int rc = translate_one(ctx, in, page_host, maxblk - i);
        if (rc < 0) {
            if (ctx->insns == 0)
                return -1;
            rc_flush_all(ctx);
            emit_icount_add(&ctx->b, ctx->insns);
            x64_mov_mi32(&ctx->b, X64_RBP, CPU_OFF(pc), ctx->cur_pc);
            x64_mov_mi32(&ctx->b, X64_RBP, CPU_OFF(jit_exit), X64_EXIT_INTERP);
            x64_jmp_to(&ctx->b, exit_common_fn);
            ended = 1;
            break;
        }
        if (rc > 0) {
            ended = 1;
            break;
        }
        ctx->cur_pc += 4;
    }

    if (!ended) {
        rc_flush_all(ctx);
        emit_exit_direct_or_link(ctx, ctx->cur_pc, ctx->insns);
    }

    uint8_t *dead_exit = ctx->b.p;
    x64_patch_rel32(&ctx->b, jbudget, dead_exit);
    x64_patch_rel32(&ctx->b, jirq, dead_exit);
    x64_mov_ri32(&ctx->b, X64_RAX, pc);
    x64_jmp_to(&ctx->b, exit_budget_fn);

    emit_stubs(ctx);
    if (ctx->b.overflow)
        return -1;
    *out_entry = entry;
    *out_dead = dead_exit;
    return 0;
}

static uint8_t *compile_block(CPU *c, uint32_t pc, uint32_t phys_page, uint32_t mode, uint8_t **out_dead,
                              uint16_t *out_ppc_bytes, uint64_t *out_sum) {
    (void)mode;
    if ((size_t)(code_buf.end - code_buf.p) < (96u << 10))
        return NULL;
    uint8_t *page_host = pmem(c, phys_page << 12, 4096);
    if (!page_host)
        return NULL;

    X64Ctx ctx;
    uint8_t *entry = NULL, *dead_exit = NULL;
    ctx_init(&ctx, code_buf, c, pc, phys_page);
    if (compile_pass(&ctx, page_host, &entry, &dead_exit) < 0)
        return NULL;
    if (ctx.loop_seen) {
        /* Pass 2 with the loop-top state; keep it only if it covers the same instructions with a back-edge. */
        uint8_t lg[6], ld[6], lvd[X64_VR_CACHE_SLOTS], lfpr = ctx.loop_xmm_is_fpr;
        int8_t lvg[X64_VR_CACHE_SLOTS];
        uint32_t insns1 = ctx.insns;
        memcpy(lg, ctx.loop_guest, sizeof lg);
        memcpy(ld, ctx.loop_dirty, sizeof ld);
        memcpy(lvg, ctx.loop_vr_guest, sizeof lvg);
        memcpy(lvd, ctx.loop_vr_dirty, sizeof lvd);
        ctx_init(&ctx, code_buf, c, pc, phys_page);
        ctx.loop_ok = 1;
        memcpy(ctx.loop_guest, lg, sizeof lg);
        memcpy(ctx.loop_dirty, ld, sizeof ld);
        memcpy(ctx.loop_vr_guest, lvg, sizeof lvg);
        memcpy(ctx.loop_vr_dirty, lvd, sizeof lvd);
        ctx.loop_xmm_is_fpr = lfpr;
        if (compile_pass(&ctx, page_host, &entry, &dead_exit) == 0 && ctx.loop_seen > 0 && ctx.insns == insns1) {
            st_loop_blocks++;
        } else {
            ctx_init(&ctx, code_buf, c, pc, phys_page);
            ctx.loop_seen = 1;
            if (compile_pass(&ctx, page_host, &entry, &dead_exit) < 0)
                return NULL;
        }
    }

    size_t prev_sites = atomic_load_explicit(&g_n_mem_sites, memory_order_relaxed);
    if (prev_sites + (size_t)ctx.n_mem_sites > g_max_mem_sites)
        return NULL;

    if (ctx.n_mem_sites > 0) {
        memcpy(&g_mem_sites[prev_sites], ctx.mem_sites, (size_t)ctx.n_mem_sites * sizeof ctx.mem_sites[0]);
        atomic_store_explicit(&g_n_mem_sites, prev_sites + (size_t)ctx.n_mem_sites, memory_order_release);
    }
    code_buf.p = ctx.b.p;
    uint32_t pbytes = ctx.insns * 4u;
    *out_dead = dead_exit;
    *out_ppc_bytes = (uint16_t)pbytes;
    *out_sum = x64_code_sum(page_host + (pc & 0xFFFu), pbytes);
    st_compiled++;
    return entry;
}

static uint8_t *lookup_or_compile(CPU *c, uint32_t pc, int *faulted) {
    *faulted = 0;
    if (range_hi && (c->msr & MSR_PR) && pc >= range_lo && pc < range_hi)
        return NULL;
    uint32_t ra = pc;
    if (c->msr & MSR_IR) {
        int wr = 0;
        uint32_t why = pt_xlate(c, pc, 2, !!(c->msr & MSR_PR), &ra, &wr);
        if (why) {
            *faulted = 1;
            return NULL;
        }
    }
    uint32_t phys_page = ra >> 12;
    uint32_t mode = current_mode(c);
    uint32_t h = ht_hash(pc, phys_page, mode);

    for (int attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&jit_compile_lock);
        uint32_t gen = code_gen;
        int empty = -1;
        for (uint32_t k = 0; k < X64_HT_PROBES; k++) {
            uint32_t idx = (h + k) & (X64_HT_SIZE - 1u);
            X64Block *blk = &ht[idx];
            if (blk->gen == gen && blk->pc == pc && blk->phys_page == phys_page && blk->mode == mode) {
                uint8_t *code = blk->code;
                pthread_mutex_unlock(&jit_compile_lock);
                return code;
            }
            if (empty < 0 && blk->gen != gen)
                empty = (int)idx;
        }
        size_t cur_sites = atomic_load_explicit(&g_n_mem_sites, memory_order_relaxed);
        int code_full = (size_t)(code_buf.end - code_buf.p) < (128u << 10);
        int sites_full = cur_sites + 256u > g_max_mem_sites;
        int meta_full = nblk >= X64_MAX_BLOCKS;
        if (code_full || sites_full || meta_full) {
            if (sites_full)
                atomic_fetch_add(&st_flush_sites_full, 1);
            else
                atomic_fetch_add(&st_flush_code_full, 1);
            pthread_mutex_unlock(&jit_compile_lock);
            flush_all_if_gen(gen);
            continue;
        }
        uint8_t *dead_exit = NULL;
        uint16_t ppc_bytes = 0;
        uint64_t code_sum = 0;
        uint8_t *entry = compile_block(c, pc, phys_page, mode, &dead_exit, &ppc_bytes, &code_sum);
        cur_sites = atomic_load_explicit(&g_n_mem_sites, memory_order_relaxed);
        code_full = (size_t)(code_buf.end - code_buf.p) < (256u << 10);
        sites_full = cur_sites + 256u > g_max_mem_sites;
        if (!entry && (code_full || sites_full)) {
            if (sites_full)
                atomic_fetch_add(&st_flush_sites_full, 1);
            else
                atomic_fetch_add(&st_flush_code_full, 1);
            pthread_mutex_unlock(&jit_compile_lock);
            flush_all_if_gen(gen);
            continue;
        }
        if (entry) {
            uint32_t slot = (empty >= 0) ? (uint32_t)empty
                                         : ((h + (ht_evict++ & (X64_HT_PROBES - 1u))) & (X64_HT_SIZE - 1u));
            ht[slot].pc = pc;
            ht[slot].phys_page = phys_page;
            ht[slot].mode = mode;
            ht[slot].gen = gen;
            ht[slot].code = entry;
            uint32_t q = phys_page & 0xFFFFFu;
            if (pp_gen[q] != gen) {
                pp_gen[q] = gen;
                pp_head[q] = -1;
            }
            uint32_t bi = nblk++;
            blk_meta[bi].code = entry;
            blk_meta[bi].dead_exit = dead_exit;
            blk_meta[bi].pc = pc;
            blk_meta[bi].phys_page = phys_page;
            blk_meta[bi].ht_idx = slot;
            blk_meta[bi].ppc_bytes = ppc_bytes;
            blk_meta[bi].isdead = 0;
            blk_meta[bi].code_sum = code_sum;
            blk_meta[bi].ppnext = pp_head[q];
            pp_head[q] = (int32_t)bi;
            codemap[q] = 1;
            if (c->msr & MSR_IR) {
                uint32_t set = (pc >> 12) & 63u;
                uint32_t eap = pc & ~0xFFFu;
                uint32_t srv = c->sr[pc >> 28];
                uint8_t pr = (uint8_t)!!(c->msr & MSR_PR);
                uint32_t n = code_xl_n[set];
                if (n <= X64_CODE_SET_CAP) {
                    int dup = 0;
                    for (uint32_t k = 0; k < n; k++) {
                        if (code_xl[set][k].ea_page == eap && code_xl[set][k].sr_val == srv &&
                            code_xl[set][k].pr == pr && code_xl[set][k].phys_page == phys_page) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup) {
                        if (n < X64_CODE_SET_CAP) {
                            code_xl[set][n] = (X64CodeXl){eap, srv, phys_page, pr};
                            code_xl_n[set] = (uint8_t)(n + 1u);
                        } else {
                            code_xl_n[set] = (uint8_t)(X64_CODE_SET_CAP + 1u);
                        }
                    }
                }
            }
        }
        pthread_mutex_unlock(&jit_compile_lock);
        return entry;
    }
    return NULL;
}

void jit_run(CPU *c) {
    init_jit();
    X64CpuState *st = get_cpu_state(c);
    tls_cpu_state = st;
    int prof = __builtin_expect(pt_profile_on, 0);

    while (!c->halted) {
        pt_smp_checkpoint();
        if (c->irq) {
            ppc_fp_settle(c);
            ppc_irq(c);
            if (c->halted)
                break;
        }
        if (c->is970 || (c->msr & MSR_LE)) {
            uint64_t t0 = prof ? mach_absolute_time() : 0;
            ppc_fp_settle(c);
            interp_step(c);
            if (prof)
                st->interp_ticks += mach_absolute_time() - t0;
            st->interp_fallbacks++;
            continue;
        }
        if (in_range(c)) {
            if (atomic_fetch_add_explicit(&range_steps, 1, memory_order_relaxed) == 0)
                fprintf(stderr, "ptolemy: interpreter first user pc=%08x\n", c->pc);
            uint64_t ti0 = prof ? mach_absolute_time() : 0;
            ppc_fp_settle(c);
            interp_step(c);
            if (prof)
                st->interp_ticks += mach_absolute_time() - ti0;
            continue;
        }
        uint64_t t0 = prof ? mach_absolute_time() : 0;
        sync_cpu_state(c, st);
        if (prof)
            st->sync_ticks += mach_absolute_time() - t0;
        int faulted = 0;
        uint64_t tc0 = prof ? mach_absolute_time() : 0;
        uint8_t *code = lookup_or_compile(c, c->pc, &faulted);
        if (prof)
            st->compile_ticks += mach_absolute_time() - tc0;
        if (atomic_load(&global_flush_gen) != st->last_flush_gen)
            sync_cpu_state(c, st);
        if (!code) {
            if (!faulted) {
                if (fallback_prof_on)
                    fprof_record(c);
                st->interp_fallbacks++;
            }
            uint64_t ti0 = prof ? mach_absolute_time() : 0;
            ppc_fp_settle(c);
            interp_step(c);
            if (prof)
                st->interp_ticks += mach_absolute_time() - ti0;
            continue;
        }
        st->blocks++;
        c->jit_exit = 0;
        int why;
        uint64_t tv0 = prof ? mach_absolute_time() : 0;
        if (hvf_mode) {
            why = pt_x64_hvf_enter(c, (uint64_t)((int64_t)(uintptr_t)code + jit_hv_delta), hvf_budget);
        } else {
            pt_smp_run_begin();
            if (pt_smp_cpus() > 1) {
                atomic_store_explicit(&st->in_guest, 1, memory_order_seq_cst);
                drain_us_pending_tlbie(st);
            }
            why = enter_fn(c, st->tlb, code, X64_BUDGET);
            if (pt_smp_cpus() > 1) {
                drain_us_pending_tlbie(st);
                atomic_store_explicit(&st->in_guest, 0, memory_order_seq_cst);
            }
            pt_smp_run_end(1);
        }
        if (prof)
            st->vcpu_loop_ticks += mach_absolute_time() - tv0;
        if (fallback_prof_on && (unsigned)why < 8u)
            atomic_fetch_add_explicit(&st_exits[why], 1, memory_order_relaxed);
        switch (why) {
        case X64_EXIT_LINK_MISS: {
            uint8_t *disp_ptr = (uint8_t *)(uintptr_t)c->jit_link;
            uint32_t gen_before = code_gen;
            uint64_t ts0 = prof ? mach_absolute_time() : 0;
            sync_cpu_state(c, st);
            if (prof)
                st->sync_ticks += mach_absolute_time() - ts0;
            uint64_t tl0 = prof ? mach_absolute_time() : 0;
            uint8_t *tgt = lookup_or_compile(c, c->pc, &faulted);
            if (prof)
                st->compile_ticks += mach_absolute_time() - tl0;
            if (atomic_load(&global_flush_gen) != st->last_flush_gen)
                sync_cpu_state(c, st);
            if (tgt && disp_ptr && code_gen == gen_before) {
                intptr_t rel = (intptr_t)(tgt - (disp_ptr + 4));
                if (rel >= INT32_MIN && rel <= INT32_MAX) {
                    __atomic_store_n((int32_t *)disp_ptr, (int32_t)rel, __ATOMIC_RELEASE);
                    st_links++;
                }
            }
            break;
        }
        case X64_EXIT_IND: {
            st->ind_exits++;
            uint64_t ts0 = prof ? mach_absolute_time() : 0;
            sync_cpu_state(c, st);
            if (prof)
                st->sync_ticks += mach_absolute_time() - ts0;
            uint64_t tl0 = prof ? mach_absolute_time() : 0;
            uint32_t gen_before = code_gen;
            uint8_t *tgt = lookup_or_compile(c, c->pc, &faulted);
            if (prof)
                st->compile_ticks += mach_absolute_time() - tl0;
            if (atomic_load(&global_flush_gen) != st->last_flush_gen)
                sync_cpu_state(c, st);
            if (tgt && code_gen == gen_before) {
                X64SharedArea *sh = hvf_mode ? (X64SharedArea *)st->hv_shared : &st->tlb->sh;
                uint64_t tcode = (uint64_t)((int64_t)(uintptr_t)tgt + jit_hv_delta);
                if (sh) {
                    uint32_t idx = ((c->pc >> 2) ^ (c->pc >> 15)) & (X64_L1_ENTRIES - 1u);
                    sh->l1[idx].key = (uint64_t)c->pc | sh->l1_epoch;
                    sh->l1[idx].code = tcode;
                }
                if (sh && st->l2_tab) {
                    uint32_t khi = (c->msr & MSR_IR) ? c->sr[c->pc >> 28] : 0u;
                    uint32_t set = l2_hash(c->pc, khi);
                    uint64_t klo = (uint64_t)c->pc | sh->l2_epoch;
                    uint32_t lg_now = st->l2_gen;
                    X64L2Entry *s = &st->l2_tab[(size_t)set * X64_L2_WAYS];
                    int w = -1;
                    for (int i = 0; i < X64_L2_WAYS; i++) {
                        if (s[i].key_lo == klo && s[i].key_hi == khi) {
                            w = i;
                            break;
                        }
                        if (s[i].key_lo == 0 || (uint32_t)(s[i].key_lo >> 40) != lg_now)
                            w = i;
                    }
                    if (w < 0)
                        w = (int)(st->l2_victim++ & (X64_L2_WAYS - 1u));
                    s[w].key_hi = khi;
                    s[w].key_lo = klo;
                    s[w].code = tcode;
                }
            }
            break;
        }
        case X64_EXIT_INTERP: {
            if (c->halted)
                break;
            X64SharedArea *sh = hvf_mode ? (X64SharedArea *)st->hv_shared : &st->tlb->sh;
            ras_clear_shared(sh);
            if (fallback_prof_on)
                fprof_record(c);
            uint64_t ti0 = prof ? mach_absolute_time() : 0;
            ppc_fp_settle(c);
            interp_step(c);
            if (prof)
                st->interp_ticks += mach_absolute_time() - ti0;
            st->interp_fallbacks++;
            break;
        }
        case X64_EXIT_MMIO_BURST: {
            uint32_t start_pc = c->pc;
            uint64_t ti0 = prof ? mach_absolute_time() : 0;
            ppc_fp_settle(c);
            for (int k = 0; k < 16384 && !c->halted && !c->irq; k++) {
                int32_t d = (int32_t)(c->pc - start_pc);
                if (d < -64 || d > 64)
                    break;
                interp_step(c);
            }
            if (prof)
                st->interp_ticks += mach_absolute_time() - ti0;
            break;
        }
        case X64_EXIT_FAULT:
        case X64_EXIT_BUDGET:
        case X64_EXIT_SO:
        default:
            break;
        }
    }
    uint64_t rsteps = atomic_load_explicit(&range_steps, memory_order_relaxed);
    if (rsteps)
        fprintf(stderr, "ptolemy: interpreter range steps=%llu\n", (unsigned long long)rsteps);
    ppc_fp_settle(c);
}
#endif /* __x86_64__ */
