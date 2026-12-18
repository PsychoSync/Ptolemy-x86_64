/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_INPUT_H
#define PT_INPUT_H
#include "platform.h"
enum {
    PT_INPUT_KEY,
    PT_INPUT_RELATIVE,
    PT_INPUT_ABSOLUTE,
    PT_INPUT_RELEASE
};
typedef struct {
    unsigned type, usage, pressed, buttons;
    int32_t x, y, wheel, pan; /* wheel and pan: scroll counts of the guest's mouse (vertical, horizontal) */
    uint16_t classic_axis_x, classic_axis_y; /* AppKit's exact guest pixel in normalized units + 1; zero if unknown */
} PtInputEvent;
/* Main-thread producer. send must COPY the event; never retain the pointer. */
typedef struct {
    void *opaque;
    void (*send)(void *, const PtInputEvent *);
} PtInputSink;
typedef struct {
    _Atomic uint64_t written, read, overflows;
    _Atomic unsigned release;
    PtInputEvent events[128];
    PtEvent *wake;
    _Atomic uint32_t *kick;
} PtInputQueue;
void pt_input_init(PtInputQueue *, PtEvent *, _Atomic uint32_t *);
void pt_input_send(void *, const PtInputEvent *);
int pt_input_take(PtInputQueue *, PtInputEvent *);
/* Classic Mac OS has no driver for the absolute USB tablet, and placing its cursor through the low-memory globals loses
 * moves and clicks to its own mouse driver (u286, u288). So an absolute position is reached through the relative mouse:
 * a step toward it against where the guest shows its cursor. low800: the guest's logical 0x800..0x8ff; x and y:
 * 0..32767 across the screen (CrsrPin); gain16: how far the guest moved per count on the last far step, x16. Returns -1 while the cursor
 * globals are not set up (early boot, another guest), 0 when the cursor is there, 1 with the next step in dx, dy. */
int pt_classic_error(const uint8_t *low800, uint32_t x, uint32_t y, int32_t *ex, int32_t *ey);
int pt_classic_step(const uint8_t *low800, uint32_t x, uint32_t y, int gain16, int32_t *dx, int32_t *dy);
/* pt_classic_error on a screen of width x height to the right of the one CrsrPin holds (Mac OS places a second display
 * there; Mac OS 9 keeps CrsrPin the main screen's when the cursor goes over, b6-028a S1); 0 x 0: CrsrPin's. The cursor
 * crosses over by itself as the steps push it past the edge. */
int pt_classic_error_on(const uint8_t *low800, unsigned width, unsigned height, uint32_t x, uint32_t y, int32_t *ex,
                        int32_t *ey);
/* pt_classic_step's step for an error already known. */
int pt_classic_step_by(int32_t ex, int32_t ey, int gain16, int32_t *dx, int32_t *dy);
/* The x, y for pt_classic_step of the cursor moved dx, dy pixels from where it is, or from the x, y given (from_target),
 * kept inside CrsrPin. -1 as pt_classic_step, or while CrsrState (0x8d0) hides the cursor (a game reads the mouse). */
/* Relative capture uses the same screen as pt_classic_error_on. */
int pt_classic_move_on(const uint8_t *low, unsigned width, unsigned height, int from_target, int32_t dx, int32_t dy,
                       uint32_t *x, uint32_t *y);
int pt_classic_move(const uint8_t *low800, int from_target, int32_t dx, int32_t dy, uint32_t *x, uint32_t *y);
#endif
