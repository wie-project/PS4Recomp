// SPDX-License-Identifier: GPL-2.0-or-later
// The levels of a sampled texture that the T# says are not there (before BASE_LEVEL) are left out of the Metal
// texture and their guest memory is not read (LevelsLeftOut); the levels that are there are right, also after the
// guest wrote them again, after it loaded a larger one, and when the copy is made on the GPU.
#import <Metal/Metal.h>
#include "ps4_gnm_resources.h"
#include "ps4_hitch.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

extern "C" int32_t sceKernelIsNeoMode(void) { return 0; }
static std::atomic<uint64_t> hitch_ns[PS4_HITCH_KINDS];
extern "C" void ps4_gnm_hitch_note_upload(double) {}
extern "C" uint64_t ps4_hitch_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
extern "C" void ps4_hitch_add_ns(int kind, uint64_t ns) { hitch_ns[kind].fetch_add(ns); }
extern "C" uint64_t ps4_hitch_take_ns(int kind) { return hitch_ns[kind].exchange(0); }

using namespace ps4gnm;

#define CHECK(x, ...) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s ", __LINE__, #x); fprintf(stderr, "" __VA_ARGS__); fprintf(stderr, "\n"); exit(1); } } while (0)

static const size_t kMem = 64u << 20, kAt = 16u << 20;
static uint8_t* g_mem;

static ImageDesc Image(uint32_t w, uint32_t h, uint32_t base) {
    ImageDesc i;
    i.valid = true;
    i.address = kAt;
    i.width = w, i.height = h, i.pitch = w;
    i.num_levels = 1;
    while ((std::max(w, h) >> i.num_levels) != 0) ++i.num_levels;
    i.base_level = base;
    i.last_level = i.num_levels - 1;
    i.type = ImageType::Color2D;
    i.mtl_texture_type = MTLTextureType2D;
    i.tile_mode = TileMode::Thin2DThin;
    i.tiled = true;
    i.dfmt = DataFormat::FormatBc7;
    i.nfmt = NumberFormat::Unorm;
    i.pixel = GetPixelFormat(i.dfmt, i.nfmt);
    i.first_level = LevelsLeftOut(i);
    return i;
}

static uint8_t Texel(uint32_t salt, uint32_t m, uint32_t x, uint32_t y, uint32_t b) {
    return (uint8_t)((x * 31 + y * 17 + m * 101 + b * 7 + salt * 53 + (x * y >> 3)) & 255);
}

// Writes level m of the image to guest memory, as the guest does: tiled.
static void Load(const ImageDesc& i, uint32_t m, uint32_t salt) {
    const SurfaceDesc sd = i.ToSurfaceDesc();
    SurfaceLayout l;
    CHECK(ComputeSurfaceLayout(sd, &l) && m < l.num_mips);
    std::vector<uint8_t> lin(l.total_size);
    const uint32_t bw = (std::max(1u, i.width >> m) + 3) / 4, bh = (std::max(1u, i.height >> m) + 3) / 4;
    for (uint32_t y = 0; y < bh; ++y)
        for (uint32_t x = 0; x < bw; ++x)
            for (uint32_t b = 0; b < 16; ++b)
                lin[l.mips[m].offset + ((size_t)y * l.mips[m].pitch + x) * 16 + b] = Texel(salt, m, x, y, b);
    CHECK(TileSurface(sd, l, lin.data(), lin.size(), g_mem + i.address, l.total_size, m, 1, true));
}

static size_t FirstByte(const ImageDesc& i) {
    SurfaceLayout l;
    CHECK(ComputeSurfaceLayout(i.ToSurfaceDesc(), &l));
    for (uint32_t m = 1; m < l.num_mips; ++m) CHECK(l.mips[m].offset > l.mips[m - 1].offset); // what LevelsLeftOut relies on
    return l.mips[i.first_level].offset;
}

// Pages of the levels that are left out that have memory.
static size_t Touched(const ImageDesc& i) {
    const size_t page = (size_t)getpagesize(), n = FirstByte(i) / page;
    std::vector<char> v(n);
    if (!n) return 0;
    CHECK(mincore(g_mem + i.address, n * page, v.data()) == 0);
    size_t t = 0;
    for (char c : v) t += (c & MINCORE_INCORE) != 0;
    return t;
}

static void CheckLevels(id<MTLTexture> tex, const ImageDesc& i, uint32_t salt) {
    CHECK(tex && tex.width == std::max(1u, i.width >> i.first_level) && tex.height == std::max(1u, i.height >> i.first_level));
    CHECK(tex.mipmapLevelCount == i.num_levels - i.first_level);
    for (uint32_t m = i.first_level; m < i.num_levels; ++m) {
        const uint32_t w = std::max(1u, i.width >> m), h = std::max(1u, i.height >> m), bw = (w + 3) / 4, bh = (h + 3) / 4;
        std::vector<uint8_t> px((size_t)bw * bh * 16);
        [tex getBytes:px.data() bytesPerRow:bw * 16 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:m - i.first_level];
        for (uint32_t y = 0; y < bh; ++y)
            for (uint32_t x = 0; x < bw; ++x)
                for (uint32_t b = 0; b < 16; ++b)
                    CHECK(px[((size_t)y * bw + x) * 16 + b] == Texel(salt, m, x, y, b), "level %u block %u,%u", m, x, y);
    }
}

