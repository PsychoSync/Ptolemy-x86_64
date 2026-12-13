/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Portable C interpreter execution backend for non-ARM64 hosts (e.g. x86_64 macOS). */
#if !defined(__arm64__) && !defined(__aarch64__)
#include "exec_backend.h"
#include "smp.h"
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { PT_INTERP_MAX_REGIONS = 32, PT_INTERP_PAGE_SIZE = 4096 };

typedef struct {
    void *host;
    uint64_t base;
    uint64_t size;
    int ro;
    uint8_t *page_prot;
    size_t npages;
    int active;
} PtInterpRegion;

extern int fp_fr_on;
#if !PT_EXEC_HAS_X86_64_JIT
int jit_stats_on = 0;
#endif

static CPU *cpus[PT_SMP_MAX];
static PT_CPU_LOCAL CPU *current_cpu;
static int num_cpus;
static _Atomic uint64_t vtimer_shift = 0;
static _Atomic uint64_t prot_gen = 1;
static _Atomic int active_regions = 0;
static void (*protect_cb)(void);
static pthread_mutex_t region_lock = PTHREAD_MUTEX_INITIALIZER;
static PtInterpRegion regions[PT_INTERP_MAX_REGIONS];

static CPU *alloc_cpu(void) {
    size_t bytes = (sizeof(CPU) + PT_INTERP_PAGE_SIZE - 1) & ~(size_t)(PT_INTERP_PAGE_SIZE - 1);
    void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) {
        perror("mmap CPU");
        exit(1);
    }
    return (CPU *)mem;
}

CPU *pt_hv_init(int sys) {
    (void)sys;
    memset(cpus, 0, sizeof cpus);
    num_cpus = 1;
    cpus[0] = alloc_cpu();
    current_cpu = cpus[0];
    fp_fr_on = !getenv("PT_FP_FR") || atoi(getenv("PT_FP_FR"));
    jit_stats_on = env_on("PT_STATS");
    ppc_icbi_map = NULL;
    return cpus[0];
}

CPU *pt_hv_add_cpu(void) {
    if (num_cpus >= PT_SMP_MAX) {
        fprintf(stderr, "exec_interp_stub: maximum CPUs (%d) exceeded\n", PT_SMP_MAX);
        exit(1);
    }
    cpus[num_cpus] = alloc_cpu();
    return cpus[num_cpus++];
}

void pt_hv_cpu_thread(int n) {
    current_cpu = (n >= 0 && n < PT_SMP_MAX) ? cpus[n] : NULL;
}

