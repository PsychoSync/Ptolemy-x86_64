/* SPDX-License-Identifier: GPL-2.0-or-later */
/* One-shot Darwin PPC trap probe. Never resume an unrelated fault. */
#include <signal.h>
#include <sys/ucontext.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "core.h"

static volatile U fault, hits, signo, dar, dsisr, srr1, first, second;
static void trap(int n, siginfo_t *si, void *vp) {
    ucontext_t *uc=vp;
    (void)si;
    if (!fault || !uc || !uc->uc_mcontext || hits || uc->uc_mcontext->ss.srr0!=fault)
        _exit(70);
    signo=n;
    dar=uc->uc_mcontext->es.dar;
    dsisr=uc->uc_mcontext->es.dsisr;
    first=uc->uc_mcontext->ss.r6;
    second=uc->uc_mcontext->ss.r7;
    srr1=uc->uc_mcontext->ss.srr1;
    hits++;
    uc->uc_mcontext->ss.srr0=fault+4;
}

int main(void) {
    int page=getpagesize();
    U *slot=mmap(NULL,page,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_ANON|MAP_PRIVATE,-1,0);
    char *p=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_ANON|MAP_PRIVATE,-1,0);
    if (slot==MAP_FAILED || p==MAP_FAILED || mprotect(p+page,page,PROT_NONE)) return 2;
    U *word=(U *)(p+page-4);
    struct sigaction sa;
    memset(&sa,0,sizeof sa);
    sa.sa_sigaction=trap;
    sa.sa_flags=SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    int sigs[]={SIGILL,SIGTRAP,SIGBUS,SIGSEGV,SIGFPE};
    for (U i=0;i<sizeof sigs/sizeof *sigs;i++) if (sigaction(sigs[i],&sa,0)) return 2;
    /* r3 points to the last valid word. Load eight bytes with XER[BC]=8. */
    const U ops[]={0x7fe31808,0x0fe30000,0,0x80c30004,0x90c30004,0xbfc30000,0x7cc3042a};
    const char *names[]={"tw","twi","illegal","lwz","stw","stmw","lswx"};
    setvbuf(stdout,NULL,_IONBF,0);
    puts("case\thits\tsignal\tsrr1\tdar\tdsisr\tlast_word\tr6\tr7\tstatus");
    U error=0;
    for (U i=0;i<sizeof ops/sizeof *ops;i++) {
        *word=0x12345678;
        slot[0]=ops[i];slot[1]=0x4e800020;
        publish(slot,2);
        hits=signo=dar=dsisr=srr1=first=second=0;
        fault=(U)slot;
        __asm__ volatile("mr 3,%0; mtctr %1; li 0,0; li 6,8; mtxer 6; li 6,11; li 7,22; li 30,33; li 31,44; bctrl"
            ::"r"(word),"r"(slot):"r0","r3","r6","r7","r30","r31","xer","ctr","lr","memory");
        fault=0;
        U ok=hits==1 && (i<3 ? (signo==SIGILL || (i<2 && signo==SIGTRAP)) :
            ((signo==SIGBUS || signo==SIGSEGV) && dar==(U)(p+page)));
        if (i!=5 && *word!=0x12345678) ok=0;
        if (i!=6 && (first!=11 || second!=22)) ok=0;
        printf("%s\t%u\t%u\t%08x\t%08x\t%08x\t%08x\t%08x\t%08x\t%s\n",names[i],hits,signo,
               srr1,dar,dsisr,*word,first,second,ok?"PASS":"FAIL");
        error|=!ok;
    }
    return error;
}
