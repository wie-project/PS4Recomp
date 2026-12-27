// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - whether GPU work that is queued, encoded or in flight writes a small range of guest
// memory, answered on the CP thread without waiting for the encoder thread (IndirectRecordSettled in
// ps4_gnm_draw.mm: an indirect draw's record whose CPU copy is what the GPU would read).
//
// GPU work writing guest memory is known at two moments:
//   queued:  the CP hands a dispatch or DMA to the encoder and knows the buffers it writes
//            (GnmQueuedWrites, CP thread only);
//   encoded: the encoder notes every write as it encodes it (GnmSharedPendingWrites: the encoder's
//            own index, which the CP may ask under its lock).
// A write leaves the first once the encoder has run every job queued up to it, by which time it is in
// the second; it leaves the second when its command buffer has completed. So the CP reads the
// encoder's job count and the completed seq first and asks the second index afterwards.
#ifndef PS4_GNM_RECORD_WRITES_H
#define PS4_GNM_RECORD_WRITES_H

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ps4_gnm_pending_writes.h"

namespace ps4gnm {

// GnmPendingWrites with one owner thread (the encoder: the only one that changes it, so its own
// queries take no lock) that another thread may ask.
class GnmSharedPendingWrites {
public:
    using Range = GnmPendingWrites::Range;
    void Note(uint64_t addr, uint64_t size, uint64_t epoch, int tgt = 0) {
        std::lock_guard<std::mutex> lk(mu_);
        w_.Note(addr, size, epoch, tgt);
    }
    void Commit(uint64_t seq, int tgt = 0) {
        std::lock_guard<std::mutex> lk(mu_);
        w_.Commit(seq, tgt);
    }
    void Prune(uint64_t done) {
        std::lock_guard<std::mutex> lk(mu_);
        w_.Prune(done);
    }
    bool Empty() const { return w_.Empty(); }
    bool Overlaps(uint64_t addr, uint64_t size, Range* hit = nullptr) const { return w_.Overlaps(addr, size, hit); }
    // Any thread: a write to [addr, addr + size) in an open command buffer, or in one committed
    // after seq `done` (the last completed one).
    bool OverlapsShared(uint64_t addr, uint64_t size, uint64_t done) const {
        std::lock_guard<std::mutex> lk(mu_);
        return w_.AnyAfter(addr, size, done);
    }

private:
    mutable std::mutex mu_;
    GnmPendingWrites w_;
};

// The writes of work the CP queued. Jobs are counted: Note comes before its job is pushed, and the
// next call's `pushed` (the jobs pushed so far, read after that push) is at least the job's number.
// `done`: the jobs the encoder has finished.
class GnmQueuedWrites {
public:
    void Note(uint64_t addr, uint64_t size) { w_.Note(addr, size, ++epoch_); }
    // Whether a job that is not finished may write [addr, addr + size).
    bool Overlaps(uint64_t addr, uint64_t size, uint64_t pushed, uint64_t done) {
        w_.Commit(pushed);
        return !w_.Empty() && w_.AnyAfter(addr, size, done);
    }
    // Drops the writes of finished jobs (walks every range kept: once per submission).
    void Prune(uint64_t pushed, uint64_t done) {
        w_.Commit(pushed);
        w_.Prune(done);
    }
    size_t Size() const { return w_.Size(); }

private:
    GnmPendingWrites w_;
    uint64_t epoch_ = 0;
};

// Whether [addr, addr + size) may touch a marked page of a map of 4 KiB guest pages, a bit each, 64
// to a word (false: certainly not). No map, or an address past its end: it may.
inline bool GnmMayTouchMarked(const std::atomic<uint64_t>* map, uint64_t words, uint64_t addr, uint64_t size) {
    if (!map) return true;
    const uint64_t last_byte = addr + (size ? size - 1 : 0);
    if (last_byte < addr) return true;
    const uint64_t first = addr >> 12, last = last_byte >> 12;
    for (uint64_t i = first >> 6; i <= last >> 6; ++i) {
        if (i >= words) return true;
        uint64_t m = ~0ull;
        if (i == first >> 6) m &= ~0ull << (first & 63);
        if (i == last >> 6) m &= ~0ull >> (63 - (last & 63));
        if (map[i].load(std::memory_order_relaxed) & m) return true;
    }
    return false;
}

// Queued GPU writes whose result the CP knows (a fill: KnownFill in ps4_gnm_draw.mm). The GPU does
// them, at their place in the command stream; the CP, which is ahead of the GPU, lays their values
// over what it reads from guest memory for the work after them, and nobody has to wait. Guest memory
// itself is never changed here, so work before such a write still finds what it should.
// A write is dropped once the GPU has done it: guest memory has it then, or something newer.
// CP thread, but for Write::seq.
class GnmKnownWrites {
public:
    struct Write {
        uint64_t addr = 0; // of words[0], a multiple of 4
        std::vector<uint32_t> words;
        uint64_t number = 0; // counted by Note
        // set by the encoder once it encoded the write: the newest command buffer that may hold it
        std::atomic<uint64_t> seq{0};
        uint64_t Bytes() const { return words.size() * 4; }
        bool Done(uint64_t completed) const {
            const uint64_t s = seq.load(std::memory_order_acquire);
            return s && s <= completed;
        }
    };

