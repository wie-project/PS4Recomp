// SPDX-License-Identifier: GPL-2.0-or-later
// Native Metal regression: a single-sampled T# at the address of a multisampled render target of
// the same size and texel format is not an alias of that target. shadPS4 (ResolveOverlap) reuses
// a cached image only when num_bits * num_samples match; Metal cannot even make a 2D view of a
// 2D multisample texture (The Order: 1886 aborted in -newTextureViewWithPixelFormat:). A T# with
// the target's sample count still reads the target.
#import <Metal/Metal.h>
#include "ps4_gnm_resources.h"
#include "ps4_hitch.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

extern "C" int32_t sceKernelIsNeoMode(void) { return 1; }
static std::atomic<uint64_t> hitch_ns[PS4_HITCH_KINDS];
extern "C" void ps4_gnm_hitch_note_upload(double) {}
extern "C" uint64_t ps4_hitch_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
extern "C" void ps4_hitch_add_ns(int kind, uint64_t ns) { hitch_ns[kind].fetch_add(ns); }
extern "C" uint64_t ps4_hitch_take_ns(int kind) { return hitch_ns[kind].exchange(0); }

static void Check(bool ok, const char* message) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

using namespace ps4gnm;

static ImageDesc Image(uint64_t address, uint32_t samples) {
    ImageDesc image;
    image.valid = true;
    image.address = address;
    image.width = 32;
    image.height = 32;
    image.pitch = 32;
    image.num_levels = 1;
    image.num_samples = samples;
    image.type = samples > 1 ? ImageType::Color2DMsaa : ImageType::Color2D;
    image.tile_mode = TileMode::DisplayLinearAligned;
    image.dfmt = DataFormat::Format8_8_8_8;
    image.nfmt = NumberFormat::Unorm;
    image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
    image.mtl_texture_type = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    return image;
}

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "Metal device unavailable\n");
            return 77;
        }
        if (![device supportsTextureSampleCount:4]) {
            fprintf(stderr, "4x multisampling unavailable\n");
            return 77;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        std::vector<uint8_t> memory(1 << 20);
        TextureCache cache(device, queue, memory.data(), memory.size());

        ColorTarget target;
        target.bound = target.enabled = true;
        target.address = 65536;
        target.pitch = 32;
        target.height = 32;
        target.bpp = 32;
        target.num_samples = target.num_fragments = 4;
        target.dfmt = DataFormat::Format8_8_8_8;
        target.nfmt = NumberFormat::Unorm;
        target.mtl_format = MTLPixelFormatRGBA8Unorm;
        id<MTLTexture> rt = cache.GetColorTarget(target, false);
        Check(rt != nil && rt.sampleCount == 4, "multisampled target missing");

        id<MTLTexture> single = cache.GetTexture(Image(target.address, 1));
        Check(single != nil, "single-sampled texture missing");
        Check(single.sampleCount == 1 && single.textureType == MTLTextureType2D,
              "a single-sampled T# got a multisampled texture");
        Check(single != rt && single.parentTexture != rt, "a single-sampled T# aliased the multisampled target");

        id<MTLTexture> msaa = cache.GetTexture(Image(target.address, 4));
        Check(msaa != nil && (msaa == rt || msaa.parentTexture == rt),
              "a T# with the target's sample count did not read the target");
        puts("multisample alias regression passed");
    }
    return 0;
}
