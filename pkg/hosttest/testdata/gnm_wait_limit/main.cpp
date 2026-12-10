// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_wait_queue.h: PS4_GNM_WAIT_LIMIT_MS, and a queue that waits longer than one frame.
#include "ps4_gnm_wait_queue.h"

#include <cstdio>
#include <cstring>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

static int Parse() {
    using ps4gnm_wq::WaitLimitMs;
    CHECK(WaitLimitMs(nullptr) == 50);
    CHECK(WaitLimitMs("1000") == 1000 && WaitLimitMs("1") == 1 && WaitLimitMs("10000") == 10000);
    for (const char* bad : {"", "0", "-5", "10001", "ms", "50ms", "99999999999999999999"}) CHECK(WaitLimitMs(bad) == 50);
    return 0;
}

// A compute submission that stops at a wait for graphics work which comes 60 ms later (a slow frame): with
// the old limit it runs without the wait, with a longer one it runs when the wait is met.
static int Queue() {
    struct Sub { int ran = 0; };
    for (const char* limit : {"50", "1000"}) {
        ps4gnm_wq::WaitQueue<Sub> q;
        q.pending.push_back({});
        bool met = false, early = false, done = false;
        const auto process = [&](Sub&, bool skip) {
            if (!met && !skip) return false;
            early = !met;
            done = true;
            return true;
        };
        const uint64_t ms = 1000000, limit_ns = ps4gnm_wq::WaitLimitMs(limit) * ms;
        CHECK(q.Run(false, 1 * ms, process) && q.Suspended());
        for (uint64_t t = 2; t <= 80 && !done; ++t) {
            met = t >= 61;
            if (met || q.TimedOut(t * ms, limit_ns)) {
                if (met) q.suspended_at = 0;
                q.Run(!met, t * ms, process);
            }
        }
        CHECK(done && q.pending.empty());
        CHECK(early == !strcmp(limit, "50"));
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* c = argc == 2 ? argv[1] : "";
    const int r = !strcmp(c, "parse") ? Parse() : !strcmp(c, "queue") ? Queue() : 2;
    if (!r) printf("PASS %s\n", c);
    return r;
}
