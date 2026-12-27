// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - quick answers to checks the encoder makes for every draw (ps4_gnm_draw.mm). Each is
// exact: it answers only where the full check is known to come to the same result.
#ifndef PS4_GNM_QUICK_CHECKS_H
#define PS4_GNM_QUICK_CHECKS_H

#include <stdint.h>

#include <algorithm>
#include <vector>

namespace ps4gnm {

// Ranges that were looked up among the GPU's writes (GnmPendingWrites::OverlapsAfter) and not found.
// Not finding one lasts until the next write is noted, if the snapshot does not go back: a write
// only ever goes from open to committed to completed, and a newer snapshot counts fewer of them.
// (Finding one does not last: it may complete.) `version`: counts the writes noted.
class GnmCleanRanges {
public:
    bool Knows(uint64_t addr, uint64_t size, uint64_t version, uint64_t snap) const {
        const Slot& s = slots_[Index(addr, size)];
        return s.addr == addr && s.size == size && s.version == version && s.snap <= snap;
    }
    void Note(uint64_t addr, uint64_t size, uint64_t version, uint64_t snap) {
        slots_[Index(addr, size)] = {addr, size, version, snap};
    }

private:
    static constexpr uint32_t kBits = 11;
    struct Slot {
        uint64_t addr = 0, size = 0, version = UINT64_MAX, snap = UINT64_MAX;
    };
    static size_t Index(uint64_t addr, uint64_t size) {
        uint64_t h = (addr ^ (size << 40)) * 0x9e3779b97f4a7c15ull;
        return (size_t)(h >> (64 - kBits));
    }
    std::vector<Slot> slots_ = std::vector<Slot>((size_t)1 << kBits);
};

// What a pass's attachments cover at most, from the first byte to the last. Where that is not
// touched, none of them is (an attachment of size 0 counts as one byte, one at address 0 as none).
struct GnmAttachmentSpan {
    uint64_t lo = UINT64_MAX, hi = 0;
    void Add(uint64_t addr, uint64_t size) {
        if (!addr) return;
        lo = std::min(lo, addr);
        hi = std::max(hi, addr + std::max<uint64_t>(size, 1));
    }
    bool MayTouch(uint64_t addr, uint64_t end) const { return addr < hi && end > lo; }
};

// A shader stage's data that is read from guest memory again, maybe more than once: whether it still
// is what something was made from (its permutation chosen, its images decoded), so that this need not
// be made again. It may point into the data, so the data must not have moved either.
class GnmReread {
public:
    // Null: nothing is known to be made from it.
    void Begin(const std::vector<uint32_t>* data) {
        same_ = data != nullptr;
        if (!same_) return;
        at_ = data->data();
        was_ = *data;
    }
    // After each reading. Once it was not the same it stays so: what was made from a value in between
    // has to be made again, also when the first one is back.
    bool Again(const std::vector<uint32_t>& data) { return same_ = same_ && data.data() == at_ && data == was_; }
    bool Same() const { return same_; }

private:
    bool same_ = false;
    const uint32_t* at_ = nullptr;
    std::vector<uint32_t> was_;
};

} // namespace ps4gnm

#endif // PS4_GNM_QUICK_CHECKS_H
