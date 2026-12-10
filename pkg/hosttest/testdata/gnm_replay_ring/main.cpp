// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the encoder -> replay thread command ring (ps4_gnm_replay_ring.h).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ps4_gnm_replay_ring.h"

using ps4gnm::EncoderShadow;
using ps4gnm::ReplayRing;

#define CHECK(c) \
    do { \
        if (!(c)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1); \
        } \
    } while (0)

static uint32_t Mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return (uint32_t)(x ^ (x >> 33));
}

// Command n of a stream, and the consumer's check of it: every field and word follows from n.
static size_t PayloadOf(uint64_t n, size_t max) {
    const uint32_t r = Mix(n);
    return (r & 15) == 0 ? r % (max + 1) : r % 9;
}
static void Record(ReplayRing& ring, uint64_t n) {
    const size_t words = PayloadOf(n, ring.MaxPayloadWords());
    uint64_t* p = ring.Reserve((uint8_t)(1 + n % 255), (uint8_t)n, (uint16_t)(n >> 3), words);
    for (size_t i = 0; i < words; ++i) p[i] = n * 1000003 + i;
}
struct Consumer {
    explicit Consumer(ReplayRing& r, unsigned look = 200, bool pauses = false)
        : ring(r), spins(look), slow(pauses), thread([this] { Loop(); }) {}
    ~Consumer() {
        ring.Stop();
        thread.join();
    }
    void Loop() {
        while (ring.WaitForWork(spins))
            ring.Run([&](const ReplayRing::Cmd& c, const uint64_t* p, uint64_t pos) {
                const uint64_t n = next.load(std::memory_order_relaxed);
                CHECK(c.op == (uint8_t)(1 + n % 255));
                CHECK(c.a == (uint8_t)n && c.b == (uint16_t)(n >> 3));
                CHECK(c.words == PayloadOf(n, ring.MaxPayloadWords()) + 1);
                CHECK(pos > last_pos);
                last_pos = pos;
                for (uint32_t i = 0; i + 1 < c.words; ++i) CHECK(p[i] == n * 1000003 + i);
                next.store(n + 1, std::memory_order_release);
                if (slow && n % 1000 == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
            });
    }
    ReplayRing& ring;
    std::atomic<uint64_t> next{0};
    uint64_t last_pos = 0;
    const unsigned spins;
    const bool slow;
    std::thread thread; // last: it uses the others
};

// Commands of every size through a ring much smaller than the stream: in order, intact, all of them.
static void Stream(bool slow) {
    ReplayRing ring(10);
    constexpr uint64_t kN = 400000;
    Consumer c(ring, 200, slow);
    for (uint64_t n = 0; n < kN; ++n) {
        Record(ring, n);
        const uint32_t r = Mix(n ^ 0x5555);
        if (r % 5 == 0) ring.Publish();
        if (r % 97 == 0) ring.Wake();
    }
    ring.Drain();
    CHECK(c.next.load() == kN); // Drain: everything recorded has run
    CHECK(ring.GetCounts().commands == kN);
    CHECK(ring.GetCounts().full_waits > 0);
}

// One command at a time with a consumer that goes to sleep in between: no wake-up is lost.
static void Sleepy() {
    ReplayRing ring(10);
    Consumer c(ring, 1);
    for (uint64_t n = 0; n < 20000; ++n) {
        Record(ring, n);
        ring.Wake();
        if (n % 50 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (c.next.load(std::memory_order_acquire) != n + 1) CHECK(std::chrono::steady_clock::now() < end);
    }
    CHECK(ring.GetCounts().wakes > 0);
}

// Publish alone does not wake a sleeping consumer, and what it published runs at the next Wake.
static void Batch() {
    ReplayRing ring(12);
    Consumer c(ring);
    uint64_t n = 0;
    for (int round = 0; round < 200; ++round) {
        for (int i = 0; i < 40; ++i) {
            Record(ring, n++);
            ring.Publish();
        }
        ring.Wake();
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (c.next.load(std::memory_order_acquire) != n) CHECK(std::chrono::steady_clock::now() < end);
    }
}

// Several producers that hand the role over under a lock.
static void Handover() {
    ReplayRing ring(11);
    Consumer c(ring);
    std::mutex mu;
    uint64_t n = 0;
    std::vector<std::thread> ps;
    for (int t = 0; t < 3; ++t)
        ps.emplace_back([&] {
            for (int i = 0; i < 2000; ++i) {
                std::lock_guard<std::mutex> lk(mu);
                for (int k = 0; k < 10; ++k) Record(ring, n++);
                ring.Wake();
            }
        });
    for (std::thread& p : ps) p.join();
    ring.Drain();
    CHECK(c.next.load() == 60000);
}

// Stop with commands still waiting: they run first.
static void Stopped() {
    ReplayRing ring(14);
    for (uint64_t n = 0; n < 500; ++n) ring.Reserve(1, 0, 0, 2)[0] = n; // (they fit: nobody makes room yet)
    ring.Publish();
    uint64_t ran = 0;
    ring.Stop();
    while (ring.WaitForWork(1)) ring.Run([&](const ReplayRing::Cmd&, const uint64_t*, uint64_t) { ++ran; });
    CHECK(ran == 500);
}

// The backend's command buffers as the recording side predicts them (the same calls are compared
// with the real backend in tests/gnm_metal_test/replay.mm).
static void Shadow() {
    EncoderShadow s;
    s.Begin(0);
    CHECK(s.open[0] && !s.open[1] && !s.work[0]);
    s.Signal(); // no work yet: at once, nothing kept
    CHECK(!s.signals[0]);
    s.BeforeWork();
    s.Signal(); // after work: waits for this part's commit
    CHECK(s.signals[0]);
    s.BeforeWork(); // more work: the part is committed first, the target stays open
    CHECK(s.open[0] && !s.signals[0] && s.work[0]);
    s.cur = 1;
    s.Begin(1);
    s.BeforeWork();
    s.cur = 0;
    CHECK(!s.upload_encoder_ended);
    s.Commit(); // both, the upload one with the encoder open on it
    CHECK(!s.open[0] && !s.open[1] && s.upload_encoder_ended);
    s.upload_encoder_ended = false;
    s.Begin(0);
    s.Begin(1);
    s.Wait(); // nothing recorded anywhere: no split
    CHECK(!s.upload_encoder_ended && s.open[1]);
    s.work[1] = true;
    s.Wait(); // recorded uploads are committed before the wait, and the target opened again
    CHECK(s.upload_encoder_ended && s.open[1] && !s.work[1] && s.open[0]);
    s.upload_encoder_ended = false;
    s.CommitUpload();
    CHECK(!s.open[1] && s.open[0] && s.upload_encoder_ended);
    s.upload_encoder_ended = false;
    s.CommitAsync();
    CHECK(!s.open[2] && s.open[0] && !s.upload_encoder_ended);
    s.cur = 2;
    s.Begin(2);
    s.BeforeWork();
    s.Wait(); // a split of the asynchronous target leaves the others alone
    CHECK(s.open[2] && !s.work[2] && s.open[0]);
}

// Not a test: the cost of a command for the recording side.
static void Bench() {
    ReplayRing ring(19);
    std::atomic<uint64_t> sum{0};
    std::thread t([&] {
        uint64_t x = 0;
        while (ring.WaitForWork()) ring.Run([&](const ReplayRing::Cmd& c, const uint64_t* p, uint64_t) { x += c.words + p[0]; });
        sum = x;
    });
    constexpr uint64_t kN = 5000000;
    const auto t0 = std::chrono::steady_clock::now();
    for (uint64_t n = 0; n < kN; ++n) {
        ring.Reserve(1, 0, 0, 2)[0] = n;
        if (n % 32 == 0) ring.Publish();
    }
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / (double)kN;
    ring.Drain();
    ring.Stop();
    t.join();
    printf("bench: %.1f ns per command, full %llu times\n", ns, (unsigned long long)ring.GetCounts().full_waits);
}

int main(int argc, char** argv) {
    const std::vector<std::pair<std::string, std::function<void()>>> cases = {
        {"stream", [] { Stream(false); }}, {"slow-consumer", [] { Stream(true); }}, {"sleepy", Sleepy}, {"batch", Batch},
        {"handover", Handover}, {"stopped", Stopped}, {"shadow", Shadow}, {"bench", Bench}};
    const std::string name = argc > 1 ? argv[1] : "";
    for (const auto& [n, f] : cases)
        if (n == name) {
            f();
            printf("PASS %s\n", n.c_str());
            return 0;
        }
    fprintf(stderr, "unknown case '%s'\n", name.c_str());
    return 2;
}
