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
    X64_VMCALL_DBL2SGL = 5
};

typedef struct {
    uint64_t rip;
    uint8_t insn_len;
    uint8_t is_load;
    uint8_t bytes;
    uint8_t sign_ext;
    uint8_t byte_rev;
    uint8_t is_fp;
    uint8_t fp_reg;
    uint8_t pad;
    uint32_t ppc_pc;
    uint32_t icount_done;
    int8_t slot_guest[6];
    uint8_t slot_dirty[6];
} X64MemSite;

void pt_hv_set_disabled(int disabled);
int pt_x64_hvf_active(void);
void *pt_x64_hvf_code_buf(size_t *out_size, int64_t *out_delta);
uint64_t pt_x64_hvf_cpu_gva(const CPU *c);
uint64_t pt_x64_hvf_shared_gva(const CPU *c, void **out_host);
void pt_x64_hvf_notify_mmu(CPU *c, int flush_all_cr3, int tlbie_only);
int pt_x64_hvf_enter(CPU *c, uint64_t entry_gva, int64_t budget);

const X64MemSite *pt_x64_jit_find_mem_site(uint64_t rip);
void pt_x64_jit_fp_helper(CPU *c, uint32_t in);
uint64_t pt_x64_jit_sgl2dbl(uint32_t w);
uint32_t pt_x64_jit_dbl2sgl(uint64_t b);

void pt_x64_jit_stats(void);
void pt_x64_jit_flush(void);
#endif
