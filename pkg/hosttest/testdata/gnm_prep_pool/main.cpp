// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_prep_pool.h (PS4_GNM_PAR): jobs prepared on worker threads between a producer
// and a consumer that takes the results in the producer's order. Synthetic data; also built with
// -fsanitize=thread.
#include "ps4_gnm_prep_pool.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

using namespace ps4gnm;

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

// The shape of the renderer's job: out[i] = in[i] - lowest, from memory the job only reads.
struct SlotJob {
    const uint16_t* in = nullptr;
    uint32_t count = 0;
    std::vector<uint32_t> out;
    uint32_t lowest = 0;
    void Run() {
        out.resize(count);
        uint16_t lo = count ? in[0] : 0;
        for (uint32_t i = 0; i < count; ++i) lo = in[i] < lo ? in[i] : lo;
        for (uint32_t i = 0; i < count; ++i) out[i] = (uint32_t)in[i] - lo;
        lowest = lo;
    }
};
using Pool = PrepPool<SlotJob>;

static bool Same(const SlotJob& a, const SlotJob& b) {
    return a.lowest == b.lowest && a.out.size() == b.out.size() &&
           (a.out.empty() || !std::memcmp(a.out.data(), b.out.data(), a.out.size() * 4));
}

struct Item {
    Pool::Ticket* ticket;
    const uint16_t* in;
    uint32_t count;
};

// One producer, one consumer `lag` items behind at most, `workers` workers: every result the
// consumer takes is the one it would have computed, in order, and every queued ticket is taken
// exactly once (run by a worker, or given back unrun).
static void Stream(unsigned workers, size_t tickets, size_t lag, uint32_t draws) {
    std::vector<uint16_t> mem(1 << 16);
    for (size_t i = 0; i < mem.size(); ++i) mem[i] = (uint16_t)(i * 40503u >> 3);
    Pool pool(tickets);
    pool.Start(workers);
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Item> q;
    bool end = false;
    uint64_t used = 0, self = 0;
    std::thread consumer([&] {
        SlotJob mine;
        for (;;) {
            Item it;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return !q.empty() || end; });
                if (q.empty()) return;
                it = q.front();
                q.pop_front();
            }
            cv.notify_all();
            mine.in = it.in;
            mine.count = it.count;
            mine.Run();
            if (it.ticket && pool.Take(it.ticket)) {
                Check(it.ticket->job.in == it.in && it.ticket->job.count == it.count, "the ticket holds this draw's inputs");
                Check(Same(it.ticket->job, mine), "a worker's result is the consumer's own");
                pool.Release(it.ticket);
                ++used;
            } else {
                ++self;
            }
        }
    });
    uint32_t rng = 12345;
    for (uint32_t d = 0; d < draws; ++d) {
        rng = rng * 1664525u + 1013904223u;
        const uint32_t count = (rng >> 8) % 600;
        const uint16_t* in = mem.data() + (rng >> 20) % (mem.size() - 600);
        Pool::Ticket* t = pool.Begin();
        if (t) {
            t->job.in = in;
            t->job.count = count;
            pool.Queue(t);
        }
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [&] { return q.size() < lag; });
            q.push_back({t, in, count});
        }
        cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        end = true;
    }
    cv.notify_all();
    consumer.join();
    pool.Stop();
    const Pool::Counts c = pool.GetCounts();
    Check(used + self == draws, "every draw was drawn once");
    Check(c.taken == used, "results taken");
    Check(c.queued == c.taken + c.stolen, "a queued ticket is taken or given back, never both, never lost");
    Check(c.ran == c.taken, "nothing ran that was not taken");
    Check(c.queued + c.no_ticket == draws, "a draw without a ticket is counted");
    if (workers) Check(used > 0, "workers did some of the work");
    else Check(used == 0 && c.stolen == c.queued, "without workers the consumer does all of it");
}

// A ticket taken back before a worker reached it is given out again while its first queue entry
// is still queued: both entries are harmless (small ring, consumer right behind the producer).
static void Reuse() { Stream(2, 3, 1, 300000); }

// Stop with tickets still queued: Take gives them back.
static void Stopped() {
    std::vector<uint16_t> mem(64, 7);
    Pool pool(8);
    Pool::Ticket* t[4];
    for (auto& x : t) {
        x = pool.Begin();
        Check(x != nullptr, "a free ticket");
        x->job.in = mem.data();
        x->job.count = 64;
        pool.Queue(x);
    }
    pool.Stop();
    for (auto& x : t) Check(!pool.Take(x), "not run: given back");
    Check(pool.Begin() != nullptr, "tickets are free again");
    Check(!pool.Take(t[0]), "a free ticket is nobody's result");
}

// Not a test: what one Queue call costs the producer, with draws `gap` busy-loop turns apart.
static void Bench(unsigned workers, unsigned gap) {
    std::vector<uint16_t> mem(4096, 3);
    Pool pool(1024);
    pool.Start(workers);
    const uint32_t draws = 200000;
    std::vector<Pool::Ticket*> held;
    volatile unsigned sink = 0;
    uint64_t in_queue_ns = 0;
    for (uint32_t d = 0; d < draws; ++d) {
        for (unsigned i = 0; i < gap; ++i) sink = sink + i;
        Pool::Ticket* t = pool.Begin();
        if (t) {
            t->job.in = mem.data();
            t->job.count = 300;
            const auto t0 = std::chrono::steady_clock::now();
            pool.Queue(t);
            in_queue_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            held.push_back(t);
        }
        if (held.size() >= 512 || !t) {
            for (Pool::Ticket* h : held)
                if (pool.Take(h)) pool.Release(h);
            held.clear();
        }
    }
    for (Pool::Ticket* h : held)
        if (pool.Take(h)) pool.Release(h);
    const Pool::Counts c = pool.GetCounts();
    std::printf("workers %u gap %u: %.0f ns per Queue, %llu of %llu run by workers\n", workers, gap,
                (double)in_queue_ns / (double)c.queued, (unsigned long long)c.ran, (unsigned long long)c.queued);
}

int main(int argc, char** argv) {
    if (argc == 4 && !std::strcmp(argv[1], "bench")) {
        Bench((unsigned)std::atoi(argv[2]), (unsigned)std::atoi(argv[3]));
        return 0;
    }
    if (argc != 2) return 2;
    if (!std::strcmp(argv[1], "stream")) Stream(4, 1024, 256, 400000);
    else if (!std::strcmp(argv[1], "one-worker")) Stream(1, 1024, 4096, 200000);
    else if (!std::strcmp(argv[1], "no-workers")) Stream(0, 64, 16, 20000);
    else if (!std::strcmp(argv[1], "reuse")) Reuse();
    else if (!std::strcmp(argv[1], "stopped")) Stopped();
    else return 2;
    std::printf("PASS %s\n", argv[1]);
}
