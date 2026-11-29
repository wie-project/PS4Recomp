// Host test for the shader loop budget (ps4_gnm_loop_budget.h): the rewritten MSL compiles,
// leaves its loops when the budget is used up, logs it, and leaves short loops alone. The loops
// of the test shader also end by themselves, so a broken budget cannot hang the GPU. Run by
// TestMetalShaderLoopBudget (pkg/runtime).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <assert.h>
#include <stdio.h>

#include "ps4_gnm_loop_budget.h"

static const char* kSource = R"(#include <metal_stdlib>
using namespace metal;

kernel void main0(device uint* out [[buffer(0)]], uint3 id [[thread_position_in_threadgroup]])
{
    uint b = 0u;
    while (b < 5u)
    {
        b++;
    }
    uint c = 0u;
    do
    {
        c++;
    } while (c < 7u);
    uint a = 0u;
    for (;;)
    {
        if (a >= 100000u)
        {
            break;
        }
        a++;
    }
    uint e = 0u;
    for (;;)
    {
        e++;
        if (e < 100000u)
        {
            continue;
        }
        break;
    }
    uint d = 0u;
    for (uint i = 0u; i < 3000u; i++)
    {
        threadgroup_barrier(mem_flags::mem_threadgroup);
        d++;
    }
    uint f = 0u;
    for (;;)
    {
        switch (f)
        {
            case 100000u:
            {
                break;
            }
            default:
            {
                f++;
                continue;
            }
        }
        break;
    }
    uint g = 0u;
    for (;;)
    {
        for (uint k = 0u; k < 3u; k++)
        {
            g++;
        }
        break;
    }
    if (id.x == 0u)
    {
        out[0] = a;
        out[1] = b;
        out[2] = c;
        out[3] = d;
        out[4] = e;
        out[5] = f;
        out[6] = g;
    }
}
)";

int main() {
    @autoreleasepool {
        if (@available(macOS 15.0, *)) {
            id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
            assert(dev);
            NSError* e = nil;
            MTLLogStateDescriptor* ld = [MTLLogStateDescriptor new];
            ld.bufferSize = 4096;
            // a virtual GPU has no shader logs: the loops are cut off there all the same
            id<MTLLogState> logs = [dev newLogStateWithDescriptor:ld error:&e];
            if (!logs) printf("no shader log: %s\n", e.localizedDescription.UTF8String);
            const std::string msl = ps4gnm::AddLoopBudget(kSource, 1000u, logs != nil, 0x1234u);
            assert(ps4gnm::AddLoopBudget(kSource, 0u, true, 0) == kSource);

            MTLCompileOptions* opt = [MTLCompileOptions new];
            opt.enableLogging = logs != nil;
            id<MTLLibrary> lib = [dev newLibraryWithSource:@(msl.c_str()) options:opt error:&e];
            if (!lib) fprintf(stderr, "%s\n%s\n", e.localizedDescription.UTF8String, msl.c_str());
            assert(lib);
            id<MTLComputePipelineState> pso =
                [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"main0"] error:&e];
            assert(pso);

            __block int exhausted = 0;
            [logs addLogHandler:^(NSString*, NSString*, MTLLogLevel, NSString* message) {
                if ([message containsString:@"shader loop budget exhausted (msl 0000000000001234 loop 2)"]) exhausted++;
            }];
            MTLCommandQueueDescriptor* qd = [MTLCommandQueueDescriptor new];
            if (logs) qd.logState = logs;
            id<MTLCommandQueue> queue = [dev newCommandQueueWithDescriptor:qd];

            id<MTLBuffer> out = [dev newBufferWithLength:28 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted);

            const uint32_t* r = (const uint32_t*)out.contents;
            printf("loops %u %u %u %u %u %u %u, %d log messages\n", r[0], r[1], r[2], r[3], r[4], r[5], r[6], exhausted);
            assert(r[0] == 988);  // cut off: the budget of 1000 minus the 12 iterations before it
            assert(r[1] == 5);    // short loops run to their end
            assert(r[2] == 7);
            assert(r[4] == 1);    // the budget is spent: one iteration, whose `continue` leaves the loop
            assert(r[5] == 0);    // a loop with a switch is left at its head
            assert(r[6] == 1);    // nested loops too
            assert(r[3] == 1000);  // barrier loops have a budget of their own
            assert(!logs || exhausted > 0);
            puts("[gnm-loop-budget-test] PASSED");
        } else {
            puts("[gnm-loop-budget-test] SKIPPED: needs macOS 15");
        }
    }
    return 0;
}
