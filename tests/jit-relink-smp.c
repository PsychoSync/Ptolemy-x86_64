/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Apple Silicon fixture: the writer invalidates and republishes a block. A second
 * thread executes through retained links after each publication and each kill. */
#include "jit-test.h"
#include <stdatomic.h>
#include <unistd.h>

enum { N = 8192 };
static _Atomic int phase, ack;
static uint32_t *code;

static void *reader(void *unused) {
    (void)unused;
    pthread_jit_write_protect_np(1);
    for (int k = 1; k <= 2 * N; k++) {
        while (atomic_load_explicit(&phase, memory_order_acquire) != k)
            ;
        __asm__ volatile("isb" ::: "memory");
        int i = (k - 1) / 2;
        unsigned want = k & 1 ? i : 65535;
        for (int j = 0; j < 3; ++j) {
            int which = j == 0 ? 0 : j == 1 ? i / 2 : i;
            unsigned (*entry)(void) = (unsigned (*)(void))(code + 4 * which);
            assert(entry() == want);
        }
        atomic_store_explicit(&ack, k, memory_order_release);
    }
    return NULL;
}
static void publish(int k) {
    atomic_store_explicit(&phase, k, memory_order_release);
    while (atomic_load_explicit(&ack, memory_order_acquire) != k)
        ;
}
int main(void) {
    alarm(30);
    const size_t size = N * 16;
    code = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    assert(code != MAP_FAILED);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, reader, NULL));
    pthread_jit_write_protect_np(0);
    gen = 1;
    for (int i = 0; i < N; ++i) {
        uint32_t *p = code + 4 * i;
        p[0] = 0x52800000 | (unsigned)i << 5;  /* mov w0, #i */
        p[2] = 0x529fffe0;                   /* mov w0, #65535 */
        p[1] = p[3] = 0xd65f03c0;            /* ret */
        __builtin___clear_cache((char *)p, (char *)(p + 4));
        link_old_entries(0x400, 1, p);
        blk[i].key = 0x400;
        blk[i].ppg = 1;
        blk[i].code = p;
        blk[i].dead = p + 2;
        ++nblk;
        publish(2 * i + 1);
        kill_block(i);
        publish(2 * i + 2);
    }
    assert(!pthread_join(thread, NULL));
    pthread_jit_write_protect_np(1);
    assert(!munmap(code, size));
    puts("PASS 8192 publications + 8192 invalidations, 49152 native calls on the reader thread");
    return 0;
}
