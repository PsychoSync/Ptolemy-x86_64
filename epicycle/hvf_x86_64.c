/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Intel x86_64 Hypervisor.framework (VT-x + EPT + 4 KiB shadow CR3) backend, with automatic --no-hvf fallback. */
#if defined(__x86_64__)
#include "exec_backend.h"
#include "smp.h"
#include <Hypervisor/hv.h>
#include <Hypervisor/hv_vmx.h>
#include <cpuid.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum {
    PT_HV_MAX_REGIONS = 32,
    PT_HV_PAGE_SIZE = 4096,
    X64_HV_POOL_PAGES_PER_CPU = 7680
};

#define X64_HV_ENG_GPA    0x0000000400000000ULL /* 16 GiB: cleanly above low 4 GiB PPC EA window */
#define X64_HV_ENG_SIZE   0x28000000u           /* 640 MiB (fits within one 2 MiB-page PD = 1 GiB) */
#define ENG_GDT_OFF       0x00000000u
#define ENG_TSS_OFF       0x00000100u
#define ENG_PD_OFF        0x00001000u
#define ENG_STACK_OFF     0x00002000u           /* 32 KiB per CPU */
#define ENG_STACK_STRIDE  0x00008000u
#define ENG_CPU_OFF       0x00020000u           /* 128 KiB per CPU */
#define ENG_CPU_STRIDE    0x00020000u
#define ENG_SHARED_OFF    0x00060000u           /* 256 KiB per CPU (8192-entry L1 + CR3 slots + VMX consts) */
#define ENG_SHARED_STRIDE 0x00040000u
#define ENG_L2_OFF        0x00100000u           /* 4 MiB private 4-way L2 jump cache per CPU */
#define ENG_L2_STRIDE     0x00400000u
#define ENG_L2_SIZE       ((size_t)X64_L2_SETS * X64_L2_WAYS * sizeof(X64L2Entry))
#define ENG_CODE_OFF      0x01000000u           /* 512 MiB shared JIT cache */
#define ENG_CODE_SIZE     0x20000000u
#define ENG_POOL_OFF      0x21000000u           /* 60 MiB shadow PT pools (30 MiB per CPU) */

_Static_assert(sizeof(CPU) <= ENG_CPU_STRIDE, "CPU exceeds HVF slot");
_Static_assert(X64_HV_DR1_SLOTS <= 64, "vs_ok is a 64-bit mask");
_Static_assert(2 * (1 + X64_HV_DR1_SLOTS) + 2 <= X64_HV_POOL_PAGES_PER_CPU, "no room for roots and first fill");
_Static_assert(ENG_SHARED_OFF + PT_SMP_MAX * ENG_SHARED_STRIDE <= ENG_L2_OFF, "shared overlaps L2");
_Static_assert(ENG_L2_SIZE <= ENG_L2_STRIDE, "L2 exceeds per-CPU stride");
_Static_assert(ENG_L2_OFF + PT_SMP_MAX * ENG_L2_STRIDE <= ENG_CODE_OFF, "L2 overlaps JIT cache");
_Static_assert(ENG_CODE_OFF + ENG_CODE_SIZE == ENG_POOL_OFF, "code/pool layout mismatch");
_Static_assert(ENG_POOL_OFF + (size_t)PT_SMP_MAX * (size_t)X64_HV_POOL_PAGES_PER_CPU * 4096u <= X64_HV_ENG_SIZE,
               "HVF engine layout overflow");
_Static_assert(X64_HV_ENG_SIZE / (2u << 20) <= 512u, "HVF engine exceeds single 2 MiB-page PD");

#define PTE_P  (1ULL << 0)
#define PTE_W  (1ULL << 1)
#define PTE_PS (1ULL << 7)

#define CR0_PE (1ULL << 0)
#define CR0_MP (1ULL << 1)
#define CR0_ET (1ULL << 4)
#define CR0_NE (1ULL << 5)
#define CR0_WP (1ULL << 16)
#define CR0_PG (1ULL << 31)

#define CR4_PAE        (1ULL << 5)
#define CR4_MCE        (1ULL << 6)
#define CR4_OSFXSR     (1ULL << 9)
#define CR4_OSXMMEXCPT (1ULL << 10)
#define CR4_VMXE       (1ULL << 13)
#define CR4_PCIDE      (1ULL << 17)
#define CR4_OSXSAVE    (1ULL << 18)

_Static_assert(offsetof(X64SharedArea, vmx) == 32, "X64SharedArea vmx offset mismatch");
_Static_assert(sizeof(X64SharedArea) <= ENG_SHARED_STRIDE, "X64SharedArea exceeds shared slot");

typedef struct {
    int active;
    uint32_t base;
    uint64_t size;
    int ro;
    uint8_t *prot;
    size_t npages;
    int has_guard;
} PtHvRegion;

typedef struct {
    uint64_t pml4_gpa;
    uint64_t pdpt_gpa;
    uint64_t *pml4;
    uint64_t *pdpt;
    uint64_t pcid;
    uint8_t pdpt_mask;
    uint64_t pd_present_mask[4][8];
    uint32_t sr[16];
    uint32_t bgen;
    uint32_t xgen;
    uint32_t pr;
    uint64_t pt_gen;
    uint64_t used_tick;
} X64Cr3Slot;

enum { X64_MS_CACHE_SZ = 16 };

/* Per (tlbie set, DR slot) list of shadow-PTE pages mapped since that set was last invalidated, so tlbie
 * clears only what it must instead of scanning every page table of all 64 slots. OVF = list overflowed,
 * fall back to a full scan of that slot's set. Stale entries are harmless (unmap_va_page checks P). */
enum { X64_TLBSET_SETS = 64, X64_TLBSET_CAP = 15, X64_TLBSET_OVF = 0xFF };

typedef struct {
    _Atomic int attached;
    _Atomic int running;
    int idx;
    hv_vcpuid_t vcpu;
    uint8_t *pool_base;
    uint64_t pool_gpa;
    uint32_t pool_next;
    uint32_t pool_free[X64_HV_POOL_PAGES_PER_CPU];
    uint32_t pool_free_n;
    X64Cr3Slot real_root;
    X64Cr3Slot dr1_slots[X64_HV_DR1_SLOTS];
    uint64_t slot_tick;
    uint64_t pt_gen;
    uint32_t last_bgen;
    uint32_t last_xgen;
    uint32_t last_tlbie_gen;
    _Atomic uint64_t pending_tlbie_mask;
    _Atomic int pending_tlbie_all;
    _Atomic uint64_t gflush_mask; /* DR-slot PCIDs (X64_GFLUSH_ALL = all contexts) to flush in-guest before next run */
    uint8_t tl_n[X64_TLBSET_SETS][X64_HV_DR1_SLOTS];
    uint32_t tl_vpn[X64_TLBSET_SETS][X64_HV_DR1_SLOTS][X64_TLBSET_CAP];
    uint64_t current_cr3;
    uint64_t last_rbp;
    uint64_t last_r12;
    uint64_t last_rsp;
    uint64_t tsc_offset;
    uint32_t mmio_ppc_pc;
    uint32_t mmio_ppc_lr;
    uint32_t mmio_last_pc;
    uint32_t mmio_burst;
    uint64_t mmio_hot_rip;
    uint64_t mmio_hot_gpa;
    uint32_t pf_next_page[4];
    uint8_t pf_next_shift[4];
    uint8_t pf_next_pos;
    struct {
        uint64_t rip;
        uint32_t gen;
        const X64MemSite *ms;
    } ms_cache[X64_MS_CACHE_SZ];
} X64VcpuState;

static int hvf_disabled;
static int hvf_active;
static int hvf_pcid_enabled;
static int hvf_invpcid_enabled;
static int hvf_fma3_enabled;
static uint8_t *eng_host;
static _Atomic uint64_t global_pt_gen = 1;
static _Atomic uint64_t global_tlbie_gen = 0;

static CPU *fallback_cpus[PT_SMP_MAX];
static int ncpus;
static PtHvRegion regions[PT_HV_MAX_REGIONS];
static pthread_mutex_t region_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t attach_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t prot_gen = 1;
static _Atomic uint64_t g_guard_min = UINT64_MAX;
static _Atomic uint64_t g_guard_max = 0;
static _Atomic uint32_t g_rom_min = UINT32_MAX;
static _Atomic uint32_t g_rom_max = 0;
static void (*protect_cb)(void);

static X64VcpuState vcpu_states[PT_SMP_MAX];
static PT_CPU_LOCAL X64VcpuState *cur_vcpu;

static _Atomic uint64_t shift_all;
static PT_CPU_LOCAL uint64_t shift_mine;
static mach_timebase_info_data_t tb_info;
static _Atomic uint64_t g_tsc_base, g_mat_base;
static uint64_t g_tsc_to_mat_mul;

static inline uint64_t host_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline X64SharedArea *shared_for_idx(int idx) {
    return (X64SharedArea *)(void *)(eng_host + ENG_SHARED_OFF + (size_t)idx * ENG_SHARED_STRIDE);
}

static void sync_tsc_cal(void) {
    uint64_t t = host_rdtsc();
    uint64_t m = pt_hv_cntvct();
    atomic_store_explicit(&g_tsc_base, t, memory_order_relaxed);
    atomic_store_explicit(&g_mat_base, m, memory_order_relaxed);
    if (eng_host) {
        for (int i = 0; i < PT_SMP_MAX; i++) {
            X64SharedArea *sh = shared_for_idx(i);
            sh->tsc_base = t + vcpu_states[i].tsc_offset;
            sh->mat_base = m;
            sh->tsc_to_mat_mul = g_tsc_to_mat_mul;
        }
    }
}

static _Atomic uint64_t st_vm_exits, st_pf_fills, st_pf_dsi, st_ept_guard, st_ept_mmio, st_vmcalls, st_cr3_switches,
        st_pool_resets;

enum {
    PROF_VMCALL_EXIT_OTHER = 0,
    PROF_VMCALL_EXIT_LINK_MISS,
    PROF_VMCALL_EXIT_IND,
    PROF_VMCALL_EXIT_INTERP,
    PROF_VMCALL_EXIT_FAULT,
    PROF_VMCALL_EXIT_BUDGET,
    PROF_VMCALL_EXIT_SO,
    PROF_VMCALL_SLOW_LD,
    PROF_VMCALL_SLOW_ST,
    PROF_VMCALL_FP_HELPER,
    PROF_VMCALL_SGL2DBL,
    PROF_VMCALL_DBL2SGL,
    PROF_VMCALL_VMX_HELPER,
    PROF_VMCALL_MFTB,
    PROF_VMCALL_MTDEC,
    PROF_VMCALL_LSWX,
    PROF_VMCALL_STSWX,
    PROF_VMCALL_TLBIE,
    PROF_VMCALL_TLBSYNC,
    PROF_VMCALL_MTDBAT,
    PROF_VMCALL_OTHER,
    PROF_EPT_GUARD,
    PROF_EPT_MMIO,
    PROF_PF_FILL,
    PROF_PF_PROT,
    PROF_PF_DSI,
    PROF_IRQ,
    PROF_TIMER,
    PROF_OTHER,
    PROF_CAT_COUNT
};

static const char *const prof_cat_names[PROF_CAT_COUNT] = {
        "vmcall:exit_other", "vmcall:link_miss", "vmcall:ind_miss", "vmcall:interp",
        "vmcall:fault",      "vmcall:budget",    "vmcall:so",       "vmcall:slow_ld",
        "vmcall:slow_st",    "vmcall:fp_helper", "vmcall:sgl2dbl",  "vmcall:dbl2sgl",
        "vmcall:vmx_helper", "vmcall:mftb",      "vmcall:mtdec",     "vmcall:lswx",
        "vmcall:stswx",      "vmcall:tlbie",     "vmcall:tlbsync",   "vmcall:mtdbat",
        "vmcall:other",      "ept:guard",
        "ept:mmio",          "pf:fill",          "pf:prot_upgrade", "pf:dsi",
        "irq",               "vmx_timer",        "other",
};

static int pt_profile_on = 0;
static uint64_t vmcs_ctrl_cpu_based = 0;
static _Atomic uint64_t prof_guest_ticks, prof_host_ticks, prof_enter_ticks;
static _Atomic uint64_t prof_tlbi_cnt, prof_notify_mmu_cnt, prof_tlbi_ticks;
static _Atomic uint64_t prof_tlbie_unmap_ticks, prof_tlbie_code_ticks, prof_tlbie_scans, prof_tlbie_listed;
static _Atomic uint64_t prof_tlbie_noop, prof_invpcid_one, prof_invpcid_all, prof_lazy_pcids;
static _Atomic uint64_t prof_cat_cnt[PROF_CAT_COUNT];
static _Atomic uint64_t prof_cat_ticks[PROF_CAT_COUNT];

static _Atomic uint64_t st_root_inits, st_pt_gen_invalidations, st_pool_evictions;

static inline uint64_t prof_ticks_to_ns(uint64_t ticks) {
    if (!tb_info.denom)
        return ticks;
    return (uint64_t)((unsigned __int128)ticks * tb_info.numer / tb_info.denom);
}

static inline void prof_record(int cat, uint64_t t_start) {
    uint64_t dt = mach_absolute_time() - t_start;
    atomic_fetch_add_explicit(&prof_host_ticks, dt, memory_order_relaxed);
    atomic_fetch_add_explicit(&prof_cat_cnt[cat], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&prof_cat_ticks[cat], dt, memory_order_relaxed);
}

enum {
    TLBI_TLBIE_FALLBACK,
    TLBI_DRAIN,
    TLBI_NOTIFY_TLBIE,
    TLBI_ENTER,
    TLBI_MTDBAT,
    TLBI_PF_SWITCH,
    TLBI_PF_EXHAUST,
    TLBI_PF_UPGRADE,
    TLBI_DSI,
    TLBI_SITES
};
static const char *const tlbi_site_names[TLBI_SITES] = {"tlbie", "drain", "notify_tlbie", "enter", "mtdbat",
                                                       "pf_switch", "pf_exhaust", "pf_upgrade", "dsi"};
