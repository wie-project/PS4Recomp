// SPDX-License-Identifier: GPL-2.0-or-later
// A guest vertex shader that exports a cull distance: Metal has none, so it is expressed as a
// clip distance. A triangle is gone only when all three vertices are negative; with one or two
// negative vertices every pixel stays. Run by TestGcnCullDistance (pkg/runtime).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <string.h>

#include "gcn_recompiler.h"

static const uint32_t kCode[] = {
    0x7E0802FFu, 0x40400000u, // v_mov_b32 v4, 3.0
    0x7D840081u,              // v_cmp_eq_u32 vcc, 1, v0
    0x000208F3u,              // v_cndmask_b32 v1, -1.0, v4       x
    0x7D840082u,              // v_cmp_eq_u32 vcc, 2, v0
    0x000408F3u,              // v_cndmask_b32 v2, -1.0, v4       y
    0x7D880000u,              // v_cmp_gt_u32 vcc, s0, v0         vertex index < s0
    0x7E0C02F3u,              // v_mov_b32 v6, -1.0
    0x00060CF2u,              // v_cndmask_b32 v3, 1.0, v6        cull distance
    0x7E0E0280u,              // v_mov_b32 v7, 0
    0x7E1002F2u,              // v_mov_b32 v8, 1.0
    0xF80000CFu, 0x08070201u, // exp pos0, v1, v2, v7, v8
    0xF80008D3u, 0x00000803u, // exp pos1, v3, v8 done  second component: clip distance 1.0
    0xBF810000u,              // s_endpgm
};

static const char* kFragment =
    "#include <metal_stdlib>\nfragment float4 fs() { return float4(1.0); }\n";

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        for (uint32_t run = 0; run < 8; ++run) {
            const uint32_t negative = run % 4;
            gcn_runtime_info rt;
            gcn_compile_desc d;
            gcn_shader* sh = NULL;
            char err[256] = "";
            memset(&rt, 0, sizeof(rt));
            memset(&d, 0, sizeof(d));
            rt.hw_stage = GCN_HW_VS;
            rt.sw_stage = GCN_SW_VERTEX;
            rt.num_allocated_vgprs = 12;
            rt.num_user_data = 1;
            rt.vs.num_outputs = 1;
            rt.vs.outputs[0][0] = GCN_OUT_CULL_DIST0;
            // runs 4..7 also export a clip distance, which must keep its slot
            rt.vs.outputs[0][1] = run < 4 ? GCN_OUT_NONE : GCN_OUT_CLIP_DIST0;
            d.hw_stage = GCN_HW_VS;
            d.sw_stage = GCN_SW_VERTEX;
            d.code = kCode;
            d.code_size = sizeof(kCode);
            d.code_addr = 0x1000;
            d.user_data[0] = negative;
            d.runtime = &rt;
            d.flags = GCN_COMPILE_EMIT_MSL | GCN_COMPILE_ALLOW_NO_FOOTER;
            if (gcn_compile(&d, &sh, err, sizeof(err)) != GCN_OK || !gcn_shader_msl(sh)) {
                fprintf(stderr, "FAIL: compile: %s\n", sh ? gcn_shader_msl_error(sh) : err);
                return 1;
            }
            NSError* e = nil;
            id<MTLLibrary> vlib = [dev newLibraryWithSource:@(gcn_shader_msl(sh)) options:nil error:&e];
            if (!vlib) {
                fprintf(stderr, "FAIL: vertex msl: %s\n%s\n", e.localizedDescription.UTF8String, gcn_shader_msl(sh));
                return 1;
            }
            id<MTLLibrary> flib = [dev newLibraryWithSource:@(kFragment) options:nil error:&e];
            MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [vlib newFunctionWithName:@"main0"];
            pd.fragmentFunction = [flib newFunctionWithName:@"fs"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
            MTLRenderPipelineReflection* refl = nil;
            id<MTLRenderPipelineState> pso =
                [dev newRenderPipelineStateWithDescriptor:pd
                                                  options:MTLPipelineOptionBindingInfo
                                               reflection:&refl
                                                    error:&e];
            if (!pso) {
                fprintf(stderr, "FAIL: pipeline: %s\n", e.localizedDescription.UTF8String);
                return 1;
            }
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                          width:16
                                                                                         height:16
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> target = [dev newTextureWithDescriptor:td];
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            // push data zero; the flattened user data starts with s0
            static const uint8_t zeros[1024] = {};
            id<MTLBuffer> push = [dev newBufferWithBytes:zeros length:sizeof(zeros) options:0];
            id<MTLBuffer> user = [dev newBufferWithBytes:zeros length:sizeof(zeros) options:0];
            memcpy(user.contents, &negative, sizeof(negative));
            for (id<MTLBinding> b in refl.vertexBindings)
                if (b.type == MTLBindingTypeBuffer)
                    [enc setVertexBuffer:[b.name isEqualToString:@"srt_flatbuf"] ? user : push offset:0 atIndex:b.index];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            uint8_t pixels[256];
            [target getBytes:pixels bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
            int covered = 0;
            for (int i = 0; i < 256; ++i) covered += pixels[i] != 0;
            const int want = negative == 3 ? 0 : 256;
            if (covered != want) {
                fprintf(stderr, "FAIL: %u negative vertices: %d pixels, want %d\n", negative, covered, want);
                return 1;
            }
            printf("cull distance: %u negative vertices: %d pixels\n", negative, covered);
            gcn_shader_destroy(sh);
        }
    }
    return 0;
}
