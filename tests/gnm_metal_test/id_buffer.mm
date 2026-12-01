// SPDX-License-Identifier: GPL-2.0-or-later
// The Neo ID buffer: PA_CL_OBJPRIM_ID_CNTL makes the hardware write the object ID (register 0xC248) plus the primitive's
// number into MRT7, without an export of the pixel shader. Wipeout Omega Collection's checkerboard
// resolve tells edges by it. Run by TestMetalIdBuffer (pkg/runtime).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <string.h>

#include "gcn_recompiler.h"
#include "ps4_gnm_push_data.h"

static int Fail(const char* what, const char* why) {
    fprintf(stderr, "FAIL: %s: %s\n", what, why ? why : "");
    return 1;
}

static bool FromRegs(uint32_t objprim, uint32_t info) {
    static uint32_t regs[0x10000];
    memset(regs, 0, sizeof(regs));
    regs[0xA20D] = objprim;
    regs[0xA08E] = 0xF0000000; // CB_TARGET_MASK
    regs[0xA202] = 0x00CC0010; // CB_COLOR_CONTROL: normal
    regs[0xA318 + 15 * 7] = 0x1000; // CB_COLOR7_BASE
    regs[0xA31C + 15 * 7] = info;
    gcn_runtime_info rt;
    return gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_PS, GCN_SW_FRAGMENT, NULL, &rt) && rt.fs.obj_prim_id;
}

int main() {
    if (!FromRegs(2, 0x80050410)) return Fail("registers", "not seen as an ID buffer");
    if (FromRegs(0, 0x80050410)) return Fail("registers", "an ID buffer without PA_CL_OBJPRIM_ID_CNTL");
    if (FromRegs(2, 0x80042714)) return Fail("registers", "an ID buffer of another format");

    static const uint32_t code[] = {0xF8001890u, 0x00000000u, 0xBF810000u}; // exp null done vm; s_endpgm
    gcn_runtime_info rt;
    memset(&rt, 0, sizeof(rt));
    rt.hw_stage = GCN_HW_PS;
    rt.sw_stage = GCN_SW_FRAGMENT;
    rt.num_allocated_vgprs = 4;
    rt.fs.num_samples = 1;
    rt.fs.obj_prim_id = true;
    gcn_compile_desc d;
    memset(&d, 0, sizeof(d));
    d.hw_stage = rt.hw_stage;
    d.sw_stage = rt.sw_stage;
    d.code = code;
    d.code_size = sizeof(code);
    d.code_addr = 0x1000;
    d.runtime = &rt;
    d.flags = GCN_COMPILE_EMIT_MSL | GCN_COMPILE_ALLOW_NO_FOOTER;
    gcn_shader* sh = NULL;
    char err[256] = "";
    if (gcn_compile(&d, &sh, err, sizeof(err)) != GCN_OK || !gcn_shader_msl(sh)) return Fail("compile", err);
    gcn_shader_info info;
    gcn_shader_get_info(sh, &info);
    if (!(info.mrt_mask & 0x80)) return Fail("mrt_mask", "MRT7 is missing");

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    NSError* e = nil;
    id<MTLLibrary> ps = [dev newLibraryWithSource:@(gcn_shader_msl(sh)) options:nil error:&e];
    if (!ps) return Fail("MSL", e.localizedDescription.UTF8String);
    id<MTLLibrary> vs = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;"
        "vertex float4 v(uint i [[vertex_id]]) { float2 p = float2(i == 1 || i == 3 || i == 4, i == 2 || i == 4 || i == 5);"
        "return float4(p * 2 - 1, 0, 1); }" options:nil error:&e];
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [vs newFunctionWithName:@"v"];
    pd.fragmentFunction = [ps newFunctionWithName:@"main0"];
    pd.colorAttachments[7].pixelFormat = MTLPixelFormatR32Uint;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!pso) return Fail("pipeline", e.localizedDescription.UTF8String);
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[7].texture = t;
    rp.colorAttachments[7].loadAction = MTLLoadActionClear;
    rp.colorAttachments[7].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    gcn_push_data push = {};
    push.object_id = 0x80050000u; // the top bit is not part of the ID
    const ps4gnm_push::Padded padded(push);
    if (info.msl_push_constant_buffer < 0) return Fail("push constants", "not bound");
    [enc setFragmentBytes:padded.bytes length:sizeof(padded.bytes) atIndex:info.msl_push_constant_buffer];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    uint32_t px[8][8];
    [t getBytes:px bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    if (px[7][0] != 0x50000u || px[0][7] != 0x50001u) {
        fprintf(stderr, "FAIL: IDs %08x %08x\n", px[7][0], px[0][7]);
        return 1;
    }
    puts("ID buffer: PASSED");
    return 0;
}
