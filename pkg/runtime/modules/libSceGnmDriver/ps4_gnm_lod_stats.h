// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The texture-detail report (PM4 GET_LOD_STATS, 0x8E).
 *
 * A title that streams its textures sets bit 20 of a texture descriptor's dword 6 and a counter bank (bits 12-19) there,
 * draws, and asks for the report: per bank, the finest level the texture units used and how often. From that it loads the
 * next finer level or drops one. Without the report every texture stays at the size it was first loaded at (256 x 256).
 *
 *   PS4_GNM_LOD_STATS=<texels>   off unless set: textures are asked for up to this size (largest edge, e.g. 512)
 *   PS4_GNM_LOD_STATS_MB=<n>     no more is asked for once the streamed textures in use would pass n MiB (default 512)
 *
 * The real counters measure what each pixel sampled. We only know which textures were bound, so this is a policy: a bound
 * texture that is coarser than the limit is reported as used at its finest loaded level (the title then loads one more), a
 * bound one at the limit as that level with a use count of 0 (the title keeps it), any other bank as not used (15).
 *
 * The report, at address + 0x40: 256 entries of 8 bytes, level in bits 56-59, use count in bits 32-55; the same again at
 * + 0x840, the title reads the two in turn.
 */
#ifndef PS4_GNM_LOD_STATS_H
#define PS4_GNM_LOD_STATS_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ps4gnm_lod {

inline constexpr uint32_t kBanks = 256, kHeader = 0x40, kNotUsed = 15;

// GET_LOD_STATS: {size - 32, address >> 6, bits 38-39 of the address in bits 0-1}
inline uint64_t ReportAddress(const uint32_t* payload) {
    return ((uint64_t)payload[1] << 6) | ((uint64_t)(payload[2] & 3) << 38);
}
inline uint32_t ReportSize(const uint32_t* payload) { return payload[0] + 32; }

inline bool Counted(const uint32_t t[8]) { return (t[6] >> 20) & 1; }

struct Texture {
    uint32_t width, height, level, last; // full size; finest and coarsest level loaded
    uint64_t address, bytes;             // bytes: of the loaded levels
};
inline Texture Decode(const uint32_t t[8]) {
    Texture r;
    r.width = (t[2] & 0x3FFF) + 1;
    r.height = ((t[2] >> 14) & 0x3FFF) + 1;
    r.level = (t[3] >> 12) & 15;
    r.last = (t[3] >> 16) & 15;
    r.address = ((uint64_t)t[0] | ((uint64_t)(t[1] & 0x3F) << 32)) << 8;
    const uint32_t fmt = (t[1] >> 20) & 0x3F;
    const uint32_t bits = fmt == 35 || fmt == 38 ? 4 : fmt >= 36 && fmt <= 41 ? 8 : 32; // BC1 / BC4, other BC, the rest
    const uint64_t w = std::max(1u, r.width >> r.level), h = std::max(1u, r.height >> r.level);
    r.bytes = w * h * bits / 8 * 4 / 3; // with the coarser levels
    return r;
}

class Stats {
public:
    Stats(uint32_t max_texels, uint64_t budget) : max_texels_(max_texels), budget_(budget) {}

    // A draw or dispatch binds the texture `t` (counter enabled).
    void Bound(const uint32_t t[8]) {
        const Texture x = Decode(t);
        std::lock_guard<std::mutex> lk(m_);
        Bank& b = bank_[(t[6] >> 12) & 0xFF];
        if (b.binds == 0 || b.level > x.level) b.level = x.level;
        // an old copy of a descriptor can name a bank that another texture has now: the one that may grow wins
        b.grow = b.grow || Grows(x);
        b.more = std::max(b.more, x.bytes * 3);
        b.binds++;
        Use& u = in_use_[x.address];
        total_ += x.bytes - u.bytes;
        u = {x.bytes, reports_};
    }

    // The report of everything bound since the last one; `size`: of the buffer the packet names.
    std::vector<uint32_t> Report(uint32_t size) {
        std::lock_guard<std::mutex> lk(m_);
        std::vector<uint32_t> out(kBanks * 2, 0);
        marked_ = asked_ = 0;
        uint64_t room = total_ < budget_ ? budget_ - total_ : 0;
        for (uint32_t i = 0; i < kBanks; i++) {
            Bank& b = bank_[i];
            uint32_t level = kNotUsed, count = 0;
            if (b.binds) {
                level = std::min(b.level, kNotUsed - 1);
                marked_++;
                if (b.grow && b.more <= room) {
                    room -= b.more;
                    count = std::min(b.binds << 8, 0xFFFFFFu);
                    asked_++;
                }
            }
            out[i * 2 + 1] = level << 24 | count;
            b = Bank{};
        }
        if (++reports_ % 64 == 0) Forget();
        const uint32_t copies = size >= kHeader + kBanks * 16 ? 2 : size >= kHeader + kBanks * 8 ? 1 : 0;
        if (copies == 2) out.insert(out.end(), out.begin(), out.begin() + kBanks * 2);
        if (copies == 0) out.clear();
        return out;
    }

    uint64_t reports() const { return reports_; }
    uint32_t marked() const { return marked_; } // banks in use in the last report
    uint32_t asked() const { return asked_; }   // of those, asked to grow
    uint64_t bytes() const { return total_; }   // of the streamed textures in use
    size_t textures() const { return in_use_.size(); }

private:
    struct Bank {
        uint32_t binds = 0, level = kNotUsed;
        bool grow = false;
        uint64_t more = 0; // memory one finer level takes
    };
    struct Use {
        uint64_t bytes = 0, report = 0;
    };
    bool Grows(const Texture& x) const {
        return x.level > 0 && std::max(x.width, x.height) >> (x.level - 1) <= max_texels_;
    }
    // Textures not bound with a counter for 600 reports (~20 s) do not count any more.
    void Forget() {
        for (auto it = in_use_.begin(); it != in_use_.end();) {
            if (it->second.report + 600 < reports_) {
                total_ -= it->second.bytes;
                it = in_use_.erase(it);
            } else {
                ++it;
            }
        }
    }

    const uint32_t max_texels_;
    const uint64_t budget_;
    std::mutex m_;
    Bank bank_[kBanks];
    std::unordered_map<uint64_t, Use> in_use_;
    uint64_t total_ = 0, reports_ = 0;
    uint32_t marked_ = 0, asked_ = 0;
};

// The driver's one, null when the switch is off.
inline Stats* Get() {
    static Stats* const s = [] {
        const char* e = getenv("PS4_GNM_LOD_STATS");
        const uint32_t texels = e ? (uint32_t)strtoul(e, nullptr, 10) : 0;
        const char* mb = getenv("PS4_GNM_LOD_STATS_MB");
        const uint64_t budget = (mb ? strtoull(mb, nullptr, 10) : 512) << 20;
        return texels ? new Stats(texels, budget) : nullptr;
    }();
    return s;
}

} // namespace ps4gnm_lod

#endif
