/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Discrete-GPU Metal smoke test under MTL_DEBUG_LAYER=1:
 *  1. Query and log OpticsGPUCaps from PtR2Renderer / id<MTLDevice>.
 *  2. R300 ROP (GL_LOGIC_OP) with ping-pong destination readback (or [[color(0)]] when supported).
 *  3. R200 fixed-function translation -> Metal PVS+US pipeline compile and GPU draw readback.
 *  4. 16-bit texture decode (OPTICS_PIXEL_RGB565_LE via optics_unpack compute shader) and textured draw.
 *  5. MetalFX spatial scaler initialization (when caps.supportsMetalFXSpatial is true).
 *  6. GPU-to-CPU color and depth growth + readback accuracy (copyDepth:to: + copyDepthReadback:). */
#import <Metal/Metal.h>
#import <objc/message.h>
#include "renderer.h"
extern "C" {
#include "draw.h"
#include "pixel.h"
#include "r200.h"
}
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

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

static void test_buffer_pool_and_profile(id<MTLDevice> dev) {
    setenv("OPTICS_INTERNAL", "1", 1);
    setenv("OPTICS_PROFILE", "1", 1);
    NSError *e = nil;
    PtR2Renderer *r = [[PtR2Renderer alloc] initWithDevice:dev limits:pt_r2_default_limits(dev) error:&e];
    assert(r);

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
    unsetenv("OPTICS_PROFILE");
}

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
        [r close];
        test_3d_depth_scale_1x_vs_1_5x(dev);
        test_buffer_pool_and_profile(dev);
        puts("PASS: discrete GPU Metal smoke test (caps, ROP, R200, RGB565 unpack, MetalFX, depth growth, CMP/CND, scale 1x/1.5x, MSAA+ROP, buffer pool)");
        return 0;
    }
}
