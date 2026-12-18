/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Execution backend abstraction: ARM64 HVF/JIT on Apple Silicon, C interpreter fallback on non-ARM64 hosts. */
#pragma once
#include "ppc.h"
#include <stdint.h>

#if defined(__arm64__) || defined(__aarch64__)
#define PT_EXEC_HAS_HVF_JIT 1
#define PT_EXEC_HAS_X86_64_JIT 0
#elif defined(__x86_64__)
#define PT_EXEC_HAS_HVF_JIT 0
#define PT_EXEC_HAS_X86_64_JIT 1
#else
#define PT_EXEC_HAS_HVF_JIT 0
#define PT_EXEC_HAS_X86_64_JIT 0
#endif

CPU *pt_hv_init(int sys);
CPU *pt_hv_add_cpu(void);
void pt_hv_cpu_thread(int n);
void pt_hv_map(void *host, uint32_t base, uint64_t size, int ro);
void pt_hv_unmap(uint32_t base, uint64_t size);
int pt_hv_protect(uint64_t ipa, uint64_t size, unsigned prot);
uint64_t pt_hv_cntvct(void);
void pt_hv_vtimer_shift(uint64_t ns);
void pt_hv_stats(void);
uint32_t pt_hv_mmio_ppc(uint32_t *lr);

extern int jit_stats_on;
void jit_run(CPU *c);
void jit_snap(void);
void jit_prof_stall(uint64_t gap_ns);
void jit_prof_session(void);

#if !PT_EXEC_HAS_HVF_JIT
/* Software page-protection and region generation queries for non-HVF builds (prot bit 1: read, bit 2: write). */
unsigned pt_hv_page_prot(uint64_t ipa);
int pt_hv_has_regions(void);
uint64_t pt_hv_prot_gen(void);
void pt_hv_set_protect_cb(void (*cb)(void));
#endif

#if PT_EXEC_HAS_X86_64_JIT
enum {
    X64_VMCALL_EXIT = 0,
    X64_VMCALL_SLOW_LD = 1,
    X64_VMCALL_SLOW_ST = 2,
    X64_VMCALL_FP_HELPER = 3,
    X64_VMCALL_SGL2DBL = 4,
    X64_VMCALL_DBL2SGL = 5,
    X64_VMCALL_VMX_HELPER = 6,
    X64_VMCALL_MFTB = 7,
    X64_VMCALL_MTDEC = 8,
    X64_VMCALL_LSWX = 9,
    X64_VMCALL_STSWX = 10,
    X64_VMCALL_TLBIE = 11,
    X64_VMCALL_TLBSYNC = 12,
    X64_VMCALL_MTDBAT = 13
};

/* X64_VMCALL_TLBIE result in RAX: bit 0 = leave the block (code invalidated); bit 1 = run in-guest
 * INVPCID with X64SharedArea.invpcid_type/invpcid_desc (only when pt_x64_hvf_has_invpcid()). */
enum { X64_TLBIE_RET_EXIT = 1, X64_TLBIE_RET_INVPCID = 2 };
#define X64_CR3_NOFLUSH (1ULL << 63)

enum { X64_VR_CACHE_SLOTS = 10, X64_L1_ENTRIES = 8192, X64_L2_SETS = 32768, X64_L2_WAYS = 4, X64_HV_DR1_SLOTS = 64 };

typedef struct {
    uint64_t key;
    uint64_t code;
} X64L1Entry;

typedef struct {
    uint64_t key_lo;
    uint32_t key_hi;
    uint32_t pad;
    uint64_t code;
    uint64_t pad2;
} X64L2Entry;

typedef struct {
    _Alignas(16) uint8_t rev16[16];
    _Alignas(16) uint8_t rev32[16];
    _Alignas(16) uint8_t rev64[16];
    _Alignas(16) uint8_t mask15[16];
    _Alignas(16) uint8_t mask31[16];
    _Alignas(16) uint8_t mask7[16];
    _Alignas(16) uint8_t allff[16];
    _Alignas(16) uint8_t sign8[16];
    _Alignas(16) uint8_t sign16[16];
    _Alignas(16) uint8_t sign32[16];
    _Alignas(16) uint8_t abs32_le[16];
    _Alignas(16) uint8_t exp32_le[16];
    _Alignas(16) uint8_t min_norm32_le[16];
    _Alignas(16) uint8_t max_fin32_le[16];
    _Alignas(16) uint8_t fma_tie_mask[16];
    _Alignas(16) uint8_t fma_tie_val[16];
    _Alignas(16) uint8_t lvsl_base[16];
    _Alignas(16) uint8_t lvsr_base[16];
    _Alignas(16) uint8_t pack_b_lo[16];
    _Alignas(16) uint8_t pack_b_hi[16];
    _Alignas(16) uint8_t pack_h_lo[16];
    _Alignas(16) uint8_t pack_h_hi[16];
    _Alignas(16) uint8_t mask8_lo[16];
    _Alignas(16) uint8_t mask16_lo[16];
    _Alignas(16) uint8_t two16_f32[16];
    _Alignas(16) uint8_t two31_f32[16];
    _Alignas(16) uint8_t two32_f32[16];
    _Alignas(16) uint8_t one_f32[16];
    _Alignas(16) uint8_t sign64[16];
    _Alignas(16) uint8_t abs64[16];
} X64VmxConsts;

