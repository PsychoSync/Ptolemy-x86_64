/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "test.h"
#include <Fonts.h>
#include <Dialogs.h>
#include <Menus.h>
#include <Gestalt.h>
#include <TextEdit.h>
#include <stdarg.h>
#include <stdlib.h>

static FSSpec report;
static int32_t folder;
static short volume;
static unsigned serial,failed,passed,skipped;
static char filter[80]="all",requested[80]="all",current[88];
static uint32_t started;
static long checkpoint,checkpointSize;
static char token[17];
int classic;
static int observe;

static void pas(Str255 p,const char *s) {
    size_t n=strlen(s);
    if (n>255) exit(2);
    p[0]=n;
    memcpy(p+1,s,n);
}
static OSErr spec(int32_t parent,const char *name,FSSpec *out) {
    Str255 p;
    pas(p,name);
    return FSMakeFSSpec(volume,parent,p,out);
}
static void write_all(short ref,const void *bytes,long count) {
    long n=count;
    if (FSWrite(ref,&n,bytes) || n!=count) exit(2);
}
static void close_file(short ref) {
    if (FSClose(ref) || FlushVol(NULL,volume)) exit(2);
}
static void line(const char *s) {
    short ref;
    if (FSpOpenDF(&report,fsWrPerm,&ref) || SetFPos(ref,fsFromLEOF,0)) exit(2);
    write_all(ref,s,strlen(s));
    write_all(ref,"\n",1);
    close_file(ref);
}
void note(const char *fmt,...) {
    char buf[1024]="# ";
    va_list args;
    va_start(args,fmt);
    int n=vsnprintf(buf+2,sizeof buf-2,fmt,args);
    va_end(args);
    if (n<0 || n>=(int)sizeof buf-2) exit(2);
    for (char *p=buf;*p;p++) if (*p=='\n' || *p=='\r') *p=' ';
    line(buf);
}
static void ppm(const char *name,const RGB *p,int width,int height) {
    char header[32];
    FSSpec f;
    short ref;
    sprintf(header,"P6\n%d %d\n255\n",width,height);
    if (spec(folder,name,&f)!=fnfErr || FSpCreate(&f,'AnG9','BINA',smSystemScript) ||
        FSpOpenDF(&f,fsWrPerm,&ref)) exit(2);
    write_all(ref,header,strlen(header));
    write_all(ref,p,width*height*sizeof *p);
    close_file(ref);
}
static void picture(char kind,const RGB *p) {
    char name[24];
    sprintf(name,"%04u-%c.ppm",serial,kind);
    ppm(name,p,N,N);
}
void save_check(int index,const RGB *frame,const RGB *ref) {
    char name[24];
    sprintf(name,"%04u-%d-a.ppm",serial,index);
    ppm(name,frame,PW,PH);
    sprintf(name,"%04u-%d-k.ppm",serial,index);
    ppm(name,ref,PW,PH);
}
/* Optional Tiger-side capture. A missing acknowledgement is never a match. */
void witness(WindowPtr w,int index) {
    if (!observe || classic!=1 || !w) return;
    Point pt={0,0};
    SetPort(w);LocalToGlobal(&pt);
    char name[24];
    sprintf(name,"%04u-%d.ok",serial,index);
    FSSpec f;
    if (spec(folder,name,&f)!=fnfErr) {note("stale_ack=%s",name);return;}
    note("hold %04u-%d x=%d y=%d",serial,index,pt.h,pt.v);
    uint32_t start=TickCount();
    do {
        show_frame();
        if (!spec(folder,name,&f)) {note("ack %04u-%d",serial,index);return;}
    } while (TickCount()-start<240);
    note("missing_ack %04u-%d",serial,index);
}
void events(void) {
    EventRecord ev;
    for (int i=0;i<4;i++) {
        if (!WaitNextEvent(everyEvent,&ev,0,NULL)) continue;
        if (ev.what==updateEvt) {
            WindowPtr w=(WindowPtr)ev.message;
            BeginUpdate(w);
            EndUpdate(w);
        }
    }
}
/* Optional status channel on a disposable test guest. Manual runs never touch Scrap. */
static void progress(const char *state) {
    if (!*token || classic!=0) return;
    char buf[132];
    int n=sprintf(buf,"A9 %s %u %s",token,serial,state);
    if (ZeroScrap()<0 || PutScrap(n,'TEXT',buf)<0) exit(2);
}
int selected(const char *s) {
    return strcmp(filter,"all") && family(s);
}
int family(const char *s) {
    return !strcmp(filter,"all") || (!strncmp(filter,s,strlen(s)) &&
        (!filter[strlen(s)] || filter[strlen(s)]=='-'));
}
/* Leave a real result even if the next synchronous driver call never returns. */
static void arm(void) {
    char buf[160];
    short ref;
    checkpointSize=sprintf(buf,"%s FAIL n=%u timeout=unknown interrupted\n",current,serial);
    if (FSpOpenDF(&report,fsWrPerm,&ref) || SetFPos(ref,fsFromLEOF,0) || GetFPos(ref,&checkpoint)) exit(2);
    write_all(ref,buf,checkpointSize);
    close_file(ref);
}
static void commit(void) {
    char buf[160];
    short ref;
    int n=sprintf(buf,"# committed %u %s",serial,current);
    if (n<0 || n>=checkpointSize) exit(2);
    memset(buf+n,' ',checkpointSize-n-1);
    if (FSpOpenDF(&report,fsWrPerm,&ref) || SetFPos(ref,fsFromStart,checkpoint)) exit(2);
    write_all(ref,buf,checkpointSize-1);
    close_file(ref);
}
int begin(const char *id) {
    if (strcmp(filter,"all") && strcmp(filter,id) &&
        (strncmp(id,filter,strlen(filter)) || id[strlen(filter)]!='-')) return 0;
    if (*current || strlen(id)>=sizeof current) exit(2);
    strcpy(current,id);
    serial++;
    note("begin %u %s",serial,id);
    arm();
    progress(id);
    events();
    started=TickCount();
    memset(actual,0xa5,sizeof actual);
    memset(software,0x5a,sizeof software);
    memset(expected,0,sizeof expected);
    return 1;
}
void finish(const char *status,const char *reason) {
    char buf[512];
    uint32_t ticks=TickCount()-started;
    int late=ticks>1200;
    if (late) status="FAIL";
    if (!strcmp(status,"pass")) passed++;
    else if (!strcmp(status,"skip")) skipped++;
    else failed++;
    int n=snprintf(buf,sizeof buf,"%s %s n=%u ticks=%lu timeout=%d %s",current,status,serial,(unsigned long)ticks,late,reason);
    if (!current[0] || n<0 || n>=(int)sizeof buf) exit(2);
    line(buf);
    commit();
    current[0]=0;
    events();
}
void show_frame(void) {
    uint32_t t=TickCount();
    EventRecord ev;
    while ((uint32_t)(TickCount()-t)<8) {
        if (WaitNextEvent(everyEvent,&ev,1,NULL) && ev.what==updateEvt) {
            BeginUpdate((WindowPtr)ev.message);
            EndUpdate((WindowPtr)ev.message);
        }
    }
}
void save_frames(int haveSW) {
    picture('a',actual);
    picture('k',expected);
    if (haveSW) picture('s',software);
}
void judge(const char *oracle,unsigned tolerance,int haveSW) {
    Diff d=compare(actual,expected,tolerance);
    Diff s={0,0,COUNT},cross={0,0,COUNT};
    if (haveSW) {
        s=compare(software,expected,tolerance);
        cross=compare(actual,software,tolerance);
    }
    int fail=d.bad || s.bad || cross.bad;
    char detail[340];
    unsigned first=d.bad?d.first:s.bad?s.first:cross.first;
    if (first<COUNT) {
        RGB a=actual[first], b=expected[first];
        note("first x=%u y=%u actual=%u,%u,%u kat=%u,%u,%u",first%N,first/N,a.r,a.g,a.b,b.r,b.g,b.b);
        if (haveSW) {
            RGB p=software[first];
            note("first sw=%u,%u,%u",p.r,p.g,p.b);
        }
    }
    if (fail || observe || TickCount()-started>1200) {
        save_frames(haveSW);
    }
    sprintf(detail,"oracle=%s tol=%u bad=%u max=%u sw=%d swbad=%u swmax=%u cross=%u crossmax=%u rgb=%08lx kat=%08lx ref=%08lx",
            oracle,tolerance,d.bad,d.peak,haveSW,s.bad,s.peak,cross.bad,cross.peak,
            (unsigned long)checksum(actual),(unsigned long)checksum(expected),
            (unsigned long)(haveSW?checksum(software):0));
    finish(fail?"FAIL":"pass",detail);
}
ConnectionID library(const char *name) {
    Str255 p,err;
    Ptr entry;
    ConnectionID lib=NULL;
    pas(p,name);
    OSErr e=GetSharedLibrary(p,kPowerPCArch,kReferenceCFrag,&lib,&entry,err);
    note("cfm %s status=%d",name,e);
    return e?NULL:lib;
}
void *symbol(ConnectionID lib,const char *name) {
    Str255 p;
    Ptr addr=NULL;
    SymClass cls=0;
    pas(p,name);
    OSErr e=FindSymbol(lib,p,&addr,&cls);
    if (e || cls!=2 || !addr) {
        note("symbol %s status=%d class=%u",name,e,cls);
        return NULL;
    }
    return addr;
}
static int prepare(void) {
    ProcessSerialNumber me;
    ProcessInfoRec info={0};
    FSSpec app,f;
    info.processInfoLength=sizeof info;
    info.processAppSpec=&app;
    if (GetCurrentProcess(&me) || GetProcessInformation(&me,&info)) return 0;
    volume=app.vRefNum;
    OSErr e=spec(app.parID,"Antiochus.run",&f);
    if (!e) {
        char buf[128];
        short ref;
        long n=sizeof buf;
        if (FSpOpenDF(&f,fsRdPerm,&ref)) return 0;
        e=FSRead(ref,&n,buf);
        if (FSClose(ref) || e!=eofErr || n<=0 || n>=(long)sizeof buf) return 0;
        buf[n]=0;
        buf[strcspn(buf,"\r\n")]=0;
        char *s=buf;
        if (!strncmp(s,"watch ",6)) {
            s+=6;
            if (strspn(s,"0123456789abcdef")!=16 || s[16]!=' ') return 0;
            memcpy(token,s,16);
            s+=17;
        }
        if (!strncmp(s,"witness-",8)) {observe=1;s+=8;}
        if (!strcmp(s,"pharos")) s="pharos-gl";
        if (!*s || strlen(s)>=sizeof filter || strspn(s,"abcdefghijklmnopqrstuvwxyz0123456789-")!=strlen(s)) return 0;
        strcpy(requested,s);
        const char *profile=s;
        if (!select_scan(&profile)) return 0;
        strcpy(filter,profile);
    } else if (e!=fnfErr) return 0;
    for (int i=1;i<=9999;i++) {
        char name[32];
        sprintf(name,"Antiochus %04d",i);
        e=spec(app.parID,name,&f);
        if (!e) continue;
        if (e!=fnfErr || FSpDirCreate(&f,smSystemScript,&folder)) return 0;
        if (spec(folder,"result.txt",&report)!=fnfErr || FSpCreate(&report,'AnG9','TEXT',smSystemScript)) return 0;
        SetFrontProcess(&me);
        return 1;
    }
    return 0;
}
int main(void) {
    InitGraf(&qd.thePort); InitFonts(); InitWindows(); InitMenus(); TEInit(); InitDialogs(NULL); InitCursor();
    if (!prepare()) {SysBeep(10);return 2;}
    SInt32 vers=0,box=0;
    Gestalt(gestaltSystemVersion,&vers);
    OSErr e=Gestalt('bbox',&box);
    classic=e?(e==-5551?0:-1):!!(box&1);
    note("antiochus9 v3 os=%04lx bbox_err=%d bbox=%08lx classic=%d filter=%s",
        (unsigned long)vers,e,(unsigned long)box,classic,requested);
    if (observe) note("witness requested classic=%d",classic);
    progress("init");
    if (!controls()) {line("control FAIL comparator");return 2;}
    note("control injected 2/16384 detected");
    if (!strcmp(filter,"negative") && begin("negative")) {
        memset(actual,0,sizeof actual);
        actual[COUNT-1].b=255;
        judge("KAT",0,0);
    }
    int index=0;
    GDHandle mainDevice=GetMainDevice();
    GrafPtr original;
    GetPort(&original);
    for (GDHandle g=GetDeviceList();g;g=GetNextDevice(g)) {
        if (!TestDeviceAttribute(g,13) || !TestDeviceAttribute(g,15)) continue;
        Display d={g,NULL,index++,(**g).gdRect};
        Rect r=d.screen;
        note("display d%d main=%d bounds=%d,%d,%d,%d depth=%d",d.index,g==GetMainDevice(),
             r.left,r.top,r.right,r.bottom,(**(**g).gdPMap).pixelSize);
        if (!strcmp(filter,"negative")) break;
        Str255 title;
        pas(title,"Antiochus 9");
        int scene=selected("pharos");
        if (scene && g!=mainDevice) continue;
        if (scene && !selected("pharos-gl") && !selected("pharos-r300") && !selected("pharos-rave")) continue;
        if (!scene && !family("gl") && !family("rave")) continue;
        int width=scene?PW:N,h=scene?PH:N;
        if (scene && (r.right-r.left<width || r.bottom-r.top<h+48)) {
            if (begin(filter)) finish("skip","screen-too-small");
            continue;
        }
        int left=scene?(r.right+r.left-width)/2:r.left+40;
        int top=scene?(r.top+r.bottom-h+40)/2:r.top+64;
        if (scene) pas(title,"Antiochus 9  /  PHAROS");
        SetRect(&r,left,top,left+width,top+h);
        d.win=NewCWindow(NULL,&r,title,true,documentProc,(WindowPtr)-1L,false,0);
        if (!d.win) {note("window unavailable d%d",d.index);failed++;continue;}
        SetPort(d.win);
        events();
        if (family("gl") || selected("pharos-gl") || selected("pharos-r300")) run_gl(&d);
        if (family("rave") || selected("pharos-rave")) run_rave(&d);
        SetPort(original);
        DisposeWindow(d.win);
    }
    /* A mode change can invalidate the screen enumeration. Run Glide last. */
    if ((family("glide") || selected("pharos-fx16") || selected("pharos-fx32")) && mainDevice) {
        Display d={mainDevice,NULL,0,(**mainDevice).gdRect};
        Rect r;
        SetRect(&r,40,64,40+N,64+N);
        Str255 title;
        pas(title,"Antiochus Glide");
        d.win=NewCWindow(NULL,&r,title,true,documentProc,(WindowPtr)-1L,false,0);
        if (d.win) {
            SetPort(d.win); events(); run_glide(&d);
            SetPort(original); DisposeWindow(d.win);
        } else failed++;
    }
    if (!serial) {note("no matching cases");failed++;}
    note("end n=%u pass=%u FAIL=%u skip=%u",serial,passed,failed,skipped);
    progress("done");
    if (*token && !classic) show_frame();
    return failed?1:0;
}
