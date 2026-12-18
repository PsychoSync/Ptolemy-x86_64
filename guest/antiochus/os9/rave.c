/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "test.h"
#include <stddef.h>

/* PPC RAVE 1.x public method slots through Sync, common to the older managers. */
typedef struct { int kind; GDHandle gd; uint32_t reserved[4]; } Device;
typedef struct { int left,right,top,bottom; } Area;
typedef struct { int width,height,stride; void *data; } Image;
typedef struct { float x,y,z,q,r,g,b,a,u,v,kd[3],ks[3]; } V;
typedef struct Context C;
typedef void (*Tri)(C *,const V *,const V *,const V *,unsigned);
struct Context {
    void *opaque;
    int version;
    void (*scalar)(C *,int,float);
    void (*integer)(C *,int,unsigned);
    void (*pointer)(C *,int,void *);
    float (*getFloat)(const C *,int);
    unsigned long (*getInt)(const C *,int);
    void *(*getPtr)(const C *,int);
    void *point,*line;
    Tri gouraud,texture;
    void *arrays[2],*bitmap;
    void (*start)(C *,const Area *,C *);
    int (*end)(C *,const Area *);
    void *abort,*flush;
    int (*sync)(C *);
};
_Static_assert(offsetof(C,gouraud)==40 && offsetof(C,start)==60 && offsetof(C,sync)==76,"RAVE dispatch");
static void *(*QADeviceGetFirstEngine)(const Device *);
static void *(*QADeviceGetNextEngine)(const Device *,void *);
static int (*QAEngineGestalt)(void *,int,void *);
static int (*QADrawContextNew)(const Device *,const Area *,void *,void *,unsigned,C **);
static void (*QADrawContextDelete)(C *);
static int (*QATextureNew)(void *,unsigned,int,const Image *,void **);
static void (*QATextureDelete)(void *,void *);
static OSErr (*enterMovies9)(void);
static void (*exitMovies9)(void);
static OSErr (*BeginFullScreen)(Ptr *,GDHandle,short *,short *,WindowPtr *,RGBColor *,long);
static OSErr (*EndFullScreen)(Ptr,long);

enum { GOURAUD,ZTEST,ALPHA,HAZE,T1555,T555,T8888,CASES };
static const char *names[]={"gouraud","z","blend","fog","argb1555","rgb555","argb8888"};
static const RGB colors[]={{255,0,0},{0,255,0},{0,0,255},{255,255,255}};

