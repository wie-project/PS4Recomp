// SPDX-License-Identifier: GPL-2.0-or-later
// Native Metal regression: a volume rendered layer by layer (CB_COLOR_VIEW slices, a 2D array
// here) and sampled with a 3D T# reads the layers as its depth slices. Hogwarts Legacy renders
// its 32x32x32 tonemapping table that way.
#import <Metal/Metal.h>
#include "ps4_gnm_buffer_fill.h"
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

static void Clear(id<MTLCommandQueue> queue, id<MTLTexture> t, uint32_t slice, uint8_t red) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].slice = slice;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(red / 255.0, 0, 0, 1);
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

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

        ColorTarget target;
        target.bound = target.enabled = true;
        target.address = 65536;
        target.pitch = 32;
        target.height = 16;
        target.num_slices = 4;
        target.bpp = 32;
        target.dfmt = DataFormat::Format8_8_8_8;
        target.nfmt = NumberFormat::Unorm;
        target.mtl_format = MTLPixelFormatRGBA8Unorm;

        ImageDesc image;
        image.valid = true;
        image.address = target.address;
        image.width = 32;
        image.height = 16;
        image.depth = 4;
        image.pitch = 32;
        image.num_levels = 1;
        image.num_layers = 1;
        image.type = ImageType::Color3D;
        image.tile_mode = TileMode::DisplayLinearAligned;
        image.dfmt = target.dfmt;
        image.nfmt = target.nfmt;
        image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
        image.mtl_texture_type = MTLTextureType3D;

        for (int round = 0; round < 2; ++round) {
            id<MTLTexture> layers = cache.GetColorTarget(target, false);
            Check(layers != nil && layers.arrayLength == 4, "layered target missing");
            for (uint32_t z = 0; z < 4; ++z) Clear(queue, layers, z, (uint8_t)(10 + 60 * z + 5 * round));
            cache.PrepareVolume(image);
            id<MTLTexture> t = cache.GetTexture(image);
            Check(t != nil && t.textureType == MTLTextureType3D && t.depth == 4, "volume missing");
            id<MTLBuffer> out = [device newBufferWithLength:32 * 16 * 4 * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(32, 16, 4) toBuffer:out destinationOffset:0
         destinationBytesPerRow:32 * 4 destinationBytesPerImage:32 * 16 * 4];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint8_t* px = (const uint8_t*)out.contents;
            for (uint32_t z = 0; z < 4; ++z)
                Check(px[z * 32 * 16 * 4 + (3 * 32 + 5) * 4] == 10 + 60 * z + 5 * round,
                      "a depth slice did not read its layer's current contents");
        }

        // The volume stored to (as a 3D storage image) and then drawn to layer by layer: the layers
        // start with what was stored.
        id<MTLTexture> stored = cache.GetStorageTexture(image);
        Check(stored != nil && stored.textureType == MTLTextureType3D, "volume storage missing");
        std::vector<uint8_t> slices(32 * 16 * 4 * 4);
        for (uint32_t z = 0; z < 4; ++z) memset(&slices[z * 32 * 16 * 4], 11 + 20 * z, 32 * 16 * 4);
        id<MTLBuffer> in = [device newBufferWithBytes:slices.data() length:slices.size() options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> fill = [queue commandBuffer];
        id<MTLBlitCommandEncoder> fb = [fill blitCommandEncoder];
        [fb copyFromBuffer:in sourceOffset:0 sourceBytesPerRow:32 * 4 sourceBytesPerImage:32 * 16 * 4
                sourceSize:MTLSizeMake(32, 16, 4) toTexture:stored destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [fb endEncoding];
        [fill commit];
        id<MTLTexture> drawn = cache.GetColorTarget(target, false);
        id<MTLBuffer> back = [device newBufferWithLength:32 * 16 * 4 options:MTLResourceStorageModeShared];
        for (uint32_t z = 0; z < 4; ++z) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:drawn sourceSlice:z sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(32, 16, 1) toBuffer:back destinationOffset:0
         destinationBytesPerRow:32 * 4 destinationBytesPerImage:32 * 16 * 4];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            Check(((const uint8_t*)back.contents)[100] == 11 + 20 * z, "a layer does not hold the stored slice");
        }

        // The other way round: layers drawn to after the store, then stored to again in part.
        drawn = cache.GetColorTarget(target, false);
        for (uint32_t z = 0; z < 4; ++z) Clear(queue, drawn, z, (uint8_t)(100 + 30 * z));
        cache.PrepareVolumeStorage(image);
        Check(cache.GetStorageTexture(image) == stored, "the volume stored to before");
        for (uint32_t z = 0; z < 4; ++z) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:stored sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, z)
                     sourceSize:MTLSizeMake(32, 16, 1) toBuffer:back destinationOffset:0
         destinationBytesPerRow:32 * 4 destinationBytesPerImage:32 * 16 * 4];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            Check(((const uint8_t*)back.contents)[100] == 100 + 30 * z, "a stored volume lost the drawn layer");
        }

        // A cube rendered face by face (6 slices) and sampled with a POW2PAD T#, whose layout has 8:
        // it reads the faces, not guest memory. Hogwarts Legacy's sky capture.
        ColorTarget faces = target;
        faces.address = 131072;
        faces.pitch = faces.height = 32;
        faces.num_slices = 6;
        id<MTLTexture> face_tex = cache.GetColorTarget(faces, false);
        Check(face_tex != nil && face_tex.arrayLength == 6, "cube faces missing");
        ImageDesc cube = image;
        cube.address = faces.address;
        cube.width = cube.height = 32;
        cube.depth = 1;
        cube.num_layers = 6;
        cube.layout_layers = 8;
        cube.pow2pad = true;
        cube.type = ImageType::Cube;
        cube.mtl_texture_type = MTLTextureTypeCube;
        id<MTLTexture> cube_view = cache.GetTexture(cube);
        Check(cube_view != nil && cube_view.parentTexture == face_tex, "a padded cube T# must read the rendered faces");
        // with a second level the padded slices move it: the faces alone are not the image
        cube.num_levels = 2;
        Check(cache.GetTexture(cube).parentTexture != face_tex, "a mip chain is more than its level 0");

        // A color read of memory that is a depth target: only where the texels fit, and not once a
        // color surface there was written. Streamed BC1 textures of Hogwarts Legacy read a stale
        // shadow map (red rocks).
        DepthTarget depth;
        depth.bound = true;
        depth.z_format = ZFormat::Z32Float;
        depth.z_read_address = depth.z_write_address = 262144;
        depth.pitch = 64;
        depth.height = 64;
        depth.slice_bytes = 64 * 64 * 4;
        depth.bpp = 32;
        depth.mtl_format = MTLPixelFormatDepth32Float;
        Check(cache.GetDepthTarget(depth) != nil, "depth target missing");
        ImageDesc read = image;
        read.address = 262144;
        read.width = read.height = read.pitch = 64;
        read.depth = 1;
        read.type = ImageType::Color2D;
        read.mtl_texture_type = MTLTextureType2D;
        Check(cache.DepthHoldsImage(read), "a 32-bit color read of the depth target");
        ImageDesc other = read;
        other.width = 128;
        Check(!cache.DepthHoldsImage(other), "an image larger than the depth target");
        other = read;
        other.pixel = GetPixelFormat(DataFormat::FormatBc1, NumberFormat::Unorm);
        Check(other.pixel.compressed && !cache.DepthHoldsImage(other), "a block compressed texture");
        other = read;
        other.pixel = GetPixelFormat(DataFormat::Format8, NumberFormat::Unorm);
        Check(!cache.DepthHoldsImage(other), "a texel of another size");
        ColorTarget later = target;
        later.address = 262144;
        later.pitch = later.height = 64;
        later.num_slices = 1;
        Check(cache.GetColorTarget(later, false) != nil, "color target missing");
        Check(!cache.DepthHoldsImage(read), "a color surface written later");
        Check(cache.GetDepthTarget(depth) != nil && cache.DepthHoldsImage(read), "the depth target written again");

        // An image at the stencil address of that depth target: its stencil plane only as an 8-bit
        // image that fits. Hogwarts Legacy reuses the memory for 34x34 blocks of virtual texture
        // pages, which read (stencil, 0, 0, 1) (lilac floor).
        ImageDesc plane = read;
        plane.address = 327680;
        plane.dfmt = DataFormat::Format8;
        plane.nfmt = NumberFormat::Uint;
        plane.pixel = GetPixelFormat(plane.dfmt, plane.nfmt);
        Check(cache.StencilHoldsImage(plane, 262144), "an 8-bit read of the stencil plane");
        Check(!cache.StencilHoldsImage(plane, 131072), "no depth target there");
        other = plane;
        other.width = 128;
        Check(!cache.StencilHoldsImage(other, 262144), "an image larger than the stencil plane");
        other = plane;
        other.dfmt = DataFormat::Format32_32_32_32;
        other.pixel = GetPixelFormat(other.dfmt, other.nfmt);
        Check(!cache.StencilHoldsImage(other, 262144), "a 128-bit image is no stencil plane");
        Check(cache.GetStorageTexture(other) != nil && cache.StencilHoldsImage(plane, 262144),
              "a surface of another texel size leaves the plane");
        Check(cache.GetStorageTexture(plane) != nil && cache.StencilHoldsImage(plane, 262144),
              "a storage image over the whole plane is copied into the stencil");
        other = plane;
        other.width = other.height = other.pitch = 32;
        Check(cache.StencilHoldsImage(other, 262144), "a smaller read of the plane");
        Check(cache.GetStorageTexture(other) != nil && !cache.StencilHoldsImage(other, 262144),
              "a smaller 8-bit surface written later");
        Check(cache.GetDepthTarget(depth) != nil && cache.StencilHoldsImage(other, 262144),
              "depth and stencil written again");

        // Which dispatches over former CMASK/HTILE memory may be its fast clear: a fill, and no shader
        // that computes something there.
        struct Buf {
            bool is_written, guest;
            uint32_t bytes = 16;
        };
        const auto is_fill = [](std::vector<Buf> b, bool images, bool xor_ = true) {
            return ps4gnm::IsBufferFill(b, images, xor_, [](const Buf& x) { return x.guest; },
                                        [&](uint32_t i) { return b[i].bytes; });
        };
        Check(is_fill({{true, true}, {false, true}}, false), "a fill with its value buffer");
        Check(is_fill({{true, true}, {false, false}, {true, false}}, false), "buffers of the recompiler do not count");
        Check(!is_fill({{true, true}, {true, true}, {false, true}}, false), "two outputs: skinning");
        Check(!is_fill({{true, true}, {false, true}, {false, true}}, false), "two inputs: a sort stage");
        // Silksong's CMASK clear: a 16-byte value and a 4-byte size, no XOR (shadPS4 IsComputeMetaClear)
        Check(is_fill({{false, true, 16}, {false, true, 4}, {true, true, 4096}}, false, false),
              "two constant inputs without XOR: a clear");
        Check(!is_fill({{false, true, 16}, {false, true, 32768}, {true, true, 4096}}, false, false),
              "a large input without XOR: a copy");
        Check(!is_fill({{true, true}}, true), "an image input");
        Check(!is_fill({{false, true}}, false), "no output");
        Check(!is_fill({{true, true, 32768}, {false, true, 32768}}, false), "a copy of HTILE");
        Check(!is_fill({{false, true, 32768}, {true, true, 32768}}, false), "a copy, source first");
        Check(is_fill({{true, true, 1179648}, {false, true, 256}}, false), "a large fill");

        // The stencil plane of a 1920x1080 Z32F S8 target (1920x1088 padded): a byte per sample, not four.
        DepthTarget ds;
        ds.bpp = 32;
        ds.slice_bytes = 1920 * 1088 * 4;
        ds.num_slices = 2;
        Check(ds.StencilBytes() == 0, "no stencil plane");
        ds.stencil_read_address = 0x200000;
        ds.stencil_format = StencilFormat::Stencil8;
        Check(ds.StencilBytes() == 2 * 1920 * 1088, "the stencil plane's size");
        ds.bpp = 16;
        ds.slice_bytes = 1920 * 1088 * 2;
        Check(ds.StencilBytes() == 2 * 1920 * 1088, "with 16-bit depth");

        // A storage image with atomics is made once: MTLTexture.usage does not report ShaderAtomic, and an
        // upgrade at every bind made a new texture per draw (and the draw was skipped).
        ImageDesc atomics{};
        atomics.valid = true;
        atomics.address = 0xc0000;
        atomics.width = atomics.height = atomics.pitch = 64;
        atomics.depth = atomics.num_layers = atomics.layout_layers = atomics.num_levels = atomics.num_samples = 1;
        atomics.type = ImageType::Color2D;
        atomics.tile_mode = TileMode::DisplayLinearAligned;
        atomics.dfmt = DataFormat::Format32;
        atomics.nfmt = NumberFormat::Uint;
        atomics.raw_dfmt = (uint32_t)atomics.dfmt;
        atomics.raw_nfmt = (uint32_t)atomics.nfmt;
        atomics.pixel = GetPixelFormat(atomics.dfmt, atomics.nfmt);
        atomics.mtl_texture_type = MTLTextureType2D;
        id<MTLTexture> first = cache.GetStorageTexture(atomics);
        Check(first != nil && first.pixelFormat == MTLPixelFormatR32Uint, "storage image for atomics");
        cache.EnsureColorTargetUsage(atomics, true);
        Check(cache.GetStorageTexture(atomics) == first, "the storage image is kept");

        // The color target a DCC T# describes: Hogwarts Legacy's minimap (282x282, pitch 384, BGRA8),
        // cleared through its DCC memory and sampled without ever being drawn to.
        const uint32_t dcc_sharp[8] = {0x200c2000, 0x24a00000, 0x70464119, 0x94e00f2e,
                                       0x2fe000,   0x0,        0x1600000,  0x2023bd80};
        ImageDesc dcc_image;
        Check(DecodeImage(dcc_sharp, 8, &dcc_image), "the DCC T# decodes");
        ColorTarget dcc_target;
        Check(DccTargetOfImage(dcc_image, &dcc_target), "a target of the DCC T#");
        Check(dcc_target.address == 0x200c200000 && dcc_target.dcc && dcc_target.dcc_address == 0x2023bd8000 &&
                  dcc_target.pitch == 384 && dcc_target.slice_bytes == 589824 && dcc_target.extent_width == 282 &&
                  dcc_target.extent_height == 282 && dcc_target.mtl_format == MTLPixelFormatBGRA8Unorm_sRGB,
              "the DCC T#'s target");
        uint32_t plain[8];
        memcpy(plain, dcc_sharp, sizeof(plain));
        plain[6] &= ~(1u << 21); // COMPRESSION_EN
        Check(DecodeImage(plain, 8, &dcc_image) && !DccTargetOfImage(dcc_image, &dcc_target), "a T# without DCC");
        // A volume's mip chain stored level by level: Hogwarts Legacy's 32x32x32 cloud noise, one dispatch per
        // level, sampled with all four. Every level is a texture of its own (level 1 is not the corner of level 0).
        std::vector<uint8_t> noise_memory(4 << 20);
        TextureCache noise(device, queue, noise_memory.data(), noise_memory.size());
        const auto volume_sharp = [](uint32_t first, uint32_t last) {
            const uint32_t sharp[8] = {0x10000 >> 8, 10u << 20, 31u | 31u << 14,
                                       0xa2d00facu | first << 12 | last << 16, 31u | 31u << 13, 0, 0, 0};
            ImageDesc d;
            Check(DecodeImage(sharp, 8, &d) && d.valid && d.mtl_texture_type == MTLTextureType3D && d.width == 32 &&
                      d.height == 32 && d.depth == 32 && d.pixel.mtl_format == MTLPixelFormatRGBA8Unorm,
                  "the volume T# decodes");
            return d;
        };
        const ImageDesc whole = volume_sharp(0, 3);
        id<MTLTexture> levels[kMaxMips], found[kMaxMips];
        for (uint32_t m = 0; m < 4; ++m) {
            Check(noise.FindVolumeMips(whole, found) == 0, "an incomplete chain is not used");
            ImageDesc d = volume_sharp(m, m);
            SelectMipLevel(&d);
            levels[m] = noise.GetStorageTexture(d);
            Check(levels[m] && levels[m].width == 32 >> m && levels[m].height == 32 >> m && levels[m].depth == 32 >> m,
                  "a level is stored to a texture of its size");
            for (uint32_t k = 0; k < m; ++k) Check(levels[k] != levels[m], "and of its own");
        }
        uint64_t addrs[kMaxMips];
        Check(noise.FindVolumeMips(whole, found, addrs) == 4, "the chain is found");
        SurfaceLayout noise_layout;
        Check(ComputeSurfaceLayout(whole.ToSurfaceDesc(), &noise_layout), "its layout");
        for (uint32_t m = 0; m < 4; ++m)
            Check(found[m] == levels[m] && addrs[m] == 0x10000 + noise_layout.mips[m].offset, "level by level");
        // another surface over a level: the chain is gone
        ImageDesc flat = atomics;
        flat.address = addrs[1];
        Check(noise.GetStorageTexture(flat) && noise.FindVolumeMips(whole, found) == 0, "a level written over");
        puts("rendered volume regression passed");
    }
    return 0;
}
