/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef A9_NATIVE_H
#define A9_NATIVE_H
#include "pharos.h"
#include <stdio.h>
#include <string.h>
#ifndef __OBJC__
typedef void *ConnectionID;
typedef void *GDHandle;
typedef void *WindowPtr;
typedef struct { void *win; } Display;
#define aglSwapBuffers(ctx) native_swap(ctx)
#define LOAD(f) do { f=(__typeof__(f))symbol(lib,#f); if(!f) missing=1; } while(0)
#endif
void native_swap(void *);
void *symbol(void *,const char *);
const char *native_case(int);
int native_gl(int,int,int,unsigned *);
uint32_t now(void);
void events(void);
void witness(void *,int);
void show_frame(void);
void save_check(int,const RGB *,const RGB *);
void note(const char *,...) __attribute__((format(printf,1,2)));
void finish(const char *,const char *);
void finish_pharos(int);
#endif
