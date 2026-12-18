/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Each invocation measures a single named workload. No UI, no network. */
#include <math.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <sys/mman.h>
#ifdef FFT
#include <Accelerate/Accelerate.h>
#endif
static mach_timebase_info_data_t scale;
static uint64_t start;
static void begin(void) { start=mach_absolute_time(); }
static void report(const char *key,unsigned count,unsigned value) {
    double ns=(mach_absolute_time()-start)*(double)scale.numer/scale.denom;
    printf("%s\t%u\t%.4f\t%08x\n",key,count,ns/count,value);
}
#ifdef FFT
static float v[6][512] __attribute__((aligned(64)));
static float input(unsigned k) { return (float)((k*31+7)%113)/113.f-.5f; }
int main(void) {
    if(mach_timebase_info(&scale) || !scale.denom) return 2;
    FFTSetup setup=vDSP_create_fftsetup(10,0);
    if (!setup) return 2;
    DSPSplitComplex a={v[0],v[1]},b={v[2],v[3]},t={v[4],v[5]};
    for(unsigned k=0;k<1024;k++) v[k&1][k/2]=input(k);
    for(unsigned r=0;r<8;r++) {
        begin();
        for(unsigned k=0;k<4096;k++) vDSP_fft_zropt(setup,&a,1,&b,1,&t,10,1);
        report(r?"fft1024":"warm",4096,r);
    }
    vDSP_destroy_fftsetup(setup);
    double max=0;
    for(unsigned i=0;i<=512;i++) {
        double re=0,im=0;
        for(unsigned j=0;j<1024;j++) {
            double x=6.283185307179586*i*j/1024;
            re+=input(j)*cos(x);im-=input(j)*sin(x);
        }
        double e=hypot((i==512?v[3][0]:v[2][i])-2*re,(i&&i!=512?v[3][i]:0)-2*im);
        if(!isfinite(e)) return 1;
        if(e>max) max=e;
    }
    printf("max_error\t%.9g\n",max);
    return max>=.001;
}
#else
static volatile sig_atomic_t delivered;
static void handler(int sig) { (void)sig; delivered++; }
static int cmp(const void *a,const void *b) {
    unsigned x=*(const unsigned *)a,y=*(const unsigned *)b;
    return (x>y)-(x<y);
}
static unsigned op0(unsigned v) { return v*31+17; }
static unsigned op1(unsigned v) { return v*7919^0x811c9dc5u; }
static unsigned (*volatile methods[2])(unsigned)={op0,op1};
static unsigned a[4096],b[4096];
static uint32_t bits(float f) { unsigned u;memcpy(&u,&f,4);return u; }
static double normal(double x) {
    double y;
    __asm__ volatile("frsqrte %0,%1":"=f"(y):"f"(x));
    return y*(1.5-.5*x*y*y);
}
int main(int argc,char **argv) {
    if(argc!=2 || mach_timebase_info(&scale) || !scale.denom) return 2;
    const char *key=argv[1];
    if(signal(SIGUSR1,handler)==SIG_ERR) return 2;
    puts("case\tunits\tns_per_unit\tcheck");
    for(unsigned rep=0;rep<8;rep++) {
        unsigned n=262144,v=0;
        double sum=0;
        for(unsigned i=0;i<4096;i++) a[i]=(7919*i+7)*2654435761u;
        memcpy(b,a,sizeof a);
        char *s=(char *)a,*t=(char *)b;
        memset(s,65,4095);s[4095]=0;memcpy(t,s,4096);
#define IS(k) (!strcmp(key,k))
        if(IS("copy") || IS("fill") || IS("strlen") || IS("strcmp")) {
            int f=IS("fill"),c=IS("copy"),l=IS("strlen");
            n=8192;
            begin();
            for(unsigned i=0;i<n;i++) {
                if(f) memset(b,i,4096);
                else if(c) memcpy(b,a,4096);
                else if(l) v+=strlen(s);
                else v+=strcmp(s,t);
            }
            v^=b[0];
            n*=4096;
        } else if(IS("crc") || IS("hash")) {
            int crc=IS("crc");v=~0u;
            begin();
            for(unsigned i=0;i<n;i++) {
                v^=(unsigned char)s[4096+(i&4095)];
                if(crc) for(int j=0;j<8;j++) v=(v>>1)^(0xedb88320u&-(v&1));
                else v*=16777619u;
            }
        } else if(IS("sort")) {
            n=64;
            begin();
            for(unsigned i=0;i<n;i++) {memcpy(b,a,sizeof a);qsort(b,4096,4,cmp);v^=b[4095-i];}
        } else if(IS("dispatch") || IS("cache") || IS("virtual")) {
            static void *const jump[]={&&a0,&&a1,&&a2,&&a3};
            int sw=IS("dispatch"),lookup=IS("cache");
            begin();
            for(unsigned i=0;i<n;i++) {
                unsigned k=a[1024+((v+i)&1023)];
                if(sw) {
                    goto *jump[k&3];
a0:                 v+=i;continue;
a1:                 v=op0(v);continue;
a2:                 v^=k;continue;
a3:                 v=op1(v);continue;
                }
                if(lookup && b[k&4095]!=k) b[k&4095]=k;
                v=methods[(lookup?b[k&4095]:k)&1](v);
            }
        } else if(IS("matrix")) {
            float m[16],u[16],z[16];
            for(int i=0;i<16;i++) {m[i]=i*.125f;u[i]=(i%5)*.25f;}
            n=32768;
            begin();
            for(unsigned q=0;q<n;q++) {
                m[0]=(float)(q&15);
                for(int i=0;i<16;i++) {
                    z[i]=0;
                    for(int j=0;j<4;j++) z[i]+=m[(i&12)+j]*u[(i&3)+4*j];
                }
                v^=bits(z[(q>>4)&15])+q;
            }
        } else if(IS("normalize") || IS("trig") || IS("dot")) {
            int norm=IS("normalize"),dot=IS("dot");
            begin();
            for(unsigned i=0;i<n;i++) {
                double x=.125+(a[1024+(i&1023)]&255)*.005;
                sum+=norm?normal(x):dot?x*(double)b[2048+(i&1023)]:sin(x)+cos(x);
            }
            if(!isfinite(sum))return 1;
            v=bits((float)sum);
        } else if(IS("signal") || IS("syscall")) {
            int sig=IS("signal");
            n=4096;delivered=0;
            begin();
            for(unsigned i=0;i<n;i++) {
                if(sig) {if(kill(getpid(),SIGUSR1)) return 2;}
                else if(write(1,"",0)!=0) return 2;
            }
            if(sig && delivered!=(sig_atomic_t)n) return 1;
            v=delivered;
        } else if(IS("touch") || IS("protect")) {
            int prot=IS("protect"),pg=getpagesize();
            n=512;
            volatile char *area=mmap(NULL,n*pg,PROT_READ|PROT_WRITE,MAP_ANON|MAP_PRIVATE,-1,0);
            if(area==MAP_FAILED)return 2;
            begin();
            for(unsigned i=0;i<n;i++) {
                if(prot) {if(mprotect((void *)(area+i*pg),pg,PROT_READ)) return 2;}
                else {area[i*pg]=i;v+=area[i*pg];}
            }
            report(rep?key:"warm",n,v);
            munmap((void *)area,n*pg);
            continue;
        } else return 2;
        report(rep?key:"warm",n,v);
    }
    return 0;
}
#endif
