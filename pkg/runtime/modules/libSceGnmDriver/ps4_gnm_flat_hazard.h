// Which shader data the CP read too early (ResolveFlatHazards in ps4_gnm_draw.mm), the pure part; host test
// tests/gnmdriver/flat_hazard_unit.cpp.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

// A draw's or dispatch's flattened reads that GPU work the CP could not have seen writes (hit), the first of them,
// and whether one of those writes, of any read of any stage, has not completed yet (pending). A hit needs the data
// read again; only a pending one needs the GPU drained first. Every overlapping read counts for `pending`: all stages
// are read again after one hit, so a completed write of one read must not hide a pending write of another.
struct FlatHazard {
    bool hit = false, pending = false;
    uint32_t stage = 0; // of the first hit
    std::array<uint64_t, 2> read{};
};

// st[k].s (null: no such stage) and st[k].reads (pointer to a vector of {address, size}, may be null).
// overlaps(address, size, &newest): whether such a write overlaps the range; `newest` gets the newest of their
// command buffers (UINT64_MAX: the open one). done: every command buffer up to it has completed.
template <class Stage, class Overlaps>
FlatHazard JudgeFlatHazard(const Stage* st, uint32_t n, uint64_t done, Overlaps&& overlaps) {
    FlatHazard r;
    for (uint32_t k = 0; k < n; ++k) {
        if (!st[k].s || !st[k].reads) continue;
        for (const std::array<uint64_t, 2>& read : *st[k].reads) {
            uint64_t newest = 0;
            if (!overlaps(read[0], read[1], &newest)) continue;
            if (!r.hit) {
                r.hit = true;
                r.stage = k;
                r.read = read;
            }
            if (newest > done) { // UINT64_MAX included
                r.pending = true;
                return r;
            }
        }
    }
    return r;
}
