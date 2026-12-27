// SPDX-License-Identifier: GPL-2.0-or-later
// FastFit (ps4_gnm_fast_fit.h): only the very register state of the last full fit counts.
#include "ps4_gnm_fast_fit.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

struct State {
    uint32_t stage;
    uint32_t regs[40];
    uint64_t table;
};
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

static int Same() {
    ps4gnm::FastFit<State> f;
    State a{}, b{};
    CHECK(!f.SameState(a)); // nothing known, not even for zeros
    a.regs[3] = 7;
    f.Fitted(a);
    CHECK(f.SameState(a));
    for (size_t i = 0; i < sizeof(State); ++i) { // any byte counts
        std::memcpy(&b, &a, sizeof(a));
        reinterpret_cast<unsigned char*>(&b)[i] ^= 1;
        CHECK(!f.SameState(b));
    }
    std::memcpy(&b, &a, sizeof(a));
    b.table = 9;
    f.Fitted(b); // the last one replaces the first
    CHECK(f.SameState(b));
    CHECK(!f.SameState(a));
    return 0;
}
// The command processor runs on whichever thread submits, under its lock; another thread reads the counts.
static int Threads() {
    static ps4gnm::FastFit<State> f;
    static ps4gnm::FastFitCounts c;
    std::mutex cp;
    std::vector<std::thread> t;
    for (uint32_t k = 0; k < 4; ++k)
        t.emplace_back([&, k] {
            for (uint32_t i = 0; i < 20000; ++i) {
                std::lock_guard<std::mutex> lk(cp);
                State s{};
                s.stage = (i + k) % 3;
                if (f.SameState(s)) c.fit.fetch_add(1, std::memory_order_relaxed);
                else f.Fitted(s), c.full.fetch_add(1, std::memory_order_relaxed);
            }
        });
    uint64_t seen = 0;
    while (seen < 80000) seen = c.fit.load() + c.full.load();
    for (auto& x : t) x.join();
    CHECK(c.fit.load() + c.full.load() == 80000);
    return 0;
}
// runHostCases wants "PASS <case>" on a case that returned 0.
static int finish(const char* name, int rc) {
    if (rc == 0) std::printf("PASS %s\n", name);
    return rc;
}
int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "same")) return finish("same", Same());
    if (argc == 2 && !std::strcmp(argv[1], "threads")) return finish("threads", Threads());
    return 2;
}
