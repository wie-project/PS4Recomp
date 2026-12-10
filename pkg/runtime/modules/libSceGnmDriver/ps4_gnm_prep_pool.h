// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - preparation workers of the renderer (PS4_GNM_PAR).
//
// PrepPool<Job>: work of a draw that needs nothing but a snapshot of its inputs runs on worker
// threads between the command processor (CP), which queues it, and the encoder thread, which takes
// the result when it reaches the draw. The order of everything the guest can observe stays the
// encoder's: a job has no effect but its own outputs.
//
// Job: a struct whose inputs the producer sets and whose Run() writes its outputs; Run() must touch
// nothing else that another thread writes.
//
// A ticket goes Free -> Queued -> Running -> Done -> Free, or Queued -> Free when the consumer comes
// first (it then does the work itself: the consumer never waits for a job that has not started).
//
// Who may touch a ticket's job:
//   Free     the producer (Begin's caller, one thread at a time: the CP lock), until Queue
//   Queued   nobody
//   Running  the worker that moved it there
//   Done     the consumer (Take's caller, one thread at a time per ticket), until Release
// The state is the only word shared without a lock; every hand-over is a release store or a
// compare-exchange, read with acquire. The queue of ticket pointers has its own lock (mu_), a leaf:
// nothing is called with it held. Tickets live as long as the pool, so a queue entry whose ticket
// was taken back and given out again is harmless: whichever entry a worker pops first runs the
// ticket's current job (its inputs were complete before the Queued store), the other one finds the
// state changed and is dropped.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ps4gnm {

template <class Job>
class PrepPool {
public:
    enum State : uint8_t { kFree, kQueued, kRunning, kDone };
    struct Ticket {
        std::atomic<uint8_t> state{kFree};
        Job job;
    };
    struct Counts {
        uint64_t queued = 0, ran = 0, taken = 0, stolen = 0, waited = 0, no_ticket = 0;
    };

    explicit PrepPool(size_t tickets) : n_(tickets ? tickets : 1), tickets_(new Ticket[n_]) {}
    ~PrepPool() { Stop(); }
    PrepPool(const PrepPool&) = delete;
    PrepPool& operator=(const PrepPool&) = delete;

    // on_start runs first on each worker (its name, its priority).
    void Start(unsigned workers, void (*on_start)(unsigned) = nullptr) {
        for (unsigned i = 0; i < workers; ++i) threads_.emplace_back([this, i, on_start] { Work(i, on_start); });
    }
    // Ends the workers; tickets still Queued stay so (Take then gives them back).
    void Stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (std::thread& t : threads_) t.join();
        threads_.clear();
    }

    // Producer: a Free ticket whose job it may fill in, or null (the next one of the ring is still in
    // use: the consumer is that far behind, and does this draw's work itself).
    Ticket* Begin() {
        Ticket& t = tickets_[next_ % n_];
        if (t.state.load(std::memory_order_acquire) != kFree) {
            no_ticket_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        ++next_;
        return &t;
    }
    // Producer: the job's inputs are complete.
    void Queue(Ticket* t) {
        t->state.store(kQueued, std::memory_order_release);
        queued_.fetch_add(1, std::memory_order_relaxed);
        bool wake;
        {
            std::lock_guard<std::mutex> lk(mu_);
            q_.push_back(t);
            wake = idle_ != 0;
        }
        avail_.fetch_add(1); // (seq_cst, with the load of looking_ below: see Work)
        // A worker that is still looking for work takes it without a wake-up: the wake-up is a system
        // call, on the producer's thread, per draw.
        if (wake && looking_.load() == 0) cv_.notify_one();
    }
    // Consumer, once per queued ticket. true: the job ran, its outputs are the consumer's until
    // Release. false: it did not run and will not (the ticket is Free again).
    bool Take(Ticket* t) {
        bool waited = false;
        for (unsigned spins = 0;; ++spins) {
            uint8_t s = t->state.load(std::memory_order_acquire);
            if (s == kDone) {
                taken_.fetch_add(1, std::memory_order_relaxed);
                if (waited) waited_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (s == kQueued) {
                if (t->state.compare_exchange_strong(s, kFree, std::memory_order_acq_rel)) {
                    stolen_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                continue;
            }
            if (s == kFree) return false; // not a queued ticket: a caller's bug, answered safely
            waited = true;                // Running: a job is short (one draw's indices)
            if (spins > 64) std::this_thread::yield();
        }
    }
    // Consumer: done with the outputs of a ticket Take returned true for.
    void Release(Ticket* t) { t->state.store(kFree, std::memory_order_release); }

    Counts GetCounts() const {
        Counts c;
        c.queued = queued_.load(std::memory_order_relaxed);
        c.ran = ran_.load(std::memory_order_relaxed);
        c.taken = taken_.load(std::memory_order_relaxed);
        c.stolen = stolen_.load(std::memory_order_relaxed);
        c.waited = waited_.load(std::memory_order_relaxed);
        c.no_ticket = no_ticket_.load(std::memory_order_relaxed);
        return c;
    }

private:
    void Work(unsigned index, void (*on_start)(unsigned)) {
        if (on_start) on_start(index);
        for (;;) {
            Ticket* t;
            // Before it sleeps a worker looks for new work for a moment (kLook polls, some tens of
            // microseconds): draws come in bursts a few microseconds apart. Queue skips the wake-up
            // while a worker looks. It either sees the worker looking, and the worker then sees the
            // new entry (avail_ here, or the queue under mu_ below), or it wakes one.
            looking_.fetch_add(1);
            for (unsigned i = 0; i < kLook && avail_.load() == 0; ++i) Relax();
            looking_.fetch_sub(1);
            {
                std::unique_lock<std::mutex> lk(mu_);
                while (head_ == q_.size() && !stop_) {
                    ++idle_;
                    cv_.wait(lk);
                    --idle_;
                }
                if (head_ == q_.size()) return; // stop, and nothing queued
                t = q_[head_++];
                avail_.fetch_sub(1);
                if (head_ == q_.size()) {
                    q_.clear();
                    head_ = 0;
                }
            }
            uint8_t s = kQueued;
            if (!t->state.compare_exchange_strong(s, kRunning, std::memory_order_acq_rel)) continue; // taken back
            t->job.Run();
            ran_.fetch_add(1, std::memory_order_relaxed);
            t->state.store(kDone, std::memory_order_release);
        }
    }

    static constexpr unsigned kLook = 4000;
    static void Relax() {
#if defined(__aarch64__)
        __asm__ __volatile__("isb");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }

    const size_t n_;
    std::unique_ptr<Ticket[]> tickets_;
    size_t next_ = 0; // producer only
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Ticket*> q_; // under mu_; popped from head_
    size_t head_ = 0;
    unsigned idle_ = 0;
    bool stop_ = false;
    std::vector<std::thread> threads_;
    std::atomic<int64_t> avail_{0}; // entries pushed and not popped (a push is counted just after it)
    std::atomic<int> looking_{0};   // workers polling avail_ before they sleep
    std::atomic<uint64_t> queued_{0}, ran_{0}, taken_{0}, stolen_{0}, waited_{0}, no_ticket_{0};
};

} // namespace ps4gnm
