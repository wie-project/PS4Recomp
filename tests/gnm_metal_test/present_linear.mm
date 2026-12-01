// SPDX-License-Identifier: GPL-2.0-or-later
// A display buffer in a format without sRGB in its name holds linear values, which the display
// encodes; the others are shown as they are. Wipeout Omega Collection was far too dark without it.
#include "ps4_gnm_resources.h"
#include "ps4_gnm_util_passes.h"
#include "ps4_hitch.h"
#include <math.h>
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

static int Srgb(float c) { return (int)lroundf(255.f * (c <= 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1 / 2.4f) - 0.055f)); }

// Presents a row of 256 greys of a BGR10A2 buffer; every channel of pixel x must be want(x / 255).
static void Present(id<MTLDevice> dev, id<MTLRenderPipelineState> pso, int (*want)(float), const char* name) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm
                                                                                 width:256 height:1 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> src = [dev newTextureWithDescriptor:d];
    uint32_t in[256];
    for (uint32_t x = 0; x < 256; ++x) {
        const uint32_t v = x * 1023 / 255;
        in[x] = v | v << 10 | v << 20;
    }
    [src replaceRegion:MTLRegionMake2D(0, 0, 256, 1) mipmapLevel:0 withBytes:in bytesPerRow:sizeof(in)];
    d.pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> dst = [dev newTextureWithDescriptor:d];
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = dst;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTexture:src atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    uint8_t out[256][4];
    [dst getBytes:out bytesPerRow:sizeof(out) fromRegion:MTLRegionMake2D(0, 0, 256, 1) mipmapLevel:0];
    for (uint32_t x = 0; x < 256; ++x)
        for (int k = 0; k < 4; ++k) {
            const int w = k == 3 ? 255 : want((x * 1023 / 255) / 1023.f);
            if (abs(out[x][k] - w) > 1) fprintf(stderr, "%s: %u.%d is %u, want %d\n", name, x, k, out[x][k], w);
            Check(abs(out[x][k] - w) <= 1, name);
        }
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return 77;
        ps4gnm::GnmUtil util;
        std::string why;
        Check(ps4gnm::MakeGnmUtil(dev, &util, &why) && util.present && util.present_linear, "pipelines");
        Present(dev, util.present, [](float c) { return (int)lroundf(255.f * c); }, "encoded buffer");
        Present(dev, util.present_linear, Srgb, "linear buffer");

        Check(ps4gnm::IsLinearVideoOut(ps4gnm::kVideoOutA2R10G10B10) &&
                  ps4gnm::IsLinearVideoOut(ps4gnm::kVideoOutA16R16G16B16Float),
              "linear formats");
        Check(!ps4gnm::IsLinearVideoOut(ps4gnm::kVideoOutA8R8G8B8Srgb) &&
                  !ps4gnm::IsLinearVideoOut(ps4gnm::kVideoOutA8B8G8R8Srgb) &&
                  !ps4gnm::IsLinearVideoOut(ps4gnm::kVideoOutA2R10G10B10Srgb) &&
                  !ps4gnm::IsLinearVideoOut(ps4gnm::kVideoOutA2R10G10B10Bt2020Pq),
              "encoded formats");

        // the CPU's fallback for the same buffers
        alignas(16) uint32_t memory[1024] = {};
        memory[256] = 256u | 512u << 10 | 1023u << 20;
        uint8_t px[256 * 4];
        Check(ps4gnm::ReadVideoOutBufferBGRA8((const uint8_t*)memory, sizeof(memory), 1024, 256, 1, 256, false,
                                              ps4gnm::kVideoOutA2R10G10B10Srgb, px, sizeof(px)),
              "CPU read");
        const int r = px[2], g = px[1], b = px[0];
        Check(ps4gnm::ReadVideoOutBufferBGRA8((const uint8_t*)memory, sizeof(memory), 1024, 256, 1, 256, false,
                                              ps4gnm::kVideoOutA2R10G10B10, px, sizeof(px)),
              "CPU read");
        Check(px[2] == Srgb(r / 255.f) && px[1] == Srgb(g / 255.f) && px[0] == Srgb(b / 255.f), "CPU sRGB curve");
        puts("linear display buffers: PASSED");
    }
    return 0;
}
