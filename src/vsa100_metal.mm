/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The Metal backend of the VSA-100 GPU path (pt_vsa100_gpu.h): two linear textures over shared buffers for the
 * colour and aux words, one render pipeline per word size, a batch as one instanced draw that runs while the next
 * one is gathered: two sets of records, a batch waits for the one two back (b6-c364). The
 * card's memory is a buffer of the shader as it lies, without a copy: the texture units read their texels from it.
 * Everything a pixel does is in pt_vsa100_pipe.h, compiled into the shader (vsa100_metal.metal). */
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
extern "C" {
#include "pt_vsa100_gpu.h"
}
#import "gpu_caps.h"

/* pt_vsa100_pipe.h and vsa100_metal.metal as one string (tools/build-optics.sh). */
static const char kSource[] =
#include "vsa100_metal_source.inc"
        ;

@interface PtVsaMetal : NSObject {
  @public
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline[2]; /* 16-bit words, 32-bit words */
    id<MTLBuffer> memory[2], ram;
    id<MTLBuffer> tris[2], states[2], add[2], tables[2]; /* a set per batch in flight */
    id<MTLCommandBuffer> flight[2];
    unsigned next; /* the set of the next batch */
    int failed; /* a batch since the last wait */
    uint32_t done[PT_VSA_ADDS]; /* the counters of the batches waited for since */
    id<MTLTexture> texture[2];
    OpticsGPUCaps caps;
    BOOL useDirectBuffers;
    unsigned width, rows, bytes;
    const uint8_t *card; /* the memory `ram` was made of */
}
@end
@implementation PtVsaMetal
@end

/* The colour and auxiliary target textures for a buffer of width x rows at 2 or 4 bytes a pixel, made anew when the
 * size changes. */
