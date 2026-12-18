/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef A9_PHAROS_H
#define A9_PHAROS_H
#include "pixels.h"

enum { PW=640, PH=400, AREA=PW*PH, TILE=64, SHOTS=3, FRAMES=72 };
enum { FLAT, MASONRY, GLASS, WATER };
typedef struct { float x,y,z,q,r,g,b,a,u,v; } PV;
typedef struct { PV p[3]; int material; } Face;
typedef int (*Paint)(int n,RGB *readback);
extern Face faces[];
extern RGB tile[],waves[];
extern int ultra,sceneFrame,waterline;
void make_tile(void);
int compose(int shot,int frame);
void reference(int n,RGB *dst);
typedef struct { unsigned raw,bad,peak,block,marker; } Damage;
Damage damage(const RGB *a,const RGB *b);
int damaged(Damage d);
int select_scan(const char **profile);
int pharos(Paint paint,int shot,void *window);
#endif
