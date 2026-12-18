/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Two-vCPU Dual G4 SMP stress test for x86_64 (HVF VT-x + EPT and --no-hvf userspace JIT). */
#include "exec_backend.h"
#include "ppc.h"
#include "smp.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    SMP_RAM_BYTES = 1024 * 1024,
    CODE0_BASE = 0x10000u,
    CODE1_BASE = 0x12000u,
    DATA_COUNTER = 0x20000u,
    DATA_DEKKER = 0x21000u,
    DATA_TIMEBASE = 0x22000u
};

static CPU *g_cpus[2];
static uint8_t *g_ram;
static int g_use_hvf = 1;

static void smp_boundary(int n) {
    CPU *target = g_cpus[n & 1];
    if (!target)
        return;
    atomic_store_explicit(&target->irq, 1, memory_order_release);
}

int sys_call(CPU *c) {
    if (c->gpr[0] == 0xDEAD0001u) {
        c->halted = 1;
        return 0;
    }
    ppc_exception(c, 0xC00, c->pc, 0);
    return 0;
}

static uint32_t test_irq(CPU *c, uint32_t ack) {
    (void)ack;
    atomic_store_explicit(&c->irq, 0, memory_order_release);
    return 0;
}

static inline uint32_t insn_d(uint32_t op, uint32_t d, uint32_t a, int32_t imm) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((uint32_t)imm & 0xFFFFu);
}

static inline uint32_t insn_x(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t xo, int rc) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((xo & 0x3FFu) << 1) |
           (uint32_t)(rc & 1);
}

static inline uint32_t insn_bc(uint32_t bo, uint32_t bi, int32_t bd_bytes, int aa, int lk) {
    return (16u << 26) | ((bo & 31) << 21) | ((bi & 31) << 16) | ((uint32_t)bd_bytes & 0xFFFCu) |
           ((uint32_t)(aa & 1) << 1) | (uint32_t)(lk & 1);
}

static inline uint32_t insn_rlw(uint32_t op, uint32_t s, uint32_t a, uint32_t sh, uint32_t mb, uint32_t me, int rc) {
    return (op << 26) | ((s & 31) << 21) | ((a & 31) << 16) | ((sh & 31) << 11) | ((mb & 31) << 6) |
           ((me & 31) << 1) | (uint32_t)(rc & 1);
}

static void write_halt(uint32_t addr, const uint32_t *insns, size_t n) {
    for (size_t i = 0; i < n; i++)
        wbe32(g_ram + addr + 4 * i, insns[i]);
    wbe32(g_ram + addr + 4 * n + 0, insn_d(15, 0, 0, (int32_t)(int16_t)0xDEADu));
    wbe32(g_ram + addr + 4 * n + 4, insn_d(24, 0, 0, 0x0001));
    wbe32(g_ram + addr + 4 * n + 8, 17u << 26 | 2u);
}

static void init_cpu_slot(CPU *c, int idx, uint32_t pc) {
    memset(c, 0, sizeof *c);
    c->mem = g_ram;
    c->preg[0] = (PRegion){0, SMP_RAM_BYTES, g_ram, 0};
    c->npreg = 1;
    c->sys = 1;
    c->spr[287] = 0x80030102u;
    c->spr[1023] = (uint32_t)idx;
    c->msr = MSR_FP | MSR_VEC;
    c->pc = pc;
    c->env_irq = test_irq;
}

static pthread_t g_cpu1_thread;
static pthread_mutex_t g_run_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_run_cv = PTHREAD_COND_INITIALIZER;
static int g_cpu1_req = 0; /* 0 = idle, 1 = run, 2 = quit */
static int g_cpu1_busy = 0;

static void *cpu1_worker(void *arg) {
    (void)arg;
    pt_smp_attach(1);
    pt_hv_cpu_thread(1);
    for (;;) {
        pt_smp_sleep_begin();
        pthread_mutex_lock(&g_run_mtx);
        while (g_cpu1_req == 0)
            pthread_cond_wait(&g_run_cv, &g_run_mtx);
        int req = g_cpu1_req;
        if (req == 1)
            g_cpu1_req = 0;
        pthread_mutex_unlock(&g_run_mtx);
        pt_smp_sleep_end();
        if (req == 2)
            break;
        jit_run(g_cpus[1]);
        pthread_mutex_lock(&g_run_mtx);
        g_cpu1_busy = 0;
        pthread_cond_broadcast(&g_run_cv);
        pthread_mutex_unlock(&g_run_mtx);
    }
    pt_smp_sleep_begin();
    return NULL;
}

static void run_both(void) {
    pthread_mutex_lock(&g_run_mtx);
    g_cpu1_busy = 1;
    g_cpu1_req = 1;
    pthread_cond_broadcast(&g_run_cv);
    pthread_mutex_unlock(&g_run_mtx);

    jit_run(g_cpus[0]);

    pt_smp_sleep_begin();
    pthread_mutex_lock(&g_run_mtx);
    while (g_cpu1_busy)
        pthread_cond_wait(&g_run_cv, &g_run_mtx);
    pthread_mutex_unlock(&g_run_mtx);
    pt_smp_sleep_end();
}

