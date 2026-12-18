/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Napalm r1.13, chapter 13 packets, chapter 15 readback, chapter 8.1 busy bits. */
#include "pt_vsa100.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static PtVsa100 card;
static uint8_t memory[PT_VSA_RAM];
enum { M = 0x80000, FB = 0x2000 };
static uint32_t rd(unsigned bar, unsigned a) {
    uint32_t x = 0;
    assert(pt_vsa100_mmio(&card, bar, a, 4, 0, &x) == 1);
    return x;
}
static void put(unsigned bar, unsigned a, uint32_t x) {
    assert(pt_vsa100_mmio(&card, bar, a, 4, 1, &x) == 1);
}
static void setup(unsigned id, unsigned at, unsigned ptr, unsigned sw) {
    unsigned b = M + 0x20 + 0x30 * id;
    put(0, b, at >> 12);
    put(0, b + 12, ptr);
    put(0, b + 20, ptr - 4);
    put(0, b + 28, ptr - 4);
    put(0, b + 4, 0x100 | (sw ? 0x400 : 0));
    assert(rd(0, b + 20) == ptr && rd(0, b + 28) == ptr);
}
static void fresh(unsigned sw) {
    uint32_t command = 3;
    memset(memory, 0, 65536);
    assert(pt_vsa100_init(&card, memory, sizeof memory, NULL, 0, NULL, 0));
    assert(pt_vsa100_config(&card, 4, 4, 1, &command) == 1);
    setup(0, FB, FB, sw);
}
static void queued(const uint32_t *w, unsigned n) {
    unsigned ptr = rd(0, M + 0x2c);
    for (unsigned i = 0; i < n; i++)
        put(1, FB + (ptr - FB + 4 * i) % 4096, w[i]);
    put(0, M + 0x28, n);
}
/* b6-124u. XY, packed ARGB, Z, Wb, W0, S0, T0, W1, S1, T1 per vertex.
 * A store to VRAM is not publication. Split the bump at every word. */
