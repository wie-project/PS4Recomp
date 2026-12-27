// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_record_writes.h (may GPU work that is queued, encoded or in flight write an
// indirect record? what does queued GPU work leave in a table the CP reads?).
#include "ps4_gnm_frame_gaps.h"
#include "ps4_gnm_fill_check.h"
#include "ps4_gnm_record_writes.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <thread>
#include <vector>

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

static void Known() {
    GnmKnownWrites known;
    uint32_t got[4] = {1, 2, 3, 4};
    known.Apply(0x1000, got, 16, 0);
    Check(known.Empty() && got[0] == 1, "nothing known");
    auto a = known.Note(0x1FF8, {10, 11, 12, 13}); // over a page boundary
    known.Apply(0x1FF4, got, 16, 0);
    Check(got[0] == 1 && got[1] == 10 && got[2] == 11 && got[3] == 12, "laid over the bytes it writes only");
    uint8_t bytes[3] = {};
    known.Apply(0x2001, bytes, 3, 0);
    Check(bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0, "the bytes inside a dword (12 = 0c 00 00 00)");
    known.Apply(0x2000, bytes, 3, 0);
    Check(bytes[0] == 12, "its first byte");
    auto b = known.Note(0x2000, {20}); // over a part of a
    uint32_t four[4] = {};
    known.Apply(0x1FF8, four, 16, 0);
    Check(four[0] == 10 && four[1] == 11 && four[2] == 20 && four[3] == 13, "the later one wins");
    Check(!a->Done(100), "not encoded yet: not done");
    a->seq = 7;
    known.Apply(0x1FF8, std::memset(four, 0, 16), 16, 6);
    Check(four[0] == 10, "encoded, its command buffer not completed");
    known.Apply(0x1FF8, std::memset(four, 0, 16), 16, 7);
    Check(four[0] == 0 && four[2] == 20 && four[3] == 0, "done: memory has it (or something newer)");
    known.Prune(7);
    known.Apply(0x1FF8, std::memset(four, 0, 16), 16, 0);
    Check(four[0] == 0 && four[2] == 20, "dropped");
    b->seq = 8;
    known.Prune(8);
    Check(known.Empty(), "all dropped");

    // something else writes over them
    known.Note(0x1FF8, {1, 2, 3, 4}); // over a page boundary
    known.Note(0x3000, {5});
    Check(known.Drop(0x1FF4, 4) == 0 && known.Drop(0x2008, 4) == 0 && known.Drop(0x2FFC, 4) == 0 && known.Drop(0x3000, 0) == 0,
          "beside them, or nothing: none");
    Check(!known.Apply(0x2008, four, 16, 0) && known.Apply(0x3000, four, 4, 0), "Apply says whether it laid any");
    Check(known.Drop(0x1FFC, 1) == 1, "into one of them: that one, on both its pages");
    Check(!known.Apply(0x1FF8, four, 16, 0) && known.Apply(0x3000, four, 4, 0) && four[0] == 5, "the other one stays");
    Check(known.Drop(0, 0x10000) == 1 && known.Empty() && known.Drop(0, 0x10000) == 0, "over all");
}

