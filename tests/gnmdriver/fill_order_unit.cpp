// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_fill_order.h: without the waits for known fills, whatever the waits kept in
// order in a compute encoder has to stay in order. tools/fill_order_unit.sh
#include "ps4_gnm_fill_order.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>

using namespace ps4gnm;

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

// A command of a compute encoder: a fill of a table, or a dispatch that reads a table on the CPU (its
// values are then in the command already) and writes a result buffer. NewEncoder: the next one starts.
struct Cmd {
    enum Kind { Fill, Dispatch, NewEncoder } kind;
    int table = 0, result = 0, value = 0;
};
using Memory = std::map<int, int>; // table n: n; result n: 1000 + n

enum class Mode { Wait, Nothing, Barrier };
// The group of each command: the GPU runs a group's commands in any order, after those of the group before.
static std::vector<int> Groups(const std::vector<Cmd>& stream, Mode mode) {
    std::vector<int> groups, pending; // pending, Wait: the tables whose fills are not done
    GnmFillOrder order;
    uint64_t encoder = 1;
    int group = 0;
    const auto at = [](int table) { return 0x10000ull + (uint64_t)table * 0x1000; };
    for (const Cmd& c : stream) {
        if (c.kind == Cmd::NewEncoder) {
            ++encoder, ++group;
            pending.clear(); // (as far as the order goes: an encoder starts with a barrier)
        } else if (mode == Mode::Wait) {
            if (c.kind == Cmd::Fill) {
                pending.push_back(c.table);
            } else if (std::find(pending.begin(), pending.end(), c.table) != pending.end()) {
                ++group;
                pending.clear();
            }
        } else if (mode == Mode::Barrier) {
            if (c.kind == Cmd::Fill ? order.Fill(encoder, at(c.table), 0xb00) : order.Read(encoder, at(c.table) + 0x80, 0x40)) ++group;
        }
        groups.push_back(group);
    }
    return groups;
}

// The worst order the GPU may take: every group backwards.
static Memory Run(const std::vector<Cmd>& stream, const std::vector<int>& groups) {
    Memory mem;
    for (size_t from = 0, to; from < stream.size(); from = to) {
        for (to = from; to < stream.size() && groups[to] == groups[from]; ++to) {}
        for (size_t i = to; i-- > from;)
            if (const Cmd& c = stream[i]; c.kind != Cmd::NewEncoder) mem[c.kind == Cmd::Fill ? c.table : 1000 + c.result] = c.value;
    }
    return mem;
}

static void Basics() {
    GnmFillOrder o;
    Check(!o.Read(0, 0, UINT64_MAX) && !o.Read(UINT64_MAX, 0x1000, 16), "nothing filled yet");
    Check(!o.Fill(1, 0x1000, 0x100), "the first fill");
    Check(!o.Read(1, 0x1100, 16) && !o.Read(1, 0xFF0, 0x10), "read beside it");
    Check(o.Read(1, 0x10FF, 1), "read into it: a barrier");
    Check(!o.Read(1, 0x10FF, 1), "once");
    Check(!o.Fill(1, 0x1000, 0x100) && o.Fill(1, 0x10F0, 0x20), "filled again, and once more over that: a barrier");
    Check(o.Read(1, 0x1000, 4), "it is still to be ordered before what reads it");
    Check(!o.Fill(1, 0x1000, 0x100) && !o.Read(2, 0x1000, 16), "another encoder");
    Check(!o.Fill(2, 0x3000, 0) && !o.Read(2, 0x3000, 16), "an empty fill");

    // Two steps of a simulation in one encoder: each gets its constants by a fill of the same table, and
    // both write the same result.
    const std::vector<Cmd> two = {{Cmd::Fill, 0, 0, 1}, {Cmd::Dispatch, 0, 7, 10}, {Cmd::Fill, 0, 0, 2}, {Cmd::Dispatch, 0, 7, 20}};
    Check(Run(two, Groups(two, Mode::Wait))[1007] == 20, "with the waits the second step's result is there");
    Check(Run(two, Groups(two, Mode::Nothing))[1007] == 10, "without them the first step's may be");
    Check(Run(two, Groups(two, Mode::Barrier))[1007] == 20, "with a barrier in their place the second's again");
    const std::vector<Cmd> fills = {{Cmd::Fill, 0, 0, 1}, {Cmd::Fill, 0, 0, 2}};
    Check(Run(fills, Groups(fills, Mode::Barrier))[0] == 2 && Run(fills, Groups(fills, Mode::Wait))[0] == 1,
          "two fills of one table: the later one, which the waits left open");
}

int main() {
    Basics();
    std::mt19937_64 rng(0xF0DE);
    uint64_t wrong_without = 0, pairs = 0;
    constexpr int kRuns = 20000;
    for (int run = 0; run < kRuns; ++run) {
        std::vector<Cmd> s;
        int value = 0;
        for (int k = 4 + (int)(rng() % 24); k; --k) {
            const unsigned op = rng() % 16;
            if (op < 6) s.push_back({Cmd::Fill, (int)(rng() % 3), 0, ++value});
            else if (op < 15) s.push_back({Cmd::Dispatch, (int)(rng() % 3), (int)(rng() % 3), ++value});
            else s.push_back({Cmd::NewEncoder});
        }
        const std::vector<int> wait = Groups(s, Mode::Wait), ours = Groups(s, Mode::Barrier), none = Groups(s, Mode::Nothing);
        for (size_t i = 0; i < s.size(); ++i)
            for (size_t j = i + 1; j < s.size(); ++j) {
                if (wait[i] >= wait[j]) continue;
                ++pairs;
                Check(ours[i] < ours[j], "what the waits kept in order stays in order");
            }
        Memory last;
        for (const Cmd& c : s)
            if (c.kind == Cmd::Fill) last[c.table] = c.value;
        const Memory got = Run(s, ours);
        for (const auto& [t, v] : last) Check(got.at(t) == v, "a table holds its last fill, which the CP counts on");
        wrong_without += Run(s, none) != Run(s, wait);
    }
    Check(pairs > 100000 && wrong_without > 5000, "leaving the waits out with nothing in their place does change results");
    std::printf("PASS fill order: %llu pairs stay in order; with nothing in the waits' place %llu of %d streams may come out different\n",
                (unsigned long long)pairs, (unsigned long long)wrong_without, kRuns);
}