static _Atomic uint64_t prof_tlbi_site[TLBI_SITES];
static _Atomic uint64_t prof_gflush_site[TLBI_SITES];
static _Atomic uint64_t prof_gflush_armed, prof_gflush_merged;
static _Atomic uint64_t st_tlbi_kernel, st_invpcid_inline, st_gflush_armed;

/* Full VPID flush of every PCID on this vCPU (a kernel call; must run on the vCPU's own thread). */
static void vcpu_tlbi(X64VcpuState *vs, int site) {
    atomic_fetch_add_explicit(&st_tlbi_kernel, 1, memory_order_relaxed);
    if (__builtin_expect(pt_profile_on, 0)) {
        uint64_t t0 = mach_absolute_time();
        hv_vcpu_invalidate_tlb(vs->vcpu);
        atomic_fetch_add_explicit(&prof_tlbi_ticks, mach_absolute_time() - t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&prof_tlbi_cnt, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&prof_tlbi_site[site], 1, memory_order_relaxed);
        return;
    }
    hv_vcpu_invalidate_tlb(vs->vcpu);
}

static const hv_x86_reg_t kPoolHvReg[6] = {HV_X86_RBX, HV_X86_R14, HV_X86_R15, HV_X86_R8, HV_X86_R9, HV_X86_R10};

static void __attribute__((constructor)) init_tb(void) {
    mach_timebase_info(&tb_info);
    uint64_t tsc_hz = 0;
    size_t len = sizeof tsc_hz;
    if (sysctlbyname("machdep.tsc.frequency", &tsc_hz, &len, NULL, 0) == 0 && tsc_hz > 0 && tb_info.numer > 0) {
        g_tsc_to_mat_mul =
                (uint64_t)(((__uint128_t)1000000000ULL * tb_info.denom << 32) / ((__uint128_t)tsc_hz * tb_info.numer));
    }
    sync_tsc_cal();
}

static uint64_t cap2ctrl(uint64_t cap, uint64_t desired) {
    return (desired | (uint32_t)cap) & (uint32_t)(cap >> 32);
}

static hv_return_t write_ctrl_vmcs(hv_vcpuid_t vcpu, uint32_t field, hv_vmx_capability_t cap_id, uint64_t desired) {
    uint64_t a0 = 0, a1 = ~0ULL;
    if (hv_vmx_vcpu_get_cap_write_vmcs(vcpu, field, &a0, &a1) == HV_SUCCESS)
        return hv_vmx_vcpu_write_vmcs(vcpu, field, (desired | a0) & a1);
    uint64_t cap = 0;
    if (hv_vmx_read_capability(cap_id, &cap) == HV_SUCCESS)
        return hv_vmx_vcpu_write_vmcs(vcpu, field, cap2ctrl(cap, desired));
    return hv_vmx_vcpu_write_vmcs(vcpu, field, desired);
}

static inline uint64_t host_to_eng_gpa(const void *p) {
    return X64_HV_ENG_GPA + (uint64_t)((const uint8_t *)p - eng_host);
}

static inline void *eng_gpa_to_host(uint64_t gpa) {
    if (gpa < X64_HV_ENG_GPA || gpa >= X64_HV_ENG_GPA + X64_HV_ENG_SIZE)
        return NULL;
    return eng_host + (gpa - X64_HV_ENG_GPA);
}

static inline uint64_t slot_vmcs_cr3(const X64Cr3Slot *s) {
    return s->pml4_gpa | (hvf_pcid_enabled ? s->pcid : 0ULL);
}

static inline uint64_t slot_guest_cr3(const X64Cr3Slot *s) {
    return slot_vmcs_cr3(s) | (hvf_pcid_enabled ? X64_CR3_NOFLUSH : 0ULL);
}

static uint64_t *pool_alloc_page(X64VcpuState *vs, uint64_t *out_gpa) {
    uint32_t p;
    if (vs->pool_free_n > 0)
        p = vs->pool_free[--vs->pool_free_n];
    else if (vs->pool_next < X64_HV_POOL_PAGES_PER_CPU)
        p = vs->pool_next++;
    else
        return NULL;
    uint8_t *h = vs->pool_base + (size_t)p * 4096u;
    memset(h, 0, 4096);
    *out_gpa = vs->pool_gpa + (uint64_t)p * 4096u;
    return (uint64_t *)(void *)h;
}

static inline void pool_free_gpa(X64VcpuState *vs, uint64_t gpa) {
    if (gpa < vs->pool_gpa)
        return;
    uint32_t p = (uint32_t)((gpa - vs->pool_gpa) >> 12);
    if (p < X64_HV_POOL_PAGES_PER_CPU && vs->pool_free_n < X64_HV_POOL_PAGES_PER_CPU)
        vs->pool_free[vs->pool_free_n++] = p;
}

/* DR slot index of slot, or -1 for real_root. */
static inline int dr1_slot_index(const X64VcpuState *vs, const X64Cr3Slot *slot) {
    uintptr_t d = (uintptr_t)slot - (uintptr_t)vs->dr1_slots;
    if (d >= sizeof vs->dr1_slots)
        return -1;
    return (int)(d / sizeof vs->dr1_slots[0]);
}

static inline void tl_reset_slot(X64VcpuState *vs, int si) {
    for (uint32_t set = 0; set < X64_TLBSET_SETS; set++)
        vs->tl_n[set][si] = 0;
}

static inline void tl_note_map(X64VcpuState *vs, int si, uint32_t ea_page) {
    uint32_t set = (ea_page >> 12) & (X64_TLBSET_SETS - 1u);
    uint8_t n = vs->tl_n[set][si];
    if (n < X64_TLBSET_CAP) {
        vs->tl_vpn[set][si][n] = ea_page >> 12;
        vs->tl_n[set][si] = (uint8_t)(n + 1u);
    } else {
        vs->tl_n[set][si] = X64_TLBSET_OVF;
    }
}

static void reclaim_slot_pages(X64VcpuState *vs, X64Cr3Slot *slot) {
    if (!slot->pdpt_mask)
        return;
    int si = dr1_slot_index(vs, slot);
    if (si >= 0)
        tl_reset_slot(vs, si);
    uint32_t gm = slot->pdpt_mask;
    while (gm) {
        uint32_t g = (uint32_t)__builtin_ctz(gm);
        gm &= gm - 1u;
        uint64_t pdpte = slot->pdpt[g];
        uint64_t *pd = (pdpte & PTE_P) ? (uint64_t *)eng_gpa_to_host(pdpte & ~0xFFFULL) : NULL;
        for (uint32_t w = 0; w < 8; w++) {
            uint64_t pm = slot->pd_present_mask[g][w];
            if (!pm)
                continue;
            if (pd) {
                while (pm) {
                    uint32_t b = (uint32_t)__builtin_ctzll(pm);
                    pm &= pm - 1ULL;
                    uint64_t pde = pd[(w << 6) | b];
                    if (pde & PTE_P)
                        pool_free_gpa(vs, pde & ~0xFFFULL);
                }
            }
            slot->pd_present_mask[g][w] = 0ULL;
        }
        if (pdpte & PTE_P)
            pool_free_gpa(vs, pdpte & ~0xFFFULL);
        slot->pdpt[g] = 0ULL;
    }
    slot->pdpt_mask = 0;
}

static void invalidate_all_dr1_slots(X64VcpuState *vs) {
    for (int i = 0; i < X64_HV_DR1_SLOTS; i++) {
        reclaim_slot_pages(vs, &vs->dr1_slots[i]);
        vs->dr1_slots[i].pt_gen = 0;
    }
    memset(vs->pf_next_shift, 0, sizeof vs->pf_next_shift);
    if (eng_host)
        shared_for_idx(vs->idx)->vs_ok = 0ULL;
}

/* The PML4/PDPT pairs and their engine mappings live for the lifetime of this vCPU.
 * Only the low 4 GiB PD/PT children are recyclable. */
static void init_vcpu_roots(X64VcpuState *vs) {
    st_root_inits++;
    vs->pt_gen = atomic_load(&global_pt_gen);
    for (int i = 0; i <= X64_HV_DR1_SLOTS; i++) {
        X64Cr3Slot *s = i ? &vs->dr1_slots[i - 1] : &vs->real_root;
        s->pml4 = pool_alloc_page(vs, &s->pml4_gpa);
        s->pdpt = pool_alloc_page(vs, &s->pdpt_gpa);
        s->pml4[0] = s->pdpt_gpa | PTE_P | PTE_W;
        s->pdpt[16] = (X64_HV_ENG_GPA + ENG_PD_OFF) | PTE_P | PTE_W;
        s->pcid = (uint64_t)i;
    }
    vs->real_root.pt_gen = vs->pt_gen;
    shared_for_idx(vs->idx)->real_cr3 = slot_guest_cr3(&vs->real_root);
}

static void init_gdt_and_pd(void) {
    uint64_t *gdt = (uint64_t *)(void *)(eng_host + ENG_GDT_OFF);
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFULL; /* 0x08: 64-bit code */
    gdt[2] = 0x00CF92000000FFFFULL; /* 0x10: 64-bit data */
    uint64_t tss_gpa = X64_HV_ENG_GPA + ENG_TSS_OFF;
    /* 0x18: 64-bit busy TSS descriptor (16 bytes) */
    gdt[3] = 0x00008B0000000067ULL | ((tss_gpa & 0x00FFFFFFULL) << 16) | ((tss_gpa & 0xFF000000ULL) << 32);
    gdt[4] = tss_gpa >> 32;
    uint8_t *tss = eng_host + ENG_TSS_OFF;
    memset(tss, 0, 104);
    *(uint16_t *)(tss + 102) = 104; /* empty I/O permission bitmap */

    uint64_t *pd = (uint64_t *)(void *)(eng_host + ENG_PD_OFF);
    for (uint64_t i = 0; i < X64_HV_ENG_SIZE / (2u << 20); i++)
        pd[i] = (X64_HV_ENG_GPA + (i << 21)) | PTE_P | PTE_W | PTE_PS;

    memset(eng_host + ENG_L2_OFF, 0, (size_t)PT_SMP_MAX * ENG_L2_STRIDE);
    for (int i = 0; i < PT_SMP_MAX; i++) {
        X64SharedArea *sh = shared_for_idx(i);
        memset(sh, 0, sizeof *sh);
        pt_x64_init_vmx_consts(&sh->vmx);
        sh->mxcsr_default = 0x1F80u;
        sh->mxcsr_rm[0] = 0x1F80u;
        sh->mxcsr_rm[1] = 0x7F80u;
        sh->mxcsr_rm[2] = 0x5F80u;
        sh->mxcsr_rm[3] = 0x3F80u;
        sh->l2_base = X64_HV_ENG_GPA + ENG_L2_OFF + (uint64_t)i * ENG_L2_STRIDE;
    }
    sync_tsc_cal();
}

