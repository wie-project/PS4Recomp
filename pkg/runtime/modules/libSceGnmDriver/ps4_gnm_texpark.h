// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - parked sampled textures (PS4_GNM_TEX_VOLATILE, default off).
//
// A sampled texture is a copy of guest memory: it can always be made again. When the cache evicts one
// (EvictSampled: over its budget, or unused), PS4_GNM_TEX_VOLATILE keeps the texture object, marks it
// MTLPurgeableStateVolatile and parks it here instead of freeing it. A volatile texture is not counted in the
// process's footprint and macOS may drop its pages at once under memory pressure, without swapping them. The next
// lookup of the same image takes it back (NonVolatile): if the system emptied it, it is uploaded again (a
// re-creation, counted); if not, the usual guest-digest check decides whether it needs an upload at all.
// Any known write over a parked texture's guest range drops it (InvalidateRange / InvalidateWrites / MarkStale),
// so a parked texture never misses an invalidation a cached one would have seen.
// Word: PS4_GNM_TEX_VOLATILE = 0/unset/junk off, 1 = on with a 2048 MiB cap of parked bytes, N = on with an N MiB
// cap (64..65536). Over the cap the oldest parked textures are freed.
// Pure C++ (no Metal): the list is generic over the parked item (tests/gnmdriver/texpark_unit.cpp).
#ifndef PS4_GNM_TEXPARK_H
#define PS4_GNM_TEXPARK_H

#include <stdint.h>
#include <stdlib.h>

#include <iterator>
#include <map>
#include <vector>

namespace ps4gnm_texpark {

constexpr uint64_t kDefaultCapMb = 2048;

// Parked-bytes cap from the word; 0 = off.
inline uint64_t CapBytes(const char* word) {
    if (!word || !*word) return 0;
    char* end = nullptr;
    const unsigned long long v = strtoull(word, &end, 10);
    if (!end || *end) return 0;
    if (v == 1) return kDefaultCapMb << 20;
    if (v < 64 || v > 65536) return 0;
    return (uint64_t)v << 20;
}

template <class T>
class ParkList {
public:
    struct Item {
        T item;
        uint64_t size = 0;  // guest bytes covered (for overlap)
        uint64_t bytes = 0; // allocated bytes (for the cap)
        uint64_t order = 0;
    };
    using ByAddr = std::multimap<uint64_t, Item>;

    void Park(uint64_t addr, uint64_t size, uint64_t bytes, T item) {
        auto it = by_addr_.emplace(addr, Item{item, size, bytes, next_order_});
        by_order_.emplace(next_order_++, it);
        bytes_ += bytes;
        if (size > max_size_) max_size_ = size;
    }
    // Takes the first parked item at addr that `match` accepts (out of the list); false if none.
    template <class Match>
    bool Take(uint64_t addr, Match match, T* out) {
        auto r = by_addr_.equal_range(addr);
        for (auto it = r.first; it != r.second; ++it)
            if (match(it->second.item)) {
                *out = it->second.item;
                Erase(it);
                return true;
            }
        return false;
    }
    // Removes every parked item whose guest range overlaps [addr, addr + size); appends them to out.
    void TakeOverlapping(uint64_t addr, uint64_t size, std::vector<T>* out) {
        if (by_addr_.empty() || size == 0) return;
        const uint64_t end = addr + size;
        auto it = by_addr_.lower_bound(addr > max_size_ ? addr - max_size_ : 0);
        while (it != by_addr_.end() && it->first < end) {
            if (it->first + it->second.size > addr) {
                out->push_back(it->second.item);
                it = Erase(it);
            } else {
                ++it;
            }
        }
    }
    // Removes the oldest items until the parked bytes are <= cap; appends them to out.
    void Trim(uint64_t cap, std::vector<T>* out) {
        while (bytes_ > cap && !by_order_.empty()) {
            auto o = by_order_.begin();
            out->push_back(o->second->second.item);
            Erase(o->second);
        }
    }
    // Everything (out of the list).
    void TakeAll(std::vector<T>* out) { Trim(0, out); }
    uint64_t Bytes() const { return bytes_; }
    size_t Count() const { return by_addr_.size(); }

private:
    typename ByAddr::iterator Erase(typename ByAddr::iterator it) {
        bytes_ -= it->second.bytes;
        by_order_.erase(it->second.order);
        return by_addr_.erase(it);
    }
    ByAddr by_addr_;
    std::map<uint64_t, typename ByAddr::iterator> by_order_;
    uint64_t bytes_ = 0, max_size_ = 0, next_order_ = 1;
};

} // namespace ps4gnm_texpark

#endif // PS4_GNM_TEXPARK_H