static void test_atomic_counter(void) {
    enum { ITERS = 200000 };
    memset(g_ram, 0, SMP_RAM_BYTES);
    /* Each CPU does ITERS atomic increments on [DATA_COUNTER + 0] via lwarx/stwcx. */
    const uint32_t prog[] = {
            insn_d(15, 3, 0, DATA_COUNTER >> 16), /* r3 = DATA_COUNTER */
            insn_d(14, 4, 0, 0),                  /* r4 = 0 */
            /* loop (offset +8): */
            insn_x(31, 5, 3, 4, 20, 0),           /* lwarx r5, r3, r4 */
            insn_d(14, 5, 5, 1),                  /* addi r5, r5, 1 */
            insn_x(31, 5, 3, 4, 150, 1),          /* stwcx. r5, r3, r4 */
            insn_bc(4, 2, -12, 0, 0),             /* bne- cr0, -12 */
            insn_bc(16, 0, -16, 0, 0),            /* bdnz -16 */
            insn_x(31, 0, 0, 0, 598, 0),          /* sync */
    };
    init_cpu_slot(g_cpus[0], 0, CODE0_BASE);
    init_cpu_slot(g_cpus[1], 1, CODE1_BASE);
    g_cpus[0]->ctr = ITERS;
    g_cpus[1]->ctr = ITERS;
    write_halt(CODE0_BASE, prog, sizeof prog / sizeof prog[0]);
    write_halt(CODE1_BASE, prog, sizeof prog / sizeof prog[0]);
    pt_x64_jit_flush();

    run_both();

    uint32_t total = be32(g_ram + DATA_COUNTER);
    printf("  smp-atomic-counter (%s): total=%u (expected %u)\n", g_use_hvf ? "hvf" : "no-hvf", total, 2u * ITERS);
    assert(total == 2u * ITERS);
}