static void NextSubmission(TextureCache& c) { c.InvalidateRange(0, kMem, false, ~0ull); }

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [dev newCommandQueue];
        // which images it is for
        CHECK(LevelsLeftOut(Image(2048, 2048, 3)) == 3 && LevelsLeftOut(Image(2048, 2048, 0)) == 0);
        CHECK(LevelsLeftOut(Image(2048, 1024, 11)) == 11 && LevelsLeftOut(Image(2048, 1024, 12)) == 0);
        ImageDesc i = Image(1024, 1024, 2);
        i.tiled = false;
        CHECK(LevelsLeftOut(i) == 0);
        i = Image(1024, 1024, 2), i.type = ImageType::Color2DArray;
        CHECK(LevelsLeftOut(i) == 0);
        i = Image(1024, 1024, 2), i.pixel = GetPixelFormat(DataFormat::Format8_8_8_8, NumberFormat::Unorm);
        CHECK(LevelsLeftOut(i) == 0);

        for (auto [w, h] : {std::pair<uint32_t, uint32_t>{2048, 2048}, {2048, 1024}, {512, 1024}, {1024, 1024}}) {
            g_mem = (uint8_t*)mmap(nullptr, kMem, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            CHECK(g_mem != MAP_FAILED);
            TextureCache cache(dev, q, g_mem, kMem);
            const ImageDesc small = Image(w, h, 3);
            for (uint32_t m = 3; m < small.num_levels; ++m) Load(small, m, 1);
            CHECK(Touched(small) == 0);
            id<MTLTexture> tex = cache.GetTexture(small);
            CheckLevels(tex, small, 1);
            CHECK(Touched(small) == 0, "%zu pages", Touched(small));
            // looked at again at every submission, every page of it now and then
            for (int n = 0; n < 2000; ++n) {
                NextSubmission(cache);
                CHECK(cache.GetTexture(small) == tex);
            }
            CHECK(Touched(small) == 0, "%zu pages", Touched(small));
            // and they may be no memory at all
            const size_t gone = FirstByte(small) & ~(size_t)(getpagesize() - 1);
            CHECK(mprotect(g_mem + kAt, gone, PROT_NONE) == 0);
            {
                TextureCache other(dev, q, g_mem, kMem);
                CheckLevels(other.GetTexture(small), small, 1);
                NextSubmission(other);
                CheckLevels(other.GetTexture(small), small, 1);
            }
            CHECK(mprotect(g_mem + kAt, gone, PROT_READ | PROT_WRITE) == 0);
            // the guest writes the same levels again
            for (uint32_t m = 3; m < small.num_levels; ++m) Load(small, m, 2);
            NextSubmission(cache);
            CheckLevels(cache.GetTexture(small), small, 2);
            // and loads the next larger one
            const ImageDesc larger = Image(w, h, 2);
            Load(larger, 2, 2);
            NextSubmission(cache);
            id<MTLTexture> tex2 = cache.GetTexture(larger);
            CHECK(tex2 != tex);
            CheckLevels(tex2, larger, 2);
            CHECK(Touched(larger) == 0);
            CheckLevels(cache.GetTexture(small), small, 2); // a T# made before
            // the copy on the GPU: what it is told
            TextureCache::GpuUpload up;
            const ImageDesc big = Image(w, h, 1);
            Load(big, 1, 2);
            tex = cache.GetTextureForGpuRefresh(big, 1, 64 << 10, &up);
            CHECK(tex && up.tex == tex && up.first_level == 1 && up.levels == big.num_levels && tex.width == w / 2);
            CHECK(Touched(big) == 0);
            // all of them
            const ImageDesc whole = Image(w, h, 0);
            Load(whole, 0, 2);
            NextSubmission(cache);
            CheckLevels(cache.GetTexture(whole), whole, 2);
            munmap(g_mem, kMem);
        }
        // a GPU copy's map leaves the other levels alone
        const ImageDesc d = Image(1024, 1024, 2);
        SurfaceLayout l;
        CHECK(ComputeSurfaceLayout(d.ToSurfaceDesc(), &l));
        std::vector<uint32_t> map;
        CHECK(BuildDetileMap(d.ToSurfaceDesc(), l, l.total_size, 2, d.num_levels - 2, &map));
        for (size_t k = 0; k < map.size(); ++k)
            CHECK(map[k] == ~0u || (k * 16 >= l.mips[2].offset && map[k] >= l.mips[2].offset));
        printf("left out levels: ok\n");
    }
    return 0;
}