static int surfaces(void *ctx, unsigned width, unsigned rows, unsigned bytes, void **color, void **aux) {
    PtVsaMetal *m = (__bridge PtVsaMetal *)ctx;
    if (m->width != width || m->bytes != bytes || m->rows < rows) {
        MTLPixelFormat format = bytes == 4 ? MTLPixelFormatR32Uint : MTLPixelFormatR16Uint;
        NSUInteger pitch = (NSUInteger)width * bytes;
        m->width = m->rows = m->bytes = 0;
        if (!width || !rows)
            return 0;
        if (m->useDirectBuffers) {
            for (unsigned i = 0; i < 2; i++) {
                m->memory[i] = [m->device newBufferWithLength:pitch * rows options:MTLResourceStorageModeShared];
                m->texture[i] = nil;
                if (!m->memory[i])
                    return 0;
            }
        } else {
            if (pitch % [m->device minimumLinearTextureAlignmentForPixelFormat:format])
                return 0;
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                         width:width
                                                                                        height:rows
                                                                                     mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            d.storageMode = MTLStorageModeShared;
            for (unsigned i = 0; i < 2; i++) {
                m->memory[i] = [m->device newBufferWithLength:pitch * rows options:MTLResourceStorageModeShared];
                m->texture[i] = [m->memory[i] newTextureWithDescriptor:d offset:0 bytesPerRow:pitch];
                if (!m->texture[i])
                    return 0;
            }
        }
        m->width = width;
        m->rows = rows;
        m->bytes = bytes;
    }
    *color = m->memory[0].contents;
    *aux = m->memory[1].contents;
    return 1;
}
/* The batch of set k done: its counters into done. */
static void harvest(PtVsaMetal *m, unsigned k) {
    id<MTLCommandBuffer> commands = m->flight[k];
    if (!commands)
        return;
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
        static unsigned shown;
        if (shown++ < 4)
            fprintf(stderr, "voodoo5 gpu: draw failed: %s\n", commands.error.localizedDescription.UTF8String);
        m->failed = 1;
    } else {
        const uint32_t *add = (const uint32_t *)m->add[k].contents;
        for (unsigned i = 0; i < PT_VSA_ADDS; i++)
            m->done[i] += add[i];
    }
    m->flight[k] = nil;
}
static void bind_encoder(id<MTLRenderCommandEncoder> e, PtVsaMetal *m, unsigned k,
                         const void *target, size_t targetSize, int fourBytes, int direct) {
    [e setRenderPipelineState:m->pipeline[fourBytes]];
    [e setVertexBuffer:m->tris[k] offset:0 atIndex:0];
    [e setVertexBuffer:m->states[k] offset:0 atIndex:1];
    [e setVertexBytes:target length:targetSize atIndex:2];
    [e setFragmentBuffer:m->tris[k] offset:0 atIndex:0];
    [e setFragmentBuffer:m->states[k] offset:0 atIndex:1];
    [e setFragmentBuffer:m->add[k] offset:0 atIndex:3];
    [e setFragmentBuffer:m->tables[k] offset:0 atIndex:4];
    /* a batch without textures reads neither */
    [e setFragmentBuffer:m->ram ? m->ram : m->tables[k] offset:0 atIndex:5];
    if (direct) {
        [e setFragmentBytes:target length:targetSize atIndex:2];
        [e setFragmentBuffer:m->memory[0] offset:0 atIndex:6];
        [e setFragmentBuffer:m->memory[1] offset:0 atIndex:7];
    }
}
/* One batch as one instanced draw into the targets; the command buffer is committed without a wait. */
static int submit(void *ctx, PtVsaBatch *b) {
    @autoreleasepool {
        PtVsaMetal *m = (__bridge PtVsaMetal *)ctx;
        struct {
            uint32_t width, rows;
        } target = {m->width, m->rows};
        if (m->card != b->ram) { /* whole pages only: the engine maps the card's memory so */
            m->card = b->ram;
            m->ram = (uintptr_t)b->ram % (uintptr_t)getpagesize()
                             ? nil
                             : [m->device newBufferWithBytesNoCopy:(void *)b->ram
                                                            length:PT_VSA_MEM_BYTES
                                                           options:MTLResourceStorageModeShared
                                                       deallocator:nil];
            if (!m->ram)
                fputs("voodoo5 gpu: the card's memory is not a Metal buffer: textures are drawn on the CPU\n", stderr);
        }
        unsigned textured = 0;
        for (unsigned i = 0; i < b->states; i++)
            textured |= b->state[i].path >> 27 & 1;
        if (textured && !m->ram)
            return 0;
        unsigned k = m->next;
        harvest(m, k); /* its records are this batch's */
        m->next ^= 1;
        memcpy(m->tris[k].contents, b->tri, b->tris * sizeof *b->tri);
        memcpy(m->states[k].contents, b->state, b->states * sizeof *b->state);
        memcpy(m->tables[k].contents, b->table, b->tables * sizeof *b->table);
        memset(m->add[k].contents, 0, sizeof b->add);
        id<MTLCommandBuffer> commands = [m->queue commandBuffer];
        if (!commands)
            return 0;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (m->useDirectBuffers) {
            pass.renderTargetWidth = m->width;
            pass.renderTargetHeight = m->rows;
            pass.defaultRasterSampleCount = 1;
        } else {
            for (unsigned i = 0; i < 2; i++) {
                pass.colorAttachments[i].texture = m->texture[i];
                pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
                pass.colorAttachments[i].storeAction = MTLStoreActionStore;
            }
        }
        id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
        bind_encoder(e, m, k, &target, sizeof target, b->bytes == 4, m->useDirectBuffers);
        if (m->useDirectBuffers) {
            /* Non-overlapping triangles share an instanced draw; an overlapping box starts a fresh render pass
             * so earlier fragment writes to the shared buffers are visible to later reads on discrete GPUs. */
            PtVsaBox boxes[64];
            unsigned nboxes = 0, runStart = 0;
            for (unsigned i = 0; i < b->tris; i++) {
                PtVsaBox box = pt_vsa_tri_rows(&b->tri[i], &b->state[b->tri[i].state]);
                int overlap = nboxes == 64;
                for (unsigned j = 0; !overlap && j < nboxes; j++)
                    overlap = !(box.x1 < boxes[j].x0 || boxes[j].x1 < box.x0 ||
                                box.y1 < boxes[j].y0 || boxes[j].y1 < box.y0);
                if (overlap) {
                    [e drawPrimitives:MTLPrimitiveTypeTriangle
                                 vertexStart:0
                                 vertexCount:3
                               instanceCount:i - runStart
                                baseInstance:runStart];
                    [e endEncoding];
                    e = [commands renderCommandEncoderWithDescriptor:pass];
                    bind_encoder(e, m, k, &target, sizeof target, b->bytes == 4, 1);
                    nboxes = 0;
                    runStart = i;
                }
                boxes[nboxes++] = box;
            }
            if (b->tris > runStart)
                [e drawPrimitives:MTLPrimitiveTypeTriangle
                             vertexStart:0
                             vertexCount:3
                           instanceCount:b->tris - runStart
                            baseInstance:runStart];
        } else {
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:b->tris];
        }
        [e endEncoding];
        [commands commit];
        m->flight[k] = commands;
        return 1;
    }
}
/* Waits for the batches in flight and adds their counters (PT_VSA_ADD_*: pixels that failed the chroma, depth, alpha
 * and stencil tests, and the like) to add[]. */
