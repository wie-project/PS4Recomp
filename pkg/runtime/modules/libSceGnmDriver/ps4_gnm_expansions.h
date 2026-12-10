// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - what the capture and expansion vertex shaders of a vertex shader came out as
 * (ps4_gnm_rectlist.h), kept across sessions.
 *
 * A draw whose pixel shader reads parameters per vertex needs such a pair. Making the two Metal texts
 * takes the translator about a millisecond, on the command processor's thread; the first frame of a
 * scene meets hundreds. When their libraries are in the library store already, the texts are made for
 * nothing but their hashes: these are kept here, with the little else a draw needs to know.
 *
 * File: records of a fixed size, only ever appended to, in the directory of the translation cache (one
 * per build of the translator and its settings, whose texts they are). A record is whole or ignored.
 * Wrong or missing ones cost nothing but the time: the text is made then.
 */
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps4gnm_expansions {

// A text as the library store names it.
struct Text {
    uint64_t h1 = 0, h2 = 0, len = 0;
    bool operator==(const Text& o) const { return h1 == o.h1 && h2 == o.h2 && len == o.len; }
};

// The vertex shader, by its own text, and what the pixel shader reads (gcn_shader_info). triangles: 1 for a
// pair of gcn_shader_vertex_params_msl, 0 for one of gcn_shader_rectlist_msl.
struct Key {
    Text vs;
    uint64_t locations = 0;
    uint32_t barycentrics = 0, triangles = 0;
    bool operator==(const Key& o) const {
        return vs == o.vs && locations == o.locations && barycentrics == o.barycentrics && triangles == o.triangles;
    }
};

struct Pair {
    Text capture, expand;
    uint32_t vertex_stride = 0, capture_slot = 0, params_slot = 0, reserved = 0;
    bool operator==(const Pair& o) const {
        return capture == o.capture && expand == o.expand && vertex_stride == o.vertex_stride &&
               capture_slot == o.capture_slot && params_slot == o.params_slot;
    }
};

struct Record {
    char magic[8];
    Key key;
    Pair pair;
    uint64_t check; // Hash of everything before it
};
static_assert(sizeof(Key) == 40 && sizeof(Pair) == 64 && sizeof(Record) == 120, "file layout");
inline constexpr char kMagic[8] = {'P', 'S', '4', 'X', 'P', 'N', '1', 0};

inline uint64_t Hash(const void* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ ((const uint8_t*)p)[i]) * 1099511628211ull;
    return h;
}

class Table {
  public:
    // Reads the file, if there is one; pairs are added to it from now on. How many there are.
    size_t Open(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu_);
        path_ = path;
        map_.clear();
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 0;
        std::vector<uint8_t> b;
        if (struct stat st; fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (64 << 20)) b.resize((size_t)st.st_size);
        size_t got = 0;
        while (got < b.size()) {
            const ssize_t r = read(fd, b.data() + got, b.size() - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        for (size_t at = 0; at + sizeof(Record) <= got; at += sizeof(Record)) {
            Record r;
            memcpy((void*)&r, b.data() + at, sizeof(r));
            if (Whole(r)) map_[r.key] = r.pair;
        }
        // half a record of a process that was killed: the next one starts where it did
        if (got % sizeof(Record) != 0 && truncate(path.c_str(), (off_t)(got - got % sizeof(Record))) != 0) path_.clear();
        return map_.size();
    }

    bool Find(const Key& k, Pair* out) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(k);
        if (it == map_.end()) return false;
        *out = it->second;
        return true;
    }

    // The pair of k; written to the file if it is news.
    void Put(const Key& k, const Pair& p) {
        std::lock_guard<std::mutex> lk(mu_);
        auto [it, first] = map_.try_emplace(k, p);
        if (!first && it->second == p) return;
        it->second = p;
        if (path_.empty()) return;
        Record r;
        memset((void*)&r, 0, sizeof(r));
        memcpy(r.magic, kMagic, sizeof(kMagic));
        r.key = k;
        r.pair = p;
        r.check = Hash(&r, offsetof(Record, check));
        // one write: whole, also beside another process's
        const int fd = open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) return;
        const ssize_t w = write(fd, &r, sizeof(r));
        (void)w;
        close(fd);
    }

    size_t Size() {
        std::lock_guard<std::mutex> lk(mu_);
        return map_.size();
    }

  private:
    static bool Whole(const Record& r) {
        return memcmp(r.magic, kMagic, sizeof(kMagic)) == 0 && r.check == Hash(&r, offsetof(Record, check));
    }
    struct Hasher {
        size_t operator()(const Key& k) const {
            return (size_t)(k.vs.h1 ^ k.vs.h2 * 0x9e3779b97f4a7c15ull ^ k.locations * 0xbf58476d1ce4e5b9ull ^
                            (uint64_t)k.barycentrics << 32 ^ k.triangles);
        }
    };
    std::mutex mu_;
    std::string path_;
    std::unordered_map<Key, Pair, Hasher> map_;
};

} // namespace ps4gnm_expansions
