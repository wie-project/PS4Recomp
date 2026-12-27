// SPDX-License-Identifier: GPL-2.0-or-later
//
// Whether the Metal device can keep compiled code in a binary archive. A virtualised GPU (the hosted
// macOS CI runners) has a device but serialises an archive with "no items eligible"; the tests that
// check what the library store and the pipeline archive keep cannot say anything there, so they
// end with exit 77 (skipped), as for a missing device.
#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <unistd.h>

static inline bool DeviceKeepsBinaryArchives(id<MTLDevice> dev) {
    @autoreleasepool {
        if (!dev) return false;
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@"kernel void probe(device uint* o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i; }"
                                               options:nil
                                                 error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"probe"];
        if (!fn) return false;
        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
        d.computeFunction = fn;
        MTLBinaryArchiveDescriptor* ad = [MTLBinaryArchiveDescriptor new];
        id<MTLBinaryArchive> ar = [dev newBinaryArchiveWithDescriptor:ad error:&err];
        if (!ar || ![ar addComputePipelineFunctionsWithDescriptor:d error:&err]) return false;
        NSString* path = [NSTemporaryDirectory() stringByAppendingFormat:@"probe-%d.metallib", (int)getpid()];
        NSURL* url = [NSURL fileURLWithPath:path];
        const bool ok = [ar serializeToURL:url error:&err];
        [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
        return ok;
    }
}
