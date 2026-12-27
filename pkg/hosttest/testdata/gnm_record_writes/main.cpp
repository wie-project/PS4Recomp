// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_record_writes.h (may GPU work that is queued, encoded or in flight write an
// indirect record?).
#include "ps4_gnm_frame_gaps.h"
#include "ps4_gnm_record_writes.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>

using namespace ps4gnm;

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

// A write is seen from the moment the CP queues it until its command buffer completed, whatever
// stage it is in.
static void Life() {
    GnmQueuedWrites queued;
    GnmSharedPendingWrites encoded;
    uint64_t pushed = 10, done = 10, completed = 4;
    const uint64_t rec = 0x10000;
    const auto written = [&](uint64_t a) {
        return queued.Overlaps(a, 20, pushed, done) || encoded.OverlapsShared(a, 20, completed);
    };
    Check(!written(rec), "nothing queued");
    queued.Note(0xFF00, 0x200);
    pushed++; // the dispatch
    Check(written(rec), "queued, not run by the encoder");
    Check(!written(0x10100), "the next byte after the write");
    pushed += 5; // later jobs do not renew it
    encoded.Note(0xFF00, 0x200, 1);
    done = 11; // the encoder ran it
    Check(written(rec), "encoded into the open command buffer");
    Check(!queued.Overlaps(rec, 20, pushed, done), "the queued write is over once its job ran");
    encoded.Commit(5);
    Check(written(rec), "committed, not completed");
    completed = 5;
    Check(!written(rec), "completed");
    // The same range queued again is a new write.
    queued.Note(0xFF00, 0x200);
    pushed++;
    Check(written(rec), "queued again");
    queued.Prune(pushed, pushed);
    Check(queued.Size() == 0 && !queued.Overlaps(rec, 20, pushed, pushed), "pruned once its job ran");
}

// A job that has not been pushed yet when the record is asked about still counts: its write was
// noted first.
static void NotedBeforePush() {
    GnmQueuedWrites queued;
    queued.Note(0x4000, 64);
    Check(queued.Overlaps(0x4000, 16, 7, 6), "noted, its job is the newest one");
    Check(!queued.Overlaps(0x4000, 16, 7, 7), "every job pushed so far ran");
}

// Both indexes against a scan of every write, at random points of its life. A queued write is never
// missed, and counts too long by no more than its design: its number is the jobs pushed at the next
// call, at least its own job's.
static void Randomized() {
    struct W {
        uint64_t addr, size, job, seq; // seq 0: not encoded, ~0: open
        uint64_t number = 0;           // of the queued write, 0: no call since
    };
    std::vector<W> pending_numbers; // queued writes by their numbers, also of jobs that ran
    std::mt19937_64 rng(0x50C7);
    GnmQueuedWrites queued;
    GnmSharedPendingWrites encoded;
    std::vector<W> all;
    uint64_t pushed = 0, done = 0, committed = 0, completed = 0, epoch = 0, hits = 0, misses = 0;
    for (unsigned step = 0; step < 40000; ++step) {
        const unsigned op = rng() % 10;
        if (op < 4) {
            W w{(rng() % 128) * 0x40000 + (rng() % 64) * 4, 4 + rng() % 4096, 0, 0};
            if (step % 401 == 0) w.size = 96ull << 20; // one over many buckets
            queued.Note(w.addr, w.size);
            w.job = ++pushed;
            all.push_back(w);
            pending_numbers.push_back(w);
        } else if (op == 4) {
            // the encoder runs some jobs: their writes are noted, then the jobs count as done
            const uint64_t to = done + rng() % (pushed - done + 1);
            for (W& w : all)
                if (w.job > done && w.job <= to) encoded.Note(w.addr, w.size, ++epoch), w.seq = ~0ull;
            done = to;
        } else if (op == 5) {
            ++committed;
            encoded.Commit(committed);
            for (W& w : all)
                if (w.seq == ~0ull) w.seq = committed;
        } else if (op == 6) {
            completed += rng() % (committed - completed + 1);
            encoded.Prune(completed);
            if (rng() % 4 == 0) {
                queued.Prune(pushed, done);
                for (W& w : pending_numbers)
                    if (!w.number) w.number = pushed;
            }
            std::vector<W> keep;
            for (const W& w : all)
                if (w.seq == 0 || w.seq == ~0ull || w.seq > completed) keep.push_back(w);
            all.swap(keep);
        } else {
            const uint64_t a = (rng() % 128) * 0x40000 + (rng() % 512) * 4;
            const uint32_t n = rng() % 2 ? 20 : 16;
            bool pending = false, expected_q = false, expected_e = false;
            for (W& w : pending_numbers) {
                if (!w.number) w.number = pushed;
                if (w.number > done) expected_q |= w.addr < a + n && a < w.addr + w.size;
            }
            for (const W& w : all) {
                if (!(w.addr < a + n && a < w.addr + w.size)) continue;
                pending = true;
                expected_e |= w.seq != 0 && (w.seq == ~0ull || w.seq > completed);
            }
            const bool q = queued.Overlaps(a, n, pushed, done), e = encoded.OverlapsShared(a, n, completed);
            Check(!pending || q || e, "no pending write is missed");
            Check(q == expected_q, "queued writes agree with a scan");
            Check(e == expected_e, "encoded writes agree with a scan");
            (pending ? hits : misses)++;
            pending_numbers.erase(std::remove_if(pending_numbers.begin(), pending_numbers.end(),
                                                 [&](const W& w) { return w.number && w.number <= done; }),
                                  pending_numbers.end());
        }
    }
    Check(hits > 1000 && misses > 1000, "both answers were exercised");
}

