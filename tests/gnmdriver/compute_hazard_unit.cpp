// Host test of ComputeHazards (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_compute_hazard.h): which dispatches of a
// concurrent compute encoder need a barrier before them. Build and run: tools/compute_hazard_unit.sh.
#include <cstdio>
#include <cstdlib>

#include "ps4_gnm_compute_hazard.h"

using ps4gnm::ComputeAccess;
using ps4gnm::ComputeHazard;
using ps4gnm::ComputeHazards;
using List = std::vector<ComputeAccess>;
using Rule = ComputeHazards::Rule;

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                     \
        }                                                                \
    } while (0)

// buffers: read, written, read and written (an atomic); images: sampled, stored
static ComputeAccess R(uint64_t lo, uint64_t n) { return {lo, lo + n, 1, true, false, false}; }
static ComputeAccess W(uint64_t lo, uint64_t n) { return {lo, lo + n, 2, false, true, false}; }
static ComputeAccess RW(uint64_t lo, uint64_t n) { return {lo, lo + n, 3, true, true, false}; }
static ComputeAccess Sampled(uint64_t lo, uint64_t n) { return {lo, lo + n, 4, true, false, true}; }
static ComputeAccess Stored(uint64_t lo, uint64_t n) { return {lo, lo + n, 5, false, true, true}; }

// Encodes a dispatch as the renderer does; whether it got a barrier.
static bool Dispatch(ComputeHazards& h, const List& now, Rule rule = Rule::Data) {
    const bool b = h.Judge(now, rule).NeedsBarrier();
    if (b) h.Barrier();
    h.Add(now);
    return b;
}
static ComputeHazard After(const List& first, const List& then, Rule rule = Rule::Data) {
    ComputeHazards h;
    Dispatch(h, first, rule);
    return h.Judge(then, rule).hazard;
}

int main() {
    // each order of two buffer accesses, under both rules: only two plain writes differ
    for (Rule rule : {Rule::Data, Rule::All}) {
        CHECK(After({W(0x1000, 0x100)}, {R(0x1080, 0x10)}, rule) == ComputeHazard::ReadAfterWrite);
        CHECK(After({R(0x1000, 0x100)}, {W(0x1000, 4)}, rule) == ComputeHazard::WriteAfterRead);
        CHECK(After({R(0x1000, 0x100)}, {R(0x1000, 0x100)}, rule) == ComputeHazard::None);
        CHECK(After({RW(0x1000, 4)}, {RW(0x1000, 4)}, rule) == ComputeHazard::ReadAfterWrite); // atomics
        CHECK(After({W(0x1000, 4)}, {RW(0x1000, 4)}, rule) == ComputeHazard::ReadAfterWrite);
        CHECK(After({RW(0x1000, 4)}, {W(0x1000, 4)}, rule) == ComputeHazard::WriteAfterRead);
    }
    CHECK(After({W(0x1000, 0x100)}, {W(0x10ff, 1)}, Rule::All) == ComputeHazard::WriteAfterWrite);
    CHECK(After({W(0x1000, 0x100)}, {W(0x10ff, 1)}, Rule::Data) == ComputeHazard::None);

    // images: stored then sampled (a mip chain, an image used as a buffer too), and stored twice
    CHECK(After({Stored(0x1000, 0x100)}, {Sampled(0x1000, 0x100)}) == ComputeHazard::ReadAfterWrite);
    CHECK(After({Stored(0x1000, 0x100)}, {R(0x1000, 4)}) == ComputeHazard::ReadAfterWrite);
    CHECK(After({W(0x1000, 0x100)}, {Sampled(0x1000, 4)}) == ComputeHazard::ReadAfterWrite);
    CHECK(After({Stored(0x1000, 0x100)}, {Stored(0x1000, 0x100)}) == ComputeHazard::WriteAfterWrite);
    CHECK(After({W(0x1000, 0x100)}, {Stored(0x1000, 0x100)}) == ComputeHazard::WriteAfterWrite);

    { // a read after write is named even when another overlap comes first
        ComputeHazards h;
        Dispatch(h, {W(0x1000, 0x10), W(0x2000, 0x10)});
        const auto v = h.Judge({W(0x1000, 0x10), R(0x2000, 0x10)}, Rule::All);
        CHECK(v.hazard == ComputeHazard::ReadAfterWrite && v.is.lo == 0x2000);
    }
    { // ranges that only touch do not overlap, on either side
        ComputeHazards h;
        Dispatch(h, {W(0x1000, 0x100)});
        CHECK(!h.Judge({R(0x1100, 0x100)}).NeedsBarrier());
        CHECK(!h.Judge({R(0xf00, 0x100)}).NeedsBarrier());
        CHECK(h.Judge({R(0xf00, 0x101)}).NeedsBarrier());
        CHECK(h.Judge({R(0, 0x100000)}).NeedsBarrier()); // and one around it does
    }
    { // any access of the dispatch counts, and every dispatch since the last barrier
        ComputeHazards h;
        CHECK(!Dispatch(h, {R(0x9000, 0x10), W(0x1000, 0x10)}));
        CHECK(!Dispatch(h, {W(0x2000, 0x10)}));
        CHECK(!Dispatch(h, {W(0x3000, 0x10)}));
        CHECK(Dispatch(h, {R(0x5000, 0x10), R(0x9000, 0x10), R(0x1000, 0x10)}));
    }
    { // a barrier orders what came before it; the dispatch that got it counts for later ones
        ComputeHazards h;
        Dispatch(h, {W(0x1000, 0x10)});
        CHECK(Dispatch(h, {R(0x1000, 0x10), W(0x2000, 0x10)}));
        CHECK(!h.Judge({R(0x1000, 0x10)}).NeedsBarrier());
        CHECK(Dispatch(h, {R(0x2000, 0x10)}));
        h.Barrier(); // the guest's own, or another encoder
        CHECK(h.Size() == 0 && !h.Judge({W(0x2000, 0x10)}, Rule::All).NeedsBarrier());
    }
    { // one dispatch that reads and writes a range does not conflict with itself
        ComputeHazards h;
        CHECK(!h.Judge({R(0x1000, 0x10), W(0x1000, 0x10)}, Rule::All).NeedsBarrier());
    }
    { // many dispatches that write one pool: no barrier under Data, one each under All
        ComputeHazards d, a;
        int nd = 0, na = 0;
        for (int i = 0; i < 100; ++i) {
            nd += Dispatch(d, {R(0x100000 + (uint64_t)i * 0x100, 0x100), W(0x1000, 0x1000)}, Rule::Data);
            na += Dispatch(a, {R(0x100000 + (uint64_t)i * 0x100, 0x100), W(0x1000, 0x1000)}, Rule::All);
        }
        CHECK(nd == 0 && na == 99);
    }
    { // a long list ends in a barrier without an overlap
        ComputeHazards h;
        for (uint64_t i = 0; i <= ComputeHazards::kMax; ++i) CHECK(!Dispatch(h, {R(i * 0x100, 0x10)}));
        const auto v = h.Judge({R(0x900000, 0x10)});
        CHECK(v.full && v.hazard == ComputeHazard::None && v.NeedsBarrier());
    }
    printf("[compute-hazard] all passed\n");
    return 0;
}