static void layer(C *c,int k,float z,float a,int green,int tile) {
    V v[4]={0};
    for (int i=0;i<4;i++) {
        V *p=v+i;
        p->u=i&1; p->v=i>>1;
        p->x=p->u*(green==2?N/2:N); p->y=p->v*N; p->q=1; p->z=z; p->a=a;
        p->r=!green; p->g=!!green;
        if (k==HAZE) {
            p->x=(tile+p->u)*(N/4);
            p->q=1/z;
        }
        if (k==GOURAUD) {p->r=p->u;p->g=p->v;p->b=.25f;}
        if (k>=T1555) {
            /* RAVE UV starts at bottom left. Stay inside each solid quadrant. */
            p->x=((tile&1)+p->u)*(N/2);
            p->y=((tile>>1)+p->v)*(N/2);
            p->u=(tile&1)*.5f+.125f+.25f*p->u;
            p->v=.875f-(tile>>1)*.5f-.25f*p->v;
            p->r=p->g=p->b=1;
            p->kd[0]=p->kd[1]=p->kd[2]=1;
        }
        if (p->x==N) p->x-=1/256.f;
        if (p->y==N) p->y-=1/256.f;
    }
    Tri tri=k>=T1555?c->texture:c->gouraud;
    tri(c,v,v+1,v+2,0);
    tri(c,v+2,v+1,v+3,0);
}
static void capture(WindowPtr w,int k) {
    SetPort(w);
    HideCursor();
    for (int y=0;y<N;y++) for (int x=0;x<N;x++) {
        RGBColor pixel={0};
        GetCPixel(x,y,&pixel);
        actual[y*N+x]=rgb(pixel.red>>8,pixel.green>>8,pixel.blue>>8);
        RGB a=rgb(255,0,0);
        if (k==GOURAUD) a=rgb(2*x+1,2*y+1,64);
        if (k==ZTEST && x<64) a=rgb(0,255,0);
        if (k==ALPHA) a=rgb(128,128,0);
        if (k==HAZE) {
            unsigned blue=(255*(2*(x/(N/4))+1)+4)/8;
            a=rgb(255-blue,0,blue);
        }
        if (k>=T1555) a=colors[(x>=64)+2*(y>=64)];
        expected[y*N+x]=a;
    }
    ShowCursor();
    if (k>=HAZE) {
        unsigned sample[4];
        for (int i=0;i<4;i++) {
            int x=k==HAZE?16+32*i:32+64*(i&1),y=k==HAZE?64:32+64*(i>>1);
            RGB p=actual[y*N+x];
            sample[i]=(p.r<<16)|(p.g<<8)|p.b;
        }
        note("samples rgb=%06x,%06x,%06x,%06x",sample[0],sample[1],sample[2],sample[3]);
    }
}
static C *stage;
static WindowPtr port;
static int sail_rave(int n,RGB *out) {
    if (!n) return 0;
    C *c=stage;
    int last=-1;
    c->start(c,NULL,NULL);
    for (int i=0;i<n;i++) {
        int m=faces[i].material;
        if (m!=last) {c->integer(c,9,m==GLASS?1:0);last=m;}
        V v[3];
        for (int j=0;j<3;j++) {
            PV a=faces[i].p[j];
            float r=a.r/255,g=a.g/255,b=a.b/255;
            v[j]=(V){a.x,a.y,a.z,a.q,r,g,b,a.a/255,a.u*a.q,(1-a.v)*a.q,{r,g,b},{0}};
        }
        Tri t=m==MASONRY?c->texture:c->gouraud;
        t(c,v,v+1,v+2,0);
    }
    int e=c->end(c,NULL);
    if (!e) e=c->sync(c);
    if (e) {note("pharos rave_error=%d",e);return 0;}
    if (out) {
        show_frame();
        SetPort(port); HideCursor();
        for (int y=0;y<PH;y++) for (int x=0;x<PW;x++) {
            RGBColor p={0};
            GetCPixel(x,y,&p);out[y*PW+x]=rgb(p.red>>8,p.green>>8,p.blue>>8);
        }
        ShowCursor();
    }
    return 1;
}
static int voyage_rave(C *c,void *engine,WindowPtr w,int shot,void **texture) {
    if (!c->texture || !c->pointer || !QATextureNew || !QATextureDelete) return 3;
    static uint32_t tex[TILE*TILE];
    Image image={TILE,TILE,TILE*4,tex};
    make_tile();
    for (int i=0;i<TILE*TILE;i++) tex[i]=0xff000000u+0x10101u*tile[i].r;
    int e=QATextureNew(engine,0,4,&image,texture);
    if (e || !*texture) return e?e:-3;
    c->pointer(c,13,*texture);
    c->integer(c,11,0);c->integer(c,12,1);c->integer(c,0,1);
    for (int j=1;j<=4;j++) c->scalar(c,j,j==1?1:0);
    stage=c;port=w;
    return pharos(sail_rave,shot,w)?0:-6;
}