static int finish(void *ctx, uint32_t add[PT_VSA_ADDS]) {
    PtVsaMetal *m = (__bridge PtVsaMetal *)ctx;
    harvest(m, m->next); /* the older one first */
    harvest(m, m->next ^ 1);
    for (unsigned i = 0; i < PT_VSA_ADDS; i++)
        add[i] += m->done[i];
    memset(m->done, 0, sizeof m->done);
    int ok = !m->failed;
    m->failed = 0;
    return ok;
}
int pt_vsa100_metal(PtVsaGpuBackend *out) {
    @autoreleasepool {
        static id<MTLDevice> device; /* the system's device, as Optics and the window use */
        static id<MTLRenderPipelineState> built[2]; /* the shader is built once, for both cards */
        static OpticsGPUCaps cachedCaps;
        static BOOL cachedUseDirect;
        PtVsaMetal *m = [PtVsaMetal new];
        NSError *error = nil;
        if (!device) {
            device = MTLCreateSystemDefaultDevice();
            cachedCaps = optics_gpu_caps(device);
            cachedUseDirect = !(cachedCaps.hasUnifiedMemory && cachedCaps.supportsFramebufferFetch);
        }
        m->device = device;
        m->caps = cachedCaps;
        m->useDirectBuffers = cachedUseDirect;
        if ((!built[0] || !built[1]) && device) {
            MTLCompileOptions *options = [MTLCompileOptions new];
            options.mathMode = MTLMathModeSafe;
            id<MTLLibrary> library = [device newLibraryWithSource:@(kSource) options:options error:&error];
            for (unsigned i = 0; i < 2 && library; i++) {
                MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
                d.vertexFunction = [library newFunctionWithName:@"pt_vsa_corner"];
                if (cachedUseDirect) {
                    d.fragmentFunction = [library newFunctionWithName:i ? @"pt_vsa_pixel_buf32" : @"pt_vsa_pixel_buf16"];
                } else {
                    d.fragmentFunction = [library newFunctionWithName:@"pt_vsa_pixel"];
                    d.colorAttachments[0].pixelFormat = d.colorAttachments[1].pixelFormat =
                            i ? MTLPixelFormatR32Uint : MTLPixelFormatR16Uint;
                }
                built[i] = [device newRenderPipelineStateWithDescriptor:d error:&error];
            }
        }
        m->pipeline[0] = built[0];
        m->pipeline[1] = built[1];
        m->queue = [m->device newCommandQueue];
        int made = 1;
        for (unsigned k = 0; k < 2; k++) {
            m->tris[k] = [m->device newBufferWithLength:PT_VSA_BATCH_TRIS * sizeof(PtVsaTri)
                                                options:MTLResourceStorageModeShared];
            m->states[k] = [m->device newBufferWithLength:PT_VSA_BATCH_STATES * sizeof(PtVsaState)
                                                  options:MTLResourceStorageModeShared];
            m->add[k] = [m->device newBufferWithLength:PT_VSA_ADDS * sizeof(uint32_t)
                                               options:MTLResourceStorageModeShared];
            m->tables[k] = [m->device newBufferWithLength:PT_VSA_BATCH_TABLES * sizeof(PtVsaTmuTable)
                                                  options:MTLResourceStorageModeShared];
            made &= m->tris[k] && m->states[k] && m->add[k] && m->tables[k];
        }
        if (!m->pipeline[0] || !m->pipeline[1] || !m->queue || !made) {
            fprintf(stderr, "voodoo5 gpu: no Metal pipeline: %s\n",
                    error ? error.localizedDescription.UTF8String : "no device");
            return 0;
        }
        out->ctx = (__bridge_retained void *)m; /* lives as long as the card */
        out->surfaces = surfaces;
        out->draw = NULL;
        out->submit = submit;
        out->wait = finish;
        return 1;
    }
}