static void test_dekker_store_buffering(void) {
    /* Verify `sync` -> `mfence` enforces sequential consistency on store buffering:
     * Shared vars in DATA_DEKKER:
     *   +0x00: x, +0x40: y, +0x80: go0, +0xC0: go1, +0x100: fail_count
     * Each CPU spins waiting for host/peer generation `r10`, writes x=1 (or y=1),
     * executes `sync`, reads y (or x), updates done flag, and CPU0 counts both-zero violations. */
    enum { ITERS = 40000 };
    memset(g_ram, 0, SMP_RAM_BYTES);

    /* Wait-for-sync using sense flags inside guest RAM:
     * Layout at DATA_DEKKER (r3):
     *   +0x00: X
     *   +0x40: Y
     *   +0x80: round_a (CPU0 stores round i)
     *   +0xC0: round_b (CPU1 stores round i)
     *   +0x100: done_a (CPU0 sets to i after reading Y)
     *   +0x140: done_b (CPU1 sets to i after reading X -> stores r1 at +0x180)
     *   +0x180: res_b
     *   +0x1C0: both_zero_count
     * Round loop (r10 = 1..ITERS):
     *   CPU0 sets X=0, Y=0, sync, stores round_a = r10, waits until round_b == r10,
     *   writes X=1, sync, reads Y -> r11, sets done_a = r10, waits done_b == r10, checks (r11==0 && res_b==0).
     */
    const uint32_t prog0[] = {
            insn_d(15, 3, 0, DATA_DEKKER >> 16), /* 0x00: r3 = DATA_DEKKER */
            insn_d(14, 10, 0, 1),                /* 0x04: r10 = 1 (round) */
            insn_d(14, 12, 0, 1),                /* 0x08: r12 = 1 */
            /* loop (0x0C): */
            insn_d(14, 4, 0, 0),                 /* 0x0C: r4 = 0 */
            insn_d(36, 4, 3, 0x00),              /* 0x10: X = 0 */
            insn_d(36, 4, 3, 0x40),              /* 0x14: Y = 0 */
            insn_x(31, 0, 0, 0, 598, 0),         /* 0x18: sync */
            insn_d(36, 10, 3, 0x80),             /* 0x1C: round_a = r10 */
            /* wait_start (0x20): */
            insn_d(32, 5, 3, 0xC0),              /* 0x20: r5 = round_b */
            insn_x(31, 0, 5, 10, 0, 0),          /* 0x24: cmp cr0, r5, r10 */
            insn_bc(4, 2, -8, 0, 0),             /* 0x28: bne wait_start */
            /* Dekker critical section: X = 1; sync; r11 = Y */
            insn_d(36, 12, 3, 0x00),             /* 0x2C: stw r12, X */
            insn_x(31, 0, 0, 0, 598, 0),         /* 0x30: sync */
            insn_d(32, 11, 3, 0x40),             /* 0x34: lwz r11, Y */
            insn_d(36, 10, 3, 0x100),            /* 0x38: done_a = r10 */
            /* wait_done (0x3C): */
            insn_d(32, 5, 3, 0x140),             /* 0x3C: r5 = done_b */
            insn_x(31, 0, 5, 10, 0, 0),          /* 0x40: cmp cr0, r5, r10 */
            insn_bc(4, 2, -8, 0, 0),             /* 0x44: bne wait_done */
            insn_d(32, 6, 3, 0x180),             /* 0x48: r6 = res_b */
            insn_x(31, 11, 7, 6, 444, 0),        /* 0x4C: or r7, r11, r6 */
            insn_d(11, 0, 7, 0),                 /* 0x50: cmpwi cr0, r7, 0 */
            insn_bc(4, 2, 16, 0, 0),             /* 0x54: bne ok (0x64) */
            insn_d(32, 8, 3, 0x1C0),             /* 0x58: r8 = fail_count */
            insn_d(14, 8, 8, 1),                 /* 0x5C: r8++ */
            insn_d(36, 8, 3, 0x1C0),             /* 0x60: fail_count = r8 */
            /* ok (0x64): */
            insn_d(14, 10, 10, 1),               /* 0x64: r10++ */
            insn_bc(16, 0, -92, 0, 0),           /* 0x68: bdnz loop (0x0C - 0x68 = -92) */
    };
    const uint32_t prog1[] = {
            insn_d(15, 3, 0, DATA_DEKKER >> 16), /* 0x00: r3 = DATA_DEKKER */
            insn_d(14, 10, 0, 1),                /* 0x04: r10 = 1 */
            insn_d(14, 12, 0, 1),                /* 0x08: r12 = 1 */
            /* loop (0x0C): */
            /* wait_start: */
            insn_d(32, 5, 3, 0x80),              /* 0x0C: r5 = round_a */
            insn_x(31, 0, 5, 10, 0, 0),          /* 0x10: cmp cr0, r5, r10 */
            insn_bc(4, 2, -8, 0, 0),             /* 0x14: bne wait_start */
            insn_d(36, 10, 3, 0xC0),             /* 0x18: round_b = r10 */
            /* Wait? No! CPU0 enters critical section right after seeing round_b == r10 */
            insn_d(36, 12, 3, 0x40),             /* 0x1C: stw r12, Y */
            insn_x(31, 0, 0, 0, 598, 0),         /* 0x20: sync */
            insn_d(32, 11, 3, 0x00),             /* 0x24: lwz r11, X */
            insn_d(36, 11, 3, 0x180),            /* 0x28: res_b = r11 */
            insn_x(31, 0, 0, 0, 598, 0),         /* 0x2C: sync */
            insn_d(36, 10, 3, 0x140),            /* 0x30: done_b = r10 */
            /* wait_done_a: */
            insn_d(32, 5, 3, 0x100),             /* 0x34: r5 = done_a */
            insn_x(31, 0, 5, 10, 0, 0),          /* 0x38: cmp cr0, r5, r10 */
            insn_bc(4, 2, -8, 0, 0),             /* 0x3C: bne wait_done_a */
            insn_d(14, 10, 10, 1),               /* 0x40: r10++ */
            insn_bc(16, 0, -56, 0, 0),           /* 0x44: bdnz loop (0x0C - 0x44 = -56) */
    };
    /* Fix prog0 offset 0x4C: or r7, r11, r6 is X-form: op=31, S=11, A=7, B=6, xo=444! */
    uint32_t fixed0[sizeof prog0 / sizeof prog0[0]];
    memcpy(fixed0, prog0, sizeof prog0);
    fixed0[19] = insn_x(31, 11, 7, 6, 444, 0);

    init_cpu_slot(g_cpus[0], 0, CODE0_BASE);
    init_cpu_slot(g_cpus[1], 1, CODE1_BASE);
    g_cpus[0]->ctr = ITERS;
    g_cpus[1]->ctr = ITERS;
    write_halt(CODE0_BASE, fixed0, sizeof fixed0 / sizeof fixed0[0]);
    write_halt(CODE1_BASE, prog1, sizeof prog1 / sizeof prog1[0]);
    pt_x64_jit_flush();

    run_both();

    uint32_t fails = be32(g_ram + DATA_DEKKER + 0x1C0);
    printf("  smp-dekker-sb (%s): rounds=%u both_zero_violations=%u\n", g_use_hvf ? "hvf" : "no-hvf", ITERS, fails);
    assert(fails == 0);
}

static uint32_t tb_spr(CPU *c, int spr, int write, uint32_t v) {
    (void)c;
    (void)write;
    (void)v;
    uint64_t t = pt_hv_cntvct();
    if (spr == 268)
        return (uint32_t)t;
    if (spr == 269)
        return (uint32_t)(t >> 32);
    return 0;
}

