/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <mach/mach_time.h>
#include <limits.h>

enum { ATOMS=5000000, ROUNDS=10000000, BATCH=1024, CLOCKS=4096, PASSES=200000 };
typedef unsigned word;
typedef unsigned long long ticks;
static word counter_storage[10], *counter, x[BATCH], y[BATCH];
static word reads[2][BATCH];
static word req, ack;
static ticks stamps[CLOCKS], last[2], backwards[2], cross_bad;
static long long lower=LLONG_MIN, upper=LLONG_MAX;
static unsigned long long bad[2], mismatches, outcomes[4];
static int cpus, failed, unresolved;
static volatile sig_atomic_t phase;
static mach_timebase_info_data_t scale;
static double ping_us;
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER, token=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t arrived=PTHREAD_COND_INITIALIZER, changed=PTHREAD_COND_INITIALIZER;
static unsigned generation, waiting, passes;

static void timeout(int sig) {
    const char msg[]="status\ttimeout\n";
    (void)sig;
    write(1,msg,sizeof msg-1);
    _exit(124);
}
static void check(int rc) {
    if(rc) { printf("pthread_error\t%d\nstatus\terror\n",rc); _exit(2); }
}
static void rendezvous(void) {
    unsigned g;
    check(pthread_mutex_lock(&gate));
    g=generation;
    if(++waiting==2) {
        waiting=0; ++generation;
        check(pthread_cond_signal(&arrived));
    } else while(g==generation) check(pthread_cond_wait(&arrived,&gate));
    check(pthread_mutex_unlock(&gate));
}
static inline void store(word *p,word v) {
    __asm__ volatile("stw %1,0(%0)"::"b"(p),"r"(v):"memory");
}
static inline word load(word *p) {
    word v;
    __asm__ volatile("lwz %0,0(%1)":"=r"(v):"b"(p):"memory");
    return v;
}
static inline void fence(void) { __asm__ volatile("sync":::"memory"); }
static inline void observe(word *p,word want,int ordered) {
    unsigned spins=0;
    for(;;) {
        word v=load(p);
        if(v==want) {
            if(ordered) __asm__ volatile("isync":::"memory");
            return;
        }
        if(++spins==64) { usleep(1); spins=0; }
    }
}
static inline ticks clockread(void) {
    word a,b,c;
    __asm__ volatile("isync\n1: mftbu %0\nmftb %1\nmftbu %2\ncmpw %0,%2\nbne- 1b\nisync"
        :"=&r"(a),"=&r"(b),"=&r"(c)::"cr0","memory");
    return ((ticks)a<<32)|b;
}
static ticks sample(unsigned id) {
    ticks now=clockread();
    backwards[id]+=now<last[id];
    last[id]=now;
    return now;
}
static void atomic_case(unsigned id,int adjacent) {
    word *p=counter+(adjacent?id:0);
    unsigned i;
    rendezvous();
    for(i=0;i<ATOMS;++i) {
        word v;
        __asm__ volatile("1: lwarx %0,0,%1\naddi %0,%0,1\nstwcx. %0,0,%1\nbne- 1b"
            :"=&b"(v):"b"(p):"cr0","memory");
    }
}
enum { SHARED, ADJACENT, MP, MP_RELAXED, MP_IO, SB, LB, TB, PING };
static void litmus(unsigned id,int which) {
    unsigned base,j,epoch=0;
    for(base=0;base<ROUNDS;base+=BATCH) {
        unsigned count=ROUNDS-base<BATCH?ROUNDS-base:BATCH;
        ++epoch;
        if(which==SB || which==LB) memset(id?y:x,0,count*sizeof(word));
        rendezvous();
        for(j=0;j<count;++j) {
            if(which==SB || which==LB) {
                word *own=id?y:x, *peer=id?x:y;
                if(which==SB) {
                    store(own+j,1);
                    fence();
                    reads[id][j]=load(peer+j);
                } else {
                    word v=load(peer+j);
                    fence();
                    store(own+j,1);
                    reads[id][j]=v;
                }
            } else if(id==0) {
                store(x+j,base+j+1);
                if(which==MP) fence();
                if(which==MP_IO) __asm__ volatile("eieio":::"memory");
                store(y+j,epoch);
            } else {
                observe(y+j,epoch,which!=MP_RELAXED);
                bad[id]+=load(x+j)!=base+j+1;
            }
        }
        if(which==SB || which==LB) {
            rendezvous();
            if(id==0) for(j=0;j<count;++j) {
                word a=reads[0][j], b=reads[1][j];
                if(a<=1 && b<=1) ++outcomes[2*a+b];
                else ++mismatches;
            }
        }
    }
}
static long long delta(ticks a,ticks b) {
    ticks d=a>b?a-b:b-a;
    if(d>(ticks)LLONG_MAX) return a>b?LLONG_MAX:LLONG_MIN;
    return a>=b?(long long)d:-(long long)d;
}
static void clocks(unsigned id) {
    unsigned i;
    rendezvous();
    for(i=0;i<CLOCKS;++i) {
        if(id==0) {
            ticks a=sample(0), b, c;
            fence(); store(&req,i+1);
            observe(&ack,i+1,1);
            c=sample(0); b=stamps[i];
            cross_bad+=(b<a)+(c<b);
            /* A samples on each side of B: B-C <= offset(B,A) <= B-A. */
            if(delta(b,c)>lower) lower=delta(b,c);
            if(delta(b,a)<upper) upper=delta(b,a);
        } else {
            observe(&req,i+1,1);
            stamps[i]=sample(1);
            fence(); store(&ack,i+1);
        }
    }
}
static void ping(unsigned id) {
    unsigned i;
    static uint64_t start;
    rendezvous();
    check(pthread_mutex_lock(&token));
    for(i=id;i<PASSES;i+=2) {
        while(passes!=i) check(pthread_cond_wait(&changed,&token));
        if(i==0) start=mach_absolute_time();
        ++passes;
        check(pthread_cond_signal(&changed));
    }
    if(id==0) {
        while(passes!=PASSES) check(pthread_cond_wait(&changed,&token));
        ping_us=(mach_absolute_time()-start)*(double)scale.numer/scale.denom/1000/PASSES;
    }
    check(pthread_mutex_unlock(&token));
}
static void *worker(void *arg) {
    unsigned id=(unsigned)(uintptr_t)arg;
    if(phase<=ADJACENT) atomic_case(id,phase==ADJACENT);
    else if(phase<=LB) litmus(id,phase);
    else if(phase==TB) clocks(id);
    else ping(id);
    return NULL;
}
/* Separate assembly function keeps the nonvolatile registers live across a yield. */
extern unsigned hold(unsigned tag, unsigned count, unsigned vmx);
static unsigned losses[4], vec;
static void *contexts(void *param) {
    unsigned id=(unsigned)(uintptr_t)param;
    losses[id]=hold(0x1030405u*(id+1),250000,vec);
    return NULL;
}
static void stress(void) {
    pthread_t th[4];
    size_t n=sizeof vec;
    int64_t hz=0;
    if(sysctlbyname("hw.optional.altivec",&vec,&n,NULL,0)) vec=0;
    n=sizeof hz;
    if(sysctlbyname("hw.tbfrequency",&hz,&n,NULL,0)) unresolved=1;
    if(n==4) hz=(uint64_t)hz>>32;
    if(hz<=0) unresolved=1;
    uint64_t t=mach_absolute_time();
    ticks a=clockread();
    usleep(250000);
    ticks b=clockread();
    double ns=(mach_absolute_time()-t)*(double)scale.numer/scale.denom;
    double rate=ns>0?(b-a)*1e9/ns:0;
    printf("tb_hz_expected\t%lld\ntb_hz_sample\t%.0f\ncontexts_vmx\t%u\n",hz,rate,vec);
    if(hz>0 && (rate<0.97*hz || rate>1.03*hz)) unresolved=1;
    for(unsigned i=0;i<4;++i) check(pthread_create(&th[i],NULL,contexts,(void *)(uintptr_t)i));
    for(unsigned i=0;i<4;++i) {
        check(pthread_join(th[i],NULL));
        printf("context_%u_errors\t%u\n",i,losses[i]);
        if(losses[i]) failed=1;
    }
}
int main(void) {
    const char *names[]={"smp-atomic.shared","smp-atomic.same_line","smp-mp",
        "smp-mp.no_barriers","smp-mp.eieio","smp-sb","smp-lb","smp-timebase","smp-pingpong"};
    int k;
    uint64_t began=mach_absolute_time();
    size_t size=sizeof cpus;
    setvbuf(stdout,NULL,_IONBF,0);
    signal(SIGALRM,timeout); alarm(240);
    if(sysctlbyname("hw.ncpu",&cpus,&size,NULL,0) || cpus<1 ||
       mach_timebase_info(&scale)!=0 || !scale.denom) {
        puts("status\tsetup_error"); return 2;
    }
    counter=(word *)(((uintptr_t)counter_storage+31) & ~(uintptr_t)31);
    printf("profile\tantiochus-smp-2\ncpu_count\t%d\n",cpus);
    for(k=0;k<=PING;++k) {
        pthread_t peer;
        ticks errors=0;
        const char *status;
        memset(outcomes,0,sizeof outcomes); mismatches=0;
        phase=k; bad[0]=bad[1]=0;
        memset(counter,0,2*sizeof *counter); memset(x,0,sizeof x); memset(y,0,sizeof y);
        printf("%s.begin\t1\n",names[k]);
        check(pthread_create(&peer,NULL,worker,(void *)(uintptr_t)1));
        worker(NULL); check(pthread_join(peer,NULL));
        if(k<=ADJACENT) {
            errors=(counter[0]!=(k?ATOMS:2*ATOMS))+(counter[1]!=(k?ATOMS:0));
            printf("%s.counter_0\t%u\n%s.counter_1\t%u\n",names[k],counter[0],names[k],counter[1]);
        } else if(k<=LB) {
            errors=bad[0]+bad[1]+(k==SB?mismatches+outcomes[0]:k==LB?mismatches+outcomes[3]:0);
            printf("%s.rounds\t%u\n",names[k],ROUNDS);
            if(k==LB) printf("lb_11\t%llu\n",outcomes[3]);
            if(k==SB) printf("sb_00\t%llu\nsb_01\t%llu\nsb_10\t%llu\nsb_11\t%llu\nunexpected_values\t%llu\n",outcomes[0],outcomes[1],outcomes[2],outcomes[3],mismatches);
        } else if(k==TB) {
            errors=backwards[0]+backwards[1]+cross_bad+(lower>upper);
            printf("cpu_placement\tscheduler_unpinned\nskew_limit_ticks\t9\nsamples\t%d\nlocal_backwards_0\t%llu\nlocal_backwards_1\t%llu\ncross_backwards\t%llu\n"
                   "offset_lower_ticks\t%lld\noffset_upper_ticks\t%lld\n",CLOCKS,backwards[0],backwards[1],cross_bad,lower,upper);
            unresolved=cpus>1 && (lower < -9 || upper > 9);
        } else {
            errors=(passes!=PASSES || !(ping_us>0));
            printf("transfers\t%u\nmean_transfer_us\t%.4f\n",passes,ping_us);
        }
        status=k==MP_RELAXED?"info":errors?"fail":k==TB && unresolved?"inconclusive":"pass";
        if(errors && k!=MP_RELAXED) failed=1;
        printf("%s.violations\t%llu\n%s\t%s\n",names[k],errors,names[k],status);
    }
    stress();
    printf("elapsed_seconds\t%.6f\n",(mach_absolute_time()-began)*(double)scale.numer/scale.denom/1e9);
    alarm(0);
    printf("status\t%s\n",failed?"fail":unresolved?"inconclusive":"pass");
    return failed?1:unresolved?3:0;
}