static void attach_vcpu(int idx) {
    pthread_mutex_lock(&attach_lock);
    X64VcpuState *vs = &vcpu_states[idx];
    if (atomic_load_explicit(&vs->attached, memory_order_acquire)) {
        cur_vcpu = vs;
        pthread_mutex_unlock(&attach_lock);
        return;
    }
    memset(vs, 0, sizeof *vs);
    vs->idx = idx;
    vs->pool_base = eng_host + ENG_POOL_OFF + (size_t)idx * (size_t)X64_HV_POOL_PAGES_PER_CPU * 4096u;
    vs->pool_gpa = X64_HV_ENG_GPA + ENG_POOL_OFF + (uint64_t)idx * (uint64_t)X64_HV_POOL_PAGES_PER_CPU * 4096u;
    vs->last_tlbie_gen = (uint32_t)atomic_load(&global_tlbie_gen);

    hv_return_t r = hv_vcpu_create(&vs->vcpu, HV_VCPU_DEFAULT);
    if (r != HV_SUCCESS) {
        fprintf(stderr, "hvf_x86_64: hv_vcpu_create(%d) failed: 0x%x\n", idx, r);
        exit(1);
    }

    if (idx == 0) {
        unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
        int has_cpuid = __get_cpuid(1, &eax, &ebx, &ecx, &edx);
        int cpu_pcid = has_cpuid && ((ecx >> 17) & 1u);
        if (cpu_pcid && !env_on("PT_NO_PCID")) {
            uint64_t f1 = ~0ULL, a0 = 0, a1 = ~0ULL;
            int ok = 1;
            if (hv_vmx_read_capability(HV_VMX_CAP_CR4_FIXED1, &f1) == HV_SUCCESS && !(f1 & CR4_PCIDE))
                ok = 0;
            if (hv_vmx_vcpu_get_cap_write_vmcs(vs->vcpu, VMCS_GUEST_CR4, &a0, &a1) == HV_SUCCESS &&
                !(a1 & CR4_PCIDE))
                ok = 0;
            hvf_pcid_enabled = ok;
        }
        /* In-guest INVPCID (CPUID.07H:EBX[10] + PROCBASED2 "enable INVPCID") lets the JIT drop stale
         * PCIDs after tlbie without a hv_vcpu_invalidate_tlb() kernel trap. */
        unsigned e7a = 0, e7b = 0, e7c = 0, e7d = 0;
        int cpu_invpcid = __get_cpuid_count(7, 0, &e7a, &e7b, &e7c, &e7d) && ((e7b >> 10) & 1u);
        if (cpu_invpcid && !env_on("PT_NO_INVPCID")) {
            uint64_t a0 = 0, a1 = ~0ULL, cap = 0;
            int ok = 0;
            if (hv_vmx_vcpu_get_cap_write_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED2, &a0, &a1) == HV_SUCCESS)
                ok = (a1 & CPU_BASED2_INVPCID) != 0;
            else if (hv_vmx_read_capability(HV_VMX_CAP_PROCBASED2, &cap) == HV_SUCCESS)
                ok = ((cap >> 32) & CPU_BASED2_INVPCID) != 0;
            hvf_invpcid_enabled = ok;
        }
        const unsigned fma_need = (1u << 12) | (1u << 26) | (1u << 28); /* FMA | XSAVE | AVX */
        int cpu_fma3 = has_cpuid && ((ecx & fma_need) == fma_need);
        if (cpu_fma3 && !env_on("PT_NO_FMA3")) {
            uint64_t f1 = ~0ULL, a0 = 0, a1 = ~0ULL;
            int ok = 1;
            if (hv_vmx_read_capability(HV_VMX_CAP_CR4_FIXED1, &f1) == HV_SUCCESS && !(f1 & CR4_OSXSAVE))
                ok = 0;
            if (hv_vmx_vcpu_get_cap_write_vmcs(vs->vcpu, VMCS_GUEST_CR4, &a0, &a1) == HV_SUCCESS &&
                !(a1 & CR4_OSXSAVE))
                ok = 0;
            hvf_fma3_enabled = ok;
        }
    }
    init_vcpu_roots(vs);

    static const uint32_t native_msrs[] = {
            HV_MSR_IA32_STAR, HV_MSR_IA32_LSTAR, HV_MSR_IA32_CSTAR, HV_MSR_IA32_FMASK, HV_MSR_IA32_FS_BASE,
            HV_MSR_IA32_GS_BASE, HV_MSR_IA32_KERNEL_GS_BASE, HV_MSR_IA32_SYSENTER_CS, HV_MSR_IA32_SYSENTER_ESP,
            HV_MSR_IA32_SYSENTER_EIP};
    for (size_t i = 0; i < sizeof native_msrs / sizeof native_msrs[0]; i++)
        hv_vcpu_enable_native_msr(vs->vcpu, native_msrs[i], 1);

    if (write_ctrl_vmcs(vs->vcpu, VMCS_CTRL_PIN_BASED, HV_VMX_CAP_PINBASED, 0) != HV_SUCCESS ||
        write_ctrl_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED, HV_VMX_CAP_PROCBASED,
                        CPU_BASED_HLT | CPU_BASED_SECONDARY_CTLS) != HV_SUCCESS ||
        write_ctrl_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED2, HV_VMX_CAP_PROCBASED2,
                        CPU_BASED2_EPT | CPU_BASED2_UNRESTRICTED |
                                (hvf_invpcid_enabled ? CPU_BASED2_INVPCID : 0u)) != HV_SUCCESS ||
        write_ctrl_vmcs(vs->vcpu, VMCS_CTRL_VMENTRY_CONTROLS, HV_VMX_CAP_ENTRY,
                        VMENTRY_GUEST_IA32E | VMENTRY_LOAD_EFER) != HV_SUCCESS ||
        write_ctrl_vmcs(vs->vcpu, VMCS_CTRL_VMEXIT_CONTROLS, HV_VMX_CAP_EXIT,
                        VMEXIT_HOST_IA32E | VMEXIT_SAVE_EFER | VMEXIT_LOAD_EFER) != HV_SUCCESS) {
        fprintf(stderr, "hvf_x86_64: VMCS control setup failed\n");
        exit(1);
    }
    if (vs->idx == 0)
        hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED, &vmcs_ctrl_cpu_based);
    if (hvf_invpcid_enabled) {
        /* INVPCID must execute natively: enabled, and not trapped through INVLPG exiting. */
        uint64_t p1 = 0, p2 = 0;
        hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED, &p1);
        hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED2, &p2);
        if (!(p2 & CPU_BASED2_INVPCID) || (p1 & CPU_BASED_INVLPG)) {
            if (vs->idx != 0) {
                fprintf(stderr, "hvf_x86_64: vCPU %d cannot enable in-guest INVPCID\n", vs->idx);
                exit(1);
            }
            hvf_invpcid_enabled = 0;
        }
    }

    uint32_t exc_mask = (1u << 0) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 10) | (1u << 11) | (1u << 12) |
                        (1u << 13) | (1u << 14) | (1u << 16) | (1u << 17) | (1u << 19);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_CTRL_EXC_BITMAP, exc_mask);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_CTRL_PF_ERROR_MASK, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_CTRL_PF_ERROR_MATCH, 0);

    uint64_t cr0 = CR0_PE | CR0_MP | CR0_ET | CR0_NE | CR0_WP | CR0_PG;
    uint64_t cr4 = CR4_PAE | CR4_MCE | CR4_OSFXSR | CR4_OSXMMEXCPT | CR4_VMXE |
                   (hvf_pcid_enabled ? CR4_PCIDE : 0ULL) | (hvf_fma3_enabled ? CR4_OSXSAVE : 0ULL);
    uint64_t f0 = 0, f1 = ~0ULL, a0 = 0, a1 = ~0ULL;
    if (hv_vmx_read_capability(HV_VMX_CAP_CR0_FIXED0, &f0) == HV_SUCCESS &&
        hv_vmx_read_capability(HV_VMX_CAP_CR0_FIXED1, &f1) == HV_SUCCESS)
        cr0 = (cr0 | f0) & f1;
    if (hv_vmx_vcpu_get_cap_write_vmcs(vs->vcpu, VMCS_GUEST_CR0, &a0, &a1) == HV_SUCCESS)
        cr0 = (cr0 | a0) & a1;
    if (hv_vmx_read_capability(HV_VMX_CAP_CR4_FIXED0, &f0) == HV_SUCCESS &&
        hv_vmx_read_capability(HV_VMX_CAP_CR4_FIXED1, &f1) == HV_SUCCESS)
        cr4 = (cr4 | f0) & f1;
    if (hv_vmx_vcpu_get_cap_write_vmcs(vs->vcpu, VMCS_GUEST_CR4, &a0, &a1) == HV_SUCCESS)
        cr4 = (cr4 | a0) & a1;

    uint64_t init_cr3 = slot_vmcs_cr3(&vs->real_root);
    hv_vcpu_write_register(vs->vcpu, HV_X86_CR0, cr0);
    hv_vcpu_write_register(vs->vcpu, HV_X86_CR4, cr4);
    hv_vcpu_write_register(vs->vcpu, HV_X86_CR3, init_cr3);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CR0, cr0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CR4, cr4);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CR3, init_cr3);
    if (hvf_fma3_enabled && hv_vcpu_write_register(vs->vcpu, HV_X86_XCR0, 0x7ULL) != HV_SUCCESS) {
        hvf_fma3_enabled = 0;
        cr4 &= ~CR4_OSXSAVE;
        hv_vcpu_write_register(vs->vcpu, HV_X86_CR4, cr4);
        hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CR4, cr4);
    }
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_CTRL_CR0_MASK, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_CTRL_CR4_MASK, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_IA32_EFER, 0x500ULL); /* LME | LMA */

    hv_vcpu_write_register(vs->vcpu, HV_X86_CS, 0x08);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CS_BASE, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CS_LIMIT, 0xFFFFFFFFu);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CS_AR, 0xA09Bu);

    static const hv_x86_reg_t data_regs[] = {HV_X86_DS, HV_X86_ES, HV_X86_FS, HV_X86_GS, HV_X86_SS};
    static const uint32_t data_base[] = {VMCS_GUEST_DS_BASE, VMCS_GUEST_ES_BASE, VMCS_GUEST_FS_BASE, VMCS_GUEST_GS_BASE,
                                         VMCS_GUEST_SS_BASE};
    static const uint32_t data_lim[] = {VMCS_GUEST_DS_LIMIT, VMCS_GUEST_ES_LIMIT, VMCS_GUEST_FS_LIMIT,
                                        VMCS_GUEST_GS_LIMIT, VMCS_GUEST_SS_LIMIT};
    static const uint32_t data_ar[] = {VMCS_GUEST_DS_AR, VMCS_GUEST_ES_AR, VMCS_GUEST_FS_AR, VMCS_GUEST_GS_AR,
                                       VMCS_GUEST_SS_AR};
    for (size_t i = 0; i < 5; i++) {
        hv_vcpu_write_register(vs->vcpu, data_regs[i], 0x10);
        hv_vmx_vcpu_write_vmcs(vs->vcpu, data_base[i], 0);
        hv_vmx_vcpu_write_vmcs(vs->vcpu, data_lim[i], 0xFFFFFFFFu);
        hv_vmx_vcpu_write_vmcs(vs->vcpu, data_ar[i], 0xC093u);
    }

    hv_vcpu_write_register(vs->vcpu, HV_X86_TR, 0x18);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_TR_BASE, X64_HV_ENG_GPA + ENG_TSS_OFF);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_TR_LIMIT, 0x67u);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_TR_AR, 0x008Bu);

    hv_vcpu_write_register(vs->vcpu, HV_X86_LDTR, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_LDTR_BASE, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_LDTR_LIMIT, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_LDTR_AR, 0x10000u);

    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_GDTR_BASE, X64_HV_ENG_GPA + ENG_GDT_OFF);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_GDTR_LIMIT, 0x27u);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_IDTR_BASE, 0);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_IDTR_LIMIT, 0);

    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_DR7, 0x400ULL);
    hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_IA32_DEBUGCTL, 0);
    hv_vcpu_write_register(vs->vcpu, HV_X86_RFLAGS, 0x2ULL);
    uint64_t tsc_off = 0, proc1 = 0;
    (void)hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_CTRL_TSC_OFFSET, 0);
    if (hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_CTRL_CPU_BASED, &proc1) == HV_SUCCESS &&
        (proc1 & CPU_BASED_TSC_OFFSET) &&
        hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_CTRL_TSC_OFFSET, &tsc_off) == HV_SUCCESS)
        vs->tsc_offset = tsc_off;

    uint8_t fpbuf[4096];
    memset(fpbuf, 0, sizeof fpbuf);
    if (hv_vcpu_read_fpstate(vs->vcpu, fpbuf, sizeof fpbuf) == HV_SUCCESS) {
        uint32_t mxcsr = 0x1F80u;
        memcpy(fpbuf + 24, &mxcsr, 4);
        hv_vcpu_write_fpstate(vs->vcpu, fpbuf, sizeof fpbuf);
    }

    vs->current_cr3 = slot_guest_cr3(&vs->real_root);
    shared_for_idx(vs->idx)->cur_cr3 = vs->current_cr3;
    if (vs->idx == 0) {
        sync_tsc_cal();
    } else if (eng_host) {
        X64SharedArea *sh_me = shared_for_idx(vs->idx);
        sh_me->tsc_base = atomic_load_explicit(&g_tsc_base, memory_order_relaxed) + vs->tsc_offset;
        sh_me->mat_base = atomic_load_explicit(&g_mat_base, memory_order_relaxed);
        sh_me->tsc_to_mat_mul = g_tsc_to_mat_mul;
    }
    atomic_store_explicit(&vs->attached, 1, memory_order_release);
    cur_vcpu = vs;
    pthread_mutex_unlock(&attach_lock);
}

static X64VcpuState *vcpu_for_cpu(const CPU *c) {
    if (hvf_active && eng_host && (const uint8_t *)c >= eng_host + ENG_CPU_OFF &&
        (const uint8_t *)c < eng_host + ENG_CPU_OFF + PT_SMP_MAX * ENG_CPU_STRIDE) {
        int idx = (int)(((const uint8_t *)c - (eng_host + ENG_CPU_OFF)) / ENG_CPU_STRIDE);
        return &vcpu_states[idx];
    }
    if (cur_vcpu)
        return cur_vcpu;
    return &vcpu_states[0];
}

void pt_x64_hvf_kick(const CPU *c) {
    if (!hvf_active || !c || !eng_host)
        return;
    if ((const uint8_t *)c < eng_host + ENG_CPU_OFF ||
        (const uint8_t *)c >= eng_host + ENG_CPU_OFF + PT_SMP_MAX * ENG_CPU_STRIDE)
        return;
    int idx = (int)(((const uint8_t *)c - (eng_host + ENG_CPU_OFF)) / ENG_CPU_STRIDE);
    X64VcpuState *vs = &vcpu_states[idx];
    if (atomic_load_explicit(&vs->attached, memory_order_acquire) &&
        atomic_load_explicit(&vs->running, memory_order_acquire))
        hv_vcpu_interrupt(&vs->vcpu, 1);
}

void pt_hv_set_disabled(int disabled) {
    hvf_disabled = disabled;
}

int pt_x64_hvf_active(void) {
    return hvf_active;
}

int pt_x64_hvf_has_fma3(void) {
    return hvf_active ? hvf_fma3_enabled : 0;
}

int pt_x64_hvf_has_pcid(void) {
    return hvf_active && hvf_pcid_enabled;
}

int pt_x64_hvf_has_invpcid(void) {
    return hvf_active ? hvf_invpcid_enabled : 0;
}

static uint64_t flush_tramp_gva;
static uint32_t flush_tramp_len;

void pt_x64_hvf_flush_counts(uint64_t *kernel, uint64_t *inline_invpcid, uint64_t *tramp) {
    if (kernel)
        *kernel = atomic_load_explicit(&st_tlbi_kernel, memory_order_relaxed);
    if (inline_invpcid)
        *inline_invpcid = atomic_load_explicit(&st_invpcid_inline, memory_order_relaxed);
    if (tramp)
        *tramp = atomic_load_explicit(&st_gflush_armed, memory_order_relaxed);
}

void pt_x64_hvf_pool_counts(uint64_t *fills, uint64_t *evictions, uint64_t *resets) {
    *fills = atomic_load(&st_pf_fills);
    *evictions = atomic_load(&st_pool_evictions);
    *resets = atomic_load(&st_pool_resets);
}

uint64_t pt_x64_hvf_direct_mmio_count(void) {
    return atomic_load(&st_ept_mmio);
}

void pt_x64_hvf_set_flush_tramp(uint64_t gva, uint32_t len) {
    flush_tramp_gva = hvf_invpcid_enabled ? gva : 0;
    flush_tramp_len = hvf_invpcid_enabled ? len : 0;
}

void *pt_x64_hvf_code_buf(size_t *out_size, int64_t *out_delta) {
    if (!hvf_active)
        return NULL;
    if (out_size)
        *out_size = ENG_CODE_SIZE;
    if (out_delta)
        *out_delta = (int64_t)(X64_HV_ENG_GPA + ENG_CODE_OFF) - (int64_t)(uintptr_t)(eng_host + ENG_CODE_OFF);
    return eng_host + ENG_CODE_OFF;
}

void *pt_x64_hvf_l2_buf(const CPU *c, uint64_t *out_gva) {
    if (!hvf_active)
        return NULL;
    int idx = c ? vcpu_for_cpu(c)->idx : 0;
    size_t off = ENG_L2_OFF + (size_t)idx * ENG_L2_STRIDE;
    if (out_gva)
        *out_gva = X64_HV_ENG_GPA + off;
    return eng_host + off;
}

