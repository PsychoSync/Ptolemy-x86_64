/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ANT_TEST_H
#define ANT_TEST_H
#include <Types.h>
#include <Quickdraw.h>
#include <Windows.h>
#include <Events.h>
#include <Files.h>
#include <Processes.h>
#include <stdio.h>
#include <string.h>
#include "pharos.h"

typedef struct { GDHandle gd; WindowPtr win; int index; Rect screen; } Display;
extern int classic;
int selected(const char *prefix);
void save_check(int index,const RGB *frame,const RGB *ref);
void witness(WindowPtr w,int index);
void finish_pharos(int status);
ConnectionID library(const char *name);
void *symbol(ConnectionID lib,const char *name);
#define LOAD(name) do { name=(__typeof__(name))symbol(lib,#name); if (!name) missing=1; } while (0)
void note(const char *fmt,...) __attribute__((format(printf,1,2)));
int begin(const char *id);
void finish(const char *status,const char *reason);
void judge(const char *oracle,unsigned tolerance,int haveSW);
void events(void);
void show_frame(void);
void save_frames(int haveSW);
int family(const char *name);
void run_gl(Display *d);
void run_rave(Display *d);
void run_glide(Display *d);
#endif
