/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "test.h"
#include <stddef.h>

typedef unsigned U;
typedef struct { float x,y,z,q,r,g,b,a,s,t; } Vertex;
typedef struct { int small,large,aspect,format; void *data; } Level;
typedef struct { int size; void *base; U stride,mode,origin; } Lock;
typedef U (*OpenExt)(WindowPtr,int,int,int,int,int,int,int);
#define API(ret,name,...) static ret (*name)(__VA_ARGS__)
API(void,grGlideInit,void);
API(void,grGlideShutdown,void);
API(int,grGet,U,U,void *);
API(const char *,grGetString,U);
API(OpenExt,grGetProcAddress,const char *);
API(void,grSstSelect,int);
API(U,grSstWinOpen,WindowPtr,int,int,int,int,int,int);
API(int,grSstWinClose,U);
API(void,grCullMode,int);
API(void,grDitherMode,int);
API(void,grVertexLayout,U,int,int);
API(void,grDrawTriangle,const Vertex *,const Vertex *,const Vertex *);
API(void,grDrawVertexArrayContiguous,U,U,void *,U);
API(void,grBufferClear,U,uint8_t,U);
API(void,grBufferSwap,U);
API(void,grFinish,void);
API(void,grColorCombine,int,int,int,int,int);
API(void,grAlphaCombine,int,int,int,int,int);
API(void,grAlphaBlendFunction,int,int,int,int);
API(void,grDepthBufferMode,int);
API(void,grDepthMask,int);
API(void,grDepthBufferFunction,int);
API(void,grChromakeyMode,int);
API(void,grChromakeyValue,U);
API(void,grFogMode,int);
API(void,grFogTable,const uint8_t *);
API(void,grFogColorValue,U);
API(void,grTexCombine,int,int,int,int,int,int,int);
API(U,grTexMinAddress,int);
API(void,grTexFilterMode,int,int,int);
API(void,grTexClampMode,int,int,int);
API(void,grTexDownloadMipMap,int,U,U,Level *);
API(void,grTexSource,int,U,U,Level *);
API(int,grLfbReadRegion,int,U,U,U,U,U,void *);
API(int,grLfbWriteRegion,int,U,U,int,U,U,int,int,void *);
API(int,grLfbLock,int,int,int,int,int,Lock *);
API(int,grLfbUnlock,int,int);
static OpenExt open32;
static int bind_fx(ConnectionID lib) {
    int missing=0;
    LOAD(grGlideInit); LOAD(grGlideShutdown); LOAD(grGet); LOAD(grGetString);
    LOAD(grSstSelect); LOAD(grSstWinOpen); LOAD(grSstWinClose);
    LOAD(grCullMode); LOAD(grDitherMode); LOAD(grVertexLayout); LOAD(grDrawTriangle);
    LOAD(grDrawVertexArrayContiguous); LOAD(grBufferClear); LOAD(grBufferSwap); LOAD(grFinish);
    LOAD(grColorCombine); LOAD(grAlphaCombine); LOAD(grAlphaBlendFunction);
    LOAD(grDepthBufferMode); LOAD(grDepthMask); LOAD(grDepthBufferFunction);
    LOAD(grChromakeyMode); LOAD(grChromakeyValue); LOAD(grFogMode); LOAD(grFogTable); LOAD(grFogColorValue);
    LOAD(grTexCombine); LOAD(grTexMinAddress); LOAD(grTexFilterMode); LOAD(grTexClampMode);
    LOAD(grTexDownloadMipMap); LOAD(grTexSource); LOAD(grLfbReadRegion); LOAD(grLfbWriteRegion);
    LOAD(grLfbLock); LOAD(grLfbUnlock);
    grGetProcAddress=(__typeof__(grGetProcAddress))symbol(lib,"grGetProcAddress");
    return !missing;
}
enum { TRI,STRIP,TEX565,TEX1555,BLENDING,ZBUF,WBUF,FOGGED,CHROMA,LFB,SWAP,NTEST };
static const char *names[]={"triangles","strip","rgb565","argb1555","blend","z","w","fog","chroma","lfb","swap"};
static uint16_t words[AREA];
static uint32_t longs[COUNT];
static void sweep(int k,int right,int green,float z,float q,float alpha) {
    Vertex v[4];
    for (int i=0;i<4;i++) {
        float s=i&1,t=i>>1;
        v[i]=(Vertex){s*right,t*N,z,q,green?0:255,green?255:0,0,alpha,s*256,t*256};
        if (k==TRI) {v[i].r=s*255;v[i].g=t*255;}
    }
    if (k==STRIP) grDrawVertexArrayContiguous(4,4,v,sizeof v[0]);
    else {
        grDrawTriangle(v,v+1,v+2);
        grDrawTriangle(v+2,v+1,v+3);
    }
}
static void upload(int k) {
    static uint16_t a[]={0xf800,0x07e0,0x001f,0xffff}, b[]={0xfc00,0x83e0,0x801f,0xffff};
    Level info={1,1,0,k==TEX565?10:11,k==TEX565?a:b};
    U address=grTexMinAddress(0);
    grTexCombine(0,1,0,1,0,0,0);
    grColorCombine(3,8,0,1,0);
    grTexFilterMode(0,0,0); grTexClampMode(0,1,1);
    grTexDownloadMipMap(0,address,3,&info);
    grTexSource(0,address,3,&info);
}
static int fx_draw(int k,int bits) {
    grCullMode(0); grDitherMode(0);
    grVertexLayout(1,0,1);
    grVertexLayout(0x20,offsetof(Vertex,r),1);
    grVertexLayout(0x10,offsetof(Vertex,a),1);
    if (k==ZBUF) grVertexLayout(2,offsetof(Vertex,z),1);
    if (k==WBUF || k==FOGGED || k==TEX565 || k==TEX1555) grVertexLayout(4,offsetof(Vertex,q),1);
    if (k==TEX565 || k==TEX1555) grVertexLayout(0x40,offsetof(Vertex,s),1);
    grColorCombine(1,0,0,2,0); grAlphaCombine(1,0,0,2,0);
    U clear=0xffff;
    if (k==ZBUF || k==WBUF) {
        U limits[2]={0};
        if (grGet(k==WBUF?0x27:0x28,sizeof limits,limits)!=sizeof limits || limits[0]==limits[1]) return -1;
        /* The Mac driver returns opposite endpoint orders for Z and W. */
        clear=limits[0]>limits[1]?limits[0]:limits[1];
        note("phase=depth-mode depth_range=%x,%x",limits[0],limits[1]);
        grDepthBufferMode(k==ZBUF?1:2); grDepthBufferFunction(1); grDepthMask(1);
    }
    note("phase=clear");
    grBufferClear(0xff0000ff,255,clear);
    note("phase=draw");
    if (k==LFB) {
        for (int i=0;i<COUNT;i++) {
            int red=((i/N/8)^(i%N/8))&1;
            words[i]=red?0xf800:0x07e0;
            longs[i]=red?0xffff0000:0xff00ff00;
        }
        if (!grLfbWriteRegion(1,0,0,bits==16?0:5,N,N,0,N*bits/8,bits==16?(void *)words:(void *)longs)) return -1;
    } else {
        if (k==TEX565 || k==TEX1555) upload(k);
        if (k==BLENDING) grAlphaBlendFunction(1,5,4,0);
        if (k==CHROMA) {grChromakeyValue(0xffff0000); grChromakeyMode(1);}
        if (k==FOGGED) {
            static uint8_t table[256];
            U count=0;
            if (grGet(4,4,&count)!=4 || !count || count>sizeof table) return 0;
            memset(table,255,count);
            grFogColorValue(0xff00ff00); grFogTable(table); grFogMode(2);
        }
        /* Window coordinates carry s/w and t/w. Use w=1 for the texture KAT. */
        sweep(k,N,0,10000,(k==TEX565 || k==TEX1555)?1:.5f,k==BLENDING?128:255);
        if (k==ZBUF || k==WBUF) {
            sweep(k,N,1,30000,.125f,255);
            sweep(k,64,1,5000,.75f,255);
        }
        if (k==CHROMA) sweep(k,64,1,0,1,255);
    }
    note("phase=draw-finish");
    grFinish();
    return 1;
}
static int read_frame(int buffer,int bits,int w,int h,RGB *dst) {
    note("phase=read buffer=%d bits=%d",buffer,bits);
    if (bits==16) {
        memset(words,0xa5,w*h*2);
        if (!grLfbReadRegion(buffer,0,0,w,h,w*2,words)) return 0;
        for (int i=0;i<w*h;i++) dst[i]=expand565(words[i]);
        return 1;
    }
    /* A 565 region read cannot certify a 32-bit frame. Inspect the lock format. */
    Lock l={.size=sizeof l};
    if (!grLfbLock(0,buffer,0xff,0,0,&l)) return 0;
    int valid=l.base && !((uintptr_t)l.base&3) && !(l.stride&3) && (l.mode==4 || l.mode==5) && l.origin==0 && l.stride>=4u*w && l.stride<=65536;
    if (valid) for (int y=0;y<h;y++) {
        const volatile uint32_t *row=(const volatile uint32_t *)((const uint8_t *)l.base+l.stride*y);
        for (int x=0;x<w;x++) {
            uint32_t p=row[x];
            dst[y*w+x]=rgb(p>>16,p>>8,p);
        }
    }
    int ok=grLfbUnlock(0,buffer);
    note("lfb mode=%x origin=%u stride=%u",l.mode,l.origin,l.stride);
    return valid && ok;
}
static int sceneBits;
static U sceneDepth;
static int sail_fx(int n,RGB *out) {
    if (!n) return 0;
    grBufferClear(0xff000000,255,sceneDepth);
    int last=-1;
    for (int i=0;i<n;i++) {
        int m=faces[i].material;
        if (m!=last) {
            if (m==MASONRY) grColorCombine(3,1,0,1,0);
            else grColorCombine(1,0,0,2,0);
            if (m==GLASS) grAlphaBlendFunction(1,5,4,0);
            else grAlphaBlendFunction(4,0,4,0);
            last=m;
        }
        Vertex v[3];
        for (int j=0;j<3;j++) {
            PV a=faces[i].p[j];
            v[j]=(Vertex){a.x,a.y,a.z*sceneDepth,a.q,a.r,a.g,a.b,a.a,256*a.u*a.q,256*a.v*a.q};
        }
        grDrawTriangle(v,v+1,v+2);
    }
    if (out) {
        grFinish();
        if (!read_frame(1,sceneBits,PW,PH,out)) return 0;
    }
    grBufferSwap(1);grFinish();
    return 1;
}
static int voyage_fx(int bits,int shot) {
    U range[2]={0},rgba[4]={0};
    if (grGet(0x28,8,range)!=8 || grGet(2,16,rgba)!=16 || range[0]==range[1]) return 0;
    sceneDepth=range[0]>range[1]?range[0]:range[1];
    sceneBits=bits;
    note("fx rgb=%u,%u,%u depth=%x",rgba[0],rgba[1],rgba[2],sceneDepth);
    if (bits==16?(rgba[0]!=5 || rgba[1]!=6 || rgba[2]!=5):(rgba[0]!=8 || rgba[1]!=8 || rgba[2]!=8)) return 0;
    grCullMode(0);grDitherMode(0);
    grVertexLayout(1,0,1);grVertexLayout(2,offsetof(Vertex,z),1);
    grVertexLayout(4,offsetof(Vertex,q),1);grVertexLayout(0x20,offsetof(Vertex,r),1);
    grVertexLayout(0x10,offsetof(Vertex,a),1);grVertexLayout(0x40,offsetof(Vertex,s),1);
    grDepthBufferMode(1);grDepthBufferFunction(1);grDepthMask(1);
    grAlphaCombine(1,0,0,2,0);
    make_tile();
    static uint16_t tex[TILE*TILE];
    for (int i=0;i<TILE*TILE;i++) {
        unsigned v=tile[i].r;
        tex[i]=((v>>3)<<11)|((v>>2)<<5)|(v>>3);
    }
    Level info={6,6,0,10,tex};
    U address=grTexMinAddress(0);
    grTexCombine(0,1,0,1,0,0,0);
    grTexFilterMode(0,0,0);grTexClampMode(0,1,1);
    grTexDownloadMipMap(0,address,3,&info);grTexSource(0,address,3,&info);
    return pharos(sail_fx,shot,NULL);
}

