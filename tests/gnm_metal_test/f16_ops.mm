// SPDX-License-Identifier: GPL-2.0-or-later
// The Neo F16 instructions: V_MAD_F16, a 16-bit literal, the one-operand ones (VOP1 84 and up) and
// the SDWA word selects of their operands and results, which F16 code uses to keep two values in a
// register. Wipeout Omega Collection's shaders on PS4 Pro. Run by TestGcnF16 (pkg/runtime).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "gcn_recompiler.h"
#include "ps4_gnm_loop_budget.h"

static uint32_t kCode[] = {
    0x7E040D00u,              // v_cvt_f32_u32 v2, v0 (the lane)
    0x7E041502u,              // v_cvt_f16_f32 v2, v2
    0xD2830002u, 0x03C1E102u, // v_mad_f16 v2, v2, 0.5, 0.5
    0x6A0404FFu, 0x00003E00u, // v_mul_f16 v2, 1.5 (literal), v2
    0x7E0602FFu, 0x12340000u, // v_mov_b32 v3, 0x12340000
    0, 0x00041502u,           // v_<op>_f16 v3 (word 1, preserve), v2 (word 0), set by main
    0x6A0606F9u, 0x05051403u, // v_mul_f16 v3 (word 0, preserve), v3 (word 1), v3 (word 1)
    0x34020082u,              // v_lshlrev_b32 v1, 2, v0
    0xE0701000u, 0x80000301u, // buffer_store_dword v3, v1, s[0:3], 0 offen
    0xBF810000u,              // s_endpgm
};

static bool Near(float got, float want) {
    return isnan(want) ? isnan(got) : got == want || fabsf(got - want) <= fabsf(want) * 0.004f + 1e-3f;
}

// The instruction under test (two words, four with `low`) replaces the one-operand one. It leaves f(x) in the high half of v3
// and the program squares it into the low half, or (`low`) it leaves f(x) in the low half.
static int Run(uint32_t op, const uint32_t* words, float (*f)(float), bool low) {
    uint32_t code[sizeof(kCode) / 4];
    memcpy(code, kCode, sizeof(kCode));
    const size_t code_bytes = sizeof(kCode);
    code[8] = words[0];
    code[9] = words[1];
    for (int i = 2; low && i < 4; ++i) code[8 + i] = words[i] ? words[i] : 0xBF800000u; // s_nop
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
        const __fp16* r = (const __fp16*)out.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            const float x = (i * 0.5f + 0.5f) * 1.5f, want = f(x);
            if (low) {
                if (Near(r[2 * i], want)) continue;
                fprintf(stderr, "FAIL: op %u of %g: %g (want %g)\n", op, x, r[2 * i], want);
                return 1;
            }
            if (!Near(r[2 * i + 1], want) || !Near(r[2 * i], (float)(__fp16)(want * want))) {
                fprintf(stderr, "FAIL: op %u of %g: %g (want %g), its square %g\n", op, x, r[2 * i + 1], want, r[2 * i]);
                return 1;
            }
        }
        gcn_shader_destroy(sh);
    }
    return 0;
}

int main() {
    static const struct {
        uint32_t op;
        float (*f)(float);
    } ops[] = {
        {84, [](float x) { return 1.0f / x; }}, {85, sqrtf},
        {86, [](float x) { return 1.0f / sqrtf(x); }},
        {87, log2f},  {88, [](float x) { return (float)(__fp16)exp2f(x); }},
        {91, floorf}, {92, ceilf}, {93, truncf}, {94, rintf},
        {95, [](float x) { return x - floorf(x); }},
        {96, [](float x) { return sinf(x * 2.0f * (float)M_PI); }},
        {97, [](float x) { return cosf(x * 2.0f * (float)M_PI); }},
    };
    for (const auto& o : ops)
    {
        const uint32_t words[2] = {0x7E0600F9u | o.op << 9, 0x00041502u};
        if (Run(o.op, words, o.f, false)) return 1;
    }
    // v_mov_b32 v3 (word 1, preserve), v2: bits, not a float to convert
    static const uint32_t mov[2] = {0x7E0602F9u, 0x00061502u};
    if (Run(1, mov, [](float x) { return x; }, false)) return 1;
    static const struct {
        uint32_t words[4]; // the last two: s_nop if 0
        float (*f)(float);
    } low[] = {
        {{0x6E060502u, 0x00003800u}, [](float x) { return x * 0.5f + x; }},       // v_madmk_f16 v3, v2, 0.5, v2
        {{0x70060502u, 0x00003C00u}, [](float x) { return (float)(__fp16)(x * x + 1.0f); }}, // v_madak_f16
        {{0x7E060302u, 0x6C0604F0u}, [](float x) { return 0.5f * x + x; }},       // v_mov v3, v2; v_mac_f16 v3, 0.5, v2
        {{0x7D9604F6u, 0x00060480u}, [](float x) { return x >= 4.0f ? x : 0.0f; }}, // v_cmp_le_f16 4.0, v2; v_cndmask
        // v_cmp_le_f16 s[4:5], 4.0, v2 (SDWA with a mask destination); v_cndmask_b32_e64 v3, 0, v2, s[4:5]
        {{0x7D9604F9u, 0x068684F6u, 0xD2000003u, 0x00120480u}, [](float x) { return x >= 4.0f ? x : 0.0f; }},
        {{0xCC21C003u, 0x0A01E502u}, [](float x) { return x < 1.0f ? x : 1.0f; }}, // v_mad_mixlo_f16 v3, v2, 1.0, 0 clamp
        {{0x7E0602FAu, 0xFF005502u}, // v_mov_b32 v3, v2 with DPP quad_perm [1,1,1,1]: lane 1 of the quad
         [](float x) {
             const uint32_t lane = ((uint32_t)roundf((x / 1.5f - 0.5f) * 2.0f) & ~3u) | 1u;
             return (lane * 0.5f + 0.5f) * 1.5f;
         }},
    };
    for (uint32_t i = 0; i < sizeof(low) / sizeof(low[0]); ++i)
        if (Run(i, low[i].words, low[i].f, true)) return 1;
    puts("F16 instructions: PASSED");
    return 0;
}
