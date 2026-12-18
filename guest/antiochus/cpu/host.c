/* SPDX-License-Identifier: GPL-2.0-or-later */
/* No OS, kernel or device. Load the exact static image for the native host fixture. */
#include "ppc.h"
#include <stdio.h>
#include <sys/mman.h>
#include <assert.h>

static CPU cpu;
static unsigned words(const void *p) {
    unsigned w;
    memcpy(&w,p,4);
    return __builtin_bswap32(w);
}
int sys_call(CPU *c) {
    if (c->gpr[0]==4) {
        assert(c->gpr[3]==1 && c->gpr[4]==0x19000000 && c->gpr[5]<=0x1000000);
        c->gpr[3]=fwrite(c->mem+c->gpr[4],1,c->gpr[5],stdout);
        c->gpr[4]=0;
        c->pc+=4;
        return 0;
    }
    assert(c->gpr[0]==1);
    c->halted=1;c->exit_code=c->gpr[3];
    return 1;
}

int main(int argc,char **argv) {
    assert(argc==2);
    FILE *f=fopen(argv[1],"rb");
    assert(f);
    unsigned char head[4096];
    assert(fread(head,1,sizeof head,f)==sizeof head && words(head)==0xfeedface);
    cpu.mem=cpu.vbase=mmap(NULL,1ULL<<32,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(cpu.mem!=MAP_FAILED);
    for (unsigned i=28;i<28+words(head+20);i+=words(head+i+4)) {
        assert(i<4096 && words(head+i+4)>0);
        if (words(head+i)==5) cpu.pc=words(head+i+16);
        if (words(head+i)!=1) continue;
        unsigned va=words(head+i+24),off=words(head+i+32),n=words(head+i+36);
        assert((uint64_t)va+n<=1ULL<<32);
        if (n) {assert(!fseek(f,off,SEEK_SET));assert(fread(cpu.mem+va,1,n,f)==n);}
    }
    fclose(f);
    cpu.preg[0]=(PRegion){0,1ULL<<32,cpu.mem,0}; cpu.npreg=1;
    cpu.gpr[1]=0x10000000;
    cpu.msr=MSR_FP|MSR_PR;
    cpu.spr[287]=0x00080301;
    if (words(cpu.mem+0x100000c)) {cpu.msr|=MSR_VEC;cpu.spr[287]=0x80030102;}
    cpu.exit_code=3;
#ifdef HOST_JIT
    jit_run(&cpu);
#else
    for (uint64_t steps=0;!cpu.halted && steps<12000000000ull;steps++) {
        if (interp_step(&cpu)) break;
    }
#endif
    fprintf(stderr,"stand: pc=%08x rc=%d instructions=%llu\n",cpu.pc,cpu.exit_code,(unsigned long long)cpu.icount);
    return cpu.exit_code;
}