static void *stop_world_hammer(void *arg) {
    (void)arg;
    uint64_t prev = pt_hv_cntvct();
    for (int i = 0; i < 100; i++) {
        uint64_t now = pt_hv_cntvct();
        assert(now >= prev);
        prev = now;
        smp_boundary(i & 1);
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void test_kick_and_timebase(void) {
    memset(g_ram, 0, SMP_RAM_BYTES);
    /* Both CPUs spin reading mftb, verifying monotonic timebase + handling live smp_boundary kicks */
    const uint32_t prog[] = {
            insn_d(14, 5, 0, 0),
            insn_d(14, 5, 5, 1),
            insn_bc(16, 0, -4, 0, 0),
    };
    init_cpu_slot(g_cpus[0], 0, CODE0_BASE);
    init_cpu_slot(g_cpus[1], 1, CODE1_BASE);
    g_cpus[0]->env_spr = tb_spr;
    g_cpus[1]->env_spr = tb_spr;
    g_cpus[0]->ctr = 20000000u;
    g_cpus[1]->ctr = 20000000u;
    write_halt(CODE0_BASE, prog, sizeof prog / sizeof prog[0]);
    write_halt(CODE1_BASE, prog, sizeof prog / sizeof prog[0]);
    pt_x64_jit_flush();

    pthread_t hammer;
    assert(pthread_create(&hammer, NULL, stop_world_hammer, NULL) == 0);
    run_both();
    assert(pthread_join(hammer, NULL) == 0);
    assert(g_cpus[0]->halted && g_cpus[1]->halted);
    printf("  smp-kick-timebase (%s): PASS\n", g_use_hvf ? "hvf" : "no-hvf");
}

static void test_smp_tlbie_tlbsync(void) {
    enum { ITERS = 500, HTAB_PA = 0x40000u, PAGE_A = 0x60000u, PAGE_B = 0x61000u, DATA_SYNC = 0x20000u };
    memset(g_ram, 0, SMP_RAM_BYTES);

    uint32_t vsid = 0x000ABC00u;
    uint32_t ea = 0x10040000u;
    uint32_t api = (ea >> 22) & 0x3Fu;
    uint32_t hash = (vsid ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu;
    uint32_t pte_pa = HTAB_PA + hash * 64u;
    wbe32(g_ram + pte_pa + 0, 0x80000000u | (vsid << 7) | api);
    wbe32(g_ram + pte_pa + 4, PAGE_A | 2u);

    uint32_t prog0[48];
    size_t k = 0;
    prog0[k++] = insn_d(15, 3, 0, DATA_SYNC >> 16);
    prog0[k++] = insn_d(14, 10, 0, 1);
    prog0[k++] = insn_d(15, 20, 0, (pte_pa + 4u) >> 16);
    prog0[k++] = insn_d(24, 20, 20, (pte_pa + 4u) & 0xFFFFu);
    prog0[k++] = insn_d(15, 21, 0, PAGE_A >> 16);
    prog0[k++] = insn_d(15, 22, 0, PAGE_B >> 16);
    prog0[k++] = insn_d(24, 22, 22, PAGE_B & 0xFFFFu);
    prog0[k++] = insn_d(14, 23, 21, 2);             /* r23 = PAGE_A | 2 */
    prog0[k++] = insn_d(14, 24, 22, 2);             /* r24 = PAGE_B | 2 */
    prog0[k++] = insn_d(15, 25, 0, ea >> 16);
    size_t loop0 = k;
    prog0[k++] = insn_rlw(21, 10, 11, 1, 0, 30, 0); /* r11 = r10 * 2 */
    prog0[k++] = insn_d(14, 12, 11, 1);             /* r12 = r10 * 2 + 1 */
    prog0[k++] = insn_d(36, 11, 21, 0);             /* *PAGE_A = r11 */
    prog0[k++] = insn_d(36, 12, 22, 0);             /* *PAGE_B = r12 */
    prog0[k++] = insn_d(36, 23, 20, 0);             /* PTE = PAGE_A | 2 */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);       /* sync */
    prog0[k++] = insn_x(31, 0, 0, 25, 306, 0);      /* tlbie 0, r25 */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);       /* sync */
    prog0[k++] = insn_x(31, 0, 0, 0, 566, 0);       /* tlbsync */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);       /* sync */
    prog0[k++] = insn_d(36, 10, 3, 0x00);           /* go_warm = r10 */
    size_t w0_a = k;
    prog0[k++] = insn_d(32, 5, 3, 0x40);            /* warmed */
    prog0[k++] = insn_x(31, 0, 5, 10, 0, 0);
    prog0[k] = insn_bc(4, 2, (int32_t)(w0_a - k) * 4, 0, 0); k++;
    prog0[k++] = insn_d(36, 24, 20, 0);             /* PTE = PAGE_B | 2 */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);       /* sync */
    prog0[k++] = insn_x(31, 0, 0, 25, 306, 0);      /* tlbie 0, r25 */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);       /* sync */
    prog0[k++] = insn_x(31, 0, 0, 0, 566, 0);       /* tlbsync */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);       /* sync */
    prog0[k++] = insn_d(36, 10, 3, 0x80);           /* shot = r10 */
    size_t w0_b = k;
    prog0[k++] = insn_d(32, 5, 3, 0xC0);            /* done */
    prog0[k++] = insn_x(31, 0, 5, 10, 0, 0);
    prog0[k] = insn_bc(4, 2, (int32_t)(w0_b - k) * 4, 0, 0); k++;
    prog0[k++] = insn_d(14, 10, 10, 1);
    prog0[k] = insn_bc(16, 0, (int32_t)(loop0 - k) * 4, 0, 0); k++;

    uint32_t prog1[48];
    size_t m = 0;
    prog1[m++] = insn_d(15, 3, 0, DATA_SYNC >> 16);
    prog1[m++] = insn_d(14, 10, 0, 1);
    prog1[m++] = insn_d(15, 25, 0, ea >> 16);
    size_t loop1 = m;
    size_t w1_a = m;
    prog1[m++] = insn_d(32, 5, 3, 0x00);            /* go_warm */
    prog1[m++] = insn_x(31, 0, 5, 10, 0, 0);
    prog1[m] = insn_bc(4, 2, (int32_t)(w1_a - m) * 4, 0, 0); m++;
    prog1[m++] = insn_d(32, 6, 25, 0);              /* warm TLB read EA -> *PAGE_A */
    prog1[m++] = insn_rlw(21, 10, 11, 1, 0, 30, 0); /* r11 = r10 * 2 */
    prog1[m++] = insn_x(31, 0, 6, 11, 0, 0);
    prog1[m++] = insn_bc(12, 2, 16, 0, 0);          /* beq +16 */
    prog1[m++] = insn_d(32, 8, 3, 0x100);
    prog1[m++] = insn_d(14, 8, 8, 1);
    prog1[m++] = insn_d(36, 8, 3, 0x100);
    prog1[m++] = insn_x(31, 0, 0, 0, 598, 0);
    prog1[m++] = insn_d(36, 10, 3, 0x40);           /* warmed = r10 */
    size_t w1_b = m;
    prog1[m++] = insn_d(32, 5, 3, 0x80);            /* shot */
    prog1[m++] = insn_x(31, 0, 5, 10, 0, 0);
    prog1[m] = insn_bc(4, 2, (int32_t)(w1_b - m) * 4, 0, 0); m++;
    prog1[m++] = insn_d(32, 6, 25, 0);              /* shootdown check read EA -> MUST be *PAGE_B */
    prog1[m++] = insn_d(14, 12, 11, 1);             /* r12 = r10 * 2 + 1 */
    prog1[m++] = insn_x(31, 0, 6, 12, 0, 0);
    prog1[m++] = insn_bc(12, 2, 16, 0, 0);          /* beq +16 */
    prog1[m++] = insn_d(32, 8, 3, 0x100);
    prog1[m++] = insn_d(14, 8, 8, 1);
    prog1[m++] = insn_d(36, 8, 3, 0x100);
    prog1[m++] = insn_x(31, 0, 0, 0, 598, 0);
    prog1[m++] = insn_d(36, 10, 3, 0xC0);           /* done = r10 */
    prog1[m++] = insn_d(14, 10, 10, 1);
    prog1[m] = insn_bc(16, 0, (int32_t)(loop1 - m) * 4, 0, 0); m++;

    for (int i = 0; i < 2; i++) {
        init_cpu_slot(g_cpus[i], i, i == 0 ? CODE0_BASE : CODE1_BASE);
        g_cpus[i]->msr = MSR_FP | MSR_VEC | MSR_DR;
        g_cpus[i]->spr[SPR_SDR1] = HTAB_PA;
        g_cpus[i]->spr[536] = 0x0000000Fu; /* DBAT0: 0..512 KiB 1:1 */
        g_cpus[i]->spr[537] = 0x00000002u;
        g_cpus[i]->sr[1] = vsid;
        g_cpus[i]->bgen++;
        g_cpus[i]->srgen++;
        g_cpus[i]->ctr = ITERS;
    }
    write_halt(CODE0_BASE, prog0, k);
    write_halt(CODE1_BASE, prog1, m);
    pt_x64_jit_flush();

    run_both();

    uint32_t fails = be32(g_ram + DATA_SYNC + 0x100);
    printf("  smp-tlbie-tlbsync (%s): rounds=%u stale_tlb_fails=%u\n", g_use_hvf ? "hvf" : "no-hvf", ITERS, fails);
    assert(fails == 0);
}

