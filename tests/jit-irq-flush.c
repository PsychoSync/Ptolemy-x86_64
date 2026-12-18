/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A peer may reuse code while ppc_irq sleeps. Observe the first re-entry,
 * before the next dispatcher turn could hide a stale indirect jump. */
#include "jit-test.h"
#include <unistd.h>
static CPU cpu;
static uint32_t memory[4096], *first;
static unsigned entries, interruptions, slot;
static int reset, wrong;
static void unexpected(int n) { (void)n; abort(); }

static void *peer(void *arg) {
    (void)arg;
    pt_smp_attach(1);
    assert(njc == 0);
    if (reset)
        flush_all();
    pt_smp_sleep_begin();
    return NULL;
}

static uint32_t sleep_irq(CPU *c, uint32_t ack) {
    assert(!ack && first && !interruptions++);
    assert(njc == 1);
    slot = jc_used[0];
    assert(jc[slot].code == (uint64_t)first + jit_delta);
    uint64_t before = st_cflush;
    pt_smp_sleep_begin();
    pthread_t t;
    assert(!pthread_create(&t, NULL, peer, NULL));
    assert(!pthread_join(t, NULL));
    pt_smp_sleep_end();
    pt_smp_checkpoint();
    assert(st_cflush == before + reset);
    c->pc = 0x2000;
    return 0;
}

static int inspect(CPU *c, void *code) {
    assert(code);
    if (++entries == 1) {
        assert(c->pc == 0x1000);
        return X_LOOKUP; /* dispatch fills the real jump cache on the next entry */
    }
    if (entries == 2) {
        assert(c->pc == 0x1000);
        first = code;
        c->irq = 1;
    } else {
        assert(c->pc == 0x2000 && interruptions == 1);
        int valid = jc[slot].code != 0;
        assert((code == first) == reset);
        wrong = valid == reset;
        printf("peer_flush=%d reused=%d old_cell=%d %s\n", reset, code == first, valid, wrong ? "FAIL" : "PASS");
        c->halted = 1;
    }
    return X_IRQ;
}

int main(int argc, char **argv) {
    alarm(5);
    assert(argc == 1 || argc == 2);
    reset = argc == 1 || atoi(argv[1]) != 0;
    pt_smp_init(2, 0, unexpected);
    pt_smp_attach(0);
    cpu.mem = (uint8_t *)memory;
    cpu.npreg = 1;
    cpu.preg[0] = (PRegion){.size = sizeof memory, .host = cpu.mem};
    cpu.pc = 0x1000;
    cpu.sys = 2;
    cpu.env_irq = sleep_irq;
    wbe32(cpu.mem + 0x1000, 0x4e800020); /* blr */
    wbe32(cpu.mem + 0x2000, 0x48000000); /* branch to self */
    jit_vm_size = 1 << 20;
    jit_vm_buf = calloc(1, jit_vm_size);
    assert(jit_vm_buf);
    jit_vm_cm = cm_store;
    jit_vm_jc = jc_store;
    jit_vm_enter = inspect;
    jit_run(&cpu);
    pt_smp_sleep_begin();
    free(jit_vm_buf);
    assert(entries == 3 && interruptions == 1);
    return wrong;
}
