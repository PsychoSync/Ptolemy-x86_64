/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef PT_TIGER
#include "native.h"
#else
#include "test.h"
#endif

/* CFM symbols on OS 9 and Classic, OpenGL framework exports on OS X. */
typedef unsigned U;
typedef unsigned char B;
typedef void *Obj;
#define API(ret,name,...) static ret (*name)(__VA_ARGS__)
#ifndef PT_TIGER
API(Obj,aglQueryRendererInfo,GDHandle *,int);
API(Obj,aglNextRendererInfo,Obj);
API(void,aglDestroyRendererInfo,Obj);
API(B,aglDescribeRenderer,Obj,int,int *);
API(Obj,aglChoosePixelFormat,GDHandle *,int,const int *);
API(B,aglDescribePixelFormat,Obj,int,int *);
API(void,aglDestroyPixelFormat,Obj);
API(Obj,aglCreateContext,Obj,Obj);
API(B,aglDestroyContext,Obj);
API(B,aglSetDrawable,Obj,void *);
API(B,aglSetCurrentContext,Obj);
API(void,aglSwapBuffers,Obj);
API(U,aglGetError,void);
#endif
API(const char *,glGetString,U);
API(void,glGetIntegerv,U,int *);
API(U,glGetError,void);
API(void,glViewport,int,int,int,int);
API(void,glMatrixMode,U);
API(void,glLoadIdentity,void);
API(void,glOrtho,double,double,double,double,double,double);
API(void,glEnable,U);
API(void,glDisable,U);
API(void,glClear,U);
API(void,glColor4ub,B,B,B,B);
API(void,glBegin,U);
API(void,glEnd,void);
API(void,glVertex3f,float,float,float);
API(void,glTexCoord2f,float,float);
API(void,glBindTexture,U,U);
API(void,glGenTextures,int,U *);
API(void,glTexCoordPointer,int,U,int,const void *);
API(void,glTexParameteri,U,U,int);
API(void,glTexEnvi,U,U,int);
API(void,glTexImage2D,U,int,int,int,int,int,U,U,const void *);
API(void,glTexSubImage2D,U,int,int,int,int,int,U,U,const void *);
API(void,glPixelStorei,U,int);
API(void,glBlendFunc,U,U);
API(void,glStencilFunc,U,int,U);
API(void,glStencilOp,U,U,U);
API(void,glFogf,U,float);
API(void,glFogfv,U,const float *);
API(void,glLightModelfv,U,const float *);
API(void,glNormal3f,float,float,float);
API(void,glEnableClientState,U);
API(void,glVertexPointer,int,U,int,const void *);
API(void,glColorPointer,int,U,int,const void *);
API(void,glDrawElements,U,int,U,const void *);
API(void,glReadPixels,int,int,int,int,U,U,void *);
API(void,glFinish,void);
API(void,glActiveTexture,U);
API(void,glMultiTexCoord2f,U,float,float);
API(void,glCompressedTexImage2D,U,int,U,int,int,int,int,const void *);

enum { ALL=1, RGBA=4, DOUBLE=5, DEPTH=12, STENCIL=13, ID=70, NO_RECOVERY=72, ACCEL=73 };
enum { TEX=0xde1, ENV=0x2300, MODE=0x2200, REPLACE=0x1e01, MODULATE=0x2100,
       BYTE=0x1401, RGBA8=0x1908, UNIT0=0x84c0, UNIT1=0x84c1, BLEND=0xbe2, FOG=0xb60 };
enum { FILL,TEXTURE,UPLOAD,ZBLEND,STENCIL_TEST,GEOMETRY,SCENE,PACKED,ENV_TEST,COMBINE,MULTI,FOG_TEST,LIGHT,DXT,NAMED,TESTS };
static const char *names[TESTS]={"fill","texture","upload","depth-blend","stencil","geometry","scene",
    "packed","env","combine","multi","fog","light","dxt1","multi-named"};