static inline void pt_x64_init_vmx_consts(X64VmxConsts *v) {
    static const uint8_t r16[16] = {1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14};
    static const uint8_t r32[16] = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
    static const uint8_t r64[16] = {7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8};
    static const uint8_t pbl[16] = {1, 3, 5, 7, 9, 11, 13, 15, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    static const uint8_t pbh[16] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 1, 3, 5, 7, 9, 11, 13, 15};
    static const uint8_t phl[16] = {2, 3, 6, 7, 10, 11, 14, 15, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    static const uint8_t phh[16] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 2, 3, 6, 7, 10, 11, 14, 15};
    memcpy(v->rev16, r16, 16);
    memcpy(v->rev32, r32, 16);
    memcpy(v->rev64, r64, 16);
    memset(v->mask15, 0x0F, 16);
    memset(v->mask31, 0x1F, 16);
    memset(v->mask7, 0x07, 16);
    memset(v->allff, 0xFF, 16);
    memset(v->sign8, 0x80, 16);
    memcpy(v->pack_b_lo, pbl, 16);
    memcpy(v->pack_b_hi, pbh, 16);
    memcpy(v->pack_h_lo, phl, 16);
    memcpy(v->pack_h_hi, phh, 16);
    for (int i = 0; i < 8; i++) {
        v->sign16[2 * i] = 0x00;
        v->sign16[2 * i + 1] = 0x80;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t s32 = 0x80000000u, a32 = 0x7FFFFFFFu, e32 = 0x7F800000u;
        uint32_t mn32 = 0x00800000u, mf32 = 0x7F7FFFFFu;
        uint32_t m16 = 0x0000FFFFu, t16 = 0x47800000u, t31 = 0x4F000000u, t32 = 0x4F800000u, f1 = 0x3F800000u;
        memcpy(v->sign32 + 4 * i, &s32, 4);
        memcpy(v->abs32_le + 4 * i, &a32, 4);
        memcpy(v->exp32_le + 4 * i, &e32, 4);
        memcpy(v->min_norm32_le + 4 * i, &mn32, 4);
        memcpy(v->max_fin32_le + 4 * i, &mf32, 4);
        memcpy(v->mask16_lo + 4 * i, &m16, 4);
        memcpy(v->two16_f32 + 4 * i, &t16, 4);
        memcpy(v->two31_f32 + 4 * i, &t31, 4);
        memcpy(v->two32_f32 + 4 * i, &t32, 4);
        memcpy(v->one_f32 + 4 * i, &f1, 4);
    }
    for (int i = 0; i < 8; i++) {
        v->mask8_lo[2 * i] = 0xFF;
        v->mask8_lo[2 * i + 1] = 0x00;
    }
    for (int i = 0; i < 2; i++) {
        uint64_t tm = 0x1FFFFFFFull, tv = 0x10000000ull;
        memcpy(v->fma_tie_mask + 8 * i, &tm, 8);
        memcpy(v->fma_tie_val + 8 * i, &tv, 8);
    }
    for (int i = 0; i < 16; i++) {
        v->lvsl_base[i] = (uint8_t)i;
        v->lvsr_base[i] = (uint8_t)(16 + i);
    }
    for (int i = 0; i < 2; i++) {
        uint64_t s64 = UINT64_C(0x8000000000000000), a64 = UINT64_C(0x7FFFFFFFFFFFFFFF);
        memcpy(v->sign64 + 8 * i, &s64, 8);
        memcpy(v->abs64 + 8 * i, &a64, 8);
    }
}

