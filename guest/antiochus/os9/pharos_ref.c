/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Independent pixel-centre rasterizer for the submitted triangles. */
#include "pharos.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
static float depth[AREA];
#ifdef PT_LEGACY
static float smaller(float a,float b) {return a<b?a:b;}
static float larger(float a,float b) {return a>b?a:b;}
#define fminf smaller
#define fmaxf larger
#define fabsf(x) ((float)fabs(x))
#endif
static int texel(float u) {
    int i=(int)(u*TILE);
    return i<0?0:i>=TILE?TILE-1:i;
}
static void raster(int n,RGB *dst,float ox,float oy) {
    memset(dst,0,AREA*sizeof *dst);
    for (int i=0;i<AREA;i++) depth[i]=1;
    for (int i=0;i<n;i++) {
        PV a=faces[i].p[0],b=faces[i].p[1],c=faces[i].p[2];
        int l=(int)fminf(a.x,fminf(b.x,c.x)),r=(int)fmaxf(a.x,fmaxf(b.x,c.x));
        int t=(int)fminf(a.y,fminf(b.y,c.y)),d=(int)fmaxf(a.y,fmaxf(b.y,c.y));
        float den=(b.y-c.y)*(a.x-c.x)+(c.x-b.x)*(a.y-c.y);
        if (fabsf(den)<.001f) continue;
        float inv=1/den;
        for (int y=t;y<=d;y++) for (int x=l;x<=r;x++) {
            float u=x+ox-c.x,v=y+oy-c.y;
            float s=((b.y-c.y)*u+(c.x-b.x)*v)*inv;
            float j=((c.y-a.y)*u+(a.x-c.x)*v)*inv;
            float k=1-s-j;
            if (s<0 || j<0 || k<0) continue;
            int at=y*PW+x;
#define MIX(ch) (s*a.ch+j*b.ch+k*c.ch)
            float z=c.z+s*(a.z-c.z)+j*(b.z-c.z);
            if (z>=depth[at]) continue;
            depth[at]=z;
            float intensity=1;
            if (faces[i].material==MASONRY) {
                float q=MIX(q);
                int tx=texel((s*a.u*a.q+j*b.u*b.q+k*c.u*c.q)/q);
                int ty=texel((s*a.v*a.q+j*b.v*b.q+k*c.v*c.q)/q);
                intensity=tile[ty*TILE+tx].r/255.f;
            }
            float alpha=faces[i].material==GLASS?MIX(a)/255.f:1;
#define CHANNEL(ch) (uint8_t)(.5f+alpha*intensity*MIX(ch)+(1-alpha)*dst[at].ch)
            dst[at]=(RGB){CHANNEL(r),CHANNEL(g),CHANNEL(b)};
#undef CHANNEL
#undef MIX
        }
    }
}
static unsigned delta(RGB a,RGB b) {
    unsigned v=abs(a.r-b.r),g=abs(a.g-b.g),z=abs(a.b-b.b);
    if (v<g) v=g;
    return v>z?v:z;
}
static int nearby(RGB p,const RGB *b,int x,int y) {
    for (int v=y-1;v<=y+1;v++) for (int u=x-1;u<=x+1;u++)
        if ((unsigned)v<PH && (unsigned)u<PW && delta(p,b[v*PW+u])<=14) return 1;
    return 0;
}
Damage damage(const RGB *a,const RGB *b) {
    Damage d={0};
    unsigned cells[(PW/16)*(PH/16)]={0};
    for (int i=0;i<AREA;i++) {
        unsigned e=delta(a[i],b[i]);
        if (e>d.peak) d.peak=e;
        if (e<=14) continue;
        d.raw++;
        int x=i%PW,y=i/PW;
        if (nearby(a[i],b,x,y) && nearby(b[i],a,x,y)) continue;
        d.bad++;
        unsigned n=++cells[y/16*(PW/16)+x/16];
        if (n>d.block) d.block=n;
    }
    for (int i=0;i<20;i++) {
        int p=(PH-10)*PW+254+7*i;
        if (delta(a[p],b[p])>14) d.marker++;
    }
    return d;
}
int damaged(Damage d) {
    return d.marker || d.block>=32 || d.bad>AREA/200 || d.raw>AREA/16;
}
/* Four coverage samples, reflected sky, a separable bright pass and lens falloff. */
static RGB work[AREA],bloom[AREA];
static uint16_t sums[AREA][3];
static uint8_t wet[AREA];
static int bound(int x,int n) {return x<0?0:x<n?x:n-1;}
static uint8_t byte(float x) {return (uint8_t)bound((int)(x+.5f),256);}
static int bright(int x) {return x>153?x-153:0;}
void reference(int n,RGB *dst) {
    if (!ultra) {raster(n,dst,.5f,.5f);return;}
    memset(sums,0,sizeof sums);
    memset(wet,0,sizeof wet);
    for (int j=0;j<4;j++) {
        raster(n,work,.25f+.5f*(j&1),.25f+.5f*(j>>1));
        for (int i=0;i<AREA;i++) {
            sums[i][0]+=work[i].r; sums[i][1]+=work[i].g; sums[i][2]+=work[i].b;
            if (depth[i]>.97f && depth[i]<.99f) wet[i]++;
        }
    }
    for (int i=0;i<AREA;i++)
        work[i]=(RGB){(sums[i][0]+2)/4,(sums[i][1]+2)/4,(sums[i][2]+2)/4};
    for (int i=0;i<AREA;i++) {
        int x=i%PW,y=i/PW;
        RGB a=work[i];
        if (wet[i]>2) {
            RGB w=waves[((PH-1-y+sceneFrame)&63)*64+((x+sceneFrame)&63)];
            int hy=2*(PH-waterline)-1-y-(w.g-3);
            RGB b=work[bound(hy,PH)*PW+bound(x+w.r-8,PW)];
            a=(RGB){byte(.61f*a.r+.39f*b.r),byte(.61f*a.g+.39f*b.g),byte(.61f*a.b+.39f*b.b)};
        }
        dst[i]=a;
    }
    static const int weights[]={1,4,6,4,1};
    for (int i=0;i<AREA;i++) {
        int r=0,g=0,b=0;
        for (int j=-2;j<=2;j++) {
            RGB a=dst[i/PW*PW+bound(i%PW+2*j,PW)];
            int w=weights[j+2];
            r+=bright(a.r)*w;g+=bright(a.g)*w;b+=bright(a.b)*w;
        }
        bloom[i]=(RGB){(r+8)/16,(g+8)/16,(b+8)/16};
    }
    for (int i=0;i<AREA;i++) {
        float u=(i%PW+.5f)/PW-.5f,v=(i/PW+.5f)/PH-.5f;
        float lens=1-.56f*(u*u+v*v);
        int r=0,g=0,b=0;
        for (int j=-2;j<=2;j++) {
            RGB a=bloom[bound(i/PW+2*j,PH)*PW+i%PW];
            int w=weights[j+2];
            r+=a.r*w;g+=a.g*w;b+=a.b*w;
        }
        dst[i]=(RGB){byte((dst[i].r+r*.075f)*lens),byte((dst[i].g+g*.075f)*lens),
                     byte((dst[i].b+b*.075f)*lens)};
    }
}
