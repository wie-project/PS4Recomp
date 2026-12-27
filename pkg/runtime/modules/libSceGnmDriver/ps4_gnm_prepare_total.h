// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - one total for the work before play, fixed before it starts.
 *
 * The work before the first frame runs in phases (shaders of earlier sessions, the shader pack, recorded
 * shaders, pipelines). Each phase used to add its own count to the card when it began, so the total grew
 * while the player watched. Now every phase is counted before the first one starts (Plan::Add), the card
 * and the terminal show done / Total(), and Total() never changes: a phase that finds work already done
 * (a library in the store, a pipeline in the archive) counts it as done; a phase that meets more than was
 * planned holds at its plan until it ends; Finish() counts what is left of a phase as done.
 *
 * No Metal here; tested by tests/gnmdriver/prepare_total_unit.cpp.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace ps4gnm_prepare_total {

// How many texts a pack holds ({u32 magic, u32 kind, u32 bytes, text}*, ps4_gnm_prepare.h); a cut-off
// last entry is not counted.
inline size_t CountTexts(const uint8_t* p, size_t n) {
    size_t count = 0;
    for (size_t at = 0; at + 12 <= n;) {
        uint32_t head[3];
        memcpy(head, p + at, 12);
        if (head[0] != 0x4c534d50u || at + 12 + (size_t)head[2] > n) break;
        at += 12 + head[2];
        ++count;
    }
    return count;
}
inline size_t CountTexts(const std::vector<uint8_t>& pack) { return CountTexts(pack.data(), pack.size()); }

// How many texts recorded shaders make when this build translates them again: each permutation, and each
// variant made of it (capture and expansion vertex shaders).
inline size_t RecordedTexts(const std::vector<size_t>& variants_per_permutation) {
    size_t n = 0;
    for (size_t v : variants_per_permutation) n += 1 + v;
    return n;
}

class Plan {
public:
    static constexpr size_t kPhases = 8;

    // A phase of so many items; its index. Only before Start(): later ones are not counted (index kPhases).
    size_t Add(size_t planned) {
        if (started_ || used_ == kPhases) return kPhases;
        planned_[used_] = planned;
        total_ += planned;
        return used_++;
    }
    // No phase is added after this; the total is what was added.
    void Start() { started_ = true; }
    size_t Total() const { return total_; }

    // Items of a phase finished so far (built, failed, or found done), as the phase counts them.
    void Report(size_t phase, size_t finished) {
        if (phase >= used_) return;
        done_[phase].store(finished < planned_[phase] ? finished : planned_[phase], std::memory_order_relaxed);
    }
    // The phase ended: what is left of its plan is done.
    void Finish(size_t phase) {
        if (phase < used_) done_[phase].store(planned_[phase], std::memory_order_relaxed);
    }
    size_t Done() const {
        size_t d = 0;
        for (size_t i = 0; i < used_; ++i) d += done_[i].load(std::memory_order_relaxed);
        return d;
    }

private:
    size_t planned_[kPhases] = {};
    std::atomic<size_t> done_[kPhases] = {};
    size_t used_ = 0, total_ = 0;
    bool started_ = false;
};

// The terminal's line for the work before play: "[gnm-prepare] 1234 of 28000 shaders and pipelines ready (4 %)".
inline void Line(char* out, size_t n, size_t done, size_t total) {
    const unsigned pct = total ? (unsigned)(done * 100 / total) : 100;
    snprintf(out, n, "[gnm-prepare] %zu of %zu shaders and pipelines ready (%u %%)", done, total, pct);
}

} // namespace ps4gnm_prepare_total