typedef struct {
    _Atomic uint64_t rd_gen;
    _Atomic uint64_t wr_gen;
    uint64_t l1_epoch;
    uint64_t pad;
    _Alignas(16) X64VmxConsts vmx;
    X64L1Entry l1[X64_L1_ENTRIES];
    uint64_t l2_base;
    uint64_t l2_epoch;
    uint64_t real_cr3;
    uint64_t cur_cr3;
    uint64_t vs_ok;
    uint32_t srgen_ok;
    uint32_t const_tag_bits;
    uint32_t tlbie_sync_needed;
    uint32_t mxcsr_default;
    uint64_t tsc_base;
    uint64_t mat_base;
    uint64_t tsc_to_mat_mul;
    uint32_t mxcsr_rm[4];
    uint64_t vs_cr3[X64_HV_DR1_SLOTS];
    uint32_t vs_pr[X64_HV_DR1_SLOTS];
    _Alignas(16) uint32_t vs_sr[X64_HV_DR1_SLOTS][16];
    _Alignas(16) uint64_t invpcid_desc[2];
    uint64_t invpcid_type;
    /* Deferred in-guest TLB flush: the host points RIP at the JIT's flush trampoline, which INVPCIDs with
     * tramp_desc/tramp_type, clears tramp_pending, then resumes at tramp_rip with R11 and RFLAGS intact. */
    _Alignas(16) uint64_t tramp_desc[2];
    uint64_t tramp_type;
    uint64_t tramp_rip;
    uint64_t tramp_r11;
    uint32_t tramp_pending;
    uint32_t ras_pc[16];
    uint64_t ras_host[16];
    uint32_t ras_idx;
} X64SharedArea;

typedef struct {
    uint64_t rip;
    uint8_t insn_len;
    uint8_t is_load;
    uint8_t bytes;
    uint8_t sign_ext;
    uint8_t byte_rev;
    uint8_t is_fp;
    uint8_t fp_reg;
    uint8_t is_rmw;
    uint32_t ppc_pc;
    uint32_t icount_done;
    int8_t slot_guest[6];
    uint8_t slot_dirty[6];
    int8_t vr_slot_guest[X64_VR_CACHE_SLOTS];
    uint8_t vr_slot_dirty[X64_VR_CACHE_SLOTS];
    uint8_t vr_has_dirty;
    uint8_t xmm_is_fpr;
} X64MemSite;

void pt_hv_set_disabled(int disabled);
int pt_x64_hvf_active(void);
int pt_x64_hvf_has_fma3(void);
int pt_x64_hvf_has_pcid(void);
int pt_x64_hvf_has_invpcid(void);
void pt_x64_hvf_set_flush_tramp(uint64_t gva, uint32_t len);
/* Lifetime TLB flush counts: kernel hv_vcpu_invalidate_tlb, in-guest INVPCID after TLBIE/MTDBAT, trampolines. */
void pt_x64_hvf_flush_counts(uint64_t *kernel, uint64_t *inline_invpcid, uint64_t *tramp);
void pt_x64_hvf_pool_counts(uint64_t *fills, uint64_t *evictions, uint64_t *resets);
uint64_t pt_x64_hvf_direct_mmio_count(void);
void *pt_x64_hvf_code_buf(size_t *out_size, int64_t *out_delta);
void *pt_x64_hvf_l2_buf(const CPU *c, uint64_t *out_gva);
void pt_x64_hvf_get_tsc_cal(uint64_t *tsc_base, uint64_t *mat_base, uint64_t *mul);
uint64_t pt_x64_hvf_cpu_gva(const CPU *c);
uint64_t pt_x64_hvf_shared_gva(const CPU *c, void **out_host);
void pt_x64_hvf_notify_mmu(CPU *c, int flush_all_cr3, int tlbie_only);
void pt_x64_hvf_queue_tlbie(const CPU *sender, uint32_t set, int all);
void pt_x64_hvf_tlbsync(CPU *c);
int pt_x64_hvf_enter(CPU *c, uint64_t entry_gva, int64_t budget);
void pt_x64_hvf_kick(const CPU *c);

const X64MemSite *pt_x64_jit_find_mem_site(uint64_t rip);
uint32_t pt_x64_jit_code_gen(void);
void pt_x64_jit_fp_helper(CPU *c, uint32_t in);
uint64_t pt_x64_jit_sgl2dbl(uint32_t w);
uint32_t pt_x64_jit_dbl2sgl(const CPU *c, uint64_t b);
int pt_x64_jit_vmx_helper(CPU *c, uint32_t in);
uint32_t pt_x64_jit_mftb(CPU *c, int spr);
void pt_x64_jit_mtdec(CPU *c, uint32_t val);
int pt_x64_jit_lswx(CPU *c, uint32_t ea, uint32_t d);
int pt_x64_jit_stswx(CPU *c, uint32_t ea, uint32_t d);
int pt_x64_jit_tlbie_code_check(CPU *c, uint32_t ea);
int pt_x64_jit_apply_mtdbat(CPU *c, uint32_t spr, uint32_t s, uint32_t *b0, uint32_t *n0, uint32_t *b1,
                            uint32_t *n1);

void pt_x64_jit_stats(void);
void pt_x64_fp_stats(void);
void pt_x64_jit_flush(void);
void pt_x64_jit_get_icbi_stats(uint64_t *flushes, uint64_t *kept, uint64_t *killed);
#endif