static RGB readback[COUNT];
static const RGB hues[]={{255,0,0},{0,255,0},{0,0,255},{255,255,0}};

static int bind_gl(ConnectionID lib) {
    int missing=0;
#ifndef PT_TIGER
    LOAD(aglQueryRendererInfo); LOAD(aglNextRendererInfo); LOAD(aglDestroyRendererInfo); LOAD(aglDescribeRenderer);
    LOAD(aglChoosePixelFormat); LOAD(aglDescribePixelFormat); LOAD(aglDestroyPixelFormat); LOAD(aglCreateContext);
    LOAD(aglDestroyContext); LOAD(aglSetDrawable); LOAD(aglSetCurrentContext); LOAD(aglSwapBuffers); LOAD(aglGetError);
#endif
    LOAD(glGetString); LOAD(glGetError); LOAD(glGetIntegerv); LOAD(glViewport); LOAD(glMatrixMode); LOAD(glLoadIdentity);
    LOAD(glOrtho); LOAD(glEnable); LOAD(glDisable); LOAD(glClear); LOAD(glColor4ub); LOAD(glBegin); LOAD(glEnd);
    glTexCoordPointer=(__typeof__(glTexCoordPointer))symbol(lib,"glTexCoordPointer");
    glBindTexture=(__typeof__(glBindTexture))symbol(lib,"glBindTexture");
    glGenTextures=(__typeof__(glGenTextures))symbol(lib,"glGenTextures");
    LOAD(glVertex3f); LOAD(glTexCoord2f); LOAD(glTexParameteri); LOAD(glTexEnvi); LOAD(glTexImage2D);
    LOAD(glTexSubImage2D); LOAD(glPixelStorei); LOAD(glBlendFunc); LOAD(glStencilFunc); LOAD(glStencilOp);
    LOAD(glFogf); LOAD(glFogfv); LOAD(glLightModelfv); LOAD(glNormal3f); LOAD(glEnableClientState);
    LOAD(glVertexPointer); LOAD(glColorPointer); LOAD(glDrawElements); LOAD(glReadPixels); LOAD(glFinish);
#define OPTIONAL(f) do { f=(__typeof__(f))symbol(lib,#f "ARB"); if (!f) f=(__typeof__(f))symbol(lib,#f); } while (0)
    OPTIONAL(glActiveTexture); OPTIONAL(glMultiTexCoord2f); OPTIONAL(glCompressedTexImage2D);
    return !missing;
}
static int has(const char *s,const char *word) {
    size_t n=strlen(word);
    for (const char *p=s;(p=strstr(p,word));p+=n)
        if ((p==s || p[-1]==' ') && (!p[n] || p[n]==' ')) return 1;
    return 0;
}
static void vertex(float x,float y,float z,float u,float v,int multi) {
    glTexCoord2f(u,v);
    if (multi) glMultiTexCoord2f(UNIT1,u,1-v);
    glVertex3f(x,y,z);
}
static void rect(int l,int t,int r,int b,float z,int multi) {
    glBegin(7);
    vertex(l,t,z,0,0,multi); vertex(r,t,z,1,0,multi);
    vertex(r,b,z,1,1,multi); vertex(l,b,z,0,1,multi);
    glEnd();
}
static void mesh(void) {
    float xy[81][2],c[81][3];
    uint16_t idx[384];
    int n=0;
    for (int i=0;i<81;i++) {
        int x=i%9,y=i/9;
        xy[i][0]=x*16; xy[i][1]=y*16;
        c[i][0]=x/8.f; c[i][1]=y/8.f; c[i][2]=.25f;
        if (x<8 && y<8) {
            idx[n++]=i; idx[n++]=i+1; idx[n++]=i+9;
            idx[n++]=i+1; idx[n++]=i+10; idx[n++]=i+9;
        }
    }
    glEnableClientState(0x8074); glVertexPointer(2,0x1406,0,xy);
    glEnableClientState(0x8076); glColorPointer(3,0x1406,0,c);
    glDrawElements(4,n,0x1403,idx);
}
static void texture(int k) {
    static const uint16_t packed[]={0xf800,0x07e0,0x001f,0xffe0};
    static const B blocks[]={0x00,0xf8,0xe0,0x07,0xe4,0xe4,0xe4,0xe4};
    B tex[2][3][4]={0};
    glEnable(TEX);
    glTexParameteri(TEX,0x2800,0x2600); glTexParameteri(TEX,0x2801,0x2600);
    glTexEnvi(ENV,MODE,(k==ENV_TEST || k==SCENE || (k==MULTI || k==NAMED))?MODULATE:REPLACE);
    if (k==PACKED) glTexImage2D(TEX,0,0x1907,2,2,0,0x1907,0x8363,packed);
    else if (k==DXT) glCompressedTexImage2D(TEX,0,0x83f0,4,4,0,8,blocks);
    else {
        int stride=k==UPLOAD?3:2;
        for (int i=0;i<4;i++) {
            B *a=(B *)tex+4*(stride*(i/2)+i%2);
            memcpy(a,hues+i,3); a[3]=255;
        }
        if (k==UPLOAD) {
            glTexImage2D(TEX,0,RGBA8,2,2,0,RGBA8,BYTE,NULL);
            glPixelStorei(0xcf2,3);
            glTexSubImage2D(TEX,0,0,0,2,2,RGBA8,BYTE,tex);
        } else glTexImage2D(TEX,0,RGBA8,2,2,0,RGBA8,BYTE,tex);
    }
}
static int draw(int k) {
    const float black[4]={0,0,0,1}, blue[4]={0,0,1,1};
    glViewport(0,0,N,N);
    glMatrixMode(0x1701); glLoadIdentity();
    double side=k==FOG_TEST?0.0001:N;
    glOrtho(0,side,side,0,-1,1);
    glMatrixMode(0x1700); glLoadIdentity();
    glDisable(0xbd0);
    glClear(0x4000|0x100|0x400);
    if (k==FILL) {
        for (int y=0;y<16;y++) for (int x=0;x<16;x++) {
            glColor4ub(x*17,y*17,(x^y)*17,255);
            rect(8*x,8*y,8*x+8,8*y+8,0,0);
        }
    } else if (k==ZBLEND) {
        glEnable(0xb71);
        glColor4ub(0,0,255,255); rect(0,0,N,N,0,0);
        glColor4ub(0,255,0,255); rect(0,0,N,N,-.5f,0);
        glEnable(BLEND); glBlendFunc(0x302,0x303);
        glColor4ub(255,0,0,128); rect(0,0,64,N,.5f,0);
    } else if (k==STENCIL_TEST) {
        glEnable(0xb90); glStencilFunc(0x207,1,1); glStencilOp(0x1e00,0x1e00,REPLACE);
        glColor4ub(255,0,0,255); rect(16,16,112,112,0,0);
        glStencilFunc(0x202,1,1); glColor4ub(0,255,0,255); rect(0,0,N,N,0,0);
    } else if (k==FOG_TEST) {
        glFogf(0xb65,0x2601); glFogf(0xb63,0); glFogf(0xb64,1);
        glFogfv(0xb66,blue); glEnable(FOG); glColor4ub(255,0,0,255);
        for (int i=0;i<4;i++) {
            float x=i*.000025f,z=-(2*i+1)/8.f;
            glBegin(7);
            glVertex3f(x,0,z); glVertex3f(x+.000025f,0,z);
            glVertex3f(x+.000025f,.0001f,z); glVertex3f(x,.0001f,z); glEnd();
        }
    } else if (k==LIGHT) {
        glLightModelfv(0xb53,black);
        glEnable(0xb50); glEnable(0x4000); glEnable(0xb57);
        glColor4ub(64,192,128,255); glNormal3f(0,0,1); rect(0,0,64,N,0,0);
        glNormal3f(0,0,-1); rect(64,0,N,N,0,0);
    } else {
        if (k==GEOMETRY || k==SCENE) mesh();
        if (k==GEOMETRY) return 1;
        U ids[2]={0};
        if (k==NAMED) {
            glGenTextures(2,ids);
            if (!ids[0] || !ids[1] || ids[0]==ids[1]) return 0;
            glActiveTexture(UNIT0); glBindTexture(TEX,ids[0]);
        }
        texture(k);
        if (k==COMBINE) {
            glTexEnvi(ENV,MODE,0x8570); glTexEnvi(ENV,0x8571,0x104);
            glColor4ub(32,64,96,255);
        }
        if (k==MULTI || k==NAMED) {
            glActiveTexture(UNIT1);
            if (k==NAMED) glBindTexture(TEX,ids[1]);
            texture(k);
            for (int i=1;i>=0;i--) {
                int unit=-1,object=-1;
                glActiveTexture(UNIT0+i);
                glGetIntegerv(0x84e0,&unit);
                glGetIntegerv(0x8069,&object);
                note("multi unit=%d active=%x object=%d requested=%u",i,unit,object,ids[i]);
                if (unit!=UNIT0+i || (U)object!=ids[i]) return 0;
            }
        }
        if (k==ENV_TEST) glColor4ub(64,128,192,255);
        if (k==SCENE) {
            glEnable(BLEND); glBlendFunc(0x302,0x303);
            glColor4ub(255,255,255,128); rect(32,32,96,96,0,0);
        } else rect(0,0,N,N,0,(k==MULTI || k==NAMED));
    }
    return 1;
}
/* Top-left RGB, pixel centres strictly inside NEAREST cells. */
static void oracle(int k) {
    for (int y=0;y<N;y++) for (int x=0;x<N;x++) {
        int t=(x>=64)+2*(y>=64);
        RGB a=hues[t],b=hues[t^2];
        if (k==FILL) a=rgb(x/8*17,y/8*17,((x/8)^(y/8))*17);
        if (k==ZBLEND) a=x<64?rgb(128,0,127):rgb(0,0,255);
        if (k==STENCIL_TEST) a=rgb(0,(x>=16 && x<112 && y>=16 && y<112)?255:0,0);
        if (k==GEOMETRY || k==SCENE) {
            b=rgb(((2*x+1)*255+128)/256,((2*y+1)*255+128)/256,64);
            if (k==SCENE && x>=32 && x<96 && y>=32 && y<96)
                b=rgb((128*a.r+127*b.r)/255,(128*a.g+127*b.g)/255,(128*a.b+127*b.b)/255);
            a=b;
        }
        if (k==ENV_TEST) a=rgb(a.r?64:0,a.g?128:0,a.b?192:0);
        if (k==COMBINE) a=rgb(a.r?255:32,a.g?255:64,a.b?255:96);
        if (k==MULTI || k==NAMED) a=rgb(a.r&b.r,a.g&b.g,a.b&b.b);
        if (k==FOG_TEST) {int f=(2*(x/32)+1)*255/8; a=rgb(255-f,0,f);}
        if (k==LIGHT) a=x<64?rgb(64,192,128):rgb(0,0,0);
        if (k==DXT) a=rgb((int[]){255,0,170,85}[x/32],(int[]){0,255,85,170}[x/32],0);
        expected[y*N+x]=a;
    }
}
#ifndef PT_TIGER
typedef struct { int id,hw,logged,ambiguous; } Renderer;
enum { FRAME_OK,NO_FORMAT,NO_FEATURE,BROKEN,NOT_RUN };
/* Accept a low-byte variant only for a unique canonical renderer of the same class. */
#define SAME_ID(req,got,hw,acc) ((req)>0 && (got)>0 && !!(hw)==!!(acc) && \
    ((req)==(got) || ((req)==((got)&~0xff))))
