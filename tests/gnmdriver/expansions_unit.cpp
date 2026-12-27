// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the capture and expansion shaders kept across sessions (ps4_gnm_expansions.h). No GPU.
// usage: expansions_unit <scratch directory>
#include "ps4_gnm_expansions.h"

#include <stdio.h>
#include <stdlib.h>

#include <thread>

namespace x = ps4gnm_expansions;

static int g_checks = 0;
#define CHECK(c)                                                            \
    do {                                                                    \
        ++g_checks;                                                         \
        if (!(c)) {                                                         \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

static x::Key KeyOf(uint64_t i) { return {{i * 3, i * 5, 1000 + i}, i % 7, (uint32_t)(i % 3), (uint32_t)(i & 1)}; }
static x::Pair PairOf(uint64_t i) {
    return {{i, i + 1, i + 2}, {i + 3, i + 4, i + 5}, (uint32_t)(16 * i), (uint32_t)(i % 31), (uint32_t)(i % 29)};
}
static off_t FileSize(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 ? st.st_size : -1;
}
static void Poke(const std::string& p, off_t at, uint8_t v) {
    const int fd = open(p.c_str(), O_RDWR);
    CHECK(fd >= 0 && pwrite(fd, &v, 1, at) == 1);
    close(fd);
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string dir = argv[1], a = dir + "/a", b = dir + "/b", c = dir + "/c";
    constexpr uint64_t kN = 500;
    x::Pair p;
    {
        x::Table t;
        CHECK(t.Open(a) == 0 && FileSize(a) == -1); // nothing is written before there is something to keep
        CHECK(!t.Find(KeyOf(1), &p));
        for (uint64_t i = 0; i < kN; ++i) t.Put(KeyOf(i), PairOf(i));
        for (uint64_t i = 0; i < kN; ++i) t.Put(KeyOf(i), PairOf(i)); // no news
        CHECK(FileSize(a) == (off_t)(kN * sizeof(x::Record)));
        CHECK(t.Find(KeyOf(7), &p) && p == PairOf(7));
    }
    { // every part of the key counts
        x::Table t;
        CHECK(t.Open(a) == kN);
        for (uint64_t i = 0; i < kN; ++i) CHECK(t.Find(KeyOf(i), &p) && p == PairOf(i));
        x::Key k = KeyOf(9);
        k.triangles ^= 1;
        CHECK(!t.Find(k, &p));
        k = KeyOf(9), k.barycentrics++;
        CHECK(!t.Find(k, &p));
        k = KeyOf(9), k.locations |= 1ull << 40;
        CHECK(!t.Find(k, &p));
        k = KeyOf(9), k.vs.len++;
        CHECK(!t.Find(k, &p));
        // another answer for a key replaces the first, here and in the next session
        t.Put(KeyOf(9), PairOf(1009));
        CHECK(t.Find(KeyOf(9), &p) && p == PairOf(1009));
    }
    {
        x::Table t;
        CHECK(t.Open(a) == kN && t.Find(KeyOf(9), &p) && p == PairOf(1009));
        CHECK(FileSize(a) == (off_t)((kN + 1) * sizeof(x::Record)));
    }
    // a damaged record is not there; those around it are
    Poke(a, 20 * sizeof(x::Record) + offsetof(x::Record, pair) + 3, 0xA5);
    Poke(a, 30 * sizeof(x::Record), 'X');
    Poke(a, 40 * sizeof(x::Record) + offsetof(x::Record, check), 0x5A);
    {
        x::Table t;
        CHECK(t.Open(a) == kN - 3);
        for (uint64_t i : {20, 30, 40}) CHECK(!t.Find(KeyOf(i), &p));
        for (uint64_t i : {19, 21, 29, 31, 41}) CHECK(t.Find(KeyOf(i), &p) && p == PairOf(i));
        t.Put(KeyOf(20), PairOf(20)); // made again
    }
    // half a record at the end: cut off, the next one follows the last whole one
    CHECK(truncate(a.c_str(), FileSize(a) + 50) == 0);
    {
        x::Table t;
        CHECK(t.Open(a) == kN - 2 && FileSize(a) % (off_t)sizeof(x::Record) == 0);
        t.Put(KeyOf(30), PairOf(30));
        CHECK(t.Open(a) == kN - 1 && t.Find(KeyOf(30), &p) && p == PairOf(30));
    }
    // not one of ours at all
    {
        const int fd = open(b.c_str(), O_WRONLY | O_CREAT, 0644);
        uint32_t v = 1;
        for (int i = 0; i < 30000; ++i) {
            v = v * 1664525u + 1013904223u;
            CHECK(write(fd, &v, sizeof(v)) == sizeof(v));
        }
        close(fd);
        x::Table t;
        CHECK(t.Open(b) == 0);
    }
    // no such directory: nothing is kept, nothing fails
    {
        x::Table t;
        CHECK(t.Open(dir + "/none/x") == 0);
        t.Put(KeyOf(1), PairOf(1));
        CHECK(t.Find(KeyOf(1), &p) && t.Size() == 1);
    }
    // several processes' tables on one file, and several threads on one table
    {
        x::Table t[4];
        for (x::Table& y : t) y.Open(c);
        std::vector<std::thread> th;
        for (uint64_t k = 0; k < 8; ++k)
            th.emplace_back([&, k] {
                x::Pair q;
                for (uint64_t i = k; i < kN; i += 8) {
                    t[k % 4].Put(KeyOf(i), PairOf(i));
                    (void)t[(k + 1) % 4].Find(KeyOf(i), &q);
                }
            });
        for (auto& y : th) y.join();
        x::Table all;
        CHECK(all.Open(c) == kN && FileSize(c) == (off_t)(kN * sizeof(x::Record)));
        for (uint64_t i = 0; i < kN; ++i) CHECK(all.Find(KeyOf(i), &p) && p == PairOf(i));
    }
    printf("expansions_unit: %d checks passed\n", g_checks);
    return 0;
}
