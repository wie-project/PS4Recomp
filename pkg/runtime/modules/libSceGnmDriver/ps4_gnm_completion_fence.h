// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

namespace ps4gnm {

// A submit-side synchronization fence protects guest inputs from encoder overrun. A fixed-value
// completion label only permits eliding the present-side GPU drain.
class CompletionFenceState {
public:
    void NoteSubmitFence() {
        submit_side_.store(true, std::memory_order_relaxed);
        completion_label_.store(true, std::memory_order_relaxed);
    }

    void NoteCompletionLabel() {
        completion_label_.store(true, std::memory_order_relaxed);
    }

    bool HasSubmitSideFence() const {
        return submit_side_.load(std::memory_order_relaxed);
    }

    bool HasCompletionLabel() const {
        return completion_label_.load(std::memory_order_relaxed);
    }

    bool CanSkipPresentDrain() const {
        return HasSubmitSideFence() || HasCompletionLabel();
    }

private:
    std::atomic<bool> submit_side_{false};
    std::atomic<bool> completion_label_{false};
};

// When the CP thread waits for the encoder thread to have run everything queued (encq::Sync). The
// encoder reads guest memory on the CPU when it encodes, later than the CP saw the command: the
// indices of expanded draws, texture uploads, shader data read again after a GPU write
// (ResolveFlatHazards). The wait is what keeps the guest from rewriting those meanwhile.
//   EverySubmit: at each submission and at the flip (PS4_GNM_ASYNC_NO_FENCE unset).
//   FrameEnd:    at the flip only (PS4_GNM_ASYNC_NO_FENCE=frame): the guest cannot start the next
//                frame's data while the encoder still reads this frame's, at one wait per frame.
//   Never:       no wait (any other value): only the title's own waits for labels and flips protect.
enum class EncoderSync : uint8_t { EverySubmit, FrameEnd, Never };

inline EncoderSync ParseAsyncNoFence(const char* v) {
    if (!v) return EncoderSync::EverySubmit;
    return strcmp(v, "frame") == 0 ? EncoderSync::FrameEnd : EncoderSync::Never;
}

// ab_on: the a debug A/B run arm has the switch on (off: as with the variable unset).
inline bool SyncEncoderAtSubmit(EncoderSync m, bool submit_side_fence, bool ab_on = true) {
    return !submit_side_fence && (m == EncoderSync::EverySubmit || !ab_on);
}

inline bool SyncEncoderAtPresent(EncoderSync m, bool submit_side_fence, bool ab_on = true) {
    return !submit_side_fence && (m != EncoderSync::Never || !ab_on);
}

} // namespace ps4gnm
