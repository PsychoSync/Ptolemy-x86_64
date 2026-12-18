/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Pharos. World units are metres, projected UVs are unweighted, RGB is 0..255. */
#include "pharos.h"
#include <math.h>
#include <string.h>
#ifdef PT_LEGACY
/* The earliest systems lack a number of single-precision libm symbols. */
#define sinf(x) ((float)sin(x))
#define cosf(x) ((float)cos(x))
#define fabsf(x) ((float)fabs(x))
#define sqrtf(x) ((float)sqrt(x))
#define fmodf(x,y) ((float)fmod(x,y))
#endif
typedef unsigned Color;
enum { LIMIT=8700 };
Face faces[LIMIT];
RGB tile[TILE*TILE];
static int count, overflow;
static float eye, distance, height, horizon, phase, pan, sun, night;
static unsigned seed;
int ultra,sceneFrame,waterline;
RGB waves[TILE*TILE];
static float rnd(void) {
    seed=1664525u*seed+1013904223u;
    return (seed>>8)*(1.f/16777216);
}
static float sat(float v) { return v<0?0:v>1?1:v; }
static Color tint(Color a,Color b,float t) {
    unsigned c=0;
    int k=(int)(sat(t)*256);
    for (int i=0;i<=16;i+=8)
        c|=((((a>>i)&255)*(256-k)+((b>>i)&255)*k)>>8)<<i;
    return c;
}
static Color shade(Color c,float light) {return tint(0,c,light);}
static PV pt(float x,float y,float z,Color c) {
    return (PV){x,y,z,1,c>>16,(c>>8)&255,c&255,255,0,0};
}
static PV world(float x,float y,float z,Color c) {
    float q=1/(z+distance);
    PV p=pt(pan+(x-eye)*455*q,horizon+(height-y)*455*q,1-3*q,
            tint(c,0x916888,.35f*sat((z-6)/36)));
    p.q=3*q;
    return p;
}
static PV between(PV a,PV b,float t) {
    float s=1-t,q=s*a.q+t*b.q;
    return (PV){s*a.x+t*b.x,s*a.y+t*b.y,s*a.z+t*b.z,q,s*a.r+t*b.r,s*a.g+t*b.g,
        s*a.b+t*b.b,s*a.a+t*b.a,(s*a.u*a.q+t*b.u*b.q)/q,(s*a.v*a.q+t*b.v*b.q)/q};
}
static void emit(PV a,PV b,PV c,int material) {
    if (count>=LIMIT) {overflow=1;return;}
    if (fabsf((b.x-a.x)*(c.y-a.y)-(c.x-a.x)*(b.y-a.y))<.003f) return;
    faces[count++]=(Face){{a,b,c},material};
}
/* Clip before dispatch. RAVE requires all vertices inside the drawable. */
static float edge(PV p,int side) {
    switch(side) {
        case 0:return p.x;
        case 1:return PW-1/256.f-p.x;
        case 2:return p.y;
        default:return PH-1/256.f-p.y;
    }
}
static void tri(PV a,PV b,PV c,int m) {
    if (a.x>=0 && b.x>=0 && c.x>=0 && a.y>=0 && b.y>=0 && c.y>=0 &&
        a.x<=PW-1/256.f && b.x<=PW-1/256.f && c.x<=PW-1/256.f &&
        a.y<=PH-1/256.f && b.y<=PH-1/256.f && c.y<=PH-1/256.f) {
        emit(a,b,c,m);return;
    }
    PV v[2][9]={{a,b,c}};
    int n=3;
    for (int j=0;j<4 && n;j++) {
        PV *src=v[j&1],*dst=v[1-(j&1)];
        int k=0;
        PV p=src[n-1];
        float l=edge(p,j);
        for (int i=0;i<n;i++) {
            PV r=src[i];
            float h=edge(r,j);
            if ((l<0)!=(h<0)) {
                PV u=between(p,r,l/(l-h));
                if (j<2) u.x=j?PW-1/256.f:0;
                else u.y=j==3?PH-1/256.f:0;
                dst[k++]=u;
            }
            if (h>=0) dst[k++]=r;
            l=h;p=r;
        }
        n=k;
    }
    for (int j=2;j<n;j++) emit(v[0][0],v[0][j-1],v[0][j],m);
}
static void quad(PV a,PV b,PV c,PV d,int m) {
    a.u=d.u=a.v=b.v=0; b.u=c.u=c.v=d.v=1;
    tri(a,b,c,m);tri(a,c,d,m);
}
static void rect(float x,float y,float w,float h,float z,Color top,Color base) {
    quad(pt(x,y,z,top),pt(x+w,y,z,top),pt(x+w,y+h,z,base),pt(x,y+h,z,base),FLAT);
}
static void rod(PV a,PV b,float width) {
    float dx=a.x-b.x,dy=a.y-b.y;
    float r=.5f*width/sqrtf(dx*dx+dy*dy+.001f);
    PV c=b,d=a;
    a.x+=dy*r;b.x+=dy*r;c.x-=dy*r;d.x-=dy*r;
    a.y-=dx*r;b.y-=dx*r;c.y+=dx*r;d.y+=dx*r;
    quad(a,b,c,d,FLAT);
}
static void disk(float x,float y,float z,float r,Color c,Color rim,int alpha) {
    PV centre=pt(x,y,z,c),p=pt(x+r,y,z,rim);
    centre.a=alpha; p.a=alpha==255?255:0;
    for (int i=1;i<=40;i++) {
        float u=i*.157079633f;
        PV b=pt(x+r*cosf(u),y+r*sinf(u),z,rim); b.a=p.a;
        tri(centre,p,b,alpha==255?FLAT:GLASS);
        p=b;
    }
}
static void sky(void) {
    Color zenith=tint(0x1a214b,0x080c2b,night), middle=tint(0xac5275,0x3e3473,night);
    Color gold=tint(0xffb466,0xee6f55,night);
    rect(0,0,PW,133,.9998f,zenith,middle);
    rect(0,133,PW,horizon-133,.9998f,middle,gold);
    float sy=horizon-49-11*night;
    for (int i=0;i<260;i++) {
        float x=rnd()*PW,y=rnd()*141,v=.35f+rnd();
        rect(x,y,v,v,.9995f,tint(0x62598e,0xffefbf,rnd()),0x79619b);
    }
    disk(sun,sy,.999f,49,0xffffd9,0xffc363,255);
    for (int i=0;i<60;i++) {
        float x=rnd()*740-80+4*phase,y=58+rnd()*(horizon-78);
        float w=rnd()*90+9;
        Color c=tint(middle,gold,(y-106)/(horizon-90));
        tri(pt(x,y,.9986f,c),pt(x+w,y-rnd()*4,.9986f,tint(c,0xffb566,.64f)),
            pt(x+w*1.27f,y+1,.9986f,c),FLAT);
    }
    for (int j=0;j<3;j++) {
        Color col=tint(0xd87067,0x473659,(j+1)*.3f);
        float z=.998f-j*.001f,y=horizon-28;
        for (int i=0;i<68;i++) {
            float x=i*10-12,u=horizon-9+(j-2)*10-13*cosf(.22f*i+j*4)-rnd()*9;
            quad(pt(x,y,z,col),pt(x+10,u,z,col),pt(x+10,horizon+3,z,col),pt(x,horizon+3,z,col),FLAT);
            y=u;
        }
    }
    for (int i=0;i<120;i++) {
        float x=rnd()*PW,w=3+rnd()*16,h=3+rnd()*24;
        /* Separate overlapping silhouettes even with a 16-bit Z buffer. */
        float z=.9958f-i/24576.f;
        rect(x,horizon-h,w,h+1,z,0x3c3051,0x905462);
        if (!(i%4)) rect(x+2,horizon-h+3,1.5f,2,z-1/65536.f,0xffc268,0xff8130);
    }
    for (int i=0;i<14;i++) {
        float x=70+i*12+phase*9,y=horizon-85+18*sinf(i*6.8f)+i*2;
        float d=3*sinf(i+phase*6);
        for (int j=-1;j<=1;j+=2)
            tri(pt(x,y,.96f,0x362043),pt(x+j*6,y+d-1,.96f,0x38233e),pt(x+j*2,y+1,.96f,0x432438),FLAT);
    }
}
static Color water(float x,float y) {
    float s=(y-horizon)/(PH-horizon),t=phase*6;
    float ripple=.55f+.24f*sinf(y*.48f+t+x*.039f)+.2f*cosf(y*.62f-t+x*.011f);
    Color c=tint(0x8e6581,0x082843,sqrtf(sat(s)));
    c=tint(c,0x2e92a4,ripple*(.16f+.5f*s));
    float light=sat(1-fabsf(x-sun)/(44+84*s));
    return tint(c,0xffab65,light*light*(.3f+.67f*ripple));
}
static void sea(void) {
    PV row[33];
    for (int j=0;j<=19;j++) {
        PV prev={0},left={0};
        for (int i=0;i<=32;i++) {
            float x=20*i,y=horizon+(PH-horizon)*j*j/(19.f*19.f);
            PV p=pt(x,y,.986f,water(x,y));
            if (j && i) quad(prev,row[i],p,left,FLAT);
            if (j) prev=row[i];
            row[i]=p;left=p;
        }
    }
    for (int i=0;i<1050;i++) {
        float t=rnd(),x=rnd()*PW+5*sinf(phase*5+i),y=horizon+(PH-horizon)*t;
        float w=1+rnd()*(7+13*t),h=.4f+t*1.9f;
        int lit=fabsf(x-sun)<(22+100*t)*rnd();
        float hue=rnd(),strength=rnd();
        Color c=lit?tint(0xff964b,0xfff5b4,hue):tint(water(x,y),hue>.78f?0x77b6c6:0x071f43,strength*.56f);
        tri(pt(x,y,.978f,c),pt(x+w,y-h,.978f,c),pt(x+w*1.5f,y,.978f,water(x,y)),FLAT);
    }
}
static void box(float x,float y,float z,float w,float h,float d,Color c,int tex) {
    float l=x-w*.5f,r=x+w*.5f,f=z-d*.5f,b=z+d*.5f;
    Color base=tint(c,0x251b41,.45f),side=tint(c,0x281c41,.65f),top=tint(c,0xffcc7f,.5f);
    quad(world(l,y+h,f,c),world(r,y+h,f,c),world(r,y,f,base),world(l,y,f,base),tex);
    float a=eye<x?l:r;
    if (eye<l || eye>r) {
        if (eye<l) side=top;
        quad(world(a,y+h,f,side),world(a,y+h,b,side),world(a,y,b,shade(side,.6f)),world(a,y,f,shade(side,.6f)),tex);
    }
    if (height>y+h) quad(world(l,y+h,f,top),world(r,y+h,f,top),world(r,y+h,b,top),world(l,y+h,b,top),FLAT);
}
static void port(void) {
    for (int i=-13;i<16;i++) {
        float x=i*3.5f,z=24+rnd()*6,h=1+rnd()*5;
        Color c=tint(0x604465,0xd58261,rnd()*.8f);
        box(x,0,z,3.5f,h,5,c,MASONRY);
        for (int j=-1;j<=1;j++)
            box(x+j*.8f,h*.55f,z-2.55f,.38f,.7f,.16f,rnd()>.42f?0x3c2949:0xffc555,FLAT);
    }
    for (int side=-1;side<=1;side+=2) {
        float x=side<0?-14:20,z=15;
        box(x,0,z,11,1.3f,6,0xb67c68,MASONRY);
        for (int j=-4;j<=4;j++) {
            float a=x+1.12f*j;
            box(a,1.3f,z-2,.55f,4,.55f,0xe4ab73,FLAT);
            box(a,4.8f,z-2,.9f,.5f,.9f,0xffbe80,FLAT);
        }
        box(x,5.3f,z,11,.8f,6,0xf3bb86,FLAT);
        tri(world(x-5.4f,6.1f,z-3,0xffaa69),world(x,8.5f,z-3,0xfbd688),world(x+5.4f,6.1f,z-3,0x944e56),FLAT);
        tri(world(x-4.4f,6.3f,z-3.1f,0x882f39),world(x,8.1f,z-3.1f,0xe65038),world(x+4.4f,6.3f,z-3.1f,0x8f293a),FLAT);
    }
}
static PV lens;
static void lighthouse(void) {
    const float x=5,z=6;
    for (int i=0;i<4;i++)
        box(x,i*.65f,z,12-i*1.4f,.65f,10-i,0xb57859,MASONRY);
    for (int j=0;j<3;j++) {
        float w=5.6f-j*1.36f,y=2.6f+j*5.2f;
        box(x,y,z,w,5,w,0xf6ba78,MASONRY);
        for (int i=-1;i<=1;i++) {
            float a=x+i*w*.34f;
            box(a,y+1.25f,z-w*.5f-.08f,.48f,2.8f,.18f,0x422640,FLAT);
            box(a,y+1.53f,z-w*.5f-.2f,.22f,2.27f,.1f,0xffab44,FLAT);
            box(a,y+1.09f,z-w*.5f-.22f,.73f,.21f,.34f,0xffc479,FLAT);
        }
        for (int i=0;i<2;i++) box(x,y+4.68f+i*.27f,z,w+.45f+i*.64f,.26f,w+.45f+i*.64f,
                                      i?0xffcb87:0x722f39,FLAT);
        for (int i=-4;i<=4;i++)
            box(x+i*(w+.4f)/8,y+5.2f,z-w*.5f-.38f,.24f,.43f,.24f,0xeab976,FLAT);
    }
    for (int i=0;i<8;i++) {
        float a=.78539816f*i;
        box(x+1.36f*cosf(a),18.22f,z+1.36f*sinf(a),.23f,2.35f,.23f,0x9e5443,FLAT);
        float b=a+.78539816f;
        Color col=tint(0x773448,0xffbf59,(1-cosf(a))*.5f);
        tri(world(x+2*cosf(a),20.54f,z+2*sinf(a),col),world(x+2*cosf(b),20.54f,z+2*sinf(b),col),
            world(x,22.5f,z,0xf79f3a),FLAT);
    }
    box(x,20.45f,z,3.6f,.24f,3.6f,0xffce73,FLAT);
    box(x,22.36f,z,.18f,1.45f,.18f,0xffbd48,FLAT);
    lens=world(x,19.4f,z-.52f,0xffffac);
    disk(lens.x,lens.y,lens.z,126*lens.q,0xffffff,0xffb326,255);
    for (int i=-3;i<=3;i++) {
        box(x+i*1.45f,.22f,z-5.02f,.22f,.87f,.25f,0x342443,FLAT);
        box(x+i*1.45f,1.07f,z-5.02f,.26f,.32f,.29f,0xffc753,FLAT);
    }
}
static void ship(float x,float z,float scale,float t,int index) {
    float y=.10f+.09f*sinf(t*3);
    Color hull=0x281831, trim=0xe89839, red=index%2?0x96233a:0x104364;
#define BOAT(X,Y,Z,C) world(x+(X)*scale,y+(Y)*scale,z+(Z)*scale,C)
    for (int i=0;i<12;i++) {
        float u=(i-6)/6.f,v=(i-5)/6.f;
        PV a=BOAT(u*4,1+u*u,.5f,hull),b=BOAT(v*4,1+v*v,.5f,hull);
        quad(a,b,BOAT(v*3.4f,0,.5f,0x130f28),BOAT(u*3.4f,0,.5f,0x130f28),FLAT);
        a.r=b.r=245; a.g=b.g=155; a.b=b.b=61; a.z-=.0003f; b.z-=.0003f;
        rod(a,b,1.8f);
        rod(BOAT(u*3,.68f+.19f*u*u,.36f,trim),BOAT(u*3-.76f+.32f*sinf(t),-.18f,-.2f,0x90422c),1.25f);
    }
    for (int j=0;j<2;j++) {
        float mx=j?2.21f:-.76f,mh=j?5.3f:8.45f,sw=j?1.08f:2.04f;
        rod(BOAT(mx,1,.3f,hull),BOAT(mx,mh,.3f,trim),2*scale);
        rod(BOAT(mx,mh-.48f,.21f,hull),BOAT(j?3.9f:-3.9f,1.85f,.21f,hull),.8f);
        rod(BOAT(mx-sw-.25f,mh-1,.14f,hull),BOAT(mx+sw+.25f,mh-1,.14f,trim),2*scale);
        for (int i=0;i<12;i++) {
            float u=(i-6)/6.f,v=(i-5)/6.f;
            Color col=(i==0 || i==11 || i==5 || i==6)?red:0xffdfa3;
            float breeze=.28f*sinf(t+.7f*i);
            float l=mx+sw*u,r=mx+sw*v;
            quad(BOAT(l,mh-1,0,shade(col,.89f)),BOAT(r,mh-1,0,col),
                 BOAT(r+.36f,1.8f+.49f*v*v,-.23f+breeze,tint(col,0xad3c31,.23f)),
                 BOAT(l+.36f,1.8f+.49f*u*u,-.23f+breeze,shade(col,.68f)),FLAT);
        }
        tri(BOAT(mx,mh,0,0xff5019),BOAT(mx+1.84f,mh+.16f*sinf(t*4),0,0xffc32a),BOAT(mx,mh-.72f,0,red),FLAT);
    }
    for (int i=0;i<27;i++) {
        float a=rnd()*9-5,b=rnd()*1.65f;
        rod(BOAT(a,-.06f,-b,0xb8d8d6),BOAT(a+.17f+rnd()*.55f,-.06f,-b,0x448195),.9f);
    }
#undef BOAT
}
static void fire(void) {
    float dir=cosf(phase*1.67f),z=.24f;
    PV a=pt(lens.x,lens.y,z,0xfff9d6),b=pt(lens.x+dir*435,lens.y-45,z,0xffdc86);
    a.a=145;b.a=0;
    PV c=b;c.y+=113;
    tri(a,b,c,GLASS);
    disk(lens.x,lens.y,.21f,79,0xffc736,0xff6c00,163);
    disk(lens.x,lens.y,.20f,30,0xfffabb,0xff8a19,190);
    for (int i=0;i<128;i++) {
        float f=fmodf(rnd()+phase*.45f,1.f);
        float x=lens.x+f*(rnd()*116-58)+9*sinf(4*f+i),y=lens.y-106*f;
        PV p=pt(x,y,.162f,0xffe06d);p.a=252*(1-f);
        PV q=p,r=p;q.x+=1.86f;r.y+=4;r.a=0;
        tri(p,q,r,GLASS);
    }
}
/* Ten complementary pairs identify a stale or missing check frame. */
static void seal(int code) {
    rect(250,PH-16,140,12,.04f,0x180e24,0x180e24);
    for (int i=0;i<20;i++) {
        Color col=(((code>>(i/2))^i)&1)?0xffda81:0x342542;
        rect(252+7*i,PH-13,5,6,.02f,col,col);
    }
}
int compose(int shot,int frame) {
    float f=frame/(FRAMES-1.f);
    if (shot<0 || shot>=SHOTS || frame<0 || frame>=FRAMES) return 0;
    phase=shot*1.1f+f;seed=71167;count=overflow=0;
    eye=shot==0?-6+9*f:shot==1?5-10*f:-4+7*f;
    distance=shot==0?37-7*f:shot==1?26+3*f:29-5*f;
    height=shot==0?8-3*f:shot==1?3.7f+1.2f*f:6+2*f;
    horizon=shot==0?226:shot==1?243:256;
    waterline=PH-(int)horizon;
    sceneFrame=shot*FRAMES+frame;
    pan=shot==0?302+26*f:shot==1?380-44*f:282+22*f;
    sun=140+28*cosf(phase); night=shot*.42f+.13f*f;
    sky();
    int first=count;
    sea();
    for (int i=first;i<count;i++) faces[i].material=WATER;
    seed=21131;
    port();lighthouse();
    for (int i=0;i<7;i++) ship(i*5.8f-20+f*.6f,10+i%3,.36f,phase+i,i);
    ship(-5.3f+2*f,-7,1.14f,phase*2,1);
    ship(11.5f-2*f,-4,.76f,phase*2+4,0);
    if (shot==2) fire();
    seal(shot*FRAMES+frame+1);
    return overflow?0:count;
}
void make_tile(void) {
    seed=417;
    for (int i=0;i<TILE*TILE;i++) {
        int y=i/TILE,x=i%TILE;
        int seam=!(y%8) || !((x+8*((y/8)&1))%16);
        int v=seam?138:208+(int)(45*rnd());
        tile[i]=(RGB){v,v,v};
        float a=.09817477f*x,b=.09817477f*y;
        int dx=8+(int)(4*sinf(3*a+5*b)+3*cosf(a-11*b));
        int dy=3+(int)(2*sinf(a+9*b)+cosf(4*a-5*b));
        waves[i]=(RGB){dx,dy,0};
    }
}
