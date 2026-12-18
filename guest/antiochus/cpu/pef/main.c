/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Only the frozen test input linked with this executable is run. */
#include <Types.h>
#include <Processes.h>
#include <Files.h>
#include <Events.h>
#include <Gestalt.h>
#include <TextEdit.h>
#include <stdlib.h>
#include <string.h>
#include "../core.h"
#ifdef EXCEPTION_PROBE
/* InterfaceLib, classic PPC raw handler. Only the ABI prefix through PC.lo is used. */
typedef struct { U ctr[2], lr[2], pcHi, pcLo; } Saved;
typedef struct { U theKind; Saved *machineState; } Fault;
typedef long (*Handler)(Fault *);
extern Handler InstallExceptionHandler(Handler);
#else
extern const U packet[];
__asm__(" .data\n.balign 16\n .globl packet\npacket:\n.incbin \"/src/pef/cases.bin\"\n.text");
#endif
static int save(FSSpec *app, const char *name, const void *data, long bytes) {
    FSSpec f;
    Str255 p;
    short ref;
    long n=bytes;
    p[0]=strlen(name);
    memcpy(p+1,name,p[0]);
    if (FSMakeFSSpec(app->vRefNum,app->parID,p,&f)!=fnfErr ||
        FSpCreate(&f,'AnC1','BINA',smSystemScript) || FSpOpenDF(&f,fsWrPerm,&ref)) return 1;
    int bad=FSWrite(ref,&n,data) || n!=bytes;
    return FSClose(ref) || FlushVol(NULL,app->vRefNum) || bad;
}
#ifdef EXCEPTION_PROBE
static volatile U fault, kind, hits;
static long recover(Fault *e) {
    if (!fault || !e || !e->machineState || e->machineState->pcLo!=fault || hits) return -1;
    kind=e->theKind;
    hits++;
    e->machineState->pcLo=fault+4;
    return 0;
}
static int exceptions(FSSpec *app) {
    U *slot=malloc(32);
    if (!slot) return 1;
    const U ops[]={0x7fe31808,0x0fe30000,0};
    U result[8]={0x41435831};
    Handler previous=InstallExceptionHandler(recover);
    for (U i=0;i<3;i++) {
        slot[0]=ops[i]; slot[1]=0x4e800020;
        publish(slot,2);
        hits=kind=0;
        fault=(U)slot;
        invoke(slot,result);
        fault=0;
        result[2*i+1]=hits;
        result[2*i+2]=kind;
    }
    InstallExceptionHandler(previous);

    result[7]=End;
    return save(app,"AC1.traps",result,sizeof result);
}
#endif
/* Publish completion only after closing and flushing the result on a fresh volume. */
static int finish(FSSpec *app) {
    Str255 name={9,'A','C','1','.','t','o','k','e','n'};
    FSSpec f;
    short fd;
    long n=17;
    char data[17];
    OSErr err=FSMakeFSSpec(app->vRefNum,app->parID,name,&f);
    if (err==fnfErr) return 0;
    if (err || FSpOpenDF(&f,fsRdPerm,&fd)) return 6;
    err=FSRead(fd,&n,data);
    if (FSClose(fd) || err || n!=17 || (data[0]!='9' && data[0]!='C')) return 6;
    if (save(app,"AC1.done",data+1,16)) return 6;
    if (data[0]=='9' && (ZeroScrap()<0 || PutScrap(16,'TEXT',data+1)<0)) return 7;
    return 0;
}
int main(void) {
    ProcessSerialNumber ps;
    ProcessInfoRec info={0};
    FSSpec app;
    info.processInfoLength=sizeof info;
    info.processAppSpec=&app;
    if (GetCurrentProcess(&ps) || GetProcessInformation(&ps,&info)) return 2;
#ifdef EXCEPTION_PROBE
    if (exceptions(&app)) return 5;
#else
    long features=0;
    if (packet[3] && (Gestalt('ppcf',&features) || !(features&(1L<<4)))) return 3;
    void *area=malloc(9*4096);
    U *out=malloc(1<<24);
    if (!area || !out) return 4;
    U *base=(U *)(((U)area+4095)&~4095u);
    U mark[3]={(U)base,(U)base+8192,(U)base+16384};
    if (save(&app,"AC1.slot",mark,sizeof mark)) return 5;
    U n=bench(packet,base,out,1<<22);
    if (!n || save(&app,"AC1.state",out,n)) return 5;
#endif
    return finish(&app);
}
