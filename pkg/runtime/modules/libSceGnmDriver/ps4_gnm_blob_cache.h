// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - compressed copies of small files in memory (PS4_GNM_GCN_RAM_MB).
 *
 * A new area asks for hundreds of shader translations within one frame, each a file of some
 * 50 KB read on the command processor's thread: 0.03 ms each from the file cache, 0.3 to 1 ms
 * from the disk when a game that fills the memory has pushed them out of it. The files are text:
 * they compress to about a quarter, all of a title's to some 60 MB, and one is back in 0.05 ms.
 * The copies are wired (as far as the system allows it): memory that is idle for minutes is what
 * the system compresses or swaps out first.
 */
#pragma once

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <zlib.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps4gnm_blob_cache {

class Cache {
  public:
    Cache() = default;
    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;
    ~Cache() {
        for (const Chunk& c : chunks_) munmap(c.p, c.size);
    }

    // Nothing is kept before this, or with 0. Before the first Put.
    void SetLimit(size_t bytes) { limit_ = bytes; }
    bool Enabled() const { return limit_ != 0; }

    // Keeps a copy of data under `name` (the first one wins). False: not kept (off, the limit is
    // reached, or it does not compress). Any thread.
    bool Put(const std::string& name, const void* data, size_t size) {
        if (!limit_ || !size || size > kMaxBlob) return false;
        std::vector<uint8_t> packed(size);
        uLongf n = (uLongf)size; // no room for more: what does not compress is an error
        if (compress2(packed.data(), &n, (const Bytef*)data, (uLong)size, 6) != Z_OK || n >= size) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (blobs_.count(name)) return true;
        uint8_t* to = Room(n);
        if (!to) return false;
        memcpy(to, packed.data(), n);
        blobs_[name] = {to, (uint32_t)n, (uint32_t)size};
        raw_ += size;
        return true;
    }

    // The data kept under `name`, into *out. False: none. Any thread.
    bool Get(const std::string& name, std::vector<uint8_t>* out) {
        if (!limit_) return false;
        Blob b;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = blobs_.find(name);
            if (it == blobs_.end()) return false;
            b = it->second;
        }
        // a blob never changes or moves once it is kept
        out->resize(b.size);
        uLongf n = b.size;
        return uncompress(out->data(), &n, b.p, b.packed) == Z_OK && n == b.size;
    }

    struct Stats {
        size_t blobs = 0, raw = 0; // kept, and their bytes uncompressed
        size_t bytes = 0;          // memory taken
    };
    Stats Get() {
        std::lock_guard<std::mutex> lk(mu_);
        return {blobs_.size(), raw_, mapped_};
    }

  private:
    static constexpr size_t kChunk = 4u << 20;
    static constexpr size_t kMaxBlob = kChunk;
    struct Chunk {
        void* p;
        size_t size;
    };
    struct Blob {
        const uint8_t* p = nullptr;
        uint32_t packed = 0, size = 0;
    };

    // n bytes (n < kChunk) in the last chunk, or in a new one. mu_ held.
    uint8_t* Room(size_t n) {
        if (chunks_.empty() || used_ + n > kChunk) {
            if (mapped_ + kChunk > limit_) return nullptr;
            void* p = mmap(nullptr, kChunk, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (p == MAP_FAILED) return nullptr;
            mlock(p, kChunk); // best effort
            chunks_.push_back({p, kChunk});
            mapped_ += kChunk;
            used_ = 0;
        }
        uint8_t* at = (uint8_t*)chunks_.back().p + used_;
        used_ += n;
        return at;
    }

    size_t limit_ = 0;
    std::mutex mu_;
    std::unordered_map<std::string, Blob> blobs_;
    std::vector<Chunk> chunks_;
    size_t used_ = 0; // of the last chunk
    size_t mapped_ = 0, raw_ = 0;
};

} // namespace ps4gnm_blob_cache
