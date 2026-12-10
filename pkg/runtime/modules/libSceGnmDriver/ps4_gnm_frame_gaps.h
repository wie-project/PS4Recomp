// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - FrameGaps: how even the presents of a window came (a frame rate says nothing about judder).
// Used by the renderer's frame rate line (PS4_GNM_FPS_EVERY).
#pragma once

#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace ps4gnm {

class FrameGaps {
public:
    struct Stats {
        double p50 = 0, p95 = 0, max = 0;
        double step = 0; // mean change from one gap to the next
    };
    void Present(double now_ms) {
        if (last_ > 0 && now_ms >= last_) gaps_.push_back(now_ms - last_);
        last_ = now_ms;
    }
    // Of the gaps since the last call.
    Stats Take() {
        Stats s;
        if (gaps_.empty()) return s;
        for (size_t i = 1; i < gaps_.size(); ++i) s.step += std::fabs(gaps_[i] - gaps_[i - 1]);
        if (gaps_.size() > 1) s.step /= (double)(gaps_.size() - 1);
        std::sort(gaps_.begin(), gaps_.end());
        s.p50 = gaps_[gaps_.size() / 2];
        s.p95 = gaps_[std::min(gaps_.size() - 1, gaps_.size() * 95 / 100)];
        s.max = gaps_.back();
        gaps_.clear();
        return s;
    }

private:
    double last_ = 0;
    std::vector<double> gaps_;
};

} // namespace ps4gnm
