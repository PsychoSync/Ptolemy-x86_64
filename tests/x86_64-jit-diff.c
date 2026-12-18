/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Differential & coherency test suite for the x86_64 userspace JIT vs epicycle/interp.c. */
#include "exec_backend.h"
#include "ppc.h"
#include <assert.h>
#include <math.h>
#include <sys/mman.h>
#include <time.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    RAM_BYTES = 512 * 1024,
    CODE_BASE = 0x10000u,
    DATA_BASE = 0x20000u,
    VRAM_BASE = 0x40000u,
    HTAB_BASE = 0x60000u,
    MAX_STEPS = 1000000
};

int sys_call(CPU *c) {
    if (c->gpr[0] == 0xDEAD0001u) {
        c->halted = 1;
        return 0;
    }
    ppc_exception(c, 0xC00, c->pc, 0);
    return 0;
}

static inline uint32_t insn_d(uint32_t op, uint32_t d, uint32_t a, int32_t imm) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((uint32_t)imm & 0xFFFFu);
}

static inline uint32_t insn_x(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t xo, int rc) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((xo & 0x3FFu) << 1) |
           (uint32_t)(rc & 1);
}

static inline uint32_t insn_xo(uint32_t d, uint32_t a, uint32_t b, int oe, uint32_t xo, int rc) {
    return (31u << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((uint32_t)(oe & 1) << 10) |
           ((xo & 0x1FFu) << 1) | (uint32_t)(rc & 1);
}

static inline uint32_t insn_rlw(uint32_t op, uint32_t s, uint32_t a, uint32_t sh, uint32_t mb, uint32_t me, int rc) {
    return (op << 26) | ((s & 31) << 21) | ((a & 31) << 16) | ((sh & 31) << 11) | ((mb & 31) << 6) |
           ((me & 31) << 1) | (uint32_t)(rc & 1);
}

static inline uint32_t insn_a(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t xo, int rc) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((c & 31) << 6) |
           ((xo & 31u) << 1) | (uint32_t)(rc & 1);
}

static inline uint32_t insn_b(int32_t li_bytes, int aa, int lk) {
    return (18u << 26) | ((uint32_t)li_bytes & 0x03FFFFFCu) | ((uint32_t)(aa & 1) << 1) | (uint32_t)(lk & 1);
}

static inline uint32_t insn_bc(uint32_t bo, uint32_t bi, int32_t bd_bytes, int aa, int lk) {
    return (16u << 26) | ((bo & 31) << 21) | ((bi & 31) << 16) | ((uint32_t)bd_bytes & 0xFFFCu) |
           ((uint32_t)(aa & 1) << 1) | (uint32_t)(lk & 1);
}

static inline uint32_t insn_xl(uint32_t bo, uint32_t bi, uint32_t xo, int lk) {
    return (19u << 26) | ((bo & 31) << 21) | ((bi & 31) << 16) | ((xo & 0x3FFu) << 1) | (uint32_t)(lk & 1);
}

static uint32_t insn_mfspr(uint32_t d, uint32_t spr) {
    uint32_t s = ((spr & 31u) << 5) | ((spr >> 5) & 31u);
    return (31u << 26) | ((d & 31) << 21) | (s << 11) | (339u << 1);
}

static uint32_t insn_mtspr(uint32_t spr, uint32_t s) {
    uint32_t f = ((spr & 31u) << 5) | ((spr >> 5) & 31u);
    return (31u << 26) | ((s & 31) << 21) | (f << 11) | (467u << 1);
}

static uint32_t insn_halt_seq[3];

static void __attribute__((constructor)) init_halt_seq(void) {
    insn_halt_seq[0] = insn_d(15, 0, 0, (int32_t)(int16_t)0xDEADu); /* lis r0, 0xDEAD */
    insn_halt_seq[1] = insn_d(24, 0, 0, 0x0001);                     /* ori r0, r0, 1 */
    insn_halt_seq[2] = 17u << 26 | 2u;                               /* sc */
}

static void write_insns(uint8_t *ram, uint32_t addr, const uint32_t *insns, size_t n) {
    for (size_t i = 0; i < n; i++)
        wbe32(ram + addr + 4 * i, insns[i]);
}

static void write_insns_halt(uint8_t *ram, uint32_t addr, const uint32_t *insns, size_t n) {
    write_insns(ram, addr, insns, n);
    write_insns(ram, addr + (uint32_t)(4 * n), insn_halt_seq, 3);
}

static inline uint32_t insn_v(uint32_t d, uint32_t a, uint32_t b, uint32_t xo, int rc) {
    return (4u << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | (xo & 0x7FFu) |
           ((uint32_t)(rc & 1) << 10);
}

static inline uint32_t insn_va(uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t low) {
    return (4u << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((c & 31) << 6) | (low & 63u);
}

static void install_vec_stubs(uint8_t *ram) {
    static const uint32_t vecs[] = {0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700, 0x800, 0x900, 0xC00, 0xD00, 0xF20};
    for (size_t i = 0; i < sizeof vecs / sizeof vecs[0]; i++)
        write_insns(ram, vecs[i], insn_halt_seq, 3);
}

static uint8_t *alloc_ram(void) {
    void *p = NULL;
    assert(posix_memalign(&p, 4096, RAM_BYTES) == 0 && p != NULL);
    memset(p, 0, RAM_BYTES);
    return (uint8_t *)p;
}

static void init_cpu_common(CPU *c, uint8_t *ram, void (*setup)(CPU *, uint8_t *)) {
    memset(c, 0, sizeof *c);
    memset(ram, 0, RAM_BYTES);
    c->mem = ram;
    c->preg[0] = (PRegion){0, RAM_BYTES, ram, 0};
    c->npreg = 1;
    c->sys = 1;
    c->spr[287] = 0x80030102u; /* 7447A */
    c->msr = MSR_FP | MSR_VEC;
    c->pc = CODE_BASE;
    install_vec_stubs(ram);
    if (setup)
        setup(c, ram);
}

static uint64_t f64_bits(double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    return b;
}

static void assert_cpu_equal(const char *name, const CPU *ref, const CPU *dut, const uint8_t *ref_ram,
                             const uint8_t *dut_ram) {
    if (ref->halted != dut->halted) {
        fprintf(stderr, "FAIL [%s]: halted ref=%d dut=%d\n", name, ref->halted, dut->halted);
        abort();
    }
    if (ref->pc != dut->pc || ref->icount != dut->icount || ref->msr != dut->msr || ref->lr != dut->lr ||
        ref->ctr != dut->ctr || ref->so != dut->so || ref->ca != dut->ca || ref->ov != dut->ov ||
        xer_get(ref) != xer_get(dut) || cr_get(ref) != cr_get(dut) ||
        ref->spr[SPR_SRR0] != dut->spr[SPR_SRR0] || ref->spr[SPR_SRR1] != dut->spr[SPR_SRR1] ||
        ref->spr[SPR_DAR] != dut->spr[SPR_DAR] || ref->spr[SPR_DSISR] != dut->spr[SPR_DSISR] ||
        ref->fpscr != dut->fpscr) {
        fprintf(stderr,
                "FAIL [%s]: scalar state mismatch:\n"
                "  pc      ref=%08x dut=%08x\n"
                "  icount  ref=%llu dut=%llu\n"
                "  msr     ref=%08x dut=%08x\n"
                "  cr      ref=%08x dut=%08x\n"
                "  lr      ref=%08x dut=%08x  ctr ref=%08x dut=%08x\n"
                "  xer     ref=%08x dut=%08x (so=%u/%u ca=%u/%u ov=%u/%u)\n"
                "  srr0    ref=%08x dut=%08x  srr1 ref=%08x dut=%08x\n"
                "  dar     ref=%08x dut=%08x  dsisr ref=%08x dut=%08x\n"
                "  fpscr   ref=%08x dut=%08x\n",
                name, ref->pc, dut->pc, (unsigned long long)ref->icount, (unsigned long long)dut->icount, ref->msr,
                dut->msr, cr_get(ref), cr_get(dut), ref->lr, dut->lr, ref->ctr, dut->ctr, xer_get(ref),
                xer_get(dut), ref->so, dut->so, ref->ca, dut->ca, ref->ov, dut->ov, ref->spr[SPR_SRR0],
                dut->spr[SPR_SRR0], ref->spr[SPR_SRR1], dut->spr[SPR_SRR1], ref->spr[SPR_DAR], dut->spr[SPR_DAR],
                ref->spr[SPR_DSISR], dut->spr[SPR_DSISR], ref->fpscr, dut->fpscr);
        abort();
    }
    for (int i = 0; i < 32; i++) {
        if (ref->gpr[i] != dut->gpr[i]) {
            fprintf(stderr, "FAIL [%s]: r%d ref=%08x dut=%08x (pc=%08x)\n", name, i, ref->gpr[i], dut->gpr[i],
                    ref->pc);
            abort();
        }
    }
    for (int i = 0; i < 32; i++) {
        uint64_t rb = f64_bits(ref->fpr[i]), db = f64_bits(dut->fpr[i]);
        if (rb != db) {
            fprintf(stderr, "FAIL [%s]: f%d ref=%016llx dut=%016llx\n", name, i, (unsigned long long)rb,
                    (unsigned long long)db);
            abort();
        }
    }
    if (ref->vscr != dut->vscr) {
        fprintf(stderr, "FAIL [%s]: vscr ref=%08x dut=%08x\n", name, ref->vscr, dut->vscr);
        abort();
    }
    for (int i = 0; i < 32; i++) {
        if (memcmp(ref->vr[i], dut->vr[i], 16) != 0) {
            fprintf(stderr, "FAIL [%s]: v%d ref=", name, i);
            for (int k = 0; k < 16; k++)
                fprintf(stderr, "%02x", ref->vr[i][k]);
            fprintf(stderr, " dut=");
            for (int k = 0; k < 16; k++)
                fprintf(stderr, "%02x", dut->vr[i][k]);
            fprintf(stderr, "\n");
            abort();
        }
    }
    if (memcmp(ref_ram, dut_ram, RAM_BYTES) != 0) {
        for (size_t off = 0; off < RAM_BYTES; off += 4) {
            if (memcmp(ref_ram + off, dut_ram + off, 4) != 0) {
                fprintf(stderr, "FAIL [%s]: RAM mismatch at %06zx ref=%08x dut=%08x\n", name, off,
                        be32(ref_ram + off), be32(dut_ram + off));
                abort();
            }
        }
    }
}

static CPU *g_ref, *g_dut;
static uint8_t *g_ref_ram, *g_dut_ram;
static int g_use_hvf;

static void run_diff(const char *name, const uint32_t *insns, size_t ninsns, void (*setup)(CPU *, uint8_t *),
                     int flush_first) {
    if (flush_first)
        pt_x64_jit_flush();

    init_cpu_common(g_ref, g_ref_ram, setup);
    memcpy(g_dut, g_ref, sizeof *g_dut);
    memcpy(g_dut_ram, g_ref_ram, RAM_BYTES);
    g_dut->mem = g_dut_ram;
    g_dut->preg[0] = (PRegion){0, RAM_BYTES, g_dut_ram, 0};
    if (insns && ninsns) {
        write_insns_halt(g_ref_ram, CODE_BASE, insns, ninsns);
        write_insns_halt(g_dut_ram, CODE_BASE, insns, ninsns);
    }

    int steps = 0;
    while (!g_ref->halted && steps++ < MAX_STEPS)
        interp_step(g_ref);
    ppc_fp_settle(g_ref);
    if (!g_ref->halted) {
        fprintf(stderr, "FAIL [%s]: interpreter did not halt within %d steps (pc=%08x)\n", name, MAX_STEPS, g_ref->pc);
        abort();
    }

    jit_run(g_dut);
    assert_cpu_equal(name, g_ref, g_dut, g_ref_ram, g_dut_ram);
}

/* --- Seed helpers --- */
static void seed_int_regs(CPU *c, uint8_t *ram) {
    (void)ram;
    c->gpr[1] = DATA_BASE + 0x1000u;
    c->gpr[2] = 0x80000000u;
    c->gpr[3] = 0x7FFFFFFFu;
    c->gpr[4] = 0xFFFFFFFFu;
    c->gpr[5] = 0x12345678u;
    c->gpr[6] = 0x87654321u;
    c->gpr[7] = 0u;
    c->gpr[8] = 1u;
    c->gpr[9] = 31u;
    c->gpr[10] = 32u;
    c->gpr[11] = 63u;
    c->gpr[12] = 0x80000001u;
    c->gpr[13] = DATA_BASE + 0x100u;
    c->gpr[14] = 0xFEDCBA98u;
    c->gpr[15] = 17u;
}

static void test_carry_ops_and_64bit_neg(void) {
    /* Verify all 6 carry-consuming ops with explicit CA=0 and CA=1, OE=0/1, Rc=0/1,
     * plus GCC's 64-bit negation (subfic lo, lo, 0; subfze hi, hi). */
    const uint32_t vals[4] = {0u, 1u, 0xFFFFFFFFu, 0x80000000u};
    for (int ca = 0; ca <= 1; ca++) {
        for (int vi = 0; vi < 4; vi++) {
            uint32_t va = vals[vi];
            uint32_t vb = 0x12345679u;
            uint32_t prog[32];
            size_t n = 0;
            static const int xos[6] = {138, 202, 234, 136, 200, 232};
            for (int k = 0; k < 6; k++) {
                for (int oe = 0; oe <= 1; oe++) {
                    n = 0;
                    prog[n++] = insn_d(14, 20, 0, 0);
                    prog[n++] = insn_d(15, 16, 0, (int16_t)(va >> 16));
                    prog[n++] = insn_d(24, 16, 16, (uint16_t)va);
                    prog[n++] = insn_d(15, 17, 0, (int16_t)(vb >> 16));
                    prog[n++] = insn_d(24, 17, 17, (uint16_t)vb);
                    /* Set CA cleanly without relying on prior test state */
                    if (ca == 0)
                        prog[n++] = insn_d(12, 21, 20, 1);  /* addic r21, r20(0), 1 -> CA=0 */
                    else
                        prog[n++] = insn_d(8, 21, 20, 0);   /* subfic r21, r20(0), 0 -> CA=1 */
                    prog[n++] = insn_xo(22, 16, 17, oe, xos[k], 1);
                    /* Repeat with Rc=0 */
                    if (ca == 0)
                        prog[n++] = insn_d(12, 21, 20, 1);
                    else
                        prog[n++] = insn_d(8, 21, 20, 0);
                    prog[n++] = insn_xo(23, 16, 17, oe, xos[k], 0);
                    char label[64];
                    snprintf(label, sizeof label, "carry_xo%d_ca%d_v%d_oe%d", xos[k], ca, vi, oe);
                    run_diff(label, prog, n, NULL, 1);
                }
            }
        }
    }

    /* Explicit 64-bit signed negation: subfic r5, r5, 0; subfze r4, r4 */
    static const struct {
        uint32_t hi, lo;
        const char *tag;
    } neg_cases[] = {
            {0x00000000u, 50u, "neg64_pos"},
            {0x00000000u, 0u, "neg64_zero"},
            {0xFFFFFFFFu, (uint32_t)-50, "neg64_neg"},
            {0x80000000u, 0u, "neg64_int64min"},
            {0x12345678u, 0x00000000u, "neg64_hi_only"},
    };
    for (size_t i = 0; i < sizeof neg_cases / sizeof neg_cases[0]; i++) {
        uint32_t hi = neg_cases[i].hi, lo = neg_cases[i].lo;
        const uint32_t prog[] = {
                insn_d(15, 4, 0, (int16_t)(hi >> 16)),
                insn_d(24, 4, 4, (uint16_t)hi),
                insn_d(15, 5, 0, (int16_t)(lo >> 16)),
                insn_d(24, 5, 5, (uint16_t)lo),
                insn_d(8, 5, 5, 0),            /* subfic r5, r5, 0 */
                insn_xo(4, 4, 0, 0, 200, 0),    /* subfze r4, r4 */
                insn_d(8, 6, 5, 0),            /* negate back: subfic r6, r5, 0 */
                insn_xo(7, 4, 0, 0, 200, 1),    /* subfze. r7, r4 */
        };
        run_diff(neg_cases[i].tag, prog, sizeof prog / sizeof prog[0], NULL, 1);
    }
}

static void test_integer_alu(void) {
    const uint32_t prog[] = {
            insn_d(14, 16, 0, -1),          /* li r16, -1 */
            insn_d(15, 17, 16, 0x1234),     /* addis r17, r16, 0x1234 */
            insn_d(12, 18, 3, 1),           /* addic r18, r3, 1 (CA=0) */
            insn_d(13, 19, 4, 1),           /* addic. r19, r4, 1 (CA=1, cr0) */
            insn_d(8, 20, 5, -1),           /* subfic r20, r5, -1 */
            insn_xo(21, 3, 8, 1, 266, 1),   /* addo. r21, r3, r8 (SO=0 -> SO=1!) */
            insn_xo(22, 5, 6, 0, 266, 1),   /* add. r22, r5, r6 (keeps sticky SO=1) */
            insn_xo(23, 2, 4, 1, 40, 1),    /* subfo. r23, r2, r4 */
            insn_xo(24, 5, 6, 0, 10, 1),    /* addc. r24, r5, r6 */
            insn_xo(25, 5, 6, 0, 138, 1),   /* adde. r25, r5, r6 */
            insn_xo(26, 2, 0, 1, 104, 1),   /* nego. r26, r2 (INT32_MIN neg -> OV=1) */
            insn_xo(27, 4, 0, 0, 234, 1),   /* addme. r27, r4 */
            insn_xo(28, 7, 0, 0, 202, 1),   /* addze. r28, r7 */
            insn_xo(29, 5, 6, 0, 8, 1),     /* subfc. r29, r5, r6 */
            insn_xo(30, 5, 6, 0, 136, 1),   /* subfe. r30, r5, r6 */
            insn_xo(31, 4, 0, 0, 232, 1),   /* subfme. r31, r4 */
            insn_xo(16, 7, 0, 0, 200, 1),   /* subfze. r16, r7 */
            insn_d(7, 17, 14, -777),        /* mulli r17, r14, -777 */
            insn_xo(18, 14, 5, 1, 235, 1),  /* mullwo. r18, r14, r5 */
            insn_xo(19, 14, 5, 0, 75, 1),   /* mulhw. r19, r14, r5 */
            insn_xo(20, 14, 5, 0, 11, 1),   /* mulhwu. r20, r14, r5 */
            insn_xo(21, 2, 4, 1, 491, 1),   /* divwo. INT32_MIN / -1 */
            insn_xo(22, 5, 7, 1, 491, 1),   /* divwo. x / 0 */
            insn_xo(23, 4, 15, 0, 459, 1),  /* divwu. 0xFFFFFFFF / 17 */
            insn_xo(24, 5, 7, 1, 459, 1),   /* divwu. x / 0 */
    };
    run_diff("int_alu_so_mul_div", prog, sizeof prog / sizeof prog[0], seed_int_regs, 1);

    const uint32_t logic_shift[] = {
            insn_d(28, 16, 14, 0x5A5A),     /* andi. */
            insn_d(29, 17, 14, 0xA5A5),     /* andis. */
            insn_d(24, 18, 7, 0x1234),      /* ori */
            insn_d(25, 19, 18, 0xABCD),     /* oris */
            insn_d(26, 20, 19, 0x5555),     /* xori */
            insn_d(27, 21, 20, 0xFFFF),     /* xoris */
            insn_x(31, 5, 22, 6, 28, 1),    /* and. */
            insn_x(31, 5, 23, 6, 60, 1),    /* andc. */
            insn_x(31, 5, 24, 6, 444, 1),   /* or. */
            insn_x(31, 5, 25, 6, 412, 1),   /* orc. */
            insn_x(31, 5, 26, 6, 316, 1),   /* xor. */
            insn_x(31, 5, 27, 6, 476, 1),   /* nand. */
            insn_x(31, 5, 28, 6, 124, 1),   /* nor. */
            insn_x(31, 5, 29, 6, 284, 1),   /* eqv. */
            insn_x(31, 5, 30, 0, 954, 1),   /* extsb. */
            insn_x(31, 6, 31, 0, 922, 1),   /* extsh. */
            insn_x(31, 7, 16, 0, 26, 1),    /* cntlzw. (0) */
            insn_x(31, 2, 17, 0, 26, 1),    /* cntlzw. (0x80000000) */
            insn_x(31, 5, 18, 9, 24, 1),    /* slw. (31) */
            insn_x(31, 5, 19, 10, 24, 1),   /* slw. (32 -> 0) */
            insn_x(31, 6, 20, 9, 536, 1),   /* srw. (31) */
            insn_x(31, 6, 21, 10, 536, 1),  /* srw. (32 -> 0) */
            insn_x(31, 2, 22, 10, 792, 1),  /* sraw. (>= 32, neg) */
            insn_x(31, 6, 23, 15, 792, 1),  /* sraw. (17, neg) */
            insn_x(31, 5, 24, 15, 792, 1),  /* sraw. (17, pos) */
            insn_x(31, 6, 25, 0, 824, 1),   /* srawi. sh=0 (clears CA!) */
            insn_x(31, 6, 26, 17, 824, 1),  /* srawi. sh=17 (sets CA) */
            insn_rlw(21, 14, 27, 13, 25, 6, 1),  /* rlwinm. wrap mask mb>me */
            insn_rlw(21, 5, 28, 0, 8, 8, 1),     /* rlwinm. mb==me */
            insn_rlw(20, 5, 27, 7, 20, 10, 1),   /* rlwimi. wrap mask */
            insn_rlw(23, 14, 29, 15, 28, 4, 1),  /* rlwnm. reg sh=17 */
    };
    run_diff("logic_shift_rotate", logic_shift, sizeof logic_shift / sizeof logic_shift[0], seed_int_regs, 1);
}

static void test_cr_spr_branch(void) {
    const uint32_t prog[] = {
            insn_d(11, 0, 2, -1),               /* cmpwi cr0, r2, -1 */
            insn_d(10, 4, 2, 1),                /* cmplwi cr1, r2, 1 */
            insn_x(31, 8, 5, 6, 0, 0),          /* cmp cr2, r5, r6 */
            insn_x(31, 12, 5, 6, 32, 0),        /* cmpl cr3, r5, r6 */
            insn_xl(2, 9, 257, 0),              /* crand 2, 9, 1 */
            insn_xl(3, 8, 193, 0),              /* crxor 3, 8, 8 (clear) */
            insn_xl(4, 12, 289, 0),             /* creqv 4, 12, 12 (set) */
            insn_xl(5, 9, 129, 0),              /* crandc */
            insn_xl(6, 9, 225, 0),              /* crnand */
            insn_xl(7, 9, 33, 0),               /* crnor */
            insn_xl(8, 9, 449, 0),              /* cror */
            insn_xl(9, 10, 417, 0),             /* crorc */
            (19u << 26) | (28u << 21) | (8u << 16) | 0u, /* mcrf cr7, cr2 */
            insn_x(31, 16, 0, 0, 19, 0),        /* mfcr r16 */
            (31u << 26) | (5u << 21) | (0x5Au << 12) | (144u << 1), /* mtcrf 0x5A, r5 */
            insn_x(31, 17, 0, 0, 19, 0),        /* mfcr r17 */
            insn_mtspr(8, 5),                   /* mtlr r5 */
            insn_mfspr(18, 8),                  /* mflr r18 */
            insn_d(14, 19, 0, 10),              /* li r19, 10 */
            insn_mtspr(9, 19),                  /* mtctr r19 */
            /* Small loop: sum r20 += CTR while bdnz */
            insn_d(14, 20, 0, 0),               /* li r20, 0 */
            /* +21 loop: */
            insn_mfspr(21, 9),                  /* mfctr r21 */
            insn_xo(20, 20, 21, 0, 266, 0),     /* add r20, r20, r21 */
            insn_bc(16, 0, -8, 0, 0),           /* bdnz -8 */
            /* cmpi+bc fusion (taken and not taken, LK=1) */
            insn_d(11, 0, 20, 55),              /* cmpwi cr0, r20, 55 */
            insn_bc(12, 2, 12, 0, 1),           /* beq+l +12 -> skips two addis */
            insn_d(14, 20, 20, 999),            /* skipped */
            insn_d(14, 20, 20, 777),            /* skipped */
            insn_mfspr(22, 8),                  /* mflr r22 */
            /* bclrl & bcctrl indirect L1 tests */
            insn_d(15, 23, 0, (CODE_BASE + 34 * 4) >> 16),
            insn_d(24, 23, 23, (CODE_BASE + 34 * 4) & 0xFFFF),
            insn_mtspr(9, 23),                  /* mtctr r23 */
            insn_xl(20, 0, 528, 1),             /* bctrl -> subtarget (+34) */
            insn_b(12, 0, 0),                   /* b +12 (skip subtarget to +36) */
            /* +34 subtarget: */
            insn_d(14, 24, 0, 42),              /* li r24, 42 */
            insn_xl(20, 0, 16, 0),              /* blr */
            /* +36: */
            insn_d(14, 25, 24, 1),              /* addi r25, r24, 1 */
    };
    (void)0;
    run_diff("cr_spr_branch_chain", prog, sizeof prog / sizeof prog[0], seed_int_regs, 1);
}

static void setup_mem_mmu(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    for (uint32_t i = 0; i < 128; i++)
        ram[DATA_BASE + i] = (uint8_t)(0xA0u + i);
    /* Page-crossing bytes at 0x20FFE..0x21006 */
    for (uint32_t i = 0; i < 16; i++)
        ram[DATA_BASE + 0xFFCu + i] = (uint8_t)(0x10u + i);

    /* Configure DBAT0 for VA 0x80000000..0x8007FFFF -> PA 0x00000000..0x0007FFFF (PP=2 RW) */
    c->spr[536] = 0x8000000Cu | 3u; /* BEPI=0x80000000, BL=3 (512KB), Vs=1, Vp=1 */
    c->spr[537] = 0x00000002u;      /* BRPN=0, PP=2 (R/W) */

    /* Configure HTAB at HTAB_BASE (64 KiB, HTABMASK=0 -> SDR1 = HTAB_BASE) */
    c->spr[SPR_SDR1] = HTAB_BASE;
    c->sr[1] = 0x000ABC00u; /* VSID = 0xABC for EA 0x10000000..0x1FFFFFFF */
    c->sr[2] = 0x000DEF00u; /* VSID = 0xDEF for EA 0x20000000..0x2FFFFFFF (mtsr test) */
    /* Map VA 0x10022000 -> PA 0x00022000 (RW) & VA 0x10023000 -> PA 0x00023000 (RO, PP=3) */
    uint32_t vsid = 0x000ABC00u & 0xFFFFFFu;
    for (int p = 0; p < 2; p++) {
        uint32_t ea = 0x10022000u + (uint32_t)p * 0x1000u;
        uint32_t api = (ea >> 22) & 0x3Fu;
        uint32_t hash = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
        uint32_t pte_addr = HTAB_BASE + hash * 64u;
        uint32_t w0 = 0x80000000u | (vsid << 7) | api;
        uint32_t w1 = (DATA_BASE + 0x2000u + (uint32_t)p * 0x1000u) | (p == 0 ? 2u : 3u); /* PP=2 RW, PP=3 RO */
        wbe32(ram + pte_addr, w0);
        wbe32(ram + pte_addr + 4, w1);
    }
    /* Map VSID 0xDEF for EA 0x10022000 (after mtsr 1, rX changes SR1 -> 0xDEF) -> PA 0x00023000 */
    {
        uint32_t vsid2 = 0x000DEF00u;
        uint32_t ea = 0x10022000u;
        uint32_t api = (ea >> 22) & 0x3Fu;
        uint32_t hash = (vsid2 ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
        uint32_t pte_addr = HTAB_BASE + hash * 64u;
        wbe32(ram + pte_addr, 0x80000000u | (vsid2 << 7) | api);
        wbe32(ram + pte_addr + 4, (DATA_BASE + 0x3000u) | 2u);
    }
    wbe32(ram + DATA_BASE + 0x2000u, 0xCAFEBABEu);
    wbe32(ram + DATA_BASE + 0x3000u, 0x11223344u);
    /* Map CODE_BASE in IBAT0 for IR=1 execution (VA 0x00000000..0x0007FFFF -> PA 0x00000000) */
    c->spr[528] = 0x0000000Cu | 3u;
    c->spr[529] = 0x00000002u;
    c->bgen++;
    c->srgen++;
}

static void test_mem_and_mmu(void) {
    /* Real mode load/store + indexed + update + byte-reversed + cross-page */
    const uint32_t real_ls[] = {
            insn_d(15, 3, 0, DATA_BASE >> 16),
            insn_d(34, 16, 3, 5),            /* lbz r16, 5(r3) */
            insn_d(40, 17, 3, 6),            /* lhz r17, 6(r3) */
            insn_d(42, 18, 3, 6),            /* lha r18, 6(r3) */
            insn_d(32, 19, 3, 8),            /* lwz r19, 8(r3) */
            insn_d(33, 20, 3, 12),           /* lwzu r20, 12(r3) */
            insn_d(14, 4, 0, 16),
            insn_x(31, 21, 3, 4, 534, 0),    /* lwbrx */
            insn_x(31, 22, 3, 4, 790, 0),    /* lhbrx */
            insn_x(31, 21, 3, 4, 662, 0),    /* stwbrx r21, r3, r4 */
            insn_x(31, 22, 3, 4, 918, 0),    /* sthbrx r22, r3, r4 */
            insn_d(38, 16, 3, 32),           /* stb */
            insn_d(44, 17, 3, 34),           /* sth */
            insn_d(37, 19, 3, 36),           /* stwu */
            /* Unaligned cross-page lwz/stw at DATA_BASE + 0xFFF */
            insn_d(15, 5, 0, (DATA_BASE + 0xFFFu) >> 16),
            insn_d(24, 5, 5, (DATA_BASE + 0xFFFu) & 0xFFFFu),
            insn_d(32, 23, 5, 0),            /* lwz cross-page */
            insn_d(36, 23, 5, 4),            /* stw */
    };
    run_diff("mem_real_all", real_ls, sizeof real_ls / sizeof real_ls[0], setup_mem_mmu, 1);

    /* Virtual mode DR=1/IR=1: BAT, HTAB R/C bit update, and RO DSI preserving rA on stwu */
    const uint32_t mmu_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),     /* mfmsr r16 */
            insn_d(24, 16, 16, MSR_IR | MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),    /* mtmsr r16 */
            insn_xl(0, 0, 150, 0),           /* isync */
            /* DBAT load/store */
            insn_d(15, 3, 0, (int32_t)(int16_t)0x8002u),
            insn_d(32, 17, 3, 0),            /* lwz r17, 0(r3) */
            insn_d(36, 17, 3, 0x40),         /* stw r17, 0x40(r3) */
            /* HTAB RW PTE load & store (sets R & C bits in HTAB!) */
            insn_d(15, 4, 0, 0x1002),
            insn_d(24, 4, 4, 0x2000),
            insn_d(32, 18, 4, 0),            /* lwz -> sets R */
            insn_d(37, 18, 4, 16),           /* stwu -> sets C and updates r4 */
            /* HTAB RO PTE load succeeds, then stwu faults DSI at 0x300 leaving r5 unchanged! */
            insn_d(15, 5, 0, 0x1002),
            insn_d(24, 5, 5, 0x3000),
            insn_d(32, 19, 5, 0),
            insn_d(37, 19, 5, 8),            /* stwu -> DSI! r5 MUST stay 0x10023000! */
    };
    run_diff("mmu_bat_htab_dsi", mmu_prog, sizeof mmu_prog / sizeof mmu_prog[0], setup_mem_mmu, 1);
}

static int g_guard_hits;
static int test_env_guard(CPU *c, uint32_t pa, uint64_t va, int wr, uint64_t srr0, uint32_t exec) {
    (void)c;
    (void)pa;
    (void)va;
    (void)wr;
    (void)srr0;
    (void)exec;
    g_guard_hits++;
    return 0; /* emulate guard allowing access without disabling protection */
}

static void setup_vram_guard(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    for (int i = 0; i < 64; i++)
        wbe32(ram + VRAM_BASE + 4 * i, (uint32_t)(0x5000u + i));
    c->env_guard = test_env_guard;
}

static void test_protected_vram_coherency(void) {
    CPU *ref = g_ref, *dut = g_dut;
    uint8_t *ref_ram = g_ref_ram, *dut_ram = g_dut_ram;

    pt_x64_jit_flush();
    if (!g_use_hvf) {
        pt_hv_unmap(0, 0x100000u);
        pt_hv_map(dut_ram + VRAM_BASE, VRAM_BASE, 0x4000u, 0);
    }

    const uint32_t prog[] = {
            insn_d(15, 3, 0, VRAM_BASE >> 16),          /* lis r3, 0x4 -> 0x40000 (unguarded) */
            insn_d(15, 4, 0, (VRAM_BASE + 0x1000u) >> 16),
            insn_d(24, 4, 4, 0x1000u),                  /* r4 = 0x41000 (guarded!) */
            insn_d(14, 5, 0, 8),                        /* li r5, 8 */
            insn_mtspr(9, 5),                           /* mtctr r5 */
            /* Loop (+5..+9): touch unguarded r3 and guarded r4 repeatedly */
            insn_d(32, 16, 3, 0),
            insn_d(36, 16, 3, 0x10),
            insn_d(32, 17, 4, 0),
            insn_d(36, 17, 4, 0x10),
            insn_bc(16, 0, -16, 0, 0),                  /* bdnz -16 */
    };

    /* Phase A: both pages unprotected (0 guard hits) */
    init_cpu_common(ref, ref_ram, setup_vram_guard);
    memcpy(dut, ref, sizeof *dut);
    memcpy(dut_ram, ref_ram, RAM_BYTES);
    dut->mem = dut_ram;
    dut->preg[0] = (PRegion){0, RAM_BYTES, dut_ram, 0};
    write_insns_halt(ref_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    write_insns_halt(dut_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    g_guard_hits = 0;
    while (!ref->halted)
        interp_step(ref);
    g_guard_hits = 0;
    jit_run(dut);
    assert(g_guard_hits == 0);
    assert_cpu_equal("vram_unprotected_warm", ref, dut, ref_ram, dut_ram);

    /* Phase B: protect 0x41000 with prot=0 -> every single load & store (16 total) MUST trap! */
    pt_hv_protect(VRAM_BASE + 0x1000u, 0x1000u, 0);
    init_cpu_common(ref, ref_ram, setup_vram_guard);
    memcpy(dut, ref, sizeof *dut);
    memcpy(dut_ram, ref_ram, RAM_BYTES);
    dut->mem = dut_ram;
    dut->preg[0] = (PRegion){0, RAM_BYTES, dut_ram, 0};
    write_insns_halt(ref_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    write_insns_halt(dut_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    g_guard_hits = 0;
    while (!ref->halted)
        interp_step(ref);
    g_guard_hits = 0;
    jit_run(dut);
    assert(g_guard_hits == 16);
    assert_cpu_equal("vram_guarded_rw_traps", ref, dut, ref_ram, dut_ram);

    /* Phase C: prot=1 (RO) -> 8 write traps, 0 read traps */
    pt_hv_protect(VRAM_BASE + 0x1000u, 0x1000u, 1);
    init_cpu_common(ref, ref_ram, setup_vram_guard);
    memcpy(dut, ref, sizeof *dut);
    memcpy(dut_ram, ref_ram, RAM_BYTES);
    dut->mem = dut_ram;
    dut->preg[0] = (PRegion){0, RAM_BYTES, dut_ram, 0};
    write_insns_halt(ref_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    write_insns_halt(dut_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    g_guard_hits = 0;
    while (!ref->halted)
        interp_step(ref);
    g_guard_hits = 0;
    jit_run(dut);
    assert(g_guard_hits == 8);
    assert_cpu_equal("vram_guarded_wo_traps", ref, dut, ref_ram, dut_ram);

    /* Phase D: unprotect (prot=3) -> 0 traps again */
    pt_hv_protect(VRAM_BASE + 0x1000u, 0x1000u, 3);
    init_cpu_common(ref, ref_ram, setup_vram_guard);
    memcpy(dut, ref, sizeof *dut);
    memcpy(dut_ram, ref_ram, RAM_BYTES);
    dut->mem = dut_ram;
    dut->preg[0] = (PRegion){0, RAM_BYTES, dut_ram, 0};
    write_insns_halt(ref_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    write_insns_halt(dut_ram, CODE_BASE, prog, sizeof prog / sizeof prog[0]);
    g_guard_hits = 0;
    while (!ref->halted)
        interp_step(ref);
    g_guard_hits = 0;
    jit_run(dut);
    assert(g_guard_hits == 0);
    assert_cpu_equal("vram_unprotected_restored", ref, dut, ref_ram, dut_ram);

    if (!g_use_hvf)
        pt_hv_unmap(VRAM_BASE, 0x4000u);
}

static uint8_t g_mmio_mem[2][64];
static void test_env_mmio(CPU *c, uint32_t pa, uint8_t *buf, int bytes, int store) {
    int slot = (c == g_ref) ? 0 : 1;
    if (g_use_hvf && c == g_dut && (pa == 0xF0000044u || pa == 0xF0000714u)) {
        uint32_t pc = CODE_BASE + (pa == 0xF0000044u ? 4u : 12u) + (store ? 4u : 0u);
        assert(pt_hv_mmio_ppc(NULL) == pc);
    }
    uint32_t off = pa & 63u;
    if (!store && pa == 0xF000003Cu && bytes == 4)
        wbe32(g_mmio_mem[slot] + off, be32(g_mmio_mem[slot] + off) + 1);
    if (store)
        memcpy(g_mmio_mem[slot] + off, buf, (size_t)bytes);
    else
        memcpy(buf, g_mmio_mem[slot] + off, (size_t)bytes);
}

static void setup_mmio_ept(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    memset(g_mmio_mem, 0, sizeof g_mmio_mem);
    for (int i = 0; i < 64; i++)
        g_mmio_mem[0][i] = g_mmio_mem[1][i] = (uint8_t)(0x20u + i);
    c->env_mmio = test_env_mmio;
}

static void test_mmio_ept(void) {
    const uint32_t prog[] = {
            insn_d(15, 3, 0, (int32_t)(int16_t)0xF000u), /* lis r3, 0xF000 -> unmapped MMIO PA */
            insn_d(34, 16, 3, 3),                         /* lbz r16, 3(r3) */
            insn_d(40, 17, 3, 4),                         /* lhz r17, 4(r3) */
            insn_d(42, 18, 3, 6),                         /* lha r18, 6(r3) */
            insn_d(33, 19, 3, 8),                         /* lwzu r19, 8(r3) */
            insn_d(37, 5, 3, 8),                          /* stwu r5, 8(r3) */
            insn_d(44, 6, 3, 4),                          /* sth r6, 4(r3) */
            insn_d(38, 12, 3, 1),                         /* stb r12, 1(r3) */
            insn_d(14, 4, 0, 16),                         /* li r4, 16 */
            insn_x(31, 20, 3, 4, 534, 0),                 /* lwbrx r20, r3, r4 */
            insn_x(31, 21, 3, 4, 790, 0),                 /* lhbrx r21, r3, r4 */
            insn_x(31, 5, 3, 4, 662, 0),                  /* stwbrx r5, r3, r4 */
            insn_x(31, 6, 3, 4, 918, 0),                  /* sthbrx r6, r3, r4 */
            insn_d(32, 22, 3, 16),                        /* lwz r22, 16(r3) */
            insn_d(32, 23, 3, 0),                         /* lwz r23, 0(r3) */
    };
    run_diff("mmio_ept_rw", prog, sizeof prog / sizeof prog[0], setup_mmio_ept, 1);
    assert(memcmp(g_mmio_mem[0], g_mmio_mem[1], 64) == 0);

    /* The direct EPT path publishes the faulting PPC PC for each scalar register access. */
    const uint32_t regs[] = {
            insn_d(15, 3, 0, 0xF000), insn_d(32, 16, 3, 0x0044), insn_d(36, 5, 3, 0x0044),
            insn_d(32, 17, 3, 0x0714), insn_d(36, 6, 3, 0x0714),
    };
    uint64_t direct = pt_x64_hvf_direct_mmio_count();
    run_diff("mmio_ept_radeon_regs", regs, sizeof regs / sizeof regs[0], setup_mmio_ept, 1);
    assert(memcmp(g_mmio_mem[0], g_mmio_mem[1], 64) == 0);
    if (g_use_hvf)
        assert(pt_x64_hvf_direct_mmio_count() - direct == 4);

    /* Each port read advances the device. Cross a batch boundary with a dirty
     * accumulator, checking that the second batch does not need a full warm-up. */
    const uint32_t burst[] = {
            insn_d(15, 3, 0, 0xF000), insn_d(14, 4, 0, 10000), insn_mtspr(9, 4),
            insn_d(32, 5, 3, 0x3C), insn_xo(6, 6, 5, 0, 266, 0), insn_bc(16, 0, -8, 0, 0),
    };
    direct = pt_x64_hvf_direct_mmio_count();
    run_diff("mmio_ept_repeat_burst", burst, sizeof burst / sizeof burst[0], setup_mmio_ept, 1);
    assert(be32(g_mmio_mem[1] + 60) == 0x5C5D5E5Fu + 10000);
    if (g_use_hvf && !getenv("PT_NOLINK") && !getenv("PT_X64_HVF_BUDGET")) {
        uint64_t scalar = pt_x64_hvf_direct_mmio_count() - direct;
        assert(scalar > 0 && scalar < 30);
    }
}

static void test_smc_icbi_tlbie(void) {
    /* Self-modifying code on the SAME page via stw + dcbst + icbi + isync */
    const uint32_t prog[] = {
            insn_d(15, 3, 0, (CODE_BASE + 9 * 4) >> 16),
            insn_d(24, 3, 3, (CODE_BASE + 9 * 4) & 0xFFFFu),
            insn_d(15, 4, 0, 0x38A0u),        /* lis r4, 0x38A0 */
            insn_d(24, 4, 4, 0x007Bu),        /* ori r4, r4, 0x007B -> li r5, 123 */
            insn_d(36, 4, 3, 0),              /* stw r4, 0(r3) */
            insn_x(31, 0, 0, 3, 54, 0),       /* dcbst r0, r3 */
            insn_x(31, 0, 0, 3, 982, 0),      /* icbi r0, r3 */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_d(14, 5, 0, 1),              /* li r5, 1 */
            insn_d(14, 5, 0, 222),            /* +9: overwritten with `li r5, 123` */
    };
    run_diff("smc_icbi_isync", prog, sizeof prog / sizeof prog[0], seed_int_regs, 1);
}

static void setup_tlbie(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint32_t vsid = 0x000ABC00u & 0xFFFFFFu;
    uint32_t ea = 0x10022000u;
    uint32_t hash = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    c->gpr[28] = 0x80000000u + HTAB_BASE + hash * 64u;
    c->gpr[29] = (DATA_BASE + 0x3000u) | 2u; /* RW PA 0x23000 */
}

static void setup_tlbie_high_page(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint32_t vsid = 0x000ABC00u & 0xFFFFFFu;
    uint32_t ea = 0x10356000u;
    uint32_t api = (ea >> 22) & 0x3Fu;
    uint32_t hash = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    uint32_t pte_addr = HTAB_BASE + hash * 64u;
    wbe32(ram + pte_addr, 0x80000000u | (vsid << 7) | api);
    wbe32(ram + pte_addr + 4, (DATA_BASE + 0x2000u) | 2u); /* Initially RW PA 0x22000 */
    wbe32(ram + DATA_BASE + 0x2004u, 0xAAAAAAAAu);
    wbe32(ram + DATA_BASE + 0x3004u, 0xBBBBBBBBu);
    c->gpr[28] = 0x80000000u + pte_addr;
    c->gpr[29] = (DATA_BASE + 0x3000u) | 2u; /* Remap to RW PA 0x23000 */
}

static void setup_cr3_vpid(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    const uint32_t ea = DATA_BASE + 0x4000u; /* 0x00024000 in segment 0 */
    const uint32_t vsid1 = 0x00011100u;
    const uint32_t vsid2 = 0x00022200u;
    const uint32_t api = (ea >> 22) & 0x3Fu;
    uint32_t h1 = (vsid1 ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    uint32_t h2 = (vsid2 ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    wbe32(ram + HTAB_BASE + h1 * 64u, 0x80000000u | (vsid1 << 7) | api);
    wbe32(ram + HTAB_BASE + h1 * 64u + 4, (DATA_BASE + 0x5000u) | 2u);
    wbe32(ram + HTAB_BASE + h2 * 64u, 0x80000000u | (vsid2 << 7) | api);
    wbe32(ram + HTAB_BASE + h2 * 64u + 4, (DATA_BASE + 0x6000u) | 2u);
    wbe32(ram + DATA_BASE + 0x4000u, 0x22222222u); /* Real mode PA0 */
    wbe32(ram + DATA_BASE + 0x5000u, 0x11111111u); /* VSID1 PA1 */
    wbe32(ram + DATA_BASE + 0x6000u, 0x33333333u); /* VSID2 PA2 */
    c->sr[0] = vsid1;
    c->gpr[28] = vsid1;
    c->gpr[29] = vsid2;
    c->gpr[30] = ea;
}

static void test_tlbie_diff(void) {
    const uint32_t tlbie_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),      /* mfmsr r16 */
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),     /* mtmsr r16 (DR=1) */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_d(15, 4, 0, 0x1002),
            insn_d(24, 4, 4, 0x2000),
            insn_d(32, 18, 4, 0),             /* warm TLB read -> 0xCAFEBABE */
            insn_d(36, 29, 28, 4),            /* update PTE PA to 0x23000 */
            insn_x(31, 0, 0, 4, 306, 0),      /* tlbie r4 */
            insn_x(31, 0, 0, 0, 598, 0),      /* sync */
            insn_d(32, 19, 4, 0),             /* re-read VA -> 0x11223344 */
    };
    run_diff("mmu_tlbie_invalidate", tlbie_prog, sizeof tlbie_prog / sizeof tlbie_prog[0], setup_tlbie, 1);

    /* 7447A 64-set indexed tlbie with high EA bits zeroed (`ea & 0x3F000`) remapping a high page (>= 0x40000). */
    const uint32_t tlbie_high_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),      /* mfmsr r16 */
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),     /* mtmsr r16 (DR=1) */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_d(15, 4, 0, 0x1035),
            insn_d(24, 4, 4, 0x6000),         /* r4 = 0x10356000 (set 0x16) */
            insn_d(32, 18, 4, 0),             /* warm shadow PTE -> 0xCAFEBABE */
            insn_d(36, 29, 28, 4),            /* update HTAB PTE PA to 0x23000 */
            insn_d(15, 5, 0, 0x0001),
            insn_d(24, 5, 5, 0x6000),         /* r5 = 0x00016000 (only 6-bit set 0x16) */
            insn_x(31, 0, 0, 5, 306, 0),      /* tlbie r5 */
            insn_x(31, 0, 0, 0, 598, 0),      /* sync */
            insn_d(32, 19, 4, 0),             /* must read 0x11223344 from 0x23000 */
            insn_d(36, 19, 4, 4),             /* must write 0x23004, leaving 0x22004 untouched */
    };
    run_diff("tlbie_7447a_high_page_remap", tlbie_high_prog, sizeof tlbie_high_prog / sizeof tlbie_high_prog[0],
             setup_tlbie_high_page, 1);

    /* mtsr test: switch SR1 from 0xABC (0x22000=0xCAFEBABE) to 0xDEF (0x23000=0x11223344) */
    const uint32_t mtsr_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),      /* mfmsr r16 */
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),     /* mtmsr r16 (DR=1) */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_d(15, 4, 0, 0x1002),
            insn_d(24, 4, 4, 0x2000),
            insn_d(32, 18, 4, 0),             /* read under SR1=0xABC -> 0xCAFEBABE */
            insn_d(15, 5, 0, 0x000D),
            insn_d(24, 5, 5, 0xEF00),
            (31u << 26) | (5u << 21) | (1u << 16) | (210u << 1), /* mtsr 1, r5 */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_d(32, 19, 4, 0),             /* read under SR1=0xDEF -> 0x11223344 */
    };
    run_diff("mmu_mtsr_invalidate", mtsr_prog, sizeof mtsr_prog / sizeof mtsr_prog[0], setup_mem_mmu, 1);

    /* VPID linear TLB flush across cached CR3 transitions (real_root <-> dr1_slot1 <-> dr1_slot2). */
    const uint32_t vpid_prog[] = {
            insn_x(31, 20, 0, 0, 83, 0),                      /* mfmsr r20 (DR=0) */
            insn_d(24, 20, 21, MSR_DR),                       /* ori r21, r20, MSR_DR */
            insn_x(31, 21, 0, 0, 146, 0),                     /* mtmsr r21 (DR=1, SR0=VSID1) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 3, 30, 0),                             /* r3 = 0x11111111 */
            insn_x(31, 20, 0, 0, 146, 0),                     /* mtmsr r20 (DR=0) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 4, 30, 0),                             /* r4 = 0x22222222 */
            insn_x(31, 21, 0, 0, 146, 0),                     /* mtmsr r21 (DR=1, slot1 hit) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 5, 30, 0),                             /* r5 = 0x11111111 */
            (31u << 26) | (29u << 21) | (0u << 16) | (210u << 1), /* mtsr 0, r29 (VSID2) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 6, 30, 0),                             /* r6 = 0x33333333 */
            (31u << 26) | (28u << 21) | (0u << 16) | (210u << 1), /* mtsr 0, r28 (slot1 hit) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 7, 30, 0),                             /* r7 = 0x11111111 */
            (31u << 26) | (29u << 21) | (0u << 16) | (210u << 1), /* mtsr 0, r29 (slot2 hit) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 8, 30, 0),                             /* r8 = 0x33333333 */
            insn_x(31, 20, 0, 0, 146, 0),                     /* mtmsr r20 (DR=0, real_root hit) */
            insn_xl(0, 0, 150, 0),                            /* isync */
            insn_d(32, 9, 30, 0),                             /* r9 = 0x22222222 */
    };
    run_diff("cr3_switch_vpid_tlb_flush", vpid_prog, sizeof vpid_prog / sizeof vpid_prog[0], setup_cr3_vpid, 1);
    assert(g_ref->gpr[3] == 0x11111111u && g_ref->gpr[4] == 0x22222222u && g_ref->gpr[5] == 0x11111111u &&
           g_ref->gpr[6] == 0x33333333u && g_ref->gpr[7] == 0x11111111u && g_ref->gpr[8] == 0x33333333u &&
           g_ref->gpr[9] == 0x22222222u);
}

static void setup_fp(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    static const uint64_t fvals[] = {
            0x0000000000000000ull, /* +0.0 */
            0x8000000000000000ull, /* -0.0 */
            0x3FF8000000000000ull, /* 1.5 */
            0xC004000000000000ull, /* -2.5 */
            0x3FE5555560000000ull, /* single-exact ~1.333333 */
            0x4029000000000000ull, /* 12.5 */
            0x7FF0000000000000ull, /* +Inf */
            0xFFF0000000000000ull, /* -Inf */
            0x7FF8000000001234ull, /* QNaN payload */
            0x7FF0000000005678ull, /* SNaN payload */
            0x41EFFFFFFFE00000ull, /* 2147483647.0 */
            0xC1F0000000000000ull, /* -2147483648.0 */
    };
    for (size_t i = 0; i < sizeof fvals / sizeof fvals[0]; i++)
        memcpy(&c->fpr[i], &fvals[i], 8);
    /* Single precision patterns in RAM for lfs / stfs tests */
    static const uint32_t svals[] = {
            0x00000000u, /* +0.0f */
            0x80000000u, /* -0.0f */
            0x3F800000u, /* 1.0f */
            0xC0200000u, /* -2.5f */
            0x00000001u, /* min subnormal */
            0x7F800000u, /* +Inf */
            0x7F801234u, /* SNaN with payload */
            0x7FC04321u, /* QNaN with payload */
    };
    for (size_t i = 0; i < sizeof svals / sizeof svals[0]; i++)
        wbe32(ram + DATA_BASE + 4 * i, svals[i]);
}

static void test_scalar_fp(void) {
    const uint32_t prog[] = {
            insn_d(15, 3, 0, DATA_BASE >> 16),
            /* lfs + lfsu + stfs + stfsu + lfd + stfd + stfiwx */
            insn_d(48, 12, 3, 0),            /* lfs f12, 0(r3) */
            insn_d(48, 13, 3, 4),            /* lfs f13, 4(r3) (-0.0f) */
            insn_d(48, 14, 3, 16),           /* lfs f14, 16(r3) (subnormal) */
            insn_d(49, 15, 3, 24),           /* lfsu f15, 24(r3) (SNaN) */
            insn_d(50, 16, 3, 4),            /* lfd f16, 4(r3) */
            insn_d(52, 14, 3, 0x40),         /* stfs f14, 0x40(r3) (denormal) */
            insn_d(53, 9, 3, 0x48),          /* stfsu f9, 0x48(r3) (SNaN double) */
            insn_d(54, 8, 3, 0x50),          /* stfd f8, 0x50(r3) */
            insn_d(14, 4, 0, 0x60),
            insn_x(31, 10, 3, 4, 983, 0),    /* stfiwx f10, r3, r4 */
            /* fmr/fneg/fabs/fnabs/fsel */
            insn_x(63, 17, 0, 8, 72, 0),     /* fmr f17, f8 */
            insn_x(63, 18, 0, 9, 40, 0),     /* fneg f18, f9 */
            insn_x(63, 19, 0, 3, 264, 0),    /* fabs f19, f3 */
            insn_x(63, 20, 0, 2, 136, 0),    /* fnabs f20, f2 */
            insn_a(63, 21, 1, 2, 3, 23, 0),  /* fsel f21, f1(-0.0), f2, f3 */
            insn_a(63, 22, 8, 2, 3, 23, 0),  /* fsel f22, f8(NaN), f2, f3 */
            /* Single + double arith & FMA */
            insn_a(63, 23, 2, 0, 5, 21, 0),  /* fadd f23, f2, f5 */
            insn_a(63, 24, 2, 0, 3, 20, 0),  /* fsub f24, f2, f3 */
            insn_a(63, 25, 2, 3, 0, 25, 0),  /* fmul f25, f2, f3 */
            insn_a(63, 26, 5, 0, 2, 18, 0),  /* fdiv f26, f5, f2 */
            insn_a(59, 27, 4, 0, 2, 21, 0),  /* fadds */
            insn_a(59, 28, 4, 0, 3, 20, 0),  /* fsubs */
            insn_a(59, 29, 4, 2, 0, 25, 0),  /* fmuls */
            insn_a(59, 30, 5, 0, 4, 18, 0),  /* fdivs */
            insn_a(63, 31, 2, 3, 5, 29, 0),  /* fmadd f31, f2, f5, f3 */
            insn_a(59, 12, 4, 3, 5, 28, 0),  /* fmsubs */
            insn_a(63, 13, 2, 3, 5, 31, 0),  /* fnmadd */
            insn_a(63, 14, 2, 3, 5, 30, 0),  /* fnmsub */
            insn_x(63, 15, 0, 23, 12, 0),    /* frsp f15, f23 */
            insn_x(63, 16, 0, 10, 14, 0),    /* fctiw f16, f10 */
            insn_x(63, 17, 0, 11, 15, 0),    /* fctiwz f17, f11 */
            /* fcmpu + fcmpo (ordered + NaN) */
            insn_x(63, 4, 2, 5, 0, 0),       /* fcmpu cr1, f2, f5 */
            insn_x(63, 8, 8, 2, 0, 0),       /* fcmpu cr2, f8(NaN), f2 */
            insn_x(63, 12, 9, 2, 32, 0),     /* fcmpo cr3, f9(SNaN), f2 */
            /* FPSCR: mffs + mtfsfi + mtfsf */
            insn_x(63, 18, 0, 0, 583, 0),    /* mffs f18 */
            (63u << 26) | (24u << 21) | (2u << 12) | (134u << 1), /* mtfsfi 6, 2 (RZ rounding) */
            insn_a(63, 19, 2, 0, 5, 18, 0),  /* fdiv under RZ */
            insn_x(63, 20, 0, 0, 583, 0),    /* mffs f20 */
    };
    run_diff("scalar_fp_all", prog, sizeof prog / sizeof prog[0], setup_fp, 1);
}

static void setup_fp_off(CPU *c, uint8_t *ram) {
    setup_fp(c, ram);
    c->msr &= ~MSR_FP;
}

static void test_exceptions_and_fallbacks(void) {
    /* MSR_FP=0 -> 0x800 exception */
    const uint32_t fp_off[] = {
            insn_d(14, 16, 0, 7),
            insn_a(63, 1, 2, 0, 3, 21, 0),   /* fadd -> FP unavail 0x800 */
    };
    run_diff("exc_fp_unavail", fp_off, sizeof fp_off / sizeof fp_off[0], setup_fp_off, 1);

    /* Illegal opcode -> 0x700 */
    const uint32_t ill[] = {insn_d(14, 16, 0, 9), 0x00000000u};
    run_diff("exc_illegal", ill, sizeof ill / sizeof ill[0], seed_int_regs, 1);

    /* twi not-taken then taken -> 0x700 */
    const uint32_t trap_prog[] = {
            insn_d(3, 4, 8, 0),              /* twi 4 (GT), r8(1), 0 -> taken! */
    };
    run_diff("exc_twi_taken", trap_prog, sizeof trap_prog / sizeof trap_prog[0], seed_int_regs, 1);

    /* Fallback instructions: lwarx/stwcx., lmw/stmw, dcbz */
    const uint32_t fb_prog[] = {
            insn_d(15, 3, 0, DATA_BASE >> 16),
            insn_d(14, 4, 0, 0x80),
            insn_x(31, 16, 3, 4, 20, 0),     /* lwarx r16, r3, r4 */
            insn_d(14, 17, 16, 1),
            insn_x(31, 17, 3, 4, 150, 1),    /* stwcx. r17, r3, r4 (succeeds) */
            insn_d(47, 20, 3, 0x200),        /* stmw r20, 0x200(r3) */
            insn_d(46, 20, 3, 0x200),        /* lmw r20, 0x200(r3) */
            insn_x(31, 0, 3, 4, 1014, 0),    /* dcbz r3, r4 */
    };
    run_diff("fallback_lwarx_lmw_dcbz", fb_prog, sizeof fb_prog / sizeof fb_prog[0], seed_int_regs, 1);
}

static uint32_t mock_spr_tb(CPU *c, int spr, int write, uint32_t v) {
    (void)c;
    (void)write;
    (void)v;
    if (spr == 268)
        return 0x12345678u;
    if (spr == 269)
        return 0x9ABCDEF0u;
    return 0;
}

static void setup_pr1_trap(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->msr |= MSR_PR;
}

static void setup_new_sprs(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->env_spr = mock_spr_tb;
    c->spr[25] = 0x00180000u;   /* SDR1 */
    c->spr[1008] = 0x80000000u; /* HID0 */
    c->spr[1009] = 0x11223344u; /* HID1 */
    c->spr[1014] = 0x55667788u; /* MSSCR0 */
    c->spr[1017] = 0x80000000u; /* L2CR */
    c->spr[1023] = 1u;          /* PIR */
    c->spr[528] = 0xF0001FFEu;
    c->spr[560] = 0xE0001FFEu;
    for (int i = 0; i < 16; i++)
        c->sr[i] = 0x00100000u + (uint32_t)i * 0x111u;
}

static void setup_g3_vrsave(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->spr[287] = 0x00080202u; /* 750/G3: no AltiVec */
    c->msr = MSR_FP;
}

static void setup_lmw_dsi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    /* Page 0x10022000 mapped to DATA_BASE+0x2000; 0x10023000 is mapped RO; 0x10024000 unmapped!
     * Choose EA = 0x10023FF4 -> 3 words fit inside 0x10023000..0x10023FFF, word 4 faults at 0x10024000! */
    c->gpr[20] = 0x10023FF4u;
    for (uint32_t i = 0; i < 16; i += 4)
        wbe32(ram + DATA_BASE + 0x3FF0u + i, 0xCAFE0000u + i);
}

static void setup_vscr_test(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->msr = MSR_FP | MSR_VEC;
    c->vscr = 0x00010001u;
    for (int b = 0; b < 16; b++)
        c->vr[3][b] = (uint8_t)(0x10 + b);
    c->vr[3][12] = 0x12;
    c->vr[3][13] = 0x34;
    c->vr[3][14] = 0x00;
    c->vr[3][15] = 0x01;
}

static inline uint32_t insn_mftb(uint32_t d, uint32_t spr) {
    uint32_t s = ((spr & 31u) << 5) | ((spr >> 5) & 31u);
    return (31u << 26) | ((d & 31) << 21) | (s << 11) | (371u << 1);
}

static void test_new_jit_opcodes(void) {
    /* 1. SPRs, mfmsr, mtmsr (EE 1->0, 0->1), mfsr, mfsrin, mtxer (SO 0->1 & 1->0), mftb/mftbu */
    const uint32_t spr_msr_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),    /* mfmsr r16 */
            insn_x(31, 17, 5, 0, 595, 0),   /* mfsr r17, 5 */
            insn_d(15, 18, 0, (int16_t)0xB000u),
            insn_x(31, 19, 0, 18, 659, 0),  /* mfsrin r19, r18 (SR 11) */
            insn_mfspr(20, 25),             /* mfspr SDR1 */
            insn_mfspr(21, 287),            /* mfspr PVR */
            insn_mfspr(22, 1008),           /* mfspr HID0 */
            insn_mfspr(23, 1009),           /* mfspr HID1 */
            insn_mfspr(24, 1014),           /* mfspr MSSCR0 */
            insn_mfspr(25, 1017),           /* mfspr L2CR */
            insn_mfspr(26, 1018),           /* mfspr L3CR */
            insn_mfspr(27, 1023),           /* mfspr PIR */
            insn_mfspr(28, 528),            /* mfspr IBAT0U */
            insn_mfspr(29, 560),            /* mfspr IBAT4U */
            insn_mtspr(272, 16),            /* mtspr SPRG0, r16 */
            insn_mtspr(273, 17),            /* mtspr SPRG1, r17 */
            insn_mtspr(274, 19),            /* mtspr SPRG2, r19 */
            insn_mtspr(275, 20),            /* mtspr SPRG3, r20 */
            insn_mtspr(256, 21),            /* mtspr VRSAVE, r21 */
            insn_mtspr(18, 22),             /* mtspr DSISR */
            insn_mtspr(19, 23),             /* mtspr DAR */
            insn_mtspr(26, 24),             /* mtspr SRR0 */
            insn_mtspr(27, 25),             /* mtspr SRR1 */
            insn_mfspr(30, 273),            /* mfspr SPRG1 */
            insn_mfspr(31, 256),            /* mfspr VRSAVE */
            insn_mftb(14, 268),             /* mftb r14 */
            insn_mftb(15, 269),             /* mftbu r15 */
            insn_mfspr(8, 268),             /* mfspr TBL */
            insn_mfspr(9, 269),             /* mfspr TBU */
            /* mtxer: toggle SO 0 -> 1 -> 0 with CA=1 OV=1 bc=0x55 */
            insn_d(15, 6, 0, (int16_t)0xE000u),
            insn_d(24, 6, 6, 0x0055),
            insn_mtspr(1, 6),               /* mtxer (SO=1, OV=1, CA=1, bc=0x55) */
            insn_xo(7, 8, 9, 0, 266, 1),    /* add. inside SO=1 block */
            insn_d(15, 6, 0, 0x2000),
            insn_mtspr(1, 6),               /* mtxer (SO=0, OV=0, CA=1, bc=0) */
            insn_xo(7, 8, 9, 0, 266, 1),    /* add. inside SO=0 block */
            /* mtmsr: EE 0->1->0, then MSR_FP clear */
            insn_d(24, 10, 16, MSR_EE),
            insn_x(31, 10, 0, 0, 146, 0),   /* mtmsr EE=1 */
            insn_x(31, 16, 0, 0, 146, 0),   /* mtmsr EE=0 */
            insn_d(14, 10, 0, 0),
            insn_x(31, 10, 0, 0, 146, 0),   /* mtmsr clear FP/VEC */
    };
    run_diff("new_spr_msr_mtxer_mftb", spr_msr_prog, sizeof spr_msr_prog / sizeof spr_msr_prog[0], setup_new_sprs, 1);
    for (int s = 272; s <= 275; s++)
        assert(g_ref->spr[s] == g_dut->spr[s]);
    assert(g_ref->spr[256] == g_dut->spr[256]);
    assert(g_ref->spr[1008] == g_dut->spr[1008]);

    /* PR=1 privilege trap checks on mfmsr, mtmsr, mfsr, mtspr SPRG0; user VRSAVE allowed on G4, traps on G3 */
    const uint32_t priv_mfmsr[] = {insn_x(31, 16, 0, 0, 83, 0)};
    run_diff("priv_pr1_mfmsr", priv_mfmsr, 1, setup_pr1_trap, 1);
    const uint32_t priv_mfsr[] = {insn_x(31, 16, 0, 0, 595, 0)};
    run_diff("priv_pr1_mfsr", priv_mfsr, 1, setup_pr1_trap, 1);
    const uint32_t priv_sprg0[] = {insn_mfspr(16, 272)};
    run_diff("priv_pr1_sprg0", priv_sprg0, 1, setup_pr1_trap, 1);
    const uint32_t pr1_vrsave[] = {insn_mtspr(256, 5), insn_mfspr(16, 256)};
    run_diff("pr1_g4_vrsave", pr1_vrsave, 2, setup_pr1_trap, 1);
    assert(g_ref->spr[256] == g_dut->spr[256]);
    const uint32_t g3_vrsave[] = {insn_mtspr(256, 5)};
    run_diff("g3_vrsave_noop_or_trap", g3_vrsave, 1, setup_g3_vrsave, 1);

    /* HID0 plain write vs HID0_HIGH_BAT trigger */
    const uint32_t hid0_prog[] = {
            insn_d(15, 5, 0, (int16_t)0x8000u),
            insn_d(24, 5, 5, 0x0004),       /* toggle non-BAT/XBSEN/STEN bit */
            insn_mtspr(1008, 5),
            insn_mfspr(16, 1008),
            insn_d(15, 6, 0, (int16_t)0x8080u), /* flip HID0_HIGH_BAT */
            insn_mtspr(1008, 6),
            insn_mfspr(17, 1008),
    };
    run_diff("new_hid0_mtspr", hid0_prog, sizeof hid0_prog / sizeof hid0_prog[0], setup_new_sprs, 1);
    assert(g_ref->spr[1008] == g_dut->spr[1008] && g_ref->xgen == g_dut->xgen);

    /* lmw/stmw including rA inside [rD..31] + unaligned dcbz + repeated-page icbi + DSI mid-lmw */
    const uint32_t lmw_prog[] = {
            insn_d(15, 16, 0, DATA_BASE >> 16),
            insn_d(47, 16, 16, 0x400),      /* stmw r16..r31 using r16 as base */
            insn_d(46, 15, 16, 0x400),      /* lmw r15..r31 overwriting base r16 mid-loop! */
            insn_d(15, 4, 0, DATA_BASE >> 16),
            insn_d(14, 5, 0, 0x417),        /* unaligned +0x417: dcbz masks & ~31 */
            insn_x(31, 0, 4, 5, 1014, 0),   /* dcbz zeroes 0x400..0x41F */
            insn_d(14, 5, 0, 0x080),
            insn_x(31, 0, 4, 5, 982, 0),    /* icbi +0x80 (page 0) */
            insn_d(14, 5, 0, 0x0A0),
            insn_x(31, 0, 4, 5, 982, 0),    /* icbi +0xA0 (same page -> fast skip) */
            insn_d(14, 5, 0, 0x10A0),
            insn_x(31, 0, 4, 5, 982, 0),    /* icbi +0x10A0 (next page -> update icbi_lea) */
    };
    run_diff("new_lmw_stmw_dcbz_icbi", lmw_prog, sizeof lmw_prog / sizeof lmw_prog[0], seed_int_regs, 1);

    const uint32_t lmw_dsi_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),   /* mtmsr DR=1 */
            insn_xl(0, 0, 150, 0),          /* isync */
            insn_d(46, 26, 20, 0),          /* lmw r26..r31 across page boundary -> word 3 (r29) DSIs! */
    };
    run_diff("new_lmw_mid_dsi", lmw_dsi_prog, sizeof lmw_dsi_prog / sizeof lmw_dsi_prog[0], setup_lmw_dsi, 1);

    /* mfvscr / mtvscr */
    const uint32_t vscr_prog[] = {
            insn_v(5, 0, 0, 0x604, 0),      /* mfvscr v5 */
            insn_v(0, 0, 3, 0x644, 0),      /* mtvscr v3 (masks & 0x10001) */
            insn_v(6, 0, 0, 0x604, 0),      /* mfvscr v6 */
    };
    run_diff("new_vmx_mfvscr_mtvscr", vscr_prog, sizeof vscr_prog / sizeof vscr_prog[0], setup_vscr_test, 1);

    /* Dirty-6-GPR eviction before STUB_INTERP_EXIT on mtmsr / icbi / mtspr HID0 */
    const uint32_t evict_mtmsr[] = {
            insn_x(31, 7, 0, 0, 83, 0),     /* mfmsr r7 */
            insn_d(26, 7, 7, MSR_FP),       /* xori r7, r7, MSR_FP */
            insn_d(14, 1, 0, 101), insn_d(14, 2, 0, 102), insn_d(14, 3, 0, 103),
            insn_d(14, 4, 0, 104), insn_d(14, 5, 0, 105), insn_d(14, 6, 0, 106),
            insn_x(31, 7, 0, 0, 146, 0),    /* mtmsr r7 -> STUB_INTERP_EXIT (evicts one dirty r1..r6) */
    };
    run_diff("evict_dirty6_mtmsr", evict_mtmsr, sizeof evict_mtmsr / sizeof evict_mtmsr[0], seed_int_regs, 1);

    const uint32_t evict_icbi[] = {
            insn_d(14, 7, 0, 0),            /* r7 = 0 */
            insn_d(14, 8, 0, 0x200),        /* r8 = 0x200 */
            insn_d(14, 1, 0, 201), insn_d(14, 2, 0, 202), insn_d(14, 3, 0, 203),
            insn_d(14, 4, 0, 204), insn_d(14, 5, 0, 205), insn_d(14, 6, 0, 206),
            insn_x(31, 0, 7, 8, 982, 0),    /* icbi r7, r8 -> cold miss STUB_INTERP_EXIT */
    };
    run_diff("evict_dirty6_icbi", evict_icbi, sizeof evict_icbi / sizeof evict_icbi[0], seed_int_regs, 1);

    const uint32_t evict_hid0[] = {
            insn_x(31, 7, 16, 31, 339, 0),  /* mfspr r7, HID0 */
            insn_d(27, 7, 7, (uint16_t)(HID0_HIGH_BAT >> 16)), /* xoris r7, r7, HIGH_BAT */
            insn_d(14, 1, 0, 301), insn_d(14, 2, 0, 302), insn_d(14, 3, 0, 303),
            insn_d(14, 4, 0, 304), insn_d(14, 5, 0, 305), insn_d(14, 6, 0, 306),
            insn_x(31, 7, 16, 31, 467, 0),  /* mtspr HID0, r7 -> STUB_INTERP_EXIT */
    };
    run_diff("evict_dirty6_mtspr_hid0", evict_hid0, sizeof evict_hid0 / sizeof evict_hid0[0], setup_new_sprs, 1);
}

static void sys2_halt_mmio(CPU *c, uint32_t pa, uint8_t *buf, int bytes, int store) {
    if (pa == 0xF00000FCu && store && bytes == 4) {
        c->halted = 1;
        c->irq = 1;
        return;
    }
    test_env_mmio(c, pa, buf, bytes, store);
}

static void setup_sys2_mmu(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    c->sys = 2;
    c->msr = MSR_FP | MSR_ME;
    c->env_mmio = sys2_halt_mmio;
    /* Install 1:1 PTE for code page 0x10000..0x11FFF under SR0 = 0x10000 */
    uint32_t vsid0 = 0x00010000u;
    uint32_t vsid1b = 0x000AA000u;
    c->sr[0] = vsid0;
    for (uint32_t pg = 0x10000u; pg <= 0x11000u; pg += 0x1000u) {
        uint32_t api = (pg >> 22) & 0x3Fu;
        uint32_t h = (vsid0 ^ ((pg >> 12) & 0xFFFFu)) & 0x3FFu;
        wbe32(ram + HTAB_BASE + h * 64u, 0x80000000u | (vsid0 << 7) | api);
        wbe32(ram + HTAB_BASE + h * 64u + 4, pg | 2u);
    }
    /* Map DATA_BASE+0x2000 under EA 0x10022000 with VSID1b too (value 0x778899AA) */
    uint32_t ea1 = 0x10022000u;
    uint32_t api1 = (ea1 >> 22) & 0x3Fu;
    uint32_t h1 = (vsid1b ^ ((ea1 >> 12) & 0xFFFFu)) & 0x3FFu;
    wbe32(ram + HTAB_BASE + h1 * 64u, 0x80000000u | (vsid1b << 7) | api1);
    wbe32(ram + HTAB_BASE + h1 * 64u + 4, (DATA_BASE + 0x4000u) | 2u);
    wbe32(ram + DATA_BASE + 0x4000u, 0x778899AAu);

    /* Custom 0xC00 handler: updates SR1 via mtsrin r6, r4 (switching to r6), bumps r27, reads 0(r4) -> r28, rfi */
    const uint32_t sc_handler[] = {
            insn_d(14, 27, 27, 1),                      /* addi r27, r27, 1 */
            insn_x(31, 6, 0, 4, 242, 0),                /* mtsrin r6, r4 (DR=0!) */
            insn_xl(0, 0, 50, 0),                       /* rfi */
    };
    write_insns(ram, 0xC00u, sc_handler, sizeof sc_handler / sizeof sc_handler[0]);
    /* Target block at 0x11000 for clean MMIO-halt exit */
    wbe32(ram + 0x11000u, insn_d(24, 0, 0, 0));         /* nop */
}

static void setup_lswi_dsi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    for (uint32_t i = 0; i < 64; i++)
        ram[DATA_BASE + 0x3FC0u + i] = (uint8_t)(0x10u + i);
    c->gpr[20] = 0x10023FF4u; /* 12 bytes before unmapped 0x10024000 */
    c->gpr[21] = 0x10023FC0u; /* cleanly inside mapped RW page */
}

static void test_phase6_fastpaths(void) {
    /* 1. mtsr / mtsrin under DR=0 and DR=1, unchanged write, and segment 0 vs segment 1 */
    const uint32_t mtsrin_prog[] = {
            insn_d(15, 4, 0, 0x1002),
            insn_d(24, 4, 4, 0x2000),                   /* r4 = 0x10022000 (seg 1) */
            insn_d(15, 5, 0, 0x000A),
            insn_d(24, 5, 5, 0xBC00),                   /* VSID A */
            insn_d(15, 6, 0, 0x000D),
            insn_d(24, 6, 6, 0xEF00),                   /* VSID B */
            insn_x(31, 5, 0, 4, 242, 0),                /* mtsrin r5, r4 under DR=0 */
            insn_x(31, 5, 0, 4, 242, 0),                /* unchanged mtsrin under DR=0 */
            insn_x(31, 16, 0, 0, 83, 0),                /* mfmsr r16 */
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),               /* mtmsr DR=1 */
            insn_d(32, 18, 4, 0),                       /* read VSID A -> 0xCAFEBABE */
            insn_x(31, 6, 0, 4, 242, 0),                /* mtsrin r6, r4 under DR=1 -> VSID B */
            insn_d(32, 19, 4, 0),                       /* read VSID B -> 0x11223344 */
            insn_x(31, 6, 0, 4, 242, 0),                /* unchanged mtsrin under DR=1 */
            insn_d(32, 20, 4, 0),                       /* read VSID B -> 0x11223344 */
            (31u << 26) | (5u << 21) | (1u << 16) | (210u << 1), /* mtsr 1, r5 under DR=1 -> VSID A */
            insn_d(32, 21, 4, 0),                       /* read VSID A -> 0xCAFEBABE */
    };
    run_diff("phase6_mtsr_mtsrin_dr0_dr1", mtsrin_prog, sizeof mtsrin_prog / sizeof mtsrin_prog[0], setup_mem_mmu, 1);

    /* 2. sys=2 sc -> mtsrin -> rfi roundtrip + L2 hit across IR/DR/PR mode switches + mtmsr reserve preserve */


    /* Clean exact sys=2 program with explicit index constants */
    uint32_t p2[48];
    size_t k = 0;
    p2[k++] = insn_d(15, 4, 0, 0x1002);
    p2[k++] = insn_d(24, 4, 4, 0x2000);                 /* 1: r4 = 0x10022000 */
    p2[k++] = insn_d(15, 6, 0, 0x000Au);
    p2[k++] = insn_d(24, 6, 6, 0xA000u);                /* 3: r6 = 0xAA000 */
    p2[k++] = insn_d(15, 8, 0, 0x000Du);
    p2[k++] = insn_d(24, 8, 8, 0xEF00u);                /* 5: r8 = 0xDEF00 */
    p2[k++] = insn_d(14, 27, 0, 0);                     /* 6 */
    p2[k++] = insn_d(15, 10, 0, DATA_BASE >> 16);       /* 7 */
    p2[k++] = insn_x(31, 11, 0, 10, 20, 0);             /* 8: lwarx r11, 0, r10 */
    p2[k++] = insn_x(31, 16, 0, 0, 83, 0);              /* 9: mfmsr r16 */
    p2[k++] = insn_d(24, 17, 16, MSR_IR | MSR_DR);      /* 10 */
    p2[k++] = insn_x(31, 17, 0, 0, 146, 0);             /* 11: mtmsr IR=1, DR=1 (keeps reserve!) */
    p2[k++] = insn_d(14, 12, 11, 7);                    /* 12 */
    p2[k++] = insn_x(31, 12, 0, 10, 150, 1);            /* 13: stwcx. r12, 0, r10 */
    p2[k++] = insn_d(14, 5, 0, 6);                      /* 14: li r5, 6 */
    p2[k++] = insn_mtspr(9, 5);                         /* 15: mtctr r5 */
    size_t idx_blr_target = k + 6;                      /* instruction after blr */
    p2[k++] = insn_d(15, 22, 0, (CODE_BASE + (uint32_t)(idx_blr_target * 4)) >> 16);
    p2[k++] = insn_d(24, 22, 22, (CODE_BASE + (uint32_t)(idx_blr_target * 4)) & 0xFFFFu);
    size_t idx_loop = k;
    p2[k++] = 17u << 26 | 2u;                           /* sc -> 0xC00 -> rfi */
    p2[k++] = insn_d(32, 24, 4, 0);                     /* load via SR1 */
    p2[k++] = insn_mtspr(8, 22);                        /* mtlr r22 */
    p2[k++] = insn_xl(20, 0, 16, 0);                    /* blr -> idx_blr_target (indirect!) */
    /* idx_blr_target: swap r6 <-> r8 */
    p2[k++] = insn_x(31, 6, 25, 6, 444, 0);             /* mr r25, r6 */
    p2[k++] = insn_x(31, 8, 6, 8, 444, 0);              /* mr r6, r8 */
    p2[k++] = insn_x(31, 25, 8, 25, 444, 0);            /* mr r8, r25 */
    p2[k++] = insn_xo(29, 29, 24, 0, 266, 0);           /* add r29, r29, r24 */
    {
        int32_t bd = (int32_t)((ssize_t)idx_loop - (ssize_t)k) * 4;
        p2[k++] = insn_bc(16, 0, bd, 0, 0);             /* bdnz idx_loop */
    }
    /* Test rfi -> PR=1 (real-mode user DR=0, IR=0), execute sc -> rfi, then MMIO halt + blr -> 0x11000 */
    size_t idx_pr1 = k + 6;
    p2[k++] = insn_d(15, 19, 0, (CODE_BASE + (uint32_t)(idx_pr1 * 4)) >> 16);
    p2[k++] = insn_d(24, 19, 19, (CODE_BASE + (uint32_t)(idx_pr1 * 4)) & 0xFFFFu);
    p2[k++] = insn_mtspr(26, 19);                       /* SRR0 */
    p2[k++] = insn_d(14, 20, 0, MSR_PR);                /* SRR1 = PR=1, DR=0, IR=0 */
    p2[k++] = insn_mtspr(27, 20);                       /* SRR1 */
    p2[k++] = insn_xl(0, 0, 50, 0);                     /* rfi -> idx_pr1 under PR=1! */
    /* idx_pr1: */
    p2[k++] = insn_d(14, 30, 0, 0x5A5);                 /* executed in PR=1 */
    p2[k++] = 17u << 26 | 2u;                           /* sc -> PR=0, DR=0, IR=0 -> 0xC00 -> rfi back to PR=1! */
    p2[k++] = insn_d(15, 3, 0, (int16_t)0xF000u);       /* lis r3, 0xF000 */
    p2[k++] = insn_d(15, 9, 0, 1);                      /* lis r9, 1 -> 0x10000 */
    p2[k++] = insn_d(24, 9, 9, 0x1000);                 /* ori r9, r9, 0x1000 -> 0x11000 */
    p2[k++] = insn_mtspr(8, 9);                         /* mtlr r9 */
    p2[k++] = insn_d(36, 30, 3, 0xFC);                  /* stw r30, 0xFC(r3) -> sys2_halt_mmio sets halted=1 */
    p2[k++] = insn_b(0, 0, 0);                          /* b . (clean stop boundary matching interp_step) */
    run_diff("phase6_sys2_sc_mtsrin_rfi_l2", p2, k, setup_sys2_mmu, 1);
    assert(g_ref->gpr[27] == 7u && g_ref->gpr[30] == 0x5A5u);

    /* 3. lswi / stswi (n = 1, 2, 3, 4, 5, 7, 13, 32), r31->r0 wrap, rA overlap, tlbsync/dcbi, page-crossing DSI */
    const uint32_t lswi_prog[] = {
            insn_x(31, 0, 0, 0, 566, 0),                /* tlbsync */
            insn_x(31, 0, 0, 0, 470, 0),                /* dcbi r0, r0 */
            insn_d(15, 3, 0, DATA_BASE >> 16),
            insn_d(24, 3, 3, 0x200),                    /* r3 = 0x20200 (src/dst base) */
            /* Seed pattern bytes in RAM via stw */
            insn_d(15, 4, 0, 0x1122), insn_d(24, 4, 4, 0x3344), insn_d(36, 4, 3, 0),
            insn_d(15, 4, 0, 0x5566), insn_d(24, 4, 4, 0x7788), insn_d(36, 4, 3, 4),
            insn_d(15, 4, 0, (int16_t)0x99AAu), insn_d(24, 4, 4, 0xBBCCu), insn_d(36, 4, 3, 8),
            insn_d(15, 4, 0, (int16_t)0xDDEEu), insn_d(24, 4, 4, 0xFF01u), insn_d(36, 4, 3, 12),
            /* lswi n=1, 2, 3, 4, 5, 7, 13 */
            insn_x(31, 10, 3, 1, 597, 0),               /* lswi r10, r3, 1 */
            insn_x(31, 11, 3, 2, 597, 0),               /* lswi r11, r3, 2 */
            insn_x(31, 12, 3, 3, 597, 0),               /* lswi r12, r3, 3 */
            insn_x(31, 13, 3, 4, 597, 0),               /* lswi r13, r3, 4 */
            insn_x(31, 14, 3, 5, 597, 0),               /* lswi r14..r15, r3, 5 */
            insn_x(31, 16, 3, 7, 597, 0),               /* lswi r16..r17, r3, 7 */
            insn_x(31, 29, 3, 20, 597, 0),              /* lswi r29..r31,r0,r1, r3, 20 (wraps r31->r0!) */
            /* stswi n=1, 2, 3, 4, 5, 7, 13, 32 (nb=0 -> 32 bytes!) into 0x20300 */
            insn_d(14, 18, 3, 0x100),                   /* r18 = 0x20300 */
            insn_x(31, 10, 18, 1, 725, 0),              /* stswi n=1 */
            insn_d(14, 18, 3, 0x110),
            insn_x(31, 14, 18, 5, 725, 0),              /* stswi n=5 */
            insn_d(14, 18, 3, 0x120),
            insn_x(31, 16, 18, 7, 725, 0),              /* stswi n=7 */
            insn_d(14, 18, 3, 0x130),
            insn_x(31, 12, 18, 3, 725, 0),              /* stswi n=3 */
            insn_d(14, 18, 3, 0x140),
            insn_x(31, 29, 18, 0, 725, 0),              /* stswi r29..r4 (n=32, wraps r31->r0..r4!) */
            /* rA == rD overlap: lswi r3, r3, 12 */
            insn_x(31, 3, 3, 12, 597, 0),
    };
    run_diff("phase6_lswi_stswi_tlbsync", lswi_prog, sizeof lswi_prog / sizeof lswi_prog[0], seed_int_regs, 1);

    /* lswi n=13 cleanly mapped vs page-crossing DSI at 0x10023FF4 + 16 */
    const uint32_t lswi_mmu_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),               /* DR=1 */
            insn_x(31, 10, 21, 13, 597, 0),             /* lswi r10..r13, r21, 13 (in-page) */
            insn_x(31, 24, 20, 16, 597, 0),             /* lswi r24..r27, r20, 16 (crosses to unmapped page -> DSI!) */
    };
    run_diff("phase6_lswi_pagecross_dsi", lswi_mmu_prog, sizeof lswi_mmu_prog / sizeof lswi_mmu_prog[0], setup_lswi_dsi, 1);

    /* 4. Regression for --no-hvf stale soft-TLB: in-guest sc (DR=1,PR=1 -> DR=0,PR=0) -> DR=0 load + icbi -> rfi via interp_step back to DR=1,PR=1 -> must read DR=1 mapping */
    {
        pt_x64_jit_flush();
        init_cpu_common(g_ref, g_ref_ram, setup_sys2_mmu);
        /* Enter in PR=1, DR=1, IR=1; map EA=0x00030000 -> PA=DATA_BASE+0x5000 (0x33334444), while PA=0x00030000 holds 0x11112222 */
        uint32_t vsid0 = 0x00010000u;
        uint32_t ea_test = 0x00030000u;
        uint32_t h_test = (vsid0 ^ ((ea_test >> 12) & 0xFFFFu)) & 0x3FFu;
        wbe32(g_ref_ram + HTAB_BASE + h_test * 64u, 0x80000000u | (vsid0 << 7) | 0u);
        wbe32(g_ref_ram + HTAB_BASE + h_test * 64u + 4, (DATA_BASE + 0x5000u) | 2u);
        wbe32(g_ref_ram + ea_test, 0x11112222u);
        wbe32(g_ref_ram + DATA_BASE + 0x5000u, 0x33334444u);
        /* Map MMIO halt page 0xF0000000 under SR15 = vsid15 (API = 0u, 1:1 PA=0xF0000000) so DR=1 halt store works */
        uint32_t vsid15 = 0x0001000Fu;
        g_ref->sr[15] = vsid15;
        uint32_t h_mmio = (vsid15 ^ 0u) & 0x3FFu;
        wbe32(g_ref_ram + HTAB_BASE + h_mmio * 64u, 0x80000000u | (vsid15 << 7) | 0u);
        wbe32(g_ref_ram + HTAB_BASE + h_mmio * 64u + 4, 0xF0000002u);

        /* Custom 0xC00 handler: lwz r21, 0(r4) in DR=0 (populates soft-TLB for 0x30000->0x11112222), icbi 0,r4 (forces rfi via interp_step), rfi */
        const uint32_t dr0_handler[] = {
                insn_d(32, 21, 4, 0),                   /* lwz r21, 0(r4) under DR=0 */
                insn_x(31, 0, 0, 4, 982, 0),            /* icbi r0, r4 -> sets icbi_n=1 */
                insn_xl(0, 0, 50, 0),                   /* rfi -> X64_EXIT_INTERP -> interp_step restores DR=1,PR=1 */
        };
        write_insns(g_ref_ram, 0xC00u, dr0_handler, sizeof dr0_handler / sizeof dr0_handler[0]);
        const uint32_t dr_prog[] = {
                insn_d(15, 4, 0, 0x0003),               /* r4 = 0x00030000 */
                insn_d(32, 20, 4, 0),                   /* lwz r20, 0(r4) under DR=1 -> 0x33334444 */
                17u << 26 | 2u,                         /* sc (in-guest -> DR=0,PR=0) */
                insn_d(32, 22, 4, 0),                   /* lwz r22, 0(r4) back in DR=1,PR=1 -> MUST be 0x33334444! */
                insn_d(15, 3, 0, (int16_t)0xF000u),
                insn_d(36, 22, 3, 0xFC),                /* stw r22, 0xFC(r3) -> sys2_halt_mmio halts */
                insn_b(0, 0, 0),
        };
        write_insns(g_ref_ram, CODE_BASE, dr_prog, sizeof dr_prog / sizeof dr_prog[0]);
        g_ref->msr = MSR_FP | MSR_ME | MSR_IR | MSR_DR | MSR_PR;

        memcpy(g_dut, g_ref, sizeof *g_dut);
        memcpy(g_dut_ram, g_ref_ram, RAM_BYTES);
        g_dut->mem = g_dut_ram;
        g_dut->preg[0] = (PRegion){0, RAM_BYTES, g_dut_ram, 0};
        int steps = 0;
        while (!g_ref->halted && steps++ < MAX_STEPS)
            interp_step(g_ref);
        assert(g_ref->halted);
        jit_run(g_dut);
        assert_cpu_equal("phase6_sc_dr0_rfi_interp_stale_tlb", g_ref, g_dut, g_ref_ram, g_dut_ram);
        assert(g_ref->gpr[20] == 0x33334444u && g_ref->gpr[21] == 0x11112222u && g_ref->gpr[22] == 0x33334444u);
    }
}

static uint64_t rng_state = 0x123456789ABCDEF0ull;
static uint32_t xr32(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static void setup_rand(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    setup_fp(c, ram);
    for (uint32_t r = 1; r < 32; r++)
        c->gpr[r] = xr32();
    /* Keep r1/r2/r3 as valid base pointers inside DATA_BASE for safe loads/stores */
    c->gpr[1] = DATA_BASE + 0x400u;
    c->gpr[2] = DATA_BASE + 0x800u;
    c->gpr[3] = DATA_BASE + 0xC00u;
    for (uint32_t i = 0; i < 4096; i += 4)
        wbe32(ram + DATA_BASE + i, xr32());
}

static void setup_vmx_regs(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->msr = MSR_FP | MSR_VEC;
    c->vscr = 0;
    for (int v = 0; v < 32; v++) {
        for (int b = 0; b < 16; b++)
            c->vr[v][b] = (uint8_t)((v * 17 + b * 29 + (v & 1 ? 0x80 : 0)) & 0xFF);
    }
    for (uint32_t i = 0; i < 256; i++)
        ram[DATA_BASE + i] = (uint8_t)((i * 37 + 11) & 0xFF);
}

static void setup_vmx_off(CPU *c, uint8_t *ram) {
    setup_vmx_regs(c, ram);
    c->msr &= ~MSR_VEC;
}

static void setup_vmx_dsi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    setup_vmx_regs(c, ram);
    c->gpr[20] = 0x10022000u; /* valid mapped VA */
    c->gpr[21] = 0x10099000u; /* unmapped VA -> DSI */
    c->gpr[22] = 0;
}

static void test_vmx_suites(void) {
    /* 1. Memory ops + lvsl/lvsr + hints + MSR_VEC=0 trap */
    const uint32_t mem_prog[] = {
            insn_d(15, 3, 0, DATA_BASE >> 16),
            insn_d(14, 4, 0, 5),              /* unaligned offset */
            insn_d(14, 5, 0, 16),
            insn_d(14, 6, 0, 32),
            insn_x(31, 10, 3, 4, 103, 0),     /* lvx v10, r3, r4 (masks & ~15) */
            insn_x(31, 11, 3, 5, 359, 0),     /* lvxl v11, r3, r5 */
            insn_x(31, 12, 3, 4, 6, 0),       /* lvsl v12, r3, r4 */
            insn_x(31, 13, 3, 4, 38, 0),      /* lvsr v13, r3, r4 */
            insn_x(31, 14, 3, 4, 7, 0),       /* lvebx v14, r3, r4 */
            insn_x(31, 15, 3, 4, 39, 0),      /* lvehx v15, r3, r4 */
            insn_x(31, 16, 3, 4, 71, 0),      /* lvewx v16, r3, r4 */
            insn_x(31, 10, 3, 6, 231, 0),     /* stvx v10, r3, r6 */
            insn_d(14, 7, 0, 48),
            insn_x(31, 11, 3, 7, 487, 0),     /* stvxl v11, r3, r7 */
            insn_d(14, 8, 0, 67),
            insn_x(31, 14, 3, 8, 135, 0),     /* stvebx v14, r3, r8 */
            insn_d(14, 8, 0, 70),
            insn_x(31, 15, 3, 8, 167, 0),     /* stvehx v15, r3, r8 */
            insn_d(14, 8, 0, 76),
            insn_x(31, 16, 3, 8, 199, 0),     /* stvewx v16, r3, r8 */
            insn_x(31, 0, 3, 5, 342, 0),      /* dst */
            insn_x(31, 0, 0, 0, 822, 0),      /* dss */
    };
    run_diff("vmx_mem_ops", mem_prog, sizeof mem_prog / sizeof mem_prog[0], setup_vmx_regs, 1);

    const uint32_t voff_op4[] = {insn_d(14, 16, 0, 1), insn_v(1, 2, 3, 0x404, 0)};
    run_diff("vmx_unavail_op4", voff_op4, 2, setup_vmx_off, 1);
    const uint32_t voff_mem[] = {insn_d(14, 16, 0, 1), insn_x(31, 1, 0, 13, 103, 0)};
    run_diff("vmx_unavail_mem", voff_mem, 2, setup_vmx_off, 1);

    /* Guarded DSI while XMM6..XMM15 hold dirty cached vectors */
    const uint32_t dsi_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),     /* mtmsr DR=1 */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_v(20, 1, 2, 0x404, 0),       /* vand v20 -> dirty XMM */
            insn_v(21, 3, 4, 0x484, 0),       /* vor  v21 -> dirty XMM */
            insn_v(22, 5, 6, 0x4C4, 0),       /* vxor v22 -> dirty XMM */
            insn_x(31, 23, 21, 22, 103, 0),   /* lvx v23, r21, r22 -> DSI 0x300! */
    };
    run_diff("vmx_dsi_dirty_xmm_flush", dsi_prog, sizeof dsi_prog / sizeof dsi_prog[0], setup_vmx_dsi, 1);

    /* Faulting lvx whose target vD is already dirty in the XMM cache must flush the prior value first. */
    const uint32_t lvx_fault_dirty_vd_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),     /* mtmsr DR=1 */
            insn_xl(0, 0, 150, 0),            /* isync */
            insn_v(20, 1, 2, 0x404, 0),       /* vand v20 -> dirty v20 in XMM */
            insn_x(31, 20, 21, 22, 103, 0),   /* lvx v20, r21, r22 -> DSI 0x300 */
    };
    run_diff("vmx_lvx_fault_dirty_vd", lvx_fault_dirty_vd_prog,
             sizeof lvx_fault_dirty_vd_prog / sizeof lvx_fault_dirty_vd_prog[0], setup_vmx_dsi, 1);

    /* Untaken conditional bclr / bcctr must preserve dirty GPR + VR cache slots across fallthrough */
    const uint32_t untaken_bclr_prog[] = {
            insn_d(14, 3, 0, 0x1234),         /* li r3, 0x1234 (dirty GPR) */
            insn_v(1, 2, 3, 0x000, 0),        /* vaddubm v1, v2, v3 (dirty VR) */
            insn_d(14, 4, 0, 7),              /* li r4, 7 */
            insn_d(11, 0, 4, 0),              /* cmpwi cr0, r4, 0 */
            insn_xl(12, 2, 16, 0),            /* beqlr (untaken!) */
            insn_xl(12, 2, 528, 0),           /* beqctr (untaken!) */
            insn_d(14, 5, 3, 1),              /* addi r5, r3, 1 */
    };
    run_diff("untaken_cond_bclr_bcctr_dirty_cache", untaken_bclr_prog,
             sizeof untaken_bclr_prog / sizeof untaken_bclr_prog[0], setup_vmx_regs, 1);

    /* 2. Permute, splat, merge, pack, unpack & register-cache spilling (>10 live vectors) */
    const uint32_t perm_prog[] = {
            insn_v(10, 1, 2, 0x404, 0),       /* vand */
            insn_v(11, 1, 2, 0x444, 0),       /* vandc */
            insn_v(12, 1, 2, 0x484, 0),       /* vor */
            insn_v(13, 1, 2, 0x4C4, 0),       /* vxor */
            insn_v(14, 1, 2, 0x504, 0),       /* vnor */
            insn_va(15, 1, 2, 3, 42),         /* vsel */
            insn_va(16, 1, 2, 4, 43),         /* vperm */
            insn_va(17, 17, 2, 4, 43),        /* vperm aliasing d==a */
            insn_va(18, 1, 2, 0, 44),         /* vsldoi 0 */
            insn_va(19, 1, 2, 7, 44),         /* vsldoi 7 */
            insn_va(20, 1, 2, 15, 44),        /* vsldoi 15 */
            insn_v(21, 9, 5, 0x20C, 0),       /* vspltb 9 */
            insn_v(22, 6, 5, 0x24C, 0),       /* vsplth 6 */
            insn_v(23, 3, 5, 0x28C, 0),       /* vspltw 3 */
            insn_v(24, 19, 0, 0x30C, 0),      /* vspltisb -13 */
            insn_v(25, 31, 0, 0x34C, 0),      /* vspltish -1 */
            insn_v(26, 15, 0, 0x38C, 0),      /* vspltisw 15 */
            insn_v(27, 1, 2, 0x00C, 0),       /* vmrghb */
            insn_v(28, 1, 2, 0x04C, 0),       /* vmrghh */
            insn_v(29, 1, 2, 0x08C, 0),       /* vmrghw */
            insn_v(30, 1, 2, 0x10C, 0),       /* vmrglb */
            insn_v(31, 1, 2, 0x14C, 0),       /* vmrglh */
            insn_v(0, 1, 2, 0x18C, 0),        /* vmrglw */
            insn_v(1, 10, 11, 0x00E, 0),      /* vpkuhum */
            insn_v(2, 12, 13, 0x04E, 0),      /* vpkuwum */
            insn_v(3, 0, 14, 0x20E, 0),       /* vupkhsb */
            insn_v(4, 0, 14, 0x24E, 0),       /* vupkhsh */
            insn_v(5, 0, 14, 0x28E, 0),       /* vupklsb */
            insn_v(6, 0, 14, 0x2CE, 0),       /* vupklsh */
            insn_v(7, 10, 15, 0x404, 0),      /* touch spilled v10 again */
            insn_v(8, 11, 16, 0x484, 0),      /* touch spilled v11, v16 */
    };
    run_diff("vmx_perm_pack_spill", perm_prog, sizeof perm_prog / sizeof perm_prog[0], setup_vmx_regs, 1);

    /* 3. Integer ALU, min/max/avg, shifts/rotates, saturating VSCR.SAT (both sat & non-sat), compares + CR6 */
    const uint32_t ialu_prog[] = {
            insn_v(10, 1, 2, 0x000, 0),       /* vaddubm */
            insn_v(11, 1, 2, 0x040, 0),       /* vadduhm */
            insn_v(12, 1, 2, 0x080, 0),       /* vadduwm */
            insn_v(13, 1, 2, 0x400, 0),       /* vsububm */
            insn_v(14, 1, 2, 0x440, 0),       /* vsubuhm */
            insn_v(15, 1, 2, 0x480, 0),       /* vsubuwm */
            /* Non-saturating first: must leave VSCR.SAT == 0 */
            insn_v(0, 0, 0, 0x30C, 0),        /* vspltisb v0, 0 */
            insn_v(16, 0, 0, 0x200, 0),       /* vaddubs 0+0 */
            insn_v(17, 0, 0, 0x300, 0),       /* vaddsbs 0+0 */
            insn_v(18, 0, 0, 0x600, 0),       /* vsububs 0-0 */
            insn_v(19, 0, 0, 0x700, 0),       /* vsubsbs 0-0 */
            insn_v(20, 0, 0, 0x240, 0),       /* vadduhs 0+0 */
            insn_v(21, 0, 0, 0x340, 0),       /* vaddshs 0+0 */
            insn_v(22, 0, 0, 0x640, 0),       /* vsubuhs 0-0 */
            insn_v(23, 0, 0, 0x740, 0),       /* vsubshs 0-0 */
            insn_v(24, 1, 2, 0x002, 0),       /* vmaxub */
            insn_v(25, 1, 2, 0x042, 0),       /* vmaxuh */
            insn_v(26, 1, 2, 0x082, 0),       /* vmaxuw */
            insn_v(27, 1, 2, 0x102, 0),       /* vmaxsb */
            insn_v(28, 1, 2, 0x142, 0),       /* vmaxsh */
            insn_v(29, 1, 2, 0x182, 0),       /* vmaxsw */
            insn_v(30, 1, 2, 0x202, 0),       /* vminub */
            insn_v(31, 1, 2, 0x242, 0),       /* vminuh */
            insn_v(10, 1, 2, 0x282, 0),       /* vminuw */
            insn_v(11, 1, 2, 0x302, 0),       /* vminsb */
            insn_v(12, 1, 2, 0x342, 0),       /* vminsh */
            insn_v(13, 1, 2, 0x382, 0),       /* vminsw */
            insn_v(14, 1, 2, 0x402, 0),       /* vavgub */
            insn_v(15, 1, 2, 0x442, 0),       /* vavguh */
            insn_v(16, 1, 2, 0x502, 0),       /* vavgsb */
            insn_v(17, 1, 2, 0x542, 0),       /* vavgsh */
            /* Compares (all-true, all-false, mixed) + Rc=1 */
            insn_v(18, 0, 0, 0x006, 1),       /* vcmpequb. 0,0 -> all true */
            insn_v(19, 0, 0, 0x246, 1),       /* vcmpgtuh. 0,0 -> all false */
            insn_v(20, 1, 2, 0x386, 1),       /* vcmpgtsw. mixed */
            insn_v(21, 1, 2, 0x286, 1),       /* vcmpgtuw. */
            insn_v(22, 1, 2, 0x046, 0),       /* vcmpequh (Rc=0 preserves CR6) */
            /* Byte & uniform + heterogeneous lane shifts/rotates */
            insn_v(23, 3, 0, 0x30C, 0),       /* vspltisb v23, 3 */
            insn_v(24, 1, 23, 0x144, 0),      /* vslh uniform */
            insn_v(25, 1, 23, 0x184, 0),      /* vslw uniform */
            insn_v(26, 1, 23, 0x244, 0),      /* vsrh uniform */
            insn_v(27, 1, 23, 0x284, 0),      /* vsrw uniform */
            insn_v(28, 1, 23, 0x344, 0),      /* vsrah uniform */
            insn_v(29, 1, 23, 0x384, 0),      /* vsraw uniform */
            insn_v(30, 1, 23, 0x044, 0),      /* vrlh uniform */
            insn_v(31, 1, 23, 0x084, 0),      /* vrlw uniform */
            insn_v(10, 1, 4, 0x184, 0),       /* vslw heterogeneous (helper fallback) */
            insn_v(11, 1, 4, 0x40C, 0),       /* vslo */
            insn_v(12, 1, 4, 0x44C, 0),       /* vsro */
            insn_v(13, 0, 0, 0x604, 0),       /* mfvscr */
    };
    run_diff("vmx_int_alu_cmp_shift_nosat", ialu_prog, sizeof ialu_prog / sizeof ialu_prog[0], setup_vmx_regs, 1);

    /* Saturating ops setting VSCR.SAT */
    const uint32_t sat_prog[] = {
            insn_v(0, 12, 0, 0x30C, 0),       /* vspltisb v0, 12 */
            insn_v(1, 0, 0, 0x300, 0),        /* vaddsbs v1, v0, v0 -> 24 (no sat) */
            insn_v(2, 16, 0, 0x30C, 0),       /* vspltisb v2, -16 */
            insn_v(3, 5, 6, 0x200, 0),        /* vaddubs v3, v5, v6 (saturates -> SAT=1) */
            insn_v(4, 1, 2, 0x640, 0),        /* vsubuhs */
            insn_v(5, 5, 6, 0x740, 0),        /* vsubshs */
            insn_v(6, 5, 6, 0x340, 0),        /* vaddshs */
            insn_v(7, 5, 6, 0x280, 0),        /* vadduws (helper) */
    };
    run_diff("vmx_int_saturating", sat_prog, sizeof sat_prog / sizeof sat_prog[0], setup_vmx_regs, 1);

    /* 4. Vector FP across normal, +-0.0, denorm, Inf, NaN, FMA ties under NJ=0 and NJ=1 */
    for (int nj = 0; nj < 2; nj++) {
        setup_vmx_regs(g_ref, g_ref_ram);
        static const uint32_t fp_lanes[3][4] = {
                {0x3FC00000u, 0x80000000u, 0x00000001u, 0x7F800000u}, /* 1.5, -0.0, denorm, +Inf */
                {0xC0200000u, 0x00000000u, 0x80000002u, 0xFF800000u}, /* -2.5, +0.0, -denorm, -Inf */
                {0x7FC01234u, 0x7F805678u, 0x3F800001u, 0x3F800000u}, /* QNaN, SNaN, FMA tie candidate, 1.0 */
        };
        const uint32_t fprog[] = {
                insn_v(10, 1, 2, 0x00A, 0),       /* vaddfp */
                insn_v(11, 1, 2, 0x04A, 0),       /* vsubfp */
                insn_v(12, 1, 2, 0x40A, 0),       /* vmaxfp */
                insn_v(13, 1, 2, 0x44A, 0),       /* vminfp */
                insn_va(14, 1, 2, 3, 46),         /* vmaddfp */
                insn_va(15, 1, 2, 3, 47),         /* vnmsubfp */
                insn_v(16, 4, 5, 0x00A, 0),       /* vaddfp pure finite normal */
                insn_v(17, 4, 5, 0x04A, 0),       /* vsubfp pure finite normal */
                insn_va(18, 4, 5, 6, 46),         /* vmaddfp pure finite normal */
                insn_va(19, 4, 5, 6, 47),         /* vnmsubfp pure finite normal */
                insn_v(20, 4, 5, 0x40A, 0),       /* vmaxfp pure finite normal */
                insn_v(21, 4, 5, 0x44A, 0),       /* vminfp pure finite normal */
                insn_v(22, 1, 2, 0x0C6, 1),       /* vcmpeqfp. */
                insn_v(23, 4, 5, 0x1C6, 1),       /* vcmpgefp. */
                insn_v(24, 1, 2, 0x2C6, 1),       /* vcmpgtfp. */
                insn_v(25, 4, 5, 0x3C6, 1),       /* vcmpbfp. */
                insn_v(26, 1, 2, 0x3C6, 1),       /* vcmpbfp. NaN/bounds */
                insn_v(27, 0, 4, 0x10A, 0),       /* vrefp (helper fallback) */
        };
        /* Custom setup per nj run inline using run_diff wrapper with global state: */
        pt_x64_jit_flush();
        init_cpu_common(g_ref, g_ref_ram, setup_vmx_regs);
        g_ref->vscr = nj ? 0x10000u : 0u;
        for (int r = 1; r <= 3; r++)
            for (int l = 0; l < 4; l++)
                wbe32(g_ref->vr[r] + 4 * l, fp_lanes[r - 1][l]);
        static const uint32_t norm_lanes[3][4] = {
                {0x3FC00000u, 0xC1200000u, 0x42F60000u, 0x3E800000u},
                {0xBF800000u, 0x41100000u, 0xC1C80000u, 0x40400000u},
                {0x3F800000u, 0xBF000000u, 0x40000000u, 0xC0800000u},
        };
        for (int r = 4; r <= 6; r++)
            for (int l = 0; l < 4; l++)
                wbe32(g_ref->vr[r] + 4 * l, norm_lanes[r - 4][l]);
        /* Also plant exact halfway tie inputs into v4 lane 3 for vmaddfp/vnmsubfp tie check! */
        wbe32(g_ref->vr[4] + 12, 0x3F800001u);
        wbe32(g_ref->vr[6] + 12, 0x3F800001u);
        wbe32(g_ref->vr[5] + 12, 0x3F800000u);

        memcpy(g_dut, g_ref, sizeof *g_dut);
        memcpy(g_dut_ram, g_ref_ram, RAM_BYTES);
        g_dut->mem = g_dut_ram;
        g_dut->preg[0] = (PRegion){0, RAM_BYTES, g_dut_ram, 0};
        write_insns_halt(g_ref_ram, CODE_BASE, fprog, sizeof fprog / sizeof fprog[0]);
        write_insns_halt(g_dut_ram, CODE_BASE, fprog, sizeof fprog / sizeof fprog[0]);
        int steps = 0;
        while (!g_ref->halted && steps++ < MAX_STEPS)
            interp_step(g_ref);
        assert(g_ref->halted);
        jit_run(g_dut);
        assert_cpu_equal(nj ? "vmx_fp_nj1" : "vmx_fp_nj0", g_ref, g_dut, g_ref_ram, g_dut_ram);
    }
}

static void setup_vmx_rand(CPU *c, uint8_t *ram) {
    setup_rand(c, ram);
    c->msr = MSR_FP | MSR_VEC;
    c->vscr = (xr32() & 1u) ? 0x10000u : 0u;
    for (int v = 0; v < 32; v++)
        for (int b = 0; b < 4; b++)
            wbe32(c->vr[v] + 4 * b, xr32());
    /* Seed clean finite floats in v24..v31 too */
    for (int v = 24; v < 32; v++) {
        for (int b = 0; b < 4; b++) {
            float f = ((float)((int32_t)(xr32() & 0xFF) - 128)) * 0.25f;
            uint32_t u;
            memcpy(&u, &f, 4);
            wbe32(c->vr[v] + 4 * b, u);
        }
    }
}

static uint32_t det_dec_spr(CPU *c, int spr, int write, uint32_t v) {
    if (spr == SPR_DEC) {
        if (!write)
            return c->decv;
        if ((int32_t)v < 0 && (int32_t)c->decv >= 0) {
            c->dec_pend = 1;
            c->irq = 1;
        }
        c->decv = v;
        return 0;
    }
    return 0;
}

static void setup_phase7a_cold_stwcx(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->gpr[5] = DATA_BASE + 0x7000u; /* cold page 1 */
    c->gpr[8] = DATA_BASE + 0x8000u; /* cold page 2 */
    wbe32(ram + DATA_BASE + 0x7000u, 0x11223344u);
    wbe32(ram + DATA_BASE + 0x8000u, 0xAABBCCDDu);
}

static void setup_phase7a_vmx_cold(CPU *c, uint8_t *ram) {
    setup_vmx_regs(c, ram);
    c->gpr[10] = DATA_BASE + 0x9000u; /* cold store page */
    c->gpr[11] = DATA_BASE + 0xA000u; /* cold load page */
    for (uint32_t i = 0; i < 64; i++) {
        ram[DATA_BASE + 0x9000u + i] = (uint8_t)(0x50u + i);
        ram[DATA_BASE + 0xA000u + i] = (uint8_t)(0x90u + i);
    }
}

static void setup_phase7a_pack_nosat(CPU *c, uint8_t *ram) {
    setup_vmx_regs(c, ram);
    const uint16_t h16_u[8] = {0x0000, 0x00FF, 0x0001, 0x00FE, 0x007F, 0x0080, 0x0055, 0x00AA};
    const int16_t h16_s[8] = {0, 127, -128, -1, 1, 127, -128, 42};
    const uint32_t w32_u[4] = {0x00000000u, 0x0000FFFFu, 0x00007FFFu, 0x00008000u};
    const int32_t w32_s[4] = {0, 32767, -32768, -1};
    for (int i = 0; i < 8; i++) {
        wbe16(c->vr[1] + 2 * i, h16_u[i]);
        wbe16(c->vr[2] + 2 * i, h16_u[7 - i]);
        wbe16(c->vr[3] + 2 * i, (uint16_t)h16_s[i]);
        wbe16(c->vr[4] + 2 * i, (uint16_t)h16_s[7 - i]);
    }
    for (int i = 0; i < 4; i++) {
        wbe32(c->vr[5] + 4 * i, w32_u[i]);
        wbe32(c->vr[6] + 4 * i, w32_u[3 - i]);
        wbe32(c->vr[7] + 4 * i, (uint32_t)w32_s[i]);
        wbe32(c->vr[8] + 4 * i, (uint32_t)w32_s[3 - i]);
    }
}

static void setup_phase7a_vmh(CPU *c, uint8_t *ram) {
    setup_vmx_regs(c, ram);
    static const int16_t va_lanes[8] = {-32768, -32768, -32768, -32768, 16384, -16384, 32767, 1};
    static const int16_t vb_lanes[8] = {-32768, -32768, -32768, 2, 16384, 16384, 32767, 0x4000};
    static const int16_t vc_lanes[8] = {-1, 0, 1, -32768, 0, -1, -32768, 10};
    for (int i = 0; i < 8; i++) {
        wbe16(c->vr[1] + 2 * i, (uint16_t)va_lanes[i]);
        wbe16(c->vr[2] + 2 * i, (uint16_t)vb_lanes[i]);
        wbe16(c->vr[3] + 2 * i, (uint16_t)vc_lanes[i]);
    }
    static const int16_t na[8] = {-32768, 1000, -1000, 123, -456, 32767, -1, 0};
    static const int16_t nb[8] = {-32768, 2000, 2000, -45, 789, 16384, 0x4000, 1234};
    static const int16_t nc[8] = {-1, 5, -5, 1, -2, -1, 0, -999};
    for (int i = 0; i < 8; i++) {
        wbe16(c->vr[4] + 2 * i, (uint16_t)na[i]);
        wbe16(c->vr[5] + 2 * i, (uint16_t)nb[i]);
        wbe16(c->vr[6] + 2 * i, (uint16_t)nc[i]);
    }
}

static void setup_phase7a_mtdec(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->env_spr = det_dec_spr;
    c->decv = 0x10u;
    c->dec_armed = 0;
    c->dec_pend = 0;
    c->msr = MSR_FP | MSR_ME | MSR_EE;
}

static void setup_phase7a_lswx(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    for (uint32_t i = 0; i < 128; i++)
        ram[DATA_BASE + 0xB000u + i] = (uint8_t)(0x21u + i);
    c->gpr[3] = DATA_BASE + 0xB000u;
    c->gpr[4] = 0u;
    c->gpr[18] = DATA_BASE + 0xB200u;
}

static void setup_phase7a_lazy_fp_vec(CPU *c, uint8_t *ram) {
    setup_fp(c, ram);
    setup_vmx_regs(c, ram);
}

static void setup_phase7a_icbi_pages(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->pc = 0x14000u;
    const uint32_t page_a1[] = {
            insn_d(14, 3, 3, 1),    /* 0x10000: addi r3, r3, 1 (to be patched to +100) */
            insn_xl(20, 0, 16, 0),  /* blr */
    };
    const uint32_t page_a2[] = {
            insn_d(14, 3, 3, 5),    /* 0x10800: same Page A, untouched -> kept on icbi! */
            insn_xl(20, 0, 16, 0),  /* blr */
    };
    const uint32_t page_b[] = {
            insn_d(14, 4, 4, 7),    /* 0x12000: addi r4, r4, 7 */
            insn_xl(20, 0, 16, 0),  /* blr */
    };
    write_insns(ram, 0x10000u, page_a1, sizeof page_a1 / sizeof page_a1[0]);
    write_insns(ram, 0x10800u, page_a2, sizeof page_a2 / sizeof page_a2[0]);
    write_insns(ram, 0x12000u, page_b, sizeof page_b / sizeof page_b[0]);
    const uint32_t new_addi = insn_d(14, 3, 3, 100);
    const uint32_t drv[] = {
            insn_d(14, 3, 0, 10),                                   /* +0: li r3, 10 */
            insn_d(14, 4, 0, 20),                                   /* +4: li r4, 20 */
            insn_b(0x10000 - (0x14000 + 8), 0, 1),                  /* +8: bl 0x10000 (+1) */
            insn_b(0x10800 - (0x14000 + 12), 0, 1),                 /* +12: bl 0x10800 (+5) */
            insn_b(0x12000 - (0x14000 + 16), 0, 1),                 /* +16: bl 0x12000 (+7) */
            insn_d(15, 5, 0, (int16_t)(new_addi >> 16)),            /* +20 */
            insn_d(24, 5, 5, new_addi & 0xFFFFu),                   /* +24 */
            insn_d(15, 6, 0, 0x0001u),                              /* +28: r6 = 0x10000 */
            insn_d(36, 5, 6, 0),                                    /* +32: stw r5, 0(r6) */
            insn_x(31, 0, 0, 6, 54, 0),                             /* +36: dcbst 0, r6 */
            insn_x(31, 0, 0, 0, 598, 0),                            /* +40: sync */
            insn_x(31, 0, 0, 6, 982, 0),                            /* +44: icbi 0, r6 */
            insn_xl(0, 0, 150, 0),                                  /* +48: isync */
            insn_b(0x10800 - (0x14000 + 52), 0, 1),                 /* +52: bl 0x10800 (+5, kept on Page A!) */
            insn_b(0x12000 - (0x14000 + 56), 0, 1),                 /* +56: bl 0x12000 (+7, Page B untouched) */
            insn_b(0x10000 - (0x14000 + 60), 0, 1),                 /* +60: bl 0x10000 (+100, recompiled) */
    };
    write_insns_halt(ram, 0x14000u, drv, sizeof drv / sizeof drv[0]);
}

static void test_phase7a_suites(void) {
    /* 1. lwarx/stwcx. on cold TLB pages (hit, no-res fail, mismatch fail) */
    const uint32_t stwcx_cold[] = {
            insn_d(15, 6, 0, 0x5566), insn_d(24, 6, 6, 0x7788),     /* r6 */
            insn_d(15, 7, 0, (int16_t)0x99AAu), insn_d(24, 7, 7, 0xBBCCu),
            insn_x(31, 10, 0, 5, 20, 0),                            /* lwarx r10, 0, r5 */
            insn_x(31, 6, 0, 5, 150, 1),                            /* stwcx. r6, 0, r5 (cold wr TLB -> EQ=1!) */
            insn_d(32, 11, 5, 0),                                   /* lwz r11, 0(r5) */
            insn_x(31, 7, 0, 5, 150, 1),                            /* stwcx. without res -> EQ=0 */
            insn_x(31, 12, 0, 5, 20, 0),                            /* lwarx r12, 0, r5 */
            insn_x(31, 7, 0, 8, 150, 1),                            /* stwcx. r7, 0, r8 (addr mismatch -> EQ=0) */
            insn_d(32, 13, 8, 0),                                   /* lwz r13, 0(r8) */
    };
    run_diff("phase7a_stwcx_cold_tlb", stwcx_cold, sizeof stwcx_cold / sizeof stwcx_cold[0],
             setup_phase7a_cold_stwcx, 1);

    /* 2. stvebx/stvehx/stvewx/lvebx/lvehx/lvewx across all byte offsets 0..15 on cold TLB pages */
    for (uint32_t off = 0; off < 16; off++) {
        const uint32_t ve_prog[] = {
                insn_d(14, 4, 0, (int16_t)off),
                insn_x(31, 12, 11, 4, 7, 0),                        /* lvebx v12, r11, r4 */
                insn_x(31, 13, 11, 4, 39, 0),                       /* lvehx v13, r11, r4 */
                insn_x(31, 14, 11, 4, 71, 0),                       /* lvewx v14, r11, r4 */
                insn_x(31, 1, 10, 4, 135, 0),                       /* stvebx v1, r10, r4 */
                insn_d(14, 5, 0, (int16_t)(16u + off)),
                insn_x(31, 2, 10, 5, 167, 0),                       /* stvehx v2, r10, r5 */
                insn_d(14, 6, 0, (int16_t)(32u + off)),
                insn_x(31, 3, 10, 6, 199, 0),                       /* stvewx v3, r10, r6 */
        };
        char lbl[40];
        snprintf(lbl, sizeof lbl, "phase7a_ve_cold_off%02u", off);
        run_diff(lbl, ve_prog, sizeof ve_prog / sizeof ve_prog[0], setup_phase7a_vmx_cold, 1);
    }

    /* 3. All 6 saturating packs: non-sat (VSCR.SAT==0) then individual sat (VSCR.SAT==1) */
    const uint32_t pack_nosat[] = {
            insn_v(10, 1, 2, 0x10E, 0),                             /* vpkshus */
            insn_v(11, 1, 2, 0x08E, 0),                             /* vpkuhus */
            insn_v(12, 3, 4, 0x18E, 0),                             /* vpkshss */
            insn_v(13, 7, 8, 0x1CE, 0),                             /* vpkswss */
            insn_v(14, 5, 6, 0x14E, 0),                             /* vpkswus */
            insn_v(15, 5, 6, 0x0CE, 0),                             /* vpkuwus */
    };
    run_diff("phase7a_pack_nosat", pack_nosat, sizeof pack_nosat / sizeof pack_nosat[0],
             setup_phase7a_pack_nosat, 1);
    assert(g_ref->vscr == 0 && g_dut->vscr == 0);

    static const uint32_t pack_xos[6] = {0x10E, 0x08E, 0x18E, 0x1CE, 0x14E, 0x0CE};
    for (int i = 0; i < 6; i++) {
        const uint32_t p1[] = {insn_v(10, 1, 2, pack_xos[i], 0)};
        char lbl[40];
        snprintf(lbl, sizeof lbl, "phase7a_pack_sat_%03x", pack_xos[i]);
        run_diff(lbl, p1, 1, setup_vmx_regs, 1);
        assert((g_ref->vscr & 1u) == 1u && (g_dut->vscr & 1u) == 1u);
    }

    /* 4. vmhraddshs / vmhaddshs / vmladduhm including -32768*-32768 + {-1, 0, 1} */
    const uint32_t vmh_nosat[] = {
            insn_va(10, 4, 5, 6, 32),                               /* vmhaddshs (SAT stays 0!) */
            insn_va(11, 4, 5, 6, 33),                               /* vmhraddshs (SAT stays 0!) */
            insn_va(12, 4, 5, 6, 34),                               /* vmladduhm */
    };
    run_diff("phase7a_vmh_nosat", vmh_nosat, sizeof vmh_nosat / sizeof vmh_nosat[0], setup_phase7a_vmh, 1);
    assert(g_ref->vscr == 0 && g_dut->vscr == 0);

    const uint32_t vmh_sat_h[] = {insn_va(10, 1, 2, 3, 32), insn_va(11, 1, 2, 3, 34)};
    run_diff("phase7a_vmhaddshs_sat", vmh_sat_h, 2, setup_phase7a_vmh, 1);
    assert((g_ref->vscr & 1u) == 1u && (g_dut->vscr & 1u) == 1u);

    const uint32_t vmh_sat_hr[] = {insn_va(10, 1, 2, 3, 33)};
    run_diff("phase7a_vmhraddshs_sat", vmh_sat_hr, 1, setup_phase7a_vmh, 1);
    assert((g_ref->vscr & 1u) == 1u && (g_dut->vscr & 1u) == 1u);

    /* 5. Page-granular icbi: verify no full flush and untouched Page B stays kept while Page A killed */
    {
        pt_x64_jit_flush();
        uint64_t f0 = 0, k0 = 0, d0 = 0, f1 = 0, k1 = 0, d1 = 0;
        pt_x64_jit_get_icbi_stats(&f0, &k0, &d0);
        run_diff("phase7a_page_icbi", NULL, 0, setup_phase7a_icbi_pages, 0);
        pt_x64_jit_get_icbi_stats(&f1, &k1, &d1);
        assert(g_dut->gpr[3] == 121u && g_dut->gpr[4] == 34u);
        assert(f1 == f0);
        assert(d1 > d0);
        assert(k1 > k0);
    }

    /* 6. dssall under MSR_VEC=0 (must be no-op), mtspr 1014 (MSSCR0), mtdec, lswx/stswx, lazy MSR_FP/VEC */
    const uint32_t dss_vec0[] = {
            insn_x(31, 0, 0, 0, 822, 0),                            /* dssall */
            insn_x(31, 0, 3, 4, 342, 0),                            /* dst */
            insn_x(31, 0, 3, 4, 374, 0),                            /* dstst */
            insn_x(31, 0, 0, 0, 758, 0),                            /* dss */
            insn_d(14, 10, 0, 42),
    };
    run_diff("phase7a_dssall_vec0", dss_vec0, sizeof dss_vec0 / sizeof dss_vec0[0], setup_vmx_off, 1);

    const uint32_t msscr0_prog[] = {
            insn_d(15, 5, 0, 0x0012), insn_d(24, 5, 5, 0x3456),
            insn_mtspr(1014, 5),
            insn_mfspr(6, 1014),
    };
    run_diff("phase7a_msscr0", msscr0_prog, sizeof msscr0_prog / sizeof msscr0_prog[0], setup_new_sprs, 1);

    const uint32_t mtdec_pos_prog[] = {
            insn_d(14, 5, 0, 0x400),
            insn_mtspr(22, 5),                                      /* mtdec 0x400 (no IRQ) */
            insn_mfspr(6, 22),
    };
    run_diff("phase7a_mtdec_pos", mtdec_pos_prog, sizeof mtdec_pos_prog / sizeof mtdec_pos_prog[0],
             setup_phase7a_mtdec, 1);

    const uint32_t mtdec_irq_prog[] = {
            insn_d(14, 5, 0, -1),
            insn_mtspr(22, 5),                                      /* mtdec -1 (0 -> neg -> 0x900 IRQ!) */
            insn_d(14, 6, 0, 99),
    };
    run_diff("phase7a_mtdec_neg_irq", mtdec_irq_prog, sizeof mtdec_irq_prog / sizeof mtdec_irq_prog[0],
             setup_phase7a_mtdec, 1);

    const uint32_t lswx_counts[] = {0u, 1u, 3u, 7u, 13u, 37u};
    for (int i = 0; i < 6; i++) {
        const uint32_t lswx_prog[] = {
                insn_d(14, 5, 0, (int16_t)lswx_counts[i]),
                insn_mtspr(1, 5),                                   /* mtxer bc */
                insn_x(31, 29, 3, 4, 533, 0),                       /* lswx r29.. (wraps r31->r0.. when 37) */
                insn_x(31, 29, 18, 4, 661, 0),                      /* stswx r29.. */
        };
        char lbl[40];
        snprintf(lbl, sizeof lbl, "phase7a_lswx_stswx_%u", lswx_counts[i]);
        run_diff(lbl, lswx_prog, sizeof lswx_prog / sizeof lswx_prog[0], setup_phase7a_lswx, 1);
    }

    const uint32_t lswx_dsi_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),
            insn_d(14, 5, 0, 16),
            insn_mtspr(1, 5),                                       /* mtxer 16 */
            insn_d(14, 22, 0, 0),
            insn_x(31, 24, 20, 22, 533, 0),                         /* lswx across page -> DSI! */
    };
    run_diff("phase7a_lswx_pagecross_dsi", lswx_dsi_prog, sizeof lswx_dsi_prog / sizeof lswx_dsi_prog[0],
             setup_lswi_dsi, 1);

    /* Lazy MSR_FP=0->1 and MSR_VEC=0->1 in the same physical block */
    const uint32_t lazy_fp_vec[] = {
            insn_d(14, 10, 0, 0),
            insn_x(31, 10, 0, 0, 146, 0),                           /* mtmsr 0 (FP=0, VEC=0) */
            insn_d(24, 10, 0, MSR_FP | MSR_VEC),
            insn_x(31, 10, 0, 0, 146, 0),                           /* mtmsr FP|VEC */
            insn_a(63, 3, 1, 2, 0, 21, 0),                          /* fadd f3, f1, f2 */
            insn_v(10, 1, 2, 0x404, 0),                             /* vand v10, v1, v2 */
    };
    run_diff("phase7a_lazy_fp_vec_same_block", lazy_fp_vec, sizeof lazy_fp_vec / sizeof lazy_fp_vec[0],
             setup_phase7a_lazy_fp_vec, 1);
}

static void setup_phase7b_multi_asid(CPU *c, uint8_t *ram) {
    setup_sys2_mmu(c, ram);
    c->sys = 2;
    c->msr = MSR_FP | MSR_ME;
    /* 4 distinct VSIDs mapped at the exact same EA = 0x10022000 -> PA = DATA_BASE + 0x3000..0x6000 */
    uint32_t ea = 0x10022000u;
    uint32_t api = (ea >> 22) & 0x3Fu;
    for (uint32_t k = 0; k < 4; k++) {
        uint32_t vsid = 0x00010000u + (k << 2);
        uint32_t h = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
        uint32_t pa = DATA_BASE + 0x3000u + k * 0x1000u;
        wbe32(ram + HTAB_BASE + h * 64u, 0x80000000u | (vsid << 7) | api);
        wbe32(ram + HTAB_BASE + h * 64u + 4, pa | 2u);
        wbe32(ram + pa, 0x11110001u * (k + 1u));
    }
    /* Custom 0xC00 handler: swaps SR1 to r6 & flips PR^=1 in SRR1 before rfi */
    const uint32_t sc_asid[] = {
            insn_x(31, 6, 1, 0, 210, 0),                            /* mtsr 1, r6 (under DR=0) */
            insn_mfspr(28, 27),                                     /* mfsrr1 r28 */
            insn_d(26, 28, 28, MSR_PR),                             /* xori r28, r28, MSR_PR */
            insn_mtspr(27, 28),                                     /* mtsrr1 r28 */
            insn_xl(0, 0, 50, 0),                                   /* rfi */
    };
    write_insns(ram, 0xC00u, sc_asid, sizeof sc_asid / sizeof sc_asid[0]);
    uint32_t vsid15 = 0x0001000Fu;
    c->sr[15] = vsid15;
    uint32_t h_mmio = (vsid15 ^ 0u) & 0x3FFu;
    wbe32(ram + HTAB_BASE + h_mmio * 64u, 0x80000000u | (vsid15 << 7) | 0u);
    wbe32(ram + HTAB_BASE + h_mmio * 64u + 4, 0xF0000002u);
}

static void setup_phase7b_tlbie_sets(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint32_t vsid = 0x000ABC00u;
    static const uint32_t eas[3] = {0x10040000u, 0x10041000u, 0x10080000u};
    static const uint32_t pas[3] = {DATA_BASE + 0x4000u, DATA_BASE + 0x5000u, DATA_BASE + 0x6000u};
    static const uint32_t vals[3] = {0xAAAA1111u, 0xBBBB2222u, 0xCCCC3333u};
    for (int i = 0; i < 3; i++) {
        uint32_t h = (vsid ^ ((eas[i] >> 12) & 0xFFFFu)) & 0x3FFu;
        uint32_t api = (eas[i] >> 22) & 0x3Fu;
        wbe32(ram + HTAB_BASE + h * 64u, 0x80000000u | (vsid << 7) | api);
        wbe32(ram + HTAB_BASE + h * 64u + 4, pas[i] | 2u);
        wbe32(ram + pas[i], vals[i]);
    }
    wbe32(ram + DATA_BASE + 0x7000u, 0xDDDD4444u);
    wbe32(ram + DATA_BASE + 0x8000u, 0xEEEE5555u);
    /* Pointers to PTE_W1 slots through DBAT0 (0x80000000 + HTAB_BASE + hash*64 + 4) */
    c->gpr[20] = 0x80000000u + HTAB_BASE + (((vsid ^ 0x40u) & 0x3FFu) * 64u) + 4u;
    c->gpr[21] = 0x80000000u + HTAB_BASE + (((vsid ^ 0x80u) & 0x3FFu) * 64u) + 4u;
}

static void setup_phase7b_mtdbat(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    wbe32(ram + 0x24000u, 0x12340001u);
    wbe32(ram + 0x44000u, 0x56780002u);
    c->gpr[20] = 0x20004000u;
    c->gpr[21] = 0x30024000u;
    c->gpr[22] = 0x10022000u;
}

static void test_phase7b_suites(void) {
    /* 1. Multi-ASID mtsr/mtsrin + sc/rfi round-trips keeping all 4 ASIDs valid & isolated */
    {
        uint32_t prog[80];
        size_t n = 0;
        /* r4 = 0x10022000 */
        prog[n++] = insn_d(15, 4, 0, 0x1002);
        prog[n++] = insn_d(24, 4, 4, 0x2000);
        /* r5..r8 = VSID 0..3 */
        prog[n++] = insn_d(15, 5, 0, 1); prog[n++] = insn_d(24, 5, 5, 0x0000);
        prog[n++] = insn_d(15, 6, 0, 1); prog[n++] = insn_d(24, 6, 6, 0x0004);
        prog[n++] = insn_d(15, 7, 0, 1); prog[n++] = insn_d(24, 7, 7, 0x0008);
        prog[n++] = insn_d(15, 8, 0, 1); prog[n++] = insn_d(24, 8, 8, 0x000C);
        prog[n++] = insn_x(31, 16, 0, 0, 83, 0);
        prog[n++] = insn_d(24, 16, 16, MSR_IR | MSR_DR);
        prog[n++] = insn_x(31, 16, 0, 0, 146, 0);               /* mtmsr IR=1, DR=1 */
        /* Visit VSID 0..3 via mtsr/mtsrin and write distinct markers +0x10, then re-read all 4 twice! */
        prog[n++] = (31u << 26) | (5u << 21) | (1u << 16) | (210u << 1); /* mtsr 1, r5 */
        prog[n++] = insn_d(32, 20, 4, 0);
        prog[n++] = insn_d(36, 20, 4, 16);
        prog[n++] = insn_x(31, 6, 0, 4, 242, 0);                /* mtsrin r6, r4 (VSID1, r6 also arg for sc!) */
        prog[n++] = insn_d(32, 21, 4, 0);
        prog[n++] = insn_d(36, 21, 4, 16);
        prog[n++] = (31u << 26) | (7u << 21) | (1u << 16) | (210u << 1); /* mtsr 1, r7 */
        prog[n++] = insn_d(32, 22, 4, 0);
        prog[n++] = insn_d(36, 22, 4, 16);
        prog[n++] = (31u << 26) | (8u << 21) | (1u << 16) | (210u << 1); /* mtsr 1, r8 */
        prog[n++] = insn_d(32, 23, 4, 0);
        prog[n++] = insn_d(36, 23, 4, 16);
        /* sc (r6 = VSID1, flips to PR=1 -> rfi) -> read VSID1 in PR=1 */
        prog[n++] = 17u << 26 | 2u;
        prog[n++] = insn_d(32, 24, 4, 16);
        /* sc back to PR=0, DR=1 */
        prog[n++] = 17u << 26 | 2u;
        /* Read back VSID0, VSID2, VSID3 to prove ASIDs survived sc/rfi without flush or aliasing */
        prog[n++] = (31u << 26) | (5u << 21) | (1u << 16) | (210u << 1);
        prog[n++] = insn_d(32, 25, 4, 16);
        prog[n++] = (31u << 26) | (7u << 21) | (1u << 16) | (210u << 1);
        prog[n++] = insn_d(32, 26, 4, 16);
        prog[n++] = (31u << 26) | (8u << 21) | (1u << 16) | (210u << 1);
        prog[n++] = insn_d(32, 27, 4, 16);
        /* Sys2 halt via MMIO */
        prog[n++] = insn_d(15, 3, 0, (int16_t)0xF000u);
        prog[n++] = insn_d(36, 27, 3, 0xFC);
        prog[n++] = insn_b(0, 0, 0);
        pt_x64_jit_flush();
        init_cpu_common(g_ref, g_ref_ram, setup_phase7b_multi_asid);
        memcpy(g_dut, g_ref, sizeof *g_dut);
        memcpy(g_dut_ram, g_ref_ram, RAM_BYTES);
        g_dut->mem = g_dut_ram;
        g_dut->preg[0] = (PRegion){0, RAM_BYTES, g_dut_ram, 0};
        write_insns(g_ref_ram, CODE_BASE, prog, n);
        write_insns(g_dut_ram, CODE_BASE, prog, n);
        int steps = 0;
        while (!g_ref->halted && steps++ < MAX_STEPS)
            interp_step(g_ref);
        assert(g_ref->halted);
        jit_run(g_dut);
        assert_cpu_equal("phase7b_multi_asid_mtsr", g_ref, g_dut, g_ref_ram, g_dut_ram);
        assert(g_dut->gpr[24] == 0x22220002u && g_dut->gpr[25] == 0x11110001u &&
               g_dut->gpr[26] == 0x33330003u && g_dut->gpr[27] == 0x44440004u);
    }

    /* 2. Targeted 64-set tlbie invalidation on high EA pages (>= 0x10040000) */
    const uint32_t tlbie_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),                           /* DR=1 */
            insn_d(15, 4, 0, 0x1004),                               /* EA 0x10040000 (set 0) */
            insn_d(15, 5, 0, 0x1004), insn_d(24, 5, 5, 0x1000),     /* EA 0x10041000 (set 1) */
            insn_d(15, 6, 0, 0x1008),                               /* EA 0x10080000 (set 0) */
            insn_d(32, 10, 4, 0),                                   /* warm 0x10040000 -> AAAA1111 */
            insn_d(32, 11, 5, 0),                                   /* warm 0x10041000 -> BBBB2222 */
            insn_d(32, 12, 6, 0),                                   /* warm 0x10080000 -> CCCC3333 */
            insn_d(15, 7, 0, 0x0002), insn_d(24, 7, 7, 0x7002),
            insn_d(36, 7, 20, 0),                                   /* remap set-0 PTE1 */
            insn_d(15, 8, 0, 0x0002), insn_d(24, 8, 8, 0x8002),
            insn_d(36, 8, 21, 0),                                   /* remap set-0 PTE2 */
            insn_x(31, 0, 0, 0, 598, 0),                            /* sync */
            insn_d(14, 9, 0, 0),                                    /* r9 = 0x00000000 (set 0 only!) */
            insn_x(31, 0, 0, 9, 306, 0),                            /* tlbie 0, r9 */
            insn_x(31, 0, 0, 0, 598, 0),                            /* sync */
            insn_x(31, 0, 0, 0, 566, 0),                            /* tlbsync */
            insn_x(31, 0, 0, 0, 598, 0),                            /* sync */
            insn_d(32, 13, 4, 0),                                   /* must see DDDD4444 */
            insn_d(32, 14, 5, 0),                                   /* must still see BBBB2222 */
            insn_d(32, 15, 6, 0),                                   /* must see EEEE5555 */
    };
    run_diff("phase7b_targeted_tlbie_sets", tlbie_prog, sizeof tlbie_prog / sizeof tlbie_prog[0],
             setup_phase7b_tlbie_sets, 1);
    assert(g_dut->gpr[13] == 0xDDDD4444u && g_dut->gpr[14] == 0xBBBB2222u && g_dut->gpr[15] == 0xEEEE5555u);

    /* 3. mtdbat0..3 remap / disable / enable + >512 KiB DBAT without clobbering unrelated HTAB translations */
    const uint32_t mtdbat_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),                           /* DR=1 */
            insn_d(32, 10, 22, 0),                                  /* warm HTAB 0x10022000 -> CAFEBABE */
            /* Map DBAT1: 0x20000000..0x2001FFFF (128 KiB, BL=0) -> PA 0x20000 */
            insn_d(15, 4, 0, 0x0002), insn_d(24, 4, 4, 0x0002),
            insn_mtspr(539, 4),                                     /* mtdbat1l */
            insn_d(15, 5, 0, 0x2000), insn_d(24, 5, 5, 0x0003),
            insn_mtspr(538, 5),                                     /* mtdbat1u */
            insn_d(32, 11, 20, 0),                                  /* read 0x20004000 -> PA 0x24000 */
            insn_d(14, 6, 0, 0x1357),
            insn_d(36, 6, 20, 0x1000),                              /* write 0x20005000 (PA 0x25000) */
            /* Remap DBAT1L -> PA 0x40000 */
            insn_d(15, 4, 0, 0x0004), insn_d(24, 4, 4, 0x0002),
            insn_mtspr(539, 4),                                     /* mtdbat1l */
            insn_d(32, 12, 20, 0),                                  /* read 0x20004000 -> PA 0x44000 */
            insn_d(14, 6, 0, 0x2468),
            insn_d(36, 6, 20, 0x1000),                              /* write 0x20005000 (PA 0x45000) */
            /* Disable DBAT1 */
            insn_d(14, 7, 0, 0),
            insn_mtspr(538, 7),                                     /* mtdbat1u = 0 */
            /* Re-enable DBAT1 as 1 MiB (BL=7 -> 0x3000001F, n=256 > 128 large BAT!) -> PA 0x00000 */
            insn_d(14, 4, 0, 2),
            insn_mtspr(539, 4),                                     /* mtdbat1l */
            insn_d(15, 5, 0, 0x3000), insn_d(24, 5, 5, 0x001F),
            insn_mtspr(538, 5),                                     /* mtdbat1u */
            insn_d(32, 13, 21, 0),                                  /* read 0x30024000 -> PA 0x24000 */
            insn_d(32, 14, 22, 0),                                  /* unrelated HTAB 0x10022000 still CAFEBABE! */
    };
    run_diff("phase7b_mtdbat_remap", mtdbat_prog, sizeof mtdbat_prog / sizeof mtdbat_prog[0],
             setup_phase7b_mtdbat, 1);
    assert(g_dut->gpr[11] == 0x12340001u && g_dut->gpr[12] == 0x56780002u &&
           g_dut->gpr[13] == 0x12340001u && g_dut->gpr[14] == 0xCAFEBABEu);
}

static void setup_phase7d_pcid_tlbie(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint32_t vsid_a = 0x000ABC00u;
    uint32_t ea = 0x10022000u;
    uint32_t h_a = (vsid_a ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    wbe32(ram + DATA_BASE + 0x3000u, 0x2222BBBBu); /* PA 0x23000 for VSID 0xDEF */
    wbe32(ram + DATA_BASE + 0x4000u, 0x3333CCCCu); /* PA 0x24000 new PA3 for VSID 0xABC */
    c->gpr[28] = 0x80000000u + HTAB_BASE + h_a * 64u + 4u;
    c->gpr[29] = (DATA_BASE + 0x4000u) | 2u;
}

static void setup_phase7d_pcid_68(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint32_t ea = 0x10022000u;
    uint32_t api = (ea >> 22) & 0x3Fu;
    for (uint32_t k = 0; k < 68u; k++) {
        uint32_t vsid = 0x00020000u + k;
        uint32_t pa = DATA_BASE + ((k & 7u) * 0x1000u);
        uint32_t h = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
        wbe32(ram + HTAB_BASE + h * 64u, 0x80000000u | (vsid << 7) | api);
        wbe32(ram + HTAB_BASE + h * 64u + 4u, pa | 2u);
        wbe32(ram + pa + k * 4u, 0x5A000000u + k * 0x0101u);
        wbe32(ram + DATA_BASE + 0x9000u + k * 4u, vsid);
    }
    c->gpr[4] = ea;
    c->gpr[20] = 0x80029000u - 4u;
    c->gpr[25] = 0;
    c->gpr[26] = 0;
}

static void test_phase7d_suites(void) {
    /* 1. Cross-ASID tlbie under PCID: tlbie in VSID B must invalidate VSID A even on CR3 NOFLUSH return */
    const uint32_t cross_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),                           /* DR=1 */
            insn_d(15, 4, 0, 0x1002), insn_d(24, 4, 4, 0x2000),     /* r4 = 0x10022000 */
            insn_d(15, 5, 0, 0x000A), insn_d(24, 5, 5, 0xBC00),     /* VSID A */
            insn_d(15, 6, 0, 0x000D), insn_d(24, 6, 6, 0xEF00),     /* VSID B */
            insn_d(32, 18, 4, 0),                                   /* warm VSID A -> CAFEBABE */
            (31u << 26) | (6u << 21) | (1u << 16) | (210u << 1),    /* mtsr 1, VSID B */
            insn_xl(0, 0, 150, 0),                                  /* isync */
            insn_d(32, 19, 4, 0),                                   /* warm VSID B -> 2222BBBB */
            insn_d(36, 29, 28, 0),                                  /* remap VSID A HTAB PTE -> PA 0x24000 */
            insn_x(31, 0, 0, 4, 306, 0),                            /* tlbie 0, r4 while STILL in VSID B */
            insn_x(31, 0, 0, 0, 598, 0),                            /* sync */
            insn_x(31, 0, 0, 0, 566, 0),                            /* tlbsync */
            insn_x(31, 0, 0, 0, 598, 0),                            /* sync */
            (31u << 26) | (5u << 21) | (1u << 16) | (210u << 1),    /* mtsr 1, VSID A (NOFLUSH CR3 return) */
            insn_xl(0, 0, 150, 0),                                  /* isync */
            insn_d(32, 20, 4, 0),                                   /* must see 3333CCCC */
            insn_d(14, 21, 20, 1),
            insn_d(36, 21, 4, 4),                                   /* store 3333CCCD to PA 0x24004 */
    };
    run_diff("pcid_cross_asid_tlbie", cross_prog, sizeof cross_prog / sizeof cross_prog[0],
             setup_phase7d_pcid_tlbie, 1);
    assert(g_dut->gpr[18] == 0xCAFEBABEu && g_dut->gpr[19] == 0x2222BBBBu &&
           g_dut->gpr[20] == 0x3333CCCCu);

    /* 2. 68-ASID cycling (>32 hit slots + >64 slot eviction & PT page recycling) */
    const uint32_t asid68_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),                           /* DR=1 */
            /* Pass 1: all 68 VSIDs (0..67) */
            insn_d(14, 7, 0, 68),
            insn_mtspr(9, 7),                                       /* mtctr r7 */
            insn_d(14, 9, 0, 0),
            insn_d(33, 6, 20, 4),                                   /* lwzu r6, 4(r20) */
            (31u << 26) | (6u << 21) | (1u << 16) | (210u << 1),    /* mtsr 1, r6 */
            insn_xl(0, 0, 150, 0),                                  /* isync */
            insn_x(31, 10, 4, 9, 23, 0),                            /* lwzx r10, r4, r9 */
            insn_x(31, 25, 10, 25, 316, 0),                         /* xor r25, r25, r10 */
            insn_xo(26, 26, 10, 0, 266, 0),                         /* add r26, r26, r10 */
            insn_d(14, 9, 9, 4),
            insn_bc(16, 0, -28, 0, 0),                              /* bdnz -28 */
            /* Pass 2: VSIDs 34..67 (hits upper 34..63 slots directly without eviction) */
            insn_d(14, 7, 0, 34),
            insn_mtspr(9, 7),
            insn_d(14, 9, 0, 34 * 4),
            insn_d(15, 20, 0, (int32_t)(int16_t)0x8002u),
            insn_d(24, 20, 20, 0x9000u + 34u * 4u - 4u),
            insn_d(33, 6, 20, 4),
            (31u << 26) | (6u << 21) | (1u << 16) | (210u << 1),
            insn_xl(0, 0, 150, 0),
            insn_x(31, 10, 4, 9, 23, 0),
            insn_x(31, 25, 10, 25, 316, 0),
            insn_xo(26, 26, 10, 0, 266, 0),
            insn_d(14, 9, 9, 4),
            insn_bc(16, 0, -28, 0, 0),
            /* Pass 3: VSIDs 0..15 (evicted slots reallocated via recycled PT pages) */
            insn_d(14, 7, 0, 16),
            insn_mtspr(9, 7),
            insn_d(14, 9, 0, 0),
            insn_d(15, 20, 0, (int32_t)(int16_t)0x8002u),
            insn_d(24, 20, 20, 0x9000u - 4u),
            insn_d(33, 6, 20, 4),
            (31u << 26) | (6u << 21) | (1u << 16) | (210u << 1),
            insn_xl(0, 0, 150, 0),
            insn_x(31, 10, 4, 9, 23, 0),
            insn_x(31, 25, 10, 25, 316, 0),
            insn_xo(26, 26, 10, 0, 266, 0),
            insn_d(14, 9, 9, 4),
            insn_bc(16, 0, -28, 0, 0),
    };
    run_diff("pcid_68_asid_recycle", asid68_prog, sizeof asid68_prog / sizeof asid68_prog[0],
             setup_phase7d_pcid_68, 1);

    /* 3. Large (>= 4 MiB / 8 MiB) DBAT range invalidation without flushing unrelated HTAB translations */
    const uint32_t big_dbat_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),                           /* DR=1 */
            insn_d(15, 20, 0, 0x2002), insn_d(24, 20, 20, 0x4000),  /* r20 = 0x20024000 */
            insn_d(32, 10, 22, 0),                                  /* warm HTAB 0x10022000 -> CAFEBABE */
            /* 4 MiB DBAT1: 0x20000000..0x203FFFFF -> PA 0x00000000 */
            insn_d(14, 4, 0, 2),
            insn_mtspr(539, 4),
            insn_d(15, 5, 0, 0x2000), insn_d(24, 5, 5, 0x007F),
            insn_mtspr(538, 5),
            insn_d(32, 11, 20, 0),                                  /* read 0x20024000 -> 12340001 */
            /* Disable DBAT1 (clears 4 MiB range) and remap to 128 KiB -> PA 0x40000 */
            insn_d(14, 7, 0, 0),
            insn_mtspr(538, 7),
            insn_d(15, 4, 0, 0x0004), insn_d(24, 4, 4, 0x0002),
            insn_mtspr(539, 4),
            insn_d(15, 5, 0, 0x2002), insn_d(24, 5, 5, 0x0003),
            insn_mtspr(538, 5),
            insn_d(32, 12, 20, 0),                                  /* read 0x20024000 -> 56780002 */
            /* Expand DBAT1 to 8 MiB (0x200000FF) -> PA 0 */
            insn_d(14, 7, 0, 0),
            insn_mtspr(538, 7),
            insn_d(14, 4, 0, 2),
            insn_mtspr(539, 4),
            insn_d(15, 5, 0, 0x2000), insn_d(24, 5, 5, 0x00FF),
            insn_mtspr(538, 5),
            insn_d(32, 13, 20, 0),                                  /* read 0x20024000 -> 12340001 */
            insn_d(32, 14, 22, 0),                                  /* HTAB 0x10022000 still CAFEBABE */
    };
    run_diff("mtdbat_large_range", big_dbat_prog, sizeof big_dbat_prog / sizeof big_dbat_prog[0],
             setup_phase7b_mtdbat, 1);
    assert(g_dut->gpr[11] == 0x12340001u && g_dut->gpr[12] == 0x56780002u &&
           g_dut->gpr[13] == 0x12340001u && g_dut->gpr[14] == 0xCAFEBABEu);
}

static void test_vmx_random_stress(void) {
    uint32_t prog[32];
    static const uint32_t bin_xos[] = {
            0x404, 0x444, 0x484, 0x4C4, 0x504, 0x000, 0x040, 0x080, 0x400, 0x440, 0x480,
            0x200, 0x300, 0x600, 0x700, 0x240, 0x340, 0x640, 0x740, 0x002, 0x042, 0x082,
            0x102, 0x142, 0x182, 0x202, 0x242, 0x282, 0x302, 0x342, 0x382, 0x402, 0x442,
            0x502, 0x542, 0x00C, 0x04C, 0x08C, 0x10C, 0x14C, 0x18C, 0x00E, 0x04E, 0x40C,
            /* 0x10e vpkshus, 0x08e vpkuhus, 0x18e vpkshss, 0x1ce vpkswss, 0x14e vpkswus, 0x0ce vpkuwus */
            0x10E, 0x08E, 0x18E, 0x1CE, 0x14E, 0x0CE,
            0x44C, 0x144, 0x184, 0x244, 0x284, 0x344, 0x384, 0x044, 0x084, 0x006, 0x046,
            0x086, 0x206, 0x246, 0x286, 0x306, 0x346, 0x386
    };
    for (int iter = 0; iter < 800; iter++) {
        size_t n = 0;
        while (n < 20) {
            uint32_t pick = xr32() % 8u;
            uint32_t vd = xr32() & 31u, va = xr32() & 31u, vb = xr32() & 31u, vc = xr32() & 31u;
            if (pick < 3) {
                uint32_t xo = bin_xos[xr32() % (sizeof bin_xos / sizeof bin_xos[0])];
                int rc = ((xo & 63u) == 6u) ? (int)(xr32() & 1u) : 0;
                prog[n++] = insn_v(vd, va, vb, xo, rc);
            } else if (pick == 3) {
                static const uint32_t va_ops[6] = {32u, 33u, 34u, 42u, 43u, 44u};
                uint32_t low = va_ops[xr32() % 6u];
                prog[n++] = insn_va(vd, va, vb, low == 44 ? (vc & 15u) : vc, low);
            } else if (pick == 4) {
                uint32_t k = xr32() % 6u;
                if (k < 3)
                    prog[n++] = insn_v(vd, va & ((16u >> k) - 1u), vb, 0x20Cu | (k << 6), 0);
                else
                    prog[n++] = insn_v(vd, va, 0, 0x30Cu | ((k - 3u) << 6), 0);
            } else if (pick == 5) {
                uint32_t fxo = xr32() % 6u;
                uint32_t fa = 24u + (xr32() & 7u), fb = 24u + (xr32() & 7u), fc = 24u + (xr32() & 7u);
                if (fxo < 4) {
                    static const uint32_t fx[] = {0x00A, 0x04A, 0x40A, 0x44A};
                    prog[n++] = insn_v(24u + (vd & 7u), fa, fb, fx[fxo], 0);
                } else {
                    prog[n++] = insn_va(24u + (vd & 7u), fa, fb, fc, fxo == 4 ? 46u : 47u);
                }
            } else if (pick == 6) {
                uint32_t fx[] = {0x0C6, 0x1C6, 0x2C6, 0x3C6};
                prog[n++] = insn_v(vd, 24u + (va & 7u), 24u + (vb & 7u), fx[xr32() & 3u], (int)(xr32() & 1u));
            } else {
                static const uint32_t mxo[] = {6, 38, 7, 39, 71, 103, 359, 135, 167, 199, 231, 487};
                uint32_t base = 1u + (xr32() % 3u);
                uint32_t idxreg = 4u + (xr32() % 4u);
                prog[n++] = insn_d(14, idxreg, 0, (int16_t)(xr32() & 0xFFu));
                if (n < 20)
                    prog[n++] = insn_x(31, vd, base, idxreg, mxo[xr32() % (sizeof mxo / sizeof mxo[0])], 0);
            }
        }
        char label[48];
        snprintf(label, sizeof label, "vmx_rand_%03d", iter);
        run_diff(label, prog, n, setup_vmx_rand, 1);
    }
}
static void test_random_stress(void) {
    uint32_t prog[32];
    for (int iter = 0; iter < 2400; iter++) {
        size_t n = 0;
        while (n < 18) {
            uint32_t pick = xr32() % 10u;
            uint32_t d = 4 + (xr32() % 28u);
            uint32_t a = 4 + (xr32() % 28u);
            uint32_t b = 4 + (xr32() % 28u);
            int rc = (int)(xr32() & 1u);
            int oe = (int)(xr32() & 1u);
            if (pick == 0) {
                uint32_t ops[] = {14, 15, 12, 13, 8, 24, 25, 26, 27, 28, 29, 7};
                uint32_t op = ops[xr32() % (sizeof ops / sizeof ops[0])];
                prog[n++] = insn_d(op, d, a, (int16_t)(xr32() & 0xFFFFu));
            } else if (pick == 1) {
                static const uint32_t xos[] = {266, 40, 10, 8, 138, 136, 235, 75, 11, 491, 459};
                prog[n++] = insn_xo(d, a, b, oe, xos[xr32() % (sizeof xos / sizeof xos[0])], rc);
            } else if (pick == 2) {
                static const uint32_t xos[] = {28, 60, 444, 412, 316, 476, 124, 284, 24, 536, 792};
                prog[n++] = insn_x(31, a, d, b, xos[xr32() % (sizeof xos / sizeof xos[0])], rc);
            } else if (pick == 3) {
                uint32_t sh = xr32() & 31u, mb = xr32() & 31u, me = xr32() & 31u;
                uint32_t op = (xr32() & 1u) ? 21u : ((xr32() & 1u) ? 20u : 23u);
                prog[n++] = insn_rlw(op, a, d, sh, mb, me, rc);
            } else if (pick == 4) {
                uint32_t base = 1 + (xr32() % 3u);
                int16_t off = (int16_t)((int)(xr32() % 256u) - 128);
                static const uint32_t lsops[] = {32, 34, 40, 42, 36, 38, 44};
                uint32_t op = lsops[xr32() % (sizeof lsops / sizeof lsops[0])];
                prog[n++] = insn_d(op, d, base, off);
            } else if (pick == 5 && n + 2 < 18) {
                /* Forward cmpi/cmp + bc skipping 1 instruction */
                uint32_t crf = xr32() & 7u;
                prog[n++] = (xr32() & 1u) ? insn_d(11, crf << 2, a, (int16_t)(xr32() & 0xFFu))
                                           : insn_x(31, crf << 2, a, b, 0, 0);
                uint32_t bo = (xr32() & 1u) ? 12u : 4u;
                uint32_t bi = (crf << 2) | (xr32() % 3u);
                prog[n++] = insn_bc(bo, bi, 8, 0, (int)(xr32() & 1u));
                prog[n++] = insn_d(14, d, a, 123);
            } else if (pick == 6 && n + 2 < 18) {
                /* Small forward b or bl + blr */
                prog[n++] = insn_b(8, 0, 1); /* bl +8 */
                prog[n++] = insn_b(8, 0, 0); /* skip target */
                prog[n++] = insn_xl(20, 0, 16, 0); /* blr */
            } else if (pick == 7) {
                /* Scalar FP op avoiding FMA/SNaN undef bits */
                uint32_t fd = 1 + (xr32() % 11u), fa = 1 + (xr32() % 11u), fb = 1 + (xr32() % 11u);
                uint32_t op = (xr32() & 1u) ? 59u : 63u;
                static const uint32_t xos[] = {18, 20, 21, 25};
                uint32_t xo = xos[xr32() % 4u];
                prog[n++] = insn_a(op, fd, fa, xo == 25 ? 0 : fb, xo == 25 ? fb : 0, xo, 0);
            } else {
                prog[n++] = insn_x(31, a, d, 0, (xr32() & 1u) ? 954u : ((xr32() & 1u) ? 922u : 26u), rc);
            }
        }
        char label[48];
        snprintf(label, sizeof label, "rand_%04d", iter);
        run_diff(label, prog, n, setup_rand, 1);
    }
}

static uint32_t g_p8_fpscr;
static uint32_t g_p8_vscr;

static void setup_fp_p8(CPU *c, uint8_t *ram) {
    (void)ram;
    c->sys = 0;
    c->msr = MSR_FP | MSR_VEC | MSR_ME;
    c->fpscr = g_p8_fpscr;
    c->vscr = g_p8_vscr;
    static const uint64_t fvals[] = {
            0x0000000000000000ull, /* f0: +0.0 */
            0x8000000000000000ull, /* f1: -0.0 */
            0x3FF0000000000000ull, /* f2: 1.0 */
            0x4000000000000000ull, /* f3: 2.0 */
            0x4008000000000000ull, /* f4: 3.0 */
            0x4010000000000000ull, /* f5: 4.0 */
            0xBFF0000000000000ull, /* f6: -1.0 */
            0x3FF8000000000000ull, /* f7: 1.5 */
            0x3FF8000010000000ull, /* f8: 1.5 + 2^-24 - rounds down in frsp */
            0x3FF8000030000000ull, /* f9: rounds up in frsp (FR=1) */
            0x3810000000000000ull, /* f10: FLT_MIN */
            0x380FFFFFFFFFFFFFull, /* f11: just below FLT_MIN */
            0x0010000000000000ull, /* f12: DBL_MIN */
            0x000FFFFFFFFFFFFFull, /* f13: max double subnormal */
            0x47EFFFFFE0000000ull, /* f14: FLT_MAX */
            0x47EFFFFFF0000000ull, /* f15: rounds to FLT_MAX / >FLT_MAX */
            0x7FF0000000000000ull, /* f16: +Inf */
            0xFFF0000000000000ull, /* f17: -Inf */
            0x7FF8000000001234ull, /* f18: QNaN */
            0x7FF0000000005678ull, /* f19: SNaN */
            0x41EFFFFFFFE00000ull, /* f20: 2147483647.0 */
            0x41F0000000000000ull, /* f21: 2147483648.0 (fctiw overflow) */
            0xC1F0000000200000ull, /* f22: -2147483648.0005 (fctiw neg overflow) */
            0x400921FB54442D18ull, /* f23: pi */
            0x3FC0000000000000ull, /* f24: 0.125 */
            0x3810000000000001ull, /* f25: > FLT_MIN, inexact single */
    };
    for (size_t i = 0; i < sizeof fvals / sizeof fvals[0]; i++)
        memcpy(&c->fpr[i], &fvals[i], 8);
    static const uint32_t vvals[16][4] = {
            {0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u}, /* v0: +0, -0, +1, -1 */
            {0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u}, /* v1: 1.0f x4 */
            {0x40000000u, 0x40400000u, 0x40800000u, 0xC0000000u}, /* v2: 2, 3, 4, -2 */
            {0x3F800001u, 0x33800000u, 0x33000000u, 0x40A00000u}, /* v3: tie ingredients */
            {0x00000001u, 0x00400000u, 0x80000001u, 0x00800000u}, /* v4: subnormals + FLT_MIN */
            {0x7F800000u, 0xFF800000u, 0x7FC01234u, 0x7F805678u}, /* v5: +Inf, -Inf, QNaN, SNaN */
            {0x1A000000u, 0x9A000000u, 0x7F7FFFFFu, 0x00800001u}, /* v6: tiny & FLT_MAX */
            {0x3FC00000u, 0xC0200000u, 0x00000000u, 0x80000000u}, /* v7: 1.5, -2.5, +0, -0 */
    };
    for (int r = 0; r < 8; r++)
        for (int l = 0; l < 4; l++)
            wbe32(c->vr[r] + 4 * l, vvals[r][l]);
}

static void setup_fp_p8_rand(CPU *c, uint8_t *ram) {
    setup_fp_p8(c, ram);
    static const uint32_t pool32[16] = {
            0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x40000000u, 0x3FC00000u,
            0x3F800001u, 0x33000000u, 0x00800000u, 0x00000001u, 0x7F7FFFFFu, 0x7F800000u,
            0xFF800000u, 0x7FC04321u, 0xC0400000u, 0x33800001u,
    };
    for (int i = 0; i < 32; i++) {
        uint32_t bits32 = pool32[xr32() & 15u];
        float f;
        memcpy(&f, &bits32, 4);
        c->fpr[i] = (double)f;
    }
    for (int v = 0; v < 32; v++)
        for (int l = 0; l < 4; l++)
            wbe32(c->vr[v] + 4 * l, pool32[xr32() & 15u]);
}

static void test_phase8a_fp_fma(void) {
    g_p8_vscr = 0u;

    /* 1. XX=0 exact stays XX=0/FX=0, then inexact sets FX|XX|FI sticky */
    g_p8_fpscr = 0u;
    const uint32_t xx0_prog[] = {
            insn_a(63, 26, 3, 4, 5, 29, 0), /* fmadd 2*4 + 3 = 11.0 exact */
            insn_a(63, 27, 4, 2, 5, 28, 0), /* fmsub 3*4 - 1 = 11.0 exact */
            insn_a(63, 28, 2, 2, 2, 30, 0), /* fnmsub 1*1 - 1 -> -0.0 exact */
            insn_a(63, 29, 0, 1, 0, 31, 0), /* fnmadd +0*+0 + -0 -> -0.0 exact */
            insn_a(59, 30, 2, 2, 2, 30, 0), /* fnmsubs 1*1 - 1 -> -0.0 exact */
            insn_x(63, 25, 0, 0, 583, 0),   /* mffs exact check */
            insn_a(63, 31, 2, 4, 0, 18, 0), /* fdiv 1/3 -> FX|XX|FI! */
            insn_x(63, 24, 0, 0, 583, 0),   /* mffs sticky check */
    };
    run_diff("p8a_xx0_exact_then_sticky", xx0_prog, sizeof xx0_prog / sizeof xx0_prog[0], setup_fp_p8, 1);

    /* 2. All 4 rounding modes (RN=0..3) across FMA, arith, frsp, fctiw */
    for (int rn = 0; rn < 4; rn++) {
        g_p8_fpscr = (uint32_t)rn;
        const uint32_t rm_prog[] = {
                insn_a(63, 26, 23, 8, 9, 29, 0),  /* fmadd pi*f9 + f8 */
                insn_a(63, 27, 23, 8, 9, 30, 0),  /* fnmsub */
                insn_a(59, 28, 2, 4, 7, 31, 0),   /* fnmadds */
                insn_a(59, 29, 8, 9, 2, 28, 0),   /* fmsubs */
                insn_x(63, 30, 0, 23, 12, 0),     /* frsp */
                insn_x(63, 31, 0, 23, 14, 0),     /* fctiw */
                insn_x(63, 24, 0, 0, 583, 0),     /* mffs */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p8a_rm_%d", rn);
        run_diff(lbl, rm_prog, sizeof rm_prog / sizeof rm_prog[0], setup_fp_p8, 1);
    }

    /* 3. VE=1 / XE=1 + SNaN/Inf/fcmpo/fcmpu/mffs settle */
    g_p8_fpscr = 0x88u; /* VE=1 | XE=1 */
    const uint32_t exc_prog[] = {
            insn_a(63, 26, 3, 4, 5, 29, 0),  /* exact first */
            insn_x(63, 4, 19, 2, 32, 0),     /* fcmpo cr1, SNaN, 1.0 (VE=1) */
            insn_x(63, 8, 18, 2, 0, 0),      /* fcmpu cr2, QNaN, 1.0 */
            insn_a(63, 27, 16, 17, 2, 29, 0),/* fmadd +Inf*1 + -Inf -> VXISI */
            insn_a(63, 28, 2, 0, 4, 18, 0),  /* fdiv 1/3 -> XX with XE=1 */
    };
    run_diff("p8a_ve_xe_snan_fcmpo", exc_prog, sizeof exc_prog / sizeof exc_prog[0], setup_fp_p8, 1);

    /* 4. frsp, fctiwz, fctiw, fcmpo, frsqrte, DBL_MIN/FLT_MIN boundaries */
    g_p8_fpscr = 0u;
    const uint32_t edge_prog[] = {
            insn_x(63, 26, 0, 0, 12, 0),     /* frsp +0.0 */
            insn_x(63, 27, 0, 1, 12, 0),     /* frsp -0.0 */
            insn_x(63, 28, 0, 8, 12, 0),     /* frsp round down (FR=0, FI=1) */
            insn_x(63, 29, 0, 9, 12, 0),     /* frsp round up (FR=1, FI=1) */
            insn_x(63, 30, 0, 10, 12, 0),    /* frsp FLT_MIN */
            insn_x(63, 31, 0, 11, 12, 0),    /* frsp below FLT_MIN */
            insn_x(63, 26, 0, 16, 12, 0),    /* frsp +Inf */
            insn_x(63, 27, 0, 18, 12, 0),    /* frsp QNaN */
            insn_x(63, 28, 0, 19, 12, 0),    /* frsp SNaN */
            insn_x(63, 29, 0, 14, 12, 0),    /* frsp FLT_MAX */
            insn_x(63, 30, 0, 15, 12, 0),    /* frsp >FLT_MAX */
            insn_x(63, 26, 0, 20, 15, 0),    /* fctiwz INT_MAX exact */
            insn_x(63, 27, 0, 21, 15, 0),    /* fctiwz overflow */
            insn_x(63, 28, 0, 22, 15, 0),    /* fctiwz neg overflow */
            insn_x(63, 29, 0, 23, 14, 0),    /* fctiw pi */
            insn_x(63, 4, 2, 3, 32, 0),      /* fcmpo cr1, 1.0, 2.0 */
            insn_x(63, 8, 3, 3, 32, 0),      /* fcmpo cr2, 2.0, 2.0 */
            insn_x(63, 12, 18, 2, 32, 0),    /* fcmpo cr3, QNaN, 1.0 */
            insn_a(63, 26, 0, 5, 0, 26, 0),  /* frsqrte 4.0 -> 0.5 exact */
            insn_a(63, 27, 0, 4, 0, 26, 0),  /* frsqrte 3.0 inexact */
            insn_a(63, 28, 0, 13, 0, 26, 0), /* frsqrte DBL subnorm */
            insn_a(63, 29, 0, 1, 0, 26, 0),  /* frsqrte -0.0 */
            insn_a(63, 30, 0, 6, 0, 26, 0),  /* frsqrte -1.0 -> VXSQRT */
            insn_a(63, 31, 12, 24, 2, 29, 0),/* fmadd DBL_MIN */
            insn_x(63, 25, 0, 0, 583, 0),    /* mffs */
    };
    run_diff("p8a_frsp_fctiw_fcmpo_frsqrte_edges", edge_prog, sizeof edge_prog / sizeof edge_prog[0], setup_fp_p8, 1);

    /* 5. Vector vmaddfp/vnmsubfp/vaddfp/vsubfp under NJ=0 and NJ=1 (including ties & subnormals) */
    for (int nj = 0; nj <= 1; nj++) {
        g_p8_fpscr = 0u;
        g_p8_vscr = nj ? 0x10000u : 0u;
        const uint32_t vmx_prog[] = {
                insn_va(8, 1, 1, 1, 47),     /* vnmsubfp 1*1 - 1 -> -0.0 x4 */
                insn_va(9, 1, 1, 0, 46),     /* vmaddfp +0, -0, +1, -1 lanes */
                insn_va(10, 3, 1, 3, 46),    /* vmaddfp tie lane */
                insn_va(11, 3, 1, 3, 47),    /* vnmsubfp tie lane */
                insn_va(12, 4, 7, 1, 46),    /* vmaddfp subnormal/FLT_MIN */
                insn_va(13, 5, 1, 2, 46),    /* vmaddfp Inf/NaN */
                insn_va(14, 6, 7, 6, 47),    /* vnmsubfp tiny/FLT_MAX */
                insn_v(15, 0, 1, 0x00A, 0),  /* vaddfp */
                insn_v(16, 4, 0, 0x04A, 0),  /* vsubfp subnorm */
                insn_v(17, 5, 2, 0x00A, 0),  /* vaddfp Inf/NaN */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p8a_vmx_fma_nj%d", nj);
        run_diff(lbl, vmx_prog, sizeof vmx_prog / sizeof vmx_prog[0], setup_fp_p8, 1);
    }

    /* 6. 200-iter randomized scalar FP + FMA + VMX FMA stress */
    g_p8_fpscr = 0u;
    g_p8_vscr = 0u;
    uint32_t prog[32];
    for (int iter = 0; iter < 200; iter++) {
        g_p8_fpscr = (xr32() & 1u) ? 0x02000000u : 0u;
        g_p8_vscr = (xr32() & 1u) ? 0x10000u : 0u;
        size_t n = 0;
        while (n < 18) {
            uint32_t pick = xr32() % 5u;
            uint32_t fd = xr32() & 31u, fa = xr32() & 31u, fb = xr32() & 31u, fc = xr32() & 31u;
            if (pick < 2) {
                uint32_t op = (xr32() & 1u) ? 59u : 63u;
                static const uint32_t xos[8] = {18, 20, 21, 25, 28, 29, 30, 31};
                uint32_t xo = xos[xr32() & 7u];
                prog[n++] = insn_a(op, fd, fa, xo == 25 ? 0 : fb, (xo == 25 || xo >= 28) ? fc : 0, xo, 0);
            } else if (pick == 2) {
                uint32_t which = xr32() % 5u;
                if (which == 0)
                    prog[n++] = insn_x(63, fd, 0, fb, 12, 0); /* frsp */
                else if (which == 1)
                    prog[n++] = insn_x(63, fd, 0, fb, 15, 0); /* fctiwz */
                else if (which == 2)
                    prog[n++] = insn_x(63, (fd & 7u) << 2, fa, fb, (xr32() & 1u) ? 32u : 0u, 0); /* fcmpo/fcmpu */
                else if (which == 3)
                    prog[n++] = insn_a(63, fd, 0, fb, 0, 26, 0); /* frsqrte */
                else
                    prog[n++] = insn_x(63, fd, 0, 0, 583, 0); /* mffs */
            } else if (pick == 3) {
                prog[n++] = insn_va(fd, fa, fb, fc, (xr32() & 1u) ? 46u : 47u);
            } else {
                prog[n++] = insn_v(fd, fa, fb, (xr32() & 1u) ? 0x00Au : 0x04Au, 0);
            }
        }
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p8a_fp_vmx_rand_%03d", iter);
        run_diff(lbl, prog, n, setup_fp_p8_rand, 1);
    }
}

static void setup_fp_p8c_vmx(CPU *c, uint8_t *ram) {
    setup_fp_p8(c, ram);
    /* Seed registers with rich signed/unsigned 8/16/32-bit, >=2^31 float, +-0.0f, and edge patterns */
    static const uint32_t vx[12][4] = {
            {0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u}, /* v0: +0, -0, +1, -1 */
            {0x80000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x00000001u}, /* v1: INT_MIN, INT_MAX, UINT_MAX, 1 */
            {0x80008000u, 0x7FFF8000u, 0xFFFF0002u, 0x0003FFFCu}, /* v2: 16-bit edge pairs */
            {0xFF01FE02u, 0x7F80807Fu, 0x01020304u, 0xF0E0D0C0u}, /* v3: byte mul edge pairs */
            {0x3E800000u, 0xBE800000u, 0x3F400000u, 0xBF400000u}, /* v4: +0.25, -0.25, +0.75, -0.75 */
            {0x4F000000u, 0x4F7FFFFFu, 0xCF000000u, 0x4F800000u}, /* v5: 2^31, <2^32, -2^31, 2^32 */
            {0x40800000u, 0x41100000u, 0xBF800000u, 0x00000000u}, /* v6: 4, 9, -1, 0 */
            {0x7F800000u, 0xFF800000u, 0x7FC01234u, 0x00000001u}, /* v7: +Inf, -Inf, QNaN, subnorm */
            {0x12345678u, 0x9ABCDEF0u, 0x00000000u, 0x80000000u}, /* v8 */
    };
    for (int r = 0; r < 9; r++)
        for (int l = 0; l < 4; l++)
            wbe32(c->vr[r] + 4 * l, vx[r][l]);
}

static void setup_fp_p8c_rand(CPU *c, uint8_t *ram) {
    setup_fp_p8c_vmx(c, ram);
    static const uint32_t pool32[16] = {
            0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x40000000u, 0x3FC00000u,
            0xBE800000u, 0x4E800000u, 0x4F000000u, 0x4F400000u, 0x7F7FFFFFu, 0x7F800000u,
            0xFF800000u, 0x7FC04321u, 0x00800000u, 0x00000001u,
    };
    for (int i = 0; i < 32; i++) {
        uint32_t bits32 = pool32[xr32() & 15u];
        float f;
        memcpy(&f, &bits32, 4);
        c->fpr[i] = (double)f;
    }
    for (int v = 0; v < 32; v++)
        for (int l = 0; l < 4; l++)
            wbe32(c->vr[v] + 4 * l, (xr32() & 1u) ? pool32[xr32() & 15u] : xr32());
}

static void test_phase8c_libm_vmx(void) {
    g_p8_vscr = 0u;

    /* 1. fres & frsqrte across normal, +-0.0, negative, subnormal, Inf, NaN and all 4 rounding modes */
    for (int rn = 0; rn < 4; rn++) {
        g_p8_fpscr = (uint32_t)rn;
        const uint32_t est_prog[] = {
                insn_a(59, 26, 0, 2, 0, 24, 0),  /* fres 1.0 */
                insn_a(59, 27, 0, 4, 0, 24, 0),  /* fres 3.0 */
                insn_a(59, 28, 0, 0, 0, 24, 0),  /* fres +0.0 -> ZX */
                insn_a(59, 29, 0, 1, 0, 24, 0),  /* fres -0.0 -> ZX */
                insn_a(59, 30, 0, 16, 0, 24, 0), /* fres +Inf */
                insn_a(59, 31, 0, 19, 0, 24, 0), /* fres SNaN */
                insn_a(63, 26, 0, 5, 0, 26, 0),  /* frsqrte 4.0 */
                insn_a(63, 27, 0, 4, 0, 26, 0),  /* frsqrte 3.0 */
                insn_a(63, 28, 0, 0, 0, 26, 0),  /* frsqrte +0.0 -> ZX */
                insn_a(63, 29, 0, 6, 0, 26, 0),  /* frsqrte -1.0 -> VXSQRT */
                insn_a(63, 30, 0, 13, 0, 26, 0), /* frsqrte DBL subnorm */
                insn_a(63, 31, 0, 18, 0, 26, 0), /* frsqrte QNaN */
                insn_x(63, 25, 0, 0, 583, 0),    /* mffs */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p8c_fres_frsqrte_rn%d", rn);
        run_diff(lbl, est_prog, sizeof est_prog / sizeof est_prog[0], setup_fp_p8c_vmx, 1);
    }

    /* 2. Stale fs_x[2] check + mffs / mtfsf (partial & fm=0x18 & 0xFF) / mtfsfi / mtfsb0 / mtfsb1 / mcrfs */
    g_p8_fpscr = 0u;
    const uint32_t fpscr_prog[] = {
            insn_a(63, 26, 23, 8, 9, 29, 0),                         /* fmadd pi*f9+f8 (writes non-single f8 into fs_x[2]) */
            insn_a(59, 27, 2, 3, 0, 21, 0),                          /* fadds 1.0 + 2.0 (exact single, ignores fs_x[2]) */
            insn_x(63, 4, 2, 3, 0, 0),                               /* fcmpu cr1 (sets 0x100 in fs_kind) */
            insn_x(63, 28, 0, 0, 583, 0),                            /* mffs -> settles fs_kind, XX must stay 0! */
            insn_a(59, 29, 2, 4, 0, 18, 0),                          /* fdivs 1.0/3.0 (inexact -> fs_kind != 0) */
            insn_x(63, 8, 0, 4, 64, 0),                              /* mcrfs cr2, 1 (settles fs_kind, clears EXC cr1) */
            (63u << 26) | (24u << 21) | (5u << 12) | (134u << 1),    /* mtfsfi 6, 5 */
            insn_x(63, 1, 0, 0, 38, 0),                              /* mtfsb1 1 (FEX ignored) */
            insn_x(63, 2, 0, 0, 70, 0),                              /* mtfsb0 2 (VX ignored) */
            insn_x(63, 7, 0, 0, 38, 0),                              /* mtfsb1 7 (VXSNAN -> raises FX|VX) */
            insn_x(63, 24, 0, 0, 38, 0),                             /* mtfsb1 24 (VE=1 -> raises FEX!) */
            insn_x(63, 7, 0, 0, 70, 0),                              /* mtfsb0 7 (clears VXSNAN -> clears VX & FEX) */
            (63u << 26) | (0x18u << 17) | (28u << 11) | (711u << 1), /* mtfsf 0x18, f28 (fast fs_kind=0 path) */
            insn_x(63, 25, 0, 0, 583, 0),                            /* mffs */
    };
    run_diff("p8c_fpscr_ops_and_stale_fsx2", fpscr_prog, sizeof fpscr_prog / sizeof fpscr_prog[0], setup_fp_p8c_vmx, 1);

    /* 3. fctiw & fctiwz immediately after fs_kind!=0 across RN=0..3 + all-RN arith/FMA/frsp */
    for (int rn = 0; rn < 4; rn++) {
        g_p8_fpscr = (uint32_t)rn;
        const uint32_t rn_prog[] = {
                insn_a(63, 26, 23, 8, 9, 29, 0),  /* fmadd pi*f9 + f8 */
                insn_x(63, 27, 0, 23, 14, 0),     /* fctiw after arith */
                insn_a(59, 28, 2, 4, 7, 30, 0),   /* fnmsubs round-first then negate! */
                insn_x(63, 29, 0, 28, 15, 0),     /* fctiwz immediately after fnmsubs */
                insn_a(63, 30, 2, 6, 3, 21, 0),   /* fadd 1.0 + (-1.0) -> -0.0 under RN=3 */
                insn_x(63, 31, 0, 15, 12, 0),     /* frsp (>FLT_MAX edge) */
                insn_x(63, 24, 0, 0, 583, 0),     /* mffs */
                (63u << 26) | (28u << 21) | (((rn + 1) & 3u) << 12) | (134u << 1), /* switch RN mid-block! */
                insn_a(63, 25, 23, 24, 0, 25, 0), /* fmul under new RN */
                insn_a(59, 26, 14, 2, 0, 25, 0),  /* fmuls FLT_MAX */
                insn_x(63, 27, 0, 0, 583, 0),     /* mffs */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p8c_all_rn_arith_fctiw_%d", rn);
        run_diff(lbl, rn_prog, sizeof rn_prog / sizeof rn_prog[0], setup_fp_p8c_vmx, 1);
    }

    /* 4. All newly inlined VMX float/int/convert/sat/mul ops (NJ=0 and NJ=1) */
    for (int nj = 0; nj <= 1; nj++) {
        g_p8_fpscr = 0u;
        g_p8_vscr = nj ? 0x10000u : 0u;
        const uint32_t vmx_prog[] = {
                insn_v(10, 0, 1, 0x30A, 0),   /* vcfux uimm=0 (0, +-0x80000000, UINT_MAX, 1) */
                insn_v(11, 5, 1, 0x30A, 0),   /* vcfux uimm=5 */
                insn_v(12, 4, 1, 0x34A, 0),   /* vcfsx uimm=4 */
                insn_v(13, 0, 4, 0x20A, 0),   /* vrfin */
                insn_v(14, 0, 4, 0x24A, 0),   /* vrfiz */
                insn_v(15, 0, 4, 0x28A, 0),   /* vrfip */
                insn_v(16, 0, 4, 0x2CA, 0),   /* vrfim */
                insn_v(17, 0, 5, 0x38A, 0),   /* vctuxs (includes >=2^31, negative, 2^32 clamp -> SAT!) */
                insn_v(18, 2, 6, 0x38A, 0),   /* vctuxs uimm=2 */
                insn_v(19, 0, 5, 0x3CA, 0),   /* vctsxs */
                insn_v(20, 0, 6, 0x40A, 0),   /* vmaxfp (+0/-0 vs 4,9,-1,0) */
                insn_v(21, 0, 6, 0x44A, 0),   /* vminfp */
                insn_v(22, 0, 4, 0x0C6, 1),   /* vcmpeqfp. under NJ=1 (+-0.0) */
                insn_v(23, 0, 4, 0x1C6, 1),   /* vcmpgefp. */
                insn_v(24, 0, 4, 0x2C6, 1),   /* vcmpgtfp. */
                insn_v(25, 4, 0, 0x3C6, 1),   /* vcmpbfp. */
                insn_v(26, 0, 6, 0x10A, 0),   /* vrefp */
                insn_v(27, 0, 6, 0x14A, 0),   /* vrsqrtefp */
                insn_va(28, 2, 2, 1, 38),     /* vmsumuhm */
                insn_va(29, 2, 2, 1, 40),     /* vmsumshm */
                insn_v(30, 3, 2, 0x008, 0),   /* vmuloub */
                insn_v(31, 3, 2, 0x208, 0),   /* vmuleub */
                insn_v(10, 3, 2, 0x108, 0),   /* vmulosb */
                insn_v(11, 3, 2, 0x308, 0),   /* vmulesb */
                insn_v(12, 2, 1, 0x048, 0),   /* vmulouh */
                insn_v(13, 2, 1, 0x248, 0),   /* vmuleuh */
                insn_v(14, 2, 1, 0x148, 0),   /* vmulosh */
                insn_v(15, 2, 1, 0x348, 0),   /* vmulesh */
                insn_v(16, 1, 2, 0x380, 0),   /* vaddsws (SAT!) */
                insn_v(17, 1, 2, 0x280, 0),   /* vadduws (SAT!) */
                insn_v(18, 1, 2, 0x780, 0),   /* vsubsws (SAT!) */
                insn_v(19, 1, 2, 0x680, 0),   /* vsubuws (SAT!) */
                insn_v(9, 0, 7, 0x2CA, 0),    /* vrfim on Inf/NaN/subnorm fallback */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p8c_vmx_ops_nj%d", nj);
        run_diff(lbl, vmx_prog, sizeof vmx_prog / sizeof vmx_prog[0], setup_fp_p8c_vmx, 1);
    }

    /* 5. 200-iter randomized scalar FP/FPSCR/RN + VMX convert/mul/sat stress */
    uint32_t prog[32];
    for (int iter = 0; iter < 200; iter++) {
        g_p8_fpscr = (xr32() & 3u) | ((xr32() & 1u) ? 0x02000000u : 0u);
        g_p8_vscr = (xr32() & 1u) ? 0x10000u : 0u;
        size_t n = 0;
        while (n < 18) {
            uint32_t pick = xr32() % 7u;
            uint32_t d = xr32() & 31u, a = xr32() & 31u, b = xr32() & 31u, c = xr32() & 31u;
            if (pick < 2) {
                uint32_t op = (xr32() & 1u) ? 59u : 63u;
                static const uint32_t xos[] = {18, 20, 21, 25, 28, 29, 30, 31};
                uint32_t xo = xos[xr32() & 7u];
                prog[n++] = insn_a(op, d, a, xo == 25 ? 0 : b, (xo == 25 || xo >= 28) ? c : 0, xo, 0);
            } else if (pick == 2) {
                uint32_t which = xr32() % 6u;
                if (which == 0)
                    prog[n++] = (63u << 26) | (28u << 21) | ((xr32() & 3u) << 12) | (134u << 1); /* mtfsfi 7, rn */
                else if (which == 1)
                    prog[n++] = insn_x(63, d, 0, 0, 583, 0); /* mffs */
                else if (which == 2)
                    prog[n++] = insn_x(63, d, 0, b, (xr32() & 1u) ? 14u : 15u, 0); /* fctiw/z */
                else if (which == 3)
                    prog[n++] = insn_a(59, d, 0, b, 0, 24, 0); /* fres */
                else if (which == 4)
                    prog[n++] = insn_a(63, d, 0, b, 0, 26, 0); /* frsqrte */
                else
                    prog[n++] = insn_x(63, (d & 7u) << 2, 0, (a & 7u) << 2, 64, 0); /* mcrfs */
            } else if (pick == 3) {
                static const uint32_t fx[] = {0x20A, 0x24A, 0x28A, 0x2CA, 0x40A, 0x44A, 0x10A, 0x14A};
                prog[n++] = insn_v(d, a, b, fx[xr32() & 7u], 0);
            } else if (pick == 4) {
                static const uint32_t cx[] = {0x30A, 0x34A, 0x38A, 0x3CA};
                prog[n++] = insn_v(d, a & 7u, b, cx[xr32() & 3u], 0);
            } else if (pick == 5) {
                static const uint32_t sx[] = {0x380, 0x280, 0x780, 0x680, 0x008, 0x208, 0x108, 0x308, 0x048, 0x248, 0x148, 0x348};
                prog[n++] = insn_v(d, a, b, sx[xr32() % 12u], 0);
            } else {
                prog[n++] = insn_va(d, a, b, c, (xr32() & 1u) ? 38u : 40u);
            }
        }
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p8c_rand_%03d", iter);
        run_diff(lbl, prog, n, setup_fp_p8c_rand, 1);
    }
}

static void setup_phase9_fp_vmx(CPU *c, uint8_t *ram) {
    setup_fp_p8c_vmx(c, ram);
    /* Add exact-square and tiny-underflow operands in f20..f25 for FMA cancellation & underflow tests */
    c->fpr[20] = 3.0;              /* sqrt = 3.0 -> 3.0*3.0 - 9.0 == 0.0 */
    c->fpr[21] = 9.0;
    c->fpr[22] = 0.000000000000000000000000000001; /* 1e-30 (single normal -> sq underflows to 0!) */
    uint64_t f32_tiny = 0x39B4484C00000000ULL;     /* ~1e-30 exact float as double */
    memcpy(&c->fpr[22], &f32_tiny, 8);
    c->fpr[23] = 1e-200;                           /* double normal -> sq underflows to 0! */
    uint64_t ninf = 0xFFF0000000000000ULL;
    memcpy(&c->fpr[24], &ninf, 8);                 /* -Inf */
    c->fpr[25] = 1e20;                             /* > INT32_MAX for fctiwz j_inv */
    /* Byte shift test vectors: v10 = edge bytes, v11 = uniform shift (3 | 0xA8), v12 = heterogeneous shifts */
    static const uint8_t edge_b[16] = {
            0x00, 0x01, 0x02, 0x7E, 0x7F, 0x80, 0x81, 0xFE,
            0xFF, 0x55, 0xAA, 0x33, 0xCC, 0x0F, 0xF0, 0x96
    };
    memcpy(c->vr[10], edge_b, 16);
    memset(c->vr[11], 0xAB, 16);                   /* 0xAB & 7 == 3 uniform */
    for (int i = 0; i < 16; i++)
        c->vr[12][i] = (uint8_t)(i * 3u + 1u);     /* heterogeneous 0..7 */
    /* vsumsws test vectors */
    wbe32(c->vr[13] + 0, 1000); wbe32(c->vr[13] + 4, -200);
    wbe32(c->vr[13] + 8, 300);  wbe32(c->vr[13] + 12, -50);
    wbe32(c->vr[14] + 0, 0x11111111u); wbe32(c->vr[14] + 4, 0x22222222u);
    wbe32(c->vr[14] + 8, 0x33333333u); wbe32(c->vr[14] + 12, 42u);
    /* Positive overflow (> INT32_MAX) */
    wbe32(c->vr[15] + 0, 0x40000000u); wbe32(c->vr[15] + 4, 0x40000000u);
    wbe32(c->vr[15] + 8, 0x40000000u); wbe32(c->vr[15] + 12, 0x40000000u);
    /* Negative underflow (< INT32_MIN) */
    wbe32(c->vr[16] + 0, 0xC0000000u); wbe32(c->vr[16] + 4, 0xC0000000u);
    wbe32(c->vr[16] + 8, 0xC0000000u); wbe32(c->vr[16] + 12, 0xC0000000u);
    /* Exact INT32_MAX without saturation */
    wbe32(c->vr[17] + 0, 0x7FFFFFF0u); wbe32(c->vr[17] + 4, 5u);
    wbe32(c->vr[17] + 8, 5u);          wbe32(c->vr[17] + 12, 5u);
    wbe32(c->vr[18] + 0, 0xDEADBEEFu); wbe32(c->vr[18] + 4, 0xCAFEBABEu);
    wbe32(c->vr[18] + 8, 0x12345678u); wbe32(c->vr[18] + 12, 0u);
    c->gpr[20] = DATA_BASE;
    c->gpr[21] = DATA_BASE + 0x100u;
    wbe32(ram + DATA_BASE, 0x3FC00000u); /* 1.5f */
    wbe32(ram + DATA_BASE + 8, 0x400921FBu);
    wbe32(ram + DATA_BASE + 12, 0x54442D18u);
}

static void setup_phase9_fpr_dsi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    c->msr |= MSR_FP | MSR_VEC;
    c->fpr[2] = 1.5;
    c->fpr[3] = 2.25;
    c->fpr[5] = 99.0;
    c->gpr[20] = 0x10022000u; /* valid HTAB page */
    c->gpr[21] = 0x10099000u; /* unmapped -> DSI! */
    wbe32(ram + DATA_BASE + 0x2000u, 0x40400000u); /* 3.0f */
}

static void test_phase9_agent_fp_vmx(void) {
    g_p8_vscr = 0u;

    /* 1. FPSCR.NI = 1 (0x04) across all FP fast paths, RN=0..3, XX=0/1 */
    for (int rn = 0; rn < 4; rn++) {
        for (int xx = 0; xx <= 1; xx++) {
            g_p8_fpscr = (uint32_t)rn | 0x04u | (xx ? 0x82000000u : 0u);
            const uint32_t ni_prog[] = {
                    insn_a(59, 26, 2, 3, 4, 29, 0),  /* fmadds */
                    insn_a(59, 27, 20, 21, 20, 30, 0),/* fnmsubs exact zero! */
                    insn_a(63, 28, 2, 4, 0, 18, 0),  /* fdiv 1/3 */
                    insn_x(63, 29, 0, 28, 12, 0),    /* frsp */
                    insn_x(63, 30, 0, 26, 15, 0),    /* fctiwz */
                    insn_a(59, 31, 0, 4, 0, 24, 0),  /* fres */
                    insn_a(63, 26, 0, 5, 0, 26, 0),  /* frsqrte */
                    insn_x(63, 27, 0, 0, 583, 0),    /* mffs */
            };
            char lbl[48];
            snprintf(lbl, sizeof lbl, "p9_ni1_rn%d_xx%d", rn, xx);
            run_diff(lbl, ni_prog, sizeof ni_prog / sizeof ni_prog[0], setup_phase9_fp_vmx, 1);
        }
    }

    /* 2. FMA exact-zero cancellation (single & double) + tiny underflow to zero across RN=0..3 */
    for (int rn = 0; rn < 4; rn++) {
        g_p8_fpscr = (uint32_t)rn;
        const uint32_t fma_z_prog[] = {
                insn_a(59, 26, 20, 21, 20, 30, 0), /* fnmsubs -(3*3 - 9) = +-0.0 */
                insn_a(59, 27, 20, 21, 20, 28, 0), /* fmsubs   (3*3 - 9) = +-0.0 */
                insn_a(63, 28, 20, 21, 20, 30, 0), /* fnmsub  -(3*3 - 9) = +-0.0 */
                insn_a(63, 29, 20, 21, 20, 28, 0), /* fmsub    (3*3 - 9) = +-0.0 */
                insn_x(63, 30, 0, 21, 40, 0),      /* fneg f30 = -9.0 */
                insn_a(59, 31, 20, 30, 20, 29, 0), /* fmadds   (3*3 + -9) = +-0.0 */
                insn_a(63, 26, 20, 30, 20, 31, 0), /* fnmadd  -(3*3 + -9) = +-0.0 */
                insn_x(63, 27, 0, 0, 583, 0),      /* mffs: must have UX=0, XX=0! */
                insn_a(59, 28, 22, 0, 22, 29, 0),  /* fmadds (1e-30f*1e-30f + 0.0f) -> underflow UX|XX! */
                insn_a(63, 29, 23, 0, 23, 30, 0),  /* fnmsub -(1e-200*1e-200 - 0.0) -> underflow UX|XX! */
                insn_x(63, 30, 0, 0, 583, 0),      /* mffs */
        };
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p9_fma_zero_underflow_rn%d", rn);
        run_diff(lbl, fma_z_prog, sizeof fma_z_prog / sizeof fma_z_prog[0], setup_phase9_fp_vmx, 1);
    }

    /* 3. Rc=1 (CR1) across ALL fast-path FP instructions */
    g_p8_fpscr = 0u;
    const uint32_t rc1_prog[] = {
            insn_x(63, 26, 0, 2, 72, 1),                             /* fmr. */
            insn_x(63, 27, 0, 2, 40, 1),                             /* fneg. */
            insn_x(63, 28, 0, 27, 264, 1),                           /* fabs. */
            insn_x(63, 29, 0, 2, 136, 1),                            /* fnabs. */
            insn_a(63, 30, 27, 3, 2, 23, 1),                         /* fsel. */
            insn_a(59, 26, 2, 4, 0, 18, 1),                          /* fdivs. 1/3 -> raises FX|XX -> CR1 updates! */
            insn_a(59, 27, 2, 3, 4, 29, 1),                          /* fmadds. */
            insn_a(63, 28, 20, 21, 20, 30, 1),                       /* fnmsub. */
            insn_x(63, 29, 0, 26, 12, 1),                            /* frsp. */
            insn_x(63, 30, 0, 27, 15, 1),                            /* fctiwz. */
            insn_x(63, 31, 0, 27, 14, 1),                            /* fctiw. */
            insn_a(59, 26, 0, 4, 0, 24, 1),                          /* fres. */
            insn_a(63, 27, 0, 5, 0, 26, 1),                          /* frsqrte. */
            insn_x(63, 28, 0, 0, 583, 1),                            /* mffs. */
            insn_x(63, 1, 0, 0, 38, 1),                              /* mtfsb1. 1 (ignored bit, CR1 still set!) */
            insn_x(63, 2, 0, 0, 70, 1),                              /* mtfsb0. 2 */
            insn_x(63, 0, 0, 0, 70, 1),                              /* mtfsb0. 0 (clear FX -> CR1 updates!) */
            (63u << 26) | (0u << 21) | (0x9u << 12) | (134u << 1) | 1u, /* mtfsfi. 0, 9 */
            (63u << 26) | (0xFFu << 17) | (28u << 11) | (711u << 1) | 1u, /* mtfsf. 0xFF, f28 */
    };
    run_diff("p9_fp_rc1_all", rc1_prog, sizeof rc1_prog / sizeof rc1_prog[0], setup_phase9_fp_vmx, 1);

    /* 4. frsqrte/fres +-0.0 and +-Inf inline fast paths (ZX=0 -> ZX=1 + Rc=1) */
    for (int z = 0; z <= 1; z++) {
        g_p8_fpscr = z ? 0x04000000u : 0u;
        const uint32_t est_edge_prog[] = {
                insn_a(63, 26, 0, 0, 0, 26, 1),  /* frsqrte. +0.0 -> +Inf, ZX */
                insn_a(63, 27, 0, 1, 0, 26, 1),  /* frsqrte. -0.0 -> -Inf, ZX */
                insn_a(63, 28, 0, 16, 0, 26, 1), /* frsqrte. +Inf -> +0.0 */
                insn_a(59, 29, 0, 0, 0, 24, 1),  /* fres. +0.0 -> +Inf, ZX */
                insn_a(59, 30, 0, 1, 0, 24, 1),  /* fres. -0.0 -> -Inf, ZX */
                insn_a(59, 31, 0, 16, 0, 24, 1), /* fres. +Inf -> +0.0 */
                insn_a(59, 26, 0, 24, 0, 24, 1), /* fres. -Inf -> -0.0 */
                insn_x(63, 25, 0, 0, 583, 0),    /* mffs */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p9_est_zero_inf_z%d", z);
        run_diff(lbl, est_edge_prog, sizeof est_edge_prog / sizeof est_edge_prog[0], setup_phase9_fp_vmx, 1);
    }

    /* 5. fctiw/fctiwz FPRF settling: next_mode==2, fp_settle_fprf_fn, fcmpu C-bit, j_inv, and next_mode==1 chain */
    g_p8_fpscr = 0x82000000u;
    const uint32_t fctiw_prog[] = {
            insn_a(59, 26, 2, 3, 4, 29, 0),  /* fmadds -> next_mode==1 (skips fs_x/fs_kind) */
            insn_a(59, 27, 26, 2, 3, 25, 0), /* fmuls -> next_mode==2 (inline FPRF before fctiwz) */
            insn_x(63, 28, 0, 27, 15, 0),    /* fctiwz (sees fs_kind==0) */
            insn_x(63, 29, 0, 0, 583, 0),    /* mffs: verify FPRF matches fmuls! */
            insn_a(59, 30, 20, 21, 20, 30, 0),/* fnmsubs -> -0.0 (sets fs_kind!=0) */
            insn_x(63, 31, 0, 30, 72, 0),    /* fmr (does not touch fs_kind) */
            insn_x(63, 26, 0, 27, 15, 0),    /* fctiwz -> calls fp_settle_fprf_fn (-0.0 -> FPRF=0x12000) */
            insn_x(63, 29, 0, 0, 583, 0),    /* mffs: verify FPRF==0x12000! */
            insn_a(59, 30, 20, 21, 20, 30, 0),/* fnmsubs -> -0.0 (C=1 in FPRF!) */
            insn_x(63, 8, 2, 3, 0, 0),       /* fcmpu cr2, 1.0, 2.0 (writes FPCC=8, sets fs_kind|=0x100) */
            insn_x(63, 26, 0, 27, 15, 0),    /* fctiwz -> fp_settle_fprf_fn must set ONLY C=1 (FPRF=0x18000)! */
            insn_x(63, 29, 0, 0, 583, 0),    /* mffs */
            insn_a(59, 26, 2, 3, 0, 21, 0),  /* fadds -> next_mode==2 before j_inv fctiwz */
            insn_x(63, 27, 0, 25, 15, 0),    /* fctiwz(1e20) -> j_inv slow path, FPRF must still match fadds! */
            insn_x(63, 29, 0, 0, 583, 0),    /* mffs */
    };
    run_diff("p9_fctiw_fprf_settle", fctiw_prog, sizeof fctiw_prog / sizeof fctiw_prog[0], setup_phase9_fp_vmx, 1);

    /* 6. Dirty cached FPR preserved across faulting lfd/lfs DSI + FP<->VMX interleave + bcl 20,31,$+4 + aliasing */
    const uint32_t fpr_dsi_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),
            insn_d(24, 16, 16, MSR_DR),
            insn_x(31, 16, 0, 0, 146, 0),    /* DR=1 */
            insn_a(63, 5, 2, 3, 0, 21, 0),   /* fadd f5, f2, f3 (f5 dirty in XMM cache = 3.75!) */
            insn_d(48, 6, 20, 0),            /* lfs f6, 0(r20) (valid -> 3.0) */
            insn_d(50, 5, 21, 0),            /* lfd f5, 0(r21) -> DSI! f5 MUST keep 3.75! */
    };
    run_diff("p9_fpr_cache_lfd_dsi", fpr_dsi_prog, sizeof fpr_dsi_prog / sizeof fpr_dsi_prog[0],
             setup_phase9_fpr_dsi, 1);

    g_p8_fpscr = 0x82000000u;
    const uint32_t interleave_prog[] = {
            insn_bc(20, 31, 4, 0, 1),        /* bcl 20, 31, $+4 (stays in block!) */
            insn_mfspr(31, 8),               /* mflr r31 */
            insn_d(48, 26, 20, 0),           /* lfs f26, 0(r20) */
            insn_d(50, 27, 20, 8),           /* lfd f27, 8(r20) */
            insn_a(59, 26, 26, 2, 3, 29, 0), /* fmadds f26, f26, f3, f2 (d==a!) */
            insn_a(63, 18, 18, 2, 0, 21, 0), /* fadd f18, f18(QNaN), f2 (d==a slow path!) */
            insn_v(20, 10, 11, 0x104, 0),    /* vslb (switches XMM mode 1 -> 0, flushes dirty FPRs!) */
            insn_v(21, 10, 11, 0x304, 0),    /* vsrab (dirty VR!) */
            insn_a(63, 28, 26, 27, 0, 21, 0),/* fadd (switches XMM mode 0 -> 1, flushes dirty VRs!) */
            insn_d(52, 28, 21, 0),           /* stfs f28, 0(r21) */
            insn_d(54, 28, 21, 8),           /* stfd f28, 8(r21) */
            insn_v(22, 20, 21, 0x788, 0),    /* vsumsws (switches back 1 -> 0!) */
            insn_x(31, 22, 0, 21, 231, 0),   /* stvx v22, 0, r21 */
    };
    run_diff("p9_interleave_bcl_alias", interleave_prog, sizeof interleave_prog / sizeof interleave_prog[0],
             setup_phase9_fp_vmx, 1);

    /* 7. VMX vslb/vsrb/vsrab/vrlb (uniform 0..7 + heterogeneous + aliasing) and vsumsws (normal + pos/neg sat + exact max) */
    for (int sh = 0; sh < 8; sh++) {
        g_p8_vscr = 0u;
        const uint32_t bsh_prog[] = {
                insn_v(19, (uint32_t)sh, 0, 0x30C, 0), /* vspltisb v19, sh (uniform sh) */
                insn_v(20, 10, 19, 0x104, 0),          /* vslb */
                insn_v(21, 10, 19, 0x204, 0),          /* vsrb */
                insn_v(22, 10, 19, 0x304, 0),          /* vsrab */
                insn_v(23, 10, 19, 0x004, 0),          /* vrlb */
                insn_v(24, 10, 11, 0x104, 0),          /* vslb with high bits 0xA8 ignored */
                insn_v(25, 10, 12, 0x104, 0),          /* vslb heterogeneous fallback */
                insn_v(26, 10, 12, 0x204, 0),          /* vsrb heterogeneous fallback */
                insn_v(27, 10, 12, 0x304, 0),          /* vsrab heterogeneous fallback */
                insn_v(28, 10, 12, 0x004, 0),          /* vrlb heterogeneous fallback */
                insn_v(10, 10, 19, 0x304, 0),          /* vsrab d==a alias! */
                insn_v(19, 10, 19, 0x004, 0),          /* vrlb d==b alias! */
        };
        char lbl[32];
        snprintf(lbl, sizeof lbl, "p9_vmx_byte_shifts_%d", sh);
        run_diff(lbl, bsh_prog, sizeof bsh_prog / sizeof bsh_prog[0], setup_phase9_fp_vmx, 1);
    }
    {
        g_p8_vscr = 0u;
        const uint32_t sum_nosat_prog[] = {
                insn_v(20, 13, 14, 0x788, 0), /* normal sum (no sat) */
                insn_v(21, 17, 18, 0x788, 0), /* exact INT32_MAX (no sat!) */
                insn_v(22, 0, 0, 0x604, 0),   /* mfvscr -> SAT must be 0! */
        };
        run_diff("p9_vsumsws_nosat", sum_nosat_prog, sizeof sum_nosat_prog / sizeof sum_nosat_prog[0],
                 setup_phase9_fp_vmx, 1);

        const uint32_t sum_psat_prog[] = {
                insn_v(20, 15, 14, 0x788, 0), /* positive overflow -> 0x7FFFFFFF, SAT=1 */
                insn_v(22, 0, 0, 0x604, 0),
        };
        run_diff("p9_vsumsws_pos_sat", sum_psat_prog, sizeof sum_psat_prog / sizeof sum_psat_prog[0],
                 setup_phase9_fp_vmx, 1);

        const uint32_t sum_nsat_prog[] = {
                insn_v(20, 16, 18, 0x788, 0), /* negative underflow -> 0x80000000, SAT=1 */
                insn_v(22, 0, 0, 0x604, 0),
        };
        run_diff("p9_vsumsws_neg_sat", sum_nsat_prog, sizeof sum_nsat_prog / sizeof sum_nsat_prog[0],
                 setup_phase9_fp_vmx, 1);
    }

    /* 8. Randomized stress mixing FP (Rc=0/1, NI=0/1, RN=0..3, fctiwz, fres, frsqrte, FMA) & VMX byte shifts/vsumsws */
    for (int iter = 0; iter < 200; iter++) {
        g_p8_fpscr = (uint32_t)(iter & 3) | ((iter & 4) ? 0x04u : 0u) | ((iter & 8) ? 0x82000000u : 0u);
        g_p8_vscr = (iter & 16) ? 0x10000u : 0u;
        uint32_t prog[24];
        size_t n = 0;
        while (n < 18) {
            uint32_t pick = xr32() % 8u;
            uint32_t d = xr32() & 31u, a = xr32() & 31u, b = xr32() & 31u, c = xr32() & 31u, rc = xr32() & 1u;
            if (pick == 0) {
                static const uint32_t fxo5[] = {18, 20, 21, 25, 28, 29, 30, 31};
                uint32_t op = (xr32() & 1u) ? 59u : 63u;
                prog[n++] = insn_a(op, d, a, b, c, fxo5[xr32() & 7u], rc);
            } else if (pick == 1) {
                prog[n++] = insn_x(63, d, 0, b, (xr32() & 1u) ? 14u : 15u, rc);
            } else if (pick == 2) {
                prog[n++] = (xr32() & 1u) ? insn_a(59, d, 0, b, 0, 24, rc) : insn_a(63, d, 0, b, 0, 26, rc);
            } else if (pick == 3) {
                static const uint32_t mxo[] = {12, 40, 72, 136, 264, 583};
                prog[n++] = insn_x(63, d, 0, b, mxo[xr32() % 6u], rc);
            } else if (pick == 4) {
                prog[n++] = insn_x(63, (d & 7u) << 2, a, b, (xr32() & 1u) ? 0u : 32u, 0);
            } else if (pick == 5) {
                static const uint32_t bsh[] = {0x004, 0x104, 0x204, 0x304};
                uint32_t vb = (xr32() & 1u) ? 11u : b;
                prog[n++] = insn_v(d, a, vb, bsh[xr32() & 3u], 0);
            } else if (pick == 6) {
                prog[n++] = insn_v(d, a, b, 0x788, 0);
            } else {
                prog[n++] = insn_bc(20, 31, 4, 0, 1);
            }
        }
        prog[n++] = insn_x(63, 31, 0, 0, 583, 0);
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p9_rand_%03d", iter);
        run_diff(lbl, prog, n, setup_fp_p8c_rand, 1);
    }
}

/* --- Phase 10A: the real panion path (Leopard ___sqrt / _sin FPSCR probes) and the remaining VMX helper exits --- */
static const uint64_t p10a_fpool[16] = {
        0x7FF0000000000000ull, /* f16: +Inf (___sqrt f11) */
        0xFFF0000000000000ull, /* f17: -Inf */
        0x0010000000000000ull, /* f18: DBL_MIN */
        0x0000000000000001ull, /* f19: min subnormal */
        0x8010000000000000ull, /* f20: -DBL_MIN */
        0x7FEFFFFFFFFFFFFFull, /* f21: DBL_MAX */
        0x3FF8000000000000ull, /* f22: 1.5 */
        0x0000000000000000ull, /* f23: +0 */
        0x8000000000000000ull, /* f24: -0 */
        0x7FF8000000001234ull, /* f25: QNaN */
        0x4000000000000000ull, /* f26: 2.0 */
        0xC008000000000000ull, /* f27: -3.0 */
        0x3FE0000000000001ull, /* f28: 0.5 + ulp (___sqrt f9) */
        0x0700000000000000ull, /* f29: ___sqrt tiny addend */
        0x47F0000000000000ull, /* f30: 2^128 (___sqrt f12) */
        0x37F0000000000000ull, /* f31: 2^-128 (___sqrt f13) */
};
static double g_p10a_x;

static void setup_p10a_fp(CPU *c, uint8_t *ram) {
    setup_fp_p8(c, ram);
    for (int i = 0; i < 16; i++)
        memcpy(&c->fpr[16 + i], &p10a_fpool[i], 8);
    /* ___sqrt operand and its two single-precision seeds (what the lhzx table + lfs pair produce) */
    c->fpr[1] = g_p10a_x;
    c->fpr[2] = (double)(float)sqrt(g_p10a_x);
    c->fpr[3] = (double)(float)(0.5 / sqrt(g_p10a_x));
}

static void setup_p10a_fp_rand(CPU *c, uint8_t *ram) {
    setup_fp_p8(c, ram);
    for (int i = 0; i < 32; i++)
        memcpy(&c->fpr[i], &p10a_fpool[xr32() & 15u], 8);
    c->fpscr = (xr32() & 3u) | ((xr32() & 1u) ? 0x82000000u : 0u) | ((xr32() & 1u) ? 0x00004000u : 0u);
}

static void setup_p10a_vmx(CPU *c, uint8_t *ram) {
    setup_fp_p8(c, ram);
    static const uint32_t vv[24][4] = {
            {0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u}, /* v0 */
            {0x00017F80u, 0x81FEFF55u, 0xAA33CC0Fu, 0xF096695Au}, /* v1: signed/unsigned byte edges */
            {0xFF80017Fu, 0xFFFFFFFFu, 0x80808080u, 0x02FD7E81u}, /* v2: byte multipliers */
            {0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x12345678u}, /* v3: accumulators (wrap) */
            {0x01040710u, 0x13161A1Du, 0xF8FA0B0Eu, 0x21AF3CC5u}, /* v4: heterogeneous byte counts + high bits */
            {0x0000FFF1u, 0x0010000Fu, 0x80070008u, 0x7FF20003u}, /* v5: heterogeneous halfword counts */
            {0x00000000u, 0xFFFFFFE1u, 0x0000001Fu, 0x80000010u}, /* v6: heterogeneous word counts */
            {0x01FFFFFFu, 0x00808080u, 0xFF123456u, 0x80000000u}, /* v7: vpkpx pixels */
            {0x7F7F7F7Fu, 0x00F8F8F8u, 0x01070707u, 0xFEDCBA98u}, /* v8: vpkpx pixels */
            {0x00000005u, 0x00000005u, 0x00000005u, 0x00000005u}, /* v9: uniform count 5 */
            {0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u}, /* v10: +-0, +-Inf */
            {0x7FC01234u, 0x7F800001u, 0x00000001u, 0x807FFFFFu}, /* v11: QNaN, SNaN, +-denormal */
            {0x7F000000u, 0xFF000000u, 0x7E800000u, 0x3FC00000u}, /* v12: +-2^127, 2^126, 1.5 */
            {0x00800000u, 0x00400000u, 0x40400000u, 0xBE800000u}, /* v13: FLT_MIN, denormal, 3, -0.25 */
            {0xFFC0ABCDu, 0x3F800000u, 0x7F7FFFFFu, 0x1F800000u}, /* v14: -QNaN, 1, FLT_MAX, 2^-64 */
            {0x1F800000u, 0x3F000000u, 0xBF800000u, 0x7F800000u}, /* v15: 2^-64, 0.5, -1, +Inf */
            {0x7FA00000u, 0x00000000u, 0x80000000u, 0x00800000u}, /* v16: SNaN, +0, -0, FLT_MIN */
            {0x3F000000u, 0x3F000000u, 0x80800000u, 0x00FFFFFFu}, /* v17: 0.5, 0.5, -FLT_MIN, ~2*FLT_MIN */
            {0x5F800000u, 0xDF800000u, 0x7FC00000u, 0x3F800001u}, /* v18: 2^64, -2^64, QNaN, 1+ulp */
    };
    for (int r = 0; r < 19; r++)
        for (int l = 0; l < 4; l++)
            wbe32(c->vr[r] + 4 * l, vv[r][l]);
}

static void setup_p10a_vmx_rand(CPU *c, uint8_t *ram) {
    setup_fp_p8(c, ram);
    static const uint32_t pool32[24] = {
            0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC01234u, 0x7F800001u, 0xFFC0ABCDu, 0x00000001u,
            0x807FFFFFu, 0x00800000u, 0x80800000u, 0x00400000u, 0x7F7FFFFFu, 0x7F000000u, 0x1F800000u, 0x20000000u,
            0x3F800000u, 0xBF800000u, 0x3F000000u, 0x40400000u, 0x5F800000u, 0x3F800001u, 0x00FFFFFFu, 0x34000000u,
    };
    c->vscr = (xr32() & 1u) ? 0x10000u : 0u;
    for (int v = 0; v < 32; v++)
        for (int l = 0; l < 4; l++)
            wbe32(c->vr[v] + 4 * l, (xr32() & 3u) ? pool32[xr32() % 24u] : xr32());
}

static void test_phase10a_real_panion(void) {
    g_p8_vscr = 0u;
    g_p10a_x = 2.0;

    /* 1. Double FP fast path with +-Inf operands (no invalid case: exact +-Inf, FPRF 0x05/0x09, no flags), invalid
     *    cases (helper), x/0 and overflow (helper), zero-factor FMA with DBL_MIN/subnormal/DBL_MAX addends (the
     *    Leopard _sin probe), across RN=0..3, XX=0/1, Rc=0/1, and with VE/ZE enables (fast path off). */
    static const uint32_t ens[3] = {0u, 0x80u, 0x10u};
    for (int en = 0; en < 3; en++) {
        for (int rn = 0; rn < 4; rn++) {
            for (int xx = 0; xx <= 1; xx++) {
                for (int rc = 0; rc <= 1; rc++) {
                    if (en && (rn || rc))
                        continue;
                    g_p8_fpscr = (uint32_t)rn | (xx ? 0x82000000u : 0u) | ens[en];
                    const uint32_t inf_prog[] = {
                            insn_a(63, 0, 16, 22, 0, 21, rc),  /* fadd   +Inf + 1.5 */
                            insn_a(63, 1, 16, 17, 0, 21, rc),  /* fadd   +Inf + -Inf (VXISI) */
                            insn_a(63, 2, 17, 22, 0, 20, rc),  /* fsub   -Inf - 1.5 */
                            insn_a(63, 3, 16, 16, 0, 20, rc),  /* fsub   +Inf - +Inf (VXISI) */
                            insn_a(63, 4, 16, 0, 27, 25, rc),  /* fmul   +Inf * -3 */
                            insn_a(63, 5, 16, 0, 23, 25, rc),  /* fmul   +Inf * +0 (VXIMZ) */
                            insn_a(63, 6, 22, 16, 0, 18, rc),  /* fdiv   1.5 / +Inf = +0 */
                            insn_a(63, 7, 17, 27, 0, 18, rc),  /* fdiv   -Inf / -3 = +Inf */
                            insn_a(63, 8, 16, 17, 0, 18, rc),  /* fdiv   Inf / Inf (VXIDI) */
                            insn_a(63, 9, 22, 23, 0, 18, rc),  /* fdiv   1.5 / +0 (ZX) */
                            insn_a(63, 10, 21, 0, 26, 25, rc), /* fmul   DBL_MAX * 2 (OX) */
                            insn_a(63, 11, 23, 19, 22, 29, rc),/* fmadd  0 * 1.5 + subnormal */
                            insn_a(63, 12, 22, 18, 23, 29, rc),/* fmadd  1.5 * 0 + DBL_MIN */
                            insn_a(63, 13, 23, 20, 27, 28, rc),/* fmsub  0 * -3 - -DBL_MIN */
                            insn_a(63, 14, 16, 26, 22, 31, rc),/* fnmadd -(Inf * 1.5 + 2) */
                            insn_a(63, 15, 22, 16, 16, 30, rc),/* fnmsub -(1.5 * Inf - Inf) (VXISI) */
                            insn_a(63, 0, 16, 17, 22, 29, rc), /* fmadd  Inf * 1.5 + -Inf (VXISI) */
                            insn_a(63, 1, 25, 26, 22, 29, rc), /* fmadd  NaN * 1.5 + 2 */
                            insn_a(63, 2, 23, 19, 24, 30, rc), /* fnmsub -(0 * -0 - subnormal) */
                            insn_a(63, 3, 31, 20, 23, 29, rc), /* fmadd  2^-128 * 0 + -DBL_MIN */
                            insn_a(63, 4, 23, 24, 27, 29, rc), /* fmadd  0 * -3 + -0 = -0 */
                            insn_a(63, 5, 28, 29, 16, 29, rc), /* fmadd  (0.5+ulp) * Inf + tiny (___sqrt) */
                            insn_a(63, 6, 16, 29, 23, 29, rc), /* fmadd  Inf * 0 + tiny (VXIMZ) */
                            insn_a(63, 7, 22, 16, 22, 31, rc), /* fnmadd -(1.5 * 1.5 + Inf) */
                            insn_a(63, 8, 17, 0, 17, 25, rc),  /* fmul   -Inf * -Inf */
                            insn_a(63, 9, 16, 25, 0, 21, rc),  /* fadd   Inf + NaN */
                            insn_a(63, 10, 21, 21, 0, 21, rc), /* fadd   DBL_MAX + DBL_MAX (OX) */
                            insn_a(63, 11, 19, 19, 0, 20, rc), /* fsub   subnormal - subnormal */
                            insn_a(63, 12, 18, 0, 31, 25, rc), /* fmul   DBL_MIN * 2^-128 (UX) */
                            insn_a(63, 13, 23, 21, 26, 29, rc),/* fmadd  0 * 2 + DBL_MAX */
                            insn_a(59, 14, 16, 22, 0, 21, rc), /* fadds  +Inf + 1.5 */
                            insn_a(59, 15, 16, 0, 27, 25, rc), /* fmuls  +Inf * -3 */
                            insn_a(59, 0, 23, 19, 22, 29, rc), /* fmadds 0 * 1.5 + subnormal */
                            insn_x(63, 14, 0, 0, 583, 0),      /* mffs */
                    };
                    char lbl[48];
                    snprintf(lbl, sizeof lbl, "p10a_fp_inf_en%d_rn%d_xx%d_rc%d", en, rn, xx, rc);
                    run_diff(lbl, inf_prog, sizeof inf_prog / sizeof inf_prog[0], setup_p10a_fp, 1);
                    /* Each op alone, with its own FPRF/FX/FR/FI observed by an mffs right after it */
                    for (size_t k = 0; k + 1 < sizeof inf_prog / sizeof inf_prog[0]; k++) {
                        uint32_t d = (inf_prog[k] >> 21) & 31u;
                        const uint32_t one[2] = {inf_prog[k], insn_x(63, (d + 1u) & 15u, 0, 0, 583, 0)};
                        snprintf(lbl, sizeof lbl, "p10a_fp_inf_en%d_rn%d_xx%d_rc%d_op%02zu", en, rn, xx, rc, k);
                        run_diff(lbl, one, 2, setup_p10a_fp, 1);
                    }
                }
            }
        }
    }

    /* 2. Leopard libSystem ___sqrt transcribed (the sqrtf path panion takes): save FPSCR, 2^-128*2^128 probe,
     *    mtfsf 255 (clear), (0.5+ulp)*Inf+tiny probe, range fcmpu, Newton body, mtfsf 255 restore, final fmadd. */
    static const uint32_t sq_fpscr[4] = {0u, 0x82000000u, 0x00000001u, 0x82004003u};
    static const double sq_x[4] = {2.0, 0.3, 1e10, 123456.789};
    for (int fi = 0; fi < 4; fi++) {
        for (int xi = 0; xi < 4; xi++) {
            g_p8_fpscr = sq_fpscr[fi];
            g_p10a_x = sq_x[xi];
            const uint32_t sqrt_prog[] = {
                    insn_x(63, 15, 0, 0, 583, 0),                               /* mffs f15 (saved f31) */
                    insn_x(63, 13, 0, 31, 72, 0),                               /* fmr f13, 2^-128 */
                    insn_x(63, 12, 0, 30, 72, 0),                               /* fmr f12, 2^128 */
                    insn_x(63, 0, 0, 23, 72, 0),                                /* fmr f0, +0 */
                    insn_a(63, 13, 13, 0, 12, 29, 0),                           /* fmadd 13,13,12,0 */
                    (63u << 26) | (0xFFu << 17) | (0u << 11) | (711u << 1),     /* mtfsf 255, f0 */
                    insn_x(63, 9, 0, 28, 72, 0),                                /* fmr f9, 0.5+ulp */
                    insn_x(63, 0, 0, 29, 72, 0),                                /* fmr f0, tiny */
                    insn_x(63, 11, 0, 16, 72, 0),                               /* fmr f11, +Inf */
                    insn_a(63, 0, 9, 0, 11, 29, 0),                             /* fmadd 0,9,11,0 */
                    insn_x(63, 0, 0, 31, 72, 0),                                /* fmr f0, 2^-128 */
                    insn_x(63, 7u << 2, 1, 0, 0, 0),                            /* fcmpu cr7, f1, f0 */
                    insn_x(63, 7u << 2, 1, 12, 0, 0),                           /* fcmpu cr7, f1, f12 */
                    insn_x(63, 11, 0, 2, 72, 0),                                /* fmr f11, sqrt seed (lfs) */
                    insn_x(63, 0, 0, 3, 72, 0),                                 /* fmr f0, rsqrt/2 seed (lfs) */
                    insn_a(63, 12, 11, 1, 11, 30, 0),                           /* fnmsub 12,11,11,1 */
                    insn_a(63, 12, 0, 11, 12, 29, 0),                           /* fmadd 12,0,12,11 */
                    insn_a(63, 13, 0, 9, 12, 30, 0),                            /* fnmsub 13,0,12,9 */
                    insn_a(63, 11, 12, 1, 12, 30, 0),                           /* fnmsub 11,12,12,1 */
                    insn_a(63, 10, 0, 0, 0, 21, 0),                             /* fadd 10,0,0 */
                    insn_a(63, 13, 13, 0, 10, 29, 0),                           /* fmadd 13,13,10,0 */
                    insn_a(63, 11, 13, 12, 11, 29, 0),                          /* fmadd 11,13,11,12 */
                    insn_a(63, 10, 13, 13, 0, 21, 0),                           /* fadd 10,13,13 */
                    insn_a(63, 0, 13, 9, 11, 30, 0),                            /* fnmsub 0,13,11,9 */
                    insn_a(63, 12, 11, 1, 11, 30, 0),                           /* fnmsub 12,11,11,1 */
                    insn_a(63, 0, 0, 13, 10, 29, 0),                            /* fmadd 0,0,10,13 */
                    insn_a(63, 12, 0, 11, 12, 29, 0),                           /* fmadd 12,0,12,11 */
                    insn_a(63, 13, 0, 0, 0, 21, 0),                             /* fadd 13,0,0 */
                    insn_a(63, 10, 0, 9, 12, 30, 0),                            /* fnmsub 10,0,12,9 */
                    insn_a(63, 11, 12, 1, 12, 30, 0),                           /* fnmsub 11,12,12,1 */
                    insn_a(63, 10, 10, 0, 13, 29, 0),                           /* fmadd 10,10,13,0 */
                    (63u << 26) | (0xFFu << 17) | (15u << 11) | (711u << 1),    /* mtfsf 255, f15 */
                    insn_a(63, 1, 10, 12, 11, 29, 0),                           /* fmadd 1,10,11,12 */
                    insn_x(63, 1, 0, 1, 12, 0),                                 /* frsp (sqrtf) */
                    insn_x(63, 14, 0, 0, 583, 0),                               /* mffs f14 */
            };
            char lbl[48];
            snprintf(lbl, sizeof lbl, "p10a_leopard_sqrt_f%d_x%d", fi, xi);
            run_diff(lbl, sqrt_prog, sizeof sqrt_prog / sizeof sqrt_prog[0], setup_p10a_fp, 1);
        }
    }

    /* 3. Random double/single arithmetic over +-Inf/+-0/DBL_MIN/subnormal/NaN/DBL_MAX/2^+-128 operands */
    for (int iter = 0; iter < 400; iter++) {
        uint32_t prog[40];
        size_t n = 0;
        static const uint32_t xos[8] = {18, 20, 21, 25, 28, 29, 30, 31};
        while (n < 32) {
            uint32_t xo = xos[xr32() & 7u], op = (xr32() & 3u) ? 63u : 59u;
            uint32_t fd = xr32() & 31u, fa = xr32() & 31u, fb = xr32() & 31u, fc = xr32() & 31u;
            int rc = (int)(xr32() & 1u);
            prog[n++] = insn_a(op, fd, fa, xo == 25 ? 0 : fb, (xo == 25 || xo >= 28) ? fc : 0, xo, rc);
            if (xr32() & 1u)
                prog[n++] = insn_x(63, (fd + 1u + (xr32() & 3u)) & 31u, 0, 0, 583, 0);
        }
        prog[n++] = insn_x(63, 0, 0, 0, 583, 0);
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p10a_fp_rand_%03d", iter);
        run_diff(lbl, prog, n, setup_p10a_fp_rand, 1);
    }

    /* 4. vmsummbm/vmsumubm (byte edges, wrapping accumulators, aliasing), vpkpx, heterogeneous per-lane shifts and
     *    rotates on bytes/halfwords/words (all four families, d==a / d==b aliasing), and the uniform path. */
    for (int nj = 0; nj <= 1; nj++) {
        g_p8_vscr = nj ? 0x10000u : 0u;
        g_p8_fpscr = 0u;
        const uint32_t vint_prog[] = {
                insn_va(20, 1, 2, 3, 37),     /* vmsummbm */
                insn_va(21, 1, 2, 3, 36),     /* vmsumubm */
                insn_va(22, 2, 1, 22, 37),    /* vmsummbm (c = stale d) */
                insn_va(23, 3, 3, 3, 36),     /* vmsumubm a==b==c */
                insn_v(24, 7, 8, 0x30E, 0),   /* vpkpx */
                insn_v(25, 8, 7, 0x30E, 0),   /* vpkpx swapped */
                insn_v(26, 1, 4, 0x104, 0),   /* vslb */
                insn_v(27, 1, 4, 0x204, 0),   /* vsrb */
                insn_v(28, 1, 4, 0x304, 0),   /* vsrab */
                insn_v(29, 1, 4, 0x004, 0),   /* vrlb */
                insn_v(30, 2, 5, 0x144, 0),   /* vslh */
                insn_v(31, 2, 5, 0x244, 0),   /* vsrh */
                insn_v(19, 2, 5, 0x344, 0),   /* vsrah */
                insn_v(18, 2, 5, 0x044, 0),   /* vrlh */
                insn_v(17, 3, 6, 0x184, 0),   /* vslw */
                insn_v(16, 3, 6, 0x284, 0),   /* vsrw */
                insn_v(15, 3, 6, 0x384, 0),   /* vsraw */
                insn_v(14, 3, 6, 0x084, 0),   /* vrlw */
                insn_v(13, 2, 9, 0x284, 0),   /* vsrw uniform */
                insn_v(4, 1, 4, 0x004, 0),    /* vrlb d==b */
                insn_v(1, 1, 5, 0x344, 0),    /* vsrah d==a */
                insn_v(6, 6, 6, 0x084, 0),    /* vrlw d==a==b */
                insn_v(7, 7, 7, 0x30E, 0),    /* vpkpx d==a==b */
                insn_va(3, 3, 2, 3, 37),      /* vmsummbm d==a==c */
        };
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p10a_vmx_int_nj%d", nj);
        run_diff(lbl, vint_prog, sizeof vint_prog / sizeof vint_prog[0], setup_p10a_vmx, 1);

        /* 5. vrefp on +-0/+-Inf/QNaN/SNaN/denormals/2^127/2^126 and vmaddfp/vnmsubfp with Inf/NaN (input priority
         *    a, b, c), Inf*0, Inf-Inf, denormal inputs, denormal/overflowing results, signed zeros; NJ=0 and NJ=1. */
        const uint32_t vfp_prog[] = {
                insn_v(19, 0, 10, 0x10A, 0),    /* vrefp +-0, +-Inf */
                insn_v(20, 0, 11, 0x10A, 0),    /* vrefp NaNs, denormals */
                insn_v(21, 0, 12, 0x10A, 0),    /* vrefp 2^127 -> denormal */
                insn_v(22, 0, 13, 0x10A, 0),    /* vrefp FLT_MIN, denormal */
                insn_v(23, 0, 14, 0x10A, 0),    /* vrefp -QNaN, FLT_MAX */
                insn_va(24, 10, 11, 12, 46),    /* vmaddfp Inf/NaN mix */
                insn_va(25, 11, 10, 14, 46),    /* vmaddfp NaN priority */
                insn_va(26, 13, 13, 15, 46),    /* vmaddfp denormal products */
                insn_va(27, 12, 15, 12, 46),    /* vmaddfp overflow */
                insn_va(28, 14, 11, 13, 47),    /* vnmsubfp NaN priority */
                insn_va(29, 10, 10, 10, 47),    /* vnmsubfp Inf*Inf - Inf */
                insn_va(30, 17, 16, 13, 46),    /* vmaddfp FLT_MIN*0.5 -> denormal; SNaN addend */
                insn_va(31, 17, 16, 17, 47),    /* vnmsubfp denormal result, signed zero */
                insn_va(9, 18, 16, 18, 46),     /* vmaddfp 2^64*2^64 */
                insn_va(8, 16, 0, 16, 47),      /* vnmsubfp SNaN a, +-0 */
                insn_va(7, 15, 18, 14, 46),     /* vmaddfp */
                insn_va(6, 16, 18, 11, 47),     /* vnmsubfp three NaNs in lane 0 */
                insn_va(1, 2, 3, 4, 46),        /* vmaddfp random bits */
                insn_va(5, 5, 5, 5, 47),        /* vnmsubfp d==a==b==c */
                insn_v(4, 0, 4, 0x10A, 0),      /* vrefp d==b */
                insn_va(2, 17, 2, 13, 46),      /* vmaddfp normal fast path */
        };
        snprintf(lbl, sizeof lbl, "p10a_vmx_fp_nj%d", nj);
        run_diff(lbl, vfp_prog, sizeof vfp_prog / sizeof vfp_prog[0], setup_p10a_vmx, 1);
    }

    /* 6. Random mixes of the newly inlined VMX opcodes over special-value pools, NJ random */
    static const uint32_t vx_ops[] = {0x104, 0x204, 0x304, 0x004, 0x144, 0x244, 0x344, 0x044,
                                      0x184, 0x284, 0x384, 0x084, 0x30E, 0x10A};
    for (int iter = 0; iter < 400; iter++) {
        uint32_t prog[24];
        size_t n = 0;
        while (n < 20) {
            uint32_t vd = xr32() & 31u, va = xr32() & 31u, vb = xr32() & 31u, vc = xr32() & 31u;
            uint32_t pick = xr32() % 4u;
            if (pick < 2) {
                prog[n++] = insn_v(vd, va, vb, vx_ops[xr32() % (sizeof vx_ops / sizeof vx_ops[0])], 0);
            } else {
                static const uint32_t lows[4] = {36u, 37u, 46u, 47u};
                prog[n++] = insn_va(vd, va, vb, vc, lows[xr32() & 3u]);
            }
        }
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p10a_vmx_rand_%03d", iter);
        run_diff(lbl, prog, n, setup_p10a_vmx_rand, 1);
    }
    g_p8_vscr = 0u;
    g_p8_fpscr = 0u;
}

/* --- Phase 10B: self-loop register residency, in-place ALU / lea EA, CR-in-RAX bc, ucomisd NaN operand check --- */
static uint32_t g_p10b_r3, g_p10b_r4, g_p10b_r5, g_p10b_so, g_p10b_ctr, g_p10b_r20;

static void p10b_fill(CPU *c, uint8_t *ram) {
    c->gpr[3] = g_p10b_r3;
    c->gpr[4] = g_p10b_r4;
    c->gpr[5] = g_p10b_r5;
    c->gpr[27] = 2u;
    c->gpr[28] = 1u;
    c->so = g_p10b_so;
    c->ctr = g_p10b_ctr;
    for (int f = 0; f < 8; f++)
        cr_set_field(c, f, (uint32_t)(f * 5 + 3) & 15u);
    wbe32(ram + DATA_BASE + 0x140u, g_p10b_r3);
    wbe32(ram + DATA_BASE + 0x144u, g_p10b_r4);
    wbe32(ram + DATA_BASE + 0x148u, g_p10b_r5);
    for (uint32_t i = 0; i < 0x400u; i += 4) {
        wbe32(ram + DATA_BASE + 0x1000u + i, 0x9E3779B9u * (i + 1u));
        if (i < 0x100u)
            wbe32(ram + 0x1000u + i, 0x01020304u + 0x11111111u * (i >> 2));
    }
    for (int v = 0; v < 8; v++)
        for (int k = 0; k < 4; k++) {
            float fv = (float)(v + 1) * 0.5f + (float)k;
            uint32_t u;
            memcpy(&u, &fv, 4);
            wbe32(c->vr[v] + 4 * k, v == 2 ? 1u : (v == 1 ? 0u : u));
        }
}

static void setup_p10b(CPU *c, uint8_t *ram) {
    setup_fp(c, ram);
    p10b_fill(c, ram);
}

static void setup_p10b_wrap(CPU *c, uint8_t *ram) {
    setup_p10b(c, ram);
    c->gpr[6] = 0xFFFFA000u;
    c->gpr[7] = 0x1100u;
    c->gpr[8] = 0x7004u;
}

static void setup_p10b_dsi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    c->fpr[1] = 0.0;
    c->fpr[2] = 1.25;
    p10b_fill(c, ram);
    c->msr = MSR_FP | MSR_VEC | MSR_ME | MSR_IR | MSR_DR;
    c->gpr[20] = g_p10b_r20;
    c->gpr[21] = 0x10099000u; /* unmapped -> DSI */
    c->gpr[22] = 16u;
    c->gpr[23] = 0x10023000u; /* PP=3 read-only -> store DSI */
}

static void setup_p10b_dec(CPU *c, uint8_t *ram) {
    setup_p10b(c, ram);
    c->env_spr = det_dec_spr;
    c->decv = 0x10u;
    c->dec_armed = 0;
    c->dec_pend = 0;
    c->msr = MSR_FP | MSR_ME | MSR_EE;
}

static uint64_t p10b_rng = 0x0DDB1A5E5BAD5EEDull;
static uint32_t p10b_r32(void) {
    uint64_t x = p10b_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    p10b_rng = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static void setup_p10b_rand(CPU *c, uint8_t *ram) {
    setup_fp(c, ram);
    for (uint32_t r = 4; r < 30; r++)
        c->gpr[r] = p10b_r32();
    c->gpr[1] = DATA_BASE + 0x400u;
    c->gpr[2] = DATA_BASE + 0x800u;
    c->gpr[3] = DATA_BASE + 0xC00u;
    c->gpr[30] = 0u;
    c->gpr[31] = 0u;
    c->ctr = 1u + (p10b_r32() % 24u);
    c->so = p10b_r32() & 1u;
    c->ca = p10b_r32() & 1u;
    c->fpscr = (p10b_r32() & 1u) ? 0x02000000u : 0u;
    for (int v = 0; v < 16; v++)
        for (int k = 0; k < 16; k++)
            c->vr[v][k] = (uint8_t)p10b_r32();
    for (uint32_t i = 0; i < 4096; i += 4)
        wbe32(ram + DATA_BASE + i, p10b_r32());
}

static _Atomic int g_p10b_ext;
static uint32_t p10b_env_irq(CPU *c, uint32_t ack) {
    (void)c;
    (void)ack;
    return g_p10b_ext ? PEND_EXT : 0u;
}

static void *p10b_irq_thread(void *arg) {
    CPU *c = arg;
    usleep(20000);
    g_p10b_ext = 1;
    c->irq = 1u;
    return NULL;
}

/* JIT only: an external interrupt raised by another thread stops a resident 5-instruction loop at its top (any
 * instruction under PT_MAXBLK=1) with every dirty GPR/FPR/VR flushed and icount exact, from either the back-edge or
 * the block-entry check. */
static void p10b_async_irq_run(int preset, uint64_t *icount, uint32_t *iters) {
    const uint32_t loop[] = {
            insn_d(14, 3, 3, 1), insn_d(14, 4, 4, 2), insn_a(63, 1, 1, 2, 0, 21, 0), insn_v(1, 1, 2, 128, 0),
            insn_bc(16, 0, -16, 0, 0),
    };
    pt_x64_jit_flush();
    init_cpu_common(g_dut, g_dut_ram, NULL);
    write_insns_halt(g_dut_ram, CODE_BASE, loop, sizeof loop / sizeof loop[0]);
    g_dut->msr = MSR_FP | MSR_VEC | MSR_EE | MSR_ME;
    g_dut->env_irq = p10b_env_irq;
    g_dut->ctr = 0x40000000u;
    g_dut->fpr[1] = 0.0;
    g_dut->fpr[2] = 1.0;
    for (int k = 0; k < 4; k++)
        wbe32(g_dut->vr[2] + 4 * k, 1u);
    pthread_t th;
    g_p10b_ext = preset;
    if (preset)
        g_dut->irq = 1u;
    else
        assert(pthread_create(&th, NULL, p10b_irq_thread, g_dut) == 0);
    jit_run(g_dut);
    if (!preset)
        pthread_join(th, NULL);
    g_p10b_ext = 0;
    /* PT_MAXBLK=1 can stop at any instruction p of iteration m+1: everything before p in it has retired */
    uint32_t m = 0x40000000u - g_dut->ctr, p = (g_dut->spr[SPR_SRR0] - CODE_BASE) >> 2;
    int ok = g_dut->halted && p < 5u && ((g_dut->spr[SPR_SRR0] - CODE_BASE) & 3u) == 0 &&
             g_dut->gpr[3] == m + (p > 0) && g_dut->gpr[4] == 2u * (m + (p > 1)) &&
             g_dut->fpr[1] == (double)(m + (p > 2)) && (preset ? m == 0 && p == 0 : m + p > 0);
    for (int k = 0; k < 4; k++)
        ok = ok && be32(g_dut->vr[1] + 4 * k) == m + (p > 3);
    if (!ok) {
        fprintf(stderr,
                "FAIL [p10b_async_irq_loop preset=%d]: halted=%d srr0=%08x r3=%08x r4=%08x ctr=%08x f1=%g v1=%08x\n",
                preset, g_dut->halted, g_dut->spr[SPR_SRR0], g_dut->gpr[3], g_dut->gpr[4], g_dut->ctr, g_dut->fpr[1],
                be32(g_dut->vr[1]));
        abort();
    }
    g_dut->env_irq = NULL;
    *icount = g_dut->icount;
    *iters = 5u * m + p;
}

static void test_phase10b_codegen(void) {
    static const uint32_t vals[] = {0u, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x12345678u, 0xFFFF8000u, 5u};
    enum { NV = sizeof vals / sizeof vals[0] };
    uint32_t prog[1024];
    char lbl[64];
    g_p10b_so = 0;
    g_p10b_ctr = 3;

    /* 1. Register-register ALU aliasing: (d,a,b) distinct, d==a, d==b, a==b, all equal (or rS,rS = mr), Rc=0/1;
     *    each result also feeds an indexed load (catches dirty upper halves) and a store */
    static const uint8_t pats[5][3] = {{3, 4, 5}, {3, 3, 5}, {3, 4, 3}, {3, 4, 4}, {3, 3, 3}};
    for (int pi = 0; pi < 5; pi++)
        for (int rc = 0; rc < 2; rc++)
            for (int vi = 0; vi < NV; vi++)
                for (int vj = 0; vj < NV; vj += 1 + (vi & 1)) {
                    uint32_t d = pats[pi][0], a = pats[pi][1], bb = pats[pi][2];
                    g_p10b_r3 = vals[(vi + vj) % NV];
                    g_p10b_r4 = vals[vi];
                    g_p10b_r5 = vals[vj];
                    size_t n = 0;
                    const uint32_t ops[6] = {
                            insn_xo(d, a, bb, 0, 266, rc), insn_xo(d, a, bb, 0, 40, rc), insn_x(31, a, d, bb, 28, rc),
                            insn_x(31, a, d, bb, 444, rc), insn_x(31, a, d, bb, 316, rc), insn_xo(d, a, bb, 1, 266, rc),
                    };
                    for (int k = 0; k < 6; k++) {
                        prog[n++] = insn_d(32, 3, 13, 0x40);
                        prog[n++] = insn_d(32, 4, 13, 0x44);
                        prog[n++] = insn_d(32, 5, 13, 0x48);
                        prog[n++] = ops[k];
                        prog[n++] = insn_rlw(21, d, 24, 0, 22, 29, 0);
                        prog[n++] = insn_x(31, 25, 1, 24, 23, 0);
                        prog[n++] = insn_xo(26, 26, 25, 0, 266, 0);
                        prog[n++] = insn_d(36, d, 13, 0x80 + 4 * k);
                    }
                    for (int k = 0; k < 6; k++) /* chained: sources cached dirty from the previous op */
                        prog[n++] = ops[k];
                    prog[n++] = insn_x(31, 3, 0, 0, 0, 0); /* cmpw cr0, r3, r0 */
                    snprintf(lbl, sizeof lbl, "p10b_alu_alias_p%d_rc%d_%d_%d", pi, rc, vi, vj);
                    run_diff(lbl, prog, n, setup_p10b, 1);
                }

    /* 2. Immediate forms: addi/addis (d==a, d!=a, a==0; imm 0/+-1/extremes), ori..andis. (rS==rA, rS!=rA, imm 0),
     *    rlwinm (rS==rA, rS!=rA; identity rotate, partial masks, wrapping mask) */
    static const int32_t imms[5] = {0, 1, -1, 0x7FFF, -0x8000};
    static const uint32_t uimms[4] = {0u, 1u, 0x8000u, 0xFFFFu};
    static const uint8_t rlw[6][3] = {{0, 0, 31}, {0, 0, 30}, {5, 0, 31}, {31, 1, 0}, {0, 16, 15}, {8, 24, 31}};
    for (int vi = 0; vi < NV; vi++)
        for (int vj = 0; vj < NV; vj += 2) {
            g_p10b_r3 = vals[vi];
            g_p10b_r4 = vals[vj];
            g_p10b_r5 = vals[(vi + 3) % NV];
            size_t n = 0;
#define P10B_IMM(insn)                                                                                                 \
    do {                                                                                                               \
        prog[n++] = insn_d(32, 3, 13, 0x40);                                                                           \
        prog[n++] = insn_d(32, 4, 13, 0x44);                                                                           \
        prog[n++] = (insn);                                                                                            \
        prog[n++] = insn_rlw(21, 3, 24, 0, 22, 29, 0);                                                                 \
        prog[n++] = insn_x(31, 25, 1, 24, 23, 0);                                                                      \
        prog[n++] = insn_xo(26, 26, 25, 0, 266, 0);                                                                    \
        prog[n++] = insn_xo(27, 27, 3, 0, 40, 0);                                                                      \
    } while (0)
            for (int op = 14; op <= 15; op++)
                for (int ai = 0; ai < 3; ai++)
                    for (int ii = 0; ii < 5; ii++)
                        P10B_IMM(insn_d((uint32_t)op, 3, ai == 0 ? 3u : (ai == 1 ? 4u : 0u), imms[ii]));
            for (int op = 24; op <= 29; op++)
                for (int si = 0; si < 2; si++)
                    for (int ii = 0; ii < 4; ii++)
                        P10B_IMM(insn_d((uint32_t)op, si ? 4u : 3u, 3, (int32_t)uimms[ii]));
            for (int si = 0; si < 2; si++)
                for (int ri = 0; ri < 6; ri++)
                    P10B_IMM(insn_rlw(21, si ? 4u : 3u, 3, rlw[ri][0], rlw[ri][1], rlw[ri][2], ri & 1));
#undef P10B_IMM
            snprintf(lbl, sizeof lbl, "p10b_imm_alias_%d_%d", vi, vj);
            run_diff(lbl, prog, n, setup_p10b, 1);
        }

    /* 3. lea EA wraparound: 0xFFFFA000 + 0x7000 -> 0x1000 (D-form, X-form, update form, rA=0, negative disp) */
    g_p10b_r3 = 0x11u;
    g_p10b_r4 = 0xA5A55A5Au;
    g_p10b_r5 = 0xC0DEF00Du;
    {
        const uint32_t wrap[] = {
                insn_d(32, 10, 6, 0x7000),       insn_d(34, 11, 6, 0x7003),       insn_d(40, 12, 6, 0x7002),
                insn_d(42, 14, 6, 0x7006),       insn_d(50, 12, 6, 0x7008),       insn_d(48, 13, 6, 0x7010),
                insn_d(36, 5, 6, 0x7020),        insn_d(38, 4, 6, 0x7024),        insn_d(44, 4, 6, 0x7026),
                insn_d(54, 2, 6, 0x7028),        insn_d(52, 3, 6, 0x7030),        insn_d(32, 15, 7, -0x100),
                insn_d(36, 10, 7, -0xF0),        insn_x(31, 16, 6, 8, 23, 0),     insn_x(31, 11, 6, 8, 151, 0),
                insn_x(31, 17, 6, 8, 599, 0),    insn_d(32, 18, 0, 0x1000),       insn_d(36, 18, 0, 0x1080),
                insn_d(34, 19, 0, 0x1003),       insn_d(33, 20, 6, 0x7040),       insn_d(32, 21, 6, 4),
                insn_xo(22, 6, 6, 0, 266, 0),    insn_d(14, 23, 7, -0x1100),      insn_d(14, 24, 7, 0x7FFF),
                insn_d(37, 4, 7, -0x40),         insn_d(32, 25, 7, 0),
        };
        run_diff("p10b_ea_wrap", wrap, sizeof wrap / sizeof wrap[0], setup_p10b_wrap, 1);
    }

    /* 4. CR value still in RAX: every Rc=1 / cmp producer immediately followed by a bc on that field (LT/GT/EQ/SO and
     *    another field), conditional and CTR-decrementing BO, SO=0/1; each not-taken path sets one bit of r20/r21 */
    static const uint32_t pairs[10][2] = {
            {0u, 0u},          {1u, 0u},          {0u, 1u},          {0xFFFFFFFFu, 1u}, {0x7FFFFFFFu, 1u},
            {0x80000000u, 0xFFFFFFFFu}, {5u, 5u}, {0xFFFFFFFBu, 5u}, {0x80000000u, 0x80000000u}, {0x12345678u, 0x9ABCDEF0u},
    };
    static const uint32_t bos[6] = {12u, 4u, 8u, 0u, 10u, 2u};
    struct {
        uint32_t insn, f;
    } prods[] = {
            {insn_xo(3, 4, 5, 0, 266, 1), 0},  {insn_xo(3, 4, 5, 0, 40, 1), 0},   {insn_x(31, 4, 3, 5, 28, 1), 0},
            {insn_x(31, 4, 3, 5, 444, 1), 0},  {insn_x(31, 4, 3, 5, 316, 1), 0},  {insn_d(13, 3, 4, -1), 0},
            {insn_d(28, 4, 3, 0x8001), 0},     {insn_rlw(21, 4, 3, 1, 0, 31, 1), 0}, {insn_d(11, 0, 4, 5), 0},
            {insn_d(10, 0, 4, 5), 0},          {insn_x(31, 0, 4, 5, 0, 0), 0},    {insn_x(31, 0, 4, 5, 32, 0), 0},
            {insn_x(31, 3 << 2, 4, 5, 0, 0), 3}, {insn_d(11, 6 << 2, 4, -1), 6}, {insn_xo(3, 4, 5, 1, 266, 1), 0},
            {insn_xo(3, 4, 0, 0, 104, 1), 0},  {insn_xo(3, 4, 5, 0, 8, 1), 0},    {insn_xo(3, 4, 5, 0, 235, 1), 0},
            {insn_x(31, 4, 3, 3, 824, 1), 0},  {insn_x(31, 3, 3, 5, 444, 1), 0},
    };
    enum { NPROD = sizeof prods / sizeof prods[0] };
    for (int pi = 0; pi < 10; pi++)
        for (uint32_t so = 0; so < 2; so++)
            for (int bi = 0; bi < 6; bi++)
                for (int sel = 0; sel < 5; sel++)
                    for (int gap = 0; gap < 2; gap++) {
                        g_p10b_r3 = 0x5555u;
                        g_p10b_r4 = pairs[pi][0];
                        g_p10b_r5 = pairs[pi][1];
                        g_p10b_so = so;
                        size_t n = 0;
                        for (int k = 0; k < NPROD; k++) {
                            uint32_t f = prods[k].f;
                            uint32_t bit =
                                    sel < 4 ? f * 4u + (uint32_t)sel : ((f + 1u) & 7u) * 4u + (uint32_t)(k & 3);
                            uint32_t acc = 20u + (uint32_t)(k / 12);
                            prog[n++] = insn_mtspr(9, (k & 1) ? 27 : 28);
                            prog[n++] = prods[k].insn;
                            if (gap) /* RAX clobbered between producer and bc: the CR must be re-read */
                                prog[n++] = insn_xo(9, 5, 4, 0, 75, 0);
                            prog[n++] = insn_bc(bos[bi], bit, 8, 0, 0);
                            prog[n++] = insn_d(14, acc, acc, 1 << (k % 12));
                        }
                        snprintf(lbl, sizeof lbl, "p10b_cr_rax_%d_so%u_bo%u_s%d_g%d", pi, so, bos[bi], sel, gap);
                        run_diff(lbl, prog, n, setup_p10b, 1);
                    }
    g_p10b_so = 0;

    /* 5. Self-loop shapes: fused cmpw/cmplw (cr0 and cr3) + blt, cmpwi/cmplwi + bne/ble, Rc=1 + bne and bdnzt/bdnzf,
     *    bdnz over memory, `bdnz .`, unconditional b back-edge, two back-edges, >6 live GPRs, mixed FPR/VR traffic */
    struct {
        const char *name;
        uint32_t r3, r4, r5, ctr;
        uint32_t n;
        uint32_t insns[16];
    } loops[] = {
            {"cmpw_blt", 0xFFFFFFFBu, 0, 40, 3, 4,
             {insn_d(14, 3, 3, 1), insn_xo(4, 4, 3, 0, 266, 0), insn_x(31, 0, 3, 5, 0, 0), insn_bc(12, 0, -12, 0, 0)}},
            {"cmplw_blt_wrap", 0xFFFFFFFBu, 0, 40, 3, 4,
             {insn_d(14, 3, 3, 1), insn_xo(4, 4, 3, 0, 266, 0), insn_x(31, 0, 3, 5, 32, 0), insn_bc(12, 0, -12, 0, 0)}},
            {"cmplw_blt", 0, 0, 40, 3, 4,
             {insn_d(14, 3, 3, 1), insn_xo(4, 4, 3, 0, 266, 0), insn_x(31, 0, 3, 5, 32, 0), insn_bc(12, 0, -12, 0, 0)}},
            {"cmpw_cr3_blt", 0x7FFFFFF0u, 0, 0x7FFFFFFFu, 3, 4,
             {insn_d(14, 3, 3, 1), insn_xo(4, 4, 3, 0, 266, 0), insn_x(31, 3 << 2, 3, 5, 0, 0),
              insn_bc(12, 12, -12, 0, 0)}},
            {"cmpwi_bne", 0, 0, 0, 3, 3, {insn_d(14, 3, 3, 1), insn_d(11, 0, 3, 1000), insn_bc(4, 2, -8, 0, 0)}},
            {"cmplwi_ble", 0, 0, 0, 3, 3, {insn_d(14, 3, 3, 3), insn_d(10, 0, 3, 700), insn_bc(4, 1, -8, 0, 0)}},
            {"addic_dot_bne", 0, 0, 300, 3, 3, {insn_d(14, 4, 4, 1), insn_d(13, 5, 5, -1), insn_bc(4, 2, -8, 0, 0)}},
            {"bdnzt_gt", 0, 0, 300, 120, 3, {insn_d(14, 4, 4, 1), insn_d(13, 5, 5, -1), insn_bc(8, 1, -8, 0, 0)}},
            {"bdnzf_eq_ctr", 0, 0, 0, 20, 3, {insn_d(14, 3, 3, 1), insn_d(11, 0, 3, 50), insn_bc(0, 2, -8, 0, 0)}},
            {"bdnzf_eq_cond", 0, 0, 0, 1000, 3, {insn_d(14, 3, 3, 1), insn_d(11, 0, 3, 50), insn_bc(0, 2, -8, 0, 0)}},
            {"bdnz_mem", 0, 0, 0, 300, 6,
             {insn_x(31, 6, 1, 7, 23, 0), insn_xo(4, 4, 6, 0, 266, 0), insn_x(31, 4, 13, 7, 151, 0),
              insn_d(14, 7, 7, 4), insn_d(28, 7, 7, 0x3FC), insn_bc(16, 0, -20, 0, 0)}},
            {"bdnz_dot", 0, 0, 0, 5000, 1, {insn_bc(16, 0, 0, 0, 0)}},
            {"b_backedge", 0, 0, 0, 3, 4,
             {insn_d(14, 3, 3, 1), insn_d(11, 0, 3, 500), insn_bc(12, 2, 8, 0, 0), insn_b(-12, 0, 0)}},
            {"two_backedges", 0, 0, 0, 3, 6,
             {insn_d(14, 3, 3, 1), insn_d(28, 3, 6, 1), insn_bc(4, 2, -8, 0, 0), insn_d(14, 4, 4, 1),
              insn_d(11, 0, 3, 300), insn_bc(12, 0, -20, 0, 0)}},
            {"gpr_pressure", 1, 2, 3, 200, 11,
             {insn_xo(6, 6, 3, 0, 266, 0), insn_xo(7, 7, 6, 0, 266, 0), insn_xo(8, 8, 7, 0, 266, 0),
              insn_xo(9, 9, 8, 0, 266, 0), insn_xo(10, 10, 9, 0, 266, 0), insn_xo(11, 11, 10, 0, 266, 0),
              insn_xo(12, 12, 11, 0, 266, 0), insn_x(31, 12, 14, 14, 316, 0), insn_xo(15, 15, 14, 0, 40, 0),
              insn_d(14, 3, 3, 1), insn_bc(16, 0, -40, 0, 0)}},
            {"fpr_vr_mixed", 0, 0, 0, 100, 10,
             {insn_a(63, 1, 1, 2, 0, 21, 0), insn_v(1, 1, 2, 128, 0), insn_a(63, 3, 3, 0, 4, 25, 0),
              insn_v(3, 3, 4, 10, 0), insn_d(50, 5, 1, 0), insn_d(54, 1, 1, 8), insn_a(63, 6, 5, 2, 6, 29, 0),
              insn_v(5, 5, 1, 1220, 0), insn_d(14, 3, 3, 1), insn_bc(16, 0, -36, 0, 0)}},
            {"fp_single_loop", 0, 0, 0, 64, 5,
             {insn_a(59, 1, 1, 2, 0, 21, 0), insn_a(59, 3, 3, 0, 4, 25, 0), insn_d(52, 1, 1, 0x20),
              insn_d(48, 7, 1, 0x20), insn_bc(16, 0, -16, 0, 0)}},
            /* two back-edges in different XMM modes, f1 and v1 sharing a slot index */
            {"fpr_then_vr_backedges", 0, 0, 0, 3, 7,
             {insn_a(63, 1, 1, 2, 0, 21, 0), insn_d(28, 3, 6, 1), insn_d(14, 3, 3, 1), insn_bc(4, 2, -12, 0, 0),
              insn_v(1, 1, 2, 128, 0), insn_d(11, 0, 3, 300), insn_bc(12, 0, -24, 0, 0)}},
            {"vr_then_fpr_backedges", 0, 0, 0, 3, 7,
             {insn_v(1, 1, 2, 128, 0), insn_d(28, 3, 6, 1), insn_d(14, 3, 3, 1), insn_bc(4, 2, -12, 0, 0),
              insn_a(63, 1, 1, 2, 0, 21, 0), insn_d(11, 0, 3, 300), insn_bc(12, 0, -24, 0, 0)}},
            {"budget_gpr", 0, 0, 0, 70000, 2, {insn_d(14, 3, 3, 1), insn_bc(16, 0, -4, 0, 0)}},
            {"budget_fpr_vr", 0, 0, 0, 70000, 4,
             {insn_a(63, 1, 1, 2, 0, 21, 0), insn_v(1, 1, 2, 128, 0), insn_d(14, 3, 3, 1), insn_bc(16, 0, -12, 0, 0)}},
    };
    for (size_t li = 0; li < sizeof loops / sizeof loops[0]; li++)
        for (int fx = 0; fx < 2; fx++) {
            g_p10b_r3 = loops[li].r3;
            g_p10b_r4 = loops[li].r4;
            g_p10b_r5 = loops[li].r5;
            g_p10b_ctr = loops[li].ctr;
            snprintf(lbl, sizeof lbl, "p10b_loop_%s", loops[li].name);
            if (fx) {
                /* same loop entered from a predecessor block whose cache state differs from the loop top */
                size_t n = 0;
                prog[n++] = insn_d(14, 9, 9, 7);
                prog[n++] = insn_a(63, 2, 2, 2, 0, 21, 0);
                prog[n++] = insn_b(4, 0, 0);
                memcpy(prog + n, loops[li].insns, loops[li].n * 4);
                n += loops[li].n;
                snprintf(lbl, sizeof lbl, "p10b_loop_%s_entry", loops[li].name);
                run_diff(lbl, prog, n, setup_p10b, 1);
            } else {
                run_diff(lbl, loops[li].insns, loops[li].n, setup_p10b, 1);
            }
        }

    /* 6. DSI mid-loop with dirty GPR + FPR + VR caches: store into the read-only page, load from the unmapped page,
     *    and a CR0 producer (addic.) whose loop-carried CR must be exact at the faulting store */
    {
        g_p10b_ctr = 100;
        g_p10b_r20 = 0x10022F00u;
        const uint32_t st_loop[] = {
                insn_d(14, 3, 3, 1),           insn_a(63, 1, 1, 2, 0, 21, 0), insn_v(1, 1, 2, 128, 0),
                insn_d(36, 3, 20, 0),          insn_d(54, 1, 20, 8),          insn_x(31, 1, 20, 22, 231, 0),
                insn_d(14, 20, 20, 0x40),      insn_bc(16, 0, -28, 0, 0),
        };
        run_diff("p10b_dsi_loop_store_ro", st_loop, sizeof st_loop / sizeof st_loop[0], setup_p10b_dsi, 1);
        g_p10b_r20 = 0x10023F00u;
        const uint32_t ld_loop[] = {
                insn_d(14, 3, 3, 1),           insn_a(63, 1, 1, 2, 0, 21, 0), insn_v(1, 1, 2, 128, 0),
                insn_d(32, 6, 20, 0),          insn_d(50, 7, 20, 8),          insn_x(31, 7, 20, 22, 103, 0),
                insn_xo(4, 4, 6, 0, 266, 0),   insn_d(14, 20, 20, 0x40),      insn_bc(16, 0, -32, 0, 0),
        };
        run_diff("p10b_dsi_loop_load_unmapped", ld_loop, sizeof ld_loop / sizeof ld_loop[0], setup_p10b_dsi, 1);
        g_p10b_r20 = 0x10022800u;
        g_p10b_r5 = 100;
        const uint32_t cr_loop[] = {
                insn_d(13, 5, 5, -1), insn_d(36, 3, 20, 0), insn_d(14, 20, 20, 0x100), insn_bc(4, 2, -12, 0, 0),
        };
        run_diff("p10b_dsi_loop_cr0", cr_loop, sizeof cr_loop / sizeof cr_loop[0], setup_p10b_dsi, 1);
    }

    /* 7. Dead CR0 at a fault: the producer's CR (and a later overwriting Rc=1 op) must be exact when the intervening
     *    load/store DSIs */
    for (int pi = 0; pi < 10; pi++) {
        g_p10b_r4 = pairs[pi][0];
        g_p10b_r5 = pairs[pi][1];
        g_p10b_r20 = 0x10022000u;
        const uint32_t p1[] = {insn_xo(3, 4, 5, 0, 266, 1), insn_d(32, 6, 21, 0), insn_bc(12, 2, 8, 0, 0),
                               insn_d(14, 7, 0, 1)};
        const uint32_t p2[] = {insn_d(11, 0, 4, 5), insn_d(36, 4, 23, 0), insn_bc(12, 0, 8, 0, 0), insn_d(14, 7, 0, 1)};
        const uint32_t p3[] = {insn_x(31, 4, 3, 5, 28, 1), insn_d(50, 7, 21, 0), insn_bc(4, 2, 8, 0, 0),
                               insn_d(14, 7, 0, 1)};
        const uint32_t p4[] = {insn_xo(3, 4, 5, 0, 40, 1), insn_x(31, 1, 23, 22, 231, 0), insn_bc(12, 1, 8, 0, 0),
                               insn_d(14, 7, 0, 1)};
        const uint32_t p5[] = {insn_xo(3, 4, 5, 0, 266, 1), insn_d(32, 6, 21, 0), insn_xo(3, 5, 4, 0, 40, 1),
                               insn_bc(12, 2, 8, 0, 0), insn_d(14, 7, 0, 1)};
        const uint32_t p6[] = {insn_x(31, 0, 4, 5, 0, 0), insn_d(32, 6, 20, 0), insn_bc(12, 0, 8, 0, 0),
                               insn_d(36, 4, 23, 0), insn_d(14, 7, 0, 1)};
        const struct {
            const char *nm;
            const uint32_t *p;
            size_t n;
        } ps[] = {{"add_lwz", p1, 4}, {"cmpwi_stw", p2, 4}, {"and_lfd", p3, 4},
                  {"subf_stvx", p4, 4}, {"dead_cr0", p5, 5}, {"cmpw_ok_then_stw", p6, 5}};
        for (size_t k = 0; k < sizeof ps / sizeof ps[0]; k++) {
            snprintf(lbl, sizeof lbl, "p10b_deadcr_%s_%d", ps[k].nm, pi);
            run_diff(lbl, ps[k].p, ps[k].n, setup_p10b_dsi, 1);
        }
    }

    /* 8. Decrementer IRQ taken mid-loop (mtdec inside the resident loop body) */
    {
        g_p10b_r3 = 0;
        g_p10b_r4 = 0;
        g_p10b_r5 = 20;
        g_p10b_ctr = 100;
        const uint32_t dec_loop[] = {
                insn_d(14, 5, 5, -1), insn_mtspr(22, 5),           insn_d(14, 3, 3, 1),
                insn_a(63, 1, 1, 2, 0, 21, 0), insn_xo(4, 4, 3, 0, 266, 0), insn_bc(16, 0, -20, 0, 0),
        };
        run_diff("p10b_dec_irq_loop", dec_loop, sizeof dec_loop / sizeof dec_loop[0], setup_p10b_dec, 1);
    }

    /* 9. Random loop bodies: int/rlw/load/store/FP/VMX ops over r4..r29 (GPR eviction), Rc=1 + forward bc skips,
     *    a bounded mid-body back-edge (r31 counter, cr7) and a closing bdnz */
    for (int iter = 0; iter < 800; iter++) {
        size_t n = 0;
        uint32_t len = 6u + (p10b_r32() % 14u);
        uint32_t mid = p10b_r32() % len;
        int have_mid = (p10b_r32() & 3u) != 0;
        while (n < len) {
            if (have_mid && n == mid) {
                prog[n++] = insn_d(14, 31, 31, 1);
                prog[n++] = insn_d(10, 7 << 2, 31, (int32_t)(4u + (p10b_r32() % 24u)));
                prog[n] = insn_bc(12, 28, -(int32_t)(4 * n), 0, 0);
                n++;
                continue;
            }
            uint32_t pick = p10b_r32() % 9u;
            uint32_t d = 4 + (p10b_r32() % 26u), a = 4 + (p10b_r32() % 26u), bb = 4 + (p10b_r32() % 26u);
            int rc = (int)(p10b_r32() & 1u);
            if (pick == 0) {
                static const uint32_t ops[] = {14, 15, 12, 13, 24, 25, 26, 27, 28, 29, 7};
                prog[n++] = insn_d(ops[p10b_r32() % (sizeof ops / sizeof ops[0])], d, (p10b_r32() & 3u) ? a : 0,
                                   (int16_t)(p10b_r32() & 0xFFFFu));
            } else if (pick == 1) {
                static const uint32_t xos[] = {266, 40, 10, 8, 138, 136, 104, 235};
                uint32_t xo = xos[p10b_r32() % (sizeof xos / sizeof xos[0])];
                prog[n++] = insn_xo(d, (p10b_r32() & 3u) ? a : d, (p10b_r32() & 3u) ? bb : a, (int)(p10b_r32() & 1u),
                                    xo, rc);
            } else if (pick == 2) {
                static const uint32_t xos[] = {28, 60, 444, 412, 316, 476, 124, 24, 536, 792};
                uint32_t s = (p10b_r32() & 3u) ? a : d;
                prog[n++] = insn_x(31, s, d, (p10b_r32() & 3u) ? bb : s, xos[p10b_r32() % (sizeof xos / sizeof xos[0])],
                                   rc);
            } else if (pick == 3) {
                prog[n++] = insn_rlw((p10b_r32() & 1u) ? 21u : 20u, (p10b_r32() & 1u) ? a : d, d, p10b_r32() & 31u,
                                     p10b_r32() & 31u, p10b_r32() & 31u, rc);
            } else if (pick == 4) {
                static const uint32_t lsops[] = {32, 34, 40, 42, 36, 38, 44, 50, 54, 48, 52};
                uint32_t op = lsops[p10b_r32() % (sizeof lsops / sizeof lsops[0])];
                uint32_t base = 1 + (p10b_r32() % 3u);
                int16_t off = (int16_t)(((int)(p10b_r32() % 256u) - 128) & ~7);
                prog[n++] = insn_d(op, op >= 48 ? 1 + (p10b_r32() % 11u) : d, base, off);
            } else if (pick == 5 && n + 2 < len) {
                uint32_t crf = p10b_r32() % 7u;
                uint32_t r = p10b_r32() % 3u;
                if (r == 0)
                    prog[n++] = insn_d(11, crf << 2, a, (int16_t)(p10b_r32() & 0xFFFFu));
                else if (r == 1)
                    prog[n++] = insn_x(31, crf << 2, a, bb, (p10b_r32() & 1u) ? 32u : 0u, 0);
                else {
                    crf = 0;
                    prog[n++] = insn_xo(d, a, bb, 0, (p10b_r32() & 1u) ? 266u : 40u, 1);
                }
                static const uint32_t bo5[] = {12u, 4u, 12u, 4u, 20u}; /* never CTR: the closing bdnz bounds the loop */
                prog[n++] = insn_bc(bo5[p10b_r32() % 5u], (crf << 2) | (p10b_r32() & 3u), 8, 0, 0);
                prog[n++] = insn_d(14, d, a, 123);
            } else if (pick == 6) {
                uint32_t fd = 1 + (p10b_r32() % 11u), fa = 1 + (p10b_r32() % 11u), fb = 1 + (p10b_r32() % 11u);
                uint32_t op = (p10b_r32() & 1u) ? 59u : 63u;
                static const uint32_t xos[] = {18, 20, 21, 25};
                uint32_t xo = xos[p10b_r32() % 4u];
                prog[n++] = insn_a(op, fd, fa, xo == 25 ? 0 : fb, xo == 25 ? fb : 0, xo, 0);
            } else if (pick == 7) {
                static const uint32_t vxs[] = {128, 1152, 1028, 1156, 1220, 388, 140, 0};
                uint32_t vd = 1 + (p10b_r32() % 12u), va = 1 + (p10b_r32() % 12u), vb = 1 + (p10b_r32() % 12u);
                prog[n++] = insn_v(vd, va, vb, vxs[p10b_r32() % (sizeof vxs / sizeof vxs[0])], 0);
            } else {
                prog[n++] = insn_x(31, a, d, 0, (p10b_r32() & 1u) ? 954u : 26u, rc);
            }
        }
        prog[n] = insn_bc(16, 0, -(int32_t)(4 * n), 0, 0);
        n++;
        snprintf(lbl, sizeof lbl, "p10b_loop_rand_%03d", iter);
        run_diff(lbl, prog, n, setup_p10b_rand, 1);
    }

    /* 11. Double fast-path NaN operands: with no operand pre-check, a QNaN/SNaN in frA/frB/frC (XX=1/RN=0 fast path,
     *     XX=0 and RN!=0 cold paths) must reach the helper through the NaN result, with the cached operand (also when
     *     frD aliases it) intact; a NaN-consuming op, Rc=1 and mffs follow */
    static const uint32_t p10b_fxo[] = {18, 20, 21, 25, 28, 29, 30, 31};
    static const uint32_t p10b_fps[] = {0x02000000u, 0x02000001u, 0u, 0x02000003u};
    static const uint32_t p10b_oth[] = {2, 0, 16, 13};
    for (int xi = 0; xi < 8; xi++)
        for (int pos = 0; pos < 3; pos++)
            for (int nan = 18; nan <= 19; nan++)
                for (int oi = 0; oi < 4; oi++) {
                    uint32_t xo = p10b_fxo[xi];
                    int fma = xo >= 28;
                    if ((pos == 1 && xo == 25) || (pos == 2 && !fma && xo != 25))
                        continue;
                    uint32_t r[3] = {p10b_oth[oi], 3, 4};
                    r[pos] = (uint32_t)nan;
                    uint32_t fb = xo == 25 ? 0 : r[1], fc = (fma || xo == 25) ? r[2] : 0;
                    int rc = (xi + oi) & 1;
                    g_p8_fpscr = p10b_fps[(pos + oi + nan) & 3];
                    g_p8_vscr = 0;
                    size_t n = 0;
                    prog[n++] = insn_a(63, 26, r[0], fb, fc, xo, rc);
                    prog[n++] = insn_a(63, 27, 26, 2, 0, 21, 0);
                    prog[n++] = insn_x(63, 28, 0, 0, 583, 0);
                    prog[n++] = insn_a(63, (uint32_t)nan, r[0], fb, fc, xo, rc);
                    prog[n++] = insn_a(63, 29, (uint32_t)nan, 3, 0, 21, 0);
                    prog[n++] = insn_x(63, 30, 0, 0, 583, 0);
                    snprintf(lbl, sizeof lbl, "p10b_fp_nan_x%u_p%d_f%d_o%u", xo, pos, nan, p10b_oth[oi]);
                    run_diff(lbl, prog, n, setup_fp_p8, 1);
                }
    g_p8_fpscr = 0u;

    /* 10. Asynchronous external interrupt during a resident loop (JIT only) */
    uint64_t ic0 = 0, ic1 = 0;
    uint32_t n0 = 0, n1 = 0;
    p10b_async_irq_run(1, &ic0, &n0);
    p10b_async_irq_run(0, &ic1, &n1);
    if (ic1 != ic0 + n1) {
        fprintf(stderr, "FAIL [p10b_async_irq_loop]: icount=%llu expected %llu + %u\n", (unsigned long long)ic1,
                (unsigned long long)ic0, n1);
        abort();
    }
    g_p10b_ctr = 3;
}

/* --- Phase 10C: HVF per-set tlbie lists, lazy per-PCID INVPCID and the deferred guest-flush trampoline --- */
static void setup_p10c_pressure(CPU *c, uint8_t *ram) {
    c->msr |= MSR_DR;
    c->spr[SPR_SDR1] = HTAB_BASE;
    c->sr[1] = 0xABC00u;
    c->gpr[7] = 0x201004u;
    /* One PTE per 2 MiB range, all backed by different words of a single RAM page. */
    for (uint32_t k = 0; k < 128; k++) {
        uint32_t ea = 0x10000000u + k * c->gpr[7];
        uint32_t pte = HTAB_BASE + ((c->sr[1] ^ (ea >> 12)) & 0x3ffu) * 64;
        wbe32(ram + pte, 0x80000000u | (c->sr[1] << 7) | ((ea >> 22) & 63u));
        wbe32(ram + pte + 4, DATA_BASE | 2u);
        wbe32(ram + DATA_BASE + 4 * k, k + 1);
    }
}

static void test_shadow_pool(void) {
    if (!g_use_hvf)
        return;

    uint64_t fills, evictions, resets;
    const uint32_t real[] = {insn_d(15, 3, 0, DATA_BASE >> 16), insn_d(32, 4, 3, 0)};
    run_diff("p10c_real_warm", real, 2, setup_mem_mmu, 1);
    pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
    uint64_t warm = fills;
    run_diff("p10c_real_after_flush", real, 2, setup_mem_mmu, 1);
    pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
    assert(fills == warm && resets == 0);

    /* 64 ASIDs x 128 PTs exceed the 7680-page pool. Change an unused SR to give
     * each ASID the same working set, then revisit the first reclaimed slot. */
    uint64_t before = evictions;
    const uint32_t prog[] = {
            insn_x(31, 6, 2, 0, 210, 0), insn_xl(0, 0, 150, 0), /* mtsr 2,r6; isync */
            insn_d(15, 4, 0, 0x1000), insn_d(14, 8, 0, 128), insn_mtspr(9, 8),
            insn_d(32, 9, 4, 0), insn_xo(10, 10, 9, 0, 266, 0), insn_xo(4, 4, 7, 0, 266, 0),
            insn_bc(16, 0, -12, 0, 0), insn_d(14, 6, 6, 1), insn_d(11, 0, 6, 64),
            insn_bc(12, 0, -44, 0, 0),
            insn_x(31, 5, 2, 0, 210, 0), insn_xl(0, 0, 150, 0), /* mtsr 2,r5 (zero) */
            insn_d(15, 4, 0, 0x1000), insn_d(32, 11, 4, 0),
    };
    run_diff("p10c_shadow_pool_pressure", prog, sizeof prog / sizeof prog[0], setup_p10c_pressure, 1);
    assert(g_dut->gpr[10] == 64 * 128 * 129 / 2 && g_dut->gpr[11] == 1);
    pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
    printf("  p10c shadow pressure: evictions=%llu pool_resets=%llu\n",
           (unsigned long long)(evictions - before), (unsigned long long)resets);
    assert(evictions > before && resets == 0);
}

static void setup_p10c_overflow(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    const uint32_t vsid = 0x0005A500u;
    c->sr[3] = vsid;
    uint32_t pte19 = 0, pte2 = 0;
    /* 20 pages that all share tlbie congruence class 0x22 in ONE address space: overflows the 15-entry list */
    for (uint32_t k = 0; k < 20u; k++) {
        uint32_t ea = 0x30022000u + k * 0x40000u;
        uint32_t api = (ea >> 22) & 0x3Fu;
        uint32_t hash = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
        uint32_t pte = HTAB_BASE + hash * 64u + 8u * (4u + (k >> 4));
        uint32_t pa = DATA_BASE + 0x8000u + (k & 7u) * 0x1000u;
        wbe32(ram + pte, 0x80000000u | (vsid << 7) | api);
        wbe32(ram + pte + 4, pa | 2u);
        wbe32(ram + pa + 4u * k, 0x7A000000u + k);
        if (k == 19)
            pte19 = pte;
        if (k == 2)
            pte2 = pte;
    }
    wbe32(ram + DATA_BASE + 0x6000u + 4u * 19u, 0x6B000013u);
    wbe32(ram + DATA_BASE + 0x7000u + 4u * 2u, 0x6C000002u);
    c->gpr[28] = 0x80000000u + pte19 + 4u;
    c->gpr[29] = (DATA_BASE + 0x6000u) | 2u;
    c->gpr[30] = 0x80000000u + pte2 + 4u;
    c->gpr[31] = (DATA_BASE + 0x7000u) | 2u;
    c->gpr[25] = 0;
    c->gpr[26] = 0;
    c->srgen++;
}

static void setup_p10c_multi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint32_t ea = 0x10022000u;
    c->gpr[4] = ea;
    c->gpr[5] = c->sr[1];
    c->gpr[6] = c->sr[2];
    uint32_t h_a = (0x000ABC00u ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    uint32_t h_b = (0x000DEF00u ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    wbe32(ram + DATA_BASE + 0x3000u, 0x2222BBBBu);
    wbe32(ram + DATA_BASE + 0x4000u, 0x3333CCCCu);
    wbe32(ram + DATA_BASE + 0x5000u, 0x4444DDDDu);
    c->gpr[28] = 0x80000000u + HTAB_BASE + h_a * 64u + 4u;
    c->gpr[29] = (DATA_BASE + 0x4000u) | 2u;
    c->gpr[30] = 0x80000000u + HTAB_BASE + h_b * 64u + 4u;
    c->gpr[31] = (DATA_BASE + 0x5000u) | 2u;
}

static void setup_p10c_dsi(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    /* DSI handler: record DAR/DSISR, count, skip the faulting instruction and rfi */
    const uint32_t handler[] = {
            insn_mfspr(22, 19), insn_mfspr(23, 18), insn_d(14, 24, 24, 1),
            insn_mfspr(3, 26),  insn_d(14, 3, 3, 4), insn_mtspr(26, 3),
            insn_xl(0, 0, 50, 0), /* rfi */
    };
    write_insns(ram, 0x300, handler, sizeof handler / sizeof handler[0]);
    c->gpr[24] = 0;
}

static void p10c_counts(uint64_t *inl, uint64_t *tramp) {
    *inl = *tramp = 0;
    if (g_use_hvf)
        pt_x64_hvf_flush_counts(NULL, inl, tramp);
}

static void test_phase10c_hvf_tlb(void) {
    const int check_flush = g_use_hvf && pt_x64_hvf_has_invpcid();
    const uint32_t mtsr1_r5 = (31u << 26) | (5u << 21) | (1u << 16) | (210u << 1);
    const uint32_t mtsr1_r6 = (31u << 26) | (6u << 21) | (1u << 16) | (210u << 1);
    const uint32_t isync = insn_xl(0, 0, 150, 0);
    uint64_t inl0, tr0, inl1, tr1;

    /* 1. tlbie congruence-class list overflow: 20 live pages in one set/slot, remap two, tlbie both EAs */
    const uint32_t ovf_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),     insn_d(24, 16, 16, MSR_DR),  insn_x(31, 16, 0, 0, 146, 0),
            insn_d(15, 4, 0, 0x3002),        insn_d(24, 4, 4, 0x2000),    /* r4 = 0x30022000 */
            insn_d(14, 7, 0, 20),            insn_mtspr(9, 7),            insn_d(14, 9, 0, 0),
            insn_d(15, 11, 0, 4),            insn_d(24, 11, 11, 4),       /* r11 = 0x40004 */
            insn_x(31, 10, 4, 9, 23, 0),                                  /* lwzx r10, r4, r9 */
            insn_x(31, 25, 25, 10, 316, 0),                               /* xor r25, r25, r10 */
            insn_xo(26, 26, 10, 0, 266, 0),                               /* add r26, r26, r10 */
            insn_xo(9, 9, 11, 0, 266, 0),
            insn_bc(16, 0, -16, 0, 0),                                    /* bdnz */
            insn_d(36, 29, 28, 0),           insn_d(36, 31, 30, 0),       /* remap k=19 and k=2 */
            insn_x(31, 0, 0, 0, 598, 0),
            insn_d(15, 5, 0, 0x304E),        insn_d(24, 5, 5, 0x2000),    /* EA k=19 */
            insn_d(15, 6, 0, 0x300A),        insn_d(24, 6, 6, 0x2000),    /* EA k=2 */
            insn_x(31, 0, 0, 5, 306, 0),     insn_x(31, 0, 0, 0, 598, 0), /* tlbie k=19 (overflowed set scan) */
            insn_x(31, 0, 0, 6, 306, 0),     insn_x(31, 0, 0, 0, 598, 0), /* tlbie k=2 (set already empty) */
            insn_x(31, 0, 0, 0, 566, 0),     insn_x(31, 0, 0, 0, 598, 0),
            insn_d(32, 20, 5, 76),           insn_d(32, 21, 6, 8),
            insn_d(15, 8, 0, 0x301E),        insn_d(24, 8, 8, 0x2000),    /* EA k=7 (untouched) */
            insn_d(32, 22, 8, 28),
    };
    p10c_counts(&inl0, &tr0);
    run_diff("p10c_tlbie_set_list_overflow", ovf_prog, sizeof ovf_prog / sizeof ovf_prog[0], setup_p10c_overflow, 1);
    uint32_t sum = 0;
    for (uint32_t k = 0; k < 20u; k++)
        sum += 0x7A000000u + k;
    assert(g_dut->gpr[26] == sum && g_dut->gpr[20] == 0x6B000013u && g_dut->gpr[21] == 0x6C000002u &&
           g_dut->gpr[22] == 0x7A000007u);

    /* 2. One tlbie hitting two live address spaces (active B, lazy A), then an empty set (no-op). */
    const uint32_t multi_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),     insn_d(24, 16, 16, MSR_DR),  insn_x(31, 16, 0, 0, 146, 0),
            insn_d(15, 4, 0, 0x1002),        insn_d(24, 4, 4, 0x2000),
            insn_d(15, 5, 0, 0x000A),        insn_d(24, 5, 5, 0xBC00),    /* VSID A */
            insn_d(15, 6, 0, 0x000D),        insn_d(24, 6, 6, 0xEF00),    /* VSID B */
            insn_d(32, 18, 4, 0),                                         /* A: CAFEBABE (new slot) */
            mtsr1_r6,                        isync,
            insn_d(32, 19, 4, 0),                                         /* B: new slot (flushes all) */
            mtsr1_r5,                        isync,
            insn_d(32, 18, 4, 0),                                         /* A again: live PCID-A TLB entry */
            mtsr1_r6,                        isync,
            insn_d(32, 19, 4, 0),                                         /* B: 2222BBBB, live PCID-B entry */
            insn_d(36, 29, 28, 0),           insn_d(36, 31, 30, 0),       /* remap A -> 0x24000, B -> 0x25000 */
            insn_x(31, 0, 0, 0, 598, 0),     insn_x(31, 0, 0, 4, 306, 0), insn_x(31, 0, 0, 0, 598, 0),
            insn_x(31, 0, 0, 0, 566, 0),     insn_x(31, 0, 0, 0, 598, 0),
            insn_d(32, 20, 4, 0),                                         /* B: 4444DDDD */
            mtsr1_r5,                        isync,
            insn_d(32, 21, 4, 0),                                         /* A: 3333CCCC */
            insn_d(15, 7, 0, 0x1003),        insn_d(24, 7, 7, 0x5000),
            insn_x(31, 0, 0, 7, 306, 0),     insn_x(31, 0, 0, 0, 598, 0), /* tlbie of an unmapped set */
            insn_d(32, 22, 4, 0),
            mtsr1_r6,                        isync,
            insn_d(32, 23, 4, 0),
    };
    run_diff("p10c_invpcid_multi_slot_tlbie", multi_prog, sizeof multi_prog / sizeof multi_prog[0],
             setup_p10c_multi, 1);
    assert(g_dut->gpr[18] == 0xCAFEBABEu && g_dut->gpr[19] == 0x2222BBBBu && g_dut->gpr[20] == 0x4444DDDDu &&
           g_dut->gpr[21] == 0x3333CCCCu && g_dut->gpr[22] == 0x3333CCCCu && g_dut->gpr[23] == 0x4444DDDDu);
    p10c_counts(&inl1, &tr1);
    if (check_flush)
        assert(inl1 > inl0);

    /* 3. Only inactive A loses a PTE. Re-enter A via the host, not a guest MOV CR3. */
    const uint32_t lazy_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0), insn_d(24, 16, 16, MSR_DR), insn_x(31, 16, 0, 0, 146, 0),
            mtsr1_r6, isync, mtsr1_r5, isync,
            insn_d(32, 18, 4, 0), mtsr1_r6, isync,
            insn_d(36, 29, 28, 0), insn_x(31, 0, 0, 0, 598, 0),
            insn_x(31, 0, 0, 4, 306, 0), insn_x(31, 0, 0, 0, 598, 0),
    };
    p10c_counts(&inl0, &tr0);
    run_diff("p10c_invpcid_lazy_flush", lazy_prog, sizeof lazy_prog / sizeof lazy_prog[0], setup_p10c_multi, 1);
    assert(g_dut->gpr[18] == 0xCAFEBABEu);
    if (check_flush && pt_x64_hvf_has_pcid()) {
        p10c_counts(&inl1, &tr1);
        assert(inl1 == inl0);
        g_dut->sr[1] = g_dut->gpr[5];
        g_dut->srgen++;
        g_dut->pc = CODE_BASE + 7 * 4; /* resume at the load from A */
        g_dut->halted = 0;
        jit_run(g_dut);
        assert(g_dut->gpr[18] == 0x3333CCCCu);
        p10c_counts(&inl0, &tr0);
        assert(tr0 > tr1);
    }

    /* 4. Protection DSI on a warm read-only page: the shadow PTE is dropped and its PCID flush is deferred to the
     *    guest-flush trampoline on the next entry; the handler rfi's past the store and the page refaults clean */
    const uint32_t dsi_prog[] = {
            insn_x(31, 16, 0, 0, 83, 0),     insn_d(24, 16, 16, MSR_DR),  insn_x(31, 16, 0, 0, 146, 0),
            insn_d(15, 4, 0, 0x1002),        insn_d(24, 4, 4, 0x3000),    /* RO page */
            insn_d(32, 18, 4, 0),                                         /* warm: 11223344 */
            insn_d(14, 21, 18, 1),
            insn_d(36, 21, 4, 0),                                         /* protection DSI #1 */
            insn_d(32, 20, 4, 0),                                         /* refault after the flush */
            insn_d(15, 5, 0, 0x1002),        insn_d(24, 5, 5, 0x2000),
            insn_d(32, 17, 5, 0),            insn_d(36, 17, 5, 8),        /* RW page still fine */
            insn_d(36, 21, 4, 4),                                         /* protection DSI #2 */
            insn_d(32, 19, 4, 4),
    };
    p10c_counts(&inl0, &tr0);
    run_diff("p10c_dsi_deferred_guest_flush", dsi_prog, sizeof dsi_prog / sizeof dsi_prog[0], setup_p10c_dsi, 1);
    assert(g_dut->gpr[24] == 2 && g_dut->gpr[18] == 0x11223344u && g_dut->gpr[20] == 0x11223344u &&
           g_dut->gpr[19] == 0 && g_dut->gpr[22] == 0x10023004u && g_dut->gpr[23] == 0x0A000000u &&
           g_dut->gpr[17] == 0xCAFEBABEu);
    p10c_counts(&inl1, &tr1);
    if (check_flush)
        assert(tr1 > tr0);
    if (g_use_hvf) {
        uint64_t kern = 0, inl = 0, tr = 0;
        pt_x64_hvf_flush_counts(&kern, &inl, &tr);
        printf("  p10c hvf flushes: kernel_tlbi=%llu inline_invpcid=%llu guest_tramp=%llu (invpcid=%d)\n",
               (unsigned long long)kern, (unsigned long long)inl, (unsigned long long)tr, pt_x64_hvf_has_invpcid());
    }
}

static void setup_phase11a_vex3(CPU *c, uint8_t *ram) {
    setup_fp(c, ram);
    c->msr |= MSR_VEC;
    static const uint32_t lanes[2][4] = {
            {0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u},
            {0xC0000000u, 0x40A00000u, 0x80000000u, 0x7F800000u},
    };
    for (int r = 0; r < 2; r++)
        for (int lane = 0; lane < 4; lane++)
            wbe32(c->vr[r + 1] + 4 * lane, lanes[r][lane]);
    memset(c->vr[3], 0, sizeof c->vr[3]);
}

static void test_phase11a_vex3(void) {
    const uint32_t prog[] = {
            insn_a(63, 10, 2, 0, 5, 21, 0), /* fadd VEX-3 */
            insn_x(63, 8, 8, 2, 0, 0),      /* fcmpu NaN -> helper */
            insn_a(63, 11, 2, 3, 0, 25, 0), /* fmul VEX-3 */
            insn_v(10, 1, 2, 0x404, 0),     /* vand VEX-3 */
            insn_v(11, 1, 2, 0x484, 0),     /* vor VEX-3 */
            insn_v(12, 1, 2, 0x4C4, 0),     /* vxor VEX-3 */
            insn_v(13, 0, 3, 0x10A, 0),     /* vrefp zero -> helper */
            insn_v(14, 10, 11, 0x4C4, 0),   /* vxor VEX-3 after helper */
            insn_a(63, 12, 2, 0, 3, 20, 0), /* fsub VEX-3 */
            insn_a(63, 13, 2, 3, 5, 29, 0), /* fmadd after helpers */
    };
    run_diff("phase11a_vex3_helper_interleave", prog, sizeof prog / sizeof prog[0], setup_phase11a_vex3, 1);
}

static void setup_phase11b_ras(CPU *c, uint8_t *ram) {
    seed_int_regs(c, ram);
    c->gpr[3] = c->gpr[4] = c->gpr[20] = 0;
}

static void setup_phase11b_ras_sc(CPU *c, uint8_t *ram) {
    setup_sys2_mmu(c, ram);
    c->gpr[8] = 0;
    wbe32(ram + 0xC00u, insn_xl(0, 0, 50, 0));
}

typedef struct {
    CPU *cpu;
    uint8_t *ram;
    int hit;
} Phase11bWait;

static void *phase11b_wait_marker(void *arg) {
    Phase11bWait *wait = arg;
    for (int i = 0; i < 10000; i++) {
        if (be32(wait->ram + DATA_BASE) == 1) {
            wait->hit = 1;
            break;
        }
        usleep(100);
    }
    wait->cpu->halted = 1;
    return NULL;
}

static void test_phase11b_ras(void) {
    const uint32_t recursive[] = {
            insn_d(14, 3, 0, 0),
            insn_d(14, 4, 0, 0),
            insn_d(15, 1, 0, DATA_BASE >> 16),
            insn_b(8, 0, 1),             /* bl recurse */
            insn_b(76, 0, 0),            /* skip function */
            insn_d(14, 3, 3, 1),         /* recurse: depth */
            insn_rlw(21, 3, 12, 2, 0, 29, 0),
            insn_mfspr(10, 8),
            insn_x(31, 10, 1, 12, 151, 0), /* stwx lr, r1, depth*4 */
            insn_d(11, 0, 3, 24),
            insn_bc(12, 0, 24, 0, 0),    /* blt child */
            insn_rlw(21, 3, 12, 2, 0, 29, 0),
            insn_x(31, 10, 1, 12, 23, 0), /* lwzx saved lr */
            insn_mtspr(8, 10),
            insn_d(14, 3, 3, -1),
            insn_xl(20, 0, 16, 0),
            insn_b(-44, 0, 1),           /* bl recurse */
            insn_d(14, 4, 4, 1),         /* count returns */
            insn_rlw(21, 3, 12, 2, 0, 29, 0),
            insn_x(31, 10, 1, 12, 23, 0),
            insn_mtspr(8, 10),
            insn_d(14, 3, 3, -1),
            insn_xl(20, 0, 16, 0),
    };
    run_diff("phase11b_ras_recursive_wrap", recursive, sizeof recursive / sizeof recursive[0], setup_phase11b_ras, 1);
    assert(g_ref->gpr[3] == 0 && g_ref->gpr[4] == 23);

    const uint32_t mismatch[] = {
            insn_d(15, 6, 0, (CODE_BASE + 7 * 4) >> 16),
            insn_d(24, 6, 6, (CODE_BASE + 7 * 4) & 0xFFFFu),
            insn_b(12, 0, 1),            /* bl mismatch_fn */
            insn_d(14, 3, 0, 100),       /* original LR path */
            insn_b(24, 0, 0),
            insn_mtspr(8, 6),             /* mismatch_fn: mtlr r6 */
            insn_xl(20, 0, 16, 0),       /* blr misses RAS */
            insn_d(14, 4, 0, 1),         /* mismatch target */
            insn_b(8, 0, 0),
            insn_b(0, 0, 0),
    };
    run_diff("phase11b_ras_mtlr_mismatch", mismatch, sizeof mismatch / sizeof mismatch[0], setup_phase11b_ras, 1);
    assert(g_ref->gpr[3] == 0 && g_ref->gpr[4] == 1);

    const uint32_t icbi_prog[] = {
            insn_d(15, 5, 0, CODE_BASE >> 16),
            insn_d(14, 20, 0, 0),
            insn_b(20, 0, 1),            /* warm return site */
            insn_d(24, 0, 0, 0),         /* changed from ori to addi */
            insn_d(14, 20, 0, 1),
            insn_b(8, 0, 1),             /* second call */
            insn_b(32, 0, 0),
            insn_d(11, 0, 20, 0),
            insn_bc(12, 2, 12, 0, 0),    /* warm path: skip store */
            insn_d(15, 21, 0, 0x3800),   /* alternate nop: addi r0,r0,0 */
            insn_d(36, 21, 5, 12),       /* replace instruction at CODE_BASE+12 */
            insn_x(31, 0, 0, 5, 982, 0), /* icbi return page */
            insn_xl(20, 0, 16, 0),
            insn_b(0, 0, 0),
    };
    run_diff("phase11b_ras_icbi_return_page", icbi_prog, sizeof icbi_prog / sizeof icbi_prog[0],
             setup_phase11b_ras, 1);
    assert(g_ref->gpr[20] == 1 && be32(g_ref_ram + CODE_BASE + 12) == 0x38000000u);

    const uint32_t sc_prog[] = {
            insn_b(16, 0, 1),            /* bl sc_fn */
            insn_d(15, 9, 0, DATA_BASE >> 16),
            insn_d(36, 8, 9, 0),         /* completion marker */
            insn_b(0, 0, 0),
            17u << 26 | 2u,               /* sc_fn: sc -> 0xC00 -> rfi */
            insn_d(14, 8, 8, 1),
            insn_xl(20, 0, 16, 0),       /* RAS was cleared */
    };
    pt_x64_jit_flush();
    init_cpu_common(g_ref, g_ref_ram, setup_phase11b_ras_sc);
    init_cpu_common(g_dut, g_dut_ram, setup_phase11b_ras_sc);
    write_insns(g_ref_ram, CODE_BASE, sc_prog, sizeof sc_prog / sizeof sc_prog[0]);
    write_insns(g_dut_ram, CODE_BASE, sc_prog, sizeof sc_prog / sizeof sc_prog[0]);
    for (int steps = 0; steps < 100 && be32(g_ref_ram + DATA_BASE) != 1; steps++)
        interp_step(g_ref);
    assert(be32(g_ref_ram + DATA_BASE) == 1);
    g_ref->halted = 1;
    Phase11bWait wait = {g_dut, g_dut_ram, 0};
    pthread_t waiter;
    assert(pthread_create(&waiter, NULL, phase11b_wait_marker, &wait) == 0);
    jit_run(g_dut);
    assert(pthread_join(waiter, NULL) == 0 && wait.hit);
    assert(g_ref->halted && g_dut->halted && g_ref->pc == g_dut->pc && g_ref->lr == g_dut->lr &&
           g_ref->msr == g_dut->msr && g_ref->spr[SPR_SRR0] == g_dut->spr[SPR_SRR0] &&
           g_ref->spr[SPR_SRR1] == g_dut->spr[SPR_SRR1] && g_ref->gpr[8] == 1 && g_dut->gpr[8] == 1 &&
           be32(g_ref_ram + DATA_BASE) == be32(g_dut_ram + DATA_BASE));
}

enum {
    P11C_PREFETCH_PA = 0x00400000u,
    P11C_PREFETCH_EA = 0x90000000u,
    P11C_PREFETCH_BYTES = 0x4000u
};
static uint8_t *g_p11c_prefetch_ref, *g_p11c_prefetch_dut;
static int g_p11c_exec_chain;

static void setup_phase11c_prefetch(CPU *c, uint8_t *ram) {
    setup_mem_mmu(c, ram);
    uint8_t *ext = g_p11c_prefetch_ref;
    for (int copy = 0; copy < 2; copy++) {
        ext = copy ? g_p11c_prefetch_dut : g_p11c_prefetch_ref;
        memset(ext, 0, P11C_PREFETCH_BYTES);
        for (uint32_t page = 0; page < 4; page++)
            for (uint32_t off = 0; off < 0x40; off += 4)
                wbe32(ext + page * 0x1000u + off, 0x11000000u + page * 0x1000u + off);
    }
    ext = c == g_ref ? g_p11c_prefetch_ref : g_p11c_prefetch_dut;
    c->preg[c->npreg++] = (PRegion){P11C_PREFETCH_PA, P11C_PREFETCH_BYTES, ext, 0};
    c->spr[538] = 0x9000000Cu | 3u;
    c->spr[539] = 0x00400002u;
    c->spr[530] = 0x9000000Cu | 3u;
    c->spr[531] = 0x00400002u;
    c->msr |= MSR_DR | MSR_IR;
    c->gpr[4] = P11C_PREFETCH_EA;
    c->gpr[5] = P11C_PREFETCH_EA;
    if (g_p11c_exec_chain) {
        for (int copy = 0; copy < 2; copy++) {
            ext = copy ? g_p11c_prefetch_dut : g_p11c_prefetch_ref;
            for (uint32_t page = 0; page < 3; page++)
                wbe32(ext + page * 0x1000u, insn_b(0x1000, 0, 0));
            memcpy(ext + 3 * 0x1000u, insn_halt_seq, sizeof insn_halt_seq);
        }
    }
}

static void test_phase11c_pf_prefetch(void) {
    g_p11c_prefetch_ref =
            mmap(NULL, P11C_PREFETCH_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    g_p11c_prefetch_dut =
            mmap(NULL, P11C_PREFETCH_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(g_p11c_prefetch_ref != MAP_FAILED && g_p11c_prefetch_dut != MAP_FAILED);
    if (g_use_hvf)
        pt_hv_map(g_p11c_prefetch_dut, P11C_PREFETCH_PA, P11C_PREFETCH_BYTES, 0);

    uint64_t fills = 0, evictions = 0, resets = 0;
    const uint32_t read_one[] = {insn_d(32, 16, 4, 0)};
    const uint32_t read_four[] = {
            insn_d(32, 16, 4, 0), insn_d(32, 17, 4, 0x1000), insn_d(32, 18, 4, 0x2000),
            insn_d(32, 19, 4, 0x3000),
    };
    g_p11c_exec_chain = 0;
    if (g_use_hvf)
        pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
    uint64_t read_before = fills;
    run_diff("phase11c_pf_prefetch_read_one", read_one, sizeof read_one / sizeof read_one[0],
             setup_phase11c_prefetch, 1);
    if (g_use_hvf)
        pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
    uint64_t read_one_fills = fills - read_before;
    run_diff("phase11c_pf_prefetch_read_four", read_four, sizeof read_four / sizeof read_four[0],
             setup_phase11c_prefetch, 1);
    if (g_use_hvf) {
        pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
        uint64_t read_four_fills = fills - read_before - read_one_fills;
        assert(read_one_fills == 1 && read_four_fills == 2);
    }

    g_p11c_exec_chain = 1;
    const uint32_t exec[] = {insn_b(P11C_PREFETCH_EA, 1, 0)};
    run_diff("phase11c_pf_prefetch_exec", exec, sizeof exec / sizeof exec[0], setup_phase11c_prefetch, 1);

    g_p11c_exec_chain = 0;
    const uint32_t invalidate[] = {
            insn_d(32, 16, 4, 0), insn_d(32, 17, 4, 0x1000), insn_d(32, 18, 4, 0x2000),
            insn_d(14, 6, 4, 0x1000), insn_x(31, 0, 0, 6, 306, 0), insn_x(31, 0, 0, 0, 598, 0),
            insn_d(32, 19, 6, 0), insn_mfspr(7, 538), insn_d(14, 8, 0, 0), insn_mtspr(538, 8),
            insn_x(31, 0, 0, 0, 598, 0), insn_mtspr(538, 7), insn_x(31, 0, 0, 0, 598, 0),
            insn_d(32, 20, 4, 0x2000),
    };
    run_diff("phase11c_pf_prefetch_invalidation", invalidate, sizeof invalidate / sizeof invalidate[0],
             setup_phase11c_prefetch, 1);

    if (g_use_hvf) {
        uint64_t before_unmap = fills;
        pt_hv_unmap(P11C_PREFETCH_PA, P11C_PREFETCH_BYTES);
        pt_hv_map(g_p11c_prefetch_dut, P11C_PREFETCH_PA, P11C_PREFETCH_BYTES, 0);
        run_diff("phase11c_pf_prefetch_unmap", read_four, sizeof read_four / sizeof read_four[0],
                 setup_phase11c_prefetch, 1);
        pt_x64_hvf_pool_counts(&fills, &evictions, &resets);
        assert(fills > before_unmap);
        pt_hv_unmap(P11C_PREFETCH_PA, P11C_PREFETCH_BYTES);
    }
    munmap(g_p11c_prefetch_ref, P11C_PREFETCH_BYTES);
    munmap(g_p11c_prefetch_dut, P11C_PREFETCH_BYTES);
}

static uint32_t g_p12_dec_irq;
static uint32_t g_p12_idle_hits;

static uint32_t p12_env_irq(CPU *c, uint32_t ack) {
    (void)c;
    if (ack & PEND_DEC) {
        uint32_t was = g_p12_dec_irq;
        g_p12_dec_irq = 0;
        return was ? PEND_DEC : 0;
    }
    return g_p12_dec_irq ? PEND_DEC : 0;
}

static void p12_env_idle(CPU *c) {
    (void)c;
    g_p12_idle_hits++;
    g_p12_dec_irq = 1;
}

static void p12_run_ref(CPU *c, int max_steps) {
    for (int i = 0; i < max_steps && !c->halted; i++) {
        if (c->irq) {
            ppc_fp_settle(c);
            ppc_irq(c);
            if (c->halted)
                break;
        }
        interp_step(c);
    }
    ppc_fp_settle(c);
}

static void test_phase12_mtmsr_and_l2(void) {
    /* 1. mtmsr MSR_EE 0->1 with pend_masked=0 vs pend_masked=1, plus MSR_POW idle wake (sys=2).
     *    DEC vector at 0x900 records SRR0/SRR1 and returns via rfi. */
    const uint32_t prog_ee[] = {
            insn_d(14, 3, 0, 0x123),                      /* li r3, 0x123 (dirty cached GPR) */
            insn_d(14, 4, 0, 0x456),                      /* li r4, 0x456 */
            insn_x(31, 5, 0, 0, 83, 0),                   /* mfmsr r5 */
            insn_d(24, 5, 6, MSR_EE),                     /* ori r6, r5, MSR_EE */
            insn_x(31, 6, 0, 0, 146, 0),                  /* mtmsr r6 (EE 0->1) */
            insn_d(14, 3, 3, 1),                          /* addi r3, r3, 1 */
            insn_x(31, 5, 0, 0, 146, 0),                  /* mtmsr r5 (EE 1->0) */
            insn_d(14, 4, 4, 2),                          /* addi r4, r4, 2 */
            insn_d(15, 29, 0, (int32_t)(int16_t)0xF000u), /* lis r29, 0xF000 */
            insn_d(36, 0, 29, 0xFC),                      /* stw r0, 0xFC(r29) -> sys2_halt_mmio */
            insn_b(0, 0, 0),                              /* b . */
    };
    const uint32_t irq_vec[] = {
            insn_d(14, 10, 0, 0x777),          /* li r10, 0x777 */
            insn_mfspr(11, SPR_SRR0),          /* mfsrr0 r11 */
            insn_mfspr(12, SPR_SRR1),          /* mfsrr1 r12 */
            insn_xl(0, 0, 50, 0),              /* rfi */
    };
    for (int pend = 0; pend <= 1; pend++) {
        pt_x64_jit_flush();
        init_cpu_common(g_ref, g_ref_ram, NULL);
        init_cpu_common(g_dut, g_dut_ram, NULL);
        g_ref->sys = 2;
        g_dut->sys = 2;
        g_ref->msr = MSR_ME | MSR_FP | MSR_VEC;
        g_dut->msr = MSR_ME | MSR_FP | MSR_VEC;
        g_ref->env_irq = p12_env_irq;
        g_dut->env_irq = p12_env_irq;
        g_ref->env_mmio = sys2_halt_mmio;
        g_dut->env_mmio = sys2_halt_mmio;
        write_insns(g_ref_ram, CODE_BASE, prog_ee, sizeof prog_ee / sizeof prog_ee[0]);
        write_insns(g_dut_ram, CODE_BASE, prog_ee, sizeof prog_ee / sizeof prog_ee[0]);
        for (size_t i = 0; i < sizeof irq_vec / sizeof irq_vec[0]; i++) {
            wbe32(g_ref_ram + 0x900 + 4 * i, irq_vec[i]);
            wbe32(g_dut_ram + 0x900 + 4 * i, irq_vec[i]);
        }
        g_p12_dec_irq = (uint32_t)pend;
        g_ref->pend_masked = (uint32_t)pend;
        g_ref->irq = (uint32_t)pend;
        p12_run_ref(g_ref, 2000);

        g_p12_dec_irq = (uint32_t)pend;
        g_dut->pend_masked = (uint32_t)pend;
        g_dut->irq = (uint32_t)pend;
        jit_run(g_dut);

        if (g_dut->gpr[3] != g_ref->gpr[3] || g_dut->gpr[4] != g_ref->gpr[4] ||
            g_dut->gpr[10] != g_ref->gpr[10] || g_dut->gpr[11] != g_ref->gpr[11] ||
            g_dut->gpr[12] != g_ref->gpr[12] || g_dut->msr != g_ref->msr || g_dut->icount != g_ref->icount) {
            fprintf(stderr, "FAIL p12_ee pend=%d: ref(msr=%08x ic=%llu pc=%08x r3=%x r10=%x r11=%x) dut(msr=%08x ic=%llu pc=%08x r3=%x r10=%x r11=%x)\n",
                    pend, g_ref->msr, (unsigned long long)g_ref->icount, g_ref->pc, g_ref->gpr[3], g_ref->gpr[10], g_ref->gpr[11],
                    g_dut->msr, (unsigned long long)g_dut->icount, g_dut->pc, g_dut->gpr[3], g_dut->gpr[10], g_dut->gpr[11]);
            abort();
        }
        if (pend)
            assert(g_dut->gpr[10] == 0x777u && g_dut->gpr[11] == CODE_BASE + 20u);
        else
            assert(g_dut->gpr[10] == 0u);
    }

    /* 2. mtmsr setting MSR_POW (idle sleep) with HID0 DOZE enabled wakes via env_idle -> 0x900 -> rfi. */
    const uint32_t prog_pow[] = {
            insn_d(14, 3, 0, 0x321),                      /* li r3, 0x321 */
            insn_x(31, 5, 0, 0, 83, 0),                   /* mfmsr r5 */
            insn_d(25, 5, 6, MSR_POW >> 16),              /* oris r6, r5, MSR_POW>>16 */
            insn_x(31, 6, 0, 0, 146, 0),                  /* mtmsr r6 (sets MSR_POW -> exits to ppc_irq -> env_idle) */
            insn_d(14, 3, 3, 7),                          /* addi r3, r3, 7 */
            insn_d(15, 29, 0, (int32_t)(int16_t)0xF000u), /* lis r29, 0xF000 */
            insn_d(36, 0, 29, 0xFC),                      /* stw r0, 0xFC(r29) -> sys2_halt_mmio */
            insn_b(0, 0, 0),                              /* b . */
    };
    {
        pt_x64_jit_flush();
        init_cpu_common(g_ref, g_ref_ram, NULL);
        init_cpu_common(g_dut, g_dut_ram, NULL);
        g_ref->sys = 2;
        g_dut->sys = 2;
        g_ref->msr = MSR_EE | MSR_ME | MSR_FP | MSR_VEC;
        g_dut->msr = MSR_EE | MSR_ME | MSR_FP | MSR_VEC;
        g_ref->spr[1008] = 0x00400000u; /* 7447A DOZE */
        g_dut->spr[1008] = 0x00400000u;
        g_ref->env_irq = p12_env_irq;
        g_dut->env_irq = p12_env_irq;
        g_ref->env_idle = p12_env_idle;
        g_dut->env_idle = p12_env_idle;
        g_ref->env_mmio = sys2_halt_mmio;
        g_dut->env_mmio = sys2_halt_mmio;
        write_insns(g_ref_ram, CODE_BASE, prog_pow, sizeof prog_pow / sizeof prog_pow[0]);
        write_insns(g_dut_ram, CODE_BASE, prog_pow, sizeof prog_pow / sizeof prog_pow[0]);
        for (size_t i = 0; i < sizeof irq_vec / sizeof irq_vec[0]; i++) {
            wbe32(g_ref_ram + 0x900 + 4 * i, irq_vec[i]);
            wbe32(g_dut_ram + 0x900 + 4 * i, irq_vec[i]);
        }
        g_p12_dec_irq = 0;
        g_p12_idle_hits = 0;
        p12_run_ref(g_ref, 2000);
        uint32_t ref_idle = g_p12_idle_hits;

        g_p12_dec_irq = 0;
        g_p12_idle_hits = 0;
        jit_run(g_dut);
        assert(ref_idle == 1 && g_p12_idle_hits == 1);
        assert(g_dut->gpr[3] == g_ref->gpr[3] && g_dut->gpr[3] == 0x328u);
        assert(g_dut->gpr[10] == 0x777u && g_dut->gpr[11] == CODE_BASE + 16u);
        assert(g_dut->msr == g_ref->msr && g_dut->icount == g_ref->icount);
    }

    /* 3. Enlarged 8192-entry L1 + 4-way 32768-set L2 indirect jump cache: 64 bctr targets arranged as
     *    8 stubs per 0x8000-strided page (0x30000..0x68070 < RAM_BYTES=0x80000), creating 8-way L1
     *    collisions that exercise 4-way L2 hits and replacement. */
    {
        enum { NTGT = 64, TABLE_PA = 0x20000u, STUB_BASE = 0x30000u };
        uint32_t main_prog[] = {
                insn_d(14, 3, 0, 0),            /* li r3, 0 */
                insn_d(14, 4, 0, 0),            /* li r4, 0 */
                insn_d(15, 5, 0, TABLE_PA >> 16), /* lis r5, TABLE_PA>>16 */
                insn_d(14, 6, 0, 0),            /* li r6, 0 (index) */
                insn_d(14, 7, 0, 512),          /* li r7, 512 (iterations) */
                insn_mtspr(9, 7),               /* mtctr r7 */
                /* loop @ +24: */
                insn_rlw(21, 6, 8, 2, 24, 29, 0), /* rlwinm r8, r6, 2, 24, 29 -> (idx & 63) * 4 */
                insn_x(31, 9, 5, 8, 23, 0),     /* lwzx r9, r5, r8 */
                insn_mtspr(9, 9),               /* mtctr r9 */
                insn_xl(20, 0, 528, 1),         /* bctrl */
                insn_d(14, 6, 6, 1),            /* addi r6, r6, 1 */
                insn_d(14, 7, 7, -1),           /* addi r7, r7, -1 */
                insn_d(11, 0, 7, 0),            /* cmpwi r7, 0 */
                insn_bc(4, 2, -28, 0, 0),       /* bne -28 (back to loop @ +24) */
        };
        pt_x64_jit_flush();
        init_cpu_common(g_ref, g_ref_ram, NULL);
        init_cpu_common(g_dut, g_dut_ram, NULL);
        write_insns_halt(g_ref_ram, CODE_BASE, main_prog, sizeof main_prog / sizeof main_prog[0]);
        write_insns_halt(g_dut_ram, CODE_BASE, main_prog, sizeof main_prog / sizeof main_prog[0]);
        for (uint32_t k = 0; k < NTGT; k++) {
            uint32_t addr = STUB_BASE + (k & 7u) * 0x8000u + (k >> 3) * 16u;
            assert(addr + 16u <= RAM_BYTES);
            wbe32(g_ref_ram + TABLE_PA + 4 * k, addr);
            wbe32(g_dut_ram + TABLE_PA + 4 * k, addr);
            uint32_t stub[3] = {
                    insn_d(14, 3, 3, (int32_t)(k + 1)),
                    insn_x(31, 4, 4, 3, 316, 0),
                    insn_xl(20, 0, 16, 0), /* blr */
            };
            for (int j = 0; j < 3; j++) {
                wbe32(g_ref_ram + addr + 4 * j, stub[j]);
                wbe32(g_dut_ram + addr + 4 * j, stub[j]);
            }
        }
        p12_run_ref(g_ref, 50000);
        jit_run(g_dut);
        assert(g_dut->gpr[3] == g_ref->gpr[3] && g_dut->gpr[4] == g_ref->gpr[4]);
        assert(g_dut->icount == g_ref->icount);
    }
}

static uint64_t g_p13_f0, g_p13_f1, g_p13_f2;
static uint32_t g_p13_fpscr;

static void setup_p13_fp(CPU *c, uint8_t *ram) {
    (void)ram;
    c->msr = MSR_FP | MSR_VEC | MSR_ME;
    c->fpscr = g_p13_fpscr;
    memcpy(&c->fpr[1], &g_p13_f0, 8);
    memcpy(&c->fpr[2], &g_p13_f1, 8);
    memcpy(&c->fpr[3], &g_p13_f2, 8);
}

static void setup_p13_vsl(CPU *c, uint8_t *ram) {
    (void)ram;
    c->msr = MSR_FP | MSR_VEC | MSR_ME;
    static const uint8_t va[16] = {0xA5, 0x5A, 0x81, 0xFF, 0x01, 0x7E, 0xC3, 0x3C,
                                   0x99, 0x66, 0xF0, 0x0F, 0xDE, 0xAD, 0xBE, 0xEF};
    memcpy(c->vr[1], va, 16);
    memcpy(c->vr[2], va, 16);
    for (int sh = 0; sh < 8; sh++) {
        memset(c->vr[10 + sh], 0xE0 + sh, 16);
        c->vr[10 + sh][15] = (uint8_t)(0xF8u | (uint32_t)sh); /* upper bits ignored, low 3 bits = sh */
    }
}

static void setup_p13_mtdbat(CPU *c, uint8_t *ram) {
    c->msr = MSR_FP | MSR_DR | MSR_ME;
    /* DBAT0 maps VA 0x40000000..0x4001FFFF (128 KiB) -> PA 0x00020000; DBAT1 invalid (0) */
    c->spr[536] = 0x40000003u; /* DBAT0U: valid sup+user, BL=0 (128 KiB) */
    c->spr[537] = 0x00020002u; /* DBAT0L: PA 0x20000, RW */
    c->spr[538] = 0x00000000u; /* DBAT1U: invalid */
    c->spr[539] = 0x00000000u; /* DBAT1L */
    wbe32(ram + 0x20000u, 0x11223344u);
    wbe32(ram + 0x40000u, 0x55667788u);
    c->gpr[3] = 0x40000000u;
    c->gpr[4] = 0x40000003u; /* identical DBAT0U */
    c->gpr[5] = 0x00020002u; /* identical DBAT0L */
    c->gpr[6] = 0x00040002u; /* remapped DBAT0L -> PA 0x40000 */
    c->gpr[7] = 0x00000000u; /* invalid DBATU */
    c->gpr[8] = 0x50000000u; /* invalid DBAT1U (Vs=Vp=0) */
    c->gpr[9] = 0x00040002u; /* DBAT1L while DBAT1U is invalid */
    c->gpr[10] = 0x50000003u; /* valid DBAT1U -> VA 0x50000000 -> PA 0x40000 */
    c->gpr[11] = 0x50000000u;
}

static void test_phase13_vmx_fp_mtdbat(void) {
    /* 1. vsl (0x1c4) and vsr (0x2c4) across shift counts 0..7, cross-64-bit carries, and aliasing */
    {
        uint32_t prog[128];
        size_t n = 0;
        for (uint32_t sh = 0; sh < 8; sh++) {
            prog[n++] = insn_v(3, 1, 10 + sh, 0x1c4, 0); /* vsl v3, v1, v(10+sh) */
            prog[n++] = insn_v(4, 3, 10 + sh, 0x2c4, 0); /* vsr v4, v3, v(10+sh) */
            prog[n++] = insn_v(5, 5, 4, 0x4c4, 0);       /* vxor v5, v5, v4 */
            prog[n++] = insn_v(6, 6, 3, 0x4c4, 0);       /* vxor v6, v6, v3 */
        }
        /* Aliasing: vD == vA, vD == vB, vA == vB */
        prog[n++] = insn_v(2, 2, 13, 0x1c4, 0);
        prog[n++] = insn_v(2, 2, 15, 0x2c4, 0);
        prog[n++] = insn_v(13, 1, 13, 0x1c4, 0);
        prog[n++] = insn_v(15, 1, 15, 0x2c4, 0);
        prog[n++] = insn_v(7, 1, 1, 0x1c4, 0);
        prog[n++] = insn_v(8, 1, 1, 0x2c4, 0);
        run_diff("p13_vsl_vsr", prog, n, setup_p13_vsl, 1);
    }

    /* 2. Single-precision op=59 with double-precision operands (near midpoint, exact boundary, overflow, XX=0/1, RN=0..3) */
    {
        static const uint64_t dbl_vals[] = {
                0x3FB999999999999AULL, /* 0.1 (double, non-float32) */
                0x3FD5555555555555ULL, /* 1/3 (double) */
                0x400921FB54442D18ULL, /* pi (double) */
                0x3FF0000010000000ULL, /* exact float32 midpoint: 1.0 + 2^-24 */
                0x3FF000000FFFFFFFULL, /* 1 double ULP below midpoint */
                0x3FF0000010000001ULL, /* 1 double ULP above midpoint */
                0xBFF0000010000001ULL, /* negative above midpoint */
                0x47EFFFFFEFFFFFFFULL, /* near FLT_MAX */
                0x3810000000000000ULL, /* FLT_MIN (exp=897) */
                0x380FFFFF00000001ULL, /* subnormal float32 */
                0x0000000000000000ULL, /* +0.0 */
                0x7FF0000000000000ULL, /* +Inf */
        };
        enum { ND = sizeof dbl_vals / sizeof dbl_vals[0] };
        const uint32_t sgl_ops[] = {
                insn_a(59, 4, 1, 2, 0, 21, 0), /* fadds */
                insn_a(59, 5, 1, 2, 0, 20, 1), /* fsubs. */
                insn_a(59, 6, 1, 0, 2, 25, 0), /* fmuls */
                insn_a(59, 7, 1, 2, 0, 18, 0), /* fdivs */
                insn_a(59, 8, 1, 3, 2, 29, 0), /* fmadds */
                insn_a(59, 9, 1, 3, 2, 28, 1), /* fmsubs. */
                insn_a(59, 10, 1, 3, 2, 31, 0), /* fnmadds */
                insn_a(59, 11, 1, 3, 2, 30, 0), /* fnmsubs */
        };
        for (int rn = 0; rn < 4; rn += 3) {
            for (int xx = 0; xx < 2; xx++) {
                g_p13_fpscr = (uint32_t)rn | (xx ? 0x02000000u : 0u);
                for (int i = 0; i < ND; i += 2) {
                    g_p13_f0 = dbl_vals[i];
                    g_p13_f1 = dbl_vals[(i + 1) % ND];
                    g_p13_f2 = dbl_vals[(i + 3) % ND];
                    char lbl[64];
                    snprintf(lbl, sizeof lbl, "p13_sgl_dbl_rn%d_xx%d_%d", rn, xx, i);
                    run_diff(lbl, sgl_ops, sizeof sgl_ops / sizeof sgl_ops[0], setup_p13_fp, 1);
                }
            }
        }
    }

    /* 3. frsp (FLT_MIN/subnormal/Inf/NaN), fcmpu/fcmpo (QNaN/SNaN/ordered, VE=0/1), fctiw/fctiwz (saturation/NaN/-2^31) */
    {
        static const uint64_t edge_vals[] = {
                0x3810000000000000ULL, /* FLT_MIN (exp=897) */
                0xB810000000000000ULL, /* -FLT_MIN */
                0x3808000000000000ULL, /* subnormal float32 */
                0x7FF0000000000000ULL, /* +Inf */
                0xFFF0000000000000ULL, /* -Inf */
                0x7FF8000000000001ULL, /* QNaN */
                0x7FF0000000000001ULL, /* SNaN */
                0xC1E0000000000000ULL, /* -2147483648.0 */
                0xC1E0000000100000ULL, /* -2147483648.5 */
                0xC1E0000000200000ULL, /* -2147483649.0 */
                0x41DFFFFFFFC00000ULL, /* 2147483647.0 */
                0x41DFFFFFFFE00000ULL, /* 2147483647.5 */
                0x41E0000000000000ULL, /* 2147483648.0 */
                0x4620000000000000ULL, /* huge positive */
                0xC620000000000000ULL, /* huge negative */
        };
        enum { NE = sizeof edge_vals / sizeof edge_vals[0] };
        const uint32_t edge_ops[] = {
                insn_x(63, 4, 0, 1, 12, 0),  /* frsp f4, f1 */
                insn_x(63, 5, 0, 1, 14, 0),  /* fctiw f5, f1 */
                insn_x(63, 6, 0, 1, 15, 1),  /* fctiwz. f6, f1 */
                insn_x(63, 0, 1, 2, 0, 0),   /* fcmpu cr0, f1, f2 */
                insn_x(63, 4, 1, 2, 32, 0),  /* fcmpo cr1, f1, f2 */
                insn_x(63, 8, 2, 1, 32, 0),  /* fcmpo cr2, f2, f1 */
        };
        for (int ve = 0; ve <= 1; ve++) {
            for (int i = 0; i < NE; i++) {
                g_p13_fpscr = ve ? 0x80u : 0u;
                g_p13_f0 = edge_vals[i];
                g_p13_f1 = edge_vals[(i + 5) % NE];
                g_p13_f2 = 0;
                char lbl[64];
                snprintf(lbl, sizeof lbl, "p13_fp_edge_ve%d_%d", ve, i);
                run_diff(lbl, edge_ops, sizeof edge_ops / sizeof edge_ops[0], setup_p13_fp, 1);
            }
        }
    }

    /* 4. mtdbat no-op, inactive-BATU DBATL/DBATU writes, and active-BAT remap invalidation */
    {
        const uint32_t bat_prog[] = {
                insn_d(32, 16, 3, 0),   /* lwz r16, 0(r3) -> 0x11223344 (fills shadow PT for DBAT0) */
                insn_mtspr(536, 4),     /* mtdbatu 0, r4 (unchanged -> inline no-op) */
                insn_mtspr(537, 5),     /* mtdbatl 0, r5 (unchanged -> inline no-op) */
                insn_mtspr(538, 8),     /* mtdbatu 1, r8 (invalid -> invalid -> inline store) */
                insn_mtspr(539, 9),     /* mtdbatl 1, r9 (while DBAT1U invalid -> inline store) */
                insn_d(14, 20, 0, 0x42),/* dirty cached GPR across inline mtdbat */
                insn_mtspr(537, 6),     /* mtdbatl 0, r6 (active remap -> PA 0x40000!) */
                insn_xl(0, 0, 150, 0),  /* isync */
                insn_d(32, 17, 3, 0),   /* lwz r17, 0(r3) -> must read 0x55667788 */
                insn_mtspr(538, 10),    /* mtdbatu 1, r10 (activates DBAT1 -> PA 0x40000 via DBAT1L=r9!) */
                insn_xl(0, 0, 150, 0),  /* isync */
                insn_d(32, 18, 11, 0),  /* lwz r18, 0(r11) -> must read 0x55667788 */
                insn_mtspr(538, 7),     /* mtdbatu 1, r7 (disables DBAT1) */
                insn_mtspr(539, 7),     /* mtdbatl 1, r7 (while DBAT1U invalid -> inline store) */
        };
        run_diff("p13_mtdbat_fast", bat_prog, sizeof bat_prog / sizeof bat_prog[0], setup_p13_mtdbat, 1);
    }
}

static void run_bench_mode(int mode) {
    /* mode: 0 = interp, 1 = userspace (--no-hvf), 2 = hvf (--hvf) */
    enum { BENCH_RAM = 64u << 20, HTAB_PA = 0x100000u, ARRAY_EA = 0x20000000u, ARRAY_PA = 0x01000000u, NPAGES = 8192u };
    uint8_t *ram = mmap(NULL, BENCH_RAM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(ram != MAP_FAILED);

    if (mode == 2) {
        pt_hv_set_disabled(0);
    } else {
        pt_hv_set_disabled(1);
    }
    CPU *c = pt_hv_init(1);
    if (mode == 2) {
        assert(pt_x64_hvf_active() == 1);
        pt_hv_map(ram, 0, BENCH_RAM, 0);
    }

    /* 1. Tight compute loop (20M iterations ~ 80M PPC insns via loop unroll or bounded runtime) */
    uint32_t tight_prog[] = {
            insn_d(14, 5, 0, 0),              /* 0x10000: li r5, 0 */
            insn_xo(3, 3, 4, 0, 266, 0),      /* 0x10004: add r3, r3, r4 */
            insn_xo(4, 4, 3, 0, 266, 0),      /* add r4, r4, r3 */
            insn_d(14, 3, 3, 1),              /* addi r3, r3, 1 */
            insn_xo(5, 5, 4, 0, 316, 0),      /* xor r5, r5, r4 */
            insn_bc(16, 0, -16, 0, 0),        /* bdnz -16 (back to 0x10004) */
    };
    memset(c, 0, sizeof *c);
    c->mem = ram;
    c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
    c->npreg = 1;
    c->sys = 1;
    c->spr[287] = 0x80030102u;
    c->msr = MSR_FP;
    c->pc = 0x10000u;
    c->gpr[3] = 1;
    c->gpr[4] = 2;
    c->ctr = (mode == 0) ? 5000000u : 80000000u;
    write_insns_halt(ram, 0x10000u, tight_prog, sizeof tight_prog / sizeof tight_prog[0]);
    uint64_t t0 = pt_hv_cntvct();
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (mode == 0) {
        while (!c->halted)
            interp_step(c);
    } else {
        jit_run(c);
    }
    uint64_t t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    (void)t0;
    double dt = (double)(t_end - t_start) / 1e9;
    fprintf(stderr, "BENCH tight [%s]: insns=%llu time=%.3fs mips=%.1f ctr=%u r5=%08x\n",
            mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
            (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6), c->ctr, c->gpr[5]);
    if (mode != 0)
        pt_hv_stats();

    /* 2. Multi-MB (32 MiB = 8192 distinct 4 KiB pages) random pointer-chasing under MSR_DR=1 + HPT */
    memset(ram, 0, BENCH_RAM);
    /* Build single cycle across NPAGES 4 KiB pages */
    uint32_t *perm = malloc(NPAGES * sizeof(uint32_t));
    assert(perm != NULL);
    for (uint32_t i = 0; i < NPAGES; i++)
        perm[i] = i;
    uint64_t seed = 0x9E3779B97F4A7C15ULL;
    for (uint32_t i = NPAGES - 1; i > 0; i--) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        uint32_t j = (uint32_t)((seed * 0x2545F4914F6CDD1DULL) >> 32) % (i + 1);
        uint32_t tmp = perm[i];
        perm[i] = perm[j];
        perm[j] = tmp;
    }
    for (uint32_t k = 0; k < NPAGES; k++) {
        uint32_t cur_pg = perm[k];
        uint32_t nxt_pg = perm[(k + 1) % NPAGES];
        uint32_t pa = ARRAY_PA + cur_pg * 4096u;
        uint32_t nxt_ea = ARRAY_EA + nxt_pg * 4096u + ((k * 64u) & 0xFFCu);
        /* Set pointer at page start AND at stride offset for all hops to land properly */
        for (uint32_t off = 0; off < 4096u; off += 64u)
            wbe32(ram + pa + off, nxt_ea);
    }
    free(perm);

    /* HPT: SDR1 = HTAB_PA | 0x7 -> 512 KiB (8192 PTEGs, 1:1 zero collisions for 8192 pages!) */
    uint32_t vsid = 0x000234u;
    for (uint32_t p = 0; p < NPAGES; p++) {
        uint32_t ea = ARRAY_EA + p * 4096u;
        uint32_t pa = ARRAY_PA + p * 4096u;
        uint32_t hash = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x1FFFu;
        uint32_t pteg_pa = HTAB_PA + hash * 64u;
        uint32_t api = (ea >> 22) & 0x3Fu;
        wbe32(ram + pteg_pa + 0, (1u << 31) | (vsid << 7) | api);
        wbe32(ram + pteg_pa + 4, (pa & ~0xFFFu) | 2u);
    }

    const uint32_t chase_prog[] = {
            insn_d(15, 4, 0, ARRAY_EA >> 16), /* r4 = ARRAY_EA */
            insn_d(32, 4, 4, 0),              /* loop: lwz r4, 0(r4) */
            insn_d(32, 4, 4, 0),              /* lwz r4, 0(r4) */
            insn_d(32, 4, 4, 0),              /* lwz r4, 0(r4) */
            insn_d(32, 4, 4, 0),              /* lwz r4, 0(r4) */
            insn_bc(16, 0, -16, 0, 0),        /* bdnz loop */
    };
    memset(c, 0, sizeof *c);
    c->mem = ram;
    c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
    c->npreg = 1;
    c->sys = 1;
    c->spr[287] = 0x80030102u;
    c->msr = MSR_FP | MSR_DR;
    c->spr[SPR_SDR1] = HTAB_PA | 0x7u;
    for (int i = 0; i < 16; i++)
        c->sr[i] = vsid;
    c->xgen++;
    c->pc = 0x10000u;
    c->ctr = (mode == 0) ? 500000u : 10000000u;
    write_insns_halt(ram, 0x10000u, chase_prog, sizeof chase_prog / sizeof chase_prog[0]);
    if (mode != 0)
        pt_x64_jit_flush();

    t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (mode == 0) {
        while (!c->halted)
            interp_step(c);
    } else {
        jit_run(c);
    }
    t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dt = (double)(t_end - t_start) / 1e9;
    fprintf(stderr, "BENCH 32MiB-chase [%s]: insns=%llu time=%.3fs mips=%.1f r4=%08x\n",
            mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
            (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6), c->gpr[4]);
    if (mode != 0)
        pt_hv_stats();

    /* 2b. 16 MiB sequential stream (4096 4 KiB pages = 8 MiB a[] + 8 MiB b[]) under MSR_DR=1 + HPT (R|C set) */
    {
        enum { STREAM_PAGES = 4096u, STREAM_N = 2097152u };
        uint32_t stream_vsid = 0x000235u;
        memset(ram + HTAB_PA, 0, 512u * 1024u);
        for (uint32_t p = 0; p < STREAM_PAGES; p++) {
            uint32_t ea = ARRAY_EA + p * 4096u;
            uint32_t pa = ARRAY_PA + p * 4096u;
            uint32_t hash = (stream_vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x1FFFu;
            uint32_t pteg_pa = HTAB_PA + hash * 64u;
            uint32_t api = (ea >> 22) & 0x3Fu;
            wbe32(ram + pteg_pa + 0, (1u << 31) | (stream_vsid << 7) | api);
            wbe32(ram + pteg_pa + 4, (pa & ~0xFFFu) | 0x182u); /* R=1, C=1, PP=2 RW */
        }
        for (uint32_t i = 0; i < STREAM_N; i++) {
            wbe32(ram + ARRAY_PA + 4u * i, i ^ 0x5A5A5A5Au);
            wbe32(ram + ARRAY_PA + 0x800000u + 4u * i, (i * 3u) + 1u);
        }
        /* 2 passes over 16 MiB: b[i] = a[i] + 3 * b[i] */
        const uint32_t stream_prog[] = {
                insn_d(14, 9, 0, 2),                            /* outer: li r9, 2 */
                insn_d(15, 3, 0, (ARRAY_EA - 4u) >> 16),        /* pass: lis r3 */
                insn_d(24, 3, 3, (ARRAY_EA - 4u) & 0xFFFFu),
                insn_d(15, 4, 0, (ARRAY_EA + 0x800000u - 4u) >> 16),
                insn_d(24, 4, 4, (ARRAY_EA + 0x800000u - 4u) & 0xFFFFu),
                insn_d(15, 5, 0, STREAM_N >> 16),               /* ctr = STREAM_N */
                insn_mtspr(9, 5),
                insn_d(33, 6, 3, 4),                            /* inner: lwzu r6, 4(r3) */
                insn_d(32, 7, 4, 4),                            /* lwz r7, 4(r4) */
                insn_xo(8, 7, 7, 0, 266, 0),                    /* add r8, r7, r7 */
                insn_xo(8, 8, 7, 0, 266, 0),                    /* add r8, r8, r7 */
                insn_xo(8, 8, 6, 0, 266, 0),                    /* add r8, r8, r6 */
                insn_d(37, 8, 4, 4),                            /* stwu r8, 4(r4) */
                insn_bc(16, 0, -24, 0, 0),                      /* bdnz inner */
                insn_d(13, 9, 9, -1),                           /* addic. r9, r9, -1 */
                insn_bc(4, 2, -56, 0, 0),                       /* bne pass */
        };
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP | MSR_DR;
        c->spr[SPR_SDR1] = HTAB_PA | 0x7u;
        for (int i = 0; i < 16; i++)
            c->sr[i] = stream_vsid;
        c->xgen++;
        c->pc = 0x10000u;
        write_insns_halt(ram, 0x10000u, stream_prog, sizeof stream_prog / sizeof stream_prog[0]);
        if (mode != 0)
            pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        uint32_t last = be32(ram + ARRAY_PA + 0x800000u + 4u * (STREAM_N - 1u));
        fprintf(stderr, "BENCH 16MiB-stream [%s]: insns=%llu time=%.4fs mips=%.1f last=%08x\n",
                mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
                (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6), last);
        if (mode != 0)
            pt_hv_stats();
    }

    /* 3 & 4. Double-precision FMA loop (XX=0 and XX=1) mirroring cpu-matrix */
    const uint32_t fp_prog[] = {
            insn_a(63, 5, 1, 3, 2, 29, 0), /* fmadd f5, f1, f2, f3 */
            insn_a(63, 6, 5, 2, 4, 28, 0), /* fmsub f6, f5, f4, f2 */
            insn_a(63, 7, 6, 4, 3, 29, 0), /* fmadd f7, f6, f3, f4 */
            insn_a(63, 9, 9, 8, 0, 21, 0), /* fadd  f9, f9, f8 */
            insn_bc(16, 0, -16, 0, 0),     /* bdnz -16 */
    };
    for (int xx = 0; xx < 2; xx++) {
        memset(ram, 0, 0x40000u);
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP;
        c->fpscr = xx ? 0x82000000u : 0u;
        c->fpr[1] = 1.5;
        c->fpr[2] = 2.0;
        c->fpr[3] = 0.5;
        c->fpr[4] = 1.0;
        c->fpr[8] = 1.5;
        c->fpr[9] = 0.0;
        c->pc = 0x10000u;
        c->ctr = (mode == 0) ? 50000u : 500000u;
        write_insns_halt(ram, 0x10000u, fp_prog, sizeof fp_prog / sizeof fp_prog[0]);
        if (mode != 0)
            pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        uint64_t f9b = 0;
        memcpy(&f9b, &c->fpr[9], 8);
        fprintf(stderr, "BENCH fp-matmul-xx%d [%s]: insns=%llu time=%.4fs mips=%.1f fpscr=%08x f9=%016llx\n",
                xx, mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
                (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6),
                c->fpscr, (unsigned long long)f9b);
        if (mode != 0)
            pt_hv_stats();
    }

    /* 5. AltiVec VMX FMA loop (mixed normal + +-0.0f lanes) mirroring vmx-madd */
    const uint32_t vmx_prog[] = {
            insn_va(4, 1, 3, 2, 46),        /* vmaddfp  v4, v1, v2, v3 */
            insn_va(5, 1, 4, 2, 47),        /* vnmsubfp v5, v1, v2, v4 */
            insn_va(6, 1, 3, 5, 46),        /* vmaddfp  v6, v1, v5, v3 */
            insn_v(4, 5, 6, 0x00A, 0),      /* vaddfp   v4, v5, v6 */
            insn_bc(16, 0, -16, 0, 0),      /* bdnz -16 */
    };
    memset(ram, 0, 0x40000u);
    memset(c, 0, sizeof *c);
    c->mem = ram;
    c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
    c->npreg = 1;
    c->sys = 1;
    c->spr[287] = 0x80030102u;
    c->msr = MSR_FP | MSR_VEC;
    static const uint32_t vinit[3][4] = {
            {0x3F800000u, 0x80000000u, 0x40000000u, 0x3F000000u}, /* 1.0, -0.0, 2.0, 0.5 */
            {0x40400000u, 0x40800000u, 0xC0000000u, 0x3FC00000u}, /* 3.0, 4.0, -2.0, 1.5 */
            {0x00000000u, 0x00000000u, 0x3F800000u, 0xBF800000u}, /* 0.0, 0.0, 1.0, -1.0 */
    };
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 4; k++)
            wbe32(c->vr[1 + r] + 4 * k, vinit[r][k]);
    }
    c->pc = 0x10000u;
    c->ctr = (mode == 0) ? 50000u : 2000000u;
    write_insns_halt(ram, 0x10000u, vmx_prog, sizeof vmx_prog / sizeof vmx_prog[0]);
    if (mode != 0)
        pt_x64_jit_flush();
    t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (mode == 0) {
        while (!c->halted)
            interp_step(c);
    } else {
        jit_run(c);
    }
    t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dt = (double)(t_end - t_start) / 1e9;
    uint32_t v4w0 = (uint32_t)c->vr[4][0] << 24 | (uint32_t)c->vr[4][1] << 16 |
                    (uint32_t)c->vr[4][2] << 8 | (uint32_t)c->vr[4][3];
    fprintf(stderr, "BENCH vmx-madd [%s]: insns=%llu time=%.4fs mips=%.1f v4[0]=%08x\n",
            mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
            (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6), v4w0);
    if (mode != 0)
        pt_hv_stats();

    /* 6. Mixed libm + FPSCR + VMX float/convert loop mirroring gpu-phalanx / shader-branch-fallback */
    const uint32_t libm_prog[] = {
            insn_a(63, 7, 0, 1, 0, 26, 0),                           /* frsqrte f7, f1 */
            insn_a(59, 8, 7, 0, 7, 25, 0),                           /* fmuls   f8, f7, f7 */
            insn_a(59, 8, 1, 4, 8, 30, 0),                           /* fnmsubs f8, f1, f8, f4 */
            insn_a(59, 7, 7, 0, 8, 25, 0),                           /* fmuls   f7, f7, f8 */
            insn_a(59, 7, 7, 0, 2, 25, 0),                           /* fmuls   f7, f7, f2 */
            insn_a(59, 9, 0, 3, 0, 24, 0),                           /* fres    f9, f3 */
            insn_x(63, 10, 0, 0, 583, 0),                            /* mffs    f10 */
            (63u << 26) | (28u << 21) | (1u << 12) | (134u << 1),    /* mtfsfi  7, 1 (RN=RZ) */
            insn_a(63, 11, 1, 3, 0, 21, 0),                          /* fadd    f11, f1, f3 */
            insn_a(63, 12, 11, 0, 9, 25, 0),                         /* fmul    f12, f11, f9 */
            (63u << 26) | (0xFFu << 17) | (10u << 11) | (711u << 1), /* mtfsf   0xFF, f10 */
            insn_a(59, 13, 11, 2, 0, 21, 0),                         /* fadds   f13, f11, f2 (sets fs_kind) */
            insn_x(63, 14, 0, 13, 15, 0),                            /* fctiwz  f14, f13 */
            insn_a(63, 15, 13, 2, 6, 23, 0),                         /* fsel    f15, f13, f6, f2 */
            insn_a(59, 16, 6, 3, 0, 18, 0),                          /* fdivs   f16, f6, f3 */
            insn_v(10, 4, 1, 0x30A, 0),                              /* vcfux   v10, v1, 4 */
            insn_v(11, 0, 10, 0x2CA, 0),                             /* vrfim   v11, v10 */
            insn_v(12, 11, 3, 0x40A, 0),                             /* vmaxfp  v12, v11, v3 (vs 0.0f) */
            insn_v(13, 0, 12, 0x38A, 0),                             /* vctuxs  v13, v12, 0 */
            insn_va(14, 2, 2, 5, 40),                                /* vmsumshm v14, v2, v2, v5 */
            insn_v(15, 13, 1, 0x380, 0),                             /* vaddsws v15, v13, v1 */
            insn_v(16, 4, 4, 0x208, 0),                              /* vmuleub v16, v4, v4 */
            insn_bc(16, 0, -88, 0, 0),                               /* bdnz -88 */
    };
    memset(ram, 0, 0x40000u);
    memset(c, 0, sizeof *c);
    c->mem = ram;
    c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
    c->npreg = 1;
    c->sys = 1;
    c->spr[287] = 0x80030102u;
    c->msr = MSR_FP | MSR_VEC;
    c->fpr[1] = 2.5;
    c->fpr[2] = 0.5;
    c->fpr[3] = 1.5;
    c->fpr[4] = 3.0;
    c->fpr[6] = 4.0;
    for (int k = 0; k < 4; k++) {
        wbe32(c->vr[1] + 4 * k, (uint32_t)((k + 1) * 1000));
        wbe32(c->vr[3] + 4 * k, 0x00000000u);
        wbe32(c->vr[5] + 4 * k, (uint32_t)((k + 1) * 100));
    }
    for (int k = 0; k < 16; k++) {
        c->vr[2][k] = (uint8_t)(k + 1);
        c->vr[4][k] = (uint8_t)(10u + k);
    }
    c->pc = 0x10000u;
    c->ctr = (mode == 0) ? 20000u : 250000u;
    write_insns_halt(ram, 0x10000u, libm_prog, sizeof libm_prog / sizeof libm_prog[0]);
    if (mode != 0)
        pt_x64_jit_flush();
    t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (mode == 0) {
        while (!c->halted)
            interp_step(c);
    } else {
        jit_run(c);
    }
    t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dt = (double)(t_end - t_start) / 1e9;
    uint64_t f16b = 0;
    memcpy(&f16b, &c->fpr[16], 8);
    fprintf(stderr, "BENCH libm-physics [%s]: insns=%llu time=%.4fs mips=%.1f f16=%016llx v15[0]=%08x\n",
            mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
            (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6),
            (unsigned long long)f16b, (unsigned)(c->vr[15][0] << 24 | c->vr[15][1] << 16 | c->vr[15][2] << 8 | c->vr[15][3]));
    if (mode != 0)
        pt_hv_stats();

    /* 7. Antiochus gpu-phalanx agent-sim: mirrors guest/antiochus/src/panion.c triangle() + sqrtf() + force()
     *    62,464 triangles (512 soldiers * 122 tris/soldier) with PIC bcl $+4, dyld bctr stub, frsqrte+NR sqrtf,
     *    cross product + lighting (fsubs/fmuls/fadds/fdivs/fabs/fcmpu), 3x vertex emit + 9x color convert
     *    (xoris/stw/lfd/fsub/frsp/fmuls/fctiwz/stfd/lwz/stb), plus 120,000 64-bit force() neighbor checks. */
    {
        uint32_t main_pc = 0x10000u, tri_pc = 0x10400u, stub_pc = 0x10800u, sqrt_pc = 0x10900u, force_pc = 0x10A00u;
        uint32_t stack_ea = 0x00200000u, vtx_in_ea = 0x00210000u, vtx_out_ea = 0x00300000u, const_ea = 0x00220000u;
        uint32_t agent_ea = 0x00230000u;
        memset(ram, 0, 0x400000u);
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP | MSR_VEC;
        c->fpscr = 0u; /* starts clean like fresh frame */
        /* Populate 3 input triangle vertices (a, b, c) and RGBA color */
        static const float tri_pts[9] = {0.1f, 0.2f, 0.3f, 0.6f, 0.9f, 0.4f, 0.2f, 0.5f, 1.1f};
        for (int i = 0; i < 9; i++) {
            uint32_t bits;
            memcpy(&bits, &tri_pts[i], 4);
            wbe32(ram + vtx_in_ea + 4 * i, bits);
        }
        ram[vtx_in_ea + 36] = 188; ram[vtx_in_ea + 37] = 137; ram[vtx_in_ea + 38] = 65; ram[vtx_in_ea + 39] = 255;
        /* Constants at const_ea: [0]=0.4f, [4]=0.82f, [8]=0.0f, [12]=1.0f, [16]=0.46f, [20]=0.54f, [24]=0.12f,
         * [32]=double 4503601774854144.0 (0x4330000080000000), [40]=double 0.5, [48]=double 1.5, [56]=sqrt_pc */
        static const float fconsts[7] = {0.4f, 0.82f, 0.0f, 1.0f, 0.46f, 0.54f, 0.12f};
        for (int i = 0; i < 7; i++) {
            uint32_t bits;
            memcpy(&bits, &fconsts[i], 4);
            wbe32(ram + const_ea + 4 * i, bits);
        }
        wbe32(ram + const_ea + 32, 0x43300000u); wbe32(ram + const_ea + 36, 0x80000000u);
        {
            uint64_t b05, b15;
            double d05 = 0.5, d15 = 1.5;
            memcpy(&b05, &d05, 8); memcpy(&b15, &d15, 8);
            wbe32(ram + const_ea + 40, (uint32_t)(b05 >> 32)); wbe32(ram + const_ea + 44, (uint32_t)b05);
            wbe32(ram + const_ea + 48, (uint32_t)(b15 >> 32)); wbe32(ram + const_ea + 52, (uint32_t)b15);
        }
        wbe32(ram + const_ea + 56, sqrt_pc);
        /* Populate 64 synthetic agents for force() */
        for (int i = 0; i < 64; i++) {
            int32_t ax = (i % 8) * 70000 - 240000;
            int32_t az = (i / 8) * 65000 - 200000;
            wbe32(ram + agent_ea + 32 * i + 0, (uint32_t)ax);
            wbe32(ram + agent_ea + 32 * i + 4, (uint32_t)az);
        }

        /* dyld-style stub at stub_pc: mflr r0; bcl 20,31,$+4; mflr r11; mtlr r0; lwz r12, 56(r22); mtctr r12; bctr */
        const uint32_t stub_code[] = {
                insn_mfspr(0, 8),
                insn_bc(20, 31, 4, 0, 1),
                insn_mfspr(11, 8),
                insn_mtspr(8, 0),
                insn_d(32, 12, 22, 56), /* lwz r12, 56(r22) */
                insn_mtspr(9, 12),      /* mtctr r12 */
                insn_xl(20, 0, 528, 0), /* bctr */
        };
        write_insns(ram, stub_pc, stub_code, sizeof stub_code / sizeof stub_code[0]);

        /* sqrtf(f1) at sqrt_pc: frsqrte + 2x double Newton-Raphson + fmul + frsp + blr (matching Libm PPC) */
        const uint32_t sqrt_code[] = {
                insn_d(50, 2, 22, 40),          /* lfd f2, 40(r22) (0.5) */
                insn_d(50, 3, 22, 48),          /* lfd f3, 48(r22) (1.5) */
                insn_a(63, 4, 0, 1, 0, 26, 0),  /* frsqrte f4, f1 */
                insn_a(63, 5, 1, 0, 2, 25, 0),  /* fmul f5, f1, f2 (0.5*x) */
                insn_a(63, 6, 4, 0, 4, 25, 0),  /* fmul f6, f4, f4 */
                insn_a(63, 6, 5, 3, 6, 30, 0),  /* fnmsub f6, f5, f6, f3 (1.5 - 0.5*x*y^2) */
                insn_a(63, 4, 4, 0, 6, 25, 0),  /* fmul f4, f4, f6 */
                insn_a(63, 6, 4, 0, 4, 25, 0),  /* fmul f6, f4, f4 */
                insn_a(63, 6, 5, 3, 6, 30, 0),  /* fnmsub f6, f5, f6, f3 */
                insn_a(63, 4, 4, 0, 6, 25, 0),  /* fmul f4, f4, f6 */
                insn_a(63, 1, 1, 0, 4, 25, 0),  /* fmul f1, f1, f4 */
                insn_x(63, 1, 0, 1, 12, 0),     /* frsp f1, f1 */
                insn_xl(20, 0, 16, 0),          /* blr */
        };
        write_insns(ram, sqrt_pc, sqrt_code, sizeof sqrt_code / sizeof sqrt_code[0]);

        /* triangle() at tri_pc: mirrors _triangle (0x2aa0..0x2d4c) in antiochus-worker */
        uint32_t tri_code[140];
        size_t tn = 0;
        tri_code[tn++] = insn_mfspr(0, 8);               /* mflr r0 */
        tri_code[tn++] = insn_bc(20, 31, 4, 0, 1);       /* bcl 20,31,$+4 (PIC get-pc!) */
        tri_code[tn++] = insn_mfspr(31, 8);              /* mflr r31 */
        tri_code[tn++] = insn_d(36, 0, 1, 8);            /* stw r0, 8(r1) */
        tri_code[tn++] = insn_d(37, 1, 1, -160);         /* stwu r1, -160(r1) */
        tri_code[tn++] = insn_d(48, 10, 5, 0);           /* lfs f10, 0(r5) */
        tri_code[tn++] = insn_d(48, 7, 5, 4);            /* lfs f7, 4(r5) */
        tri_code[tn++] = insn_d(48, 6, 5, 8);            /* lfs f6, 8(r5) */
        tri_code[tn++] = insn_d(48, 9, 6, 0);            /* lfs f9, 0(r6) */
        tri_code[tn++] = insn_d(48, 11, 6, 4);           /* lfs f11, 4(r6) */
        tri_code[tn++] = insn_d(48, 13, 6, 8);           /* lfs f13, 8(r6) */
        tri_code[tn++] = insn_a(59, 9, 9, 10, 0, 20, 0); /* fsubs f9, f9, f10 */
        tri_code[tn++] = insn_d(48, 8, 7, 0);            /* lfs f8, 0(r7) */
        tri_code[tn++] = insn_a(59, 11, 11, 7, 0, 20, 0);/* fsubs f11, f11, f7 */
        tri_code[tn++] = insn_d(48, 12, 7, 4);           /* lfs f12, 4(r7) */
        tri_code[tn++] = insn_a(59, 13, 13, 6, 0, 20, 0);/* fsubs f13, f13, f6 */
        tri_code[tn++] = insn_d(48, 0, 7, 8);            /* lfs f0, 8(r7) */
        tri_code[tn++] = insn_a(59, 8, 8, 10, 0, 20, 0); /* fsubs f8, f8, f10 */
        tri_code[tn++] = insn_a(59, 12, 12, 7, 0, 20, 0);/* fsubs f12, f12, f7 */
        tri_code[tn++] = insn_a(59, 0, 0, 6, 0, 20, 0);  /* fsubs f0, f0, f6 */
        tri_code[tn++] = insn_a(59, 10, 13, 0, 8, 25, 0);/* fmuls f10, f13, f8 */
        tri_code[tn++] = insn_a(59, 13, 13, 0, 12, 25, 0);/* fmuls f13, f13, f12 */
        tri_code[tn++] = insn_a(59, 7, 9, 0, 0, 25, 0);  /* fmuls f7, f9, f0 */
        tri_code[tn++] = insn_a(59, 0, 11, 0, 0, 25, 0); /* fmuls f0, f11, f0 */
        tri_code[tn++] = insn_a(59, 9, 9, 0, 12, 25, 0); /* fmuls f9, f9, f12 */
        tri_code[tn++] = insn_a(59, 29, 10, 7, 0, 20, 0);/* fsubs f29, f10, f7 */
        tri_code[tn++] = insn_a(59, 31, 0, 13, 0, 20, 0);/* fsubs f31, f0, f13 */
        tri_code[tn++] = insn_a(59, 11, 11, 0, 8, 25, 0);/* fmuls f11, f11, f8 */
        tri_code[tn++] = insn_a(59, 13, 29, 0, 29, 25, 0);/* fmuls f13, f29, f29 */
        tri_code[tn++] = insn_a(59, 1, 31, 0, 31, 25, 0);/* fmuls f1, f31, f31 */
        tri_code[tn++] = insn_a(59, 30, 9, 11, 0, 20, 0);/* fsubs f30, f9, f11 */
        tri_code[tn++] = insn_a(59, 1, 1, 13, 0, 21, 0); /* fadds f1, f1, f13 */
        tri_code[tn++] = insn_a(59, 0, 30, 0, 30, 25, 0);/* fmuls f0, f30, f30 */
        tri_code[tn++] = insn_a(59, 1, 1, 0, 0, 21, 0);  /* fadds f1, f1, f0 */
        {
            int32_t bl_disp = (int32_t)(stub_pc - (tri_pc + 4 * (uint32_t)tn));
            tri_code[tn++] = insn_b(bl_disp, 0, 1);      /* bl stub_pc (_sqrtf) */
        }
        /* Lighting computation */
        tri_code[tn++] = insn_d(48, 12, 22, 0);          /* lfs f12, 0(r22) (0.4f) */
        tri_code[tn++] = insn_d(48, 0, 22, 4);           /* lfs f0, 4(r22) (0.82f) */
        tri_code[tn++] = insn_a(59, 11, 31, 0, 12, 25, 0);/* fmuls f11, f31, f12 */
        tri_code[tn++] = insn_d(48, 13, 22, 8);          /* lfs f13, 8(r22) (0.0f) */
        tri_code[tn++] = insn_a(59, 0, 29, 0, 0, 25, 0); /* fmuls f0, f29, f0 */
        tri_code[tn++] = insn_x(63, 28, 1, 13, 0, 0);    /* fcmpu cr7, f1, f13 */
        tri_code[tn++] = insn_a(59, 12, 30, 0, 12, 25, 0);/* fmuls f12, f30, f12 */
        tri_code[tn++] = insn_a(59, 11, 11, 0, 0, 21, 0);/* fadds f11, f11, f0 */
        tri_code[tn++] = insn_a(59, 0, 11, 12, 0, 21, 0);/* fadds f0, f11, f12 */
        tri_code[tn++] = insn_bc(12, 29, 8, 0, 0);       /* bgt cr7, +8 */
        tri_code[tn++] = insn_d(48, 1, 22, 12);          /* lfs f1, 12(r22) (1.0f) */
        tri_code[tn++] = insn_a(59, 13, 0, 1, 0, 18, 0); /* fdivs f13, f0, f1 */
        tri_code[tn++] = insn_d(48, 0, 22, 16);          /* lfs f0, 16(r22) (0.46f) */
        tri_code[tn++] = insn_x(63, 13, 0, 13, 264, 0);  /* fabs f13, f13 */
        tri_code[tn++] = insn_a(59, 13, 13, 0, 0, 25, 0);/* fmuls f13, f13, f0 */
        tri_code[tn++] = insn_d(48, 0, 22, 20);          /* lfs f0, 20(r22) (0.54f) */
        tri_code[tn++] = insn_a(59, 31, 13, 0, 0, 21, 0);/* fadds f31, f13, f0 (light) */
        /* Emit 3 vertices (loop r26 = 0..2), each with 3 color channels (inner loop r2 = 0..2) */
        tri_code[tn++] = insn_d(14, 26, 0, 3);           /* li r26, 3 */
        tri_code[tn++] = insn_d(14, 9, 5, 0);            /* mr r9, r5 (vertex ptr) */
        tri_code[tn++] = insn_d(14, 11, 23, 0);          /* mr r11, r23 (out mesh ptr) */
        tri_code[tn++] = insn_d(15, 24, 0, 0x4330);      /* lis r24, 0x4330 */
        tri_code[tn++] = insn_d(48, 11, 22, 24);         /* lfs f11, 24(r22) (0.12f) */
        tri_code[tn++] = insn_d(50, 10, 22, 32);         /* lfd f10, 32(r22) (2^52 + 2^31) */
        size_t vloop_top = tn;
        tri_code[tn++] = insn_d(48, 13, 9, 0);           /* lfs f13, 0(r9) */
        tri_code[tn++] = insn_d(52, 13, 11, 0);          /* stfs f13, 0(r11) */
        tri_code[tn++] = insn_d(48, 0, 9, 4);            /* lfs f0, 4(r9) */
        tri_code[tn++] = insn_d(52, 0, 11, 4);           /* stfs f0, 4(r11) */
        tri_code[tn++] = insn_d(48, 12, 9, 8);           /* lfs f12, 8(r9) */
        tri_code[tn++] = insn_d(52, 12, 11, 8);          /* stfs f12, 8(r11) */
        tri_code[tn++] = insn_a(59, 13, 13, 0, 11, 25, 0);/* fmuls f13, f13, f11 */
        tri_code[tn++] = insn_d(52, 13, 11, 12);         /* stfs f13, 12(r11) */
        tri_code[tn++] = insn_a(59, 12, 12, 0, 11, 25, 0);/* fmuls f12, f12, f11 */
        tri_code[tn++] = insn_d(52, 12, 11, 16);         /* stfs f12, 16(r11) */
        tri_code[tn++] = insn_d(14, 10, 11, 20);         /* addi r10, r11, 20 */
        tri_code[tn++] = insn_d(14, 2, 0, 0);            /* li r2, 0 */
        size_t cloop_top = tn;
        tri_code[tn++] = insn_x(31, 0, 2, 8, 87, 0);     /* lbzx r0, r2, r8 */
        tri_code[tn++] = insn_d(14, 2, 2, 1);            /* addi r2, r2, 1 */
        tri_code[tn++] = insn_d(36, 24, 1, 72);          /* stw r24, 72(r1) */
        tri_code[tn++] = insn_d(11, 28, 2, 3);           /* cmpwi cr7, r2, 3 */
        tri_code[tn++] = insn_d(27, 0, 0, 0x8000);       /* xoris r0, r0, 0x8000 */
        tri_code[tn++] = insn_d(36, 0, 1, 76);           /* stw r0, 76(r1) */
        tri_code[tn++] = insn_d(50, 0, 1, 72);           /* lfd f0, 72(r1) */
        tri_code[tn++] = insn_a(63, 0, 0, 10, 0, 20, 0); /* fsub f0, f0, f10 */
        tri_code[tn++] = insn_x(63, 0, 0, 0, 12, 0);     /* frsp f0, f0 */
        tri_code[tn++] = insn_a(59, 0, 31, 0, 0, 25, 0); /* fmuls f0, f31, f0 */
        tri_code[tn++] = insn_x(63, 12, 0, 0, 15, 0);    /* fctiwz f12, f0 */
        tri_code[tn++] = insn_d(54, 12, 1, 80);          /* stfd f12, 80(r1) */
        tri_code[tn++] = insn_d(32, 0, 1, 84);           /* lwz r0, 84(r1) */
        tri_code[tn++] = insn_d(38, 0, 10, 0);           /* stb r0, 0(r10) */
        tri_code[tn++] = insn_d(14, 10, 10, 1);          /* addi r10, r10, 1 */
        tri_code[tn] = insn_bc(4, 30, -4 * (int32_t)(tn - cloop_top), 0, 0); tn++; /* bne cr7, cloop_top */
        tri_code[tn++] = insn_d(34, 0, 8, 3);            /* lbz r0, 3(r8) */
        tri_code[tn++] = insn_d(38, 0, 11, 23);          /* stb r0, 23(r11) */
        tri_code[tn++] = insn_d(14, 9, 9, 12);           /* addi r9, r9, 12 */
        tri_code[tn++] = insn_d(14, 11, 11, 24);         /* addi r11, r11, 24 */
        tri_code[tn++] = insn_d(14, 26, 26, -1);         /* addi r26, r26, -1 */
        tri_code[tn++] = insn_d(11, 0, 26, 0);           /* cmpwi cr0, r26, 0 */
        tri_code[tn] = insn_bc(4, 2, -4 * (int32_t)(tn - vloop_top), 0, 0); tn++; /* bne cr0, vloop_top */
        tri_code[tn++] = insn_d(14, 1, 1, 160);          /* addi r1, r1, 160 */
        tri_code[tn++] = insn_d(32, 0, 1, 8);            /* lwz r0, 8(r1) */
        tri_code[tn++] = insn_mtspr(8, 0);               /* mtlr r0 */
        tri_code[tn++] = insn_xl(20, 0, 16, 0);          /* blr */
        write_insns(ram, tri_pc, tri_code, tn);

        /* force() neighbor loop at force_pc: 120,000 64-bit dx/dz distance checks */
        uint32_t force_code[40];
        size_t fn = 0;
        force_code[fn++] = insn_d(14, 14, 0, 0);          /* li r14, 0 (fx lo) */
        force_code[fn++] = insn_d(14, 13, 0, 0);          /* li r13, 0 (fx hi) */
        force_code[fn++] = insn_d(14, 26, 0, 0);          /* li r26, 0 */
        force_code[fn++] = insn_d(24, 26, 26, 0xEA5F);    /* ori r26, r26, 59999 */
        force_code[fn++] = insn_d(14, 18, 0, 0);          /* li r18, 0 (idx) */
        size_t floop = fn;
        force_code[fn++] = insn_rlw(21, 18, 11, 5, 21, 26, 0); /* (idx & 63) << 5 */
        force_code[fn++] = insn_x(31, 3, 21, 11, 23, 0);  /* lwzx r3, r21, r11 */
        force_code[fn++] = insn_x(31, 3, 2, 31, 824, 0);  /* srawi r2, r3, 31 */
        force_code[fn++] = insn_xo(30, 3, 20, 0, 8, 0);   /* subfc r30, r3, r20 */
        force_code[fn++] = insn_xo(29, 2, 19, 0, 136, 0); /* subfe r29, r2, r19 */
        force_code[fn++] = insn_xo(9, 30, 30, 0, 11, 0);  /* mulhwu r9, r30, r30 */
        force_code[fn++] = insn_xo(8, 30, 29, 0, 235, 0); /* mullw r8, r30, r29 */
        force_code[fn++] = insn_xo(0, 8, 9, 0, 266, 0);   /* add r0, r8, r9 */
        force_code[fn++] = insn_xo(9, 0, 8, 0, 266, 0);   /* add r9, r0, r8 */
        force_code[fn++] = insn_xo(14, 14, 30, 0, 10, 0); /* addc r14, r14, r30 */
        force_code[fn++] = insn_xo(13, 13, 29, 0, 138, 0);/* adde r13, r13, r29 */
        force_code[fn++] = insn_d(14, 18, 18, 1);         /* addi r18, r18, 1 */
        force_code[fn] = insn_bc(16, 0, -4 * (int32_t)(fn - floop), 0, 0); fn++; /* bdnz floop */
        force_code[fn++] = insn_xl(20, 0, 16, 0);         /* blr */
        write_insns(ram, force_pc, force_code, fn);

        /* Main harness at main_pc: call tri_pc N_TRI times, then force_pc */
        uint32_t n_tri = (mode == 0) ? 2000u : 62464u;
        uint32_t n_force = (mode == 0) ? 4000u : 120000u;
        uint32_t main_code[16];
        size_t mn = 0;
        size_t mloop = mn;
        main_code[mn] = insn_b((int32_t)(tri_pc - (main_pc + 4 * (uint32_t)mn)), 0, 1); mn++; /* bl tri_pc */
        main_code[mn++] = insn_d(14, 17, 17, -1);                                         /* addi r17, r17, -1 */
        main_code[mn++] = insn_d(11, 0, 17, 0);                                           /* cmpwi cr0, r17, 0 */
        main_code[mn] = insn_bc(4, 2, -4 * (int32_t)(mn - mloop), 0, 0); mn++;            /* bne mloop */
        main_code[mn++] = insn_mtspr(9, 16);                                              /* mtctr r16 */
        main_code[mn] = insn_b((int32_t)(force_pc - (main_pc + 4 * (uint32_t)mn)), 0, 1); mn++; /* bl force_pc */
        write_insns_halt(ram, main_pc, main_code, mn);

        c->gpr[1] = stack_ea;
        c->gpr[5] = vtx_in_ea;
        c->gpr[6] = vtx_in_ea + 12;
        c->gpr[7] = vtx_in_ea + 24;
        c->gpr[8] = vtx_in_ea + 36;
        c->gpr[16] = n_force;
        c->gpr[17] = n_tri;
        c->gpr[19] = 0;
        c->gpr[20] = 10000;
        c->gpr[21] = agent_ea;
        c->gpr[22] = const_ea;
        c->gpr[23] = vtx_out_ea;
        c->pc = main_pc;
        if (mode != 0)
            pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        uint32_t out_c = (uint32_t)ram[vtx_out_ea + 20] << 24 | (uint32_t)ram[vtx_out_ea + 21] << 16 |
                         (uint32_t)ram[vtx_out_ea + 22] << 8 | (uint32_t)ram[vtx_out_ea + 23];
        fprintf(stderr, "BENCH agent-sim [%s]: insns=%llu time=%.4fs mips=%.1f tris=%u out_rgba=%08x fx=%08x\n",
                mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"),
                (unsigned long long)c->icount, dt, (double)c->icount / (dt * 1e6), n_tri, out_c, c->gpr[14]);
        if (mode != 0)
            pt_hv_stats();
    }
    /* 8. panion-sqrt: the sqrtf() panion.c really executes on Leopard - libSystem ___sqrt (0x1c840) through a dyld
     *    bctr stub: PIC bcl, FPSCR save (mffs), 2^-128*2^128 probe, mtfsf 255 clear, the (0.5+ulp)*Inf+tiny probe
     *    (helper exit before Phase 10A), range fcmpu/bf, integer exponent/table seed (host-computed table),
     *    lfs seeds, the 16-op FMA Newton body, mtfsf 255 restore and final fmadd; then frsp/stfs in the caller. */
    {
        uint32_t main_pc = 0x10000u, stub_pc = 0x10800u, sqrt_pc = 0x10900u;
        uint32_t stack_ea = 0x00200000u, const_ea = 0x00220000u, table_ea = 0x00221000u;
        uint32_t in_ea = 0x00240000u, out_ea = 0x00250000u;
        memset(ram, 0, 0x400000u);
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP | MSR_VEC;
        c->fpscr = 0u;
        static const uint64_t sq_consts[6] = {0x7FF0000000000000ull, 0x47F0000000000000ull, 0ull,
                                              0x37F0000000000000ull, 0x3FE0000000000001ull, 0x0700000000000000ull};
        for (int i = 0; i < 6; i++) {
            wbe32(ram + const_ea + 8 * i, (uint32_t)(sq_consts[i] >> 32));
            wbe32(ram + const_ea + 8 * i + 4, (uint32_t)sq_consts[i]);
        }
        wbe32(ram + const_ea + 56, sqrt_pc);
        /* Seed table indexed by (exponent lsb, top 8 mantissa bits): {sqrt, 0.5/sqrt} of the bucket midpoint */
        for (uint32_t i = 0; i < 512u; i++) {
            double m = 1.0 + ((double)(i & 255u) + 0.5) / 256.0;
            if (!(i & 256u))
                m *= 2.0;
            float g = (float)sqrt(m), y = (float)(0.5 / sqrt(m));
            uint32_t gb, yb;
            memcpy(&gb, &g, 4);
            memcpy(&yb, &y, 4);
            wbe32(ram + table_ea + 8 * i, gb);
            wbe32(ram + table_ea + 8 * i + 4, yb);
        }
        float xs[1024];
        for (int i = 0; i < 1024; i++) {
            xs[i] = (float)(0.01 + (double)i * 9.765625 + (double)(i % 7) * 0.013);
            uint32_t xb;
            memcpy(&xb, &xs[i], 4);
            wbe32(ram + in_ea + 4 * i, xb);
        }

        const uint32_t stub_code[] = {
                insn_mfspr(0, 8),
                insn_bc(20, 31, 4, 0, 1),
                insn_mfspr(11, 8),
                insn_mtspr(8, 0),
                insn_d(32, 12, 22, 56), /* lwz r12, 56(r22) */
                insn_mtspr(9, 12),      /* mtctr r12 */
                insn_xl(20, 0, 528, 0), /* bctr */
        };
        write_insns(ram, stub_pc, stub_code, sizeof stub_code / sizeof stub_code[0]);

        uint32_t pic = sqrt_pc + 16u; /* address after bcl */
        uint32_t tdelta = table_ea - pic;
        uint32_t sq[96];
        size_t sn = 0;
        sq[sn++] = insn_mfspr(0, 8);                /* mflr r0 */
        sq[sn++] = insn_d(36, 31, 1, -12);          /* stw r31, -12(r1) */
        sq[sn++] = insn_d(54, 31, 1, -8);           /* stfd f31, -8(r1) */
        sq[sn++] = insn_bc(20, 31, 4, 0, 1);        /* bcl 20,31,$+4 */
        sq[sn++] = insn_mfspr(31, 8);               /* mflr r31 */
        sq[sn++] = insn_d(36, 0, 1, 8);             /* stw r0, 8(r1) */
        sq[sn++] = insn_d(14, 0, 0, 0);             /* li r0, 0 */
        sq[sn++] = insn_d(37, 1, 1, -128);          /* stwu r1, -128(r1) */
        sq[sn++] = insn_d(50, 11, 22, 0);           /* lfd f11, +Inf */
        sq[sn++] = insn_d(36, 0, 1, 76);            /* stw r0, 76(r1) */
        sq[sn++] = insn_d(36, 0, 1, 84);            /* stw r0, 84(r1) */
        sq[sn++] = insn_d(54, 1, 1, 64);            /* stfd f1, 64(r1) */
        sq[sn++] = insn_x(63, 31, 0, 0, 583, 0);    /* mffs f31 */
        sq[sn++] = insn_d(50, 12, 22, 8);           /* lfd f12, 2^128 */
        sq[sn++] = insn_d(50, 0, 22, 16);           /* lfd f0, 0.0 */
        sq[sn++] = insn_d(50, 13, 22, 24);          /* lfd f13, 2^-128 */
        sq[sn++] = insn_a(63, 13, 13, 0, 12, 29, 0);/* fmadd f13, f13, f12, f0 */
        sq[sn++] = (63u << 26) | (0xFFu << 17) | (0u << 11) | (711u << 1); /* mtfsf 255, f0 */
        sq[sn++] = insn_d(50, 9, 22, 32);           /* lfd f9, 0.5+ulp */
        sq[sn++] = insn_d(50, 0, 22, 40);           /* lfd f0, tiny */
        sq[sn++] = insn_a(63, 0, 9, 0, 11, 29, 0);  /* fmadd f0, f9, f11, f0 (the +Inf probe) */
        sq[sn++] = insn_d(50, 0, 22, 24);           /* lfd f0, 2^-128 */
        sq[sn++] = insn_x(63, 7u << 2, 1, 0, 0, 0); /* fcmpu cr7, f1, f0 */
        size_t bf1 = sn++;                          /* bf 29, out */
        sq[sn++] = insn_x(63, 7u << 2, 1, 12, 0, 0);/* fcmpu cr7, f1, f12 */
        size_t bf2 = sn++;                          /* bf 28, out */
        sq[sn++] = insn_d(32, 3, 1, 64);            /* lwz r3, 64(r1) (high word of x) */
        sq[sn++] = insn_rlw(21, 3, 4, 23, 20, 28, 0);/* rlwinm r4, r3, 23, 20, 28: ((hi >> 12) & 0x1ff) << 3 */
        sq[sn++] = insn_rlw(21, 3, 5, 12, 21, 31, 0);/* rlwinm r5, r3, 12, 21, 31: biased exponent */
        sq[sn++] = insn_d(14, 5, 5, -1023);         /* addi r5, r5, -1023 */
        sq[sn++] = insn_x(31, 5, 5, 1, 824, 0);     /* srawi r5, r5, 1 */
        sq[sn++] = insn_rlw(21, 5, 5, 23, 0, 8, 0); /* slwi r5, r5, 23 */
        sq[sn++] = insn_d(15, 7, 31, (int16_t)((tdelta + 0x8000u) >> 16)); /* addis r7, r31, ha(table) */
        sq[sn++] = insn_d(14, 7, 7, (int16_t)(tdelta & 0xFFFFu));          /* addi r7, r7, lo(table) */
        sq[sn++] = insn_x(31, 6, 7, 4, 23, 0);      /* lwzx r6, r7, r4 */
        sq[sn++] = insn_xo(6, 6, 5, 0, 266, 0);     /* add r6, r6, r5 */
        sq[sn++] = insn_d(36, 6, 1, 56);            /* stw r6, 56(r1) */
        sq[sn++] = insn_d(14, 4, 4, 4);             /* addi r4, r4, 4 */
        sq[sn++] = insn_x(31, 6, 7, 4, 23, 0);      /* lwzx r6, r7, r4 */
        sq[sn++] = insn_xo(6, 5, 6, 0, 40, 0);      /* subf r6, r5, r6 */
        sq[sn++] = insn_d(36, 6, 1, 60);            /* stw r6, 60(r1) */
        sq[sn++] = insn_d(48, 11, 1, 56);           /* lfs f11, 56(r1) */
        sq[sn++] = insn_d(48, 0, 1, 60);            /* lfs f0, 60(r1) */
        static const uint8_t nb[16][5] = {
                {12, 11, 1, 11, 30}, {12, 0, 11, 12, 29}, {13, 0, 9, 12, 30}, {11, 12, 1, 12, 30},
                {10, 0, 0, 0, 21},   {13, 13, 0, 10, 29}, {11, 13, 12, 11, 29}, {10, 13, 13, 0, 21},
                {0, 13, 9, 11, 30},  {12, 11, 1, 11, 30}, {0, 0, 13, 10, 29}, {12, 0, 11, 12, 29},
                {13, 0, 0, 0, 21},   {10, 0, 9, 12, 30},  {11, 12, 1, 12, 30}, {10, 10, 0, 13, 29},
        };
        for (int i = 0; i < 16; i++)
            sq[sn++] = insn_a(63, nb[i][0], nb[i][1], nb[i][2], nb[i][3], nb[i][4], 0);
        sq[sn++] = (63u << 26) | (0xFFu << 17) | (31u << 11) | (711u << 1); /* mtfsf 255, f31 */
        sq[sn++] = insn_a(63, 1, 10, 12, 11, 29, 0);/* fmadd f1, f10, f11, f12 */
        size_t ret = sn;
        sq[sn++] = insn_d(14, 1, 1, 128);           /* addi r1, r1, 128 */
        sq[sn++] = insn_d(32, 0, 1, 8);             /* lwz r0, 8(r1) */
        sq[sn++] = insn_mtspr(8, 0);                /* mtlr r0 */
        sq[sn++] = insn_d(32, 31, 1, -12);          /* lwz r31, -12(r1) */
        sq[sn++] = insn_d(50, 31, 1, -8);           /* lfd f31, -8(r1) */
        sq[sn++] = insn_xl(20, 0, 16, 0);           /* blr */
        size_t out = sn;
        sq[sn++] = (63u << 26) | (0xFFu << 17) | (31u << 11) | (711u << 1); /* mtfsf 255, f31 */
        sq[sn] = insn_b(-4 * (int32_t)(sn - ret), 0, 0); sn++;             /* b ret */
        sq[bf1] = insn_bc(4, 29, 4 * (int32_t)(out - bf1), 0, 0);
        sq[bf2] = insn_bc(4, 28, 4 * (int32_t)(out - bf2), 0, 0);
        write_insns(ram, sqrt_pc, sq, sn);

        uint32_t n_calls = (mode == 0) ? 2000u : 62600u;
        uint32_t main_code[16];
        size_t mn = 0;
        size_t mloop = mn;
        main_code[mn++] = insn_x(31, 1, 24, 18, 535, 0);                                      /* lfsx f1, r24, r18 */
        main_code[mn] = insn_b((int32_t)(stub_pc - (main_pc + 4 * (uint32_t)mn)), 0, 1); mn++; /* bl sqrtf stub */
        main_code[mn++] = insn_x(63, 1, 0, 1, 12, 0);                                         /* frsp f1, f1 */
        main_code[mn++] = insn_x(31, 1, 23, 18, 663, 0);                                      /* stfsx f1, r23, r18 */
        main_code[mn++] = insn_d(14, 18, 18, 4);                                              /* addi r18, r18, 4 */
        main_code[mn++] = insn_rlw(21, 18, 18, 0, 20, 29, 0);                                 /* r18 &= 0xffc */
        main_code[mn++] = insn_d(14, 17, 17, -1);                                             /* addi r17, r17, -1 */
        main_code[mn++] = insn_d(11, 0, 17, 0);                                               /* cmpwi r17, 0 */
        main_code[mn] = insn_bc(4, 2, -4 * (int32_t)(mn - mloop), 0, 0); mn++;                /* bne loop */
        write_insns_halt(ram, main_pc, main_code, mn);

        c->gpr[1] = stack_ea;
        c->gpr[17] = n_calls;
        c->gpr[18] = 0;
        c->gpr[22] = const_ea;
        c->gpr[23] = out_ea;
        c->gpr[24] = in_ea;
        c->pc = main_pc;
        if (mode != 0)
            pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        uint64_t h = 1469598103934665603ull;
        unsigned bad = 0;
        for (int i = 0; i < 1024; i++) {
            uint32_t ob = be32(ram + out_ea + 4 * i), rb;
            float r = sqrtf(xs[i]);
            memcpy(&rb, &r, 4);
            bad += (ob != rb);
            h = (h ^ ob) * 1099511628211ull;
        }
        fprintf(stderr,
                "BENCH panion-sqrt [%s]: insns=%llu time=%.4fs mips=%.1f calls=%u us/call=%.3f hash=%016llx "
                "sqrtf_mismatch=%u fpscr=%08x\n",
                mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"), (unsigned long long)c->icount, dt,
                (double)c->icount / (dt * 1e6), n_calls, dt * 1e6 / (double)n_calls, (unsigned long long)h, bad,
                c->fpscr);
        if (mode != 0)
            pt_hv_stats();
    }
    /* 9. vmx-p10a: the top "VMX interpreter" xo of the live Antiochus session (vmsummbm, vslb/vrlb with per-lane
     *    counts, vsrw, vpkpx) and a vrefp + vnmsubfp/vmaddfp Newton vec_div over a zero lane (Inf intermediates). */
    {
        uint32_t main_pc = 0x10000u;
        memset(ram, 0, 0x100000u);
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP | MSR_VEC;
        static const uint32_t vinit[9][4] = {
                {0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u}, /* v0: 1.0 */
                {0x00017F80u, 0x81FEFF55u, 0xAA33CC0Fu, 0xF096695Au}, /* v1 */
                {0xFF80017Fu, 0x7F7F7F7Fu, 0x80808080u, 0x02FD7E81u}, /* v2 */
                {0x7FFFFFFFu, 0x80000000u, 0x00001234u, 0x12345678u}, /* v3 */
                {0x01020304u, 0x05060701u, 0x02030405u, 0x06070102u}, /* v4: per-lane byte counts */
                {0x00000000u, 0x40000000u, 0x3F000000u, 0x41200000u}, /* v5: 0, 2, 0.5, 10 */
                {0x00000001u, 0x00000007u, 0x0000000Du, 0x00000013u}, /* v6: per-lane word counts */
                {0x01FFFFFFu, 0x00808080u, 0xFF123456u, 0x80000000u}, /* v7: pixels */
                {0x7F7F7F7Fu, 0x00F8F8F8u, 0x01070707u, 0xFEDCBA98u}, /* v8: pixels */
        };
        for (int r = 0; r < 9; r++)
            for (int l = 0; l < 4; l++)
                wbe32(c->vr[r] + 4 * l, vinit[r][l]);
        uint32_t n_iter = (mode == 0) ? 4000u : 100000u;
        uint32_t vc[24];
        size_t vn = 0;
        vc[vn++] = insn_mtspr(9, 16);              /* mtctr r16 */
        size_t vloop = vn;
        vc[vn++] = insn_va(10, 1, 2, 3, 37);       /* vmsummbm v10, v1, v2, v3 */
        vc[vn++] = insn_v(11, 1, 4, 0x104, 0);     /* vslb v11, v1, v4 */
        vc[vn++] = insn_v(12, 1, 4, 0x004, 0);     /* vrlb v12, v1, v4 */
        vc[vn++] = insn_v(13, 10, 6, 0x284, 0);    /* vsrw v13, v10, v6 */
        vc[vn++] = insn_v(14, 7, 8, 0x30E, 0);     /* vpkpx v14, v7, v8 */
        vc[vn++] = insn_v(15, 0, 5, 0x10A, 0);     /* vrefp v15, v5 (1/0 = +Inf lane) */
        vc[vn++] = insn_va(16, 15, 5, 0, 47);      /* vnmsubfp v16, v15, v5, v0: 1 - y*b (Inf*0) */
        vc[vn++] = insn_va(17, 16, 15, 15, 46);    /* vmaddfp v17, v16, v15, v15: y + y*e */
        vc[vn++] = insn_va(18, 17, 5, 0, 47);      /* vnmsubfp v18, v17, v5, v0 */
        vc[vn++] = insn_va(19, 18, 17, 17, 46);    /* vmaddfp v19, v18, v17, v17 */
        vc[vn++] = insn_v(3, 3, 13, 0x080, 0);     /* vadduwm v3, v3, v13 (carry the chain) */
        vc[vn++] = insn_v(1, 1, 12, 0x4C4, 0);     /* vxor v1, v1, v12 */
        vc[vn] = insn_bc(16, 0, -4 * (int32_t)(vn - vloop), 0, 0); vn++; /* bdnz */
        write_insns_halt(ram, main_pc, vc, vn);
        c->gpr[16] = n_iter;
        c->pc = main_pc;
        if (mode != 0)
            pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        fprintf(stderr,
                "BENCH vmx-p10a [%s]: insns=%llu time=%.4fs mips=%.1f iters=%u ns/iter=%.1f v19=%08x%08x v3=%08x v1=%08x\n",
                mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"), (unsigned long long)c->icount, dt,
                (double)c->icount / (dt * 1e6), n_iter, dt * 1e9 / (double)n_iter, be32(c->vr[19]),
                be32(c->vr[19] + 4), be32(c->vr[3] + 12), be32(c->vr[1] + 12));
        if (mode != 0)
            pt_hv_stats();
    }
    {
        /* 11. Virtual dispatch / ObjC-style bctrl vtable benchmark (256 targets across colliding L1/L2 sets) */
        enum { NTGT = 256, TABLE_PA = 0x20000u, STUB_BASE = 0x40000u, STRIDE = 0x4000u };
        uint32_t iters = (mode == 0) ? 50000u : 500000u;
        uint32_t vt_prog[] = {
                insn_d(14, 3, 0, 0),
                insn_d(14, 4, 0, 0),
                insn_d(15, 5, 0, TABLE_PA >> 16),
                insn_d(14, 6, 0, 0),
                insn_d(15, 7, 0, (int32_t)(iters >> 16)),
                insn_d(24, 7, 7, (int32_t)(iters & 0xFFFFu)),
                /* loop @ +24: */
                insn_rlw(21, 6, 8, 2, 22, 29, 0), /* (idx & 255) * 4 */
                insn_x(31, 9, 5, 8, 23, 0),       /* lwzx r9, r5, r8 */
                insn_mtspr(9, 9),                 /* mtctr r9 */
                insn_xl(20, 0, 528, 1),           /* bctrl */
                insn_d(14, 6, 6, 1),
                insn_d(14, 7, 7, -1),
                insn_d(11, 0, 7, 0),
                insn_bc(4, 2, -28, 0, 0),
        };
        memset(ram, 0, BENCH_RAM);
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP;
        c->pc = 0x10000u;
        write_insns_halt(ram, 0x10000u, vt_prog, sizeof vt_prog / sizeof vt_prog[0]);
        for (uint32_t k = 0; k < NTGT; k++) {
            uint32_t addr = STUB_BASE + k * STRIDE;
            wbe32(ram + TABLE_PA + 4 * k, addr);
            wbe32(ram + addr + 0, insn_d(14, 3, 3, (int32_t)(k + 1)));
            wbe32(ram + addr + 4, insn_x(31, 4, 4, 3, 316, 0));
            wbe32(ram + addr + 8, insn_xl(20, 0, 16, 0));
        }
        pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        fprintf(stderr, "BENCH bctr-vtable [%s]: insns=%llu time=%.4fs mips=%.1f r3=%08x r4=%08x\n",
                mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"), (unsigned long long)c->icount, dt,
                (double)c->icount / (dt * 1e6), c->gpr[3], c->gpr[4]);
        if (mode != 0)
            pt_hv_stats();
    }
    {
        /* 12. Phase 13 Quartz/CoreGraphics hot loop: vsl + vsr + double-operand fmadds/fadds + fctiwz + fcmpu(QNaN) */
        uint32_t iters = (mode == 0) ? 20000u : 200000u;
        uint32_t q_prog[] = {
                insn_v(3, 1, 2, 0x1c4, 0),       /* vsl v3, v1, v2 */
                insn_v(1, 3, 2, 0x2c4, 0),       /* vsr v1, v3, v2 */
                insn_a(59, 4, 1, 3, 2, 29, 0),   /* fmadds f4, f1, f2, f3 (double operands!) */
                insn_a(59, 5, 4, 2, 0, 21, 0),   /* fadds f5, f4, f2 */
                insn_x(63, 6, 0, 5, 12, 0),      /* frsp f6, f5 */
                insn_x(63, 7, 0, 8, 15, 0),      /* fctiwz f7, f8 (overflow saturate) */
                insn_x(63, 0, 9, 5, 0, 0),       /* fcmpu cr0, f9(QNaN), f5 */
                insn_bc(16, 0, -28, 0, 0),       /* bdnz -28 */
        };
        memset(ram, 0, BENCH_RAM);
        memset(c, 0, sizeof *c);
        c->mem = ram;
        c->preg[0] = (PRegion){0, BENCH_RAM, ram, 0};
        c->npreg = 1;
        c->sys = 1;
        c->spr[287] = 0x80030102u;
        c->msr = MSR_FP | MSR_VEC;
        c->pc = 0x10000u;
        c->ctr = iters;
        uint64_t b1 = 0x3FB999999999999AULL, b2 = 0x3FD5555555555555ULL, b3 = 0x400921FB54442D18ULL;
        uint64_t b8 = 0x4620000000000000ULL, b9 = 0x7FF8000000000001ULL;
        memcpy(&c->fpr[1], &b1, 8);
        memcpy(&c->fpr[2], &b2, 8);
        memcpy(&c->fpr[3], &b3, 8);
        memcpy(&c->fpr[8], &b8, 8);
        memcpy(&c->fpr[9], &b9, 8);
        for (int i = 0; i < 16; i++)
            c->vr[1][i] = (uint8_t)(0xA0 + i);
        c->vr[2][15] = 3;
        write_insns_halt(ram, 0x10000u, q_prog, sizeof q_prog / sizeof q_prog[0]);
        pt_x64_jit_flush();
        t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (mode == 0) {
            while (!c->halted)
                interp_step(c);
        } else {
            jit_run(c);
        }
        t_end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        dt = (double)(t_end - t_start) / 1e9;
        uint64_t f4b = 0;
        memcpy(&f4b, &c->fpr[4], 8);
        fprintf(stderr, "BENCH p13-quartz-hot [%s]: insns=%llu time=%.4fs mips=%.1f f4=%016llx v1[0]=%02x\n",
                mode == 0 ? "interp" : (mode == 1 ? "no-hvf" : "hvf"), (unsigned long long)c->icount, dt,
                (double)c->icount / (dt * 1e6), (unsigned long long)f4b, c->vr[1][0]);
        if (mode != 0)
            pt_hv_stats();
    }
    munmap(ram, BENCH_RAM);
}

static int g_p10_is_7447a;
static uint32_t g_p10_fpscr;

static void setup_ptolemy_1_0(CPU *c, uint8_t *ram) {
    c->msr = MSR_FP | MSR_VEC;
    c->spr[287] = g_p10_is_7447a ? 0x80030101u : 0x80010303u;
    c->fpscr = g_p10_fpscr;
    c->gpr[3] = 0x20000u;
    c->gpr[4] = 0xE000AB00u; /* SO=1, OV=1, CA=1, XER[16:23]=0xAB, BC=0 */
    c->gpr[5] = 0x6000CD05u; /* SO=0, OV=1, CA=1, XER[16:23]=0xCD, BC=5 */
    c->gpr[6] = 0u;
    c->gpr[7] = 0x11223344u;
    c->gpr[8] = 0x55667788u;
    c->gpr[10] = 0x20040u;
    for (int i = 0; i < 64; i++)
        ram[0x20000u + i] = (uint8_t)(0x90 + i);
    for (int i = 0; i < 64; i++)
        ram[0x20040u + i] = 0xAAu;
    uint64_t fvals[10] = {
            UINT64_C(0x8000000000000000), /* f0 = -0.0 */
            UINT64_C(0xBFD0000000000000), /* f1 = -0.25 */
            UINT64_C(0x3FD0000000000000), /* f2 = +0.25 */
            UINT64_C(0x1F456789ABCDE000), /* f3 = e=500 (<874) positive */
            UINT64_C(0x8000000012345678), /* f4 = e=0 (<874) negative subnormal */
            UINT64_C(0x4008000000000000), /* f5 = 3.0 (inexact reciprocal/rsqrt) */
            UINT64_C(0xC01C000000000000), /* f6 = -7.0 */
            UINT64_C(0x0000000000000000), /* f7 = +0.0 */
            UINT64_C(0x7FF0000000000000), /* f8 = +Inf */
            UINT64_C(0x7FF0000000000001), /* f9 = SNaN */
    };
    for (int i = 0; i < 10; i++)
        memcpy(&c->fpr[i], &fvals[i], 8);
    uint64_t f10 = UINT64_C(0xFFF80000FFFFFFFF); /* for mtfsf 0xFF */
    memcpy(&c->fpr[10], &f10, 8);
}

static void test_ptolemy_1_0_parity(void) {
    /* 1. 7447A vs 7455: XER[16:23] + lswx/stswx & 127 + FPSCR bit 20 + dbl2sgl e<874 + fctiw -0 + 0*Inf+SNaN */
    for (int is47 = 0; is47 <= 1; is47++) {
        g_p10_is_7447a = is47;
        g_p10_fpscr = 0u;
        const uint32_t prog[] = {
                insn_x(31, 4, 1, 0, 467, 0),    /* mtxer r4 (0xE000AB00: BC=0, bits[16:23]=0xAB) */
                insn_x(31, 11, 1, 0, 339, 0),   /* mfxer r11 */
                insn_x(31, 12, 0, 3, 533, 0),   /* lswx r12, 0, r3 -> BC=0 must load 0 bytes! */
                insn_x(31, 7, 0, 10, 661, 0),   /* stswx r7, 0, r10 -> BC=0 must store 0 bytes! */
                insn_x(31, 5, 1, 0, 467, 0),    /* mtxer r5 (0x6000CD05: BC=5, bits[16:23]=0xCD) */
                insn_x(31, 13, 1, 0, 339, 0),   /* mfxer r13 */
                insn_x(31, 14, 0, 3, 533, 0),   /* lswx r14, 0, r3 -> loads 5 bytes into r14, r15 */
                insn_x(31, 7, 0, 10, 661, 0),   /* stswx r7, 0, r10 -> stores 5 bytes to [r10] */
                /* FPSCR bit 20 (0x800) reserved on 7447A */
                (63u << 26) | (0xFFu << 17) | (10u << 11) | (711u << 1), /* mtfsf 0xFF, f10 */
                insn_x(63, 20, 0, 0, 38, 0),                             /* mtfsb1 20 (bit 0x800) */
                (63u << 26) | (20u << 21) | (0xFu << 12) | (134u << 1),  /* mtfsfi 5, 0xF */
                insn_x(63, 20, 0, 0, 583, 0),                            /* mffs f20 */
                /* Reset FPSCR to 0 before FP arithmetic checks */
                (63u << 26) | (0xFFu << 17) | (7u << 11) | (711u << 1),  /* mtfsf 0xFF, f7 (0.0) */
                /* stfs (dbl2sgl) for e < 874 (e=500 and e=0 subnormal) */
                insn_d(52, 3, 10, 16),          /* stfs f3, 16(r10) */
                insn_d(52, 4, 10, 20),          /* stfs f4, 20(r10) */
                insn_d(32, 16, 10, 16),         /* lwz r16, 16(r10) */
                insn_d(32, 17, 10, 20),         /* lwz r17, 20(r10) */
                /* fctiw / fctiwz negative input rounded to 0 */
                insn_x(63, 21, 0, 0, 14, 0),    /* fctiw f21, f0 (-0.0) */
                insn_x(63, 22, 0, 1, 14, 0),    /* fctiw f22, f1 (-0.25 -> 0) */
                insn_x(63, 23, 0, 1, 15, 0),    /* fctiwz f23, f1 (-0.25 -> 0) */
                insn_x(63, 24, 0, 2, 15, 0),    /* fctiwz f24, f2 (+0.25 -> 0) */
                /* Book I 4.4: 0 * Inf + SNaN sets VXSNAN | VXIMZ */
                insn_a(63, 25, 7, 9, 8, 29, 0), /* fmadd f25, f7(0), f8(Inf), f9(SNaN) */
                insn_x(63, 26, 0, 0, 583, 0),   /* mffs f26 */
        };
        char lbl[48];
        snprintf(lbl, sizeof lbl, "p10_7447a_%d_core", is47);
        run_diff(lbl, prog, sizeof prog / sizeof prog[0], setup_ptolemy_1_0, 1);

        /* 2. fres / frsqrte regular estimate sticky flags across all 4 rounding modes */
        for (int rn = 0; rn < 4; rn++) {
            g_p10_fpscr = (uint32_t)rn;
            const uint32_t est_prog[] = {
                    insn_a(59, 27, 0, 5, 0, 24, 0),  /* fres f27, f5 (3.0) */
                    insn_x(63, 28, 0, 0, 583, 0),    /* mffs f28 */
                    insn_a(59, 29, 0, 6, 0, 24, 1),  /* fres. f29, f6 (-7.0) */
                    insn_a(63, 30, 0, 5, 0, 26, 1),  /* frsqrte. f30, f5 (3.0) */
                    insn_x(63, 31, 0, 0, 583, 0),    /* mffs f31 */
            };
            snprintf(lbl, sizeof lbl, "p10_7447a_%d_fres_frsqrte_rn%d", is47, rn);
            run_diff(lbl, est_prog, sizeof est_prog / sizeof est_prog[0], setup_ptolemy_1_0, 1);
        }
    }
    /* 3. Combined CTR+CR bclr (bdnzlr eq / ne) */
    g_p10_is_7447a = 1;
    g_p10_fpscr = 0u;
    const uint32_t bclr_prog[] = {
            insn_d(14, 3, 0, 0),                       /* li r3, 0 */
            insn_d(14, 4, 0, 5),                       /* li r4, 5 */
            insn_x(31, 4, 9, 0, 467, 0),               /* mtctr r4 */
            (18u << 26) | (12u) | 1u,                  /* bl +12 -> target at +12, LR = +4 */
            insn_d(14, 5, 0, 99),                      /* li r5, 99 (reached after bclr!) */
            (18u << 26) | (20u),                       /* b +20 (skip to halt) */
            /* target (+24): loop incrementing r3 until r3==3 or CTR==0 via bclr BO=8 (dec CTR, !=0 AND CR bit=0) */
            insn_d(14, 3, 3, 1),                       /* addi r3, r3, 1 */
            insn_d(11, 0, 3, 3),                       /* cmpwi cr0, r3, 3 */
            (19u << 26) | (0u << 21) | (2u << 16) | (16u << 1), /* bdnzlr- cr0, eq (BO=0: dec CTR, !=0 && eq==0 -> return!) */
            insn_d(14, 6, 0, 77),                      /* li r6, 77 */
    };
    run_diff("p10_bclr_ctr_cr", bclr_prog, sizeof bclr_prog / sizeof bclr_prog[0], setup_ptolemy_1_0, 1);
    printf("  [PASS] test_ptolemy_1_0_parity\n");
}

static void setup_fp_cold_xx(CPU *c, uint8_t *ram) {
    setup_ptolemy_1_0(c, ram);
    static const uint64_t vals[8] = {
            UINT64_C(0x3FF0000000000000), /* f11 = 1.0 */
            UINT64_C(0x4000000000000000), /* f12 = 2.0 */
            UINT64_C(0x3FD5555555555555), /* f13 = 1/3 (double) */
            UINT64_C(0x400921FB54442D18), /* f14 = pi */
            UINT64_C(0x8000000000000000), /* f15 = -0.0 */
            UINT64_C(0x0000000000000000), /* f16 = +0.0 */
            UINT64_C(0xFFF0000000000000), /* f17 = -Inf */
            UINT64_C(0x7FF8000000000001), /* f18 = QNaN */
    };
    for (int i = 0; i < 8; i++)
        memcpy(&c->fpr[11 + i], &vals[i], 8);
}

static void test_fp_arith_cold_and_lookahead(void) {
    for (int rn = 0; rn < 4; rn++) {
        for (int xx = 0; xx <= 1; xx++) {
            g_p10_is_7447a = 1;
            g_p10_fpscr = (uint32_t)(rn | (xx ? 0x82000000u : 0u));
            const uint32_t prog[] = {
                    /* Chain with pure integer ALU + fneg/fabs/fnabs lookahead between FP ops */
                    insn_a(63, 19, 11, 12, 0, 21, 0),  /* fadd f19, f11(1.0), f12(2.0) -> exact */
                    insn_d(14, 20, 3, 4),              /* addi r20, r3, 4 */
                    insn_x(63, 20, 0, 19, 40, 0),      /* fneg f20, f19 */
                    insn_a(63, 21, 20, 13, 14, 30, 0), /* fnmsub f21, f20, f14, f13 (XX=0->1, neg) */
                    insn_d(14, 21, 20, 8),             /* addi r21, r20, 8 */
                    insn_x(63, 22, 0, 21, 264, 1),     /* fabs. f22, f21 */
                    insn_a(59, 23, 11, 12, 13, 28, 0), /* fmsubs f23, f11, f13, f12 (sgl with dbl f13) */
                    insn_x(63, 24, 0, 22, 136, 0),     /* fnabs f24, f22 */
                    insn_a(63, 25, 11, 12, 0, 18, 0),  /* fdiv f25, f11, f12 (exact 0.5) */
                    insn_x(63, 26, 0, 11, 26, 0),      /* frsqrte f26, f11 (7447A no-MXCSR path) */
                    insn_a(59, 27, 0, 12, 0, 24, 0),   /* fress f27, f12 */
                    insn_a(63, 28, 15, 16, 0, 25, 0),  /* fmul f28, -0.0, +0.0 */
                    insn_d(14, 22, 21, 12),            /* addi r22, r21, 12 */
                    insn_x(63, 29, 0, 24, 15, 0),      /* fctiwz f29, f24 (lookahead fctiw path) */
                    insn_a(63, 30, 17, 11, 0, 21, 0),  /* fadd f30, -Inf, 1.0 */
                    insn_x(63, 31, 0, 0, 583, 0),      /* mffs f31 */
            };
            char lbl[48];
            snprintf(lbl, sizeof lbl, "fp_cold_rn%d_xx%d", rn, xx);
            run_diff(lbl, prog, sizeof prog / sizeof prog[0], setup_fp_cold_xx, 1);
        }
    }
    printf("  [PASS] test_fp_arith_cold_and_lookahead\n");
}

int main(int argc, char **argv) {
    int bench_mode = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--hvf"))
            g_use_hvf = 1;
        else if (!strcmp(argv[i], "--bench"))
            bench_mode = 3;
        else if (!strcmp(argv[i], "--bench-interp"))
            bench_mode = 0;
        else if (!strcmp(argv[i], "--bench-no-hvf"))
            bench_mode = 1;
        else if (!strcmp(argv[i], "--bench-hvf"))
            bench_mode = 2;
    }
    if (bench_mode == 3) {
        const char *flags[2] = {"--bench-no-hvf", "--bench-hvf"};
        for (int b = 0; b < 2; b++) {
            pid_t pid = fork();
            assert(pid >= 0);
            if (pid == 0) {
                char *const av[] = {argv[0], (char *)(uintptr_t)flags[b], NULL};
                execv(argv[0], av);
                _exit(127);
            }
            int st = 0;
            assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        }
        return 0;
    }
    if (bench_mode >= 0) {
        run_bench_mode(bench_mode);
        return 0;
    }
    pt_hv_set_disabled(!g_use_hvf);
    g_dut = pt_hv_init(1);
    if (g_use_hvf)
        assert(pt_x64_hvf_active() == 1);
    g_ref = calloc(1, sizeof *g_ref);
    g_ref_ram = alloc_ram();
    g_dut_ram = alloc_ram();
    if (g_use_hvf)
        pt_hv_map(g_dut_ram, 0, RAM_BYTES, 0);

    printf("x86_64-jit-diff: starting (%s, PT_MAXBLK=%s, PT_NOLINK=%s)...\n",
           g_use_hvf ? "HVF" : "userspace",
           getenv("PT_MAXBLK") ? getenv("PT_MAXBLK") : "default",
           getenv("PT_NOLINK") ? getenv("PT_NOLINK") : "0");
    test_integer_alu();
    test_carry_ops_and_64bit_neg();
    test_cr_spr_branch();
    test_mem_and_mmu();
    test_protected_vram_coherency();
    test_mmio_ept();
    test_smc_icbi_tlbie();
    test_tlbie_diff();
    test_scalar_fp();
    test_exceptions_and_fallbacks();
    test_new_jit_opcodes();
    test_phase6_fastpaths();
    test_vmx_suites();
    test_phase7a_suites();
    test_phase7b_suites();
    test_phase7d_suites();
    test_phase8a_fp_fma();
    test_phase8c_libm_vmx();
    test_phase9_agent_fp_vmx();
    test_phase10a_real_panion();
    test_vmx_random_stress();
    test_random_stress();
    test_phase10b_codegen();
    test_phase10c_hvf_tlb();
    test_shadow_pool();
    test_phase11a_vex3();
    test_phase11b_ras();
    test_phase11c_pf_prefetch();
    test_phase12_mtmsr_and_l2();
    test_phase13_vmx_fp_mtdbat();
    test_ptolemy_1_0_parity();
    test_fp_arith_cold_and_lookahead();
    printf("x86_64-jit-diff (%s): ALL PASSED\n", g_use_hvf ? "HVF" : "userspace");
    return 0;
}
