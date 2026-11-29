// SPDX-License-Identifier: GPL-2.0-or-later
// EncoderTimes: shares of overlapping encoders, and real timestamps from the Metal 3 backend.
#include "ps4_gnm_backend_metal3.h"

#include <atomic>

using namespace ps4gnm;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main() {
    @autoreleasepool {
        // 0: 0-100, 1: 50-150 (overlap shared), 2: 200-300, 0 again in 200-300, 3: empty
        const auto s = EncoderTimes::Share({{0, 100, 0}, {50, 150, 1}, {200, 300, 2}, {200, 300, 0}, {7, 7, 3}}, 4);
        CHECK(s[0] == 125 && s[1] == 75 && s[2] == 50 && s[3] == 0);

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev || ![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
            printf("no stage boundary timestamps: device part skipped\n");
            return 0;
        }
        setenv("PS4_GNM_ENCODER_TIMES", "1", 1);
        NSError* e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void k(device uint* d [[buffer(0)]], uint i [[thread_position_in_grid]]) {"
            " uint x = i; for (int n = 0; n < 4096; ++n) x = x * 1664525u + 1013904223u; d[i] = x; }" options:nil error:&e];
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&e];
        CHECK(pso);
        id<MTLBuffer> buf = [dev newBufferWithLength:4 << 18 options:MTLResourceStorageModeShared];
        auto t = EncoderTimes::Make(dev);
        CHECK(t);
        auto times = t->Begin();
        id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
        MTLComputePassDescriptor* d = [MTLComputePassDescriptor computePassDescriptor];
        EncoderTimes::Attach(*times, d);
        times->labels.back() = "busy kernel";
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoderWithDescriptor:d];
        [enc setComputePipelineState:pso];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(1 << 18, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
        t->Finish(times);
        const double ns = t->TotalNs(), gpu = (cb.GPUEndTime - cb.GPUStartTime) * 1e9;
        fprintf(stderr, "encoder %.0f ns, command buffer %.0f ns\n", ns, gpu);
        CHECK(ns > 0.3 * gpu && ns <= 1.5 * gpu); // timestamps are nanoseconds
        t->Print(1);
        CHECK(t->TotalNs() == 0);
    }
    return 0;
}