// A command stream of fills and of work that reads what they fill: the CP prepares it ahead of the
// encoder, the encoder is ahead of the GPU. The CP must find every fill before the work it prepares
// and none after it, and so must the GPU at the work's place. early: the fills done in memory by the
// CP instead (what the GPU then reads goes wrong).
static uint64_t FillStream(bool early, uint64_t* laid_over) {
    struct Job {
        uint64_t addr = 0;
        std::vector<uint32_t> words; // of a fill, or what a reader has to find
        bool fill = false;
        std::shared_ptr<GnmKnownWrites::Write> known;
        uint64_t seq = 0;
    };
    constexpr uint64_t kDwords = 16 * 1024; // 16 pages
    std::vector<uint32_t> mem(kDwords), ideal(kDwords);
    GnmKnownWrites known;
    std::deque<Job> queued, encoded; // not encoded yet; not run by the GPU yet
    uint64_t committed = 0, completed = 0, value = 0, wrong = 0;
    std::mt19937_64 rng(0xF111);
    const auto table = [&](uint64_t* a, uint64_t* n) {
        *a = (rng() % 4) * 0x3000 + (rng() % 24) * 0x40 + (rng() % 4 ? 0 : 0xF80); // some cross a page
        *n = 4 + (rng() % 8) * 4;
    };
    const auto gpu = [&](uint64_t seq) { // the GPU runs what it was given up to command buffer seq
        for (; !encoded.empty() && encoded.front().seq <= seq; encoded.pop_front()) {
            const Job& j = encoded.front();
            if (j.fill) {
                if (!early) std::memcpy(mem.data() + j.addr / 4, j.words.data(), j.words.size() * 4);
            } else {
                wrong += std::memcmp(mem.data() + j.addr / 4, j.words.data(), j.words.size() * 4) != 0;
            }
        }
    };
    for (unsigned step = 0; step < 100000; ++step) {
        const unsigned op = rng() % 16;
        Job j;
        uint64_t n;
        if (op < 2) { // a fill
            table(&j.addr, &n);
            j.fill = true;
            for (uint64_t i = 0; i < n; ++i) j.words.push_back((uint32_t)++value);
            std::copy(j.words.begin(), j.words.end(), ideal.begin() + j.addr / 4);
            if (early) std::copy(j.words.begin(), j.words.end(), mem.begin() + j.addr / 4);
            else j.known = known.Note(j.addr, j.words);
            queued.push_back(std::move(j));
        } else if (op < 8) { // a draw: the CP reads a table, the GPU reads one too
            table(&j.addr, &n);
            std::vector<uint32_t> got(mem.begin() + j.addr / 4, mem.begin() + j.addr / 4 + n);
            j.words.assign(ideal.begin() + j.addr / 4, ideal.begin() + j.addr / 4 + n);
            const bool behind = got != j.words;
            known.Apply(j.addr, got.data(), n * 4, completed);
            wrong += got != j.words;
            if (behind && got == j.words) ++*laid_over;
            queued.push_back(std::move(j));
        } else if (op < 12) { // the encoder encodes some
            for (uint64_t k = rng() % 4; k && !queued.empty(); --k) {
                queued.front().seq = committed + 1;
                if (queued.front().known) queued.front().known->seq = committed + 1 + rng() % 2; // an upper bound
                encoded.push_back(std::move(queued.front()));
                queued.pop_front();
            }
        } else if (op == 12) {
            ++committed;
        } else if (op == 13) { // the GPU runs some, which shows as completed only later
            gpu(completed + rng() % (committed - completed + 1));
        } else if (op == 14) {
            completed += rng() % (committed - completed + 1);
            gpu(completed);
        } else {
            known.Prune(completed);
        }
    }
    return wrong;
}

static void Fills() {
    uint64_t laid_over = 0, none = 0;
    Check(FillStream(false, &laid_over) == 0, "the CP and the GPU find what the stream's order says");
    Check(laid_over > 1000, "memory did lag behind what the CP has to find");
    Check(FillStream(true, &none) > 1000, "fills done early in memory do go wrong");
}

// PS4_GNM_PAGE_FILTER: a "certainly not" of the page map is never wrong, and it is given.
static void PageFilter() {
    constexpr uint64_t kWords = 8; // 512 pages
    std::atomic<uint64_t> map[kWords] = {};
    Check(GnmMayTouchMarked(nullptr, 0, 0x1000, 4), "no map: it may");
    Check(!GnmMayTouchMarked(map, kWords, 0x1000, 0x2000) && !GnmMayTouchMarked(map, kWords, 0x1000, 0), "nothing marked");
    Check(GnmMayTouchMarked(map, kWords, 0x1FF000, 0x1001) && GnmMayTouchMarked(map, kWords, ~0ull - 2, 8), "past the end: it may");
    map[0] = 1ull << 5 | 1ull << 63;
    Check(GnmMayTouchMarked(map, kWords, 0x5FFF, 1) && !GnmMayTouchMarked(map, kWords, 0x6000, 0x1000), "its page, the next one");
    Check(!GnmMayTouchMarked(map, kWords, 0x4FFF, 1) && GnmMayTouchMarked(map, kWords, 0x4FFF, 2), "up to it, into it");
    Check(GnmMayTouchMarked(map, kWords, 0x3F800, 4) && GnmMayTouchMarked(map, kWords, 0x3E000, 0x10000), "a word's last page");
    Check(!GnmMayTouchMarked(map, kWords, 0x40000, 0x40000), "the next words");
    map[0] = 0;

    std::mt19937_64 rng(0xFA6E);
    GnmPendingWrites writes;
    uint64_t seq = 0, epoch = 0, no = 0, hits = 0;
    for (unsigned step = 0; step < 60000; ++step) {
        const unsigned op = rng() % 64;
        // writes into the first 120 pages only, so that much memory is never written
        const uint64_t a = (rng() % (op < 4 ? 120 : 480)) * 0x1000 + (rng() % 1024) * 4, n = 1 + rng() % 0x300;
        if (op < 4) {
            writes.Note(a, n, ++epoch);
            for (uint64_t p = a >> 12; p <= (a + n - 1) >> 12; ++p)
                if (p >> 6 < kWords) map[p >> 6] |= 1ull << (p & 63);
        } else if (op == 4) {
            writes.Commit(++seq);
        } else if (op == 5 && seq > 4) {
            writes.Prune(seq - 4);
        } else {
            const bool may = GnmMayTouchMarked(map, kWords, a, n), hit = writes.OverlapsAfter(a, n, seq > 2 ? seq - 2 : 0);
            Check(may || !hit, "an overlapping write is never ruled out");
            no += !may;
            hits += hit;
        }
    }
    Check(no > 5000 && hits > 100, "both answers were exercised");
}

