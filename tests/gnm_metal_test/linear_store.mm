// SPDX-License-Identifier: GPL-2.0-or-later
// Native Metal regression: what a compute shader stores to a linear image reaches guest memory
// at the image's pitch, where the CPU reads it back. Hogwarts Legacy reads its eye adaptation
// that way; without it the title ran with a pre-exposure of 2^-20 and black ground.
#import <Metal/Metal.h>
#include "ps4_gnm_backend_metal3.h"
#include "ps4_gnm_resources.h"
#include "ps4_hitch.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "Metal device unavailable\n");
            return 77;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        std::vector<uint8_t> memory(1 << 20);
        TextureCache cache(device, queue, memory.data(), memory.size());

        ImageDesc img;
        img.valid = true;
        img.address = 65536;
        img.raw_dfmt = 14; // 32_32_32_32
        img.raw_nfmt = 4;  // uint
        img.dfmt = DataFormat::Format32_32_32_32;
        img.nfmt = NumberFormat::Uint;
        img.width = 3;
        img.height = 2;
        img.depth = 1;
        img.pitch = 64;
        img.type = ImageType::Color2D;
        img.tile_mode = TileMode::DisplayLinearAligned;
        img.pixel.mtl_format = MTLPixelFormatRGBA32Uint;
        img.pixel.bytes_per_block = 16;
        img.mtl_texture_type = MTLTextureType2D;

        LinearStore ls;
        Check(LinearStoreLayout(img, &ls), "linear image refused");
        Check(ls.row_bytes == 64 * 16 && ls.slices == 1 && ls.address == img.address, "wrong layout");
        ImageDesc tiled = img;
        tiled.tile_mode = TileMode::Display2DThin;
        Check(!LinearStoreLayout(tiled, &ls), "tiled image accepted");
        Check(LinearStoreLayout(img, &ls), "linear image refused");

        id<MTLTexture> tex = cache.GetStorageTexture(img);
        Check(tex != nil, "no storage texture");
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void fill(texture2d<uint, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) {\n"
             "    t.write(uint4(p.x, p.y, 7, 9), p);\n"
             "}\n" options:nil error:&error];
        id<MTLComputePipelineState> pso =
            [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error];
        Check(pso != nil, "pipeline");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:tex atIndex:0];
        [enc dispatchThreads:MTLSizeMake(3, 2, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        auto backend = MakeMetal3Backend();
        std::string why;
        Check(backend->Init(device, &why), why.c_str());
        id<MTLBuffer> guest = [device newBufferWithLength:memory.size() options:MTLResourceStorageModeShared];
        memset(guest.contents, 0xee, guest.length);
        backend->BeginCmd(GnmCmdTarget::Main, @"linear store", false);
        backend->BeginCopies();
        backend->CopyTextureToBuffer(tex, MTLSizeMake(ls.width, ls.height, 1), guest, ls.row_bytes, ls.address, 0);
        backend->EndEncoder();
        backend->Commit(1, [](void*, const GnmCompletion&) {}, nullptr);
        while (backend->CompletedSeq() < 1) usleep(1000);

        const uint8_t* at = (const uint8_t*)guest.contents + ls.address;
        for (uint32_t y = 0; y < 2; ++y) {
            for (uint32_t x = 0; x < 3; ++x) {
                const uint32_t want[4] = {x, y, 7, 9};
                Check(!memcmp(at + y * ls.row_bytes + x * 16, want, 16), "texel not at its guest address");
            }
            Check(at[y * ls.row_bytes + 3 * 16] == 0xee, "row padding overwritten");
        }
        puts("[gnm-linear-store-test] PASSED");
    }
    return 0;
}