_Static_assert(SAME_ID(0x20200,0x20248,0,0) && !SAME_ID(0x20200,0x21000,0,0) &&
    !SAME_ID(0x20200,0x20248,0,1) && !SAME_ID(0x20201,0x20248,0,0),"AGL renderer ID");
#endif
static int packed565(const char *ext,int version) {
    if (version>=12) return 1;
    if (!has(ext,"GL_APPLE_packed_pixel") && !has(ext,"GL_APPLE_packed_pixels")) return 0;
    /* The Apple name alone does not guarantee the 5:6:5 type. Isolate one upload. */
    U e=glGetError();
    if (e) {note("packed prior_error=%x",e);return -1;}
    static const uint16_t pair[]={0xf800,0x07e0};
    glTexImage2D(TEX,0,0x1907,2,1,0,0x1907,0x8363,pair);
    e=glGetError();
    note("packed probe=RGB565 gl=%x",e);
    if (e==0x500) return 0;
    return e?-1:1;
}
static int feature(int k,const char *ext,const char *ver) {
    int v=ver[0]>='2' && ver[0]<='9'?20:!strncmp(ver,"1.",2)?10+ver[2]-'0':0;
    if (k==PACKED) return packed565(ext,v);
    if (k==COMBINE) return v>=13 || has(ext,"GL_ARB_texture_env_combine") || has(ext,"GL_EXT_texture_env_combine");
    if (k==MULTI || k==NAMED) {
        int units=0;
        if (v<13 && !has(ext,"GL_ARB_multitexture")) return 0;
        glGetIntegerv(0x84e2,&units);
        note("multi max_units=%d entry_points=%d",units,!!glActiveTexture && !!glMultiTexCoord2f);
        return units>=2 && glActiveTexture && glMultiTexCoord2f && (k!=NAMED || (glBindTexture && glGenTextures));
    }
    if (k==DXT) return glCompressedTexImage2D && has(ext,"GL_EXT_texture_compression_s3tc");
    return 1;
}
#include "ultra.inc"

