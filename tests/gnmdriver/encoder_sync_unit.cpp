// Host test of the CP's waits for the encoder thread (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_completion_fence.h:
// EncoderSync, PS4_GNM_ASYNC_NO_FENCE). The rule, and a model of the three parties: a guest that rewrites its
// per-frame data at the start of every frame, the CP that queues work for it, and an encoder that reads the data when
// it encodes. With a wait per submission or per frame the encoder never reads the next frame's data (and the model
// is free of data races: run it under ThreadSanitizer); with none it does.
// Build and run: tools/encoder_sync_unit.sh [tsan].
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "ps4_gnm_completion_fence.h"

using ps4gnm::EncoderSync;

namespace {

// The renderer's queue in small (encq in ps4_gnm_draw.mm): Defer, Sync, a worker that takes batches.
struct Queue {
    std::mutex mu;
    std::condition_variable cv_work, cv_idle;
    std::vector<std::function<void()>> q;
    bool busy = false, stop = false;
    void Defer(std::function<void()> f) {
        {
            std::lock_guard<std::mutex> lk(mu);
            q.push_back(std::move(f));
        }
        cv_work.notify_one();
    }
    void Sync() {
        std::unique_lock<std::mutex> lk(mu);
        cv_idle.wait(lk, [&] { return q.empty() && !busy; });
    }
    void Worker() {
        std::vector<std::function<void()>> batch;
        for (;;) {
            batch.clear();
            {
                std::unique_lock<std::mutex> lk(mu);
                cv_work.wait(lk, [&] { return stop || !q.empty(); });
                if (q.empty()) return;
                batch.swap(q);
                busy = true;
            }
            for (auto& f : batch) f();
            {
                std::lock_guard<std::mutex> lk(mu);
                if (q.empty()) busy = false;
            }
            cv_idle.notify_all();
        }
    }
    // without a worker: runs what is queued on the caller's thread
    void Drain() {
        std::vector<std::function<void()>> batch;
        batch.swap(q);
        for (auto& f : batch) f();
    }
};

constexpr int kFrames = 200, kSubmits = 4, kDraws = 16, kWords = 64;

// Returns how many draws were encoded from another frame's data. threaded false: the encoder runs only when the CP
// waits for it, and at the very end (the slowest encoder there can be).
long Run(EncoderSync mode, bool submit_side_fence, bool threaded) {
    Queue enc;
    std::vector<int> guest(kWords, -1); // plain memory, as the guest's: no lock of its own
    long stale = 0;                     // the encoder's
    std::thread th;
    if (threaded) th = std::thread([&] { enc.Worker(); });
    const auto sync = [&] {
        if (threaded) enc.Sync();
        else enc.Drain();
    };
    for (int f = 0; f < kFrames; ++f) {
        for (int& w : guest) w = f; // the title's render thread: this frame's indices, tables, constants
        for (int s = 0; s < kSubmits; ++s) {
            for (int d = 0; d < kDraws; ++d)
                enc.Defer([&guest, &stale, f, d] {
                    if (guest[(size_t)(d * 7 + f) % kWords] != f) ++stale; // read at encode time
                });
            if (ps4gnm::SyncEncoderAtSubmit(mode, submit_side_fence)) sync();
        }
        if (ps4gnm::SyncEncoderAtPresent(mode, submit_side_fence)) sync();
    }
    if (threaded) {
        enc.Sync();
        {
            std::lock_guard<std::mutex> lk(enc.mu);
            enc.stop = true;
        }
        enc.cv_work.notify_one();
        th.join();
    } else {
        enc.Drain();
    }
    return stale;
}

} // namespace

int main() {
    // The variable's values: unset, "frame", anything else (as before: no wait).
    assert(ps4gnm::ParseAsyncNoFence(nullptr) == EncoderSync::EverySubmit);
    assert(ps4gnm::ParseAsyncNoFence("frame") == EncoderSync::FrameEnd);
    assert(ps4gnm::ParseAsyncNoFence("1") == EncoderSync::Never);
    assert(ps4gnm::ParseAsyncNoFence("") == EncoderSync::Never);

    // The rule. A title with a submit-side fence never waits here; the A/B arm "off" waits as with the variable unset.
    for (EncoderSync m : {EncoderSync::EverySubmit, EncoderSync::FrameEnd, EncoderSync::Never}) {
        assert(!ps4gnm::SyncEncoderAtSubmit(m, true) && !ps4gnm::SyncEncoderAtPresent(m, true));
        assert(ps4gnm::SyncEncoderAtSubmit(m, false, false) && ps4gnm::SyncEncoderAtPresent(m, false, false));
    }
    assert(ps4gnm::SyncEncoderAtSubmit(EncoderSync::EverySubmit, false) && ps4gnm::SyncEncoderAtPresent(EncoderSync::EverySubmit, false));
    assert(!ps4gnm::SyncEncoderAtSubmit(EncoderSync::FrameEnd, false) && ps4gnm::SyncEncoderAtPresent(EncoderSync::FrameEnd, false));
    assert(!ps4gnm::SyncEncoderAtSubmit(EncoderSync::Never, false) && !ps4gnm::SyncEncoderAtPresent(EncoderSync::Never, false));

    // The model, with a real encoder thread: no draw sees another frame's data, and no data race (TSan).
    assert(Run(EncoderSync::EverySubmit, false, true) == 0);
    assert(Run(EncoderSync::FrameEnd, false, true) == 0);
    // The slowest encoder: the same.
    assert(Run(EncoderSync::EverySubmit, false, false) == 0);
    assert(Run(EncoderSync::FrameEnd, false, false) == 0);
    // No wait: every draw is encoded from the last frame's data except the last frame's own. (Not run with a
    // thread: that is the data race itself.)
    const long stale = Run(EncoderSync::Never, false, false);
    assert(stale == (long)(kFrames - 1) * kSubmits * kDraws);

    printf("encoder_sync_unit: ok (no wait: %ld of %d draws from another frame's data)\n", stale, kFrames * kSubmits * kDraws);
    return 0;
}
