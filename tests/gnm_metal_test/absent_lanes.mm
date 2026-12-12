// SPDX-License-Identifier: GPL-2.0-or-later
// A wave has 64 lanes. A compute shader with a workgroup of 32 or 16 leaves the others out of EXEC, and a
// wave-wide minimum, maximum or sum, as the console's compiler writes it, still reads lane 32: there EXEC
// is made all ones and the lanes left out get the neutral value (an infinity, or 0). On Metal they are
// nobody's, and reading one gives 0. gcn_profile::emulate_absent_lanes gives the reads the value the lane
// has. Also after a loop that saves EXEC and restores it. With an argument: what happens without it, as
// information. Run by TestGcnAbsentLanes (pkg/runtime).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <string.h>

#include <vector>

#include "gcn_recompiler.h"
#include "ps4_gnm_loop_budget.h"

enum Kind { kMin, kMax, kSum };

static std::vector<uint32_t> Program(Kind k, bool loop) {
    std::vector<uint32_t> c;
    const auto put = [&](std::initializer_list<uint32_t> w) { c.insert(c.end(), w); };
    put({0x7E280D00u, 0x062828F6u}); // v_cvt_f32_u32 v20, v0; v_add_f32 v20, 4.0, v20
    if (k == kMax) put({0x102828F3u}); // v_mul_f32 v20, -1.0, v20
    if (loop)
        put({0x36040083u, 0x7E780280u, 0xBEBA047Eu,           // v2 = v0 & 3; v60 = 0; s_mov_b64 s[58:59], exec
             0x4A787881u, 0x7D86053Cu, 0x87FE6A7Eu,           // loop: v60 += 1; vcc = v60 <= v2; exec &= vcc
             0xBF89FFFCu, 0xBEFE043Au});                      // s_cbranch_execnz loop; s_mov_b64 exec, s[58:59]
    const uint32_t op = k == kMin ? 15u : k == kMax ? 16u : 3u;
    put({0xBEEA287Eu,                                                            // s_orn2_saveexec_b64 vcc, exec
         0x7E0A02FFu, k == kMin ? 0x7F800000u : k == kMax ? 0xFF800000u : 0u,    // v_mov_b32 v5, the neutral value
         0x000A2905u});                                                          // v_cndmask_b32 v5, v5, v20, vcc
    for (uint32_t x : {0x40u, 0x20u, 0x10u, 0x08u, 0x04u})
        put({0xD8D4001Fu | x << 8, 0x06000005u, op << 25 | 0x000A0D05u}); // ds_swizzle_b32 v6, v5; v5 = op v5, v6
    put({0x02090105u, 0x020B4105u, 0xBEFE046Au,               // s4 = v5 of lane 0; s5 = v5 of lane 32; exec = vcc
         0x7E280204u, op << 25 | 0x00282805u});               // v20 = s4; v20 = op s5, v20
    put({0x34020082u, 0xE0701000u, 0x80001401u, 0xBF810000u}); // v1 = v0 << 2; buffer_store_dword v20, v1
    return c;
}

static int Run(Kind k, bool loop, uint32_t threads, float want, bool off) {
    std::vector<uint32_t> code = Program(k, loop);
    char what[96];
    snprintf(what, sizeof(what), "%s of %u lanes%s", k == kMin ? "minimum" : k == kMax ? "maximum" : "sum", threads,
             loop ? " after a loop" : "");
    @autoreleasepool {
        gcn_runtime_info rt;
        gcn_compile_desc d;
        gcn_profile p;
        gcn_shader* sh = NULL;
        char err[256];
        memset(&rt, 0, sizeof(rt));
        memset(&d, 0, sizeof(d));
        gcn_profile_default_metal(&p);
        p.emulate_absent_lanes = !off;
        rt.hw_stage = GCN_HW_CS;
        rt.sw_stage = GCN_SW_COMPUTE;
        rt.num_allocated_vgprs = 68;
        rt.num_user_data = 4;
        rt.cs.workgroup_size[0] = threads;
        rt.cs.workgroup_size[1] = rt.cs.workgroup_size[2] = 1;
        d.hw_stage = GCN_HW_CS;
        d.sw_stage = GCN_SW_COMPUTE;
        d.code = code.data();
        d.code_size = (uint32_t)(code.size() * 4);
        d.code_addr = 0x1000;
        d.user_data[0] = 0x600000;
        d.user_data[2] = 4096;
        d.user_data[3] = 4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15);
        d.runtime = &rt;
        d.profile = &p;
        d.flags = GCN_COMPILE_EMIT_MSL | GCN_COMPILE_ALLOW_NO_FOOTER;
        if (gcn_compile(&d, &sh, err, sizeof(err)) != GCN_OK || !gcn_shader_msl(sh)) {
            fprintf(stderr, "FAIL: compile: %s\n", sh ? gcn_shader_msl_error(sh) : err);
            return 1;
        }
        const std::string msl = ps4gnm::AddLoopBudget(gcn_shader_msl(sh), 1000u, false, 0);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError* e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(msl.c_str()) options:nil error:&e];
        if (!lib) {
            fprintf(stderr, "FAIL: msl: %s\n%s\n", e.localizedDescription.UTF8String, msl.c_str());
            return 1;
        }
        MTLComputePipelineReflection* refl = nil;
        id<MTLComputePipelineState> pso =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"main0"]
                                             options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                          reflection:&refl
                                               error:&e];
        if (!pso) {
            fprintf(stderr, "FAIL: pipeline: %s\n", e.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLBuffer> out = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        memset(out.contents, 0x55, 4096);
        id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        for (id<MTLBinding> b in refl.bindings) {
            if (b.type != MTLBindingTypeBuffer) continue;
            if ([b.name isEqualToString:@"push_data"]) {
                uint8_t push[4096] = {};
                MTLStructMember* sizes = [((id<MTLBufferBinding>)b).bufferStructType memberByName:@"buf_sizes"];
                for (NSUInteger i = 0; sizes && i < sizes.arrayType.arrayLength; ++i) {
                    const uint32_t n = 4096;
                    memcpy(push + sizes.offset + 4 * i, &n, 4);
                }
                [enc setBytes:push length:((id<MTLBufferBinding>)b).bufferDataSize atIndex:b.index];
            } else {
                [enc setBuffer:out offset:0 atIndex:b.index];
            }
        }
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "FAIL: command buffer: %s\n", cb.error.localizedDescription.UTF8String);
            return 1;
        }
        const float* r = (const float*)out.contents;
        if (off) {
            printf("absent lanes: without it, %s: %g (the console: %g)\n", what, r[0], want);
            gcn_shader_destroy(sh);
            return 0;
        }
        for (uint32_t i = 0; i < threads; ++i)
            if (r[i] != want) {
                fprintf(stderr, "FAIL: %s: lane %u got %g, want %g\n%s\n", what, i, r[i], want, msl.c_str());
                return 1;
            }
        printf("absent lanes: %s: %g\n", what, want);
        gcn_shader_destroy(sh);
    }
    return 0;
}

int main(int argc, char**) {
    const bool off = argc > 1;
    int bad = 0;
    for (const uint32_t n : {32u, 16u})
        for (const bool loop : {false, true}) {
            bad |= Run(kMin, loop, n, 4.f, off);
            bad |= Run(kMax, loop, n, -4.f, off);
            bad |= Run(kSum, loop, n, float(n * (n - 1) / 2 + 4 * n), off);
        }
    bad |= Run(kMin, false, 64, 4.f, off); // every lane is there
    bad |= Run(kSum, true, 64, 64 * 63 / 2 + 256, off);
    return bad;
}
