// SPDX-License-Identifier: GPL-2.0-or-later
// Repeated CPU updates must reach GPU readers, including padded rows and truncated inputs.
#import <Metal/Metal.h>
#include "ps4_gnm_resources.h"
#include "ps4_hitch.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

// Match the PS4 Pro mode used by the retail-game performance runs.
extern "C" int32_t sceKernelIsNeoMode(void) { return 1; }
static std::atomic<uint64_t> hitch_ns[PS4_HITCH_KINDS];
static double upload_ms;
extern "C" void ps4_gnm_hitch_note_upload(double ms) { upload_ms += ms; }
extern "C" uint64_t ps4_hitch_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
extern "C" void ps4_hitch_add_ns(int kind, uint64_t ns) { hitch_ns[kind].fetch_add(ns); }
extern "C" uint64_t ps4_hitch_take_ns(int kind) { return hitch_ns[kind].exchange(0); }

static void Check(bool ok, const char* message) {
    if (!ok) { fprintf(stderr, "%s\n", message); exit(1); }
}

static void CheckMipsAndSlices(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    using namespace ps4gnm;
    for (MTLTextureType type : {MTLTextureType2DArray, MTLTextureType3D, MTLTextureTypeCube}) {
        ImageDesc image;
        image.valid = true; image.address = 65536;
        image.width = image.height = image.pitch = 16;
        image.depth = type == MTLTextureType3D ? 3 : 1;
        image.num_layers = type == MTLTextureTypeCube ? 6 : (type == MTLTextureType2DArray ? 3 : 1);
        image.layout_layers = type == MTLTextureType2DArray ? 4 : image.num_layers;
        image.num_levels = 3;
        image.type = type == MTLTextureType3D ? ImageType::Color3D :
                     (type == MTLTextureTypeCube ? ImageType::Cube : ImageType::Color2DArray);
        image.tile_mode = TileMode::DisplayLinearAligned;
        image.dfmt = DataFormat::Format8_8_8_8; image.nfmt = NumberFormat::Unorm;
        image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
        image.mtl_texture_type = type;
        const SurfaceDesc surface = image.ToSurfaceDesc();
        SurfaceLayout layout;
        Check(ComputeSurfaceLayout(surface, &layout), "mip/slice layout unavailable");
        std::vector<uint8_t> memory(image.address + layout.total_size);
        for (size_t i = image.address; i < memory.size(); ++i) memory[i] = (i * 13 + i / 257) & 255;
        TextureCache cache(device, queue, memory.data(), memory.size());
        id<MTLTexture> texture = cache.GetTexture(image);
        Check(texture != nil, "mip/slice texture missing");
        for (unsigned mip = 0; mip < image.num_levels; ++mip) {
            const unsigned w = image.width >> mip, h = image.height >> mip;
            const unsigned slices = type == MTLTextureType3D ? std::max(1u, image.depth >> mip) : image.num_layers;
            const unsigned row = 256, slice_bytes = row * h;
            id<MTLBuffer> output = [device newBufferWithLength:slice_bytes * slices options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> encoder = [cb blitCommandEncoder];
            for (unsigned slice = 0; slice < (type == MTLTextureType3D ? 1 : slices); ++slice)
                [encoder copyFromTexture:texture sourceSlice:slice sourceLevel:mip
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(w, h, type == MTLTextureType3D ? slices : 1)
                    toBuffer:output destinationOffset:slice * slice_bytes destinationBytesPerRow:row
                    destinationBytesPerImage:slice_bytes];
            [encoder endEncoding]; [cb commit]; [cb waitUntilCompleted];
            Check(cb.status == MTLCommandBufferStatusCompleted, "mip/slice GPU read failed");
            const MipLayout& ml = layout.mips[mip];
            const uint8_t* result = (const uint8_t*)output.contents;
            for (unsigned slice = 0; slice < slices; ++slice)
                for (unsigned y = 0; y < h; ++y)
                    Check(memcmp(result + slice * slice_bytes + y * row,
                        memory.data() + image.address + ml.offset + (slice * ml.height + y) * ml.pitch * 4,
                        w * 4) == 0, "GPU read incorrect mip or slice contents");
        }
    }
}

static void CheckRangeInvalidation(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    using namespace ps4gnm;
    std::vector<uint8_t> memory(1 << 20);
    TextureCache cache(device, queue, memory.data(), memory.size());
    ImageDesc image;
    image.valid = true;
    image.width = image.height = image.pitch = 64;
    image.tile_mode = TileMode::DisplayLinearAligned;
    image.type = ImageType::Color2D;
    image.mtl_texture_type = MTLTextureType2D;
    image.dfmt = DataFormat::Format8_8_8_8;
    image.nfmt = NumberFormat::Unorm;
    image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
    SurfaceLayout layout;
    Check(ComputeSurfaceLayout(image.ToSurfaceDesc(), &layout), "invalidation layout unavailable");
    const uint64_t base = 65536, end = base + layout.total_size;
    image.address = base;
    Check(cache.GetTexture(image) != nil, "outer sampled texture missing");
    cache.InvalidateRange(end, 1);
    Check(cache.stats.invalidations == 0, "touching the end must not invalidate");
    image.address = base + layout.total_size / 2;
    Check(cache.GetTexture(image) != nil, "overlapping sampled texture missing");
    cache.InvalidateRange(end - 1, 1);
    Check(cache.stats.invalidations == 2, "overlapping write must invalidate both sampled textures");
    cache.InvalidateRange(base, 1);
    Check(cache.stats.invalidations == 3, "write before the inner address must invalidate only the outer texture");
    cache.Clear();
    cache.InvalidateRange(base, layout.total_size);
    Check(cache.stats.invalidations == 3, "cleared textures must not remain indexed");
}

static void CheckSubmissionRefresh(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    using namespace ps4gnm;
    std::vector<uint8_t> memory(1 << 20, 0);
    TextureCache cache(device, queue, memory.data(), memory.size());
    ImageDesc image;
    image.valid = true; image.address = 65536;
    image.width = image.height = image.pitch = 64;
    image.tile_mode = TileMode::Thin1DThin;
    image.type = ImageType::Color2D; image.mtl_texture_type = MTLTextureType2D;
    image.dfmt = DataFormat::Format8_8_8_8; image.nfmt = NumberFormat::Unorm;
    image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
    Check(cache.GetTexture(image), "sampled texture missing");
    for (unsigned i = 0; i < 1100; ++i) {
        cache.InvalidateRange(0, memory.size(), false, ~0ull);
        Check(cache.GetTexture(image), "sampled texture missing after submission");
    }
    std::fill(memory.begin() + image.address, memory.end(), 0x7a);
    cache.InvalidateRange(0, memory.size(), false, ~0ull);
    id<MTLTexture> tex = cache.GetTexture(image);
    uint8_t pixel[4] = {};
    [tex getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    Check(pixel[0] == 0x7a && pixel[1] == 0x7a && pixel[2] == 0x7a && pixel[3] == 0x7a,
          "CPU texture change was missed at submission");

    // A write between the samples of a large surface is found by the page hashes, within
    // pages * 32 submissions: 256x256x4 bytes are 64 pages.
    image.address = 131072;
    image.width = image.height = image.pitch = 256;
    std::fill(memory.begin() + image.address, memory.begin() + image.address + 262144, 1);
    tex = cache.GetTexture(image);
    Check(tex, "large sampled texture missing");
    memory[image.address + 2000] = 0x7b; // 64 probes of 64 bytes, 4160 bytes apart: none here
    bool found = false;
    unsigned submissions = 0;
    for (; submissions < 64 * 32 && !found; ++submissions) {
        cache.InvalidateRange(0, memory.size(), false, ~0ull);
        tex = cache.GetTexture(image);
        std::vector<uint8_t> px(262144);
        [tex getBytes:px.data() bytesPerRow:1024 fromRegion:MTLRegionMake2D(0, 0, 256, 256) mipmapLevel:0];
        found = std::find(px.begin(), px.end(), 0x7b) != px.end();
    }
    Check(found, "a CPU write between the digest's samples was never found");
}

// A memo of sampled lookups (the renderer's TexMemo) keeps a texture while LookupVersion stays: it
// must change with everything that makes the next lookup return another texture or read guest memory
// again, and not with plain lookups, or the memo never answers.
static void CheckLookupVersion(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    using namespace ps4gnm;
    std::vector<uint8_t> memory(1 << 20, 3);
    TextureCache cache(device, queue, memory.data(), memory.size());
    ImageDesc image;
    image.valid = true; image.address = 65536;
    image.width = image.height = image.pitch = 64;
    image.tile_mode = TileMode::Thin1DThin;
    image.type = ImageType::Color2D; image.mtl_texture_type = MTLTextureType2D;
    image.dfmt = DataFormat::Format8_8_8_8; image.nfmt = NumberFormat::Unorm;
    image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
    SurfaceLayout layout;
    Check(ComputeSurfaceLayout(image.ToSurfaceDesc(), &layout), "lookup layout unavailable");
    const uint64_t end = image.address + layout.total_size;
    id<MTLTexture> tex = cache.GetTexture(image);
    Check(tex && cache.GetTexture(image) == tex && cache.LastSampled(), "a CPU texture found again can be kept");
    const void* entry = cache.LastSampled();
    uint64_t v = cache.LookupVersion();
    for (int i = 0; i < 3; ++i) Check(cache.GetTexture(image) == tex && cache.LastSampled() == entry, "same entry");
    cache.TouchSampled(entry);
    cache.InvalidateRange(end, 16);
    cache.InvalidateRange(image.address - 16, 16);
    Check(cache.LookupVersion() == v, "lookups and writes beside the texture change nothing");
    const auto changes = [&](const char* what, auto&& f) {
        const uint64_t before = cache.LookupVersion();
        f();
        Check(cache.LookupVersion() != before, what);
        Check(cache.GetTexture(image) != nil, "sampled texture missing");
        const uint64_t settled = cache.LookupVersion();
        cache.GetTexture(image);
        Check(cache.LookupVersion() == settled, "a lookup after the change changed it again");
    };
    changes("CPU write into the texture", [&] { cache.InvalidateRange(image.address + 100, 4); });
    changes("GPU write into the texture", [&] {
        std::vector<TextureCache::WriteRange> w = {{end - 4, 64, 1}};
        cache.InvalidateWrites(w);
    });
    changes("a new submission", [&] { cache.InvalidateRange(0, memory.size(), false, ~0ull); });
    changes("marked stale", [&] { cache.MarkStale(image.address, tex); });
    ImageDesc linear = image;
    linear.address = 262144;
    linear.tile_mode = TileMode::DisplayLinearAligned;
    changes("another texture made", [&] { cache.GetTexture(linear); });
    Check(cache.GetTexture(linear) && !cache.LastSampled(), "a linear texture is looked at at every lookup");
    Check(cache.GetTexture(image) && cache.LastSampled(), "the tiled one can still be kept");
    changes("a GPU-owned surface made over the texture", [&] { cache.GetStorageTexture(image); });
    Check(cache.GetTexture(image) && !cache.LastSampled() && cache.OverlapsGpuTexture(image.address, 16),
          "a GPU-owned surface is not kept");
    v = cache.LookupVersion();
    cache.Clear();
    Check(cache.LookupVersion() != v, "dropped textures");
}

// The render state memo decodes again when any register DecodeRenderState reads changed, and gives
// what a decode gives.
static void CheckRenderStateMemo() {
    using namespace ps4gnm;
    std::vector<uint32_t> regs(0x10000);
    for (uint32_t i = 0; i < regs.size(); ++i) regs[i] = i * 2654435761u >> 7;
    regs[reg::VGT_PRIMITIVE_TYPE] = 4;
    RenderStateMemo memo;
    RenderState a, b;
    memo.Decode(regs.data(), &a);
    memo.Decode(regs.data(), &a);
    Check(memo.Decodes() == 1, "unchanged registers are decoded once");
    regs[0xA102] ^= 5; // VGT_INDX_OFFSET
    regs[0x2C4C] ^= 5; // a user SGPR
    memo.Decode(regs.data(), &a);
    Check(memo.Decodes() == 1, "registers the render state does not read do not count");
    uint64_t decodes = 1;
    const auto changed = [&](uint32_t r) {
        regs[r] ^= 1;
        memo.Decode(regs.data(), &a);
        Check(memo.Decodes() == ++decodes, "a changed register is decoded");
        DecodeRenderState(regs.data(), &b);
        Check(a.color_mode == b.color_mode && a.depth.z_read_address == b.depth.z_read_address &&
                  a.raster.prim == b.raster.prim && a.num_viewports == b.num_viewports &&
                  a.render_width == b.render_width && a.render_height == b.render_height &&
                  a.ds.depth_test == b.ds.depth_test && a.ds.depth_compare == b.ds.depth_compare &&
                  memcmp(a.blend_constants, b.blend_constants, sizeof(a.blend_constants)) == 0,
              "the memo's render state is a decode's");
        for (uint32_t i = 0; i < kNumColorBuffers; ++i)
            Check(memcmp(a.color[i].regs, b.color[i].regs, sizeof(a.color[i].regs)) == 0 &&
                      a.color[i].address == b.color[i].address && a.color[i].target_mask == b.color[i].target_mask &&
                      a.color[i].shader_mask == b.color[i].shader_mask && a.blend[i].raw == b.blend[i].raw,
                  "its color targets too");
    };
    for (uint32_t r = 0xA000; r < reg::CB_COLOR0_BASE + reg::CB_COLOR_STRIDE * kNumColorBuffers; ++r)
        if (r != 0xA102) changed(r);
    changed(reg::VGT_PRIMITIVE_TYPE);
}

int main() {
    @autoreleasepool {
        using namespace ps4gnm;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "Metal device unavailable\n");
            return 77;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "kernel void pixels(texture2d<float, access::read> src [[texture(0)]], "
            "device uchar4* dst [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { "
            "if (p.x < src.get_width() && p.y < src.get_height()) "
            "dst[p.y * src.get_width() + p.x] = uchar4(round(src.read(p) * 255.0f)); }"
            options:nil error:&error];
        Check(library != nil, "GPU readback shader compilation failed");
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:
            [library newFunctionWithName:@"pixels"] error:&error];
        Check(pipeline != nil, "GPU readback pipeline creation failed");
        constexpr unsigned width = 61, height = 29, pitch = 64;
        id<MTLBuffer> output = [device newBufferWithLength:width * height * 4 options:MTLResourceStorageModeShared];
        for (unsigned variant = 0; variant < 4; ++variant) {
            const TileMode mode = variant & 1 ? TileMode::DisplayLinearGeneral : TileMode::DisplayLinearAligned;
            const unsigned readable_rows = variant < 2 ? height : height - 1;
            std::vector<uint8_t> memory(variant < 2 ? 1 << 20 : 65536 + readable_rows * pitch * 4);
            TextureCache cache(device, queue, memory.data(), memory.size());
            ImageDesc image;
            image.valid = true;
            image.address = 65536;
            image.width = width; image.height = height; image.depth = 1; image.pitch = pitch;
            image.tile_mode = mode;
            image.type = ImageType::Color2D;
            image.dfmt = DataFormat::Format8_8_8_8;
            image.nfmt = NumberFormat::Unorm;
            image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
            image.mtl_texture_type = MTLTextureType2D;
            for (unsigned frame = 0; frame < 8; ++frame) {
                for (unsigned y = 0; y < readable_rows; ++y)
                    for (unsigned x = 0; x < pitch * 4; ++x)
                        memory[image.address + y * pitch * 4 + x] = (x * 17 + y * 31 + frame * 23) & 255;
                id<MTLTexture> texture = cache.GetTexture(image);
                Check(texture != nil, "sampled texture missing");
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
                [encoder setComputePipelineState:pipeline];
                [encoder setTexture:texture atIndex:0];
                [encoder setBuffer:output offset:0 atIndex:0];
                [encoder dispatchThreads:MTLSizeMake(width, height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [encoder endEncoding]; [cb commit]; [cb waitUntilCompleted];
                Check(cb.status == MTLCommandBufferStatusCompleted, "GPU texture read failed");
                const uint8_t* result = (const uint8_t*)output.contents;
                for (unsigned y = 0; y < height; ++y)
                    for (unsigned x = 0; x < width * 4; ++x)
                        Check(result[y * width * 4 + x] == (y < readable_rows ? memory[image.address + y * pitch * 4 + x] : 0),
                              "GPU sampled stale or incorrectly laid out CPU texture data");
            }
        }
        CheckMipsAndSlices(device, queue);
        CheckRangeInvalidation(device, queue);
        CheckSubmissionRefresh(device, queue);
        CheckLookupVersion(device, queue);
        CheckRenderStateMemo();
        printf("sampled texture CPU updates reached GPU readers (%.3f ms uploading)\n", upload_ms);
    }
}
