// SPDX-License-Identifier: GPL-2.0-or-later
// PS4_GNM_MATH=relaxed (ps4_gnm_shader_math.h, ps4_gnm_compile_options.h): a marked text compiles with relaxed maths, is
// another entry of the library store than the strict one, and its tests for NaN still find exactly the NaNs.
//   clang++ -std=c++17 -fobjc-arc -I pkg/runtime/modules/libSceGnmDriver tests/gnm_metal_test/shader_math.mm
//     pkg/runtime/modules/libSceGnmDriver/ps4_gnm_library_store.mm -framework Metal -framework Foundation -lcompression
// (tools/shader_math_gpu.sh builds it).
#import <Metal/Metal.h>

#include <math.h>
#include <stdio.h>

#include <string>

#include "ps4_gnm_compile_options.h"
#include "ps4_gnm_library_store.h"

static void Check(bool ok, const char* what) {
    if (ok) return;
    fprintf(stderr, "FAIL: %s\n", what);
    exit(1);
}

// 0 each test's answer, 1 a clamp as the translator writes it
static const char* kText = R"(#include <metal_stdlib>
#include <simd/simd.h>

using namespace metal;

kernel void main0(device const float* in [[buffer(0)]], device uint* out [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    float _1 = in[i];
    uint _2 = as_type<uint>(_1);
    float _3 = fast::clamp((((_2 & 2139095040u) == 2139095040u) && ((_2 & 8388607u) != 0u)) ? 0.0 : _1, 0.0, 1.0);
    out[i * 4u] = (isnan(_1) ? 1u : 0u) | (any(isnan(float2(1.0, _1))) ? 2u : 0u) | (isinf(_1) ? 4u : 0u) | (isnan(0.0 / _1) ? 8u : 0u);
    out[i * 4u + 1u] = as_type<uint>(_3);
    out[i * 4u + 2u] = as_type<uint>(_1 + 0.0);
    out[i * 4u + 3u] = as_type<uint>(1.0 / _1);
}
)";

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        const std::string strict = kText, relaxed = ps4gnm::RelaxedMath(strict, false);
        Check(relaxed != strict && ps4gnm::HasRelaxedMath(relaxed.c_str()), "the text is marked");
        MTLCompileOptions *os = ps4gnm::ShaderCompileOptions(strict.c_str()), *orx = ps4gnm::ShaderCompileOptions(relaxed.c_str());
        if (@available(macOS 15.0, *)) {
            Check(os.mathMode == MTLMathModeSafe && orx.mathMode == MTLMathModeRelaxed, "the maths of each");
            Check(os.mathFloatingPointFunctions == MTLMathFloatingPointFunctionsPrecise &&
                      orx.mathFloatingPointFunctions == MTLMathFloatingPointFunctionsFast,
                  "and the functions");
        } else {
            printf("SKIP shader math: macOS 15 or later\n");
            return 0;
        }
        Check(ps4gnm_lib_store::OptionsTag(ps4gnm::ShaderCompileOptions()) == ps4gnm_lib_store::OptionsTag(os),
              "the store's configuration is the strict one's");
        namespace ls = ps4gnm_lib_store;
        Check(!(ls::MakeKey(strict.data(), strict.size()) == ls::MakeKey(relaxed.data(), relaxed.size())) &&
                  !(ls::Canonical(strict.data(), strict.size()) == ls::Canonical(relaxed.data(), relaxed.size())),
              "the two texts never share an entry");
        const uint32_t bits[] = {0x7fc00000u, 0xffc00000u, 0x7f800001u, 0x7fffffffu, 0x7f800000u, 0xff800000u, 0u,          0x80000000u,
                                 0x3f800000u, 0xbf800000u, 0x3f000000u, 0x7f7fffffu, 0x00800000u, 0x40490fdbu, 0x3eaaaaabu, 0xc2c80000u};
        const uint32_t n = sizeof(bits) / 4;
        id<MTLBuffer> in = [dev newBufferWithBytes:bits length:sizeof(bits) options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        uint32_t got[2][n * 4];
        for (int k = 0; k < 2; ++k) {
            NSError* e = nil;
            id<MTLLibrary> l = [dev newLibraryWithSource:@((k ? relaxed : strict).c_str()) options:k ? orx : os error:&e];
            if (!l) fprintf(stderr, "%s\n", e.localizedDescription.UTF8String);
            Check(l != nil, "it compiles");
            id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"main0"] error:&e];
            id<MTLBuffer> out = [dev newBufferWithLength:sizeof(got[0]) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setComputePipelineState:p];
            [c setBuffer:in offset:0 atIndex:0];
            [c setBuffer:out offset:0 atIndex:1];
            [c dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(n, 1, 1)];
            [c endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            memcpy(got[k], out.contents, sizeof(got[k]));
        }
        for (uint32_t i = 0; i < n; ++i) {
            float x;
            memcpy(&x, &bits[i], 4);
            const uint32_t want = (isnan(x) ? 3u : 0u) | (isinf(x) ? 4u : 0u) | (isnan(0.0f / x) ? 8u : 0u);
            for (int k = 0; k < 2; ++k)
                if (got[k][i * 4] != want) {
                    fprintf(stderr, "input %08x, %s: the tests say %u, expected %u\n", bits[i], k ? "relaxed" : "strict", got[k][i * 4], want);
                    Check(false, "NaNs and infinities are told apart");
                }
            Check(got[0][i * 4 + 1] == got[1][i * 4 + 1], "the translator's clamp gives the same");
        }
        printf("PASS shader math (GPU): %u inputs\n", n);
    }
}
