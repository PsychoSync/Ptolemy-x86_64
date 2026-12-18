/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Radeon 9000 (RV250, an R200) 3D draws as the R300 draws optics_draw_build knows: the R200 state its driver programs
 * is translated into a private R300 register image and R300 program state, and the one builder, executor and Metal
 * path run as for the 9700. What Quartz Extreme uses on this card (Tiger 10.4.11, R67.1/R69): TCL position transform,
 * colour 0, texture coordinate set 0, one combiner stage, unit 0 through the R100-compatible texture registers, colour
 * targets 1555/565/8888/4444, alpha test and blending. Anything else is refused with its reason. */
#ifndef OPTICS_R200_H
#define OPTICS_R200_H
#include <stdint.h>
struct OpticsR300State;
typedef struct OpticsR200 OpticsR200;
OpticsR200 *optics_r200_create(void);
void optics_r200_destroy(OpticsR200 *);
/* The R100 bridge uses a different linear fog slope convention. */
void optics_r200_r100_fog(OpticsR200 *, int enabled);
/* Every 3D register write; keeps the TCL vector state (SE_TCL_VECTOR_INDX/DATA, 0x2200/0x2204). */
void optics_r200_write(OpticsR200 *, uint32_t address, uint32_t value);
/* The polygon stipple rows (RE_STIPPLE_ADDR/DATA, 32 words): Tiger's driver writes GL's rows from the last (u423: a
 * 128-row window; the card takes row 31 - (y & 31) of the target, u426), GL's first byte of a row in bits 31:24. */
const uint32_t *optics_r200_stipple(const OpticsR200 *);
/* Something optics_r200_translate reads in the register file changed (the frontend calls it for each new value of a
 * register it reads). The first call turns on reuse: a draw whose opcode and VF_CNTL bits 15:0 are those of the last
 * translated one, with no change between, takes the last image as it is. */
void optics_r200_changed(OpticsR200 *);
/* The R200 registers (the frontend's register file) into the R300 image and program state for one draw packet of
 * opcode 0x34-0x36; 0 with the reason when the state is outside what is translated. */
int optics_r200_translate(OpticsR200 *, const uint32_t *reg, uint8_t opcode, const uint32_t **r300_reg,
                          const struct OpticsR300State **r300_state, const char **reason);
/* Recover texel units of a one-to-one copy before expanding its RECT_LIST. */
void optics_r200_rect_copy(const uint32_t *reg, uint32_t *payload, unsigned words);
/* An immediate draw packet (VF_CNTL, then the vertices) with a primitive only this family has, rewritten in place for
 * the builder; returns the packet's length in words afterwards. 3VRT_LINE_LIST (10): each line comes as three vertices
 * - its two ends and the polygon's next vertex (glPolygonMode lines, u389: a triangle is three packets A B C, B C A,
 * C A B; a quad is four) - and becomes a line list of the ends. RECT_LIST (8): each rectangle comes as three corners
 * (u389: left bottom, left top, right top) and becomes a quad with the fourth; the packet grows by a vertex a
 * rectangle, so the buffer holds words + (words - 1) / 3. Everything else is left as it is. */
unsigned optics_r200_primitive(uint32_t *payload, unsigned words);
#endif