typedef struct { float p[4],t[2]; B c[4]; } Screen;
static Obj displayContext;
static int sail_gl(int n,RGB *out) {
    static Screen v[3072];
    static uint16_t idx[3072];
    static RGB raw[AREA];
    if (!n) return 0;
    if (ultra) {
        glBindFramebufferEXT(0x8d40,fb[0]);glViewport(0,0,2*PW,2*PH);
        glEnable(0xb71);
    }
    glClear(0x4000|0x100);
    for (int i=0;i<n;) {
        int m=faces[i].material,used=0;
        if (m==MASONRY) glEnable(TEX); else glDisable(TEX);
        if (m==GLASS) glEnable(BLEND); else glDisable(BLEND);
        while (i<n && m==faces[i].material && used<3072) {
            for (int j=0;j<3;j++) {
                PV a=faces[i].p[j];
                float w=1/a.q;
                v[used]=(Screen){{(2*a.x/PW-1)*w,(1-2*a.y/PH)*w,(2*a.z-1)*w,w},
                        {a.u,a.v},{a.r+.5f,a.g+.5f,a.b+.5f,(ultra && m==WATER)?0:a.a+.5f}};
                idx[used]=(uint16_t)used;used++;
            }
            i++;
        }
        glVertexPointer(4,0x1406,sizeof v[0],v[0].p);
        glTexCoordPointer(2,0x1406,sizeof v[0],v[0].t);
        glColorPointer(4,BYTE,sizeof v[0],v[0].c);
        glDrawElements(4,used,0x1403,idx);
    }
    if (ultra) resolve();
    if (out) {
        memset(raw,0xa5,sizeof raw);
        glReadPixels(0,0,PW,PH,0x1907,BYTE,raw);
        for (int y=0;y<PH;y++) memcpy(out+y*PW,raw+(PH-1-y)*PW,PW*sizeof(RGB));
    }
    aglSwapBuffers(displayContext);
    glFinish();
    U e=glGetError();
    if (e) note("pharos gl_error=%x",e);
    return !e;
}
static int voyage_gl(Obj ctx,Display *d,int shot) {
    if (!glTexCoordPointer) return 0;
    displayContext=ctx;
    make_tile();
    if (ultra && !init_ultra()) return 0;
    glViewport(0,0,PW,PH);
    glEnable(0xb71);glDisable(0xbd0);
    glEnableClientState(0x8074);glEnableClientState(0x8076);glEnableClientState(0x8078);
    glTexParameteri(TEX,0x2800,0x2600);glTexParameteri(TEX,0x2801,0x2600);
    glTexImage2D(TEX,0,0x1907,TILE,TILE,0,0x1907,BYTE,tile);
    glBlendFunc(0x302,0x303);
    return pharos(sail_gl,shot,d->win);
}

