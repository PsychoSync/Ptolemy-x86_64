/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Discrete-GPU Metal smoke test under MTL_DEBUG_LAYER=1:
 *  1. Query and log OpticsGPUCaps from PtR2Renderer / id<MTLDevice>.
 *  2. R300 ROP (GL_LOGIC_OP) with ping-pong destination readback (or [[color(0)]] when supported).
 *  3. R200 fixed-function translation -> Metal PVS+US pipeline compile and GPU draw readback.
 *  4. 16-bit texture decode (OPTICS_PIXEL_RGB565_LE via optics_unpack compute shader) and textured draw.
 *  5. MetalFX spatial scaler initialization (when caps.supportsMetalFXSpatial is true).
 *  6. GPU-to-CPU color and depth growth + readback accuracy (copyDepth:to: + copyDepthReadback:).
 *  7. Discrete upload reuse and exact readback across large dynamic vertex/index streams. */
#import <Metal/Metal.h>
#import <objc/message.h>
#include "renderer.h"
extern "C" {
#include "draw.h"
#include "pixel.h"
#include "r200.h"
}
#include <algorithm>
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>
#if defined(__x86_64__)
extern "C" {
#include "optics-metal.h"
}
#endif

static void finish_batch(PtR2Renderer *r) {
    NSError *e = nil;
    PtR2Ticket t = [r commit:&e];
    if (!t.sequence)
        fprintf(stderr, "commit failed: %s\n", e ? e.localizedDescription.UTF8String : "?");
    assert(t.sequence);
    for (unsigned n = 0; n < 5000; n++) {
        PtR2Completion c;
        while ([r poll:&c]) {
            assert(c.success);
            if (c.ticket.sequence == t.sequence)
                return;
        }
        usleep(1000);
    }
    assert(!"GPU batch timed out");
}

static std::vector<uint8_t> read_target(PtR2Renderer *r, PtR2Target *t) {
    NSError *e = nil;
    PtR2Readback *rb = [r readback:t resolveControl:1 error:&e];
    assert(rb);
    finish_batch(r);
    NSData *d = [r copyReadback:rb error:&e];
    assert(d && d.length == (size_t)t.width * t.height * 4);
    const uint8_t *p = (const uint8_t *)d.bytes;
    return std::vector<uint8_t>(p, p + d.length);
}

static PtR2Raster default_raster(uint32_t w, uint32_t h) {
    PtR2Raster raster = {};
    raster.width = w;
    raster.height = h;
    raster.zfar = 1.0;
    raster.scissorWidth = w;
    raster.scissorHeight = h;
    raster.depthCompare = 7; /* always */
    return raster;
}

