// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the renderer's GPU switches and the rules behind them (ps4_gnm_gpu_opt.h). Pure logic.
#include <cstdio>
#include <cstdlib>

#include "ps4_gnm_gpu_opt.h"

using namespace ps4gnm;

static int g_failed = 0;
#define CHECK(x)                                                        \
    do {                                                                \
        if (!(x)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);     \
            g_failed++;                                                 \
        }                                                               \
    } while (0)

static void TestSwitches() {
    GpuOpt none;
    none.Init(nullptr, nullptr);
    CHECK(none.Mask() == kGpuOptDefault && !none.Ab());
    GpuOpt o;
    o.Init("5", nullptr);
    CHECK(o.On(kGpuOptLeanTargets) && !o.On(kGpuOptReadOnly) && o.On(kGpuOptEarlyVertex));
    o.Present(1000);
    CHECK(o.Mask() == 5);
    GpuOpt bad;
    bad.Init("5x", "60:1"); // one mask is no comparison
    CHECK(bad.Mask() == kGpuOptDefault && !bad.Ab());
    for (const char* s : {"", "60", "60:", ":1,2", "0:1,2", "60:1,", "60:1,2@", "60:1,2 ", "x:1,2"}) {
        GpuOpt b;
        CHECK(!b.ParseAb(s) && !b.Ab());
    }
    GpuOpt ab;
    ab.Init(nullptr, "60:0,1,7@600");
    CHECK(ab.Ab() && ab.Mask() == 0);
    const struct {
        uint64_t present;
        uint32_t mask;
    } at[] = {{0, 0}, {599, 0}, {600, 0}, {659, 0}, {660, 1}, {719, 1}, {720, 7}, {780, 0}, {840, 1}};
    for (const auto& a : at) {
        ab.Present(a.present);
        CHECK(ab.Mask() == a.mask);
    }
}

static void TestTargetUsage() {
    TargetUsage u;
    const uint64_t a = TargetUsage::Key(0x54b00000, 70, 1920, 1080, 1);
    CHECK(u.Needed(a) == 0);
    CHECK(u.Need(a, TargetUsage::kFormatView));
    CHECK(!u.Need(a, TargetUsage::kFormatView)); // made again once only
    CHECK(u.Need(a, TargetUsage::kWrite));
    CHECK(u.Needed(a) == (TargetUsage::kFormatView | TargetUsage::kWrite));
    // another surface in the same memory has needs of its own
    for (const uint64_t k : {TargetUsage::Key(0x54b00000, 71, 1920, 1080, 1), TargetUsage::Key(0x54b00000, 70, 1080, 1920, 1),
                             TargetUsage::Key(0x54b00000, 70, 1920, 1080, 2), TargetUsage::Key(0x54c00000, 70, 1920, 1080, 1)})
        CHECK(k != a && u.Needed(k) == 0);
    CHECK(u.Count() == 1);
}

static void TestEarlyVertex() {
    EarlyVertex v;
    CHECK(!v.Begin(false)); // off: the whole barrier, and nothing more is due
    v.VertexReadsTarget();
    CHECK(!v.TakeWait());

    CHECK(v.Begin(true));
    CHECK(!v.TakeWait()); // a draw whose vertex shader reads no render target
    v.VertexReadsTarget();
    CHECK(v.TakeWait()); // one that does
    CHECK(!v.TakeWait());
    v.VertexReadsTarget(); // the pass has waited already
    CHECK(!v.TakeWait());

    CHECK(v.Begin(true)); // each pass anew
    v.VertexReadsTarget();
    v.FragmentStored();
    CHECK(!v.Begin(true)); // the pass after a storing one: the whole barrier
    v.VertexReadsTarget();
    CHECK(!v.TakeWait());
    CHECK(v.Begin(true)); // which ordered those stores
    v.FragmentStored();
    CHECK(!v.Begin(false));
    CHECK(v.Begin(true));
}

static void TestPassUse() {
    PassUse u;
    u.Begin(0); // everything loaded
    CHECK(!u.Splits(PassUse::kDepth, 1)); // depth tested and sampled, colour 0 written
    u.Draw(PassUse::kDepth, 1);
    CHECK(!u.Splits(PassUse::kDepth, 1));
    CHECK(u.Splits(1, 2));                         // colour 0 was written: memory is behind
    CHECK(u.Splits(0, PassUse::kDepth));           // depth was sampled: writing it now would race
    CHECK(u.Splits(2, 2));                         // a draw that samples what it writes
    CHECK(u.Splits(PassUse::kStored | 4, 1));      // an image store into an attachment
    CHECK(!u.Splits(0, 3));
    CHECK(u.Written() == 1);
    u.Begin(PassUse::kDepth | PassUse::kStencil); // cleared: only in the tiles
    CHECK(u.Splits(PassUse::kDepth, 1));
    CHECK(!u.Splits(0, PassUse::kDepth)); // the new pass sampled nothing yet
    u.Draw(0, PassUse::kAll);
    for (uint32_t b = 1; b <= PassUse::kStencil; b <<= 1) CHECK(u.Splits(b, 0));
}

int main() {
    TestPassUse();
    TestSwitches();
    TestTargetUsage();
    TestEarlyVertex();
    if (g_failed) return 1;
    printf("gpu_opt_unit: OK\n");
    return 0;
}