static void oracle(int k) {
    const RGB r={255,0,0},g={0,255,0},b={0,0,255},w={255,255,255};
    for (int y=0;y<N;y++) for (int x=0;x<N;x++) {
        RGB a=r;
        if (k==TRI) a=rgb(2*x+1,2*y+1,0);
        if (k==TEX565 || k==TEX1555) a=y<64?(x<64?r:g):(x<64?b:w);
        if (k==BLENDING) a=rgb(128,0,127);
        if (k==ZBUF || k==WBUF) a=x<64?g:r;
        if (k==FOGGED) a=g;
        if (k==CHROMA) a=x<64?g:b;
        if (k==LFB) a=((y/8)^(x/8))&1?r:g;
        if (k==SWAP) a=g;
        expected[y*N+x]=a;
    }
}
static int present(void) {
    grBufferSwap(1);
    grFinish();
    uint32_t t=TickCount();
    U pending;
    do {
        if (grGet(0x14,4,&pending)!=4) return 0;
        if (!pending) return 1;
        events();
    } while ((uint32_t)(TickCount()-t)<120);
    return 0;
}
/* Isolate display rotation and LFB reads from vertex submission. */
static int probe(int bits) {
    static RGB failed[COUNT];
    RGB color={0,0,0};
    int any=0;
    for (int i=0;i<2;i++) {
        RGB fill=i?rgb(0,255,0):rgb(255,0,255);
        grBufferClear(i?0xff00ff00:0xffff00ff,255,0xffff);
        grFinish();
        for (int j=0;j<COUNT;j++) expected[j]=fill;
        for (int front=0;front<=1;front++) {
            if (front && !present()) return -1;
            if (!read_frame(!front,bits,N,N,actual)) return -1;
            Diff d=compare(actual,expected,0);
            note("clear=%d front=%d bad=%u max=%u rgb=%08lx",i,front,d.bad,d.peak,(unsigned long)checksum(actual));
            if (d.bad && !any) {memcpy(failed,actual,sizeof failed);color=fill;any=1;}
        }
        show_frame();
    }
    if (any) {
        memcpy(actual,failed,sizeof failed);
        for (int j=0;j<COUNT;j++) expected[j]=color;
    }
    return 1;
}
static int exercise(int k,int bits) {
    U rgba[4]={0};
    if (grGet(2,sizeof rgba,rgba)!=sizeof rgba) return -1;
    note("glide bits=%u,%u,%u,%u",rgba[0],rgba[1],rgba[2],rgba[3]);
    if (bits==32 && (rgba[0]!=8 || rgba[1]!=8 || rgba[2]!=8)) return 0;
    if (bits==16 && (rgba[0]!=5 || rgba[1]!=6 || rgba[2]!=5)) return 0;
    if (k==NTEST) return probe(bits);
    int r=fx_draw(k,bits);
    if (r<1) return r;
    if (k==SWAP) {
        if (!present() || !read_frame(0,bits,N,N,actual)) return -1;
        for (int i=0;i<COUNT;i++) expected[i]=rgb(255,0,0);
        if (compare(actual,expected,0).bad) {note("swap phase=red");return 1;}
        grBufferClear(0xff00ff00,255,0xffff);
        if (!present() || !read_frame(0,bits,N,N,actual)) return -1;
    } else {
        if (!read_frame(1,bits,N,N,actual)) return -1;
        note("phase=swap");
        grBufferSwap(1); grFinish();
    }
    oracle(k);
    return 1;
}
void run_glide(Display *d) {
    int scene=selected("pharos");
    const char *path=selected("pharos-fx32")?"pharos-fx32":"pharos-fx16";
    const char *discovery=scene?path:"glide-discovery";
    if (classic!=0) {
        if (begin(discovery)) finish("skip","Classic-no-native-board-probe");
        return;
    }
    ConnectionID lib=library("3DfxGlideLib3.x");
    if (!lib || !bind_fx(lib)) {
        if (begin(discovery)) finish(lib?"FAIL":"skip","Glide3-library");
        if (lib) CloseConnection(&lib);
        return;
    }
    U boards=0;
    if (grGet(0x0f,4,&boards)!=4 || !boards) {
        if (begin(discovery)) finish("skip","no-board");
        CloseConnection(&lib);
        return;
    }
    note("glide boards=%u sst=0",boards);
    grGlideInit(); grSstSelect(0);
    for (U tag=0xa0;tag<=0xa4;tag++) {
        const char *s=grGetString(tag);
        if (s) note("glide string=%x %.850s",tag,s);
    }
    open32=grGetProcAddress?grGetProcAddress("grSstWinOpenExt"):NULL;
    if (scene) {
        int bits=selected("pharos-fx32")?32:16;
        for (int j=0;j<SHOTS;j++) {
            char id[64];sprintf(id,"%s-%d",path,j+1);
            if (!begin(id)) continue;
            if (bits==32 && !open32) {finish("skip","no-pixel-extension");continue;}
            U h=bits==16?grSstWinOpen(d->win,7,0,0,0,2,1):open32(d->win,7,0,0,0,5,2,1);
            if (!h) {finish("FAIL","window-open");continue;}
            int ok=voyage_fx(bits,j);
            if (!grSstWinClose(h)) ok=0;
            finish_pharos(ok);
        }
    } else for (int bits=16;bits<=32;bits+=16) for (int k=0;k<=NTEST;k++) {
        char id[64];
        sprintf(id,"glide-%d-%s",bits,k==NTEST?"probe":names[k]);
        if (!begin(id)) continue;
        if (bits==32 && !open32) {finish("skip","no-pixel-extension");continue;}
        U h=bits==16?grSstWinOpen(d->win,7,0,0,0,2,1):open32(d->win,7,0,0,0,5,2,1);
        if (!h) {finish(bits==16?"FAIL":"skip","window-open");continue;}
        int s=exercise(k,bits);
        if (s>0) show_frame();
        note("phase=close");
        if (!grSstWinClose(h)) s=-1;
        if (!s) finish(bits==16?"FAIL":"skip","unsupported-buffer-or-query");
        else if (s<0) finish("FAIL","Glide-IO");
        else judge("KAT-LFB",k==TRI || k==BLENDING || k==FOGGED?(bits==16?9:3):0,0);
    }
    grGlideShutdown(); CloseConnection(&lib);
}