static void draw_quad(PtR2Renderer *r, PtR2Program *prog, PtR2Target *t, float z, const float *rgba,
                      NSArray<PtR2Texture *> *textures, const PtR2Raster &raster) {
    const float v[3][8] = {
            {-1.0f, 1.0f, z, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
            {3.0f, 1.0f, z, 1.0f, 2.0f, 0.0f, 0.0f, 1.0f},
            {-1.0f, -3.0f, z, 1.0f, 0.0f, 2.0f, 0.0f, 1.0f},
    };
    const uint32_t idx[3] = {0, 1, 2};
    static float vc[256 * 4], fc[32 * 4];
    memset(vc, 0, sizeof vc);
    memset(fc, 0, sizeof fc);
    if (rgba)
        memcpy(fc, rgba, 4 * sizeof(float));
    NSError *e = nil;
    BOOL ok = [r draw:prog
                       target:t
                     vertices:v
                        count:3
                      indices:idx
                        count:3
              vertexConstants:vc
            fragmentConstants:fc
                     textures:textures
                       linear:NO
                       raster:raster
                        error:&e];
    if (!ok)
        fprintf(stderr, "draw failed: %s\n", e ? e.localizedDescription.UTF8String : "?");
    assert(ok);
}

static void test_rop(PtR2Renderer *r) {
    static PtR2ShaderIR pvs, us;
    PtR2ShaderError er = {};
    const uint32_t fs[12] = {0, 0, 0, 0, 0, 0, 0x400000, 0, (7u << 26) | 32u, (1u << 24) | 32u,
                             (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    assert(optics_draw_passthrough(2, &pvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, fs, 12, 0, &us, &er) == PT_R2_SHADER_OK);
    PtR2ShaderInterface vi = {}, fi = {};
    vi.abi = fi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    fi.input_count = 1;
    fi.output_count = 4;
    fi.constant_count = 32;

    PtR2Route route = {};
    route.colorMask = 15;
    route.varyingCount = 1;
    route.pvsOutput[0] = 1;
    route.sampleCount = 1;
    route.stride = 32;
    route.attribute[0] = (PtR2Attribute){0, 4, 0};
    route.attribute[1] = (PtR2Attribute){16, 4, 0};

    NSError *e = nil;
    PtR2Program *pSolid = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    route.rop = 7; /* 1 + (0110b): XOR (~s & d) | (s & ~d) */
    PtR2Program *pXor = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    route.rop = 6; /* 1 + (0101b): INVERT (~d) */
    PtR2Program *pInvert = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    assert(pSolid && pXor && pInvert);

    PtR2Target *t = [r targetWidth:32 height:32 samples:(PtR2MsaaInput){} error:&e];
    assert(t && [r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    PtR2Raster raster = default_raster(32, 32);

    const float red[4] = {1, 0, 0, 1}, cyan[4] = {0, 1, 1, 1}, zero[4] = {0, 0, 0, 0};
    draw_quad(r, pSolid, t, 0.0f, red, @[], raster);
    std::vector<uint8_t> px = read_target(r, t);
    assert(px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255);

    draw_quad(r, pXor, t, 0.0f, cyan, @[], raster);
    px = read_target(r, t);
    assert(px[0] == 255 && px[1] == 255 && px[2] == 255 && px[3] == 0);

    draw_quad(r, pInvert, t, 0.0f, zero, @[], raster);
    px = read_target(r, t);
    assert(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 255);
}

static void test_r200_and_rgb565(PtR2Renderer *r) {
    /* State from Tiger Radeon 9000 cross-fade draw: 2 combiner stages + 2 textures + diffuse. */
    static const uint32_t fade_reg[][2] = {
            {0x1c14, 0x00000500}, {0x1c18, 0x08000000}, {0x1c2c, 0x40000000}, {0x1c34, 0xffffffff},
            {0x1c38, 0x00003030}, {0x1c3c, 0x00001801}, {0x1c40, 0x0058c000}, {0x1c44, 0x00560081},
            {0x1c48, 0x000900c0}, {0x1c4c, 0x1800aadf}, {0x1c50, 0x0550000a}, {0x1c54, 0x11000000},
            {0x1c58, 0x000000c6}, {0x1c5c, 0x005a6000}, {0x1c6c, 0x11000000}, {0x1c70, 0x010000c6},
            {0x1c74, 0x005de000}, {0x1c80, 0x55555555}, {0x1ccc, 0xffffffff}, {0x1cd0, 0xffffffff},
            {0x1cd8, 0x00170000}, {0x1cdc, 0x0056003f}, {0x1d04, 0x003f003f}, {0x1d08, 0x000000e0},
            {0x1d0c, 0x003f003f}, {0x1d10, 0x000000e0}, {0x1d7c, 0xff000000}, {0x1d84, 0xffffffff},
            {0x1d98, 0x42820000}, {0x1d9c, 0x42820000}, {0x1da0, 0xc22e0000}, {0x1da4, 0x422e0000},
            {0x1da8, 0x3f000000}, {0x1dac, 0x3f000000}, {0x1db8, 0x00000010}, {0x2080, 0x00240001},
            {0x2084, 0x00040fed}, {0x2088, 0x00001803}, {0x208c, 0x00000024}, {0x2090, 0x00001803},
            {0x2094, 0x00000024}, {0x20b0, 0x0000143f}, {0x20c0, 0x00008004}, {0x20c4, 0x09010904},
            {0x20c8, 0x1882e280}, {0x20cc, 0x1882e290}, {0x20d0, 0x09020902}, {0x20d4, 0x1882e294},
            {0x20d8, 0x1882e29c}, {0x210c, 0x00ffffff}, {0x2140, 0x00000002}, {0x2150, 0x82040003},
            {0x2154, 0x27010601}, {0x2180, 0x00015555}, {0x2200, 0x000100a4}, {0x2204, 0x3f800000},
            {0x2208, 0x00010100}, {0x2230, 0x13100d0a}, {0x2234, 0x120f0c09}, {0x2238, 0x110e0b08},
            {0x223c, 0x03020100}, {0x2240, 0x00000504}, {0x2250, 0x00000001}, {0x2258, 0x00000302},
            {0x225c, 0x09080706}, {0x2260, 0x00000b0a}, {0x2268, 0x00007140}, {0x226c, 0x30003000},
            {0x22b4, 0x00000010}, {0x22c0, 0x10000000}, {0x22c4, 0x00010000}, {0x2c08, 0x000b0400},
            {0x2c28, 0x000b0400}, {0x2f00, 0x00000144}, {0x2f04, 0x00011000}, {0x2f08, 0x00000144},
            {0x2f0c, 0x00011000}, {0x2f10, 0x3000214c}, {0x2f14, 0x00011001}, {0x2f18, 0x3000214c},
            {0x2f1c, 0x00011001}, {0x321c, 0x27210000}, {0x3220, 0x27210000}, {0x3254, 0x00000005},
            {0x3258, 0x00000300}, {0x325c, 0x00000005},
    };
    static const uint32_t fade_vec[][5] = {
            {0x0, 0x3f800000, 0, 0, 0}, {0x1, 0, 0x3f800000, 0, 0},
            {0x2, 0, 0, 0x3f800000, 0}, {0x3, 0, 0, 0, 0x3f800000},
    };
    static uint32_t reg[0x10000 / 4];
    memset(reg, 0, sizeof reg);
    OpticsR200 *r2 = optics_r200_create();
    assert(r2);
    for (size_t i = 0; i < sizeof fade_vec / sizeof fade_vec[0]; i++) {
        optics_r200_write(r2, 0x2200, fade_vec[i][0] | 1u << 16);
        for (unsigned k = 1; k < 5; k++)
            optics_r200_write(r2, 0x2204, fade_vec[i][k]);
    }
    for (size_t i = 0; i < sizeof fade_reg / sizeof fade_reg[0]; i++)
        reg[fade_reg[i][0] / 4] = fade_reg[i][1];
    OpticsAos aos = {};
    aos.count = reg[0x20c0 / 4] & 31;
    for (unsigned k = 0; k < aos.count && k < 16; k++) {
        uint32_t h = reg[(0x20c4 + 12 * (k / 2)) / 4] >> (16 * (k & 1));
        aos.array[k].components = h & 0x7f;
        aos.array[k].stride = h >> 8 & 0x7f;
        aos.array[k].offset = 0x10000000u + 0x100000u * k;
    }
    const uint32_t *r3 = NULL;
    const struct OpticsR300State *st = NULL;
    const char *why = "";
    assert(optics_r200_translate(r2, reg, 0x34, &r3, &st, &why));
    const uint32_t payload[1] = {4 | 2u << 4 | 3u << 16};
    OpticsDraw d;
    auto zeros = [](void *, uint64_t, void *out, size_t n) -> int {
        memset(out, 0, n);
        return 1;
    };
    assert(optics_draw_build(&d, r3, st, 0x34, payload, 1, &aos, zeros, NULL, &why));

    /* Compile the full translated R200 PVS+US pipeline directly on Metal. */
    PtR2Route r200Route = {};
    r200Route.positionOutput = (uint8_t)d.position_output;
    r200Route.colorOutput = (uint8_t)d.color_output;
    r200Route.varyingCount = (uint8_t)d.varyings;
    r200Route.sampleCount = 1;
    r200Route.colorMask = (uint8_t)d.color_mask;
    r200Route.selectVaryings = 1;
    memcpy(r200Route.select, d.component, sizeof r200Route.select);
    r200Route.stride = (uint16_t)(d.vi.input_count * 16);
    for (unsigned j = 0; j < d.varyings; j++) {
        r200Route.pvsOutput[j] = d.pvs_output[j];
        r200Route.usInput[j] = d.us_input[j];
    }
    for (unsigned j = 0; j < d.vi.input_count; j++)
        r200Route.attribute[j] = (PtR2Attribute){(uint16_t)(j * 16), 4, 0};
    NSError *e = nil;
    PtR2Program *r200Prog = [r preparePVS:d.pvs vertexInterface:&d.vi fragment:d.us interface:&d.fi route:r200Route error:&e];
    if (!r200Prog)
        fprintf(stderr, "R200 compile failed: %s\n", e ? e.localizedDescription.UTF8String : "?");
    assert(r200Prog);

    /* Now execute the translated R200 fragment shader on a quad with diffuse + two 1x1 textures. */
    static PtR2ShaderIR passPvs;
    assert(optics_draw_passthrough(2, &passPvs));
    PtR2ShaderInterface vi = {};
    vi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    PtR2Route drawRoute = {};
    drawRoute.colorMask = 15;
    drawRoute.varyingCount = 1;
    drawRoute.pvsOutput[0] = 1;
    drawRoute.usInput[0] = 0; /* io.input[0] = diffuse; texcoords default cleanly to 0 for 1x1 textures */
    drawRoute.sampleCount = 1;
    drawRoute.stride = 32;
    for (unsigned j = 0; j < 2; j++)
        drawRoute.attribute[j] = (PtR2Attribute){(uint16_t)(j * 16), 4, 0};
    PtR2Program *r200DrawProg = [r preparePVS:&passPvs vertexInterface:&vi fragment:d.us interface:&d.fi route:drawRoute error:&e];
    assert(r200DrawProg);

    /* tex0 RGBA = (224, 64, 192, 128), tex1 RGBA = (32, 192, 128, 64), diffuse = (0.5, 1.0, 0.125, 0.75). */
    const uint8_t t0px[4] = {224, 64, 192, 128}, t1px[4] = {32, 192, 128, 64};
    OpticsPixelLayout rgbaLayout = {OPTICS_PIXEL_RGBA8, {0, 1, 2, 3}};
    PtR2Texture *tex0 = [r textureWidth:1 height:1 bytes:t0px rowBytes:4 layout:rgbaLayout error:&e];
    PtR2Texture *tex1 = [r textureWidth:1 height:1 bytes:t1px rowBytes:4 layout:rgbaLayout error:&e];
    assert(tex0 && tex1);

    PtR2Target *t = [r targetWidth:16 height:16 samples:(PtR2MsaaInput){} error:&e];
    assert(t && [r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    const float v2[3][8] = {
            {-1.0f, -1.0f, 0.0f, 1.0f, 0.5f, 1.0f, 0.125f, 0.75f},
            {3.0f, -1.0f, 0.0f, 1.0f, 0.5f, 1.0f, 0.125f, 0.75f},
            {-1.0f, 3.0f, 0.0f, 1.0f, 0.5f, 1.0f, 0.125f, 0.75f},
    };
    const uint32_t idx[3] = {0, 1, 2};
    static float vc[256 * 4];
    memset(vc, 0, sizeof vc);
    BOOL ok = [r draw:r200DrawProg
                       target:t
                     vertices:v2
                        count:3
                      indices:idx
                        count:3
              vertexConstants:vc
            fragmentConstants:&d.us_constant[0][0]
                     textures:@[ tex0, tex1 ]
                       linear:NO
                       raster:default_raster(16, 16)
                        error:&e];
    assert(ok);
    std::vector<uint8_t> got = read_target(r, t);
    /* TFACTOR = 0x55555555 -> weight = 0x55 / 255 = 1/3; exp[c] = tex1 + (diffuse * tex0 - tex1) * 1/3 */
    const float diffuse[4] = {0.5f, 1.0f, 0.125f, 0.75f};
    const float w = 0x55 / 255.0f;
    for (unsigned c = 0; c < 4; c++) {
        float expf = (t1px[c] / 255.0f) + ((diffuse[c] * (t0px[c] / 255.0f)) - (t1px[c] / 255.0f)) * w;
        int exp8 = (int)lrintf(expf * 255.0f);
        assert(abs((int)got[c] - exp8) <= 1);
    }

    optics_draw_free(&d);
    optics_r200_destroy(r2);

    /* 16-bit texture decode path (OPTICS_PIXEL_RGB565_LE via optics_unpack compute shader -> RGBA8Unorm). */
    uint8_t pix565[16 * 16 * 2];
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++) {
            uint16_t v = y < 8 ? 0xf800u : 0x07e0u; /* top half red, bottom half green */
            size_t off = (y * 16 + x) * 2;
            pix565[off] = (uint8_t)(v & 0xff);
            pix565[off + 1] = (uint8_t)(v >> 8);
        }
    OpticsPixelLayout layout565 = {OPTICS_PIXEL_RGB565_LE, {0, 1, 2, 5}};
    PtR2Texture *tex565 = [r textureWidth:16 height:16 bytes:pix565 rowBytes:32 layout:layout565 error:&e];
    assert(tex565);

    const uint32_t texFs[12] = {8, 0, 0, 0, 0, 0, 0x400000, (1u << 15) | (1u << 6), (7u << 26) | 1u,
                                (1u << 24) | 1u, (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    static PtR2ShaderIR texPvs, texUs;
    PtR2ShaderError texErr = {};
    assert(optics_draw_passthrough(2, &texPvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, texFs, 12, 0, &texUs, &texErr) == PT_R2_SHADER_OK);
    PtR2ShaderInterface tvi = {}, tfi = {};
    tvi.abi = tfi.abi = PT_R2_SHADER_ABI;
    tvi.input_count = tvi.output_count = 2;
    tvi.constant_count = 1;
    tfi.input_count = 1;
    tfi.output_count = 4;
    tfi.texture_mask = 1;
    PtR2Route tr = {};
    tr.colorMask = 15;
    tr.varyingCount = 1;
    tr.pvsOutput[0] = 1;
    tr.sampleCount = 1;
    tr.stride = 32;
    tr.attribute[0] = (PtR2Attribute){0, 4, 0};
    tr.attribute[1] = (PtR2Attribute){16, 4, 0};
    PtR2Program *texProg = [r preparePVS:&texPvs vertexInterface:&tvi fragment:&texUs interface:&tfi route:tr error:&e];
    assert(texProg);
    PtR2Target *tt = [r targetWidth:16 height:16 samples:(PtR2MsaaInput){} error:&e];
    assert(tt && [r clear:tt color:MTLClearColorMake(0, 0, 0, 0) depth:1 error:&e]);
    draw_quad(r, texProg, tt, 0.0f, NULL, @[ tex565 ], default_raster(16, 16));
    std::vector<uint8_t> out565 = read_target(r, tt);
    const size_t top = (4 * 16 + 4) * 4, bot = (12 * 16 + 4) * 4;
    assert(out565[top] == 255 && out565[top + 1] == 0 && out565[top + 2] == 0 && out565[top + 3] == 255);
    assert(out565[bot] == 0 && out565[bot + 1] == 255 && out565[bot + 2] == 0 && out565[bot + 3] == 255);
}

static void test_metalfx_init(id<MTLDevice> dev, OpticsGPUCaps caps) {
    if (!caps.supportsMetalFXSpatial) {
        printf("discrete-metal: MetalFX spatial scaler unsupported -> shader fallback active\n");
        return;
    }
    void *fxLib = dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY);
    assert(fxLib);
    Class descCls = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
    assert(descCls);
    id desc = [descCls new];
    assert(desc);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setInputWidth:"), 640);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setInputHeight:"), 480);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setOutputWidth:"), 1280);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setOutputHeight:"), 960);
    ((void (*)(id, SEL, MTLPixelFormat))objc_msgSend)(desc, sel_registerName("setColorTextureFormat:"),
                                                      MTLPixelFormatBGRA8Unorm);
    ((void (*)(id, SEL, MTLPixelFormat))objc_msgSend)(desc, sel_registerName("setOutputTextureFormat:"),
                                                      MTLPixelFormatBGRA8Unorm);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setColorProcessingMode:"), 0);
    id scaler = ((id (*)(id, SEL, id<MTLDevice>))objc_msgSend)(desc, sel_registerName("newSpatialScalerWithDevice:"), dev);
    assert(scaler);
    printf("discrete-metal: MetalFX spatial scaler 640x480 -> 1280x960 BGRA8Unorm initialized\n");
}

static void test_depth_growth_and_readback(PtR2Renderer *r) {
    static PtR2ShaderIR pvs, us;
    PtR2ShaderError er = {};
    const uint32_t fs[12] = {0, 0, 0, 0, 0, 0, 0x400000, 0, (7u << 26) | 32u, (1u << 24) | 32u,
                             (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    assert(optics_draw_passthrough(2, &pvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, fs, 12, 0, &us, &er) == PT_R2_SHADER_OK);
    PtR2ShaderInterface vi = {}, fi = {};
    vi.abi = fi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    fi.input_count = 1;
    fi.output_count = 4;
    fi.constant_count = 32;
    PtR2Route route = {};
    route.colorMask = 15;
    route.varyingCount = 1;
    route.pvsOutput[0] = 1;
    route.sampleCount = 1;
    route.stride = 32;
    route.attribute[0] = (PtR2Attribute){0, 4, 0};
    route.attribute[1] = (PtR2Attribute){16, 4, 0};
    NSError *e = nil;
    PtR2Program *prog = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    assert(prog);

    PtR2Target *t = [r targetWidth:64 height:64 samples:(PtR2MsaaInput){} error:&e];
    PtR2Depth *zSmall = [r depthWidth:64 height:64 error:&e];
    PtR2Depth *zLarge = [r depthWidth:64 height:128 error:&e];
    assert(t && zSmall && zLarge && [r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    assert([r target:t depth:zSmall error:&e]);

    PtR2Raster raster = default_raster(64, 64);
    raster.depthCompare = 1; /* less */
    raster.depthWrite = 1;
    raster.stencilEnable = 1;
    raster.stencilReadMask = 0xff;
    raster.stencilWriteMask = 0xff;
    raster.stencilReference = 0x5a;
    raster.stencilFront = (PtR2StencilFace){7, 0, 0, 2}; /* always -> replace */
    raster.stencilBack = raster.stencilFront;
    const float green[4] = {0, 1, 0, 1};
    draw_quad(r, prog, t, -0.5f, green, @[], raster); /* passthrough PVS maps clip z [-1, 1] via (z + w) / 2 -> 0.25 */

    assert([r copyDepth:zSmall to:zLarge error:&e]);
    PtR2Readback *rb = [r readbackDepth:zLarge y:0 height:128 error:&e];
    assert(rb);
    finish_batch(r);
    NSData *d24s8 = [r copyDepthReadback:rb format:2 error:&e];
    assert(d24s8 && d24s8.length == 64 * 128 * 4);
    const uint8_t *bytes = (const uint8_t *)d24s8.bytes;

    float z0 = 0.0f, z1 = 0.0f;
    uint8_t s0 = 0, s1 = 0;
    assert(optics_depth_unpack(2, bytes + (8 * 64 + 8) * 4, &z0, &s0));
    assert(optics_depth_unpack(2, bytes + (80 * 64 + 8) * 4, &z1, &s1));
    printf("discrete-metal: depth row8=(%.6f, %#x) row80=(%.6f, %#x)\n", z0, s0, z1, s1);
    assert(fabsf(z0 - 0.25f) < 1e-5f && s0 == 0x5a);
    assert(fabsf(z1 - 1.0f) < 1e-5f && s1 == 0x00);
}

static void test_r300_conditional_stripes(PtR2Renderer *r) {
    static PtR2ShaderIR pvs, us;
    PtR2ShaderError er = {};
    /* Two-step R300 US shader exercising both PT_R2_OP_CND and PT_R2_OP_CMP:
     *   step 0: t1.rgb = CND(c1.yzx, c2.yzx, t0.x > 0.5); t0.w = t0.x * 1.0 + c0.x
     *   step 1: o0.rgb = CMP(t1.yzx, c3.yzx, t0.w >= 0.0); o0.a = 1.0 */
    const uint32_t fs[16] = {
            0, 2, (1u << 6), 0, 0, 0, (1u << 6), 0,
            (0u) | (33u << 6) | (34u << 12) | (1u << 18) | (7u << 23),
            (1u) | (35u << 6) | (0u << 12) | (7u << 26),
            (0u) | (0u << 6) | (32u << 12) | (1u << 23),
            (0u) | (1u << 24),
            (24u) | (25u << 7) | (1u << 14) | (7u << 23),
            (23u) | (24u << 7) | (12u << 14) | (8u << 23),
            (0u) | (17u << 7) | (11u << 14) | (0u << 23),
            (16u) | (16u << 7) | (17u << 14) | (0u << 23),
    };
    assert(optics_draw_passthrough(2, &pvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, fs, 16, 0, &us, &er) == PT_R2_SHADER_OK);
    PtR2ShaderInterface vi = {}, fi = {};
    vi.abi = fi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    fi.input_count = 1;
    fi.output_count = 4;
    fi.constant_count = 32;

    PtR2Route route = {};
    route.colorMask = 15;
    route.varyingCount = 1;
    route.pvsOutput[0] = 1;
    route.sampleCount = 1;
    route.stride = 32;
    route.attribute[0] = (PtR2Attribute){0, 4, 0};
    route.attribute[1] = (PtR2Attribute){16, 4, 0};
    NSError *e = nil;
    PtR2Program *prog = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    if (!prog)
        fprintf(stderr, "R300 CMP/CND compile failed: %s\n", e ? e.localizedDescription.UTF8String : "?");
    assert(prog);

    const uint32_t W = 256, H = 64;
    PtR2Target *t = [r targetWidth:W height:H samples:(PtR2MsaaInput){} error:&e];
    assert(t && [r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    const float v[3][8] = {
            {-1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
            {3.0f, 1.0f, 0.0f, 1.0f, 2.0f, 0.0f, 0.0f, 1.0f},
            {-1.0f, -3.0f, 0.0f, 1.0f, 0.0f, 2.0f, 0.0f, 1.0f},
    };
    const uint32_t idx[3] = {0, 1, 2};
    static float vc[256 * 4], fc[32 * 4];
    memset(vc, 0, sizeof vc);
    memset(fc, 0, sizeof fc);
    /* Double .yzx on c1/c2 yields (c.z, c.x, c.y); single .yzx on c3 yields (c.y, c.z, c.x). */
    fc[3] = -0.25f; /* c0.w = -0.25f (via AS2.w) */
    fc[4] = 0.0f; fc[5] = 0.0f; fc[6] = 1.0f; fc[7] = 1.0f;   /* -> RED   (x >= 128) */
    fc[8] = 1.0f; fc[9] = 0.0f; fc[10] = 0.0f; fc[11] = 1.0f; /* -> GREEN (64 <= x < 128) */
    fc[12] = 1.0f; fc[13] = 0.0f; fc[14] = 0.0f; fc[15] = 1.0f; /* -> BLUE  (x < 64) */

    PtR2Raster raster = default_raster(W, H);
    assert([r draw:prog
                    target:t
                  vertices:v
                     count:3
                   indices:idx
                     count:3
           vertexConstants:vc
         fragmentConstants:fc
                  textures:@[]
                    linear:NO
                    raster:raster
                     error:&e]);
    std::vector<uint8_t> px = read_target(r, t);
    unsigned mismatched = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            const uint8_t *p = &px[(y * W + x) * 4];
            uint8_t er0 = x >= 128 ? 255 : 0;
            uint8_t eg0 = (x >= 64 && x < 128) ? 255 : 0;
            uint8_t eb0 = x < 64 ? 255 : 0;
            if (p[0] != er0 || p[1] != eg0 || p[2] != eb0 || p[3] != 255) {
                if (mismatched < 4)
                    fprintf(stderr, "CMP/CND mismatch (%u,%u): got=(%u,%u,%u,%u) exp=(%u,%u,%u,255)\n",
                            x, y, p[0], p[1], p[2], p[3], er0, eg0, eb0);
                mismatched++;
            }
        }
    }
    assert(mismatched == 0);
}

static void test_3d_depth_scale_1x_vs_1_5x(id<MTLDevice> dev) {
    static PtR2ShaderIR pvs, us;
    PtR2ShaderError er = {};
    const uint32_t fs[12] = {0, 0, 0, 0, 0, 0, 0x400000, 0, (7u << 26) | 32u, (1u << 24) | 32u,
                             (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    assert(optics_draw_passthrough(2, &pvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, fs, 12, 0, &us, &er) == PT_R2_SHADER_OK);
    PtR2ShaderInterface vi = {}, fi = {};
    vi.abi = fi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    fi.input_count = 1;
    fi.output_count = 4;
    fi.constant_count = 32;
    PtR2Route route = {};
    route.colorMask = 15;
    route.varyingCount = 1;
    route.pvsOutput[0] = 1;
    route.sampleCount = 1;
    route.stride = 32;
    route.attribute[0] = (PtR2Attribute){0, 4, 0};
    route.attribute[1] = (PtR2Attribute){16, 4, 0};

    const uint32_t W = 128, H = 64;
    auto run_scale = [&](const char *scale_str) -> std::vector<uint8_t> {
        setenv("OPTICS_INTERNAL", scale_str, 1);
        NSError *e = nil;
        PtR2Renderer *sr = [[PtR2Renderer alloc] initWithDevice:dev limits:pt_r2_default_limits(dev) error:&e];
        assert(sr);
        PtR2Program *prog = [sr preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
        PtR2Target *t = [sr targetWidth:W height:H samples:(PtR2MsaaInput){} error:&e];
        PtR2Depth *z = [sr depthWidth:W height:H error:&e];
        assert(prog && t && z && [sr clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
        assert([sr target:t depth:z error:&e]);
        const float tri[3][8] = {
                {-0.6f, 0.7f, 0.25f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
                {0.6f, 0.7f, 0.25f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f},
                {-0.6f, -0.7f, 0.25f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f},
        };
        const uint32_t idx[3] = {0, 1, 2};
        static float vc[256 * 4], fc[32 * 4];
        memset(vc, 0, sizeof vc);
        memset(fc, 0, sizeof fc);
        fc[0] = fc[1] = fc[2] = fc[3] = 1.0f;
        PtR2Raster raster = default_raster(W, H);
        raster.depthCompare = 1;
        raster.depthWrite = 1;
        assert([sr draw:prog target:t vertices:tri count:3 indices:idx count:3
                vertexConstants:vc fragmentConstants:fc textures:@[] linear:NO raster:raster error:&e]);
        std::vector<uint8_t> out = read_target(sr, t);
        [sr close];
        return out;
    };

    std::vector<uint8_t> p1 = run_scale("1");
    std::vector<uint8_t> p15 = run_scale("1.5");
    setenv("OPTICS_INTERNAL", "1", 1);

    unsigned edge_aa_1 = 0, edge_aa_15 = 0, interior_mismatch = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint8_t r1 = p1[(y * W + x) * 4];
            uint8_t r15 = p15[(y * W + x) * 4];
            if (r1 > 0 && r1 < 255)
                edge_aa_1++;
            if (r15 > 0 && r15 < 255)
                edge_aa_15++;
            if (x > 2 && x + 2 < W && y > 2 && y + 2 < H && r1 == 255) {
                uint8_t minN = 255;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++)
                        minN = std::min(minN, p1[((y + dy) * W + (x + dx)) * 4]);
                if (minN == 255 && r15 != 255)
                    interior_mismatch++;
            }
        }
    }
    assert(edge_aa_1 == 0 && edge_aa_15 > 0 && interior_mismatch == 0);
}

static void test_msaa_resolve_and_rop(PtR2Renderer *r, id<MTLDevice> dev) {
    PtR2MsaaInput msaa = {};
    msaa.tile_config = 1u << 16; /* 1/16 grid */
    msaa.mspos[0] = 0x24u | (0x6Cu << 8) | (0xA2u << 16); /* (4,2), (12,6), (2,10) */
    msaa.mspos[1] = 0xEAu;                                /* (10,14) */
    if ([dev supportsTextureSampleCount:4])
        msaa.aa_config = 1u | (2u << 1); /* 4 samples */
    else if ([dev supportsTextureSampleCount:2])
        msaa.aa_config = 1u; /* 2 samples */
    else
        return;

    static PtR2ShaderIR pvs, us;
    PtR2ShaderError er = {};
    const uint32_t fs[12] = {0, 0, 0, 0, 0, 0, 0x400000, 0, (7u << 26) | 32u, (1u << 24) | 32u,
                             (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    assert(optics_draw_passthrough(2, &pvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, fs, 12, 0, &us, &er) == PT_R2_SHADER_OK);
    PtR2ShaderInterface vi = {}, fi = {};
    vi.abi = fi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    fi.input_count = 1;
    fi.output_count = 4;
    fi.constant_count = 32;

    NSError *e = nil;
    PtR2Target *t = [r targetWidth:64 height:64 samples:msaa error:&e];
    assert(t && [r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    assert(t.samples >= 2);

    PtR2Route route = {};
    route.colorMask = 15;
    route.varyingCount = 1;
    route.pvsOutput[0] = 1;
    route.sampleCount = (uint8_t)t.samples;
    route.stride = 32;
    route.attribute[0] = (PtR2Attribute){0, 4, 0};
    route.attribute[1] = (PtR2Attribute){16, 4, 0};
    PtR2Program *pSolid = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    route.rop = 7; /* XOR */
    PtR2Program *pXor = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    assert(pSolid && pXor);

    const float tri[3][8] = {
            {-0.5f, 0.6f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
            {0.6f, 0.6f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f},
            {-0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f},
    };
    const uint32_t idx[3] = {0, 1, 2};
    static float vc[256 * 4], fc[32 * 4];
    memset(vc, 0, sizeof vc);
    memset(fc, 0, sizeof fc);
    fc[0] = fc[1] = fc[2] = fc[3] = 1.0f;
    PtR2Raster raster = default_raster(64, 64);
    assert([r draw:pSolid target:t vertices:tri count:3 indices:idx count:3
            vertexConstants:vc fragmentConstants:fc textures:@[] linear:NO raster:raster error:&e]);
    std::vector<uint8_t> px = read_target(r, t);
    unsigned intermediate = 0;
    for (size_t i = 0; i < px.size(); i += 4)
        if (px[i] > 0 && px[i] < 255)
            intermediate++;
    assert(intermediate > 0);

    const float cyan[4] = {0, 1, 1, 1};
    draw_quad(r, pXor, t, 0.0f, cyan, @[], raster);
    px = read_target(r, t);
    /* Inside triangle (24, 24): white ^ cyan = red (255,0,0,0). Outside (56, 56): black ^ cyan = cyan (0,255,255,0). */
    const uint8_t *inP = &px[(24 * 64 + 24) * 4];
    const uint8_t *outP = &px[(56 * 64 + 56) * 4];
    assert(inP[0] == 255 && inP[1] == 0 && inP[2] == 0 && inP[3] == 0);
    assert(outP[0] == 0 && outP[1] == 255 && outP[2] == 255 && outP[3] == 0);
}

static PtR2Program *pool_program(PtR2Renderer *r) {
    NSError *e = nil;
    static PtR2ShaderIR pvs, us;
    PtR2ShaderError er = {};
    const uint32_t fs[12] = {0, 0, 0, 0, 0, 0, 0x400000, 0, (7u << 26) | 32u, (1u << 24) | 32u,
                             (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    assert(optics_draw_passthrough(2, &pvs) &&
           pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, fs, 12, 0, &us, &er) == PT_R2_SHADER_OK);
    PtR2ShaderInterface vi = {}, fi = {};
    vi.abi = fi.abi = PT_R2_SHADER_ABI;
    vi.input_count = vi.output_count = 2;
    vi.constant_count = 1;
    fi.input_count = 1;
    fi.output_count = 4;
    fi.constant_count = 32;
    PtR2Route route = {};
    route.colorMask = 15;
    route.varyingCount = 1;
    route.pvsOutput[0] = 1;
    route.sampleCount = 1;
    route.stride = 32;
    route.attribute[0] = (PtR2Attribute){0, 4, 0};
    route.attribute[1] = (PtR2Attribute){16, 4, 0};
    PtR2Program *prog = [r preparePVS:&pvs vertexInterface:&vi fragment:&us interface:&fi route:route error:&e];
    assert(prog);
    return prog;
}

#if defined(__x86_64__)
/* The simple raw decoder supplies position and colour, but PVS bypass reads all 16 vectors.
 * Compare both a supplied and an absent varying against the CPU vertex stage. */
static void test_window_bypass() {
    setenv("OPTICS_GPU_VTE", "1", 1);
    const uint32_t fs[] = {0, 0, 0, 0, 0, 0, 0x400000, 0, 7u << 26, 1u << 24,
                           (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    constexpr unsigned n = 32;
    triangle(n, fs, 0x5010);
    assert(optics_draw_passthrough(16, &pvs));
    dr.vi.output_count = 16;
    dr.cb_offset = 0x100000;
    dr.color_mask = 15;
    uint8_t raw[3][20] = {};
    for (unsigned i = 0; i < 3; i++) {
        memcpy(raw[i], vert[i][0], 16);
        raw[i][16] = raw[i][19] = 255;
        raw[i][17] = i * 100;
        raw[i][18] = 255 - i * 100;
    }
    dr.vertex = nullptr;
    dr.raw_vertex = &raw[0][0];
    dr.raw_stride = sizeof raw[0];
    dr.raw_attribute[0] = {0, 4, 0};
    dr.raw_attribute[1] = {16, 4, 2};
    static uint8_t ram[4096];
    PtRadeonConfig cfg = {};
    cfg.ram.bytes = ram;
    cfg.ram.size = sizeof ram;
    PtRadeon *d;
    assert(!pt_radeon_create(&d, &cfg));
    void *x = m->create(d);
    assert(x);
    const char *why = nullptr;
    for (unsigned slot : {1u, 15u}) {
        dr.pvs_output[0] = slot;
        uint8_t expected[n * n * 4], actual[sizeof expected];
        dr.pvs_inputs = 17; /* force CPU */
        assert(m->draw(x, d, &dr, &why) == OPTICS_EXEC_DONE);
        finish(x, d, dr.cb_offset, expected, sizeof expected);
        dr.pvs_output[0] = slot == 1 ? 15 : 1; /* Do not let stale target bytes pass the comparison. */
        assert(m->draw(x, d, &dr, &why) == OPTICS_EXEC_DONE);
        finish(x, d, dr.cb_offset, actual, sizeof actual);
        assert(memcmp(expected, actual, sizeof actual));
        dr.pvs_output[0] = slot;
        OpticsStatus a = {}, b = {};
        PtR2IoStats before, after;
        m->status(x, d, &a);
        pt_r2_io_stats(optics_frontend_io(d), &before);
        dr.pvs_inputs = 16;
        assert(m->draw(x, d, &dr, &why) == OPTICS_EXEC_DONE);
        pt_r2_io_stats(optics_frontend_io(d), &after);
        finish(x, d, dr.cb_offset, actual, sizeof actual);
        m->status(x, d, &b);
        assert(!memcmp(expected, actual, sizeof actual));
        assert(actual[2] == (slot == 1 ? 255 : 0) && actual[3] == 255);
        assert(b.metric[OPTICS_INPUT_BYTES] - a.metric[OPTICS_INPUT_BYTES] == sizeof raw + sizeof idx + 32);
        assert(before.pages && after.guard_calls - before.guard_calls == before.pages);
    }
    m->destroy(x, d);
    pt_radeon_close(d);
}

/* Two triangles per pixel. Guest-sized packets and single oversized renderer
 * uploads use the same geometry and consume every vertex and index. */
static void test_stream(id<MTLDevice> dev, unsigned w, unsigned chunk, unsigned frames) {
    const unsigned h = 500, count = w * h * 6;
    std::vector<float> stream(count * 8);
    std::vector<uint32_t> indices(chunk);
    for (unsigned i = 0; i < count; i++) {
        unsigned x = i / 6 % w, y = i / 6 / w, k = i % 6;
        stream[i * 8] = 2.0f * (x + (k == 1 || k == 3 || k == 4)) / w - 1.0f;
        stream[i * 8 + 1] = 2.0f * (y + (k == 2 || k == 4 || k == 5)) / h - 1.0f;
        stream[i * 8 + 3] = 1.0f;
    }
    NSError *e = nil;
    PtR2Limits limits = pt_r2_default_limits(dev);
    limits.batchBytes = 64ULL << 20;
    limits.residentBytes = 256ULL << 20;
    PtR2Renderer *gpu = [[PtR2Renderer alloc] initWithDevice:dev limits:limits error:&e];
    assert(gpu);
    PtR2Program *solid = pool_program(gpu);
    PtR2Target *dst = [gpu targetWidth:w height:h samples:(PtR2MsaaInput){} error:&e];
    assert(dst);
    PtR2Raster grid = default_raster(w, h);
    NSDictionary *warm = nil;
    for (unsigned f = 0; f < frames; f++) {
        @autoreleasepool {
            assert([gpu clear:dst color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
            const float color[4] = {1, (float)(f & 1), 0, 1};
            for (unsigned base = 0; base < count; base += chunk) {
                unsigned n = std::min(chunk, count - base);
                for (unsigned j = 0; j < n; j++)
                    indices[j] = f & 1 ? n - 1 - j : j;
                assert([gpu draw:solid target:dst vertices:stream.data() + base * 8 count:n
                         indices:indices.data() count:n vertexConstants:nullptr fragmentConstants:color
                         textures:@[] linear:NO raster:grid error:&e]);
            }
            memset(indices.data(), 0, indices.size() * sizeof(uint32_t));
            if (count * 36 + w * h * 4 > limits.batchBytes) /* Readback needs its own batch at 612k. */
                finish_batch(gpu);
            auto pixels = read_target(gpu, dst);
            for (size_t i = 0; i < pixels.size(); i += 4)
                assert(pixels[i] == 255 && pixels[i + 1] == (f & 1) * 255 && pixels[i + 2] == 0 && pixels[i + 3] == 255);
            if (f == 1)
                warm = [gpu diagnostics];
        }
    }
    NSDictionary *diag = [gpu diagnostics];
    uint64_t initial = [warm[@"bufferAllocations"] unsignedLongLongValue];
    uint64_t total = [diag[@"bufferAllocations"] unsignedLongLongValue];
    uint64_t hits = [diag[@"uploadPoolHits"] unsignedLongLongValue];
    uint64_t misses = [diag[@"uploadPoolMisses"] unsignedLongLongValue];
    printf("discrete-metal: stream triangles=%u frames=%u chunk=%u draws=%llu warm=%llu "
           "bufferAllocations=%llu steady=%llu snapshotBytes=%llu peakBytes=%llu\n",
           count / 3, frames, chunk, [diag[@"draws"] unsignedLongLongValue], initial, total, total - initial,
           [diag[@"snapshotBytes"] unsignedLongLongValue], [diag[@"peakBytes"] unsignedLongLongValue]);
    assert(initial && total == initial && misses == [warm[@"uploadPoolMisses"] unsignedLongLongValue]);
    assert(hits >= [warm[@"uploadPoolHits"] unsignedLongLongValue] + frames - 2);
    if (frames >= 100)
        assert(hits >= 99 * misses);
    [gpu close];
}
#endif

static void test_buffer_pool_and_profile(id<MTLDevice> dev) {
    setenv("OPTICS_INTERNAL", "1", 1);
#if defined(__x86_64__)
    unsigned frames = getenv("OPTICS_PROFILE") && atoi(getenv("OPTICS_PROFILE")) ? 120 : 4;
#endif
    setenv("OPTICS_PROFILE", "1", 1);
    NSError *e = nil;
    PtR2Renderer *r = [[PtR2Renderer alloc] initWithDevice:dev limits:pt_r2_default_limits(dev) error:&e];
    assert(r);
    PtR2Program *prog = pool_program(r);
    const uint32_t W = 512, H = 256;
    PtR2Target *t = [r targetWidth:W height:H samples:(PtR2MsaaInput){} error:&e];
    assert(t);
    /* Large dynamic vertex buffer (> 1 MiB) so rounded capacity hits upload pool across frames. */
    enum { VCOUNT = 40000 };
    std::vector<float> verts((size_t)VCOUNT * 8, 0.0f);
    verts[0] = -1.0f; verts[1] = 1.0f; verts[3] = 1.0f; verts[7] = 1.0f;
    verts[8] = 3.0f; verts[9] = 1.0f; verts[11] = 1.0f; verts[12] = 2.0f; verts[15] = 1.0f;
    verts[16] = -1.0f; verts[17] = -3.0f; verts[19] = 1.0f; verts[21] = 2.0f; verts[23] = 1.0f;
    const uint32_t idx[3] = {0, 1, 2};
    static float vc[256 * 4], fc[32 * 4];
    memset(vc, 0, sizeof vc);
    memset(fc, 0, sizeof fc);
    PtR2Raster raster = default_raster(W, H);

    for (unsigned f = 0; f < 12; f++) {
        fc[0] = 0.0f; fc[1] = (float)(f + 1) / 16.0f; fc[2] = 0.5f; fc[3] = 1.0f;
        assert([r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
        assert([r draw:prog target:t vertices:verts.data() count:VCOUNT indices:idx count:3
                vertexConstants:vc fragmentConstants:fc textures:@[] linear:NO raster:raster error:&e]);
        std::vector<uint8_t> px = read_target(r, t);
        uint8_t expG = (uint8_t)lrintf(fc[1] * 255.0f);
        const uint8_t *mid = &px[(128 * W + 256) * 4];
        assert(mid[0] == 0 && abs((int)mid[1] - (int)expG) <= 1 && abs((int)mid[2] - 128) <= 1 && mid[3] == 255);
    }
    NSNumber *allocs = [r diagnostics][@"bufferAllocations"];
    printf("discrete-metal: buffer pool 12x(1.28MiB upload + 512x256 readback) -> bufferAllocations=%llu\n",
           allocs.unsignedLongLongValue);
    assert(allocs.unsignedLongLongValue <= 6);
    [r close];
#if defined(__x86_64__)
    if (!dev.hasUnifiedMemory && ![dev supportsFamily:MTLGPUFamilyApple1]) {
        test_window_bypass();
        test_stream(dev, 250, 60000, frames);
        test_stream(dev, 250, 750000, frames);
        test_stream(dev, 612, 60000, frames);
    }
#endif
    unsetenv("OPTICS_PROFILE");
}

static void ant_mat_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            float s = 0;
            for (int k = 0; k < 4; k++)
                s += a[k * 4 + row] * b[col * 4 + k];
            r[col * 4 + row] = s;
        }
    memcpy(out, r, sizeof r);
}

static void ant_mat_ortho(float m[16], float l, float r, float b, float t, float n, float f) {
    memset(m, 0, 64);
    m[0] = 2.0f / (r - l);
    m[5] = 2.0f / (t - b);
    m[10] = -2.0f / (f - n);
    m[12] = -(r + l) / (r - l);
    m[13] = -(t + b) / (t - b);
    m[14] = -(f + n) / (f - n);
    m[15] = 1.0f;
}

static void ant_mat_rot(float m[16], float deg, float x, float y, float z) {
    float rad = deg * (float)M_PI / 180.0f;
    float c = cosf(rad), s = sinf(rad), ic = 1.0f - c;
    memset(m, 0, 64);
    m[0] = x * x * ic + c;     m[4] = x * y * ic - z * s; m[8]  = x * z * ic + y * s;
    m[1] = y * x * ic + z * s; m[5] = y * y * ic + c;     m[9]  = y * z * ic - x * s;
    m[2] = x * z * ic - y * s; m[6] = y * z * ic + x * s; m[10] = z * z * ic + c;
    m[15] = 1.0f;
}

/* Reproduces guest/antiochus/src/gpu.c (gpu-geometry and gpu-scene) through PtR2Renderer at 1x Native
 * (VTE=2 epilogue, depth GL_LESS, 64x64 GL_NEAREST + ClampToEdge, SRC_ALPHA/ONE_MINUS_SRC_ALPHA, scissor):
 * verifies all 12,288 non-boundary pixels inside quad(20,20,156,124) match the exact analytic blend within 1,
 * scissor boundaries match cleanly, and a power-of-2 full-viewport quad(0,0,512,256) matches 100%. */
static void test_antiochus_geometry_and_scene_1x(PtR2Renderer *r) {
    enum { W = 512, H = 256, TW = 64, TH = 64, STRIDE = 67, GRID = 24 };
    static const uint32_t mvpPvsWords[22] = {
            0x400000, 0x0,
            0x100201, 0xd10001, 0xd10002, 0xd10001,
            0x200201, 0xd10001, 0xd10022, 0xd10001,
            0x400201, 0xd10001, 0xd10042, 0xd10001,
            0x800201, 0xd10001, 0xd10062, 0xd10001,
            0xf02203, 0xd10021, 0x1248021, 0x1248021,
    };
    /* Pass-through US outputting varying input 0 (t0 -> o0) */
    static const uint32_t colFsWords[12] = {
            0, 0, 0, 0, 0, 0, 0, 0,
            (7u << 26), (1u << 24), 0u | (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14),
    };
    /* US multiplying c0 * 1 for scissor quad */
    static const uint32_t constFsWords[12] = {
            0, 0, 0, 0, 0, 0, 0x400000, 0,
            (7u << 26) | 32u, (1u << 24) | 32u, (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14),
    };
    /* US sampling texture 0 at t0 and multiplying by constant c0 */
    static const uint32_t texModFsWords[12] = {
            8, 0, 0, 0, 0, 0, 0, (1u << 15),
            (7u << 26) | (32u << 6), (1u << 24) | (32u << 6), 0u | (4u << 7) | (20u << 14), 9u | (10u << 7) | (16u << 14),
    };

    static PtR2ShaderIR mvpPvs, passPvs, colUs, constUs, texModUs;
    PtR2ShaderError er = {};
    assert(pt_r2_shader_decode(PT_R2_SHADER_PVS, PT_R2_SHADER_FP32_SEPARATE, mvpPvsWords, 22, 0, &mvpPvs, &er) ==
           PT_R2_SHADER_OK);
    assert(optics_draw_passthrough(2, &passPvs));
    assert(pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, colFsWords, 12, 0, &colUs, &er) ==
           PT_R2_SHADER_OK);
    assert(pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, constFsWords, 12, 0, &constUs, &er) ==
           PT_R2_SHADER_OK);
    assert(pt_r2_shader_decode(PT_R2_SHADER_US, PT_R2_SHADER_FP32_FTZ0, texModFsWords, 12, 0, &texModUs, &er) ==
           PT_R2_SHADER_OK);

    PtR2ShaderInterface mvpVi = {}, passVi = {}, colFi = {}, texFi = {};
    mvpVi.abi = passVi.abi = colFi.abi = texFi.abi = PT_R2_SHADER_ABI;
    mvpVi.input_count = mvpVi.output_count = 2;
    mvpVi.constant_count = 4;
    passVi.input_count = passVi.output_count = 2;
    passVi.constant_count = 1;
    colFi.input_count = 1;
    colFi.output_count = 4;
    colFi.constant_count = 32;
    texFi = colFi;
    texFi.texture_mask = 1;

    PtR2Route geomRoute = {};
    geomRoute.vte = 2;
    geomRoute.selectVaryings = 1;
    for (unsigned c = 0; c < 4; c++)
        geomRoute.select[0][c] = (uint8_t)c;
    geomRoute.colorMask = 15;
    geomRoute.varyingCount = 1;
    geomRoute.pvsOutput[0] = 1;
    geomRoute.sampleCount = 1;
    geomRoute.stride = 32;
    geomRoute.attribute[0] = (PtR2Attribute){0, 4, 0};
    geomRoute.attribute[1] = (PtR2Attribute){16, 4, 0};

    uint32_t alphaBlend = (1u << 31) | (uint32_t)MTLBlendFactorSourceAlpha |
                          ((uint32_t)MTLBlendFactorOneMinusSourceAlpha << 4) |
                          ((uint32_t)MTLBlendFactorSourceAlpha << 12) |
                          ((uint32_t)MTLBlendFactorOneMinusSourceAlpha << 16);
    PtR2Route texBlendRoute = geomRoute;
    texBlendRoute.blendState = alphaBlend;

    PtR2Route constBlendRoute = texBlendRoute;
    constBlendRoute.vte = 0;
    constBlendRoute.selectVaryings = 0;
    memset(constBlendRoute.select, 0, sizeof constBlendRoute.select);

    PtR2Route texCopyRoute = geomRoute;
    texCopyRoute.vte = 0;
    texCopyRoute.selectVaryings = 0;
    memset(texCopyRoute.select, 0, sizeof texCopyRoute.select);

    NSError *e = nil;
    PtR2Program *pGeom = [r preparePVS:&mvpPvs vertexInterface:&mvpVi fragment:&colUs interface:&colFi route:geomRoute error:&e];
    PtR2Program *pTexBlend = [r preparePVS:&mvpPvs vertexInterface:&mvpVi fragment:&texModUs interface:&texFi route:texBlendRoute error:&e];
    PtR2Program *pScissor = [r preparePVS:&passPvs vertexInterface:&passVi fragment:&constUs interface:&colFi route:constBlendRoute error:&e];
    PtR2Program *pTexCopy = [r preparePVS:&passPvs vertexInterface:&passVi fragment:&texModUs interface:&texFi route:texCopyRoute error:&e];
    assert(pGeom && pTexBlend && pScissor && pTexCopy);

    /* Generate guest/antiochus/src/gpu.c texture (64x64 with row stride 67) and 24x24 wavy mesh */
    uint8_t texels[STRIDE * TH * 4];
    for (unsigned y = 0; y < TH; y++)
        for (unsigned x = 0; x < STRIDE; x++) {
            uint8_t *p = texels + 4 * (y * STRIDE + x);
            p[0] = (uint8_t)((x * 13 + y * 3) & 255);
            p[1] = (uint8_t)((x * 7 + y * 11) & 255);
            p[2] = (uint8_t)((x ^ y) * 3);
            p[3] = 255;
        }
    OpticsPixelLayout rgbaLayout = {OPTICS_PIXEL_RGBA8, {0, 1, 2, 3}};
    PtR2Texture *tex = [r textureWidth:TW height:TH bytes:texels rowBytes:STRIDE * 4 layout:rgbaLayout error:&e];
    assert(tex);

    struct Vtx { float pos[4], attr[4]; };
    std::vector<Vtx> meshV((GRID + 1) * (GRID + 1));
    std::vector<uint32_t> meshI;
    meshI.reserve(GRID * GRID * 6);
    for (unsigned y = 0; y <= GRID; y++)
        for (unsigned x = 0; x <= GRID; x++) {
            unsigned i = y * (GRID + 1) + x;
            meshV[i].pos[0] = 2.0f * x / GRID - 1.0f;
            meshV[i].pos[1] = 2.0f * y / GRID - 1.0f;
            meshV[i].pos[2] = (float)(0.15 * sin(x * 0.4) * cos(y * 0.3));
            meshV[i].pos[3] = 1.0f;
            meshV[i].attr[0] = (float)x / GRID;
            meshV[i].attr[1] = (float)y / GRID;
            meshV[i].attr[2] = 0.5f;
            meshV[i].attr[3] = 1.0f;
            if (x < GRID && y < GRID) {
                meshI.push_back(i); meshI.push_back(i + 1); meshI.push_back(i + GRID + 1);
                meshI.push_back(i + 1); meshI.push_back(i + GRID + 2); meshI.push_back(i + GRID + 1);
            }
        }

    /* MVP column-major -> vertex constants c[0..3] store transpose rows so DP4(pos, c[row]) yields clip[row] */
    float proj[16], r1[16], r2[16], mv[16], mvp[16], ortho[16];
    ant_mat_ortho(proj, -1.2f, 1.2f, -1.2f, 1.2f, -2.0f, 2.0f);
    ant_mat_rot(r1, 21.0f, 0.0f, 1.0f, 0.0f);
    ant_mat_rot(r2, 13.0f, 1.0f, 0.0f, 0.0f);
    ant_mat_mul(mv, r1, r2);
    ant_mat_mul(mvp, proj, mv);
    ant_mat_ortho(ortho, 0.0f, (float)W, 0.0f, (float)H, -1.0f, 1.0f);

    static float vcMesh[256 * 4], vcOrtho[256 * 4], fc[32 * 4];
    memset(vcMesh, 0, sizeof vcMesh);
    memset(vcOrtho, 0, sizeof vcOrtho);
    memset(fc, 0, sizeof fc);
    for (int row = 0; row < 4; row++)
        for (int col = 0; col < 4; col++) {
            vcMesh[row * 4 + col] = mvp[col * 4 + row];
            vcOrtho[row * 4 + col] = ortho[col * 4 + row];
        }

    PtR2Target *t = [r targetWidth:W height:H samples:(PtR2MsaaInput){} error:&e];
    PtR2Depth *z = [r depthWidth:W height:H error:&e];
    assert(t && z && [r clear:t color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    assert([r target:t depth:z error:&e]);

    PtR2Raster raster = default_raster(W, H);
    raster.depthCompare = 1; /* GL_LESS */
    raster.depthWrite = 1;
    raster.vertexEpilogue[0] = W * 0.5f;
    raster.vertexEpilogue[1] = W * 0.5f;
    raster.vertexEpilogue[2] = -H * 0.5f;
    raster.vertexEpilogue[3] = H * 0.5f;
    raster.vertexEpilogue[4] = 0.5f;
    raster.vertexEpilogue[5] = 0.5f;
    raster.vertexEpilogue[6] = (float)W;
    raster.vertexEpilogue[7] = (float)H;
    raster.vertexEpilogue[8] = (float)(0x3f | 0x400);

    assert([r draw:pGeom target:t vertices:meshV.data() count:(uint32_t)meshV.size()
            indices:meshI.data() count:(uint32_t)meshI.size()
            vertexConstants:vcMesh fragmentConstants:fc textures:@[] linear:NO raster:raster error:&e]);
    std::vector<uint8_t> geomPx = read_target(r, t);

    /* Verify gpu-geometry: corners stay background black and mesh center is shaded (B ≈ 128, A == 255). */
    const uint8_t *bg0 = &geomPx[(0 * W + 0) * 4];
    const uint8_t *bg1 = &geomPx[((H - 1) * W + (W - 1)) * 4];
    const uint8_t *mid = &geomPx[((H / 2) * W + (W / 2)) * 4];
    assert(bg0[0] == 0 && bg0[1] == 0 && bg0[2] == 0 && bg0[3] == 255);
    assert(bg1[0] == 0 && bg1[1] == 0 && bg1[2] == 0 && bg1[3] == 255);
    assert(abs((int)mid[0] - 128) <= 8 && abs((int)mid[1] - 128) <= 8 && abs((int)mid[2] - 128) <= 1 && mid[3] == 255);

    /* Pass 2: quad(20, 20, 156, 124) with GL_NEAREST + ClampToEdge and alpha 128/255 */
    const Vtx quadV[4] = {
            {{20.0f, 20.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}},
            {{156.0f, 20.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}},
            {{156.0f, 124.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f}},
            {{20.0f, 124.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}},
    };
    const uint32_t quadI[6] = {0, 1, 2, 0, 2, 3};
    fc[0] = fc[1] = fc[2] = 1.0f;
    fc[3] = 128.0f / 255.0f;
    PtR2Raster sceneRaster = raster;
    sceneRaster.depthCompare = 7; /* always */
    sceneRaster.depthWrite = 0;
    sceneRaster.samplers = 1;
    sceneRaster.sampler[0] = (uint32_t)MTLSamplerAddressModeClampToEdge |
                             ((uint32_t)MTLSamplerAddressModeClampToEdge << 3);
    assert([r draw:pTexBlend target:t vertices:quadV count:4 indices:quadI count:6
            vertexConstants:vcOrtho fragmentConstants:fc textures:@[ tex ] linear:NO raster:sceneRaster error:&e]);

    /* Pass 3: full-screen scissor overlay (80, 64, 192, 128 in GL bottom-up) with cyan (64, 160, 224, 80) */
    const float cyan[4] = {64.0f / 255.0f, 160.0f / 255.0f, 224.0f / 255.0f, 80.0f / 255.0f};
    PtR2Raster scisRaster = default_raster(W, H);
    scisRaster.scissorX = 80;
    scisRaster.scissorY = H - (64 + 128);
    scisRaster.scissorWidth = 192;
    scisRaster.scissorHeight = 128;
    draw_quad(r, pScissor, t, 0.0f, cyan, @[], scisRaster);

    std::vector<uint8_t> scenePx = read_target(r, t);
    auto is_bound_x = [](int x) {
        static const int bx[8] = {28, 45, 62, 79, 96, 113, 130, 147};
        for (int b : bx)
            if (x == b)
                return true;
        return false;
    };
    auto is_bound_y = [](int gy) {
        static const int by[8] = {26, 39, 52, 65, 78, 91, 104, 117};
        for (int b : by)
            if (gy == b)
                return true;
        return false;
    };

    /* Verify all 12,288 off-boundary quad pixels match exact analytic blend (max_err <= 1) and check scissor edges */
    unsigned offBoundaryCount = 0, mismatched = 0, maxOffErr = 0;
    for (int gy = 0; gy < H; gy++) {
        int my = H - 1 - gy;
        for (int x = 0; x < W; x++) {
            const uint8_t *bg = &geomPx[(my * W + x) * 4];
            const uint8_t *got = &scenePx[(my * W + x) * 4];
            float c[4] = {(float)bg[0], (float)bg[1], (float)bg[2], (float)bg[3]};
            bool inQuad = (x >= 20 && x < 156 && gy >= 20 && gy < 124);
            if (inQuad) {
                if (is_bound_x(x) || is_bound_y(gy))
                    continue;
                offBoundaryCount++;
                unsigned tx = (unsigned)((2 * (x - 20) + 1) * TW / (2 * 136));
                unsigned ty = (unsigned)((2 * (gy - 20) + 1) * TH / (2 * 104));
                const uint8_t *tp = texels + 4 * (ty * STRIDE + tx);
                float a1 = 128.0f / 255.0f;
                for (int ch = 0; ch < 3; ch++)
                    c[ch] = tp[ch] * a1 + c[ch] * (1.0f - a1);
                c[3] = (tp[3] * a1) * a1 + c[3] * (1.0f - a1);
            }
            if (x >= 80 && x < 272 && gy >= 64 && gy < 192) {
                float a2 = 80.0f / 255.0f;
                const float ov[3] = {64.0f, 160.0f, 224.0f};
                for (int ch = 0; ch < 3; ch++)
                    c[ch] = ov[ch] * a2 + c[ch] * (1.0f - a2);
                c[3] = (255.0f * a2) * a2 + c[3] * (1.0f - a2);
            }
            for (int ch = 0; ch < 4; ch++) {
                int expv = (int)lrintf(c[ch]);
                int diff = abs((int)got[ch] - expv);
                if (inQuad && diff > (int)maxOffErr)
                    maxOffErr = (unsigned)diff;
                /* Outside the quad, exclude the 1-pixel mesh(g) silhouette variance verified separately. */
                if ((inQuad || x != 108 || gy != 230) && diff > 1) {
                    if (mismatched < 4)
                        fprintf(stderr, "1x scene mismatch (%d,gl_y=%d) ch=%d: got=%u exp=%d (inQuad=%d)\n",
                                x, gy, ch, got[ch], expv, inQuad);
                    mismatched++;
                }
            }
        }
    }
    assert(offBoundaryCount == 12288);
    assert(maxOffErr <= 1 && mismatched == 0);

    /* Also verify exact power-of-2 nearest sampling across all 131,072 pixels (matching gpu-texture) */
    PtR2Target *tTex = [r targetWidth:W height:H samples:(PtR2MsaaInput){} error:&e];
    assert(tTex && [r clear:tTex color:MTLClearColorMake(0, 0, 0, 1) depth:1 error:&e]);
    const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    PtR2Raster fullTexRaster = default_raster(W, H);
    fullTexRaster.samplers = 1;
    fullTexRaster.sampler[0] = sceneRaster.sampler[0];
    draw_quad(r, pTexCopy, tTex, 0.0f, one, @[ tex ], fullTexRaster);
    std::vector<uint8_t> texPx = read_target(r, tTex);
    unsigned texMismatched = 0;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            unsigned tx = (2 * x + 1) * TW / (2 * W), ty = (2 * y + 1) * TH / (2 * H);
            const uint8_t *expP = texels + 4 * (ty * STRIDE + tx);
            const uint8_t *gotP = &texPx[(y * W + x) * 4];
            for (int ch = 0; ch < 4; ch++)
                if (abs((int)gotP[ch] - (int)expP[ch]) > 1)
                    texMismatched++;
        }
    assert(texMismatched == 0);
    printf("discrete-metal: antiochus 1x geometry+scene verified (12288 off-boundary pixels maxErr=%u, gpu-texture 131072 px exact)\n",
           maxOffErr);
}

static void test_gpu_2d_blit(PtR2Renderer *r) {
    NSError *e = nil;
    PtR2Target *t = [r targetWidth:64 height:64 samples:(PtR2MsaaInput){} error:&e];
    assert(t && [r clear:t color:MTLClearColorMake(0, 0, 1, 1) depth:1 error:&e]);
    uint8_t patch[16 * 16 * 4];
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++) {
            size_t o = (y * 16 + x) * 4;
            patch[o + 0] = (uint8_t)(x * 16);
            patch[o + 1] = (uint8_t)(y * 16);
            patch[o + 2] = 0x55;
            patch[o + 3] = 0xFF;
        }
    OpticsPixelLayout rgba = {OPTICS_PIXEL_RGBA8, {0, 1, 2, 3}};
    PtR2Texture *tex = [r textureWidth:16 height:16 bytes:patch rowBytes:16 * 4 layout:rgba error:&e];
    assert(tex && [r copyTexture:tex to:t x:8 y:12 error:&e]);
    /* Overlapping self-copy (scroll down-right by 4,4): must preserve original (8..23, 12..27) content cleanly. */
    assert([r copy:t x:8 y:12 width:16 height:16 to:t x:12 y:16 error:&e]);
    std::vector<uint8_t> px = read_target(r, t);
    /* Corner outside blit stays blue (0,0,255,255). */
    const uint8_t *bg = &px[(2 * 64 + 2) * 4];
    assert(bg[0] == 0 && bg[1] == 0 && bg[2] == 255 && bg[3] == 255);
    /* Top-left of original patch (8,12) untouched by destination (12..27, 16..31): patch(0,0) = (0,0,0x55,0xFF). */
    const uint8_t *orig = &px[(12 * 64 + 8) * 4];
    assert(orig[0] == 0 && orig[1] == 0 && orig[2] == 0x55 && orig[3] == 0xFF);
    /* Destination (12+x, 16+y) matches patch(x, y) across all 16x16 pixels despite overlap. */
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++) {
            const uint8_t *p = &px[((16 + y) * 64 + (12 + x)) * 4];
            assert(p[0] == (uint8_t)(x * 16) && p[1] == (uint8_t)(y * 16) && p[2] == 0x55 && p[3] == 0xFF);
        }
    printf("discrete-metal: GPU 2D copyTexture + overlapping self-copy exact (16x16)\n");
}

#if defined(__x86_64__)
static void test_exec_swapped_blit(void) {
    static uint8_t ram[8192];
    PtRadeonConfig cfg = {};
    cfg.ram.bytes = ram;
    cfg.ram.size = sizeof ram;
    PtRadeon *d = nullptr;
    assert(!pt_radeon_create(&d, &cfg));
    void *x = m->create(d);
    assert(x && m->blit);
    const uint32_t fs[] = {0, 0, 0, 0, 0, 0, 0x400000, 0, 7u << 26, 1u << 24,
                           (21u << 7) | (20u << 14), 9u | (17u << 7) | (16u << 14)};
    constexpr unsigned W = 64, H = 64;
    triangle(W, fs, 0x5010);
    dr.cb_offset = 0x100000;
    dr.color_mask = 15;
    const char *why = nullptr;
    assert(m->draw(x, d, &dr, &why) == OPTICS_EXEC_DONE);
    /* Write a 16x16 big-endian ARGB32 patch into VRAM at 0x200000, then blit it with swap=2 into owned target at
     * row offset 8 (dst_gpu = cb_offset + 8 * W * 4) and verify GPU-resident execution + exact pixel export. */
    const uint32_t src_gpu = 0x200000;
    uint8_t src_be[16 * 16 * 4];
    for (unsigned i = 0; i < 16 * 16; i++) {
        src_be[4 * i + 0] = 0xFF; /* A */
        src_be[4 * i + 1] = 0x12; /* R */
        src_be[4 * i + 2] = 0x34; /* G */
        src_be[4 * i + 3] = 0x56; /* B */
    }
    assert(optics_frontend_gpu_write(d, src_gpu, src_be, sizeof src_be));
    PtR2IoStats before = {}, after = {};
    pt_r2_io_stats(optics_frontend_io(d), &before);
    const uint8_t zero_px[4] = {0};
    int handled = m->blit(x, d, dr.cb_offset + 8u * W * 4u, W * 4u, 4, 4, 16, 16, 1, src_gpu, 16 * 4, 0, 0, 2, zero_px);
    pt_r2_io_stats(optics_frontend_io(d), &after);
    assert(handled == 1);
    assert(after.guard_calls == before.guard_calls); /* stayed GPU-resident: zero readback/unwatch/rewatch */
    uint8_t out[W * H * 4];
    finish(x, d, dr.cb_offset, out, sizeof out);
    /* Pixel at (x=4, y=12) must hold little-endian BGRA (0x56, 0x34, 0x12, 0xFF) after 32-bit unswap. */
    const uint8_t *p = &out[(12 * W + 4) * 4];
    assert(p[0] == 0x56 && p[1] == 0x34 && p[2] == 0x12 && p[3] == 0xFF);
    m->destroy(x, d);
    pt_radeon_close(d);
    printf("discrete-metal: executor GPU-resident swap=2 2D blit at row offset exact (0 extra guardCalls)\n");
}
#endif

int main(void) {
    @autoreleasepool {
        setenv("OPTICS_INTERNAL", "1", 1);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        assert(dev);
        OpticsGPUCaps caps = pt_r2_gpu_caps(dev);
        NSError *e = nil;
        PtR2Renderer *r = [[PtR2Renderer alloc] initWithDevice:dev limits:pt_r2_default_limits(dev) error:&e];
        assert(r);
        OpticsGPUCaps rcaps = [r gpuCaps];
        assert(rcaps.hasUnifiedMemory == caps.hasUnifiedMemory &&
               rcaps.supportsFramebufferFetch == caps.supportsFramebufferFetch &&
               rcaps.supportsPacked16BitFormats == caps.supportsPacked16BitFormats &&
               rcaps.supportsMetalFXSpatial == caps.supportsMetalFXSpatial &&
               rcaps.supportsRasterOrderGroups == caps.supportsRasterOrderGroups);
        printf("discrete-metal: device=\"%s\" hasUnifiedMemory=%d supportsFramebufferFetch=%d "
               "supportsPacked16BitFormats=%d supportsMetalFXSpatial=%d supportsRasterOrderGroups=%d\n",
               dev.name.UTF8String, caps.hasUnifiedMemory, caps.supportsFramebufferFetch,
               caps.supportsPacked16BitFormats, caps.supportsMetalFXSpatial, caps.supportsRasterOrderGroups);

        test_rop(r);
        test_r200_and_rgb565(r);
        test_metalfx_init(dev, caps);
        test_depth_growth_and_readback(r);
        test_r300_conditional_stripes(r);
        test_msaa_resolve_and_rop(r, dev);
        test_gpu_2d_blit(r);
        test_antiochus_geometry_and_scene_1x(r);
        [r close];
        test_3d_depth_scale_1x_vs_1_5x(dev);
        test_buffer_pool_and_profile(dev);
#if defined(__x86_64__)
        test_exec_swapped_blit();
#endif
        puts("PASS: discrete GPU Metal smoke test (caps, ROP, R200, RGB565 unpack, MetalFX, depth growth, CMP/CND, scale 1x/1.5x, MSAA+ROP, buffer pool, gpu-geometry/scene 1x)");
        return 0;
    }
}