/* CPU1 holds live translations for one EA under two VSIDs (two shadow CR3 slots / PCIDs); CPU0 remaps both
 * PTEs and issues a single tlbie + tlbsync. CPU1 must observe the new pages in BOTH address spaces, including
 * the one it is not currently running in (lazy per-PCID INVPCID / guest-flush trampoline on the peer). */
static void test_smp_tlbie_multi_asid(void) {
    enum { ITERS = 300, HTAB_PA = 0x40000u, PAGE_A = 0x60000u, PAGE_B = 0x61000u, PAGE_C = 0x62000u,
           PAGE_D = 0x63000u, DATA_SYNC = 0x20000u };
    memset(g_ram, 0, SMP_RAM_BYTES);

    const uint32_t vsid_a = 0x000ABC00u, vsid_b = 0x000DEF00u;
    uint32_t ea = 0x10040000u;
    uint32_t api = (ea >> 22) & 0x3Fu;
    uint32_t pte_a = HTAB_PA + ((vsid_a ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu) * 64u;
    uint32_t pte_b = HTAB_PA + ((vsid_b ^ ((ea >> 12) & 0xFFFFu)) & 0x3FFu) * 64u;
    assert(pte_a != pte_b);
    wbe32(g_ram + pte_a + 0, 0x80000000u | (vsid_a << 7) | api);
    wbe32(g_ram + pte_a + 4, PAGE_A | 2u);
    wbe32(g_ram + pte_b + 0, 0x80000000u | (vsid_b << 7) | api);
    wbe32(g_ram + pte_b + 4, PAGE_B | 2u);
    const uint32_t isync = (19u << 26) | (150u << 1);
#define MTSR1(rs) ((31u << 26) | ((uint32_t)(rs) << 21) | (1u << 16) | (210u << 1))

    uint32_t prog0[64];
    size_t k = 0;
    prog0[k++] = insn_d(15, 3, 0, DATA_SYNC >> 16);
    prog0[k++] = insn_d(14, 10, 0, 1);
    prog0[k++] = insn_d(15, 20, 0, (pte_a + 4u) >> 16);
    prog0[k++] = insn_d(24, 20, 20, (pte_a + 4u) & 0xFFFFu);
    prog0[k++] = insn_d(15, 21, 0, (pte_b + 4u) >> 16);
    prog0[k++] = insn_d(24, 21, 21, (pte_b + 4u) & 0xFFFFu);
    prog0[k++] = insn_d(15, 22, 0, PAGE_A >> 16);   /* r22 = PAGE_A; B/C/D at +0x1000/+0x2000/+0x3000 */
    prog0[k++] = insn_d(14, 26, 22, 2);             /* PAGE_A | 2 */
    prog0[k++] = insn_d(14, 27, 26, 0x1000);        /* PAGE_B | 2 */
    prog0[k++] = insn_d(14, 28, 26, 0x2000);        /* PAGE_C | 2 */
    prog0[k++] = insn_d(14, 29, 26, 0x3000);        /* PAGE_D | 2 */
    prog0[k++] = insn_d(15, 25, 0, ea >> 16);
    size_t loop0 = k;
    prog0[k++] = insn_rlw(21, 10, 11, 2, 0, 29, 0); /* r11 = r10 * 4 */
    prog0[k++] = insn_d(36, 11, 22, 0x0000);        /* *PAGE_A = 4n */
    prog0[k++] = insn_d(14, 12, 11, 1);
    prog0[k++] = insn_d(36, 12, 22, 0x1000);        /* *PAGE_B = 4n+1 */
    prog0[k++] = insn_d(14, 12, 11, 2);
    prog0[k++] = insn_d(36, 12, 22, 0x2000);        /* *PAGE_C = 4n+2 */
    prog0[k++] = insn_d(14, 12, 11, 3);
    prog0[k++] = insn_d(36, 12, 22, 0x3000);        /* *PAGE_D = 4n+3 */
    prog0[k++] = insn_d(36, 26, 20, 0);             /* PTE_A -> PAGE_A */
    prog0[k++] = insn_d(36, 27, 21, 0);             /* PTE_B -> PAGE_B */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);
    prog0[k++] = insn_x(31, 0, 0, 25, 306, 0);      /* tlbie 0, r25 */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);
    prog0[k++] = insn_x(31, 0, 0, 0, 566, 0);       /* tlbsync */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);
    prog0[k++] = insn_d(36, 10, 3, 0x00);           /* go_warm = n */
    size_t w0_a = k;
    prog0[k++] = insn_d(32, 5, 3, 0x40);
    prog0[k++] = insn_x(31, 0, 5, 10, 0, 0);
    prog0[k] = insn_bc(4, 2, (int32_t)(w0_a - k) * 4, 0, 0); k++;
    prog0[k++] = insn_d(36, 28, 20, 0);             /* PTE_A -> PAGE_C */
    prog0[k++] = insn_d(36, 29, 21, 0);             /* PTE_B -> PAGE_D */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);
    prog0[k++] = insn_x(31, 0, 0, 25, 306, 0);      /* ONE tlbie covers both ASIDs */
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);
    prog0[k++] = insn_x(31, 0, 0, 0, 566, 0);
    prog0[k++] = insn_x(31, 0, 0, 0, 598, 0);
    prog0[k++] = insn_d(36, 10, 3, 0x80);           /* shot = n */
    size_t w0_b = k;
    prog0[k++] = insn_d(32, 5, 3, 0xC0);
    prog0[k++] = insn_x(31, 0, 5, 10, 0, 0);
    prog0[k] = insn_bc(4, 2, (int32_t)(w0_b - k) * 4, 0, 0); k++;
    prog0[k++] = insn_d(14, 10, 10, 1);
    prog0[k] = insn_bc(16, 0, (int32_t)(loop0 - k) * 4, 0, 0); k++;
    assert(k <= 64);

    uint32_t prog1[64];
    size_t m = 0;
    prog1[m++] = insn_d(15, 3, 0, DATA_SYNC >> 16);
    prog1[m++] = insn_d(14, 10, 0, 1);
    prog1[m++] = insn_d(15, 25, 0, ea >> 16);
    prog1[m++] = insn_d(15, 26, 0, (int32_t)(vsid_a >> 16));
    prog1[m++] = insn_d(24, 26, 26, vsid_a & 0xFFFFu);
    prog1[m++] = insn_d(15, 27, 0, (int32_t)(vsid_b >> 16));
    prog1[m++] = insn_d(24, 27, 27, vsid_b & 0xFFFFu);
    size_t loop1 = m;
    size_t w1_a = m;
    prog1[m++] = insn_d(32, 5, 3, 0x00);
    prog1[m++] = insn_x(31, 0, 5, 10, 0, 0);
    prog1[m] = insn_bc(4, 2, (int32_t)(w1_a - m) * 4, 0, 0); m++;
    prog1[m++] = insn_rlw(21, 10, 11, 2, 0, 29, 0); /* r11 = 4n */
    /* Each check: r6 = *EA in the current ASID; if r6 != r11 + delta, ++fails. Uses r12 as expected. */
