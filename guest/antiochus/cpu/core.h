/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Trusted, generator-built packets only. No files, helpers or relocations in the freestanding entry. */
typedef unsigned U;
enum { State=300, MaxOps=192, Guard=0x51afed27, End=0x41454e44 };

static __inline__ __attribute__((always_inline)) void publish(U *p,U n) {
    /* Include the last line when the first word is at page end. */
    U lead=((U)p>>2)&3;
    p-=lead;
    n+=lead;
    for (U i=0;i<n;i+=4) __asm__ volatile ("dcbst 0,%0"::"r"(p+i):"memory");
    __asm__ volatile ("sync":::"memory");
    for (U i=0;i<n;i+=4) __asm__ volatile ("icbi 0,%0"::"r"(p+i):"memory");
    __asm__ volatile ("sync; isync":::"memory");
}

static __inline__ __attribute__((always_inline)) U jump(U *from,U *to) {
    return 0x48000000u|(((U)to-(U)from)&0x03fffffc);
}

static __inline__ __attribute__((always_inline)) void invoke(U *entry,U *state) {
    /* The capsule restores r2, LR (to this call site), CTR, CR, XER and all registers. */
    __asm__ volatile ("mr 3,%0; mtctr %1; bctrl"::"r"(state),"r"(entry):"r3","ctr","lr","memory");
}

static __inline__ __attribute__((always_inline)) U stamp(void) {
    U t;
    __asm__ volatile ("mftb %0":"=r"(t)::"memory");
    return t;
}

/* Layout in pages: prelude, guard, two slot pages, return, guard, crossing memory. */
U bench(const U *in, U *base, U *out, U cap) {
    U *start=out, *post=base+4096, *mem=base+0x6f80/4;
    const U *p=in+16, *end=in+in[7];
    U n=in[2],a=in[4],b=in[5],rounds=in[6];
    if (in[0]!=0x41435031 || in[1]!=1 || !n || !a || !b || a>=1024 || b>=1024 ||
        !rounds || rounds>64 || cap<32 || in[7]<16+a+b+State) return 0;
    for (U i=0;i<16;i++) *out++=in[i];
    *out++=(U)base;
    for (U i=0;i<a;i++) base[i]=*p++;
    for (U i=0;i<b;i++) post[i]=*p++;
    publish(post,b);
    const U *background=p;
    p+=State;
    U initial[State] __attribute__((aligned(16)));
    U first[State] __attribute__((aligned(16)));
    U box[State+8] __attribute__((aligned(16)));
    U *live=box+4;
    for (U id=0;id<n;id++) {
        if (p+3>end || (U)(out-start)+2*State+20>=cap) return 0;
        U len=*p++, flags=*p++, changes=*p++;
        if (!len || len>MaxOps || changes>State || p+len+2*changes>end) return 0;
        const U *ins=p;
        p+=len;
        for (U i=0;i<State;i++) initial[i]=background[i];
        for (U i=0;i<changes;i++) {
            U k=*p++;
            if (k>=State) return 0;
            initial[k]=*p++;
        }
        U mismatch=0, firstWord=0, unexpected=0, pass=0, failAt=0;
        U t0=stamp();
        for (U pos=0;pos<3;pos++) {
            U *entry=base+(pos==2?3071:2048), *slot=entry+(pos==1?3:0);
            base[a]=jump(base+a,entry);
            for (U *q=entry;q<slot;q++) *q=0x60000000u;
            for (U j=0;j<len;j++) slot[j]=ins[j];
            slot[len]=jump(slot+len,post);
            publish(entry,(U)(slot+len+1-entry));
            publish(base,a+1);
            for (U it=0;it<(pos?1:rounds+1);it++) {
                mem[-1]=mem[64]=Guard;
                for (U j=0;j<4;j++) box[j]=live[State+j]=Guard;
                for (U j=0;j<State;j++) live[j]=initial[j];
                for (U j=0;j<64;j++) mem[j]=initial[236+j];
                live[27]+=(U)mem;
                if (flags&1) live[226]+=(U)slot;
                if (flags&2) live[227]+=(U)slot;
                invoke(base,live);
                for (U j=0;j<4;j++) if (box[j]!=Guard || live[State+j]!=Guard) return 0;
                if (mem[-1]!=Guard || mem[64]!=Guard || live[231]) return 0;
                live[1]=0;
                live[27]-=(U)mem;
                if (flags&1) live[226]-=(U)slot;
                if (flags&2) live[227]-=(U)slot;
                live[228]=0; /* mffs defines the low word only. */
                if (flags&4) live[5]=0; /* timebase is observed separately */
                for (U j=0;j<64;j++) live[236+j]=mem[j];
                for (U j=0;j<State;j++) {
                    if (!pass) first[j]=live[j];
                    else if (live[j]!=first[j] && !mismatch) {
                        mismatch=1;firstWord=j;unexpected=live[j];failAt=pass;
                    }
                }
                pass++;
            }
        }
        *out++=id; *out++=pass; *out++=stamp()-t0;
        *out++=failAt; *out++=firstWord; *out++=unexpected;
        U *count=out++;
        for (U j=0;j<State;j++) if (first[j]!=initial[j]) {*out++=j;*out++=first[j];}
        *count=(U)(out-count-1)/2;
    }
    if (p!=end) return 0;
    *out++=End;
    return 4*(U)(out-start);
}