// The encoder notes, commits and prunes while the CP asks: a write is never missed between its
// note and its completion.
static void Threads() {
    GnmSharedPendingWrites encoded;
    std::atomic<uint64_t> open_from{0}, completed{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> asked{0}; // reads that saw a write pending
    std::thread encoder([&] {
        for (uint64_t seq = 1; seq <= 20000; ++seq) {
            encoded.Note(0x1000, 0x100, seq * 8);
            for (int i = 1; i < 8; ++i) encoded.Note(0x100000ull * (uint64_t)(i + seq % 64), 64, seq * 8 + (uint64_t)i);
            open_from.store(seq); // noted: pending until `completed` reaches seq
            encoded.Commit(seq);
            if (seq > 2) {
                completed.store(seq - 2);
                encoded.Prune(seq - 2);
            }
            // let the reader keep up, so that a loaded machine still overlaps the two threads
            if (seq % 500 == 0)
                for (int spin = 0; spin < 200000 && asked.load() < seq / 500 * 5; ++spin) std::this_thread::yield();
        }
        stop.store(true);
    });
    while (!stop.load()) {
        const uint64_t c = completed.load(), o = open_from.load();
        const bool w = encoded.OverlapsShared(0x1010, 16, c);
        if (o > c) {
            // it may only have gone if the write completed meanwhile, and the next one was noted
            // before that: the range is always pending here
            Check(w, "a pending write is seen");
            ++asked;
        }
        Check(!encoded.OverlapsShared(0x3000, 16, c), "memory never written");
    }
    encoder.join();
    Check(asked.load() > 100, "the threads overlapped");
}


static void Gaps() {
    FrameGaps g;
    Check(g.Take().max == 0, "no presents");
    for (double t : {100., 110., 120., 160., 170.}) g.Present(t); // gaps 10 10 40 10
    FrameGaps::Stats s = g.Take();
    Check(s.max == 40 && s.p95 == 40 && s.p50 == 10, "gap percentiles");
    Check(s.step == 20, "mean change from one gap to the next: 0 30 30");
    g.Present(180); // the gap from the window before counts in this one
    s = g.Take();
    Check(s.max == 10 && s.step == 0, "one gap");
    g.Present(90); // a clock that went back is no gap
    Check(g.Take().max == 0, "clock went back");
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    if (!std::strcmp(argv[1], "life")) Life();
    else if (!std::strcmp(argv[1], "noted-before-push")) NotedBeforePush();
    else if (!std::strcmp(argv[1], "randomized")) Randomized();
    else if (!std::strcmp(argv[1], "threads")) Threads();
    else if (!std::strcmp(argv[1], "gaps")) Gaps();
    else return 2;
    std::printf("PASS %s\n", argv[1]);
}
