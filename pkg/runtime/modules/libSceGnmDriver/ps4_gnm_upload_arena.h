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
    };
    std::vector<Chunk> cur;
    // How often a command buffer took the chunks of cur (Take): memory allocated before belongs to
    // that command buffer and is reused once it completed, so commands of a later one must not use it.
    uint64_t taken = 0;
    std::mutex free_mu;
    std::vector<id<MTLBuffer>> free_list;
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
            if (o + size <= c.buf.length) {
                c.used = o + size;
                *out = c.buf;
                *off = o;
                *ptr = (uint8_t*)c.buf.contents + o;
                return true;
            }
        }
        id<MTLBuffer> b = nil;
        if (size <= kChunk) {
            std::lock_guard<std::mutex> lk(free_mu);
            if (!free_list.empty()) {
                b = free_list.back();
                free_list.pop_back();
            }
        }
        if (!b) {
            b = [dev newBufferWithLength:std::max(size, kChunk) options:MTLResourceStorageModeShared];
            if (b) ++made, made_bytes += b.length;
            if (b && on_new) on_new(b);
        }
        if (!b) return false;
        cur.push_back({b, size});
        *out = b;
        *off = 0;
        *ptr = b.contents;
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
        if (b.length != kChunk || free_list.size() >= keep.load(std::memory_order_relaxed)) return false;
        free_list.push_back(b);
        return true;
    }
};

} // namespace ps4draw
