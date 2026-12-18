/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Keyboard and pointer events from the Mac's window to the guest: a queue from the window's thread to the CPU owner,
 * which feeds them to the USB keyboard, tablet and mouse. */
#include "input.h"
#include <string.h>
void pt_input_init(PtInputQueue *q, PtEvent *wake, _Atomic uint32_t *kick) {
    memset(q, 0, sizeof *q);
    atomic_init(&q->written, 0);
    atomic_init(&q->read, 0);
    atomic_init(&q->overflows, 0);
    atomic_init(&q->release, 0);
    q->wake = wake;
    q->kick = kick;
}
void pt_input_send(void *opaque, const PtInputEvent *e) {
    PtInputQueue *q = opaque;
    uint64_t w = atomic_load_explicit(&q->written, memory_order_relaxed);
    if (w - atomic_load_explicit(&q->read, memory_order_acquire) >= 128) {
        atomic_fetch_add_explicit(&q->overflows, 1, memory_order_relaxed);
        atomic_store_explicit(&q->release, 1, memory_order_release);
    } else {
        q->events[w % 128] = *e;
        atomic_store_explicit(&q->written, w + 1, memory_order_release);
    }
    if (q->kick)
        atomic_store_explicit(q->kick, 1, memory_order_release);
    if (q->wake)
        pt_event_signal(q->wake);
}
int pt_input_take(PtInputQueue *q, PtInputEvent *e) {
    if (atomic_exchange_explicit(&q->release, 0, memory_order_acq_rel)) {
        uint64_t w = atomic_load_explicit(&q->written, memory_order_acquire);
        atomic_store_explicit(&q->read, w, memory_order_release);
        *e = (PtInputEvent){.type = PT_INPUT_RELEASE};
        return 1;
    }
    uint64_t r = atomic_load_explicit(&q->read, memory_order_relaxed);
    if (r == atomic_load_explicit(&q->written, memory_order_acquire))
        return 0;
    *e = q->events[r % 128];
    atomic_store_explicit(&q->read, r + 1, memory_order_release);
    return 1;
}
/* Far from the target (an axis more than 8 off): the distance on that axis divided by the gain the guest showed (gain16:
 * x16), at least one count, at most 64, and nothing on an axis already near, as the guest accelerates by the larger of the
 * two. Near: at most 4 counts a step, where the guest moves count for count. */
static int32_t nd_classic_part(int e, int gain16, int far) {
    if (!far)
        return e > 4 ? 4 : e < -4 ? -4 : e;
    if (e >= -8 && e <= 8)
        return 0;
    int d = e * 16 / gain16;
    if (!d)
        d = e > 0 ? 1 : -1;
    return d > 64 ? 64 : d < -64 ? -64 : d;
}
int pt_classic_error(const uint8_t *low, uint32_t x, uint32_t y, int32_t *dx, int32_t *dy) {
    return pt_classic_error_on(low, 0, 0, x, y, dx, dy);
}
int pt_classic_error_on(const uint8_t *low, unsigned width, unsigned height, uint32_t x, uint32_t y, int32_t *dx,
                        int32_t *dy) {
    /* CrsrPin (0x834): the rectangle the pointer is kept in, top, left, bottom, right; CrsrCouple (0x8cf) is 0xff once
     * the cursor follows the mouse; Mouse (0x830): where the cursor is, v then h. */
    int top = (int16_t)pt_read_be(low + 0x34, 2), left = (int16_t)pt_read_be(low + 0x36, 2);
    int bottom = (int16_t)pt_read_be(low + 0x38, 2), right = (int16_t)pt_read_be(low + 0x3a, 2);
    if (low[0xcf] != 0xff || top < 0 || left < 0 || bottom - top < 200 || right - left < 320)
        return -1;
    if (width && height) { /* the screen to the right of the one CrsrPin holds, as Mac OS places a second display */
        left = right;
        right = left + (int)width;
        bottom = top + (int)height;
    }
    x = x > 32767 ? 32767 : x;
    y = y > 32767 ? 32767 : y;
    int ex = left + (int)(x * (uint32_t)(right - left) / 32768) - (int16_t)pt_read_be(low + 0x32, 2);
    int ey = top + (int)(y * (uint32_t)(bottom - top) / 32768) - (int16_t)pt_read_be(low + 0x30, 2);
    *dx = ex;
    *dy = ey;
    return ex || ey;
}
int pt_classic_step_by(int32_t ex, int32_t ey, int gain16, int32_t *dx, int32_t *dy) {
    int far = ex > 8 || ex < -8 || ey > 8 || ey < -8;
    *dx = nd_classic_part(ex, gain16, far);
    *dy = nd_classic_part(ey, gain16, far);
    return ex || ey;
}
int pt_classic_step(const uint8_t *low, uint32_t x, uint32_t y, int gain16, int32_t *dx, int32_t *dy) {
    int32_t ex, ey;
    if (pt_classic_error(low, x, y, &ex, &ey) < 0)
        return -1;
    return pt_classic_step_by(ex, ey, gain16, dx, dy);
}
int pt_classic_move(const uint8_t *low, int from_target, int32_t dx, int32_t dy, uint32_t *x, uint32_t *y) {
    return pt_classic_move_on(low, 0, 0, from_target, dx, dy, x, y);
}
int pt_classic_move_on(const uint8_t *low, unsigned width, unsigned height, int from_target, int32_t dx, int32_t dy,
                       uint32_t *x, uint32_t *y) {
    int32_t ex, ey;
    if (pt_classic_step(low, 0, 0, 16, &ex, &ey) < 0 || pt_read_be(low + 0xd0, 2))
        return -1;
    int top = (int16_t)pt_read_be(low + 0x34, 2), left = (int16_t)pt_read_be(low + 0x36, 2);
    int h = (int16_t)pt_read_be(low + 0x38, 2) - top, w = (int16_t)pt_read_be(low + 0x3a, 2) - left;
    if (width && height) {
        left += w;
        w = (int)width;
        h = (int)height;
    }
    int64_t px = (int64_t)dx + (from_target ? (int)(*x * (uint32_t)w / 32768) : (int16_t)pt_read_be(low + 0x32, 2) - left);
    int64_t py = (int64_t)dy + (from_target ? (int)(*y * (uint32_t)h / 32768) : (int16_t)pt_read_be(low + 0x30, 2) - top);
    px = px < 0 ? 0 : px >= w ? w - 1 : px;
    py = py < 0 ? 0 : py >= h ? h - 1 : py;
    *x = ((uint32_t)px * 32768 + (uint32_t)w - 1) / (uint32_t)w; /* the least x that pt_classic_step takes to px */
    *y = ((uint32_t)py * 32768 + (uint32_t)h - 1) / (uint32_t)h;
    return 0;
}