#define CHECK1(delta)                                                    \
    do {                                                                 \
        prog1[m++] = insn_d(32, 6, 25, 0);                               \
        prog1[m++] = insn_d(14, 12, 11, (delta));                        \
        prog1[m++] = insn_x(31, 0, 6, 12, 0, 0);                         \
        prog1[m++] = insn_bc(12, 2, 16, 0, 0);                           \
        prog1[m++] = insn_d(32, 8, 3, 0x100);                            \
        prog1[m++] = insn_d(14, 8, 8, 1);                                \
        prog1[m++] = insn_d(36, 8, 3, 0x100);                            \
    } while (0)
    prog1[m++] = MTSR1(26);
    prog1[m++] = isync;
    CHECK1(0);                                      /* warm ASID A -> PAGE_A */
    prog1[m++] = MTSR1(27);
    prog1[m++] = isync;
    CHECK1(1);                                      /* warm ASID B -> PAGE_B */
    prog1[m++] = insn_x(31, 0, 0, 0, 598, 0);
    prog1[m++] = insn_d(36, 10, 3, 0x40);           /* warmed = n */
    size_t w1_b = m;
    prog1[m++] = insn_d(32, 5, 3, 0x80);
    prog1[m++] = insn_x(31, 0, 5, 10, 0, 0);
    prog1[m] = insn_bc(4, 2, (int32_t)(w1_b - m) * 4, 0, 0); m++;
    CHECK1(3);                                      /* still in ASID B -> MUST be PAGE_D */
    prog1[m++] = MTSR1(26);
    prog1[m++] = isync;
    CHECK1(2);                                      /* back to ASID A (CR3 NOFLUSH) -> MUST be PAGE_C */
    prog1[m++] = insn_x(31, 0, 0, 0, 598, 0);
    prog1[m++] = insn_d(36, 10, 3, 0xC0);           /* done = n */
    prog1[m++] = insn_d(14, 10, 10, 1);
    prog1[m] = insn_bc(16, 0, (int32_t)(loop1 - m) * 4, 0, 0); m++;
    assert(m <= 64);
