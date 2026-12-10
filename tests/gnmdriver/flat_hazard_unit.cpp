// Host test of JudgeFlatHazard (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_flat_hazard.h): when shader data the CP
// copied has to be read again (a GPU write the CP could not have seen overlaps it), and when the GPU has to be
// drained first (one of those writes is still pending). Build and run: tools/flat_hazard_unit.sh.
#include <cassert>
#include <cstdio>

#include "ps4_gnm_flat_hazard.h"

namespace {

using Reads = std::vector<std::array<uint64_t, 2>>;
struct Stage {
    const void* s;
    const Reads* reads;
};
struct Write {
    uint64_t addr, size, seq; // seq: its command buffer (UINT64_MAX: the open one)
};

FlatHazard Judge(const std::vector<Stage>& st, uint64_t done, const std::vector<Write>& writes, int* asked = nullptr) {
    return JudgeFlatHazard(st.data(), (uint32_t)st.size(), done, [&](uint64_t a, uint64_t n, uint64_t* newest) {
        if (asked) ++*asked;
        bool any = false;
        for (const Write& w : writes)
            if (w.addr < a + n && a < w.addr + w.size) {
                any = true;
                if (w.seq > *newest) *newest = w.seq;
            }
        return any;
    });
}

} // namespace

int main() {
    const int vs = 0, ps = 0;
    const Reads vr = {{{0x1000, 0x40}}, {{0x2000, 0x40}}}, pr = {{{0x3000, 0x100}}}, none;

    // No overlap, no stage, no reads: nothing to do.
    FlatHazard h = Judge({{&vs, &vr}, {&ps, &pr}}, 5, {{0x1040, 0x10, 9}, {0x2ff0, 0x10, UINT64_MAX}});
    assert(!h.hit && !h.pending);
    h = Judge({{nullptr, &vr}, {&ps, nullptr}, {&ps, &none}}, 5, {{0x1000, 0x10, 9}});
    assert(!h.hit && !h.pending);

    // A write that completed since the CP's copy: read again, no drain.
    h = Judge({{&vs, &vr}, {&ps, &pr}}, 9, {{0x2020, 4, 9}});
    assert(h.hit && !h.pending && h.stage == 0 && h.read[0] == 0x2000);
    // One that has not (a later command buffer, or the open one): drain.
    assert(Judge({{&vs, &vr}}, 8, {{0x2020, 4, 9}}).pending);
    assert(Judge({{&vs, &vr}}, 8, {{0x2020, 4, UINT64_MAX}}).pending);
    // Two writes of the same range: the newest decides.
    assert(Judge({{&vs, &vr}}, 8, {{0x2020, 4, 7}, {0x2020, 4, 9}}).pending);
    printf("[+] a completed write needs the data read again, a pending one a drain\n");

    // A completed write of one read does not hide a pending write of another read or stage: every stage is read
    // again after one hit. The first hit is the one reported.
    h = Judge({{&vs, &vr}, {&ps, &pr}}, 8, {{0x1000, 4, 8}, {0x2000, 4, UINT64_MAX}});
    assert(h.hit && h.pending && h.stage == 0 && h.read[0] == 0x1000);
    h = Judge({{&vs, &vr}, {&ps, &pr}}, 8, {{0x1000, 4, 8}, {0x3080, 4, 9}});
    assert(h.hit && h.pending && h.stage == 0 && h.read[0] == 0x1000);
    h = Judge({{&vs, &vr}, {&ps, &pr}}, 9, {{0x1000, 4, 8}, {0x3080, 4, 9}});
    assert(h.hit && !h.pending);
    printf("[+] a pending write of any read of any stage counts\n");

    // Once a pending write is found, nothing more is searched.
    int asked = 0;
    assert(Judge({{&vs, &vr}, {&ps, &pr}}, 0, {{0x1000, 4, 1}}, &asked).pending && asked == 1);

    printf("[flat-hazard] all passed\n");
    return 0;
}
