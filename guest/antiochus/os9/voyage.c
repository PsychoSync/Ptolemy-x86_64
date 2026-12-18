/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef PT_TIGER
#include "native.h"
#else
#include "test.h"
#include <Timer.h>

typedef struct { uint32_t hi,lo; } Stamp;
extern pascal void Microseconds(Stamp *);
static uint32_t now(void) {Stamp t;Microseconds(&t);return t.lo;}
#endif
#include <stdlib.h>
static RGB image[AREA],truth[AREA];
static char summary[300];
static int visual,stalls,scan=-1;
/* Optional diagnostic replay. 24 disjoint triplets cover all 72 frames. */
int select_scan(const char **profile) {
    const char *s=*profile;
    if (strncmp(s,"scan",4)) return 1;
    if (s[4]<'0' || s[4]>'2' || s[5]<'0' || s[5]>'9' || strncmp(s+6,"-pharos-",8)) return 0;
    scan=10*(s[4]-'0')+s[5]-'0';
    *profile=s+7;
    return scan<24;
}
static int order(const void *a,const void *b) {
    uint32_t x=*(const uint32_t *)a,y=*(const uint32_t *)b;
    return (x>y)-(x<y);
}
static uint32_t hash(const RGB *p) {
    const uint8_t *s=(const uint8_t *)p;
    uint32_t h=2166136261u;
    for (unsigned i=0;i<sizeof image;i++) h=(h^s[i])*16777619u;
    return h;
}
int pharos(Paint paint,int shot,void *window) {
    uint32_t us[FRAMES],cpu[FRAMES],sum=0,high=0;
    unsigned triangles=0;
    visual=stalls=0;
    note("pharos shot=%d width=%d height=%d warmup=3 frames=%d",shot+1,PW,PH,FRAMES);
    for (int i=0;i<3;i++) if (!paint(compose(shot,0),NULL)) return 0;
    uint32_t start=now();
    for (int i=0;i<FRAMES;i++) {
        events();
        int n=compose(shot,i);
        cpu[i]=now()-start;
        if (!n || !paint(n,NULL)) {note("paint_error frame=%d",i);return 0;}
        uint32_t stop=now();
        us[i]=stop-start;
        if (!us[i] || cpu[i]>us[i] || us[i]>20000000) return 0;
        if (us[i]>us[high]) high=i;
        sum+=us[i];triangles+=n;
        if (sum>16000000) {note("time_limit frame=%d",i);return 0;}
        start=stop;
    }
    /* All journal I/O and readback are outside the cadence measurement. */
    for (int i=0;i<FRAMES;i+=12) {
        char buf[460];int pos=0;
        for (int j=i;j<i+12;j++)
            pos+=sprintf(buf+pos," %lu/%lu",(unsigned long)us[j],(unsigned long)cpu[j]);
        note("pace %d%s",i,buf);
    }
    qsort(us,FRAMES,sizeof *us,order);
    uint32_t mid=us[(FRAMES-1)/2],threshold=mid*5/2;
    if (threshold<50000) threshold=50000;
    for (int i=0;i<FRAMES;i++) if (us[i]>threshold) stalls++;
    static const int frames[]={0,35,71};
    for (int i=0;i<3;i++) {
        int frame=scan<0?frames[i]:scan+24*i;
        int n=compose(shot,frame);
        memset(image,0xa5,sizeof image);
        if (!n || !paint(n,image)) {note("read_error key=%d",i);return 0;}
        show_frame();
        if (i==1) witness((WindowPtr)window,i);
        reference(n,truth);
        Damage d=damage(image,truth);
        visual+=!!damaged(d);
        note("check key=%d frame=%d tris=%d raw=%u bad=%u max=%u block=%u marker=%u rgb=%08lx kat=%08lx",
             i,frame,n,d.raw,d.bad,d.peak,d.block,d.marker,(unsigned long)hash(image),(unsigned long)hash(truth));
        save_check(i,image,truth);
    }
    sprintf(summary,"oracle=PHAROS frames=%d tris=%u fps100=%lu p50us=%lu p95us=%lu maxus=%lu worst=%lu stalls=%d visual=%d",
            FRAMES,triangles,(unsigned long)(100000000.0*FRAMES/sum),(unsigned long)mid,
            (unsigned long)us[(FRAMES*95+99)/100-1],(unsigned long)us[FRAMES-1],(unsigned long)high,stalls,visual);
    return 1;
}
void finish_pharos(int status) {
    if (!status) finish("FAIL","scene-or-io-error");
    else finish(visual || stalls?"FAIL":"pass",summary);
}
