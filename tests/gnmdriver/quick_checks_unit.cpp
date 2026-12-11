// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_quick_checks.h: a quick answer is never another one than the full check's,
// and it is given often enough to be worth it. tools/quick_checks_unit.sh
#include "ps4_gnm_pending_writes.h"
#include "ps4_gnm_quick_checks.h"

#include <cstdio>
#include <cstdlib>
#include <random>

using namespace ps4gnm;

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

// GnmCleanRanges against GnmPendingWrites::OverlapsAfter, as the encoder uses them: writes are
// noted, command buffers committed and completed, and draws ask for the tables they read with a
// snapshot that only goes forward.
static void CleanRanges() {
    GnmCleanRanges one;
    Check(!one.Knows(0, 0, 0, 0) && !one.Knows(0x1000, 16, 0, 0), "nothing known at first");
    one.Note(0x1000, 16, 5, 3);
    Check(one.Knows(0x1000, 16, 5, 3) && one.Knows(0x1000, 16, 5, 9), "known, also for a newer snapshot");
    Check(!one.Knows(0x1000, 16, 5, 2), "not for an older snapshot");
    Check(!one.Knows(0x1000, 16, 6, 3), "not after another write");
    Check(!one.Knows(0x1000, 32, 5, 3) && !one.Knows(0x1010, 16, 5, 3), "not another range");

    std::mt19937_64 rng(0xC1EA);
    GnmPendingWrites writes;
    GnmCleanRanges clean;
    uint64_t epoch = 0, seq = 0, completed = 0, snap = 0, known = 0, asked = 0, hits = 0;
    const auto range = [&](uint64_t* a, uint64_t* n) { // few, so that they come again
        *a = 0x10000 + (rng() % 64) * 0x100;
        *n = 16 << (rng() % 4);
    };
    for (unsigned step = 0; step < 400000; ++step) {
        const unsigned op = rng() % 2048; // hundreds of look-ups for each write, as in a pass
        uint64_t a, n;
        range(&a, &n);
        if (op < 6) {
            writes.Note(a, rng() % 8 ? n : 0x1000, ++epoch, rng() % 4 == 0);
        } else if (op < 9) {
            writes.Commit(++seq, rng() % 4 == 0);
        } else if (op < 12) {
            completed += rng() % (seq - completed + 1);
            snap = std::max(snap, completed - rng() % (std::min<uint64_t>(completed, 3) + 1)); // the CP's, somewhat behind
        } else if (op == 12) {
            writes.Prune(snap);
        } else {
            const bool hit = writes.OverlapsAfter(a, n, snap);
            if (clean.Knows(a, n, epoch, snap)) {
                Check(!hit, "a range known to be clean is clean");
                ++known;
            } else if (!hit) {
                clean.Note(a, n, epoch, snap);
            }
            ++asked;
            hits += hit;
        }
    }
    Check(hits > 1000 && asked - hits > 1000, "both answers were exercised");
    Check(known * 5 > asked - hits, "it is known often");
}

// GnmAttachmentSpan against each attachment's own range.
static void AttachmentSpan() {
    GnmAttachmentSpan none;
    Check(!none.MayTouch(0, UINT64_MAX), "no attachment");
    none.Add(0, 0x1000);
    Check(!none.MayTouch(0, UINT64_MAX), "one at address 0 is none");
    none.Add(0x5000, 0);
    Check(none.MayTouch(0x5000, 0x5001) && !none.MayTouch(0x5001, 0x6000) && !none.MayTouch(0x4000, 0x5000), "one of size 0: a byte");

    std::mt19937_64 rng(0xA77A);
    uint64_t ruled_out = 0, touched = 0;
    for (unsigned step = 0; step < 100000; ++step) {
        struct {
            uint64_t a, n;
        } at[9];
        GnmAttachmentSpan span;
        const unsigned count = rng() % 10;
        for (unsigned i = 0; i < count; ++i) {
            at[i].a = rng() % 8 ? 0x100000 + (rng() % 256) * 0x1000 : 0;
            at[i].n = rng() % 8 ? (rng() % 32) * 0x1000 : 0;
            span.Add(at[i].a, at[i].n);
        }
        const uint64_t a = (rng() % 1024) * 0x1000, end = a + 1 + rng() % 0x40000;
        bool any = false; // as ImageHitsAttachment
        for (unsigned i = 0; i < count; ++i)
            any |= at[i].a && a < at[i].a + std::max<uint64_t>(at[i].n, 1) && end > at[i].a;
        Check(span.MayTouch(a, end) || !any, "an attachment that is touched is never ruled out");
        ruled_out += !span.MayTouch(a, end);
        touched += any;
    }
    Check(ruled_out > 10000 && touched > 10000, "both answers were exercised");
}