void pt_x64_hvf_get_tsc_cal(uint64_t *tsc_base, uint64_t *mat_base, uint64_t *mul) {
    if (tsc_base)
        *tsc_base = atomic_load_explicit(&g_tsc_base, memory_order_relaxed);
    if (mat_base)
        *mat_base = atomic_load_explicit(&g_mat_base, memory_order_relaxed);
    if (mul)
        *mul = g_tsc_to_mat_mul;
}

uint64_t pt_x64_hvf_cpu_gva(const CPU *c) {
    return host_to_eng_gpa(c);
}

uint64_t pt_x64_hvf_shared_gva(const CPU *c, void **out_host) {
    int idx = (int)(((const uint8_t *)c - (eng_host + ENG_CPU_OFF)) / ENG_CPU_STRIDE);
    void *h = eng_host + ENG_SHARED_OFF + (size_t)idx * ENG_SHARED_STRIDE;
    if (out_host)
        *out_host = h;
    return host_to_eng_gpa(h);
}

static int unmap_va_page(X64Cr3Slot *slot, uint32_t va_page) {
    if (!slot->pdpt)
        return 0;
    uint32_t g = va_page >> 30;
    uint64_t pdpte = slot->pdpt[g];
    if (!(pdpte & PTE_P))
        return 0;
    uint64_t *pd = (uint64_t *)eng_gpa_to_host(pdpte & ~0xFFFULL);
    if (!pd)
        return 0;
    uint64_t pde = pd[(va_page >> 21) & 511u];
    if (!(pde & PTE_P))
        return 0;
    uint64_t *pt = (uint64_t *)eng_gpa_to_host(pde & ~0xFFFULL);
    if (!pt)
        return 0;
    uint32_t idx = (va_page >> 12) & 511u;
    if (pt[idx] & PTE_P) {
        pt[idx] = 0;
        return 1;
    }
    return 0;
}

static int unmap_tlb_set(X64Cr3Slot *slot, uint32_t set) {
    if (!slot->pdpt || !slot->pdpt_mask)
        return 0;
    int cleared = 0;
    uint32_t gm = slot->pdpt_mask;
    while (gm) {
        uint32_t g = (uint32_t)__builtin_ctz(gm);
        gm &= gm - 1u;
        uint64_t pdpte = slot->pdpt[g];
        if (!(pdpte & PTE_P))
            continue;
        uint64_t *pd = (uint64_t *)eng_gpa_to_host(pdpte & ~0xFFFULL);
        if (!pd)
            continue;
        for (uint32_t w = 0; w < 8; w++) {
            uint64_t pm = slot->pd_present_mask[g][w];
            while (pm) {
                uint32_t b = (uint32_t)__builtin_ctzll(pm);
                pm &= pm - 1ULL;
                uint64_t pde = pd[(w << 6) | b];
                if (!(pde & PTE_P))
                    continue;
                uint64_t *pt = (uint64_t *)eng_gpa_to_host(pde & ~0xFFFULL);
                if (!pt)
                    continue;
                for (uint32_t k = 0; k < 8; k++) {
                    if (pt[set + (k << 6)]) {
                        pt[set + (k << 6)] = 0;
                        cleared = 1;
                    }
                }
            }
        }
    }
    return cleared;
}

static int unmap_va_range(X64Cr3Slot *slot, uint32_t base_page, uint32_t npages) {
    if (!slot->pdpt || !slot->pdpt_mask || !npages)
        return 0;
    int cleared = 0;
    uint64_t end_page = (uint64_t)base_page + npages;
    uint32_t gm = slot->pdpt_mask;
    while (gm) {
        uint32_t g = (uint32_t)__builtin_ctz(gm);
        gm &= gm - 1u;
        uint64_t g_start = (uint64_t)g << 18;
        uint64_t g_end = g_start + (1ULL << 18);
        if (g_end <= base_page || g_start >= end_page)
            continue;
        uint64_t pdpte = slot->pdpt[g];
        if (!(pdpte & PTE_P))
            continue;
        uint64_t *pd = (uint64_t *)eng_gpa_to_host(pdpte & ~0xFFFULL);
        if (!pd)
            continue;
        for (uint32_t w = 0; w < 8; w++) {
            uint64_t w_start = g_start + ((uint64_t)w << 15);
            uint64_t w_end = w_start + (1ULL << 15);
            if (w_end <= base_page || w_start >= end_page)
                continue;
            uint64_t pm = slot->pd_present_mask[g][w];
            while (pm) {
                uint32_t b = (uint32_t)__builtin_ctzll(pm);
                pm &= pm - 1ULL;
                uint32_t pdi = (w << 6) | b;
                uint32_t pt_start = (((uint32_t)g << 9) | pdi) << 9;
                if ((uint64_t)pt_start + 512u <= base_page || (uint64_t)pt_start >= end_page)
                    continue;
                uint64_t pde = pd[pdi];
                if (!(pde & PTE_P))
                    continue;
                uint64_t *pt = (uint64_t *)eng_gpa_to_host(pde & ~0xFFFULL);
                if (!pt)
                    continue;
                uint32_t lo = base_page > pt_start ? base_page - pt_start : 0u;
                uint32_t hi = end_page < (uint64_t)pt_start + 512u ? (uint32_t)(end_page - pt_start) : 512u;
                for (uint32_t i = lo; i < hi; i++) {
                    if (pt[i]) {
                        pt[i] = 0;
                        cleared = 1;
                    }
                }
            }
        }
    }
    return cleared;
}

/* Clear every shadow PTE in tlbie congruence class `set` across all DR slots; returns the mask of slots
 * that actually lost a present PTE (and so need their PCID flushed). */
static uint64_t tlbie_set_all_slots(X64VcpuState *vs, uint32_t set) {
    uint8_t *row = vs->tl_n[set & (X64_TLBSET_SETS - 1u)];
    uint64_t cleared = 0;
    uint64_t listed = 0, scans = 0;
    for (int w = 0; w < X64_HV_DR1_SLOTS; w += 8) {
        uint64_t word;
        memcpy(&word, row + w, sizeof word);
        while (word) {
            int byte = __builtin_ctzll(word) >> 3;
            word &= ~(0xFFULL << (byte * 8));
            int si = w + byte;
            X64Cr3Slot *slot = &vs->dr1_slots[si];
            uint8_t n = row[si];
            int any = 0;
            if (n == X64_TLBSET_OVF) {
                any = unmap_tlb_set(slot, set & 63u);
                scans++;
            } else {
                const uint32_t *vpn = vs->tl_vpn[set & (X64_TLBSET_SETS - 1u)][si];
                for (uint32_t k = 0; k < n; k++)
                    any |= unmap_va_page(slot, vpn[k] << 12);
                listed += n;
            }
            row[si] = 0;
            if (any)
                cleared |= 1ULL << si;
        }
    }
    if (__builtin_expect(pt_profile_on, 0)) {
        if (scans)
            atomic_fetch_add_explicit(&prof_tlbie_scans, scans, memory_order_relaxed);
        if (listed)
            atomic_fetch_add_explicit(&prof_tlbie_listed, listed, memory_order_relaxed);
    }
    return cleared;
}

/* Arrange the in-guest INVPCID that follows a TLBIE/MTDBAT vmcall for the PCIDs in `mask`. Returns
 * X64_TLBIE_RET_INVPCID when the guest will do it, else flushes via the kernel (`site`) and returns 0. */
static uint64_t flush_slot_pcids(X64VcpuState *vs, X64SharedArea *sh, uint64_t mask, int site) {
    if (!mask) {
        if (__builtin_expect(pt_profile_on, 0))
            atomic_fetch_add_explicit(&prof_tlbie_noop, 1, memory_order_relaxed);
        return 0;
    }
    if (!hvf_invpcid_enabled) {
        vcpu_tlbi(vs, site);
        return 0;
    }
    if (hvf_pcid_enabled) {
        /* At a local vmcall no guest CR3 switch is in flight. Mark inactive PCIDs for a
         * flushing MOV CR3 on first reuse. Asynchronous peer drains cannot assume this. */
        uint64_t pcid = sh->cur_cr3 & 0xFFFu;
        uint64_t active = pcid ? 1ULL << (pcid - 1) : 0;
        uint64_t lazy = mask & ~active;
        if (__builtin_expect(pt_profile_on && lazy, 0))
            atomic_fetch_add_explicit(&prof_lazy_pcids, __builtin_popcountll(lazy), memory_order_relaxed);
        while (lazy) {
            sh->vs_cr3[__builtin_ctzll(lazy)] &= ~X64_CR3_NOFLUSH;
            lazy &= lazy - 1;
        }
        if (!(mask & active))
            return 0;
        sh->invpcid_type = 1; /* single-context */
        sh->invpcid_desc[0] = pcid;
        if (__builtin_expect(pt_profile_on, 0))
            atomic_fetch_add_explicit(&prof_invpcid_one, 1, memory_order_relaxed);
    } else {
        sh->invpcid_type = 2; /* all contexts (only PCID 0 exists without CR4.PCIDE) */
        sh->invpcid_desc[0] = 0;
        if (__builtin_expect(pt_profile_on, 0))
            atomic_fetch_add_explicit(&prof_invpcid_all, 1, memory_order_relaxed);
    }
    sh->invpcid_desc[1] = 0;
    atomic_fetch_add_explicit(&st_invpcid_inline, 1, memory_order_relaxed);
    return X64_TLBIE_RET_INVPCID;
}

#define X64_GFLUSH_ALL UINT64_MAX

static inline uint64_t slot_flush_bit(X64VcpuState *vs, const X64Cr3Slot *slot) {
    int i = dr1_slot_index(vs, slot);
    return i < 0 ? X64_GFLUSH_ALL : 1ULL << i;
}

/* Flush the PCIDs of DR slots in `mask` (X64_GFLUSH_ALL = every context) before the guest next runs: queued
 * for the in-guest INVPCID trampoline armed by arm_guest_flush(), or a kernel flush without INVPCID. */
static void defer_tlbi(X64VcpuState *vs, uint64_t mask, int site) {
    if (!flush_tramp_gva) {
        vcpu_tlbi(vs, site);
        return;
    }
    atomic_fetch_or_explicit(&vs->gflush_mask, mask, memory_order_relaxed);
    if (__builtin_expect(pt_profile_on, 0))
        atomic_fetch_add_explicit(&prof_gflush_site[site], 1, memory_order_relaxed);
}

/* Called right before hv_vcpu_run: divert RIP through the flush trampoline so the queued INVPCID is the
 * first thing the guest executes, then it resumes at the original RIP with R11/RFLAGS/stack untouched. */
static void arm_guest_flush(X64VcpuState *vs, X64SharedArea *sh) {
    uint64_t m = atomic_exchange_explicit(&vs->gflush_mask, 0, memory_order_relaxed);
    uint64_t rip = 0;
    hv_vcpu_read_register(vs->vcpu, HV_X86_RIP, &rip);
    if (rip - flush_tramp_gva < flush_tramp_len) {
        /* The first instruction saves R11, the only register the trampoline changes.
         * Restart an interrupted flush with both requests covered, keeping the original
         * return RIP even if the first INVPCID or pending-bit clear already ran. */
        if (rip != flush_tramp_gva) {
            hv_vcpu_write_register(vs->vcpu, HV_X86_R11, sh->tramp_r11);
            hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, flush_tramp_gva);
        }
        sh->tramp_pending = 1;
        sh->tramp_type = 2;
        sh->tramp_desc[0] = 0;
        sh->tramp_desc[1] = 0;
        if (__builtin_expect(pt_profile_on, 0))
            atomic_fetch_add_explicit(&prof_gflush_merged, 1, memory_order_relaxed);
        return;
    }
    if (hvf_pcid_enabled && m != X64_GFLUSH_ALL && !(m & (m - 1ULL))) {
        sh->tramp_type = 1;
        sh->tramp_desc[0] = vs->dr1_slots[__builtin_ctzll(m)].pcid;
    } else {
        sh->tramp_type = 2;
        sh->tramp_desc[0] = 0;
    }
    sh->tramp_desc[1] = 0;
    sh->tramp_rip = rip;
    sh->tramp_pending = 1;
    hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, flush_tramp_gva);
    atomic_fetch_add_explicit(&st_gflush_armed, 1, memory_order_relaxed);
    if (__builtin_expect(pt_profile_on, 0))
        atomic_fetch_add_explicit(&prof_gflush_armed, 1, memory_order_relaxed);
}

static void drain_hvf_pending_tlbie(X64VcpuState *vs) {
    int all = atomic_exchange_explicit(&vs->pending_tlbie_all, 0, memory_order_seq_cst);
    uint64_t mask = atomic_exchange_explicit(&vs->pending_tlbie_mask, 0, memory_order_seq_cst);
    if (!all && !mask)
        return;
    uint64_t cleared = 0;
    if (all) {
        invalidate_all_dr1_slots(vs);
        cleared = X64_GFLUSH_ALL;
    } else {
        while (mask) {
            uint32_t set = (uint32_t)__builtin_ctzll(mask);
            mask &= mask - 1ULL;
            cleared |= tlbie_set_all_slots(vs, set);
        }
    }
    if (cleared)
        defer_tlbi(vs, cleared, TLBI_DRAIN);
}

void pt_x64_hvf_queue_tlbie(const CPU *sender, uint32_t set, int all) {
    if (!hvf_active || pt_smp_cpus() <= 1)
        return;
    int sender_idx = sender ? vcpu_for_cpu(sender)->idx : -1;
    for (int i = 0; i < PT_SMP_MAX; i++) {
        if (i == sender_idx)
            continue;
        X64VcpuState *peer = &vcpu_states[i];
        if (!atomic_load_explicit(&peer->attached, memory_order_acquire))
            continue;
        if (all)
            atomic_store_explicit(&peer->pending_tlbie_all, 1, memory_order_seq_cst);
        else
            atomic_fetch_or_explicit(&peer->pending_tlbie_mask, 1ULL << (set & 63u), memory_order_seq_cst);
    }
}

