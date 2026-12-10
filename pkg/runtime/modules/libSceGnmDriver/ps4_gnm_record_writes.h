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

#include <mutex>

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

} // namespace ps4gnm

#endif // PS4_GNM_RECORD_WRITES_H
