/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pixels.h"
#include <stdlib.h>
#include <string.h>

RGB actual[COUNT], expected[COUNT], software[COUNT];
typedef char packed_rgb[sizeof(RGB)==3 ? 1 : -1];
RGB rgb(unsigned r,unsigned g,unsigned b) { return (RGB){r,g,b}; }
RGB expand565(unsigned c) {
    return rgb(((c>>11)&31)*255/31,((c>>5)&63)*255/63,(c&31)*255/31);
}
uint32_t checksum(const RGB *p) {
    const uint8_t *s=(const uint8_t *)p;
    uint32_t h=2166136261u;
    for (unsigned i=0;i<sizeof actual;i++) h=(h^s[i])*16777619u;
    return h;
}
Diff compare(const RGB *a,const RGB *b,unsigned tol) {
    Diff d={0,0,COUNT};
    for (unsigned i=0;i<COUNT;i++) {
        unsigned r=abs(a[i].r-b[i].r),g=abs(a[i].g-b[i].g),z=abs(a[i].b-b[i].b);
        unsigned v=r>g?r:g;
        if (z>v) v=z;
        if (v>d.peak) d.peak=v;
        if (v>tol && d.bad++==0) d.first=i;
    }
    return d;
}
int controls(void) {
    memset(actual,0,sizeof actual);
    memset(expected,0,sizeof expected);
    expected[COUNT-1].b=8;
    if (compare(actual,expected,8).bad) return 0;
    actual[0].r=255;
    Diff d=compare(actual,expected,7);
    return d.bad==2 && d.first==0 && d.peak==255 && checksum(actual)!=checksum(expected);
}
