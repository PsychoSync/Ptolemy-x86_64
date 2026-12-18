/* SPDX-License-Identifier: GPL-2.0-or-later */
#import "surface_metal.h"
#include <assert.h>
#include <stdio.h>

/* Physical sample 3 is red. It must not affect a three-sample resolve. */
static NSString *const shader =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 vs(uint i [[vertex_id]]) {"
     "return float4(i==1?3:-1,i==2?3:-1,0,1); }\n"
     "fragment float4 fs(uint i [[sample_id]]) {"
     "return i==3 ? float4(1,0,0,1) : float4(0,1,1,0); }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        assert(d && [d supportsTextureSampleCount:4]);
        NSError *e = nil;
        id<MTLCommandQueue> q = [d newCommandQueue];
        PtR2MetalResolver *resolver = [[PtR2MetalResolver alloc] initWithDevice:d error:&e];
        id<MTLLibrary> lib = [d newLibraryWithSource:shader options:nil error:&e];
        assert(q && resolver && lib);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pipeline = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        assert(pipeline);
        printf("Metal %s positions=%d counts:", d.name.UTF8String, d.areProgrammableSamplePositionsSupported);
        for (int i = 1; i <= 8; i++)
            if ([d supportsTextureSampleCount:i])
                printf(" %d", i);
        puts("");
        for (unsigned k = 0; k < 6; k++) {
            PtR2MsaaInput in = {.aa_config = k == 1 ? 5 : k == 2 ? 7 : 3, .tile_config = k >= 3 ? 0 : 65536,
                                .mspos = {k == 4 ? 0xff1111u : k == 5 ? 0u : 0x668522u, 0x5199aau}};
            PtR2MetalSurface *s = [PtR2MetalSurface surfaceWithDevice:d width:8 height:8 input:in
                                                           budget:4<<20 error:&e];
            assert(s && s.samples.count == 4);
            MTLRenderPassDescriptor *pass = [s renderPassWithLoad:MTLLoadActionClear clear:MTLClearColorMake(0,0,0,0)];
            MTLSamplePosition pos[4];
            NSUInteger n = [pass getSamplePositions:NULL count:0];
            if (n) {
                assert(n == 4);
                [pass getSamplePositions:pos count:n];
            }
            if (d.areProgrammableSamplePositionsSupported && (k < 2 || k == 3)) {
                assert(n == 4 && pos[0].x == (k == 3 ? 3 : 2) / 16.f && pos[0].y == pos[0].x);
                for (unsigned a = 0; a < n; a++)
                    for (unsigned b = 0; b < a; b++)
                        assert(pos[a].x != pos[b].x || pos[a].y != pos[b].y);
            } else
                assert(n == 0);
            if (k == 3)
                assert(s.samples.issues & PT_R2_MSAA_POSITION_GRID);
            if (k == 4)
                assert(s.samples.issues & PT_R2_MSAA_POSITION_RANGE);
            id<MTLCommandBuffer> cmd = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:pipeline];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            assert([resolver encodeSurface:s commandBuffer:cmd control:5 error:&e]);
            id<MTLBuffer> out = [d newBufferWithLength:2048 options:MTLResourceStorageModeShared];
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            [blit copyFromTexture:s.resolved sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(8,8,1) toBuffer:out destinationOffset:0
                      destinationBytesPerRow:256 destinationBytesPerImage:2048];
            [blit endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.error)
                NSLog(@"%@", cmd.error);
            assert(cmd.status == MTLCommandBufferStatusCompleted);
            uint32_t *got = out.contents, expected = k == 1 || k == 2 ? 0x40bfbf40 : 0x00ffff00;
            printf("AA=%u actual=%u issues=%x positions=%zu rgba=%08x\n", in.aa_config, s.samples.count,
                   s.samples.issues, (size_t)n, got[0]);
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++)
                    assert(got[64*y+x] == expected);
        }
        puts("PASS: resolve, spare sample, positions and invalid input");
    }
    return 0;
}