    std::shared_ptr<Write> Note(uint64_t addr, std::vector<uint32_t> words) {
        auto w = std::make_shared<Write>();
        w->addr = addr;
        w->words = std::move(words);
        w->number = ++noted_;
        if (w->words.empty()) return w;
        const uint64_t end = addr + w->Bytes();
        for (uint64_t p = addr >> kPageShift; p <= (end - 1) >> kPageShift; ++p) {
            auto& list = pages_[p];
            // older ones it covers are never seen again
            list.erase(std::remove_if(list.begin(), list.end(),
                                      [&](const auto& o) { return o->addr >= addr && o->addr + o->Bytes() <= end; }),
                       list.end());
            list.push_back(w);
            Hint(p) |= HintBit(p);
        }
        return w;
    }

    bool Empty() const { return pages_.empty(); }
    uint64_t Noted() const { return noted_; } // writes so far

    // The last write into [addr, addr + size) that the GPU has not done yet; null: none.
    std::shared_ptr<Write> Last(uint64_t addr, uint64_t size, uint64_t completed) const {
        std::shared_ptr<Write> last;
        if (!size) return last;
        for (uint64_t p = addr >> kPageShift; p <= (addr + size - 1) >> kPageShift; ++p) {
            if (!(hint_[(p >> 6) % kHintWords] & HintBit(p))) continue;
            const auto it = pages_.find(p);
            if (it == pages_.end()) continue;
            for (const auto& w : it->second)
                if (w->addr < addr + size && addr < w->addr + w->Bytes() && !w->Done(completed) &&
                    (!last || last->number < w->number))
                    last = w;
        }
        return last;
    }

    // dst holds guest [addr, addr + size) as it is in memory: lays the writes over it that the GPU
    // has not done yet (`completed`: the last completed command buffer), the older ones first.
    // Whether there were any.
    bool Apply(uint64_t addr, void* dst, uint64_t size, uint64_t completed) const {
        bool laid = false;
        if (!size || pages_.empty()) return laid;
        for (uint64_t p = addr >> kPageShift; p <= (addr + size - 1) >> kPageShift; ++p) {
            if (!(hint_[(p >> 6) % kHintWords] & HintBit(p))) continue;
            const auto it = pages_.find(p);
            if (it == pages_.end()) continue;
            const uint64_t from = std::max(addr, p << kPageShift), to = std::min(addr + size, (p + 1) << kPageShift);
            for (const auto& w : it->second) {
                const uint64_t a = std::max(from, w->addr), b = std::min(to, w->addr + w->Bytes());
                if (a >= b || w->Done(completed)) continue;
                memcpy((uint8_t*)dst + (a - addr), (const uint8_t*)w->words.data() + (a - w->addr), b - a);
                laid = true;
            }
        }
        return laid;
    }

    // Something the CP does not know wrote [addr, addr + size) after them: the writes there are no
    // longer laid over what it reads (it has to wait for the GPU then). How many.
    uint32_t Drop(uint64_t addr, uint64_t size) {
        std::unordered_set<const Write*> gone;
        if (!size || pages_.empty()) return 0;
        for (uint64_t p = addr >> kPageShift; p <= (addr + size - 1) >> kPageShift; ++p)
            if (const auto it = pages_.find(p); it != pages_.end())
                for (const auto& w : it->second)
                    if (w->addr < addr + size && addr < w->addr + w->Bytes()) gone.insert(w.get());
        if (gone.empty()) return 0;
        for (auto it = pages_.begin(); it != pages_.end();) {
            auto& list = it->second;
            list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& w) { return gone.count(w.get()) != 0; }), list.end());
            it = list.empty() ? pages_.erase(it) : std::next(it);
        }
        return (uint32_t)gone.size(); // (hint_ may say more than there is until the next Prune)
    }

    // Drops the writes the GPU has done (walks every one kept: once per submission).
    void Prune(uint64_t completed) {
        if (pages_.empty()) return;
        std::fill(std::begin(hint_), std::end(hint_), 0);
        for (auto it = pages_.begin(); it != pages_.end();) {
            auto& list = it->second;
            list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& w) { return w->Done(completed); }), list.end());
            if (list.empty()) {
                it = pages_.erase(it);
                continue;
            }
            Hint(it->first) |= HintBit(it->first);
            ++it;
        }
    }

private:
    uint64_t noted_ = 0;
    static constexpr uint32_t kPageShift = 12, kHintWords = 256;
    static uint64_t HintBit(uint64_t page) { return 1ull << (page & 63); }
    uint64_t& Hint(uint64_t page) { return hint_[(page >> 6) % kHintWords]; }
    uint64_t hint_[kHintWords] = {}; // a page with writes has its bit set: most reads are of other pages
    std::unordered_map<uint64_t, std::vector<std::shared_ptr<Write>>> pages_; // by guest page, oldest first
};

} // namespace ps4gnm

#endif // PS4_GNM_RECORD_WRITES_H
