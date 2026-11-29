// SPDX-License-Identifier: GPL-2.0-or-later
// A wave64 compute shader with GCN's waterfall loop (s_ff1_i32_b64 over a mask of the lanes
// left, v_readlane, v_cmp, s_andn2) must end and give every lane its own value, also with more
// than two different values in the wave: lanes that are done stop updating their copy of the
// mask, so the lane to read has to come from one still in the loop. The instruction words are
// those of a Hogwarts Legacy light culling shader. Run twice: with all values in each 32-lane
// half, and with different values per half (lane indices of 32 and above are then read). The
// loop budget keeps a failure from hanging the GPU. Run by TestGcnWaveWaterfall (pkg/runtime).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <string.h>

#include "gcn_recompiler.h"
#include "ps4_gnm_loop_budget.h"

static uint32_t kCode[] = { // word 0 is set per run
    0,                        // v66 = the lane's value, set by main
    0x7E060280u,              // v_mov_b32 v3, 0
    0xBEBA047Eu,              // s_mov_b64 s[58:59], exec
    0xBE8C143Au,              // loop: s_ff1_i32_b64 s12, s[58:59]
    0x02D41942u,              // v_readlane_b32 vcc_lo, v66, s12
    0xD184003Cu, 0x0002846Au, // v_cmp_eq_u32 s[60:61], vcc_lo, v66
    0xBEBE243Cu,              // s_and_saveexec_b64 s[62:63], s[60:61]
    0xBF880001u,              // s_cbranch_execz +1
    0x7E06026Au,              // v_mov_b32 v3, vcc_lo
    0x8ABA3C3Au,              // s_andn2_b64 s[58:59], s[58:59], s[60:61]
    0x87BA3A3Au,              // s_and_b64 s[58:59], s[58:59], s[58:59]
    0xBEFE043Eu,              // s_mov_b64 exec, s[62:63]
    0xBF85FFF5u,              // s_cbranch_scc1 loop
    0x34020082u,              // v_lshlrev_b32 v1, 2, v0
    0xE0701000u, 0x80000301u, // buffer_store_dword v3, v1, s[0:3], 0 offen
    0xBF810000u,              // s_endpgm
};

// A loop the lanes leave in different iterations: v2 + 1 of them, counted in v60. v_readfirstlane
// of the counter inside the loop is the same in every lane still in it.
static uint32_t kCounterInLoop[] = {
    0x36040083u, // v_and_b32 v2, 3, v0
    0x3A040483u, // v_xor_b32 v2, 3, v2
    0x7E780280u, // v_mov_b32 v60, 0
    0x7E060280u, // v_mov_b32 v3, 0
    0xBEBA047Eu, // s_mov_b64 s[58:59], exec
    0x7E18053Cu, // loop: v_readfirstlane_b32 s12, v60
    0x4A06060Cu, // v_add_i32 v3, vcc, s12, v3
    0x4A787881u, // v_add_i32 v60, vcc, 1, v60
    0x7D86053Cu, // v_cmp_le_u32 vcc, v60, v2
    0x87FE6A7Eu, // s_and_b64 exec, exec, vcc
    0xBF89FFFAu, // s_cbranch_execnz loop
    0xBEFE043Au, // s_mov_b64 exec, s[58:59]
    0x34020082u, // v_lshlrev_b32 v1, 2, v0
    0xE0701000u, 0x80000301u, // buffer_store_dword v3, v1, s[0:3], 0 offen
    0xBF810000u, // s_endpgm
};

// The same loop, the counter read after it: the first lane's, whatever the lane's own is.
static uint32_t kCounterAfterLoop[] = {
    0x36040083u, 0x3A040483u, 0x7E780280u, 0xBEBA047Eu,
    0x4A787881u, // loop: v_add_i32 v60, vcc, 1, v60
    0x7D86053Cu, // v_cmp_le_u32 vcc, v60, v2
    0x87FE6A7Eu, // s_and_b64 exec, exec, vcc
    0xBF89FFFCu, // s_cbranch_execnz loop
    0xBEFE043Au, // s_mov_b64 exec, s[58:59]
    0x7E18053Cu, // v_readfirstlane_b32 s12, v60
    0x7E06020Cu, // v_mov_b32 v3, s12
    0x34020082u, 0xE0701000u, 0x80000301u, 0xBF810000u,
};

