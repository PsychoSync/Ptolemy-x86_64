/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ANT_PIXELS_H
#define ANT_PIXELS_H
#include <stdint.h>
enum { N=128, COUNT=N*N };
typedef struct { uint8_t r,g,b; } RGB;
typedef struct { unsigned bad, peak, first; } Diff;
extern RGB actual[COUNT], expected[COUNT], software[COUNT];
RGB rgb(unsigned r,unsigned g,unsigned b);
RGB expand565(unsigned c);
Diff compare(const RGB *a,const RGB *b,unsigned tol);
uint32_t checksum(const RGB *p);
int controls(void);
#endif
