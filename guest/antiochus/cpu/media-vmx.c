/* SPDX-License-Identifier: GPL-2.0-or-later */
/* G4 only. 16 pixels or 8 samples, verified with an independent scalar expression. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <mach/mach_time.h>
typedef unsigned char U8 __attribute__((vector_size(16)));
typedef signed short I16 __attribute__((vector_size(16)));
typedef unsigned short U16 __attribute__((vector_size(16)));
#define PAIR(name,op,out,in,arg) static inline out name(in a,arg b) { out v; __asm__(#op " %0,%1,%2":"=v"(v):"v"(a),"v"(b)); return v; }
PAIR(vec_avg,vavgub,U8,U8,U8)
PAIR(vec_max,vmaxub,U8,U8,U8)
PAIR(vec_min,vminub,U8,U8,U8)
PAIR(vec_mergeh,vmrghb,U8,U8,U8)
PAIR(vec_mergel,vmrglb,U8,U8,U8)
PAIR(vec_pack,vpkuhum,U8,U16,U16)
PAIR(vec_sr,vsrh,U16,U16,U16)
PAIR(vec_sra,vsrah,I16,I16,U16)
PAIR(vec_packsu,vpkshus,U8,I16,I16)
PAIR(vec_adds,vaddshs,I16,I16,I16)
static inline U16 muladd(U16 a,U16 b,U16 c) {
    U16 v;
    __asm__("vmladduhm %0,%1,%2,%3":"=v"(v):"v"(a),"v"(b),"v"(c));
    return v;
}
#define HALF(v) {v,v,v,v,v,v,v,v}
static U8 a[256],b[256],dst[256];
static I16 pcm[256],mix[256],out[256];
static int clamp(int n,int lo,int hi) {return n<lo?lo:n>hi?hi:n;}
int main(int argc,char **argv) {
    if(argc!=2) return 2;
    const char *names[]={"motion","sad","alpha","audio","yuv"};
    int k=0;
    while(k<5 && strcmp(argv[1],names[k])) k++;
    if(k==5) return 2;
    mach_timebase_info_data_t tb;
    if(mach_timebase_info(&tb) || !tb.denom) return 2;
    for(unsigned i=0;i<4096;i++) {
        ((unsigned char *)a)[i]=(i*131+5)&255;
        ((unsigned char *)b)[i]=(i*79+17)&255;
        if(i<2048) {
            ((short *)pcm)[i]=(int)(i*1307%65536)-32768;
            ((short *)mix)[i]=(int)(i*1777%65536)-32768;
        }
    }
    U8 zero={0};
    U16 wt=HALF(192), inv=HALF(64), shift=HALF(8);
    I16 cr=HALF(128);
    for(unsigned rep=0;rep<8;rep++) {
        uint64_t t=mach_absolute_time();
        for(unsigned j=0;j<2048;j++) {
            for(unsigned i=0;i<256;i++) {
                U8 x=a[i],y=b[i];
                if(k==0) dst[i]=vec_avg(x,y);
                if(k==1) dst[i]=vec_max(x,y)-vec_min(x,y);
                if(k==2) {
                    U16 h=(U16)vec_mergeh(zero,x),l=(U16)vec_mergel(zero,x);
                    U16 u=(U16)vec_mergeh(zero,y),v=(U16)vec_mergel(zero,y);
                    dst[i]=vec_pack(vec_sr(muladd(h,wt,muladd(u,inv,(U16)cr)),shift),
                                    vec_sr(muladd(l,wt,muladd(v,inv,(U16)cr)),shift));
                }
                if(k==3) out[i]=vec_adds(pcm[i],mix[i]);
                if(k==4) {
                    /* Y + 1.375*(Cr-128), red channel of a fixed YUV pipeline. */
                    I16 h=(I16)vec_mergeh(zero,x),l=(I16)vec_mergel(zero,x);
                    I16 u=(I16)vec_mergeh(zero,y)-cr,v=(I16)vec_mergel(zero,y)-cr;
                    U16 coeff=HALF(11);
                    U16 bits=HALF(3);
                    dst[i]=vec_packsu(h+vec_sra((I16)muladd((U16)u,coeff,(U16)zero),bits),
                                      l+vec_sra((I16)muladd((U16)v,coeff,(U16)zero),bits));
                }
            }
            __asm__ volatile("":::"memory");
        }
        double elapsed=(mach_absolute_time()-t)*(double)tb.numer/tb.denom;
        unsigned sum=0;
        for(int i=0;i<(k==3?2048:4096);i++) {
            int x=((unsigned char *)a)[i],y=((unsigned char *)b)[i];
            int expect=k==0?(x+y+1)/2:k==1?(x>y?x-y:y-x):k==2?(192*x+64*y+128)/256:
                k==3?clamp(((short *)pcm)[i]+((short *)mix)[i],-32768,32767):clamp(x+((11*(y-128))>>3),0,255);
            int actual=k==3?((short *)out)[i]:((unsigned char *)dst)[i];
            if(actual!=expect)return 1;
            sum+=(unsigned)actual;
        }
        printf("%s\t524288\t%.5f\t%08x\n",rep?names[k]:"warm",elapsed/524288,sum);
    }
    return 0;
}
