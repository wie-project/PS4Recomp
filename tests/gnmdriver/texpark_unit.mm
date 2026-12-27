// Host test of PS4_GNM_TEX_VOLATILE (ps4_gnm_texpark.h): the word, the parked list (take by identity, drop on
// overlapping writes, trim oldest over the cap), and with --metal the Metal behaviour the cache relies on: a volatile
// shared texture leaves the process footprint at once, comes back NonVolatile with its contents, and a purged one
// reports Empty (the cache then uploads it again). Synthetic data only.
#include "ps4_gnm_texpark.h"
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <vector>
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
namespace tp = ps4gnm_texpark;

static uint64_t footprint() {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n);
    return i.phys_footprint;
}

static void words() {
    CHECK(tp::CapBytes(nullptr) == 0 && tp::CapBytes("") == 0 && tp::CapBytes("0") == 0 && tp::CapBytes("yes") == 0);
    CHECK(tp::CapBytes("1") == (2048ull << 20));
    CHECK(tp::CapBytes("512") == (512ull << 20) && tp::CapBytes("64") == (64ull << 20));
    CHECK(tp::CapBytes("63") == 0 && tp::CapBytes("65537") == 0 && tp::CapBytes("12x") == 0 && tp::CapBytes("-5") == 0);
}

struct Fake { int id; int fmt; };

static void list() {
    tp::ParkList<Fake*> l;
    Fake a{1, 10}, b{2, 11}, c{3, 10}, d{4, 10};
    l.Park(0x10000, 0x4000, 100, &a);
    l.Park(0x10000, 0x4000, 200, &b); // same address, other format
    l.Park(0x40000, 0x8000, 300, &c);
    l.Park(0x90000, 0x1000, 400, &d);
    CHECK(l.Count() == 4 && l.Bytes() == 1000);
    Fake* got = nullptr;
    CHECK(!l.Take(0x10000, [](Fake* f) { return f->fmt == 99; }, &got));            // no identity match
    CHECK(!l.Take(0x20000, [](Fake*) { return true; }, &got));                       // nothing parked there
    CHECK(l.Take(0x10000, [](Fake* f) { return f->fmt == 11; }, &got) && got == &b); // by identity
    CHECK(l.Count() == 3 && l.Bytes() == 800);
    std::vector<Fake*> out;
    l.TakeOverlapping(0x44000, 0x10, &out);  // inside c (starts before the write)
    CHECK(out.size() == 1 && out[0] == &c && l.Bytes() == 500);
    out.clear();
    l.TakeOverlapping(0x14000, 0x7c000, &out); // ends exactly where d starts, starts where a ends: touches none
    CHECK(out.empty());
    l.TakeOverlapping(0x13fff, 0x7c002, &out); // one byte into each
    CHECK(out.size() == 2 && l.Count() == 0 && l.Bytes() == 0);
    // trim: oldest first, until under the cap
    out.clear();
    l.Park(0x1000000, 0x1000, 100, &a);
    l.Park(0x2000000, 0x1000, 100, &b);
    l.Park(0x3000000, 0x1000, 100, &c);
    l.Trim(150, &out);
    CHECK(out.size() == 2 && out[0] == &a && out[1] == &b && l.Bytes() == 100);
    CHECK(l.Take(0x3000000, [](Fake*) { return true; }, &got) && got == &c); // a taken one is out of the order list too
    l.Trim(0, &out);
    CHECK(out.size() == 2 && l.Count() == 0);
}

static void metal() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("texpark_unit: no Metal device, Metal part skipped\n"); return; }
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                                       width:4096 height:4096 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        const size_t row = 4096 / 4 * 8, n = row * 1024;
        std::vector<uint8_t> src(n);
        uint64_t x = 88172645463325252ull;
        for (size_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; src[i] = (uint8_t)x; }
        std::vector<id<MTLTexture>> t;
        const uint64_t f0 = footprint();
        for (int k = 0; k < 8; k++) {
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            [tex replaceRegion:MTLRegionMake2D(0, 0, 4096, 4096) mipmapLevel:0 withBytes:src.data() bytesPerRow:row];
            t.push_back(tex);
        }
        const uint64_t f1 = footprint();
        CHECK(f1 - f0 >= (60ull << 20)); // 8 x 8 MiB
        for (id<MTLTexture> tex : t) [tex setPurgeableState:MTLPurgeableStateVolatile];
        const uint64_t f2 = footprint();
        CHECK(f1 - f2 >= (56ull << 20)); // parked: out of the footprint at once
        // taken back: same contents
        CHECK([t[0] setPurgeableState:MTLPurgeableStateNonVolatile] != MTLPurgeableStateEmpty);
        std::vector<uint8_t> back(row * 4);
        [t[0] getBytes:back.data() bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, 4096, 16) mipmapLevel:0];
        CHECK(memcmp(back.data(), src.data(), back.size()) == 0);
        // purged (what the system does under pressure): NonVolatile reports Empty, the object is usable again
        [t[1] setPurgeableState:MTLPurgeableStateEmpty];
        CHECK([t[1] setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty);
        [t[1] replaceRegion:MTLRegionMake2D(0, 0, 4096, 4096) mipmapLevel:0 withBytes:src.data() bytesPerRow:row];
        [t[1] getBytes:back.data() bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, 4096, 16) mipmapLevel:0];
        CHECK(memcmp(back.data(), src.data(), back.size()) == 0);
        printf("texpark_unit: Metal: 8 textures %llu MiB in the footprint, %llu MiB after volatile\n",
               (unsigned long long)((f1 - f0) >> 20), (unsigned long long)((f2 > f0 ? f2 - f0 : 0) >> 20));
    }
}

int main(int argc, char** argv) {
    words();
    list();
    if (argc > 1 && !strcmp(argv[1], "--metal")) metal();
    if (fails) return 1;
    printf("texpark_unit: OK\n");
    return 0;
}