void pt_x64_hvf_tlbsync(CPU *c) {
    if (!hvf_active || !c || pt_smp_cpus() <= 1)
        return;
    static _Atomic uint32_t stall_logs;
    X64VcpuState *me = vcpu_for_cpu(c);
    drain_hvf_pending_tlbie(me);
    uint64_t t0 = mach_absolute_time();
    uint32_t max_spins = 0;
    for (int i = 0; i < PT_SMP_MAX; i++) {
        if (i == me->idx)
            continue;
        X64VcpuState *peer = &vcpu_states[i];
        if (!atomic_load_explicit(&peer->attached, memory_order_acquire))
            continue;
        uint32_t spins = 0;
        while (atomic_load_explicit(&peer->running, memory_order_seq_cst) &&
               (atomic_load_explicit(&peer->pending_tlbie_all, memory_order_seq_cst) ||
                atomic_load_explicit(&peer->pending_tlbie_mask, memory_order_seq_cst))) {
            if ((spins & 63u) == 0u)
                hv_vcpu_interrupt(&peer->vcpu, 1);
            spins++;
            __asm__ volatile("pause");
            if ((spins & 255u) == 0u)
                sched_yield();
        }
        if (spins > max_spins)
            max_spins = spins;
    }
    uint64_t dt_ns = prof_ticks_to_ns(mach_absolute_time() - t0);
    if (dt_ns > 50000000ULL && atomic_fetch_add_explicit(&stall_logs, 1, memory_order_relaxed) < 32u)
        fprintf(stderr, "ptolemy: x86_64 tlbsync stall %.1f ms (cpu=%d spins=%u)\n", dt_ns / 1e6, me->idx, max_spins);
}

void pt_x64_hvf_notify_mmu(CPU *c, int flush_all_cr3, int tlbie_only) {
    if (!hvf_active)
        return;
    if (__builtin_expect(pt_profile_on, 0))
        atomic_fetch_add_explicit(&prof_notify_mmu_cnt, 1, memory_order_relaxed);
    if (flush_all_cr3) {
        /* Even an explicit JIT flush can be issued by a different thread. Each owner
         * retires its translations and flushes its own VPID before the next entry. */
        atomic_fetch_add(&global_pt_gen, 1);
        return;
    }
    X64VcpuState *vs = vcpu_for_cpu(c);
    X64SharedArea *sh = shared_for_idx(vs->idx);
    if (tlbie_only && c->tlbie_n > 0) {
        uint64_t cleared = 0;
        if (c->tlbie_n > 64) {
            pt_x64_hvf_queue_tlbie(c, 0, 1);
            if (pt_smp_cpus() > 1)
                sh->tlbie_sync_needed = 1;
            invalidate_all_dr1_slots(vs);
            cleared = X64_GFLUSH_ALL;
        } else {
            for (uint32_t i = 0; i < c->tlbie_n; i++) {
                uint32_t entry = c->tlbie_ea[i];
                if (entry & 1u) {
                    uint32_t va_page = entry & ~0xFFFu;
                    for (int s = 0; s < X64_HV_DR1_SLOTS; s++) {
                        if (vs->dr1_slots[s].pt_gen && unmap_va_page(&vs->dr1_slots[s], va_page))
                            cleared |= 1ULL << s;
                    }
                } else {
                    uint32_t set = (entry >> 12) & 63u;
                    cleared |= tlbie_set_all_slots(vs, set);
                    pt_x64_hvf_queue_tlbie(c, set, 0);
                    if (pt_smp_cpus() > 1)
                        sh->tlbie_sync_needed = 1;
                }
            }
        }
        if (cleared)
            defer_tlbi(vs, cleared, TLBI_NOTIFY_TLBIE);
    }
}

static X64Cr3Slot *active_root_for(CPU *c, X64VcpuState *vs, int *need_tlbi) {
    *need_tlbi = 0;
    X64SharedArea *sh = shared_for_idx(vs->idx);
    uint64_t gpg = atomic_load(&global_pt_gen);
    uint32_t tgen = (uint32_t)atomic_load(&global_tlbie_gen);
    if (gpg != vs->pt_gen || tgen != vs->last_tlbie_gen || c->bgen != vs->last_bgen || c->xgen != vs->last_xgen) {
        /* DR=0 always maps EA -> identical GPA, with permissions and backing enforced
         * by EPT. Only translated slots can contain obsolete PPC translations. */
        if (gpg != vs->pt_gen)
            st_pt_gen_invalidations++;
        vs->mmio_hot_rip = 0;
        vs->real_root.pt_gen = vs->pt_gen = gpg;
        vs->last_tlbie_gen = tgen;
        vs->last_bgen = c->bgen;
        vs->last_xgen = c->xgen;
        invalidate_all_dr1_slots(vs);
        *need_tlbi = 1;
    }

    if (!(c->msr & MSR_DR))
        return &vs->real_root;

    uint32_t pr = !!(c->msr & MSR_PR);
    int best = 0;
    uint64_t best_tick = UINT64_MAX;
    for (int i = 0; i < X64_HV_DR1_SLOTS; i++) {
        X64Cr3Slot *s = &vs->dr1_slots[i];
        if (s->pt_gen == vs->pt_gen && s->pr == pr && s->bgen == c->bgen && s->xgen == c->xgen &&
            memcmp(s->sr, c->sr, sizeof c->sr) == 0) {
            /* A VMCS CR3 write is not a guest MOV CR3. Pay any pending flush explicitly. */
            if (hvf_pcid_enabled && !(sh->vs_cr3[i] & X64_CR3_NOFLUSH)) {
                defer_tlbi(vs, 1ULL << i, TLBI_ENTER);
                sh->vs_cr3[i] = slot_guest_cr3(s);
            }
            s->used_tick = ++vs->slot_tick;
            sh->srgen_ok = c->srgen;
            return s;
        }
        uint64_t t = (s->pt_gen == vs->pt_gen) ? s->used_tick : 0;
        if (t < best_tick) {
            best_tick = t;
            best = i;
        }
    }

    /* Miss: reclaim old PD/PT pages from evicted slot and publish into X64SharedArea. */
    sh->vs_ok &= ~(1ULL << best);
    X64Cr3Slot *dst = &vs->dr1_slots[best];
    reclaim_slot_pages(vs, dst);
    memcpy(dst->sr, c->sr, sizeof c->sr);
    dst->bgen = c->bgen;
    dst->xgen = c->xgen;
    dst->pr = pr;
    dst->pt_gen = vs->pt_gen;
    dst->used_tick = ++vs->slot_tick;
    sh->vs_cr3[best] = slot_guest_cr3(dst);
    sh->vs_pr[best] = pr;
    memcpy(sh->vs_sr[best], dst->sr, sizeof dst->sr);
    sh->vs_ok |= (1ULL << best);
    sh->srgen_ok = c->srgen;
    *need_tlbi = 1;
    return dst;
}

static inline X64Cr3Slot *slot_for_cr3(X64VcpuState *vs, uint64_t cr3_val) {
    uint64_t pml4 = cr3_val & ~(X64_CR3_NOFLUSH | 0xFFFULL);
    if (vs->real_root.pml4_gpa == pml4)
        return &vs->real_root;
    if (hvf_pcid_enabled) {
        uint64_t pcid = cr3_val & 0xFFFULL;
        if (pcid >= 1 && pcid <= X64_HV_DR1_SLOTS) {
            X64Cr3Slot *s = &vs->dr1_slots[pcid - 1];
            if (s->pt_gen == vs->pt_gen && s->pml4_gpa == pml4)
                return s;
        }
    }
    for (int i = 0; i < X64_HV_DR1_SLOTS; i++) {
        if (vs->dr1_slots[i].pt_gen == vs->pt_gen && vs->dr1_slots[i].pml4_gpa == pml4)
            return &vs->dr1_slots[i];
    }
    return NULL;
}

static int hv_map_4k(X64VcpuState *vs, X64Cr3Slot *slot, uint32_t ea_page, uint32_t ra_page, int writable,
                     int *upgraded, uint64_t **out_pt) {
    *upgraded = 0;
    uint32_t g = ea_page >> 30;
    if (!(slot->pdpt[g] & PTE_P)) {
        uint64_t pd_gpa = 0;
        if (!pool_alloc_page(vs, &pd_gpa))
            return 0;
        slot->pdpt[g] = pd_gpa | PTE_P | PTE_W;
        slot->pdpt_mask |= (uint8_t)(1u << g);
    }
    uint64_t *pd = (uint64_t *)eng_gpa_to_host(slot->pdpt[g] & ~0xFFFULL);
    uint32_t pdi = (ea_page >> 21) & 511u;
    if (!(pd[pdi] & PTE_P)) {
        uint64_t pt_gpa = 0;
        if (!pool_alloc_page(vs, &pt_gpa))
            return 0;
        pd[pdi] = pt_gpa | PTE_P | PTE_W;
        slot->pd_present_mask[g][pdi >> 6] |= 1ULL << (pdi & 63u);
    }
    uint64_t *pt = (uint64_t *)eng_gpa_to_host(pd[pdi] & ~0xFFFULL);
    uint32_t pti = (ea_page >> 12) & 511u;
    uint64_t old = pt[pti];
    uint64_t new_pte = (uint64_t)ra_page | PTE_P | (writable ? PTE_W : 0ULL);
    if ((old & PTE_P) && (old & ~0x60ULL) != new_pte)
        *upgraded = 1;
    if (!(old & PTE_P)) {
        int si = dr1_slot_index(vs, slot);
        if (si >= 0)
            tl_note_map(vs, si, ea_page);
    }
    pt[pti] = new_pte;
    if (out_pt)
        *out_pt = pt;
    return 1;
}

/* A fill needs at most one PD and one PT. Leave the faulting CR3 installed and
 * flush the victim's PCID before any of its recycled pages can be used in-guest. */
static void reclaim_shadow_space(X64VcpuState *vs, X64Cr3Slot *active) {
    X64Cr3Slot *cold = NULL;
    for (int i = 0; i < X64_HV_DR1_SLOTS; i++) {
        X64Cr3Slot *s = &vs->dr1_slots[i];
        if (s != active && s->pdpt_mask && (!cold || s->used_tick < cold->used_tick))
            cold = s;
    }
    if (cold) {
        reclaim_slot_pages(vs, cold);
        st_pool_evictions++;
        defer_tlbi(vs, slot_flush_bit(vs, cold), TLBI_PF_EXHAUST);
    } else {
        st_pool_resets++;
        reclaim_slot_pages(vs, &vs->real_root);
        for (int i = 0; i < X64_HV_DR1_SLOTS; i++)
            reclaim_slot_pages(vs, &vs->dr1_slots[i]);
        defer_tlbi(vs, X64_GFLUSH_ALL, TLBI_PF_EXHAUST);
    }
}

CPU *pt_hv_init(int sys) {
    (void)sys;
    if (!tb_info.denom)
        mach_timebase_info(&tb_info);
    pt_profile_on = env_on("PT_PROFILE");
    if (!hvf_disabled && !env_on("PT_NO_HVF")) {
        hv_return_t r = hv_vm_create(HV_VM_DEFAULT);
        if (r == HV_SUCCESS) {
            void *mem = mmap(NULL, X64_HV_ENG_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (mem == MAP_FAILED) {
                perror("hvf_x86_64: mmap eng");
                exit(1);
            }
            eng_host = (uint8_t *)mem;
            r = hv_vm_map(eng_host, X64_HV_ENG_GPA, X64_HV_ENG_SIZE,
                          HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
            if (r != HV_SUCCESS) {
                fprintf(stderr, "hvf_x86_64: hv_vm_map eng failed: 0x%x\n", r);
                exit(1);
            }
            hvf_active = 1;
            init_gdt_and_pd();
            ncpus = 1;
            attach_vcpu(0);
            CPU *c = (CPU *)(void *)(eng_host + ENG_CPU_OFF);
            memset(c, 0, sizeof *c);
            c->sys = sys;
            return c;
        }
        fprintf(stderr, "ptolemy: HVF unavailable (0x%x); falling back to userspace x86_64 JIT\n", r);
    }
    hvf_active = 0;
    ncpus = 1;
    CPU *c = calloc(1, sizeof *c);
    if (!c) {
        perror("calloc CPU");
        exit(1);
    }
    c->sys = sys;
    fallback_cpus[0] = c;
    return c;
}

CPU *pt_hv_add_cpu(void) {
    if (ncpus >= PT_SMP_MAX) {
        fprintf(stderr, "hvf_x86_64: maximum CPUs (%d) exceeded\n", PT_SMP_MAX);
        exit(1);
    }
    int idx = ncpus++;
    if (hvf_active) {
        CPU *c = (CPU *)(void *)(eng_host + ENG_CPU_OFF + (size_t)idx * ENG_CPU_STRIDE);
        memset(c, 0, sizeof *c);
        return c;
    }
    CPU *c = calloc(1, sizeof *c);
    if (!c) {
        perror("calloc CPU");
        exit(1);
    }
    fallback_cpus[idx] = c;
    return c;
}

void pt_hv_cpu_thread(int n) {
    if (hvf_active && n >= 0 && n < PT_SMP_MAX)
        attach_vcpu(n);
}

static void recompute_region_bounds_locked(void) {
    uint64_t gmin = UINT64_MAX, gmax = 0;
    uint32_t rmin = UINT32_MAX, rmax = 0;
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        const PtHvRegion *r = &regions[i];
        if (!r->active)
            continue;
        if (r->ro) {
            if (r->base < rmin)
                rmin = r->base;
            uint64_t end = (uint64_t)r->base + r->size;
            uint32_t end32 = end > UINT32_MAX ? UINT32_MAX : (uint32_t)end;
            if (end32 > rmax)
                rmax = end32;
        }
        if (r->has_guard) {
            if ((uint64_t)r->base < gmin)
                gmin = (uint64_t)r->base;
            uint64_t end = (uint64_t)r->base + r->size;
            if (end > gmax)
                gmax = end;
        }
    }
    atomic_store_explicit(&g_guard_min, gmin, memory_order_release);
    atomic_store_explicit(&g_guard_max, gmax, memory_order_release);
    atomic_store_explicit(&g_rom_min, rmin, memory_order_release);
    atomic_store_explicit(&g_rom_max, rmax, memory_order_release);
}

void pt_hv_map(void *host, uint32_t base, uint64_t size, int ro) {
    if ((base & (PT_HV_PAGE_SIZE - 1)) || (size & (PT_HV_PAGE_SIZE - 1))) {
        fprintf(stderr, "hvf_x86_64: unaligned map 0x%x size 0x%llx\n", base, (unsigned long long)size);
        exit(1);
    }
    size_t npages = (size_t)(size / PT_HV_PAGE_SIZE);
    uint8_t *prot = malloc(npages ? npages : 1);
    if (!prot) {
        perror("malloc region prot");
        exit(1);
    }
    memset(prot, ro ? 1 : 3, npages);
    void (*cb)(void) = NULL;
    pthread_mutex_lock(&region_lock);
    int placed = 0;
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        if (!regions[i].active) {
            regions[i].active = 1;
            regions[i].base = base;
            regions[i].size = size;
            regions[i].ro = ro;
            regions[i].prot = prot;
            regions[i].npages = npages;
            regions[i].has_guard = ro ? 1 : 0;
            recompute_region_bounds_locked();
            atomic_fetch_add(&prot_gen, 1);
            cb = protect_cb;
            placed = 1;
            break;
        }
    }
    pthread_mutex_unlock(&region_lock);
    if (!placed) {
        free(prot);
        fprintf(stderr, "hvf_x86_64: region table full\n");
        exit(1);
    }
    if (hvf_active) {
        hv_return_t r = hv_vm_map(host, (hv_gpaddr_t)base, (size_t)size,
                                  HV_MEMORY_READ | HV_MEMORY_EXEC | (ro ? 0 : HV_MEMORY_WRITE));
        if (r != HV_SUCCESS) {
            fprintf(stderr, "hvf_x86_64: hv_vm_map(0x%x, 0x%llx) failed: 0x%x\n", base, (unsigned long long)size, r);
            exit(1);
        }
        atomic_fetch_add(&global_pt_gen, 1);
    }
    if (cb)
        cb();
}