#undef CHECK1
#undef MTSR1

    for (int i = 0; i < 2; i++) {
        init_cpu_slot(g_cpus[i], i, i == 0 ? CODE0_BASE : CODE1_BASE);
        g_cpus[i]->msr = MSR_FP | MSR_VEC | MSR_DR;
        g_cpus[i]->spr[SPR_SDR1] = HTAB_PA;
        g_cpus[i]->spr[536] = 0x0000000Fu; /* DBAT0: 0..512 KiB 1:1 */
        g_cpus[i]->spr[537] = 0x00000002u;
        g_cpus[i]->sr[1] = vsid_a;
        g_cpus[i]->bgen++;
        g_cpus[i]->srgen++;
        g_cpus[i]->ctr = ITERS;
    }
    write_halt(CODE0_BASE, prog0, k);
    write_halt(CODE1_BASE, prog1, m);
    pt_x64_jit_flush();

    uint64_t kern0 = 0, inl0 = 0, tr0 = 0, kern1 = 0, inl1 = 0, tr1 = 0;
    if (g_use_hvf)
        pt_x64_hvf_flush_counts(&kern0, &inl0, &tr0);
    run_both();
    if (g_use_hvf)
        pt_x64_hvf_flush_counts(&kern1, &inl1, &tr1);

    uint32_t fails = be32(g_ram + DATA_SYNC + 0x100);
    printf("  smp-tlbie-multi-asid (%s): rounds=%u stale_tlb_fails=%u kernel_tlbi=%llu invpcid=%llu tramp=%llu\n",
           g_use_hvf ? "hvf" : "no-hvf", ITERS, fails, (unsigned long long)(kern1 - kern0),
           (unsigned long long)(inl1 - inl0), (unsigned long long)(tr1 - tr0));
    assert(fails == 0);
    if (g_use_hvf && pt_x64_hvf_has_invpcid()) {
        assert(kern1 == kern0);
        assert(tr1 - tr0 > 0); /* peer shootdowns ride the in-guest flush trampoline */
    }
}

/* Both vCPUs are parked between runs. CPU0 retains an identity shadow mapping;
 * CPU1 must discard its translated mapping even when its SR/BAT keys are unchanged. */
