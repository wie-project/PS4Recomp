// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - PS4_GNM_FILL_HLE=3 (debug, ps4_gnm_draw.mm: CheckFill): the picture is made as without
// PS4_GNM_FILL_HLE, with every drain, and what PS4_GNM_FILL_HLE=1 would have used instead is compared
// with it.
#ifndef PS4_GNM_FILL_CHECK_H
#define PS4_GNM_FILL_CHECK_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <vector>

namespace ps4gnm {

// A dword of a table that is not what the CP would have used.
struct GnmFillDiff {
    uint64_t addr;
    uint32_t now;    // after the drain
    uint32_t used;   // what the CP would have used
    uint32_t before; // what guest memory held when the CP read it
    bool FromFill() const { return used != before; } // a known fill's value, not what memory held
};

// Compares guest [addr, addr + size) as the CP would have used it (fills laid over), as memory was
// then, and as it is after the drain. f(GnmFillDiff) for each dword that differs; their number.
// A last part of less than a dword counts as one with zeros above.
template <class F>
uint32_t GnmFillDiffs(uint64_t addr, size_t size, const uint8_t* used, const uint8_t* before, const uint8_t* now, F&& f) {
    uint32_t n = 0;
    for (size_t at = 0; at < size; at += 4) {
        const size_t part = std::min<size_t>(4, size - at);
        GnmFillDiff d{addr + at, 0, 0, 0};
        memcpy(&d.now, now + at, part);
        memcpy(&d.used, used + at, part);
        memcpy(&d.before, before + at, part);
        if (d.now == d.used) continue;
        ++n;
        f(d);
    }
    return n;
}

// GPU writes that were still pending when a drain was made that only fills asked for: without that
// drain they would go on pending for a while (max_age). Encoder thread.
class GnmSparedWrites {
public:
    struct Range {
        uint64_t addr, size, ns;
    };
    void Add(uint64_t addr, uint64_t size, uint64_t ns) {
        if (size) r_.push_back({addr, size, ns});
    }
    // Another drain, or one that would be made without the fills too: nothing is pending after it.
    void Clear() { r_.clear(); }
    // One that overlaps [addr, addr + size) and would still be pending at `ns`. Drops those that would not.
    const Range* Find(uint64_t addr, uint64_t size, uint64_t ns, uint64_t max_age) {
        r_.erase(std::remove_if(r_.begin(), r_.end(), [&](const Range& r) { return ns - r.ns > max_age; }), r_.end());
        for (const Range& r : r_)
            if (r.addr < addr + size && addr < r.addr + r.size) return &r;
        return nullptr;
    }
    size_t Size() const { return r_.size(); }

private:
    std::vector<Range> r_;
};

} // namespace ps4gnm

#endif // PS4_GNM_FILL_CHECK_H
