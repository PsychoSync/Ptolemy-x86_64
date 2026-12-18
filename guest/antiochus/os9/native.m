/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Native entry for the same workload when Classic lacks CFM shader entry points. */
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#include "native.h"
#ifdef PT_LEGACY
#include <mach-o/dyld.h>
#include <sys/time.h>
#else
#include <dlfcn.h>
#include <mach/mach_time.h>
#endif
#include <sys/types.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>

static FILE *journal;
static int sequence,failures,skips;
static char current[80];
static uint32_t started;
static NSOpenGLContext *ctx;
#ifdef PT_LEGACY
uint32_t now(void) {
    struct timeval t;
    if (gettimeofday(&t,NULL)) exit(2);
    return (uint32_t)t.tv_sec*1000000u+t.tv_usec;
}
void *symbol(void *lib,const char *name) {
    (void)lib;
    char label[128];
    if (strlen(name)>125) return NULL;
    label[0]='_';strcpy(label+1,name);
    if (!NSIsSymbolNameDefined(label)) return NULL;
    NSSymbol s=NSLookupAndBindSymbol(label);
    return s?NSAddressOfSymbol(s):NULL;
}
#else
static mach_timebase_info_data_t scale;
uint32_t now(void) {return (uint32_t)(mach_absolute_time()*(double)scale.numer/(1000.*scale.denom));}
void *symbol(void *lib,const char *name) {(void)lib;return dlsym(RTLD_DEFAULT,name);}
#endif
void native_swap(void *unused) {(void)unused;[ctx flushBuffer];}
void witness(void *w,int i) {(void)w;(void)i;}
void events(void) {
    NSEvent *e;
    while ((e=[NSApp nextEventMatchingMask:NSAnyEventMask untilDate:[NSDate distantPast]
                    inMode:NSDefaultRunLoopMode dequeue:YES])) {
        if ([e type]==NSKeyDown && [e keyCode]==53) exit(2);
        [NSApp sendEvent:e];
    }
}
void show_frame(void) {events();usleep(120000);}
void note(const char *format,...) {
    va_list args;char text[1024],*p;
    va_start(args,format);
    int n=vsnprintf(text,sizeof text,format,args);
    va_end(args);
    if (n<0 || n>=(int)sizeof text) exit(2);
    for (p=text;*p;p++) if (*p=='\r' || *p=='\n') *p=' ';
    if (fprintf(journal,"# %s\n",text)<0 || fflush(journal)) exit(2);
}
void save_check(int key,const RGB *actual,const RGB *expected) {
    for (int i=0;i<2;i++) {
        char file[40];
        sprintf(file,"%04d-%d-%c.ppm",sequence,key,i?'k':'a');
        FILE *f=fopen(file,"wb");
        if (!f || fprintf(f,"P6\n%d %d\n255\n",PW,PH)<0 ||
            fwrite(i?expected:actual,sizeof(RGB),AREA,f)!=AREA || fclose(f)) exit(2);
    }
}
void finish(const char *status,const char *detail) {
    unsigned ticks=(now()-started)/16667;
    if (ticks>1200) status="FAIL";
    failures+=!strcmp(status,"FAIL");
    skips+=!strcmp(status,"skip");
    note("committed %d %s",sequence,current);
    if (fprintf(journal,"%s %s n=%d ticks=%u timeout=%d %s\n",current,status,sequence,ticks,ticks>1200,detail)<0 ||
        fflush(journal)) exit(2);
}
static void picture(char tag,const RGB *rgb) {
    char name[24];
    sprintf(name,"%04d-%c.ppm",sequence,tag);
    FILE *f=fopen(name,"wb");
    if (!f || fprintf(f,"P6\n128 128\n255\n")<0 || fwrite(rgb,sizeof *rgb,COUNT,f)!=COUNT || fclose(f)) exit(2);
}
/* The R100 desktop once showed G,R,A despite a correct back buffer. */
static void display_test(NSWindow *win,unsigned tol) {
    CGDirectDisplayID id=CGMainDisplayID();
    const volatile unsigned char *base=CGDisplayBaseAddress(id);
    unsigned stride=CGDisplayBytesPerRow(id);
    NSPoint p=[win convertBaseToScreen:NSZeroPoint];
    int x=(int)p.x,y=(int)CGDisplayPixelsHigh(id)-(int)p.y-N;
    if (!base || CGDisplayBitsPerPixel(id)!=32 || x<0 || y<0 ||
        x+N>(int)CGDisplayPixelsWide(id) || y+N>(int)CGDisplayPixelsHigh(id) || stride<4u*(x+N)) {
        note("scanout unavailable");return;
    }
    for (int j=0;j<N;j++) for (int i=0;i<N;i++) {
        const volatile unsigned char *q=base+(y+j)*stride+4*(x+i);
        software[j*N+i]=rgb(q[1],q[2],q[3]);
    }
    Diff d=compare(software,expected,tol);
    note("scanout x=%d y=%d bad=%u max=%u rgb=%08lx",x,y,d.bad,d.peak,(unsigned long)checksum(software));
    picture('d',software);
}
static void kat(NSWindow *win,unsigned tol,int index) {
    Diff d=compare(actual,expected,tol);
    char details[300];
    if (!index) display_test(win,tol);
    picture('a',actual);picture('k',expected);
    note("target_status=0 reference_status=4");
    sprintf(details,"oracle=KAT tol=%u bad=%u max=%u sw=0 swbad=0 swmax=0 cross=0 crossmax=0 rgb=%08lx kat=%08lx ref=00000000",
        tol,d.bad,d.peak,(unsigned long)checksum(actual),(unsigned long)checksum(expected));
    finish(d.bad?"FAIL":"pass",details);
}
int main(int argc,char **argv) {
    NSAutoreleasePool *pool=[[NSAutoreleasePool alloc] init];
    char fromDisk[64];
    const char *profile,*output;
    int finder=argc<2 || !strncmp(argv[1],"-psn",4);
    if (finder) {
        NSString *dir=[[[NSBundle mainBundle] bundlePath] stringByDeletingLastPathComponent];
        if (!dir || chdir([dir fileSystemRepresentation])) return 2;
        FILE *f=fopen("Antiochus.run","r");
        if (!f || !fgets(fromDisk,sizeof fromDisk,f) || fclose(f)) return 2;
        fromDisk[strcspn(fromDisk,"\r\n")]=0;
        profile=fromDisk;output="Antiochus 0001";
    } else {
        output=argv[1];profile=argc==3?argv[2]:"pharos-gl";
    }
    const char *requested=profile;
    if (!select_scan(&profile)) return 2;
    int enhanced=!strcmp(profile,"pharos-r300"),scene=enhanced || !strcmp(profile,"pharos-gl");
    if ((!scene && strcmp(profile,"gl")) || mkdir(output,0700) || chdir(output)) return 2;
#ifndef PT_LEGACY
    if (mach_timebase_info(&scale)) return 2;
#endif
    journal=fopen("result.txt","w");
    if (!journal || !controls()) return 2;
    SInt32 os=0;
    int mib[2]={CTL_HW,HW_NCPU},cpus=0;size_t len=sizeof cpus;
    Gestalt('sysv',&os);
    if (sysctl(mib,2,&cpus,&len,NULL,0)) cpus=0;
    note("antiochus9 v3 native=osx os=%04lx cpus=%d filter=%s",(unsigned long)os,cpus,requested);
    note("control injected 2/16384 detected");
    [NSApplication sharedApplication];
#ifndef PT_LEGACY
    if (!finder) {
        ProcessSerialNumber psn={0,kCurrentProcess};
        if (TransformProcessType(&psn,kProcessTransformToForegroundApplication) || SetFrontProcess(&psn)) return 2;
    }
#endif
    [NSApp finishLaunching];
    NSRect bounds=NSMakeRect(0,0,scene?PW:N,scene?PH:N);
    NSWindow *win=[[NSWindow alloc] initWithContentRect:bounds styleMask:NSTitledWindowMask
                                   backing:NSBackingStoreBuffered defer:NO];
    if (!win) return 2;
    [win setTitle:scene?(enhanced?@"Antiochus / PHAROS / R300":@"Antiochus / PHAROS"):@"Antiochus GL"];
    [win center];[win makeKeyAndOrderFront:nil];[NSApp activateIgnoringOtherApps:YES];
    for (int k=0;scene?k<SHOTS:native_case(k)!=NULL;k++) {
        if (scene) sprintf(current,"%s-%d",profile,k+1);
        else sprintf(current,"gl-d0-hw-native-%s",native_case(k));
        note("begin %d %s",++sequence,current);
        started=now();
        int stencil=!scene && !strcmp(native_case(k),"stencil");
        NSOpenGLPixelFormatAttribute attrs[]={NSOpenGLPFAAccelerated,NSOpenGLPFANoRecovery,
            NSOpenGLPFADoubleBuffer,NSOpenGLPFAColorSize,24,NSOpenGLPFADepthSize,16,
            NSOpenGLPFAStencilSize,stencil?1:0,0};
        NSOpenGLPixelFormat *fmt=[[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
        if (!fmt) {finish(stencil?"skip":"FAIL","no-accelerated-format");continue;}
        long rid=0,accel=0;
        [fmt getValues:&rid forAttribute:NSOpenGLPFARendererID forVirtualScreen:0];
        [fmt getValues:&accel forAttribute:NSOpenGLPFAAccelerated forVirtualScreen:0];
        note("selection requested=hardware selected=%lx accel=%ld",(unsigned long)rid,accel);
        ctx=[[NSOpenGLContext alloc] initWithFormat:fmt shareContext:nil];
        [fmt release];
        if (!ctx || !accel) {if (ctx) [ctx release];finish("FAIL","no-accelerated-context");continue;}
        [ctx setView:[win contentView]];[ctx makeCurrentContext];[ctx update];
        events();
#ifndef PT_LEGACY
        long sync=1;
        [ctx setValues:&sync forParameter:NSOpenGLCPSwapInterval];
#endif
        unsigned tol=0;
        int rc=native_gl(k,scene,enhanced,&tol);
        if (rc<0) finish("FAIL","context-or-draw-error");
        else if (!rc) finish("skip","missing-feature");
        else if (scene) finish_pharos(1);
        else kat(win,tol,k);
        [NSOpenGLContext clearCurrentContext];[ctx clearDrawable];[ctx release];
    }
    note("end n=%d pass=%d FAIL=%d skip=%d",sequence,sequence-failures-skips,failures,skips);
    [win close];[pool drain];
    if (fclose(journal)) return 2;
    return failures?1:0;
}