// PS4_GNM_FILL_HLE=3: what the CP would have used against what the drained GPU left.
static void FillCheckCase() {
    // a table of four dwords: memory {1 2 3 4} when the CP read it, a fill of {7 8} pending over the first two
    GnmKnownWrites known;
    const uint32_t before[4] = {1, 2, 3, 4};
    uint32_t used[4] = {1, 2, 3, 4};
    auto fill = known.Note(0x5000, {7, 8});
    known.Apply(0x5000, used, sizeof used, 0);
    std::vector<GnmFillDiff> seen;
    const auto diffs = [&](const uint32_t (&now)[4], size_t size) {
        seen.clear();
        return GnmFillDiffs(0x5000, size, (const uint8_t*)used, (const uint8_t*)before, (const uint8_t*)now,
                            [&](const GnmFillDiff& d) { seen.push_back(d); });
    };
    Check(diffs({7, 8, 3, 4}, 16) == 0, "the fill's values and the rest of the table: right");
    Check(diffs({7, 9, 3, 4}, 16) == 1 && seen[0].addr == 0x5004 && seen[0].now == 9 && seen[0].used == 8 &&
              seen[0].before == 2 && seen[0].FromFill(),
          "a fill's value that is not what the GPU left");
    Check(diffs({7, 8, 3, 5}, 16) == 1 && seen[0].addr == 0x500C && !seen[0].FromFill(),
          "a word no fill wrote, changed by GPU work");
    Check(diffs({1, 2, 3, 4}, 16) == 2, "a fill the GPU never did");
    Check(diffs({7, 8, 0x103, 4}, 9) == 0 && diffs({7, 8, 0x104, 4}, 9) == 1 && seen[0].now == 4, "a part of a dword");

    // which fill a table takes: the last one the GPU has not done
    Check(known.Noted() == 1 && known.Last(0x5004, 4, 0) == fill && !known.Last(0x5008, 4, 0), "the fill over it, and none");
    auto later = known.Note(0x5004, {9});
    Check(known.Last(0x5000, 16, 0) == later && known.Last(0x5000, 4, 0) == fill && later->number > fill->number, "the later one");
    later->seq = 3;
    Check(known.Last(0x5000, 16, 3) == fill, "a done one does not count");

    // GPU writes spared by a drain only fills asked for
    GnmSparedWrites spared;
    spared.Add(0x9000, 0x100, 1000);
    spared.Add(0xA000, 0, 1000);
    Check(spared.Size() == 1 && spared.Find(0x90FC, 8, 1500, 1000) && !spared.Find(0x9100, 8, 1500, 1000), "overlap, next to it");
    Check(spared.Find(0x9000, 4, 2000, 1000) && !spared.Find(0x9000, 4, 2001, 1000) && spared.Size() == 0, "until it would be done");
    spared.Add(0x9000, 0x100, 3000);
    spared.Clear();
    Check(!spared.Find(0x9000, 4, 3000, 1000), "another drain");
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
    else if (!std::strcmp(argv[1], "known")) Known();
    else if (!std::strcmp(argv[1], "fills")) Fills();
    else if (!std::strcmp(argv[1], "fill-check")) FillCheckCase();
    else if (!std::strcmp(argv[1], "page-filter")) PageFilter();
    else if (!std::strcmp(argv[1], "gaps")) Gaps();
    else return 2;
    std::printf("PASS %s\n", argv[1]);
}
