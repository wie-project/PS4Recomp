// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - the command ring between the encoder thread and the replay thread (PS4_GNM_REPLAY).
//
// ReplayRing: one producer, one consumer, variable-length commands of 8-byte words. The producer
// Reserves a command, fills it in, and at some later point Publishes what it has filled in so far;
// the consumer runs the published commands in order. "One producer" may be several threads that
// hand the role over under a lock of their own (the renderer's encq::state_mu).
//
// Waking: Publish is one release store, and leaves a consumer that sleeps asleep. Wake publishes
// and wakes it. So the producer Publishes per draw and Wakes where work must get on: at a commit, a
// queue event, an encoder's end. Every place that waits for the consumer (or for something only the
// consumer can bring about, such as a GPU completion) must come after a Wake.
//
// Shared words: pub_ (producer -> consumer: commands complete up to here), tail_ (consumer ->
// producer: commands run up to here, their words free), asleep_. Everything else belongs to one side.
// buf_ words are written by the producer before the pub_ store that covers them, read by the consumer
// after its load, and written again only after the tail_ store that frees them.
//
// EncoderShadow: what the Metal 4 backend's command buffers will be doing once every recorded
// command has run, worked out without it (which of the three are open, and where it will split a
// seq): the recording side answers the renderer's questions from this. It follows
// Metal4Backend::BeginPart / Submit / Split / UploadFirst / BeforeWork, and the replay thread
// compares the two at every commit (ReplayBackend).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

namespace ps4gnm {

class ReplayRing {
public:
    struct Cmd {
        uint8_t op = 0; // 0: filler at the end of the buffer (never handed out)
        uint8_t a = 0;
        uint16_t b = 0;
        uint32_t words = 0; // with this word
    };
    static_assert(sizeof(Cmd) == 8, "a command starts with one word");
    struct Counts {
        uint64_t commands = 0, words = 0; // producer
        uint64_t full_waits = 0;          // producer: the ring was full
        uint64_t wakes = 0;               // producer: wake-ups of a sleeping consumer
        uint64_t drains = 0;              // producer: Drain calls that had to wait
    };

    // log2_words: at least 10; a command takes at most a quarter of the ring.
    explicit ReplayRing(unsigned log2_words)
        : cap_(size_t(1) << (log2_words < 10 ? 10 : log2_words)), mask_(cap_ - 1), buf_(new uint64_t[cap_]) {}
    ReplayRing(const ReplayRing&) = delete;
    ReplayRing& operator=(const ReplayRing&) = delete;

    size_t MaxPayloadWords() const { return cap_ / 4 - 1; }

    // ---- producer
    // The payload of a new command (payload_words, may be 0), to be filled in before the next call
    // of any producer function.
    uint64_t* Reserve(uint8_t op, uint8_t a, uint16_t b, size_t payload_words) {
        const size_t n = payload_words + 1;
        if (n > cap_ / 4) {
            fprintf(stderr, "[gnm-draw] FATAL: ReplayRing: a command of %zu words (the ring has %zu)\n", n, cap_);
            abort();
        }
        const size_t at = head_ & mask_, to_end = cap_ - at;
        const size_t skip = n > to_end ? to_end : 0;
        if (head_ + skip + n - tail_seen_ > cap_) WaitRoom(skip + n);
        if (skip) {
            Put(head_, Cmd{0, 0, 0, (uint32_t)skip});
            head_ += skip;
        }
        Put(head_, Cmd{op, a, b, (uint32_t)n});
        uint64_t* p = &buf_[(head_ & mask_) + 1];
        head_ += n;
        counts_.commands++;
        counts_.words += n;
        return p;
    }
    void Publish() { pub_.store(head_, std::memory_order_release); }
    void Wake() {
        pub_.store(head_, std::memory_order_seq_cst);
        // Either this sees the consumer asleep, or the consumer, which sets asleep_ first, sees the
        // new pub_ before it sleeps (both seq_cst).
        if (!asleep_.load(std::memory_order_seq_cst)) return;
        counts_.wakes++;
        { std::lock_guard<std::mutex> lk(mu_); } // it is inside its wait, or has not taken mu_ yet
        cv_.notify_one();
    }
    // Until every command recorded so far has run.
    void Drain() {
        Wake();
        if (tail_.load(std::memory_order_acquire) == head_) return;
        counts_.drains++;
        for (unsigned i = 0; (tail_seen_ = tail_.load(std::memory_order_acquire)) != head_; ++i) Pause(i);
    }
    const Counts& GetCounts() const { return counts_; } // producer

