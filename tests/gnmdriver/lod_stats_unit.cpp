// Host test of the texture-detail report (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_lod_stats.h): the packet, the layout of
// the report, and what a streaming title makes of it. Title::Apply is such a title's rule: a texture used at its finest
// loaded level grows by one, used only at coarser ones it shrinks to that, not used at all it drops to its first size.
#include "ps4_gnm_lod_stats.h"

#include <cstdio>
#include <cstring>

using namespace ps4gnm_lod;

static int g_fail = 0, g_checks = 0;
#define CHECK(x)                                                   \
    do {                                                           \
        g_checks++;                                                \
        if (!(x)) {                                                \
            g_fail++;                                              \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);   \
        }                                                          \
    } while (0)

struct Desc {
    uint32_t t[8] = {};
    Desc(uint32_t size, uint32_t level, uint32_t last, uint32_t bank, bool counted = true, uint64_t addr = 0x12345600) {
        t[0] = (uint32_t)(addr >> 8);
        t[1] = 35u << 20; // BC1
        t[2] = (size - 1) | (size - 1) << 14;
        t[3] = level << 12 | last << 16 | 9u << 28;
        t[6] = bank << 12 | (uint32_t)counted << 20;
    }
};

struct Entry {
    uint32_t level, count;
};
static Entry At(const std::vector<uint32_t>& w, uint32_t bank, uint32_t copy = 0) {
    const uint32_t hi = w[(copy * kBanks + bank) * 2 + 1];
    return {hi >> 24 & 15, hi & 0xFFFFFF};
}

struct Title {
    uint32_t level; // finest one loaded
    const uint32_t first;
    void Apply(Entry e) {
        if (e.level == kNotUsed) level = first;
        else if (e.level > level) level = e.level < first ? e.level : first;
        else if (e.count && level > 0) level--;
    }
};

int main() {
    const uint32_t size = kHeader + kBanks * 16;
    { // the packet, as a title writes it
        const uint32_t p[3] = {0x1020, 0x14d1a49, 0xbfc00};
        CHECK(ReportAddress(p) == 0x53469240);
        CHECK(ReportSize(p) == 0x1040);
        const uint32_t q[3] = {0x1020, 1, 0xbfc02};
        CHECK(ReportAddress(q) == ((2ull << 38) | 64));
    }
    { // the descriptor
        const Desc d(2048, 3, 11, 200);
        const Texture x = Decode(d.t);
        CHECK(x.width == 2048 && x.height == 2048 && x.level == 3 && x.last == 11 && x.address == 0x12345600);
        CHECK(x.bytes == 256 * 256 / 2 * 4 / 3);
        CHECK(Counted(d.t) && !Counted(Desc(2048, 3, 11, 200, false).t));
    }
    { // nothing bound: every bank "not used", in both copies; smaller buffers get what fits
        Stats s(512, 1 << 30);
        const auto w = s.Report(size);
        CHECK(w.size() == kBanks * 4);
        for (uint32_t b = 0; b < kBanks; b++) CHECK(At(w, b).level == kNotUsed && At(w, b, 1).level == kNotUsed && At(w, b).count == 0);
        CHECK(s.Report(kHeader + kBanks * 8).size() == kBanks * 2);
        CHECK(s.Report(kHeader + 8).empty());
    }
    { // a bound texture: used at its finest level; only its bank; gone in the next report
        Stats s(512, 1 << 30);
        const Desc d(2048, 3, 11, 7);
        s.Bound(d.t);
        const auto w = s.Report(size);
        CHECK(At(w, 7).level == 3 && At(w, 7).count > 0 && At(w, 7, 1).level == 3 && At(w, 7, 1).count > 0);
        CHECK(At(w, 6).level == kNotUsed && At(w, 8).level == kNotUsed);
        CHECK(w[14] == 0); // the low half
        CHECK(s.marked() == 1 && s.asked() == 1);
        CHECK(At(s.Report(size), 7).level == kNotUsed);
    }
    // a title converges on the limit and stays there, whatever the limit and the size
    for (uint32_t limit : {256u, 512u, 1024u, 4096u})
        for (uint32_t full : {256u, 1024u, 2048u}) {
            Stats s(limit, 1 << 30);
            const uint32_t first = full == 2048 ? 3 : full == 1024 ? 2 : 0;
            Title title{first, first};
            uint32_t changes = 0;
            for (int i = 0; i < 50; i++) {
                const Desc d(full, title.level, 11, 9);
                s.Bound(d.t);
                const uint32_t before = title.level;
                title.Apply(At(s.Report(size), 9));
                if (i >= 5 && title.level != before) changes++;
            }
            CHECK(changes == 0);
            CHECK(full >> title.level == std::min(std::max(limit, full >> first), full));
        }
    { // one already finer than the limit is left alone, not shrunk and loaded again
        Stats s(512, 1 << 30);
        Title title{0, 3};
        for (int i = 0; i < 5; i++) {
            s.Bound(Desc(2048, title.level, 11, 3).t);
            title.Apply(At(s.Report(size), 3));
            CHECK(title.level == 0);
        }
    }
    { // not drawn any more: dropped
        Stats s(512, 1 << 30);
        Title title{2, 3};
        title.Apply(At(s.Report(size), 3));
        CHECK(title.level == 3);
    }
    { // two descriptors on one bank (an old copy): the one that may grow is not held back by the other
        Stats s(512, 1 << 30);
        s.Bound(Desc(2048, 2, 11, 3, true, 0x1000000).t);
        s.Bound(Desc(2048, 3, 11, 3, true, 0x2000000).t);
        const Entry e = At(s.Report(size), 3);
        CHECK(e.level == 2 && e.count > 0);
    }
    { // the memory bound: 64 textures of 256 x 256 (43 KiB each), one level more takes 128 KiB each; 2.6 MiB + 4 MiB
        Stats s(512, (64ull * 43690) + 32 * 3 * 43690);
        for (uint32_t i = 0; i < 64; i++) s.Bound(Desc(2048, 3, 11, i, true, 0x1000000 + i * 0x100000ull).t);
        CHECK(s.textures() == 64 && s.bytes() == 64ull * 43690);
        const auto w = s.Report(size);
        uint32_t grow = 0;
        for (uint32_t i = 0; i < 64; i++) {
            CHECK(At(w, i).level == 3); // the others are kept as they are
            grow += At(w, i).count > 0;
        }
        CHECK(grow == 32 && s.asked() == 32);
    }
    { // memory of textures no longer drawn is given back after a while; a texture counts once
        Stats s(512, 1 << 30);
        for (int i = 0; i < 10; i++) s.Bound(Desc(2048, 3, 11, 1).t);
        CHECK(s.textures() == 1 && s.bytes() == 43690);
        s.Bound(Desc(2048, 2, 11, 1).t); // grown
        CHECK(s.textures() == 1 && s.bytes() == 4ull * 43690 + 2);
        for (int i = 0; i < 640; i++) s.Report(size);
        CHECK(s.textures() == 0 && s.bytes() == 0);
    }
    { // off unless asked for
        unsetenv("PS4_GNM_LOD_STATS");
        CHECK(Get() == nullptr);
    }
    printf("lod_stats_unit: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