void pt_hv_unmap(uint32_t base, uint64_t size) {
    void (*cb)(void) = NULL;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        if (regions[i].active && regions[i].base == base && regions[i].size == size) {
            regions[i].active = 0;
            regions[i].has_guard = 0;
            free(regions[i].prot);
            regions[i].prot = NULL;
            regions[i].npages = 0;
            recompute_region_bounds_locked();
            atomic_fetch_add(&prot_gen, 1);
            cb = protect_cb;
            break;
        }
    }
    pthread_mutex_unlock(&region_lock);
    if (hvf_active) {
        hv_vm_unmap((hv_gpaddr_t)base, (size_t)size);
        atomic_fetch_add(&global_pt_gen, 1);
    }
    if (cb)
        cb();
}

int pt_hv_protect(uint64_t ipa, uint64_t size, unsigned prot) {
    if (!size || (ipa & (PT_HV_PAGE_SIZE - 1)) || (size & (PT_HV_PAGE_SIZE - 1)))
        return -1;
    int rc = -1;
    void (*cb)(void) = NULL;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        PtHvRegion *r = &regions[i];
        if (!r->active || ipa < r->base || ipa - r->base > r->size || size > r->size - (ipa - r->base))
            continue;
        size_t first = (size_t)((ipa - r->base) / PT_HV_PAGE_SIZE);
        size_t count = (size_t)(size / PT_HV_PAGE_SIZE);
        uint8_t val = (uint8_t)((prot & 1u) | (prot & 2u));
        memset(r->prot + first, val, count);
        if (val != 3 && !r->has_guard) {
            r->has_guard = 1;
            recompute_region_bounds_locked();
        }
        atomic_fetch_add(&prot_gen, 1);
        cb = protect_cb;
        rc = 0;
        break;
    }
    pthread_mutex_unlock(&region_lock);
    if (hvf_active && rc == 0) {
        hv_memory_flags_t flags = (prot & 1u ? (HV_MEMORY_READ | HV_MEMORY_EXEC) : 0) |
                                  (prot & 2u ? HV_MEMORY_WRITE : 0);
        if (hv_vm_protect((hv_gpaddr_t)ipa, (size_t)size, flags) != HV_SUCCESS)
            return -1;
        return 0;
    }
    if (cb)
        cb();
    return rc;
}

unsigned pt_hv_page_prot(uint64_t ipa) {
    unsigned res = 0;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        const PtHvRegion *r = &regions[i];
        if (!r->active || ipa < r->base || ipa - r->base >= r->size)
            continue;
        size_t page = (size_t)((ipa - r->base) / PT_HV_PAGE_SIZE);
        res = r->prot[page];
        break;
    }
    pthread_mutex_unlock(&region_lock);
    return res;
}

int pt_hv_has_regions(void) {
    int any = 0;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        if (regions[i].active) {
            any = 1;
            break;
        }
    }
    pthread_mutex_unlock(&region_lock);
    return any;
}

uint64_t pt_hv_prot_gen(void) {
    return atomic_load(&prot_gen);
}

void pt_hv_set_protect_cb(void (*cb)(void)) {
    pthread_mutex_lock(&region_lock);
    protect_cb = cb;
    pthread_mutex_unlock(&region_lock);
}

static int gpa_is_rom(uint32_t gpa) {
    int ro = 0;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_HV_MAX_REGIONS; i++) {
        const PtHvRegion *r = &regions[i];
        if (r->active && gpa >= r->base && (uint64_t)gpa - r->base < r->size) {
            ro = r->ro;
            break;
        }
    }
    pthread_mutex_unlock(&region_lock);
    return ro;
}

uint64_t pt_hv_cntvct(void) {
    uint64_t all = atomic_load(&shift_all);
    if (all != shift_mine)
        shift_mine = all;
    uint64_t now = mach_absolute_time();
    return now > shift_mine ? now - shift_mine : 0;
}

void pt_hv_vtimer_shift(uint64_t ns) {
    if (!tb_info.numer)
        mach_timebase_info(&tb_info);
    atomic_fetch_add(&shift_all, (uint64_t)((unsigned __int128)ns * tb_info.denom / tb_info.numer));
    shift_mine = atomic_load(&shift_all);
    sync_tsc_cal();
}

uint32_t pt_hv_mmio_ppc(uint32_t *lr) {
    if (!hvf_active || !cur_vcpu)
        return 0;
    if (lr)
        *lr = cur_vcpu->mmio_ppc_lr;
    return cur_vcpu->mmio_ppc_pc;
}

void pt_hv_stats(void) {
    if (hvf_active) {
        fprintf(stderr,
                "ptolemy: x86_64 hvf: vm_exits=%llu pf_fills=%llu pf_dsi=%llu ept_guard=%llu ept_mmio=%llu "
                "vmcalls=%llu cr3_switches=%llu pool_resets=%llu\n",
                (unsigned long long)atomic_load(&st_vm_exits), (unsigned long long)atomic_load(&st_pf_fills),
                (unsigned long long)atomic_load(&st_pf_dsi), (unsigned long long)atomic_load(&st_ept_guard),
                (unsigned long long)pt_x64_hvf_direct_mmio_count(), (unsigned long long)atomic_load(&st_vmcalls),
                (unsigned long long)atomic_load(&st_cr3_switches), (unsigned long long)atomic_load(&st_pool_resets));
        if (pt_profile_on) {
            uint64_t g_ns = prof_ticks_to_ns(atomic_load(&prof_guest_ticks));
            uint64_t h_ns = prof_ticks_to_ns(atomic_load(&prof_host_ticks));
            uint64_t e_ns = prof_ticks_to_ns(atomic_load(&prof_enter_ticks));
            uint64_t tot_ns = g_ns + h_ns + e_ns;
            double pct_div = tot_ns ? (double)tot_ns : 1.0;
            fprintf(stderr,
                    "ptolemy: x86_64 hvf profile: guest=%.1f ms (%.1f%%), host_exit=%.1f ms (%.1f%%), "
                    "enter_cr3=%.1f ms (%.1f%%) | VMCS_CTRL_CPU_BASED=0x%llx (CR3_LOAD_EXITING=%d)\n",
                    g_ns / 1e6, 100.0 * g_ns / pct_div, h_ns / 1e6, 100.0 * h_ns / pct_div, e_ns / 1e6,
                    100.0 * e_ns / pct_div, (unsigned long long)vmcs_ctrl_cpu_based,
                    !!(vmcs_ctrl_cpu_based & (1ULL << 15)));
            fprintf(stderr,
                    "ptolemy: x86_64 hvf mmu ops: cr3_switches=%llu pool_resets=%llu tlbi=%llu notify_mmu=%llu pcid=%d invpcid=%d fma3=%d\n",
                    (unsigned long long)atomic_load(&st_cr3_switches),
                    (unsigned long long)atomic_load(&st_pool_resets), (unsigned long long)atomic_load(&prof_tlbi_cnt),
                    (unsigned long long)atomic_load(&prof_notify_mmu_cnt), hvf_pcid_enabled, hvf_invpcid_enabled,
                    hvf_fma3_enabled);
            uint64_t tlbi_ns = prof_ticks_to_ns(atomic_load(&prof_tlbi_ticks));
            uint64_t tlbi_n = atomic_load(&prof_tlbi_cnt);
            fprintf(stderr,
                    "ptolemy: x86_64 hvf tlb: tlbi_total=%.2f ms (avg %.3f us) tlbie_unmap=%.2f ms tlbie_code=%.2f ms "
                    "tlbie_scans=%llu tlbie_listed=%llu tlbie_noop=%llu invpcid_one=%llu invpcid_all=%llu lazy_pcids=%llu | "
                    "root_inits=%llu pt_gen_invalidations=%llu pool_evictions=%llu pool_resets=%llu\n",
                    tlbi_ns / 1e6, tlbi_n ? (tlbi_ns / 1e3) / (double)tlbi_n : 0.0,
                    prof_ticks_to_ns(atomic_load(&prof_tlbie_unmap_ticks)) / 1e6,
                    prof_ticks_to_ns(atomic_load(&prof_tlbie_code_ticks)) / 1e6,
                    (unsigned long long)atomic_load(&prof_tlbie_scans),
                    (unsigned long long)atomic_load(&prof_tlbie_listed),
                    (unsigned long long)atomic_load(&prof_tlbie_noop),
                    (unsigned long long)atomic_load(&prof_invpcid_one),
                    (unsigned long long)atomic_load(&prof_invpcid_all),
                    (unsigned long long)atomic_load(&prof_lazy_pcids),
                    (unsigned long long)atomic_load(&st_root_inits),
                    (unsigned long long)atomic_load(&st_pt_gen_invalidations),
                    (unsigned long long)atomic_load(&st_pool_evictions),
                    (unsigned long long)atomic_load(&st_pool_resets));
            fprintf(stderr, "ptolemy: x86_64 hvf tlbi sites:");
            for (int i = 0; i < TLBI_SITES; i++)
                fprintf(stderr, " %s=%llu", tlbi_site_names[i], (unsigned long long)atomic_load(&prof_tlbi_site[i]));
            fprintf(stderr, "\n");
            fprintf(stderr, "ptolemy: x86_64 hvf guest flushes: armed=%llu merged=%llu |",
                    (unsigned long long)atomic_load(&prof_gflush_armed),
                    (unsigned long long)atomic_load(&prof_gflush_merged));
            for (int i = 0; i < TLBI_SITES; i++)
                fprintf(stderr, " %s=%llu", tlbi_site_names[i], (unsigned long long)atomic_load(&prof_gflush_site[i]));
            fprintf(stderr, "\n");
            for (int i = 0; i < PROF_CAT_COUNT; i++) {
                uint64_t cnt = atomic_load(&prof_cat_cnt[i]);
                if (!cnt)
                    continue;
                uint64_t ns = prof_ticks_to_ns(atomic_load(&prof_cat_ticks[i]));
                fprintf(stderr, "  %-18s count=%10llu  total=%9.2f ms  avg=%7.3f us\n", prof_cat_names[i],
                        (unsigned long long)cnt, ns / 1e6, (ns / 1e3) / (double)cnt);
            }
        }
    }
    pt_x64_jit_stats();
}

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