    // ---- consumer
    // Runs every published command: fn(const Cmd&, const uint64_t* payload, uint64_t pos), pos being
    // the stream position just after the command. False: there was none.
    template <class Fn>
    bool Run(Fn&& fn) {
        uint64_t t = tail_.load(std::memory_order_relaxed);
        const uint64_t h = pub_.load(std::memory_order_acquire);
        if (t == h) return false;
        for (unsigned k = 1; t != h; ++k) {
            const uint64_t* p = &buf_[t & mask_];
            const Cmd c = Get(p);
            t += c.words;
            if (c.op) fn(c, p + 1, t);
            if (k % 64 == 0) tail_.store(t, std::memory_order_release);
        }
        tail_.store(t, std::memory_order_release);
        return true;
    }
    // Until something is published (true) or Stop was called and everything has run (false).
    // Looks for a moment (spins polls) before it sleeps: commands come microseconds apart.
    bool WaitForWork(unsigned spins = kSpins) {
        const uint64_t t = tail_.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < spins; ++i) {
            if (pub_.load(std::memory_order_acquire) != t) return true;
            Relax();
        }
        std::unique_lock<std::mutex> lk(mu_);
        asleep_.store(true, std::memory_order_seq_cst);
        cv_.wait(lk, [&] { return pub_.load(std::memory_order_seq_cst) != t || stop_; });
        asleep_.store(false, std::memory_order_seq_cst);
        return pub_.load(std::memory_order_acquire) != t;
    }

    // ---- any thread
    void Stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
    }
    // A stream position at or before every command published from now on.
    uint64_t Published() const { return pub_.load(std::memory_order_seq_cst); }

    // One step of a wait for another thread (i: the steps before it): short waits cost no system call.
    static void Pause(unsigned i) {
        if (i < 256) Relax();
        else if (i < 512) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(20));
    }

private:
    static constexpr unsigned kSpins = 2000; // some tens of microseconds
    static void Relax() {
#if defined(__aarch64__)
        __asm__ __volatile__("isb");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
    void Put(uint64_t pos, const Cmd& c) { __builtin_memcpy(&buf_[pos & mask_], &c, sizeof(c)); }
    static Cmd Get(const uint64_t* p) {
        Cmd c;
        __builtin_memcpy(&c, p, sizeof(c));
        return c;
    }
    void WaitRoom(size_t n) {
        tail_seen_ = tail_.load(std::memory_order_acquire);
        if (head_ + n - tail_seen_ <= cap_) return;
        counts_.full_waits++;
        Wake();
        for (unsigned i = 0; head_ + n - (tail_seen_ = tail_.load(std::memory_order_acquire)) > cap_; ++i) Pause(i);
    }

    const size_t cap_, mask_;
    std::unique_ptr<uint64_t[]> buf_;
    // producer
    alignas(128) uint64_t head_ = 0;
    uint64_t tail_seen_ = 0;
    Counts counts_;
    // shared, each on a cache line of its own
    alignas(128) std::atomic<uint64_t> pub_{0};
    alignas(128) std::atomic<uint64_t> tail_{0};
    alignas(128) std::atomic<bool> asleep_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false; // under mu_
};

// Targets: 0 main, 1 upload, 2 asynchronous compute (GnmCmdTarget).
struct EncoderShadow {
    bool open[3] = {}, work[3] = {}, signals[3] = {};
    int cur = 0;
    // The backend ends an encoder left open on the upload target when it commits that target: the
    // caller clears this once it has noted that end.
    bool upload_encoder_ended = false;

    void Begin(int t) { open[t] = true, work[t] = false; }
    void Commit() {
        open[0] = true;
        Submit0(true);
    }
    void CommitAsync() {
        open[2] = true;
        Close(2);
    }
    void CommitUpload() {
        if (open[1]) Submit0(false);
    }
    void Signal() {
        if (work[cur]) signals[cur] = true;
        else UploadFirst();
    }
    void Wait() {
        if (work[cur] || signals[cur]) Split();
        else UploadFirst();
    }
    void BeforeWork() {
        if (signals[cur]) Split();
        work[cur] = true;
    }

private:
    void Close(int t) {
        if (!open[t]) return;
        if (t == 1) upload_encoder_ended = true;
        open[t] = work[t] = signals[t] = false;
    }
    void Submit0(bool with_main) {
        Close(1);
        if (with_main) Close(0);
    }
    void UploadFirst() {
        if (cur != 0 || !open[1] || (!work[1] && !signals[1])) return;
        Submit0(false);
        Begin(1);
    }
    void Split() {
        if (cur == 2) {
            Close(2);
            Begin(2);
            return;
        }
        const bool was[2] = {open[0], open[1]};
        Submit0(true);
        for (int t = 0; t < 2; ++t)
            if (was[t]) Begin(t);
    }
};

} // namespace ps4gnm