void pt_hv_map(void *host, uint32_t base, uint64_t size, int ro) {
    if (!size || (base & (PT_INTERP_PAGE_SIZE - 1)) || (size & (PT_INTERP_PAGE_SIZE - 1))) {
        fprintf(stderr, "exec_interp_stub: unaligned map 0x%x size 0x%llx\n", base, (unsigned long long)size);
        exit(1);
    }
    size_t npages = (size_t)(size / PT_INTERP_PAGE_SIZE);
    uint8_t *prot = calloc(npages, 1);
    if (!prot) {
        perror("calloc page_prot");
        exit(1);
    }
    memset(prot, ro ? 1 : 3, npages);

    pthread_mutex_lock(&region_lock);
    int slot = -1;
    for (int i = 0; i < PT_INTERP_MAX_REGIONS; i++) {
        if (!regions[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&region_lock);
        free(prot);
        fprintf(stderr, "exec_interp_stub: region table full\n");
        exit(1);
    }
    regions[slot] = (PtInterpRegion){
        .host = host,
        .base = base,
        .size = size,
        .ro = ro,
        .page_prot = prot,
        .npages = npages,
        .active = 1,
    };
    atomic_fetch_add(&active_regions, 1);
    atomic_fetch_add(&prot_gen, 1);
    void (*cb)(void) = protect_cb;
    pthread_mutex_unlock(&region_lock);
    if (cb)
        cb();
}

void pt_hv_unmap(uint32_t base, uint64_t size) {
    pthread_mutex_lock(&region_lock);
    void (*cb)(void) = NULL;
    for (int i = 0; i < PT_INTERP_MAX_REGIONS; i++) {
        if (regions[i].active && regions[i].base == base && regions[i].size == size) {
            free(regions[i].page_prot);
            memset(&regions[i], 0, sizeof regions[i]);
            atomic_fetch_sub(&active_regions, 1);
            atomic_fetch_add(&prot_gen, 1);
            cb = protect_cb;
            break;
        }
    }
    pthread_mutex_unlock(&region_lock);
    if (cb)
        cb();
}

int pt_hv_protect(uint64_t ipa, uint64_t size, unsigned prot) {
    if (!size || (ipa & (PT_INTERP_PAGE_SIZE - 1)) || (size & (PT_INTERP_PAGE_SIZE - 1)))
        return -1;
    int rc = -1;
    void (*cb)(void) = NULL;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_INTERP_MAX_REGIONS; i++) {
        PtInterpRegion *r = &regions[i];
        if (!r->active || ipa < r->base || ipa - r->base > r->size || size > r->size - (ipa - r->base))
            continue;
        size_t first = (size_t)((ipa - r->base) / PT_INTERP_PAGE_SIZE);
        size_t count = (size_t)(size / PT_INTERP_PAGE_SIZE);
        uint8_t val = (uint8_t)(prot & 3u);
        for (size_t k = 0; k < count; k++)
            r->page_prot[first + k] = val;
        atomic_fetch_add(&prot_gen, 1);
        cb = protect_cb;
        rc = 0;
        break;
    }
    pthread_mutex_unlock(&region_lock);
    if (cb)
        cb();
    return rc;
}

void pt_hv_set_protect_cb(void (*cb)(void)) {
    pthread_mutex_lock(&region_lock);
    protect_cb = cb;
    pthread_mutex_unlock(&region_lock);
}

int pt_hv_has_regions(void) {
    return atomic_load(&active_regions) > 0;
}

uint64_t pt_hv_prot_gen(void) {
    return atomic_load(&prot_gen);
}

unsigned pt_hv_page_prot(uint64_t ipa) {
    unsigned res = 0;
    pthread_mutex_lock(&region_lock);
    for (int i = 0; i < PT_INTERP_MAX_REGIONS; i++) {
        PtInterpRegion *r = &regions[i];
        if (!r->active || ipa < r->base || ipa - r->base >= r->size)
            continue;
        size_t idx = (size_t)((ipa - r->base) / PT_INTERP_PAGE_SIZE);
        res = r->page_prot[idx];
        break;
    }
    pthread_mutex_unlock(&region_lock);
    return res;
}

void pt_hv_vtimer_shift(uint64_t ns) {
    mach_timebase_info_data_t t;
    mach_timebase_info(&t);
    uint64_t ticks = (uint64_t)((unsigned __int128)ns * t.denom / t.numer);
    atomic_fetch_add(&vtimer_shift, ticks);
}

uint64_t pt_hv_cntvct(void) {
    return mach_absolute_time() - atomic_load(&vtimer_shift);
}

uint32_t pt_hv_mmio_ppc(uint32_t *lr) {
    if (lr)
        *lr = current_cpu ? current_cpu->lr : 0;
    return current_cpu ? current_cpu->pc : 0;
}

void pt_hv_stats(void) {
    if (!jit_stats_on)
        return;
    for (int i = 0; i < num_cpus; i++) {
        if (cpus[i])
            fprintf(stderr, "ptolemy: cpu%d executed %llu instructions\n", i,
                    (unsigned long long)cpus[i]->icount);
    }
#if PT_EXEC_HAS_X86_64_JIT
    pt_x64_jit_stats();
#endif
}

#if !PT_EXEC_HAS_X86_64_JIT
void jit_run(CPU *c) {
    current_cpu = c;
    while (!c->halted) {
        interp_step(c);
        if (!c->is970 && atomic_exchange(&c->irq, 0))
            ppc_irq(c);
    }
}

void jit_snap(void) {
}

void jit_prof_stall(uint64_t gap_ns) {
    (void)gap_ns;
}

void jit_prof_session(void) {
}
#endif
#endif
