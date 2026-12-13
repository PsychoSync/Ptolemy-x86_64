// SPDX-License-Identifier: GPL-2.0-or-later
// The VSA-100 pipeline on the GPU: one pipeline for every state. A batch is one instanced draw, an instance a
// triangle; the vertex function spans the triangle (pt_vsa_tri_corner), the fragment function runs
// pt_vsa100_pipe.h on each of them with the words of both buffers read from the attachments, in the order of the
// triangles, and with the card's memory, which the texture units read their texels from.
// tools/build-optics.sh puts this file behind pt_vsa100_pipe.h into the string vsa100_metal.mm compiles.
#include <metal_stdlib>
using namespace metal;
#include "pt_vsa100_pipe.h"

// the records lie in the buffers as the model wrote them (vsa100_gpu.c asserts the same sizes)
static_assert(sizeof(PtVsaTri) == 328 && sizeof(PtVsaState) == 408 && sizeof(PtVsaTmuTable) == 1120,
              "the records of a batch are shared with the CPU");

struct PtVsaTarget {
    uint width, rows; // of the attachments
};
struct PtVsaCorner {
    float4 position [[position]];
    uint triangle [[flat]];
};
struct PtVsaWords {
    uint color [[color(0)]];
    uint aux [[color(1)]];
};

vertex PtVsaCorner pt_vsa_corner(uint corner [[vertex_id]], uint triangle [[instance_id]],
                                 const device PtVsaTri *tris [[buffer(0)]],
                                 const device PtVsaState *states [[buffer(1)]],
                                 constant PtVsaTarget &target [[buffer(2)]]) {
    const device PtVsaTri *t = &tris[triangle];
    PtVsaPoint at = pt_vsa_tri_corner(t, &states[t->state], corner);
    PtVsaCorner out;
    out.position = float4(at.x * 2 / float(target.width) - 1, 1 - at.y * 2 / float(target.rows), 0, 1);
    out.triangle = triangle;
    return out;
}

fragment PtVsaWords pt_vsa_pixel(PtVsaCorner in [[stage_in]], uint old_color [[color(0)]], uint old_aux [[color(1)]],
                                 const device PtVsaTri *tris [[buffer(0)]],
                                 const device PtVsaState *states [[buffer(1)]],
                                 device atomic_uint *add [[buffer(3)]],
                                 const device PtVsaTmuTable *tables [[buffer(4)]],
                                 const device uint8_t *ram [[buffer(5)]]) {
    const device PtVsaTri *t = &tris[in.triangle]; /* the records in place, not copied per pixel */
    PtVsaPixel p = pt_vsa_pipe_surface(t, &states[t->state], tables, ram, int(in.position.x), int(in.position.y),
                                       old_color, old_aux);
    for (uint k = 0; k < 6; k++)
        if (p.flags & (uint(PT_VSA_PX_CHROMA_FAIL) << k))
            atomic_fetch_add_explicit(&add[k], 1, memory_order_relaxed);
    if (p.flags & PT_VSA_PX_ADVANCE)
        atomic_fetch_add_explicit(&add[PT_VSA_ADD_STIPPLE], 1, memory_order_relaxed);
    PtVsaWords out; // a pixel the pipeline leaves alone gets its old words back
    out.color = p.color;
    out.aux = p.aux;
    return out;
}

// Discrete-GPU path (no framebuffer fetch): direct shared buffer read/write ordered by split render passes.
fragment void pt_vsa_pixel_buf16(PtVsaCorner in [[stage_in]],
                                 device ushort *color_buf [[buffer(6)]],
                                 device ushort *aux_buf [[buffer(7)]],
                                 constant PtVsaTarget &target [[buffer(2)]],
                                 const device PtVsaTri *tris [[buffer(0)]],
                                 const device PtVsaState *states [[buffer(1)]],
                                 device atomic_uint *add [[buffer(3)]],
                                 const device PtVsaTmuTable *tables [[buffer(4)]],
                                 const device uint8_t *ram [[buffer(5)]]) {
    uint2 pos = uint2(in.position.xy);
    uint idx = pos.y * target.width + pos.x;
    uint old_color = color_buf[idx];
    uint old_aux = aux_buf[idx];
    const device PtVsaTri *t = &tris[in.triangle];
    PtVsaPixel p = pt_vsa_pipe_surface(t, &states[t->state], tables, ram, int(pos.x), int(pos.y),
                                       old_color, old_aux);
    for (uint k = 0; k < 6; k++)
        if (p.flags & (uint(PT_VSA_PX_CHROMA_FAIL) << k))
            atomic_fetch_add_explicit(&add[k], 1, memory_order_relaxed);
    if (p.flags & PT_VSA_PX_ADVANCE)
        atomic_fetch_add_explicit(&add[PT_VSA_ADD_STIPPLE], 1, memory_order_relaxed);
    if (p.color != old_color)
        color_buf[idx] = ushort(p.color);
    if (p.aux != old_aux)
        aux_buf[idx] = ushort(p.aux);
}

fragment void pt_vsa_pixel_buf32(PtVsaCorner in [[stage_in]],
                                 device uint *color_buf [[buffer(6)]],
                                 device uint *aux_buf [[buffer(7)]],
                                 constant PtVsaTarget &target [[buffer(2)]],
                                 const device PtVsaTri *tris [[buffer(0)]],
                                 const device PtVsaState *states [[buffer(1)]],
                                 device atomic_uint *add [[buffer(3)]],
                                 const device PtVsaTmuTable *tables [[buffer(4)]],
                                 const device uint8_t *ram [[buffer(5)]]) {
    uint2 pos = uint2(in.position.xy);
    uint idx = pos.y * target.width + pos.x;
    uint old_color = color_buf[idx];
    uint old_aux = aux_buf[idx];
    const device PtVsaTri *t = &tris[in.triangle];
    PtVsaPixel p = pt_vsa_pipe_surface(t, &states[t->state], tables, ram, int(pos.x), int(pos.y),
                                       old_color, old_aux);
    for (uint k = 0; k < 6; k++)
        if (p.flags & (uint(PT_VSA_PX_CHROMA_FAIL) << k))
            atomic_fetch_add_explicit(&add[k], 1, memory_order_relaxed);
    if (p.flags & PT_VSA_PX_ADVANCE)
        atomic_fetch_add_explicit(&add[PT_VSA_ADD_STIPPLE], 1, memory_order_relaxed);
    if (p.color != old_color)
        color_buf[idx] = p.color;
    if (p.aux != old_aux)
        aux_buf[idx] = p.aux;
}