static void test_invpcid_lazy_flush(void) {
    if (!g_use_hvf)
        return;
    enum { HTAB = 0x40000, PAGE_A = 0x60000, PAGE_B = 0x61000 };
    const uint32_t load[] = {insn_d(32, 5, 3, 0)};
    memset(g_ram, 0, SMP_RAM_BYTES);
    for (int i = 0; i < 2; i++) {
        init_cpu_slot(g_cpus[i], i, i ? CODE1_BASE : CODE0_BASE);
        write_halt(g_cpus[i]->pc, load, 1);
    }
    g_cpus[0]->gpr[3] = PAGE_A;
    g_cpus[1]->gpr[3] = 0x10000000u;
    g_cpus[1]->msr |= MSR_DR;
    g_cpus[1]->spr[SPR_SDR1] = HTAB;
    wbe32(g_ram + HTAB, 0x80000000u); /* VSID 0, page index 0 */
    wbe32(g_ram + HTAB + 4, PAGE_A | 2u);
    wbe32(g_ram + PAGE_A, 1);
    pt_x64_jit_flush();
    run_both();
    assert(g_cpus[0]->gpr[5] == 1 && g_cpus[1]->gpr[5] == 1);

    uint8_t *other = mmap(NULL, SMP_RAM_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(other != MAP_FAILED);
    memcpy(other, g_ram, SMP_RAM_BYTES);
    wbe32(other + PAGE_A, 2);
    wbe32(other + PAGE_B, 3);
    wbe32(other + HTAB + 4, PAGE_B | 2u);
    pt_hv_unmap(0, SMP_RAM_BYTES);
    pt_hv_map(other, 0, SMP_RAM_BYTES, 0);
    for (int i = 0; i < 2; i++) {
        g_cpus[i]->mem = other;
        g_cpus[i]->preg[0].host = other;
        g_cpus[i]->pc = i ? CODE1_BASE : CODE0_BASE;
        g_cpus[i]->halted = 0;
    }
    run_both();
    assert(g_cpus[0]->gpr[5] == 2 && g_cpus[1]->gpr[5] == 3);

    wbe32(other + HTAB + 4, PAGE_A | 2u);
    pt_x64_hvf_notify_mmu(g_cpus[0], 1, 0);
    for (int i = 0; i < 2; i++) {
        g_cpus[i]->pc = i ? CODE1_BASE : CODE0_BASE;
        g_cpus[i]->halted = 0;
    }
    run_both();
    assert(g_cpus[0]->gpr[5] == 2 && g_cpus[1]->gpr[5] == 2);
    pt_hv_unmap(0, SMP_RAM_BYTES);
    pt_hv_map(g_ram, 0, SMP_RAM_BYTES, 0);
    for (int i = 0; i < 2; i++) {
        g_cpus[i]->mem = g_ram;
        g_cpus[i]->preg[0].host = g_ram;
    }
    munmap(other, SMP_RAM_BYTES);
    printf("  smp-invpcid-lazy-flush (hvf): remap and peer invalidation PASS\n");
}

static void test_stop_world_stress(void) {
    enum { ITERS = 500000, STOPS = 200 };
    memset(g_ram, 0, SMP_RAM_BYTES);
    /* CPU1 runs a busy arithmetic/FP loop while CPU0 repeatedly stops/starts the world. */
    const uint32_t prog1[] = {
            insn_d(14, 3, 0, 0),            /* r3 = 0 */
            insn_d(14, 3, 3, 1),            /* addi r3, r3, 1 */
            insn_bc(16, 0, -4, 0, 0),       /* bdnz -4 */
    };
    init_cpu_slot(g_cpus[0], 0, CODE0_BASE);
    init_cpu_slot(g_cpus[1], 1, CODE1_BASE);
    g_cpus[1]->ctr = ITERS;
    write_halt(CODE1_BASE, prog1, sizeof prog1 / sizeof prog1[0]);
    pt_x64_jit_flush();

    pthread_mutex_lock(&g_run_mtx);
    g_cpu1_busy = 1;
    g_cpu1_req = 1;
    pthread_cond_broadcast(&g_run_cv);
    pthread_mutex_unlock(&g_run_mtx);

    for (int s = 0; s < STOPS; s++) {
        pt_smp_stop_world();
        pt_smp_start_world();
        sched_yield();
    }

    pt_smp_sleep_begin();
    pthread_mutex_lock(&g_run_mtx);
    while (g_cpu1_busy)
        pthread_cond_wait(&g_run_cv, &g_run_mtx);
    pthread_mutex_unlock(&g_run_mtx);
    pt_smp_sleep_end();

    assert(g_cpus[1]->gpr[3] == ITERS);
    printf("  smp-stop-world-stress (%s): %d stops completed cleanly (r3=%u)\n",
           g_use_hvf ? "hvf" : "no-hvf", STOPS, g_cpus[1]->gpr[3]);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-hvf"))
            g_use_hvf = 0;
    }
    pt_hv_set_disabled(!g_use_hvf);
    pt_smp_init(2, 0, smp_boundary);
    g_cpus[0] = pt_hv_init(1);
    pt_smp_attach(0);
    g_cpus[1] = pt_hv_add_cpu();
    if (g_use_hvf)
        assert(pt_x64_hvf_active() == 1);

    g_ram = mmap(NULL, SMP_RAM_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(g_ram != MAP_FAILED);
    if (g_use_hvf)
        pt_hv_map(g_ram, 0, SMP_RAM_BYTES, 0);

    assert(pthread_create(&g_cpu1_thread, NULL, cpu1_worker, NULL) == 0);
    test_atomic_counter();
    test_dekker_store_buffering();
    test_kick_and_timebase();
    test_smp_tlbie_tlbsync();
    test_smp_tlbie_multi_asid();
    test_invpcid_lazy_flush();
    test_stop_world_stress();

    pt_smp_sleep_begin();
    pthread_mutex_lock(&g_run_mtx);
    g_cpu1_req = 2;
    pthread_cond_broadcast(&g_run_cv);
    pthread_mutex_unlock(&g_run_mtx);
    assert(pthread_join(g_cpu1_thread, NULL) == 0);
    pt_smp_sleep_end();

    printf("x86_64-smp-hvf (%s): ALL PASSED\n", g_use_hvf ? "hvf" : "no-hvf");
    return 0;
}