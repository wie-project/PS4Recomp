// SPDX-License-Identifier: GPL-2.0-or-later
// Upload memory of the command buffer being recorded.
#pragma once

#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace ps4draw {

struct UploadArena {
    static const size_t kChunk = 4u << 20;
    struct Chunk {
        id<MTLBuffer> buf;
        size_t used;
        size_t length; // buf's
        uint8_t* contents;
    };
    std::vector<Chunk> cur;
    // How often a command buffer took the chunks of cur (Take): memory allocated before belongs to
    // that command buffer and is reused once it completed, so commands of a later one must not use it.
    uint64_t taken = 0;
    std::mutex free_mu;
    std::vector<id<MTLBuffer>> free_list;
    // Buffers of allocations larger than a chunk, kept for reuse like the chunks when more of those are
    // kept than kKeep: a frame's few large ones come again in the next.
    static constexpr size_t kBigKeep = 16, kBigKeepBytes = 256u << 20;
    std::vector<id<MTLBuffer>> free_big;
    // Free chunks kept for reuse. A game whose frames in flight upload more than this makes new
    // buffers all the time, and every first write or read of one costs the page faults of fresh memory.
    static constexpr size_t kKeep = 16;
    std::atomic<size_t> keep{kKeep};
    uint64_t made = 0, made_bytes = 0, used_bytes = 0; // buffers made, memory handed out (the encoder's)
    // residency (Metal 4, set by Init): a chunk made (on_new), dropped by the encoder while no
    // uncommitted work uses it (on_drop), or dropped by CommitDoneFn after the seq that used it
    // completed (on_retired)
    void (*on_new)(id<MTLBuffer>) = nullptr;
    void (*on_drop)(id<MTLBuffer>) = nullptr;
    void (*on_retired)(id<MTLBuffer>, uint64_t seq) = nullptr;

    bool Alloc(id<MTLDevice> dev, size_t size, size_t align, __strong id<MTLBuffer>* out, size_t* off,
               void** ptr) {
        if (size == 0) size = 4;
        used_bytes += size;
        if (!cur.empty()) {
            Chunk& c = cur.back();
            size_t o = (c.used + align - 1) & ~(align - 1);
            if (o + size <= c.length) {
                c.used = o + size;
                *out = c.buf;
                *off = o;
                *ptr = c.contents + o;
                return true;
            }
        }
        id<MTLBuffer> b = nil;
        const bool big = size > kChunk;
        {
            std::lock_guard<std::mutex> lk(free_mu);
            if (!big && !free_list.empty()) {
                b = free_list.back();
                free_list.pop_back();
            } else if (big) {
                // the smallest that holds it without wasting more than it uses
                size_t best = free_big.size();
                for (size_t i = 0; i < free_big.size(); ++i)
                    if (free_big[i].length >= size && free_big[i].length <= 2 * size &&
                        (best == free_big.size() || free_big[i].length < free_big[best].length))
                        best = i;
                if (best < free_big.size()) {
                    b = free_big[best];
                    free_big.erase(free_big.begin() + (ptrdiff_t)best);
                }
            }
        }
        if (!b) {
            b = [dev newBufferWithLength:std::max(size, kChunk) options:MTLResourceStorageModeShared];
            if (b) ++made, made_bytes += b.length;
            if (b && on_new) on_new(b);
        }
        if (!b) return false;
        uint8_t* const p = (uint8_t*)b.contents;
        // a large one goes before the chunk being filled, which goes on being filled
        cur.insert(big && !cur.empty() ? cur.end() - 1 : cur.end(), Chunk{b, size, b.length, p});
        *out = b;
        *off = 0;
        *ptr = p;
        return true;
    }

    // Hands the chunks of cur to the command buffer being committed.
    void Take(std::vector<id<MTLBuffer>>* chunks) {
        chunks->reserve(chunks->size() + cur.size());
        for (Chunk& c : cur) chunks->push_back(c.buf);
        cur.clear();
        ++taken;
    }
    // The end of a command buffer that had this chunk. False: not kept.
    bool Recycle(id<MTLBuffer> b) { // free_mu held
        const size_t n = keep.load(std::memory_order_relaxed);
        if (b.length > kChunk) {
            size_t held = b.length;
            for (id<MTLBuffer> f : free_big) held += f.length;
            if (n <= kKeep || free_big.size() >= kBigKeep || held > kBigKeepBytes) return false;
            free_big.push_back(b);
            return true;
        }
        if (b.length != kChunk || free_list.size() >= n) return false;
        free_list.push_back(b);
        return true;
    }
};

} // namespace ps4draw
