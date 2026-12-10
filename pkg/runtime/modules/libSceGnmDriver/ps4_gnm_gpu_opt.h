// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - switches for the GPU's share of the frame time, and the rules of lean texture usage.
//
// GpuOpt: PS4_GNM_GPU_OPT=<hex mask> turns switches on (unset: kGpuOptDefault).
// PS4_GNM_GPU_AB=<presents>:<hex mask>,<hex mask>...[@<first present>] (debug) uses the masks in turn,
// <presents> presents each, so that one run compares them in one place; before <first present> the
// first mask. The renderer's frame rate lines (PS4_GNM_FPS_EVERY) name the mask ("gpu 0x...").
#pragma once

#include <stdint.h>
#include <stdlib.h>

#include <atomic>
#include <unordered_map>
#include <vector>

namespace ps4gnm {

// Large 2D colour targets are made without MTLTextureUsagePixelFormatView (and ShaderWrite), which turn
// Apple's lossless compression off; one that needs a usage later is made again with it, once. (Depth
// targets keep theirs: no difference measured for Depth32Float_Stencil8, M6.)
constexpr uint32_t kGpuOptLeanTargets = 1;
// (2 was a capture barrier without resource alias visibility: dropped. Every Metal 4 barrier keeps
// that option, the guest memory's overlapping buffers read stale without it.)
// A render pass's vertex work does not wait for the fragment work of the passes before it unless it
// reads something that wrote: a texture that is a render target, or anything a fragment shader stored.
constexpr uint32_t kGpuOptEarlyVertex = 4;
// A draw that samples an attachment of the open pass which the pass has only loaded so far does not
// begin a new pass, and the pass does not store what it has not written (PassUse).
constexpr uint32_t kGpuOptReadOnly = 0x10;

constexpr uint32_t kGpuOptDefault = 0;

class GpuOpt {
public:
    static bool ParseMask(const char* s, uint32_t* out) {
        if (!s || !*s) return false;
        char* end = nullptr;
        const unsigned long long v = strtoull(s, &end, 16);
        if (*end || v > 0xFFFFFFFFull) return false;
        *out = (uint32_t)v;
        return true;
    }
    // false: not "<presents>:<mask>,<mask>...[@<first>]"; nothing changes then
    bool ParseAb(const char* s) {
        if (!s) return false;
        char* end = nullptr;
        const unsigned long long n = strtoull(s, &end, 10);
        if (end == s || *end != ':' || !n) return false;
        std::vector<uint32_t> arms;
        do {
            const char* m = end + 1;
            const unsigned long long v = strtoull(m, &end, 16);
            if (end == m || v > 0xFFFFFFFFull) return false;
            arms.push_back((uint32_t)v);
        } while (*end == ',');
        unsigned long long first = 0;
        if (*end == '@') {
            const char* f = end + 1;
            first = strtoull(f, &end, 10);
            if (end == f) return false;
        }
        if (*end || arms.size() < 2) return false;
        period_ = n;
        first_ = first;
        arms_ = arms;
        mask_.store(arms_[0], std::memory_order_relaxed);
        return true;
    }
    void Init(const char* opt, const char* ab) {
        uint32_t m = kGpuOptDefault;
        if (ParseMask(opt, &m)) mask_.store(m, std::memory_order_relaxed);
        ParseAb(ab);
    }
    // At present number `present` (from 0): the mask from here to the next present.
    void Present(uint64_t present) {
        if (arms_.empty()) return;
        const uint64_t i = present < first_ ? 0 : (present - first_) / period_ % arms_.size();
        mask_.store(arms_[i], std::memory_order_relaxed);
    }
    bool On(uint32_t bit) const { return mask_.load(std::memory_order_relaxed) & bit; }
    uint32_t Mask() const { return mask_.load(std::memory_order_relaxed); }
    bool Ab() const { return !arms_.empty(); }

private:
    std::atomic<uint32_t> mask_{kGpuOptDefault};
    uint64_t period_ = 0, first_ = 0;
    std::vector<uint32_t> arms_;
};
inline GpuOpt g_gpu_opt;

// What a GPU-owned surface needs beyond drawing and sampling it in its own format. Remembered per
// surface (guest address, format, size), so that one made again later has it from the start.
class TargetUsage {
public:
    enum : uint32_t { kFormatView = 1, kWrite = 2 };
    static uint64_t Key(uint64_t address, uint32_t format, uint32_t width, uint32_t height, uint32_t samples) {
        uint64_t h = address * 0x9E3779B97F4A7C15ull;
        for (uint64_t v : {(uint64_t)format, (uint64_t)width << 32 | height, (uint64_t)samples}) {
            h ^= v;
            h = (h ^ h >> 29) * 0xBF58476D1CE4E5B9ull;
        }
        return h ^ h >> 32;
    }
    // Notes that the surface needs `flags`; true if that is news.
    bool Need(uint64_t key, uint32_t flags) {
        uint32_t& f = need_[key];
        const bool news = flags & ~f;
        f |= flags;
        return news;
    }
    uint32_t Needed(uint64_t key) const {
        auto it = need_.find(key);
        return it == need_.end() ? 0 : it->second;
    }
    size_t Count() const { return need_.size(); }

private:
    std::unordered_map<uint64_t, uint32_t> need_;
};

// What the draws of the open render pass did to its attachments (kGpuOptReadOnly). An attachment
// that was loaded and not written since has in memory what it has in the tiles, so it can be sampled
// there, as long as no later draw of the pass writes it and the pass does not store it.
class PassUse {
public:
    // bits: colour attachments 0-7, depth, stencil; and an image a draw stores to (never harmless)
    static constexpr uint32_t kDepth = 0x100, kStencil = 0x200, kAll = 0x3FF, kStored = 0x400;
    void Begin(uint32_t cleared) {
        written_ = cleared;
        sampled_ = 0;
    }
    // A draw that samples the attachments `hits` and writes `writes`: it needs a new pass.
    bool Splits(uint32_t hits, uint32_t writes) const {
        return (hits & (written_ | writes | kStored)) || (writes & sampled_);
    }
    void Draw(uint32_t hits, uint32_t writes) {
        sampled_ |= hits;
        written_ |= writes;
    }
    uint32_t Written() const { return written_; }

private:
    uint32_t written_ = 0, sampled_ = 0;
};

// Whether a render pass may start its vertex work before the fragment work of the passes before it
// is done (kGpuOptEarlyVertex), and when it must wait after all. One per encoder target.
class EarlyVertex {
public:
    // A render pass begins; true: without the fragment -> vertex part of its barrier.
    bool Begin(bool on) {
        waiting_ = false;
        const bool early = on && !fragment_stored_;
        fragment_stored_ = false; // a full barrier orders it; early: there is none to order
        early_ = early;
        return early;
    }
    void FragmentStored() { fragment_stored_ = true; } // a fragment shader stores to memory or an image
    void VertexReadsTarget() { waiting_ = early_; }    // a vertex shader was given a render target
    // Before a draw; true: the fragment -> vertex barrier is due now (once per pass).
    bool TakeWait() {
        if (!waiting_) return false;
        waiting_ = early_ = false;
        return true;
    }

private:
    bool early_ = false, waiting_ = false, fragment_stored_ = false;
};

} // namespace ps4gnm