// The counter steps by a different amount in the two halves of the wave: not the same in every lane.
static uint32_t kLaneCounter[] = {
    0x2C140085u, // v_lshrrev_b32 v10, 5, v0
    0x4A141481u, // v_add_i32 v10, vcc, 1, v10
    0x7E040283u, // v_mov_b32 v2, 3
    0x7E780280u, 0x7E060280u, 0xBEBA047Eu,
    0x7E18053Cu, // loop: v_readfirstlane_b32 s12, v60
    0x4A06060Cu, // v_add_i32 v3, vcc, s12, v3
    0x4A78790Au, // v_add_i32 v60, vcc, v10, v60
    0x7D86053Cu, // v_cmp_le_u32 vcc, v60, v2
    0x87FE6A7Eu, 0xBF89FFFAu, 0xBEFE043Au, 0x34020082u, 0xE0701000u, 0x80000301u, 0xBF810000u,
};

// want_barriers: whether the translation exchanges values between the halves of the wave (-1: either)
static int Run(uint32_t* code, size_t code_bytes, uint32_t first, uint32_t (*want)(uint32_t), const char* what,
               int want_barriers = -1) {
    code[0] = first;
    @autoreleasepool {
        gcn_runtime_info rt;
        gcn_compile_desc d;
        gcn_shader* sh = NULL;
        char err[256];
        memset(&rt, 0, sizeof(rt));
        memset(&d, 0, sizeof(d));
        rt.hw_stage = GCN_HW_CS;
        rt.sw_stage = GCN_SW_COMPUTE;
        rt.num_allocated_vgprs = 68;
        rt.num_user_data = 4;
        rt.cs.workgroup_size[0] = 64;
        rt.cs.workgroup_size[1] = rt.cs.workgroup_size[2] = 1;
        d.hw_stage = GCN_HW_CS;
        d.sw_stage = GCN_SW_COMPUTE;
        d.code = code;
        d.code_size = (uint32_t)code_bytes;
        d.code_addr = 0x1000;
        d.user_data[0] = 0x600000;
        d.user_data[2] = 4096;
        d.user_data[3] = 4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15);
        d.runtime = &rt;
        d.flags = GCN_COMPILE_EMIT_MSL | GCN_COMPILE_ALLOW_NO_FOOTER;
        if (gcn_compile(&d, &sh, err, sizeof(err)) != GCN_OK || !gcn_shader_msl(sh)) {
            fprintf(stderr, "FAIL: compile: %s\n", sh ? gcn_shader_msl_error(sh) : err);
            return 1;
        }
        if (want_barriers >= 0 && (strstr(gcn_shader_msl(sh), "threadgroup_barrier(") != nullptr) != (want_barriers != 0)) {
            fprintf(stderr, "FAIL: %s: %s\n%s\n", what, want_barriers ? "no exchange" : "exchange", gcn_shader_msl(sh));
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
        memset(out.contents, 0xFF, out.length);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        for (id<MTLBinding> b in refl.bindings) {
            if (b.type == MTLBindingTypeThreadgroupMemory) continue;
            if (b.type != MTLBindingTypeBuffer) continue;
            if ([b.name isEqualToString:@"push_data"]) {
                // no buffer offsets; every buffer is 4096 bytes long
                uint8_t push[1024] = {};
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
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "FAIL: command buffer: %s\n", cb.error.localizedDescription.UTF8String);
            return 1;
        }
        const uint32_t* r = (const uint32_t*)out.contents;
        for (uint32_t i = 0; i < 64; ++i)
            if (r[i] != want(i)) {
                fprintf(stderr, "FAIL: %s: lane %u got %u, want %u (the waterfall did not reach it)\n", what, i, r[i], want(i));
                return 1;
            }
        printf("wave waterfall: %s: every lane got its value\n", what);
        gcn_shader_destroy(sh);
    }
    return 0;
}

int main() {
    // v_and_b32 v66, 7, v0: each half holds all eight values
    if (Run(kCode, sizeof(kCode), 0x36840087u, [](uint32_t i) { return i & 7u; }, "values in both halves")) return 1;
    // v_lshrrev_b32 v66, 3, v0: values 4..7 are in lanes 32-63 only
    if (Run(kCode, sizeof(kCode), 0x2C840083u, [](uint32_t i) { return i >> 3; }, "values per half")) return 1;
    const auto in_loop = [](uint32_t i) { const uint32_t n = (i & 3u) ^ 3u; return n * (n + 1) / 2; };
    if (Run(kCounterInLoop, sizeof(kCounterInLoop), kCounterInLoop[0], in_loop, "counter read in its loop", 0)) return 1;
    if (Run(kCounterAfterLoop, sizeof(kCounterAfterLoop), kCounterAfterLoop[0], [](uint32_t) { return 4u; },
            "counter read after its loop", 1))
        return 1;
    return Run(kLaneCounter, sizeof(kLaneCounter), kLaneCounter[0], [](uint32_t i) { return i < 32 ? 6u : 1u; },
               "counter that differs between lanes", 1);
}
