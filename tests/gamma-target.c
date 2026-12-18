/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gamma_target.h"
#include <assert.h>
#include <stdio.h>
static void power(uint32_t t[256], double g, double k) {
    for (int i = 0; i < 256; i++)
        t[i] = (uint32_t)lround(k * lround(255 * pow(i / 255.0, g))) * 0x010101u;
}
int main(void) {
    uint32_t t[256];
    power(t, 1.8 / 2.2, 1); /* Mac OS X's own display profile (Leopard, b6-131r) */
    assert(t[64] == 0x525252 && t[128] == 0x919191);
    assert(pt_gamma_target_18(t) && t[64] == 0x404040 && t[128] == 0x808080 && t[255] == 0xffffff);
    for (int i = 0; i < 256; i++) /* Tiger and Panther round up (b6-131s: 64 -> 0x53, 128 -> 0x92) */
        t[i] = (uint32_t)ceil(255 * pow(i / 255.0, 1.8 / 2.2)) * 0x010101u;
    assert(t[64] == 0x535353 && t[128] == 0x929292 && pt_gamma_target_18(t) && t[128] == 0x808080);
    power(t, 1.8 / 2.2, 0.5); /* a fade at half brightness */
    assert(pt_gamma_target_18(t) && t[255] == 0x808080 && t[128] == 0x404040);
    power(t, 1, 1); /* the identity: an sRGB profile, a calibration to 2.2 */
    assert(!pt_gamma_target_18(t) && t[128] == 0x808080);
    power(t, 1 / 1.2, 1); /* a game's brightness */
    assert(!pt_gamma_target_18(t) && t[128] != 0x808080);
    power(t, 1.8 / 2.5, 1); /* Jaguar's own profile (b6-131s: 64 -> 0x5f) */
    assert(!pt_gamma_target_18(t));
    puts("PASS: Mac OS X's 1.8 display profile and its fades shown as the identity; the identity and other ramps kept");
}
