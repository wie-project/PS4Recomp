// SPDX-License-Identifier: GPL-2.0-or-later
// The write-back of a multisampled stand-in and the copies of 2x depth and color take each pixel's
// samples in the order of the guest's 2x2 pattern.
// PS4 Pro checkerboard rendering swaps the samples in every other row: with the first pixel's sample 0
// everywhere, Wipeout Omega Collection's picture jumped sideways every frame.
#include "ps4_gnm_resources.h"
#include "ps4_gnm_util_passes.h"
#include "ps4_hitch.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern "C" int32_t sceKernelIsNeoMode(void) { return 1; }
extern "C" void ps4_gnm_hitch_note_upload(double) {}
extern "C" uint64_t ps4_hitch_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
extern "C" void ps4_hitch_add_ns(int, uint64_t) {}
extern "C" uint64_t ps4_hitch_take_ns(int) { return 0; }

static void Check(bool condition, const char* name) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", name);
        exit(1);
    }
}

int main() {
    uint32_t order = 99;
    const uint32_t same[4] = {0x0c04, 0x0c04, 0x0c04, 0x0c04}, rows[4] = {0x0c04, 0x0c04, 0x040c, 0x040c};
    Check(ps4gnm::SampleOrderOfQuad(same, 2, &order) && order == 0, "one pattern");
    const uint32_t foreign[4] = {0x0c04, 0x0c05, 0x040c, 0x040c};
    Check(!ps4gnm::SampleOrderOfQuad(foreign, 2, &order) && order == 0x05050000, "a sample the first pixel does not have");
    Check(ps4gnm::SampleOrderOfQuad(rows, 2, &order) && order == 0x05050000, "swapped rows");

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    ps4gnm::GnmUtil util;
    std::string why;
    Check(ps4gnm::MakeGnmUtil(dev, &util, &why), why.c_str());
    NSError* err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;"
        "struct Out { float4 c [[color(0)]]; float d [[depth(any)]]; };"
        "fragment Out sample_fs(uint s [[sample_id]]) { return {float4(s), float(s)}; }" options:nil error:&err];
    Check(lib != nil, "library");
    id<MTLTexture> (^texture)(MTLPixelFormat, NSUInteger) = ^(MTLPixelFormat f, NSUInteger samples) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:8 height:8 mipmapped:NO];
        d.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        d.sampleCount = samples;
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        d.storageMode = samples > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
        return [dev newTextureWithDescriptor:d];
    };
    id<MTLTexture> color = texture(MTLPixelFormatR32Float, 2), depth = texture(MTLPixelFormatDepth32Float, 2);
    id<MTLTexture> copy = texture(MTLPixelFormatR32Float, 2), depth1 = texture(MTLPixelFormatDepth32Float, 1);
    id<MTLTexture> resolved = texture(MTLPixelFormatR32Float, 1), companion = texture(MTLPixelFormatR32Float, 1);
    id<MTLTexture> ordered = texture(MTLPixelFormatR32Float, 2), ordered1 = texture(MTLPixelFormatR32Float, 1);
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    void (^pass)(id<MTLFunction>, id<MTLTexture>, id<MTLTexture>, id<MTLTexture>) =
        ^(id<MTLFunction> fs, id<MTLTexture> c, id<MTLTexture> z, id<MTLTexture> src) {
            MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [util.lib newFunctionWithName:@"present_vs"];
            pd.fragmentFunction = fs;
            pd.colorAttachments[0].pixelFormat = c ? c.pixelFormat : MTLPixelFormatInvalid;
            pd.depthAttachmentPixelFormat = z ? z.pixelFormat : MTLPixelFormatInvalid;
            pd.rasterSampleCount = (c ?: z).sampleCount;
            id<MTLRenderPipelineState> pso = fs ? [dev newRenderPipelineStateWithDescriptor:pd error:nil] : nil;
            Check(pso != nil, "pipeline");
            MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionAlways;
            dd.depthWriteEnabled = z != nil;
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = c;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.depthAttachment.texture = z;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dd]];
            if (src) [enc setFragmentTexture:src atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        };
    id<MTLFunction> (^util_fs)(const char*, uint32_t) = ^(const char* name, uint32_t o) {
        return ps4gnm::SampleOrderFunction(util.lib, name, o, nil);
    };
    pass([lib newFunctionWithName:@"sample_fs"], color, depth, nil);
    pass(util_fs("eqaa_resolve_f", order), resolved, nil, color);
    pass(util_fs("depth2color_ms_fs", order), copy, nil, depth);
    pass(util_fs("eqaa_resolve_f", 0), companion, nil, copy);
    pass(util_fs("eqaa_reorder_f", order), ordered, nil, color);
    pass(util_fs("eqaa_resolve_f", 0), ordered1, nil, ordered);
    pass(util_fs("depth_from_ms_fs", order), nil, depth1, depth);
    [cb commit];
    [cb waitUntilCompleted];
    Check(cb.status == MTLCommandBufferStatusCompleted, "command buffer");
    id<MTLTexture> outs[] = {resolved, companion, depth1, ordered1};
    for (id<MTLTexture> t : outs) {
        float px[8][8];
        [t getBytes:px bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) Check(px[y][x] == (y & 1 ? 1.0f : 0.0f), "sample of the row");
    }
    puts("EQAA resolve: PASSED");
    return 0;
}
