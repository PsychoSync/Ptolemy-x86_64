/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_GAMMA_TARGET_H
#define PT_GAMMA_TARGET_H
#include <math.h>
#include <stdint.h>
/* GitHub #19. For a display without EDID, Mac OS X 10.3-10.5 makes its own profile ("Display", in
 * Library/ColorSync/Profiles/Displays) that aims at gamma 1.8 on a screen it takes for 2.2. The output ramp is
 * v^(1.8/2.2): 64 -> 0x52 or 0x53, 128 -> 0x91 or 0x92 (b6-131r, b6-131s), and a fade scales it. The Mac shows the
 * guest's pixels as sRGB, so that ramp washes the picture out. For such a ramp (0x00RRGGBB per input level, each
 * channel within 1.5 of the curve at its own scale) this returns 1 and makes it the identity at the same scale.
 * Any other ramp (a calibration, a game's brightness, Jaguar's 1.8/2.5) is left as it is. */
static inline int pt_gamma_target_18(uint32_t t[256]) {
    double k[3];
    for (int c = 0; c < 3; c++) {
        k[c] = (t[255] >> (16 - 8 * c) & 255) / 255.0;
        for (int i = 1; i < 255; i++)
            if (fabs((double)(t[i] >> (16 - 8 * c) & 255) - k[c] * 255 * pow(i / 255.0, 1.8 / 2.2)) > 1.5)
                return 0;
    }
    for (int i = 0; i < 256; i++)
        t[i] = (uint32_t)lround(k[0] * i) << 16 | (uint32_t)lround(k[1] * i) << 8 | (uint32_t)lround(k[2] * i);
    return 1;
}
#endif
