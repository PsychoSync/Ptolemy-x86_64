/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PT_OPTICS_GPU_CAPS_H
#define PT_OPTICS_GPU_CAPS_H

#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <stdbool.h>

/* Runtime Metal device capabilities: preserves Apple Silicon unified-memory/TBDR fast paths
 * while enabling discrete AMD/Intel GPU fallbacks on x86_64 macOS. */
typedef struct {
    bool hasUnifiedMemory;
    bool supportsFramebufferFetch;
    bool supportsPacked16BitFormats;
    bool supportsMetalFXSpatial;
    bool supportsRasterOrderGroups;
} OpticsGPUCaps;

static inline OpticsGPUCaps optics_gpu_caps(id<MTLDevice> device) {
    OpticsGPUCaps caps = {false, false, false, false, false};
    if (!device)
        return caps;
    caps.hasUnifiedMemory = device.hasUnifiedMemory;
    bool apple = [device supportsFamily:MTLGPUFamilyApple1];
    caps.supportsFramebufferFetch = apple;
    caps.supportsPacked16BitFormats = apple;
    caps.supportsRasterOrderGroups = device.areRasterOrderGroupsSupported;
    Class fx = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
    if (!fx) {
        dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY);
        fx = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
    }
    if (fx && [fx respondsToSelector:@selector(supportsDevice:)])
        caps.supportsMetalFXSpatial =
                ((BOOL (*)(Class, SEL, id<MTLDevice>))objc_msgSend)(fx, @selector(supportsDevice:), device);
    return caps;
}

#endif
