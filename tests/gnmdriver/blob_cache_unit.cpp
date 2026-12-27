// Host test of ps4_gnm_blob_cache.h with made-up data; run by tools/blob_cache_unit.sh.
#include "ps4_gnm_blob_cache.h"

#include <stdio.h>

#include <atomic>
#include <random>
#include <thread>

static std::atomic<int> fails{0};
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

using ps4gnm_blob_cache::Cache;

static std::vector<uint8_t> Text(unsigned seed, size_t n) {
    std::mt19937 r(seed);
    static const char* const words[] = {"float4 ", "r", "= ", "fma(", "as_type<uint>", "); ", "0x", "buf.data[", "] "};
    std::vector<uint8_t> v;
    while (v.size() < n) {
        const char* w = words[r() % 9];
        v.insert(v.end(), w, w + strlen(w));
        v.push_back((uint8_t)('0' + r() % 10));
    }
    v.resize(n);
    return v;
}

static std::vector<uint8_t> Noise(unsigned seed, size_t n) {
    std::mt19937 r(seed);
    std::vector<uint8_t> v(n);
    for (auto& b : v) b = (uint8_t)r();
    return v;
}

static void TestBasics() {
    Cache c;
    std::vector<uint8_t> got;
    const auto a = Text(1, 50000), b = Text(2, 70001);
    CHECK(!c.Enabled() && !c.Put("a", a.data(), a.size()) && !c.Get("a", &got)); // off
    c.SetLimit(64u << 20);
    CHECK(c.Enabled() && !c.Get("a", &got));
    CHECK(c.Put("a", a.data(), a.size()) && c.Put("b", b.data(), b.size()));
    CHECK(c.Get("a", &got) && got == a);
    CHECK(c.Get("b", &got) && got == b); // a larger one into the same vector
    CHECK(c.Get("a", &got) && got == a); // and a smaller one
    CHECK(c.Put("a", b.data(), b.size()) && c.Get("a", &got) && got == a); // the first one stays
    const auto n = Noise(3, 4096);
    CHECK(!c.Put("noise", n.data(), n.size()) && !c.Get("noise", &got)); // does not compress
    CHECK(!c.Put("empty", a.data(), 0));
    const auto s = c.Get();
    CHECK(s.blobs == 2 && s.raw == a.size() + b.size() && s.bytes == 4u << 20);
}

static void TestLimit() {
    Cache c;
    c.SetLimit(9u << 20); // two chunks of 4 MiB
    std::vector<uint8_t> got;
    size_t kept = 0;
    for (unsigned i = 0; i < 400; i++) {
        const auto t = Text(i, 200000);
        kept += c.Put(std::to_string(i), t.data(), t.size());
    }
    CHECK(kept > 20 && kept < 400 && c.Get().blobs == kept && c.Get().bytes == 8u << 20);
    for (unsigned i = 0; i < kept; i++) CHECK(c.Get(std::to_string(i), &got) && got == Text(i, 200000));
    CHECK(!c.Get("399", &got));
    Cache small;
    small.SetLimit(1u << 20); // less than a chunk
    const auto t = Text(1, 1000);
    CHECK(!small.Put("x", t.data(), t.size()));
}

static void TestThreads() {
    Cache c;
    c.SetLimit(64u << 20);
    constexpr unsigned kNames = 200;
    std::vector<std::thread> ts;
    for (unsigned w = 0; w < 4; w++)
        ts.emplace_back([&c, w] {
            std::vector<uint8_t> got;
            for (unsigned i = 0; i < kNames; i++) {
                const auto t = Text(i, 3000 + i * 50);
                if (w < 2) CHECK(c.Put(std::to_string(i), t.data(), t.size()));
                if (c.Get(std::to_string(i), &got)) CHECK(got == t);
            }
        });
    for (auto& t : ts) t.join();
    CHECK(c.Get().blobs == kNames);
}

int main() {
    TestBasics();
    TestLimit();
    TestThreads();
    if (!fails) puts("blob_cache: OK");
    return fails != 0;
}