static uint64_t read_le_buf(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = n - 1; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static void write_le_buf(uint8_t *p, int n, uint64_t v) {
    for (int i = 0; i < n; i++, v >>= 8)
        p[i] = (uint8_t)v;
}

static void flush_vcpu_dirty_slots(CPU *c, X64VcpuState *vs, const X64MemSite *ms) {
    for (int s = 0; s < 6; s++) {
        if (ms->slot_guest[s] >= 0 && ms->slot_dirty[s]) {
            uint64_t v = 0;
            hv_vcpu_read_register(vs->vcpu, kPoolHvReg[s], &v);
            c->gpr[ms->slot_guest[s]] = (uint32_t)v;
        }
    }
    if (ms->vr_has_dirty) {
        uint8_t fpbuf[4096];
        memset(fpbuf, 0, sizeof fpbuf);
        if (hv_vcpu_read_fpstate(vs->vcpu, fpbuf, sizeof fpbuf) == HV_SUCCESS) {
            for (int s = 0; s < X64_VR_CACHE_SLOTS; s++) {
                if (ms->vr_slot_guest[s] >= 0 && ms->vr_slot_dirty[s]) {
                    if (ms->xmm_is_fpr)
                        memcpy(&c->fpr[ms->vr_slot_guest[s]], fpbuf + 160 + 16 * (6 + s), 8);
                    else
                        memcpy(c->vr[ms->vr_slot_guest[s]], fpbuf + 160 + 16 * (6 + s), 16);
                }
            }
        }
    }
}

static inline const X64MemSite *lookup_mem_site(X64VcpuState *vs, uint64_t rip) {
    uint32_t gen = pt_x64_jit_code_gen();
    uint32_t idx = (uint32_t)((rip >> 2) & (X64_MS_CACHE_SZ - 1u));
    if (vs->ms_cache[idx].gen == gen && vs->ms_cache[idx].rip == rip)
        return vs->ms_cache[idx].ms;
    const X64MemSite *ms = pt_x64_jit_find_mem_site(rip);
    if (ms) {
        vs->ms_cache[idx].rip = rip;
        vs->ms_cache[idx].gen = gen;
        vs->ms_cache[idx].ms = ms;
    }
    return ms;
}

int pt_x64_hvf_enter(CPU *c, uint64_t entry_gva, int64_t budget) {
    int prof = __builtin_expect(pt_profile_on, 0);
    uint64_t t_enter0 = prof ? mach_absolute_time() : 0;
    X64VcpuState *vs = vcpu_for_cpu(c);
    X64SharedArea *sh = shared_for_idx(vs->idx);
    cur_vcpu = vs;

    vs->current_cr3 = sh->cur_cr3;
    if (sh->tramp_pending) {
        /* A trampoline armed before the last return never ran (RIP is about to be replaced): redo it. */
        sh->tramp_pending = 0;
        atomic_store_explicit(&vs->gflush_mask, X64_GFLUSH_ALL, memory_order_relaxed);
    }
    int need_tlbi = 0;
    X64Cr3Slot *slot = active_root_for(c, vs, &need_tlbi);
    uint64_t want_gcr3 = slot_guest_cr3(slot);
    if (vs->current_cr3 != want_gcr3) {
        uint64_t vmcs_cr3 = slot_vmcs_cr3(slot);
        vs->current_cr3 = want_gcr3;
        sh->cur_cr3 = want_gcr3;
        hv_vcpu_write_register(vs->vcpu, HV_X86_CR3, vmcs_cr3);
        hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CR3, vmcs_cr3);
        if (!hvf_pcid_enabled)
            need_tlbi = 1;
        atomic_fetch_add(&st_cr3_switches, 1);
    }
    if (need_tlbi)
        defer_tlbi(vs, X64_GFLUSH_ALL, TLBI_ENTER);

    uint64_t want_rbp = pt_x64_hvf_cpu_gva(c);
    uint64_t want_r12 = pt_x64_hvf_shared_gva(c, NULL);
    uint64_t want_rsp = X64_HV_ENG_GPA + ENG_STACK_OFF + (uint64_t)(vs->idx + 1) * ENG_STACK_STRIDE;
    if (vs->last_rbp != want_rbp) {
        vs->last_rbp = want_rbp;
        hv_vcpu_write_register(vs->vcpu, HV_X86_RBP, want_rbp);
    }
    if (vs->last_r12 != want_r12) {
        vs->last_r12 = want_r12;
        hv_vcpu_write_register(vs->vcpu, HV_X86_R12, want_r12);
    }
    if (vs->last_rsp != want_rsp) {
        vs->last_rsp = want_rsp;
        hv_vcpu_write_register(vs->vcpu, HV_X86_RSP, want_rsp);
    }
    hv_vcpu_write_register(vs->vcpu, HV_X86_R13, (uint64_t)budget);
    hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, entry_gva);
    vs->mmio_burst = 0;
    if (prof)
        atomic_fetch_add_explicit(&prof_enter_ticks, mach_absolute_time() - t_enter0, memory_order_relaxed);

    for (;;) {
        drain_hvf_pending_tlbie(vs);
        atomic_store_explicit(&vs->running, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&vs->pending_tlbie_all, memory_order_seq_cst) ||
            atomic_load_explicit(&vs->pending_tlbie_mask, memory_order_seq_cst)) {
            atomic_store_explicit(&vs->running, 0, memory_order_seq_cst);
            continue;
        }
        if (atomic_load_explicit(&vs->gflush_mask, memory_order_relaxed))
            arm_guest_flush(vs, sh);
        pt_smp_run_begin();
    fast_reenter:;
        uint64_t t_run0 = prof ? mach_absolute_time() : 0;
        hv_return_t r = hv_vcpu_run_until(vs->vcpu, HV_DEADLINE_FOREVER);
        uint64_t t_exit0 = prof ? mach_absolute_time() : 0;
        if (prof)
            atomic_fetch_add_explicit(&prof_guest_ticks, t_exit0 - t_run0, memory_order_relaxed);
        atomic_store_explicit(&vs->running, 0, memory_order_seq_cst);
        uint64_t reason = 0;
        hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_EXIT_REASON, &reason);
        reason &= 0xFFFFu;
        uint64_t id_r11 = 0;
        if (reason == VMX_REASON_VMCALL)
            hv_vcpu_read_register(vs->vcpu, HV_X86_R11, &id_r11);

        if (r != HV_SUCCESS) {
            pt_smp_run_end(1);
            fprintf(stderr, "hvf_x86_64: hv_vcpu_run_until failed: 0x%x\n", r);
            exit(1);
        }
        /* Preemptions / external interrupts: never exit mid-block or contend on smp_lock unless a peer
         * queued a pending TLB invalidation; the next block prologue polls c->irq coherently in memory. */
        if (reason == VMX_REASON_IRQ || reason == VMX_REASON_VMX_TIMER_EXPIRED) {
            atomic_fetch_add(&st_vm_exits, 1);
            if (prof)
                prof_record(reason == VMX_REASON_IRQ ? PROF_IRQ : PROF_TIMER, t_exit0);
            if (!atomic_load_explicit(&vs->pending_tlbie_all, memory_order_acquire) &&
                !atomic_load_explicit(&vs->pending_tlbie_mask, memory_order_acquire) &&
                !atomic_load_explicit(&vs->gflush_mask, memory_order_relaxed)) {
                atomic_store_explicit(&vs->running, 1, memory_order_seq_cst);
                if (!atomic_load_explicit(&vs->pending_tlbie_all, memory_order_seq_cst) &&
                    !atomic_load_explicit(&vs->pending_tlbie_mask, memory_order_seq_cst))
                    goto fast_reenter;
                atomic_store_explicit(&vs->running, 0, memory_order_seq_cst);
            }
            pt_smp_run_end(0);
            continue;
        }
        /* Fast CPU-private VMCALLs (touch only caller's own CPU struct): handle without acquiring global smp_lock. */
        if (reason == VMX_REASON_VMCALL &&
            (id_r11 == X64_VMCALL_FP_HELPER || id_r11 == X64_VMCALL_SGL2DBL || id_r11 == X64_VMCALL_DBL2SGL)) {
            atomic_fetch_add(&st_vm_exits, 1);
            atomic_fetch_add(&st_vmcalls, 1);
            vs->mmio_burst = 0;
            uint64_t rip = 0, ilen = 3;
            hv_vcpu_read_register(vs->vcpu, HV_X86_RIP, &rip);
            hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_VMEXIT_INSTR_LEN, &ilen);
            int vm_cat = PROF_VMCALL_OTHER;
            if (id_r11 == X64_VMCALL_FP_HELPER) {
                uint64_t insn = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &insn);
                pt_x64_jit_fp_helper(c, (uint32_t)insn);
                vm_cat = PROF_VMCALL_FP_HELPER;
            } else if (id_r11 == X64_VMCALL_SGL2DBL) {
                uint64_t w = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &w);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, pt_x64_jit_sgl2dbl((uint32_t)w));
                vm_cat = PROF_VMCALL_SGL2DBL;
            } else {
                uint64_t bval = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &bval);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, pt_x64_jit_dbl2sgl(c, bval));
                vm_cat = PROF_VMCALL_DBL2SGL;
            }
            hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
            if (prof)
                prof_record(vm_cat, t_exit0);
            /* Re-enter guest without pt_smp_run_end/begin (still in SMP_RUN); drain_hvf_pending_tlbie needs smp_lock
             * only if a peer queued a tlbie, in which case we fall through to normal lock acquisition. */
            if (!atomic_load_explicit(&vs->pending_tlbie_all, memory_order_acquire) &&
                !atomic_load_explicit(&vs->pending_tlbie_mask, memory_order_acquire) &&
                !atomic_load_explicit(&vs->gflush_mask, memory_order_relaxed)) {
                atomic_store_explicit(&vs->running, 1, memory_order_seq_cst);
                if (!atomic_load_explicit(&vs->pending_tlbie_all, memory_order_seq_cst) &&
                    !atomic_load_explicit(&vs->pending_tlbie_mask, memory_order_seq_cst))
                    goto fast_reenter;
                atomic_store_explicit(&vs->running, 0, memory_order_seq_cst);
            }
            pt_smp_run_end(0);
            continue;
        }
        pt_smp_run_end(reason == VMX_REASON_VMCALL && id_r11 == X64_VMCALL_EXIT);
        atomic_fetch_add(&st_vm_exits, 1);

        if (reason == VMX_REASON_VMCALL) {
            vs->mmio_burst = 0;
            atomic_fetch_add(&st_vmcalls, 1);
            if (id_r11 == X64_VMCALL_EXIT) {
                int jx = c->jit_exit;
                if (prof) {
                    int cat = (jx >= 1 && jx <= 6) ? (PROF_VMCALL_EXIT_OTHER + jx) : PROF_VMCALL_EXIT_OTHER;
                    prof_record(cat, t_exit0);
                }
                return jx;
            }
            uint64_t rip = 0, ilen = 3;
            hv_vcpu_read_register(vs->vcpu, HV_X86_RIP, &rip);
            hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_VMEXIT_INSTR_LEN, &ilen);
            int vm_cat = PROF_VMCALL_OTHER;
            switch (id_r11) {
            case X64_VMCALL_SLOW_LD: {
                uint64_t ea = 0, bytes = 0, ppc_pc = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &ea);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &bytes);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDX, &ppc_pc);
                c->pc = (uint32_t)ppc_pc;
                uint64_t val = 0;
                int fault = ppc_ld(c, (uint32_t)ea, (int)bytes, &val);
                if (!fault)
                    c->jit_link = val;
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, (uint64_t)(uint32_t)fault);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_SLOW_LD;
                break;
            }
            case X64_VMCALL_SLOW_ST: {
                uint64_t ea = 0, bytes = 0, ppc_pc = 0, val = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &ea);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &bytes);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDX, &ppc_pc);
                hv_vcpu_read_register(vs->vcpu, HV_X86_R8, &val);
                c->pc = (uint32_t)ppc_pc;
                int fault = ppc_st(c, (uint32_t)ea, (int)bytes, val);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, (uint64_t)(uint32_t)fault);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_SLOW_ST;
                break;
            }
            case X64_VMCALL_FP_HELPER: {
                uint64_t insn = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &insn);
                pt_x64_jit_fp_helper(c, (uint32_t)insn);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_FP_HELPER;
                break;
            }
            case X64_VMCALL_SGL2DBL: {
                uint64_t w = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &w);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, pt_x64_jit_sgl2dbl((uint32_t)w));
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_SGL2DBL;
                break;
            }
            case X64_VMCALL_DBL2SGL: {
                uint64_t b = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &b);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, pt_x64_jit_dbl2sgl(c, b));
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_DBL2SGL;
                break;
            }
            case X64_VMCALL_VMX_HELPER: {
                uint64_t insn = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &insn);
                int ok = pt_x64_jit_vmx_helper(c, (uint32_t)insn);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, (uint64_t)(uint32_t)ok);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_VMX_HELPER;
                break;
            }
            case X64_VMCALL_MFTB: {
                uint64_t spr = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &spr);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, pt_x64_jit_mftb(c, (int)spr));
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_MFTB;
                break;
            }
            case X64_VMCALL_MTDEC: {
                uint64_t val = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &val);
                pt_x64_jit_mtdec(c, (uint32_t)val);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_MTDEC;
                break;
            }
            case X64_VMCALL_LSWX: {
                uint64_t ea = 0, d = 0, ppc_pc = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &ea);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &d);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDX, &ppc_pc);
                c->pc = (uint32_t)ppc_pc;
                int fault = pt_x64_jit_lswx(c, (uint32_t)ea, (uint32_t)d);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, (uint64_t)(uint32_t)fault);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_LSWX;
                break;
            }
            case X64_VMCALL_STSWX: {
                uint64_t ea = 0, d = 0, ppc_pc = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &ea);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &d);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDX, &ppc_pc);
                c->pc = (uint32_t)ppc_pc;
                int fault = pt_x64_jit_stswx(c, (uint32_t)ea, (uint32_t)d);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, (uint64_t)(uint32_t)fault);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_STSWX;
                break;
            }
            case X64_VMCALL_TLBIE: {
                uint64_t ea = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &ea);
                uint32_t ea32 = (uint32_t)ea;
                uint64_t t_u0 = prof ? mach_absolute_time() : 0;
                ppc_tlb_invalidate(c, ea32);
                c->icbi_lea = 0;
                uint32_t set = (ea32 >> 12) & 63u;
                uint64_t cleared = tlbie_set_all_slots(vs, set);
                if (prof)
                    atomic_fetch_add_explicit(&prof_tlbie_unmap_ticks, mach_absolute_time() - t_u0,
                                              memory_order_relaxed);
                uint64_t ret = flush_slot_pcids(vs, sh, cleared, TLBI_TLBIE_FALLBACK);
                if (pt_smp_cpus() > 1) {
                    pt_x64_hvf_queue_tlbie(c, set, 0);
                    sh->tlbie_sync_needed = 1;
                }
                uint64_t t_c0 = prof ? mach_absolute_time() : 0;
                if (pt_x64_jit_tlbie_code_check(c, ea32))
                    ret |= X64_TLBIE_RET_EXIT;
                if (prof)
                    atomic_fetch_add_explicit(&prof_tlbie_code_ticks, mach_absolute_time() - t_c0,
                                              memory_order_relaxed);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, ret);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_TLBIE;
                break;
            }
            case X64_VMCALL_TLBSYNC: {
                sh->tlbie_sync_needed = 0;
                pt_x64_hvf_tlbsync(c);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_TLBSYNC;
                break;
            }
            case X64_VMCALL_MTDBAT: {
                uint64_t spr = 0, val = 0;
                hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &spr);
                hv_vcpu_read_register(vs->vcpu, HV_X86_RSI, &val);
                uint32_t b0 = 0, n0 = 0, b1 = 0, n1 = 0;
                int rc = pt_x64_jit_apply_mtdbat(c, (uint32_t)spr, (uint32_t)val, &b0, &n0, &b1, &n1);
                uint64_t ret = rc ? X64_TLBIE_RET_EXIT : 0;
                if (rc == 0 && (n0 || n1)) {
                    uint64_t cleared = 0;
                    uint32_t ranges[2][2] = {{b0, n0}, {b1, n1}};
                    for (int r_idx = 0; r_idx < 2; r_idx++) {
                        if (!ranges[r_idx][1])
                            continue;
                        for (int s = 0; s < X64_HV_DR1_SLOTS; s++) {
                            if (vs->dr1_slots[s].pt_gen &&
                                unmap_va_range(&vs->dr1_slots[s], ranges[r_idx][0], ranges[r_idx][1]))
                                cleared |= 1ULL << s;
                        }
                    }
                    if (cleared)
                        ret |= flush_slot_pcids(vs, sh, cleared, TLBI_MTDBAT);
                }
                hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, ret);
                hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ilen);
                vm_cat = PROF_VMCALL_MTDBAT;
                break;
            }
            default:
                fprintf(stderr, "hvf_x86_64: unknown vmcall id=%llu at rip=0x%llx\n", (unsigned long long)id_r11,
                        (unsigned long long)rip);
                exit(3);
            }
            if (prof)
                prof_record(vm_cat, t_exit0);
            continue;
        }

        if (reason == VMX_REASON_EXC_NMI) {
            vs->mmio_burst = 0;
            uint64_t info = 0, err = 0, qual = 0, rip = 0;
            hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_VMEXIT_IRQ_INFO, &info);
            hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_VMEXIT_IRQ_ERROR, &err);
            hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_EXIT_QUALIFIC, &qual);
            hv_vcpu_read_register(vs->vcpu, HV_X86_RIP, &rip);
            uint32_t vec = (uint32_t)(info & 0xFFu);
            if (vec == 14 && qual < (1ULL << 32)) {
                uint32_t ea = (uint32_t)qual;
                int is_write = (err >> 1) & 1;
                uint32_t ra = ea;
                int wr = 1;
                uint32_t why = 0;
                if (c->msr & MSR_DR)
                    why = pt_xlate(c, ea, is_write, !!(c->msr & MSR_PR), &ra, &wr);
                if (why == 0) {
                    uint64_t gcr3 = sh->cur_cr3;
                    if (gcr3 != slot_guest_cr3(slot) || slot->pt_gen != vs->pt_gen) {
                        X64Cr3Slot *gslot = slot_for_cr3(vs, gcr3);
                        if (gslot) {
                            slot = gslot;
                            vs->current_cr3 = gcr3;
                        } else {
                            slot = active_root_for(c, vs, &need_tlbi);
                            uint64_t vmcs_cr3 = slot_vmcs_cr3(slot);
                            vs->current_cr3 = sh->cur_cr3 = slot_guest_cr3(slot);
                            hv_vcpu_write_register(vs->vcpu, HV_X86_CR3, vmcs_cr3);
                            hv_vmx_vcpu_write_vmcs(vs->vcpu, VMCS_GUEST_CR3, vmcs_cr3);
                            defer_tlbi(vs, X64_GFLUSH_ALL, TLBI_PF_SWITCH);
                        }
                    }
                    int upgraded = 0;
                    uint64_t *pt = NULL;
                    if (!hv_map_4k(vs, slot, ea & ~0xFFFu, ra & ~0xFFFu, wr, &upgraded, &pt)) {
                        reclaim_shadow_space(vs, slot);
                        if (!hv_map_4k(vs, slot, ea & ~0xFFFu, ra & ~0xFFFu, wr, &upgraded, &pt)) {
                            fprintf(stderr, "hvf_x86_64: shadow PT allocation failed after reclaim on vCPU %d\n",
                                    vs->idx);
                            exit(3);
                        }
                    } else if (upgraded || (err & 1))
                        defer_tlbi(vs, slot_flush_bit(vs, slot), TLBI_PF_UPGRADE);
                    if ((c->msr & MSR_DR) && pt) {
                        uint32_t ea_page = ea >> 12;
                        int hit = -1;
                        for (int k = 0; k < 4; k++) {
                            if (vs->pf_next_page[k] == ea_page && vs->pf_next_shift[k]) {
                                hit = k;
                                break;
                            }
                        }
                        if (hit < 0) {
                            uint32_t pos = vs->pf_next_pos++ & 3u;
                            vs->pf_next_page[pos] = ea_page < 0xFFFFFu ? ea_page + 1u : 0xFFFFFFFFu;
                            vs->pf_next_shift[pos] = 2u;
                        } else {
                            uint32_t count = (1u << vs->pf_next_shift[hit]) - 1u;
                            uint32_t pti0 = ea_page & 511u;
                            uint32_t max_d = 511u - pti0;
                            if (count > max_d)
                                count = max_d;
                            uint64_t gmin = atomic_load_explicit(&g_guard_min, memory_order_acquire);
                            uint64_t gmax = atomic_load_explicit(&g_guard_max, memory_order_acquire);
                            int si = dr1_slot_index(vs, slot);
                            int pr = !!(c->msr & MSR_PR);
                            uint32_t last_page = ea_page;
                            for (uint32_t d = 1; d <= count; d++) {
                                uint32_t next_pti = pti0 + d;
                                if (pt[next_pti] & PTE_P)
                                    break;
                                uint32_t next_page = ea_page + d;
                                uint32_t next_ea = next_page << 12;
                                uint32_t next_ra = next_ea;
                                int next_wr = 1;
                                if (pt_xlate_probe(c, next_ea, is_write, pr, &next_ra, &next_wr) != 0)
                                    break;
                                uint32_t next_ra_page = next_ra & ~0xFFFu;
                                if (!pmem_write(c, next_ra_page, 1))
                                    break;
                                if (next_ra_page < gmax && (uint64_t)next_ra_page + 4096u > gmin)
                                    break;
                                pt[next_pti] = (uint64_t)next_ra_page | PTE_P | (next_wr ? PTE_W : 0ULL);
                                if (si >= 0)
                                    tl_note_map(vs, si, next_ea);
                                last_page = next_page;
                            }
                            vs->pf_next_page[hit] = last_page < 0xFFFFFu ? last_page + 1u : 0xFFFFFFFFu;
                            if (last_page > ea_page) {
                                if (vs->pf_next_shift[hit] < 4u)
                                    vs->pf_next_shift[hit]++;
                            } else {
                                vs->pf_next_shift[hit] = 2u;
                            }
                        }
                    }
                    atomic_fetch_add(&st_pf_fills, 1);
                    if (prof)
                        prof_record((upgraded || (err & 1)) ? PROF_PF_PROT : PROF_PF_FILL, t_exit0);
                    continue;
                }
                const X64MemSite *ms = lookup_mem_site(vs, rip);
                if (!ms) {
                    fprintf(stderr, "hvf_x86_64: #PF without mem site at rip=0x%llx ea=0x%08x\n",
                            (unsigned long long)rip, ea);
                    exit(3);
                }
                flush_vcpu_dirty_slots(c, vs, ms);
                if (why & 0x08000000u) {
                    uint32_t va_page = ea & ~0xFFFu;
                    uint64_t cleared = 0;
                    for (int s = 0; s < X64_HV_DR1_SLOTS; s++) {
                        if (vs->dr1_slots[s].pt_gen && unmap_va_page(&vs->dr1_slots[s], va_page))
                            cleared |= 1ULL << s;
                    }
                    if (cleared)
                        defer_tlbi(vs, cleared, TLBI_DSI);
                }
                c->pc = ms->ppc_pc;
                c->icount += ms->icount_done + 1;
                ppc_mmu_fault(c, ea, is_write, why);
                atomic_fetch_add(&st_pf_dsi, 1);
                if (prof)
                    prof_record(PROF_PF_DSI, t_exit0);
                return 4; /* X64_EXIT_FAULT */
            }
            uint64_t rdi = 0, rcx = 0;
            hv_vcpu_read_register(vs->vcpu, HV_X86_RDI, &rdi);
            hv_vcpu_read_register(vs->vcpu, HV_X86_RCX, &rcx);
            fprintf(stderr, "hvf_x86_64: unexpected guest exception vec=%u err=0x%llx qual=0x%llx rip=0x%llx rdi=0x%llx rcx=0x%llx ppc_pc=%08x\n",
                    vec, (unsigned long long)err, (unsigned long long)qual, (unsigned long long)rip,
                    (unsigned long long)rdi, (unsigned long long)rcx, c->pc);
            exit(3);
        }

        if (reason == VMX_REASON_EPT_VIOLATION) {
            uint64_t gpa = 0, rip = 0;
            hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_GUEST_PHYSICAL_ADDRESS, &gpa);
            hv_vcpu_read_register(vs->vcpu, HV_X86_RIP, &rip);

            uint64_t gmin = atomic_load_explicit(&g_guard_min, memory_order_relaxed);
            uint64_t gmax = atomic_load_explicit(&g_guard_max, memory_order_relaxed);
            if (c->env_guard && gpa >= gmin && gpa < gmax) {
                vs->mmio_burst = 0;
                uint64_t qual = 0, gva = 0;
                hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_EXIT_QUALIFIC, &qual);
                hv_vmx_vcpu_read_vmcs(vs->vcpu, VMCS_RO_GUEST_LIN_ADDR, &gva);
                int is_write = (qual & 2) != 0;
                int g = c->env_guard(c, (uint32_t)gpa, gva, is_write, rip, 0);
                if (g > 0) {
                    atomic_fetch_add(&st_ept_guard, 1);
                    if (prof)
                        prof_record(PROF_EPT_GUARD, t_exit0);
                    continue;
                }
                if (g < 0) {
                    fprintf(stderr, "hvf_x86_64: guarded access failed at GPA=0x%llx rip=0x%llx\n",
                            (unsigned long long)gpa, (unsigned long long)rip);
                    c->halted = 1;
                    c->exit_code = 1;
                    if (prof)
                        prof_record(PROF_EPT_GUARD, t_exit0);
                    return 4;
                }
            }

            const X64MemSite *ms = lookup_mem_site(vs, rip);
            if (!ms) {
                fprintf(stderr, "hvf_x86_64: EPT violation without mem site at rip=0x%llx gpa=0x%llx\n",
                        (unsigned long long)rip, (unsigned long long)gpa);
                exit(3);
            }
            if (ms->is_rmw || ms->bytes == 16) {
                vs->mmio_burst = 0;
                flush_vcpu_dirty_slots(c, vs, ms);
                c->pc = ms->ppc_pc;
                c->icount += ms->icount_done;
                if (prof)
                    prof_record(PROF_EPT_MMIO, t_exit0);
                return 3; /* X64_EXIT_INTERP */
            }
            int32_t mmio_d = (int32_t)(ms->ppc_pc - vs->mmio_last_pc);
            if (mmio_d >= -32 && mmio_d <= 32) {
                /* A long transfer can span many bounded interpreter batches. Don't
                 * pay another 16 exits to rediscover the same port and instruction. */
                vs->mmio_burst++;
                if (vs->mmio_burst >= 16u ||
                    (vs->mmio_burst >= 2u && rip == vs->mmio_hot_rip && gpa == vs->mmio_hot_gpa &&
                     ms->ppc_pc == vs->mmio_ppc_pc)) {
                    vs->mmio_hot_rip = rip;
                    vs->mmio_hot_gpa = gpa;
                    vs->mmio_burst = 0;
                    flush_vcpu_dirty_slots(c, vs, ms);
                    c->pc = ms->ppc_pc;
                    c->icount += ms->icount_done;
                    if (prof)
                        prof_record(PROF_EPT_MMIO, t_exit0);
                    return 7; /* X64_EXIT_MMIO_BURST */
                }
            } else {
                vs->mmio_last_pc = ms->ppc_pc;
                vs->mmio_burst = 1u;
            }
            atomic_fetch_add(&st_ept_mmio, 1);
            vs->mmio_ppc_pc = ms->ppc_pc;
            vs->mmio_ppc_lr = c->lr;

            if (gpa < (1ULL << 32)) {
                uint32_t pa = (uint32_t)gpa;
                uint8_t buf[8] = {0};
                if (ms->is_load) {
                    uint8_t *ram_p = pmem_at(c, pa, ms->bytes, 0);
                    if (ram_p)
                        memcpy(buf, ram_p, ms->bytes);
                    else if (c->env_mmio)
                        c->env_mmio(c, pa, buf, ms->bytes, 0);
                    else
                        memset(buf, 0xFF, (size_t)ms->bytes);
                    uint64_t val = ms->byte_rev ? read_le_buf(buf, ms->bytes) : read_be_buf(buf, ms->bytes);
                    hv_vcpu_write_register(vs->vcpu, HV_X86_RAX, ms->bytes == 2 ? (val & 0xFFFFULL) : val);
                } else {
                    uint32_t rmin = atomic_load_explicit(&g_rom_min, memory_order_relaxed);
                    uint32_t rmax = atomic_load_explicit(&g_rom_max, memory_order_relaxed);
                    if (pa >= rmin && pa < rmax && gpa_is_rom(pa)) {
                        /* Real hardware / interp ignores writes to read-only ROM regions. */
                    } else {
                        uint64_t rcx = 0;
                        hv_vcpu_read_register(vs->vcpu, HV_X86_RCX, &rcx);
                        if (ms->byte_rev)
                            write_le_buf(buf, ms->bytes, rcx);
                        else
                            write_be_buf(buf, ms->bytes, rcx);
                        uint8_t *ram_p = pmem_at(c, pa, ms->bytes, 1);
                        if (ram_p)
                            memcpy(ram_p, buf, ms->bytes);
                        else if (c->env_mmio)
                            c->env_mmio(c, pa, buf, ms->bytes, 1);
                    }
                }
            }
            hv_vcpu_write_register(vs->vcpu, HV_X86_RIP, rip + ms->insn_len);
            if (prof)
                prof_record(PROF_EPT_MMIO, t_exit0);
            continue;
        }

        if (prof)
            prof_record(PROF_OTHER, t_exit0);

        uint64_t rip = 0;
        hv_vcpu_read_register(vs->vcpu, HV_X86_RIP, &rip);
        fprintf(stderr, "hvf_x86_64: unexpected VMEXIT reason=%llu rip=0x%llx ppc_pc=%08x\n",
                (unsigned long long)reason, (unsigned long long)rip, c->pc);
        exit(3);
    }
}
#endif /* __x86_64__ */