static void packed_fan(void) {
    const uint32_t h = 0x1243fd0b, last = 0x3f400000;
    for (unsigned wrap = 0; wrap < 2; wrap++)
        for (unsigned split = 1; split < 45; split++) {
            fresh(1);
            unsigned start = wrap ? 4096 - 44 * 4 : 0;
            if (wrap)
                setup(0, FB, FB + start, 1);
            for (unsigned i = 0; i < 45; i++)
                put(1, FB + (start + i * 4) % 4096, !i ? h : i == 44 ? last : 0);
            put(0, M + 0x28, split);
            const PtVsaFifo *f = &card.fifo[0];
            assert(pt_vsa100_service(&card, 1) == 0);
            assert(f->blocked_at == FB + start && f->header == h && f->words == 45);
            assert(!f->fault && !f->progress && !f->wait_bar);
            assert(rd(0, M + 0x2c) == FB + start && rd(0, M + 0x44) == split);
            assert(card.r3[0x29c / 4] == 0);
            put(0, M + 0x28, 45 - split);
            assert(pt_vsa100_service(&card, 1) == 1 && !f->words && !f->fault);
            assert(card.r3[0x29c / 4] == last);
            assert(rd(0, M + 0x2c) == FB + (start + 180) % 4096 && !rd(0, M + 0x44));
            assert(pt_vsa100_service(&card, 1) == 0);
        }
}
static void hardware_ring(void) {
    fresh(0);
    /* Packet 2, change clip0min and clip0max only. Out-of-order payload first. */
    put(1, FB + 8, 0x006400a0);
    assert(rd(0, M + 0x48) == 2 && rd(0, M + 0x44) == 0 && rd(0, M + 0x3c) == FB + 12);
    put(1, FB + 8, 0x006400a0);
    assert(rd(0, M + 0x48) == 2);
    put(1, FB, 2 | (3u << 3));
    assert(rd(0, M + 0x48) == 1 && rd(0, M + 0x44) == 1);
    assert(pt_vsa100_service(&card, 8) == 0 && rd(0, 0x10000c) == 0);
    assert(card.fifo[0].words == 3 && !card.fifo[0].wait_bar && card.fifo[0].header == 26);
    put(1, FB + 4, 0x00050003);
    assert(rd(0, M + 0x44) == 3 && rd(0, M + 0x48) == 0 && (rd(0, 0) & 0xa00) == 0xa00);
    assert(pt_vsa100_service(&card, 1) == 1);
    assert(rd(0, 0x100008) == 0x00050003 && rd(0, 0x10000c) == 0x006400a0);
    assert(rd(0, M + 0x2c) == FB + 12 && !(rd(0, 0) & 0x1a00));
    /* Full-ring hole when the last word arrives before the first one. */
    fresh(0);
    put(1, FB + 4092, 0);
    assert(rd(0, M + 0x48) == 1023);
    put(1, FB, 0);
    assert(rd(0, M + 0x48) == 1022 && rd(0, M + 0x44) == 1);
    for (unsigned i = 1; i < 1023; i++)
        put(1, FB + 4 * i, 0);
    assert(rd(0, M + 0x48) == 0 && rd(0, M + 0x44) == 1024);
    assert(pt_vsa100_service(&card, 1024) == 1024 && rd(0, M + 0x2c) == FB);
    put(1, FB, 0);
    assert(pt_vsa100_service(&card, 1) == 1);
}
static void regular_packets(void) {
    fresh(1);
    uint32_t stalled_nop[] = {1 | (0x48u << 3) | (1u << 16), 0};
    queued(stalled_nop, 2);
    card.intr |= 0x800;
    card.raster.irq_wait = 1;
    assert(!pt_vsa100_service(&card, 1));
    assert(card.fifo[0].words == 2 && card.fifo[0].wait_bar == 1 && card.fifo[0].wait_addr == 0x200120);
    card.intr &= ~0x800u;
    assert(pt_vsa100_service(&card, 1) && !card.fifo[0].words);
    fresh(1);
    /* Packet 1, count 2, 2D register #2, increment enabled. */
    uint32_t list[] = {0x0002c011, 0x00070004, 0x00500060, 4 | (0x802u << 3) | (5u << 15) | (2u << 29),
                       0x00090006, 0x5000,     0xdead,     0xbeef};
    queued(list, 8);
    assert(pt_vsa100_service(&card, 0) == 0 && rd(0, M + 0x44) == 8);
    assert(pt_vsa100_service(&card, 1) == 1 && rd(0, M + 0x44) == 5);
    assert(rd(0, 0x100008) == 0x00070004 && rd(0, 0x10000c) == 0x00500060);
    assert(pt_vsa100_service(&card, 1) == 1 && rd(0, M + 0x44) == 0);
    assert(rd(0, 0x100008) == 0x00090006 && rd(0, 0x100010) == 0x5000);
    /* Packet 5, first-word byte enables lanes 1/3, remaining word lanes 0/2. */
    uint32_t lfb[] = {5 | (2u << 3) | (5u << 26) | (10u << 22), 0x180, 0x11223344, 0x55667788};
    queued(lfb, 4);
    assert(pt_vsa100_service(&card, 1) == 1);
    assert(rd(1, 0x180) == 0x11003300 && rd(1, 0x184) == 0x00660088);
    /* The second stream is independently enabled and arbitrated by readiness. */
    setup(1, 0x5000, 0x5000, 1);
    put(1, 0x5000, 0);
    put(0, M + 0x58, 1);
    uint32_t nop = 0;
    queued(&nop, 1);
    assert((rd(0, 0) & 0x1a00) == 0x1a00);
    assert(pt_vsa100_service(&card, 1) == 1 && rd(0, M + 0x5c) == 0x5004 && rd(0, M + 0x44) == 1);
    assert(pt_vsa100_service(&card, 1) == 1);
}
static void control(void) {
    fresh(1);
    uint32_t seq[] = {8u | (0x1000u << 4), 0};
    put(1, 0x1000, 5 | (1u << 3));
    put(1, 0x1004, 0x80);
    put(1, 0x1008, 0x01234567);
    put(1, 0x100c, 2u << 3);
    queued(seq, 2);
    assert(pt_vsa100_service(&card, 1) == 1 && rd(0, M + 0x2c) == 0x1000 && rd(0, M + 0x44) == 1);
    assert(pt_vsa100_service(&card, 2) == 2 && rd(0, M + 0x2c) == FB + 4 && rd(1, 0x80) == 0x01234567);
    assert(pt_vsa100_service(&card, 1) == 1);
    put(0, M + 0x2c, FB + 4092);
    uint32_t wrap[] = {5 | (1u << 3), 0x84, 0x76543210};
    queued(wrap, 3);
    assert(pt_vsa100_service(&card, 1) == 1 && rd(1, 0x84) == 0x76543210 && rd(0, M + 0x2c) == FB + 8);
    uint32_t jmp = 24u | (FB << 4);
    queued(&jmp, 1);
    assert(pt_vsa100_service(&card, 1) == 1 && rd(0, M + 0x2c) == FB);
}
static void hole_interrupt(void) {
    fresh(0);
    put(0, 4, 1u << 18);
    put(0, 0x200004, 1u << 20);
    put(0, 0x44, 0); /* MCLK=GCLK=14.31818 MHz (Napalm 3.5, 9.1, 15.22). */
    put(0, M + 0x84, (1u << 22) | 1432);
    put(1, FB + 4, 0);
    pt_vsa100_clock(&card, 0);
    pt_vsa100_clock(&card, 100000);
    assert(!pt_vsa100_irq_line(&card));
    pt_vsa100_clock(&card, 100100);
    assert(pt_vsa100_irq_line(&card));
    put(0, 0x200004, 0x80100000);
    assert(!pt_vsa100_irq_line(&card));
    put(1, FB, 0);
    pt_vsa100_clock(&card, 1000000);
    assert(!pt_vsa100_irq_line(&card));
}
static void refusals(void) {
    /* The FIFO stops for nothing (b6-0106): a word that is no header is dropped alone, a packet the model refuses
     * whole; each is counted and marked, and the packet after it runs - here a write of clipLeftRight. */
    const uint32_t bad[] = {7, 1, 2, 3, 4, 5, 16, 32};
    for (unsigned j = 0; j < sizeof bad / sizeof bad[0]; j++) {
        fresh(1);
        uint32_t w[] = {bad[j], 0, 1 | (0x44u << 3) | (1u << 16), 0x500 + j}; /* 32, a jump of two words, takes the 0 */
        queued(w, 4);
        assert(pt_vsa100_service(&card, 10) == (bad[j] == 32 ? 2 : 3) && card.unknown[PT_VSA_CMD] == 1 &&
               card.fifo[0].fault);
        assert(card.r3[0x44] == 0x500 + j && rd(0, M + 0x44) == 0);
        assert(pt_vsa100_service(&card, 10) == 0 && card.unknown[PT_VSA_CMD] == 1);
    }
    fresh(1);
    uint32_t agp[] = {6, 0, 0, 0, 0, 1 | (0x44u << 3) | (1u << 16), 0x600};
    queued(agp, 7);
    assert(pt_vsa100_service(&card, 10) == 2 && card.unknown[PT_VSA_CMD] == 1 && card.r3[0x44] == 0x600);
    /* a header of more words than the FIFO holds: the same; one of more words than are queued waits for them */
    fresh(1);
    uint32_t much[] = {5 | 0x7ffffu << 3, 0, 0};
    queued(much, 3);
    assert(pt_vsa100_service(&card, 10) == 3 && card.unknown[PT_VSA_CMD] == 1 && rd(0, M + 0x44) == 0);
    /* a read pointer outside the FIFO: its words are dropped, the guest reads an empty FIFO and an idle card */
    fresh(1);
    uint32_t nop[] = {0, 0};
    queued(nop, 2);
    put(0, M + 0x2c, 0x1f00000);
    card.cmd[8 + 9] = 2; /* the depth: the write of the read pointer left the FIFO's words queued */
    assert(pt_vsa100_service(&card, 10) == 0 && card.unknown[PT_VSA_CMD] == 1 && rd(0, M + 0x44) == 0);
    assert(!(rd(0, 0) & 0x1a00));
    fresh(1);
    uint32_t part[] = {1 | (0x44u << 3) | (2u << 16), 0}; /* two writes, one queued: not dropped, it waits */
    queued(part, 2);
    assert(pt_vsa100_service(&card, 10) == 0 && !card.unknown[PT_VSA_CMD] && !card.fifo[0].fault);
    uint32_t cfg = 0x300;
    assert(pt_vsa100_mmio(&card, 0, M + 0x24, 4, 1, &cfg) == PT_VSA_REJECT);
    put(0, 0x10, 2); /* miscInit0 bit 1: the PCI FIFO only, the command FIFO keeps its registers */
    assert(rd(0, M + 0x44) != 0);
    put(0, 0x14, 1u << 19); /* miscInit1 bit 19: halts the command FIFO and resets its registers */
    put(0, 0x14, 0);
    assert(rd(0, M + 0x44) == 0 && !(rd(0, 0) & 0x1a00));
    /* A write the model refuses is dropped and the FIFO goes on: stopped, it hung Mac OS 9 (b6-135e). */
    fresh(1);
    uint32_t refused[] = {1 | (0x21u << 3) | (1u << 16), 0, 1 | (0x44u << 3) | (1u << 16), 0x12345};
    queued(refused, 4);
    assert(pt_vsa100_service(&card, 10) == 2 && card.unknown[PT_VSA_3D] == 1 && card.r3[0x44] == 0x12345);
    assert(!card.fifo[0].fault && rd(0, M + 0x44) == 0);
}
int main(void) {
    packed_fan();
    hardware_ring();
    regular_packets();
    control();
    hole_interrupt();
    refusals();
    puts("CMDFIFO: hardware and software rings, holes, arbitration, packets and PCI refusals passed");
    return 0;
}
