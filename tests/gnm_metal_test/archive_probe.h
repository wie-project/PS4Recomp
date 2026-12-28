// SPDX-License-Identifier: GPL-2.0-or-later
//
// Whether the Metal device can do what the library store needs from a binary archive: archive a
// pipeline's functions, serialise the archive, open the bytes again as a library and find each
// function by its stage (ps4_gnm_library_store.mm, WriteEntries and Load). The virtualised GPU of the
// hosted macOS CI runners has a device and serialises some archives, but refuses others ("no items
// eligible to be serialized") and does not open the ones it wrote as a library ("Invalid library
// file"); the tests that check what the library store and the pipeline archive keep cannot say
// anything there, so they end with exit 77 (skipped), as for a missing device.
//
// PS4_GNM_TEST_NO_ARCHIVE=1 makes the probe fail, so the skip itself can be tested on any Mac.
#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ps4_gnm_compile_options.h"

namespace archive_probe {

// Serialises the archive, opens the bytes as a library and checks it has one function of each stage.
inline bool RoundTrip(id<MTLDevice> dev, id<MTLBinaryArchive> ar, const MTLFunctionType* stages, int n,
                      const char* what, NSString** why) {
    NSError* err = nil;
    NSString* path = [NSTemporaryDirectory() stringByAppendingFormat:@"archive-probe-%d-%s.metallib", (int)getpid(), what];
    NSURL* url = [NSURL fileURLWithPath:path];
    const bool serialised = [ar serializeToURL:url error:&err];
    NSData* bytes = serialised ? [NSData dataWithContentsOfURL:url] : nil;
    [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
    if (!serialised || bytes.length == 0) {
        *why = [NSString stringWithFormat:@"%s: serialize: %@", what, err ? err.localizedDescription : @"no bytes"];
        return false;
    }
    dispatch_data_t dd = dispatch_data_create(bytes.bytes, bytes.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
    if (!lib) {
        *why = [NSString stringWithFormat:@"%s: library: %@", what, err ? err.localizedDescription : @"unknown error"];
        return false;
    }
    for (int i = 0; i < n; ++i) {
        bool found = false;
        for (NSString* name in lib.functionNames)
            if ([lib newFunctionWithName:name].functionType == stages[i]) found = true;
        if (!found) {
            *why = [NSString stringWithFormat:@"%s: no function of stage %d in the archive", what, (int)stages[i]];
            return false;
        }
    }
    return true;
}

inline id<MTLFunction> Function(id<MTLDevice> dev, const char* msl, NSString* name, NSString** why) {
    NSError* err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@(msl) options:ps4gnm::ShaderCompileOptions(msl) error:&err];
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) *why = [NSString stringWithFormat:@"compile %@: %@", name, err ? err.localizedDescription : @"no function"];
    return fn;
}

inline bool Works(id<MTLDevice> dev, NSString** why) {
    if (const char* v = getenv("PS4_GNM_TEST_NO_ARCHIVE"); v && strcmp(v, "1") == 0) {
        *why = @"PS4_GNM_TEST_NO_ARCHIVE=1";
        return false;
    }
    if (!dev) {
        *why = @"no Metal device";
        return false;
    }
    NSError* err = nil;
    const char* cs = "#include <metal_stdlib>\nusing namespace metal;\n"
                     "kernel void probe_cs(device uint* o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i; }\n";
    const char* vs = "#include <metal_stdlib>\nusing namespace metal;\n"
                     "struct probe_out { float4 p [[position]]; };\n"
                     "vertex probe_out probe_vs(uint v [[vertex_id]]) { probe_out o; o.p = float4(float(v)); return o; }\n";
    const char* ps = "#include <metal_stdlib>\nusing namespace metal;\n"
                     "fragment float4 probe_ps(float4 p [[position]]) { return p; }\n";
    id<MTLFunction> c = Function(dev, cs, @"probe_cs", why);
    id<MTLFunction> v = c ? Function(dev, vs, @"probe_vs", why) : nil;
    id<MTLFunction> f = v ? Function(dev, ps, @"probe_ps", why) : nil;
    if (!f) return false;

    MTLComputePipelineDescriptor* cd = [MTLComputePipelineDescriptor new];
    cd.computeFunction = c;
    id<MTLBinaryArchive> ca = [dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
    if (!ca || ![ca addComputePipelineFunctionsWithDescriptor:cd error:&err]) {
        *why = [NSString stringWithFormat:@"compute: add: %@", err ? err.localizedDescription : @"no archive"];
        return false;
    }
    const MTLFunctionType kernel_stage[] = {MTLFunctionTypeKernel};
    if (!RoundTrip(dev, ca, kernel_stage, 1, "compute", why)) return false;

    MTLRenderPipelineDescriptor* rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = v;
    rd.fragmentFunction = f;
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLBinaryArchive> ra = [dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
    if (!ra || ![ra addRenderPipelineFunctionsWithDescriptor:rd error:&err]) {
        *why = [NSString stringWithFormat:@"render: add: %@", err ? err.localizedDescription : @"no archive"];
        return false;
    }
    const MTLFunctionType render_stages[] = {MTLFunctionTypeVertex, MTLFunctionTypeFragment};
    return RoundTrip(dev, ra, render_stages, 2, "render", why);
}

} // namespace archive_probe

// True if the device keeps compiled code in a binary archive the way the library store reads it back;
// otherwise says why on stderr (the Go side shows it with the skip).
static inline bool DeviceKeepsBinaryArchives(id<MTLDevice> dev) {
    @autoreleasepool {
        NSString* why = nil;
        if (archive_probe::Works(dev, &why)) return true;
        fprintf(stderr, "binary archives do not round-trip on this device (%s): %s\n",
                dev ? dev.name.UTF8String : "none", why.UTF8String);
        return false;
    }
}