// GnmReread as ResolveFlatHazards uses it, against doing everything after every reading: what is kept
// has to be what would be made from the data as it is at the end.
static void Reread() {
    struct Made { // from the data: copies and, as a stage's images may, a pointer into it
        std::vector<uint32_t> copy;
        const uint32_t* at = nullptr;
        bool operator==(const Made& o) const { return copy == o.copy && at == o.at; }
    };
    const auto make = [](const std::vector<uint32_t>& d) { return Made{d, d.data()}; };
    const auto fits = [](const std::vector<uint32_t>& d) { return d[0] % 3 != 0; }; // the permutation

    GnmReread r;
    std::vector<uint32_t> d = {1, 2, 3};
    Check(!r.Same() && !r.Again(d), "nothing made yet");
    r.Begin(&d);
    Check(r.Same() && r.Again(d) && r.Again(d), "unchanged");
    d[1] = 9;
    Check(!r.Again(d), "changed");
    d[1] = 2;
    Check(!r.Again(d) && !r.Same(), "changed back is not unchanged");
    r.Begin(&d);
    const std::vector<uint32_t> old = std::exchange(d, {1, 2, 3});
    Check(!r.Again(d), "the same values elsewhere");
    r.Begin(nullptr);
    Check(!r.Again(d), "not made from it");
    r.Begin(&d);
    d.push_back(0);
    Check(!r.Again(d), "longer");

    std::mt19937_64 rng(0x2EAD);
    uint64_t kept = 0, again = 0, naive_wrong = 0, misfits = 0;
    for (unsigned step = 0; step < 200000; ++step) {
        std::vector<uint32_t> data(1 + rng() % 6);
        for (uint32_t& w : data) w = (uint32_t)(rng() % 4);
        if (data[0] == 0 || data[0] == 3) data[0] = 1; // the CP chose a permutation that fits
        const std::vector<uint32_t> first = data;
        Made quick = make(data), full = quick, naive = quick;
        r.Begin(&data);
        for (unsigned readings = 1 + rng() % 3; readings; --readings) {
            if (rng() % 3 == 0) data[rng() % data.size()] = (uint32_t)(rng() % 4); // memory changed
            if (rng() % 8 == 0) data = std::vector<uint32_t>(data);               // and the data moved
            if (rng() % 8 == 0 && data.size() == first.size()) data = first;      // and changed back
            full = make(data);
            if (!r.Again(data)) quick = make(data);
            if (data != first) naive = make(data); // without remembering a change in between
        }
        Check(quick == full, "what is kept is what would be made again");
        Check(!r.Same() || fits(data), "and the permutation still fits");
        kept += r.Same();
        again += !r.Same();
        naive_wrong += !(naive == full);
        misfits += !fits(data);
    }
    Check(kept > 10000 && again > 10000 && misfits > 1000, "both answers, and misfits, were exercised");
    Check(naive_wrong > 1000, "a rule that forgets a change in between would be wrong");
}

int main() {
    Reread();
    CleanRanges();
    AttachmentSpan();
    std::printf("PASS quick checks\n");
}