static int render(Display *d,Device *device,void *engine,int k,WindowPtr w,int full) {
    Point p={0,0};
    SetPort(w);
    LocalToGlobal(&p);
    int x=p.h-d->screen.left,y=p.v-d->screen.top;
    Area a={x,x+N,y,y+N};
    if (k>=CASES) a=(Area){x,x+PW,y,y+PH};
    if (full) a=(Area){0,d->screen.right-d->screen.left,0,d->screen.bottom-d->screen.top};
    note("context origin=%d,%d bounds=%d,%d,%d,%d",x,y,a.left,a.top,a.right,a.bottom);
    if (full && (x || y)) return 3;
    C *c=NULL;
    void *texture=NULL;
    int e=QADrawContextNew(device,&a,NULL,engine,4, &c);
    if (e || !c) return e?e:-1;
    note("context version=%d",c->version);
    if (!c->scalar || !c->integer || !c->gouraud || !c->start || !c->end || !c->sync) {e=-2;goto done;}
    if (k>=CASES) {
        e=voyage_rave(c,engine,w,k-CASES,&texture);
        goto done;
    }
    if (k>=T1555) {
        enum { SIDE=16 };
        static uint16_t words[SIDE*SIDE];
        static uint32_t longs[SIDE*SIDE];
        static const uint16_t rgb16[]={0x7c00,0x03e0,0x001f,0x7fff};
        static const uint32_t argb32[]={0xffff0000,0xff00ff00,0xff0000ff,0xffffffff};
        int type=k==T1555?2:k==T555?1:4;
        Image image={SIDE,SIDE,SIDE*(k==T8888?4:2),k==T8888?(void *)longs:(void *)words};
        if (!c->texture || !c->pointer || !QATextureNew || !QATextureDelete) {e=3;goto done;}
        for (int i=0;i<SIDE*SIDE;i++) {
            int t=(i%SIDE>=SIDE/2)+2*(i/SIDE>=SIDE/2);
            words[i]=rgb16[t]|(k==T1555?0x8000:0);
            longs[i]=argb32[t];
        }
        e=QATextureNew(engine,0,type,&image,&texture);
        if (e || !texture) {if (!e) e=-3;goto done;}
        c->pointer(c,13,texture);
        c->integer(c,11,0);
        c->integer(c,12,0);
        note("texture type=%d size=%d stride=%d bound=%d",type,SIDE,image.stride,
            c->getPtr?c->getPtr(c,13)==texture:-1);
    }
    for (int j=1;j<=4;j++) c->scalar(c,j,j==1?1:0);
    c->integer(c,0,(k==ZTEST || k==HAZE)?1:0);
    if (k==ALPHA) c->integer(c,9,1);
    if (k==HAZE) {
        c->scalar(c,18,1); c->scalar(c,19,0); c->scalar(c,20,0); c->scalar(c,21,1);
        c->scalar(c,22,0); c->scalar(c,23,1); c->scalar(c,25,1);
        c->integer(c,17,2);
        if (c->getInt && c->getFloat) {
            note("fog mode=%lu zfunc=%lu start=%g end=%g max=%g blue=%g",c->getInt(c,17),
                c->getInt(c,0),c->getFloat(c,22),c->getFloat(c,23),c->getFloat(c,25),c->getFloat(c,21));
        }
    }
    c->start(c,NULL,NULL);
    if (k>=HAZE) {
        for (int i=0;i<4;i++) layer(c,k,k==HAZE?(2*i+1)/8.f:.25f,1,0,i);
    } else {
        layer(c,k,.25f,1,0,0);
        if (k==ZTEST || k==ALPHA) layer(c,k,.75f,k==ALPHA?.5f:1,1,0);
        if (k==ZTEST) layer(c,k,.125f,1,2,0);
    }
    e=c->end(c,NULL);
    if (!e) e=c->sync(c);
    if (!e) {show_frame();witness(w,0);capture(w,k);}
done:
    QADrawContextDelete(c);
    if (texture) QATextureDelete(engine,texture);
    return e;
}
static int fullscreen(Display *d,Device *device,void *engine,int k) {
    ConnectionID lib=library("QuickTimeLib");
    if (!lib) return 3;
    int e=3,missing=0;
    enterMovies9=(__typeof__(enterMovies9))symbol(lib,"EnterMovies");
    exitMovies9=(__typeof__(exitMovies9))symbol(lib,"ExitMovies");
    LOAD(BeginFullScreen); LOAD(EndFullScreen);
    if (!missing && enterMovies9 && exitMovies9 && !enterMovies9()) {
        WindowPtr w=NULL;
        Ptr state=NULL;
        short width=d->screen.right-d->screen.left,height=d->screen.bottom-d->screen.top;
        OSErr err=BeginFullScreen(&state,d->gd,&width,&height,&w,NULL,16);
        if (!err) {
            e=w?render(d,device,engine,k,w,1):-4;
            if (EndFullScreen(state,0)) e=-5;
        } else note("fullscreen status=%d",err);
        exitMovies9();
        SetPort(d->win);
    }
    CloseConnection(&lib);
    return e;
}
void run_rave(Display *d) {
    Device device={1,d->gd,{0}};
    char id[80];
    sprintf(id,"rave-d%d-discovery",d->index);
    ConnectionID lib=library("QuickDraw\xAA 3D Accelerator"); /* MacRoman trademark */
    if (!lib) {if (begin(id)) finish("skip","RAVE-unavailable");return;}
    int missing=0;
    LOAD(QADeviceGetFirstEngine); LOAD(QADeviceGetNextEngine); LOAD(QAEngineGestalt);
    LOAD(QADrawContextNew); LOAD(QADrawContextDelete);
    if (missing) {if (begin(id)) finish("FAIL","RAVE-ABI");goto out;}
    LOAD(QATextureNew); LOAD(QATextureDelete);
    void *engine=QADeviceGetFirstEngine(&device);
    if (!engine && begin(id)) finish("skip","no-engine");
    for (int i=0;engine && i<16;i++,engine=QADeviceGetNextEngine(&device,engine)) {
        uint32_t vendor=0,number=0,rev=0,len=0,features=0,fast=0;
        char name[256]={0};
        QAEngineGestalt(engine,2,&vendor); QAEngineGestalt(engine,3,&number);
        QAEngineGestalt(engine,4,&rev); QAEngineGestalt(engine,1,&fast);
        int known=!QAEngineGestalt(engine,0,&features);
        if (!QAEngineGestalt(engine,5,&len) && len && len<sizeof name) QAEngineGestalt(engine,6,name);
        note("rave d%d e%d vendor=%lx id=%lx rev=%lx features=%lx fast=%lx name=%.255s",d->index,i,
            (unsigned long)vendor,(unsigned long)number,(unsigned long)rev,(unsigned long)features,(unsigned long)fast,name);
        if (selected("pharos-rave")) {
            sprintf(id,"pharos-rave-e%d",i);
            if (i && !selected(id)) continue;
            for (int shot=0;shot<SHOTS;shot++) {
                sprintf(id,"pharos-rave-e%d-%d",i,shot+1);
                if (!begin(id)) continue;
                int e=render(d,&device,engine,CASES+shot,d->win,0);
                if (e==3) finish("skip","RAVE-not-supported");
                else {if (e) note("rave_error=%d",e);finish_pharos(!e);}
            }
            continue;
        }
        for (int full=0;full<=1;full++) for (int k=0;k<CASES;k++) {
            sprintf(id,"rave-d%d-e%d-%s-%s",d->index,i,full?"full":"win",names[k]);
            if (!begin(id)) continue;
            unsigned need=k>=T1555?2:k==HAZE?1u<<18:k==ALPHA?16:0;
            if (need && known && !(features&need)) {finish("skip","unsupported-engine-feature");continue;}
            int e=full?fullscreen(d,&device,engine,k):render(d,&device,engine,k,d->win,0);
            if (e) {
                note("rave_error=%d",e);
                finish(e==3?"skip":"FAIL","RAVE-context-or-render");
            } else judge("KAT-screen",(**(**d->gd).gdPMap).pixelSize<24?9:4,0);
        }
    }
out:
    CloseConnection(&lib);
}
