/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_VSA100_3D_H
#define PT_VSA100_3D_H
/* State of VSA-100 triangle setup and command issue (vsa100_3d.c): the triangle being set up and its gradients, the
 * last refused register, buffer swaps queued and done. */
#include <stdint.h>
typedef struct {
    double x, y;
    double attr[12]; /* RGB,A,Z,W,S0,T0,W0,S1,T1,W1 */
} PtVsaVertex;
typedef struct {
    /* Value at vertex A, d/dx, d/dy of RGB,A,Z,W,S0,T0,W0,S1,T1,W1 in fixed point: 12 fraction bits, 32 for the
     * three W, 18 for S and T. */
    int64_t plane[3][12];
    int xy[6]; /* signed 12.4 */
    PtVsaVertex vertex[2];
    unsigned vertices, parity, secondary_pass, chip_id;
    uint32_t refused_reg, refused_value;
    uint32_t secondary[2], overlay[2];
    uint32_t swap[2][4];
    unsigned swaps, pending, irq_wait;
    uint64_t last_swap, enqueue_retrace[2], swaps_done, w24_approx;
} PtVsa1003D;
#endif