static int advanced(ConnectionID lib,const char *ext) {
    return has(ext,"GL_ARB_shader_objects") && has(ext,"GL_ARB_vertex_shader") &&
           has(ext,"GL_ARB_fragment_shader") && has(ext,"GL_EXT_framebuffer_object") && bind_ultra(lib);
}
#ifdef PT_TIGER
const char *native_case(int i) {return i>=0 && i<TESTS?names[i]:NULL;}
int native_gl(int k,int scene,int enhanced,unsigned *tol) {
    Display d={NULL};
    if (!bind_gl(NULL)) return -1;
    const char *ext=glGetString(0x1f03), *name=glGetString(0x1f01), *ver=glGetString(0x1f02);
    if (!ext || !name || !ver) return -1;
    note("native renderer=%.200s version=%.120s",name,ver);
    if (!k) for (size_t i=0;i<strlen(ext);i+=800) note("ext offset=%u %.800s",(U)i,ext+i);
    int depth=0,stencil=0;
    glGetIntegerv(0xd56,&depth);glGetIntegerv(0xd57,&stencil);
    if ((scene || k==ZBLEND) && depth<16) return -1;
    if (scene) {
        ultra=enhanced;
        if (ultra && !advanced(NULL,ext)) return 0;
        return voyage_gl(NULL,&d,k)?1:-1;
    }
    if (k==STENCIL_TEST && !stencil) return 0;
    *tol=(k==FILL || k==TEXTURE || k==UPLOAD || k==STENCIL_TEST)?0:3;
    for (int j=0;j<3;j++) {
        int bits=0;glGetIntegerv(0xd52+j,&bits);
        if (bits<5) return -1;
        if (bits<8) *tol=9;
    }
    int can=feature(k,ext,ver);
    if (glGetError()) return -1;
    if (can<=0) return can;
    oracle(k);
    if (!draw(k)) return -1;
    glPixelStorei(0xd05,1);
    memset(readback,0xa5,sizeof readback);
    glReadPixels(0,0,N,N,0x1907,BYTE,readback);glFinish();
    for (int y=0;y<N;y++) memcpy(actual+y*N,readback+(N-1-y)*N,N*sizeof(RGB));
    native_swap(NULL);glFinish();show_frame();
    U e=glGetError();
    if (e) note("native gl_error=%x",e);
    return e?-1:1;
}
#else
/* Every draw owns its own context. A renderer switch invalidates the comparison. */
static int render_frame(ConnectionID lib,Display *d,Renderer *r,int k,RGB *out,unsigned *tol) {
    int attrs[16]={ALL,RGBA,DOUBLE,ID,r->id},n=5;
    if (r->hw) {attrs[n++]=ACCEL; attrs[n++]=NO_RECOVERY;}
    if (k==ZBLEND || k>=TESTS) {attrs[n++]=DEPTH; attrs[n++]=16;}
    if (k==STENCIL_TEST) {attrs[n++]=STENCIL; attrs[n++]=1;}
    attrs[n]=0;
    int status=BROKEN,chosen=-1,accel=-1,bits[3]={0},depth=0,stencil=0,current=0;
    aglGetError();
    Obj pf=aglChoosePixelFormat(&d->gd,1,attrs);
    if (!pf) {
        U error=aglGetError();
        note("format id=%x agl=%x",r->id,error);
        return error?BROKEN:NO_FORMAT;
    }
    Obj ctx=aglCreateContext(pf,NULL);
    if (!ctx || !aglSetDrawable(ctx,d->win) || !aglSetCurrentContext(ctx)) goto done;
    current=1;
    if (!aglDescribePixelFormat(pf,ID,&chosen) || !aglDescribePixelFormat(pf,ACCEL,&accel)) goto done;
    note("selection requested=%x selected=%x accel=%d ambiguous=%d",r->id,chosen,accel,r->ambiguous);
    if (!SAME_ID(r->id,chosen,r->hw,accel) || (chosen!=r->id && r->ambiguous)) goto done;
    const char *ext=glGetString(0x1f03), *ver=glGetString(0x1f02);
    const char *name=glGetString(0x1f01), *vendor=glGetString(0x1f00);
    if (!ext || !ver || !name || !vendor) goto done;
    if (!r->logged) {
        note("active d%d id=%x accel=%d vendor=%.128s name=%.192s version=%.128s",d->index,chosen,r->hw,vendor,name,ver);
        for (size_t i=0;i<strlen(ext);i+=800) note("ext id=%x offset=%u %.800s",chosen,(U)i,ext+i);
        r->logged=1;
    }
    for (int j=0;j<3;j++) glGetIntegerv(0xd52+j,bits+j);
    glGetIntegerv(0xd56,&depth); glGetIntegerv(0xd57,&stencil);
    note("format id=%x rgb=%d/%d/%d depth=%d stencil=%d",chosen,bits[0],bits[1],bits[2],depth,stencil);
    if (((k==ZBLEND || k>=TESTS) && depth<16) || (k==STENCIL_TEST && !stencil)) goto done;
    for (int j=0;j<3;j++) {
        if (bits[j]<5) goto done;
        if (bits[j]<8) *tol=9;
    }
    if (k>=TESTS) {
        if (ultra && !advanced(lib,ext)) {status=NO_FEATURE;goto done;}
        status=voyage_gl(ctx,d,k-TESTS)?FRAME_OK:BROKEN;
        goto done;
    }
    int available=feature(k,ext,ver);
    if (available<0) goto done;
    if (!available) {status=NO_FEATURE;goto done;}
    if (!draw(k)) goto done;
    glPixelStorei(0xd05,1);
    memset(readback,0xa5,sizeof readback);
    glReadPixels(0,0,N,N,0x1907,BYTE,readback);
    glFinish();
    for (int y=0;y<N;y++) memcpy(out+y*N,readback+(N-1-y)*N,N*sizeof(RGB));
    aglSwapBuffers(ctx);
    show_frame();
    status=FRAME_OK;
done:
    if (ctx) {
        if (current) {
            U error=glGetError();
            if (error) {note("gl_error id=%x code=%x",chosen,error);status=BROKEN;}
        }
        if (!aglSetCurrentContext(NULL)) status=BROKEN;
        if (!aglSetDrawable(ctx,NULL)) status=BROKEN;
        if (!aglDestroyContext(ctx)) status=BROKEN;
    }
    aglDestroyPixelFormat(pf);
    U err=aglGetError();
    if (err || status==BROKEN) {note("agl_error requested=%x selected=%x code=%x",r->id,chosen,err);return BROKEN;}
    return status;
}
void run_gl(Display *d) {
    char id[80];
    ultra=selected("pharos-r300");
    int scene=ultra || selected("pharos-gl");
    if (scene) sprintf(id,"pharos-%s",ultra?"r300":"gl");
    else sprintf(id,"gl-d%d-discovery",d->index);
    ConnectionID lib=library("OpenGLLibrary");
    Renderer list[16];
    int count=0,sw=-1,hw=0,complete=1;
    if (!lib || !bind_gl(lib)) {
        if (begin(id)) finish(lib?"FAIL":"skip","OpenGLLibrary");
        goto out;
    }
    Obj root=aglQueryRendererInfo(&d->gd,1);
    int visits=0;
    for (Obj p=root;p && visits++<16;p=aglNextRendererInfo(p)) {
        Renderer r={0};
        if (!aglDescribeRenderer(p,ID,&r.id) || !aglDescribeRenderer(p,ACCEL,&r.hw)) {
            complete=0; note("unclassified agl=%x",aglGetError());continue;
        }
        int seen=0;
        for (int j=0;j<count;j++) if (list[j].id==r.id && list[j].hw==r.hw) seen=1;
        if (seen) {note("duplicate id=%x accel=%d",r.id,r.hw);continue;}
        note("renderer d%d index=%d id=%x accelerated=%d",d->index,count,r.id,r.hw);
        for (int j=0;j<count;j++)
            if (!((list[j].id^r.id)&~0xff)) list[j].ambiguous=r.ambiguous=1;
        if (!r.hw && sw<0) sw=count;
        if (r.hw) hw++;
        list[count++]=r;
    }
    if (root) aglDestroyRendererInfo(root);
    if (!complete || visits>16) for (int i=0;i<count;i++) list[i].ambiguous=1;
    if (scene) {
        for (int j=0;j<SHOTS;j++) {
            sprintf(id,"pharos-%s-%d",ultra?"r300":"gl",j+1);
            if (!begin(id)) continue;
            int i=0;
            while (i<count && !list[i].hw) i++;
            if (i==count) {finish("skip","no-accelerated-renderer");continue;}
            unsigned tol=0;
            int result=render_frame(lib,d,&list[i],TESTS+j,NULL,&tol);
            if (result==NO_FORMAT) finish("skip","no-depth-format");
            else if (result==NO_FEATURE) finish("skip","missing-ARB-shaders-or-EXT-FBO");
            else finish_pharos(result==FRAME_OK);
        }
        goto out;
    }
    if (!hw && begin(id)) finish("skip","no-accelerated-renderer");
    for (int i=0;i<count;i++) {
        if (!list[i].hw && hw && i==sw) continue;
        for (int k=0;k<TESTS;k++) {
            sprintf(id,"gl-d%d-%s%x-%s",d->index,list[i].hw?"hw":"sw",list[i].id,names[k]);
            if (!begin(id)) continue;
            unsigned tol=k==FILL || k==TEXTURE || k==UPLOAD || k==STENCIL_TEST?0:3;
            oracle(k);
            int ref=NOT_RUN;
            int result=render_frame(lib,d,&list[i],k,actual,&tol);
            if (result==FRAME_OK && list[i].hw && sw>=0) {
                unsigned refTol=tol;
                ref=render_frame(lib,d,&list[sw],k,software,&refTol);
                if (ref==FRAME_OK) tol=refTol;
            }
            note("target_status=%d reference_status=%d",result,ref);
            if (ref==BROKEN || result==BROKEN) {
                if (result==FRAME_OK) {
                    Diff diff=compare(actual,expected,tol);
                    note("target_kat tol=%u bad=%u max=%u rgb=%08lx kat=%08lx",tol,diff.bad,diff.peak,
                        (unsigned long)checksum(actual),(unsigned long)checksum(expected));
                    save_frames(0);
                }
                finish("FAIL",ref==BROKEN?"reference-error":"draw-error");
            } else if (result!=FRAME_OK) finish("skip",result==NO_FEATURE?"feature-unavailable":"format-unavailable");
            else judge(ref==FRAME_OK?"KAT+AGL":"KAT",tol,ref==FRAME_OK);
        }
    }
out:
    if (lib) CloseConnection(&lib);
}
#endif
