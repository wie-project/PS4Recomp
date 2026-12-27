// SPDX-License-Identifier: GPL-2.0-or-later
// Native Metal regression: a render target sampled through T#s of another size goes through the
// alias copy (GetTextureImpl "different dimensions"). Two T#s of the same size and format but
// another dst_sel (RGBA and BGRA) must each get their own swizzle. The copy was reused with the
// first T#'s view swizzle, so the second read red as blue (a game's reduced-resolution DRS level:
// scene reds rendered blue).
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
static double upload_ms;
extern "C" void ps4_gnm_hitch_note_upload(double ms) { upload_ms += ms; }
extern "C" uint64_t ps4_hitch_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
extern "C" void ps4_hitch_add_ns(int kind, uint64_t ns) { hitch_ns[kind].fetch_add(ns); }
extern "C" uint64_t ps4_hitch_take_ns(int kind) { return hitch_ns[kind].exchange(0); }

static int failures = 0;
static void Check(bool ok, const char* message) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

using namespace ps4gnm;

static bool SameSwizzle(MTLTextureSwizzleChannels a, MTLTextureSwizzleChannels b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}

static ImageDesc Image(uint64_t address, uint32_t w, uint32_t h, uint32_t pitch, CompMapping view) {
    ImageDesc image;
    image.valid = true;
    image.address = address;
    image.width = w;
    image.height = h;
    image.pitch = pitch;
    image.num_levels = 1;
    image.type = ImageType::Color2D;
    image.tile_mode = TileMode::DisplayLinearAligned;
    image.dfmt = DataFormat::Format8_8_8_8;
    image.nfmt = NumberFormat::Unorm;
    image.pixel = GetPixelFormat(image.dfmt, image.nfmt);
    image.mtl_texture_type = MTLTextureType2D;
    image.view_swizzle = view;
    return image;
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

        ColorTarget rt;
        rt.bound = rt.enabled = true;
        rt.address = 65536;
        rt.pitch = 64;
        rt.height = 48;
        rt.bpp = 32;
        rt.dfmt = DataFormat::Format8_8_8_8;
        rt.nfmt = NumberFormat::Unorm;
        rt.mtl_format = MTLPixelFormatRGBA8Unorm;
        id<MTLTexture> rt_tex = cache.GetColorTarget(rt, false);
        Check(rt_tex != nil, "target missing");

        const CompMapping rgba{CompSwizzle::Red, CompSwizzle::Green, CompSwizzle::Blue, CompSwizzle::Alpha};
        const CompMapping bgra{CompSwizzle::Blue, CompSwizzle::Green, CompSwizzle::Red, CompSwizzle::Alpha};
        // smaller T#s (another size): the alias-copy path
        for (int order = 0; order < 2; ++order) {
            const CompMapping first = order ? bgra : rgba, second = order ? rgba : bgra;
            id<MTLTexture> a = cache.GetTexture(Image(rt.address, 32, 24, 64, first));
            Check(a != nil && a.width == 32 && a.height == 24, "first sampled texture missing");
            Check(a && SameSwizzle(a.swizzle, ToMTLSwizzle(first)), "first T# got another swizzle");
            id<MTLTexture> b = cache.GetTexture(Image(rt.address, 32, 24, 64, second));
            Check(b != nil && b.width == 32 && b.height == 24, "second sampled texture missing");
            Check(b && SameSwizzle(b.swizzle, ToMTLSwizzle(second)),
                  "second T# (same size, other dst_sel) reused the first T#'s swizzle");
            // the first again, same generation: its own swizzle again
            id<MTLTexture> c = cache.GetTexture(Image(rt.address, 32, 24, 64, first));
            Check(c && SameSwizzle(c.swizzle, ToMTLSwizzle(first)), "first T# again got another swizzle");
            // a new frame draws into the target: the next read re-copies
            rt_tex = cache.GetColorTarget(rt, false);
        }
        // same size as the target (view path): swizzle per T# as before
        id<MTLTexture> v1 = cache.GetTexture(Image(rt.address, 64, 48, 64, rgba));
        id<MTLTexture> v2 = cache.GetTexture(Image(rt.address, 64, 48, 64, bgra));
        Check(v1 && SameSwizzle(v1.swizzle, ToMTLSwizzle(rgba)) && v2 && SameSwizzle(v2.swizzle, ToMTLSwizzle(bgra)),
              "same-size views lost their swizzle");
        if (failures) return 1;
        puts("render target alias copy swizzle regression passed");
    }
    return 0;
}
