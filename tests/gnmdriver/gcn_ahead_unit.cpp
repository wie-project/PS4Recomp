// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the read-ahead of cached shader translations (ps4_gnm_gcn_ahead.h) and of the guest
// threads' scheduling classes (ps4_guest_qos.h). Made-up packets only. No GPU.
#include "ps4_gnm_gcn_ahead.h"
#include "ps4_guest_qos.h"

#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <map>
#include <thread>

static int g_checks = 0;
#define CHECK(c)                                                            \
    do {                                                                    \
        ++g_checks;                                                         \
        if (!(c)) {                                                         \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

using Words = std::vector<uint32_t>;

static uint32_t Header(uint32_t op, uint32_t body) { return 3u << 30 | (body - 1) << 16 | op << 8; }

static void SetSh(Words& w, uint32_t reg, const Words& values) {
    w.push_back(Header(0x76, (uint32_t)values.size() + 1));
    w.push_back(reg);
    w.insert(w.end(), values.begin(), values.end());
}

static std::vector<uint64_t> Scan(const Words& w, const std::map<uint64_t, Words>& ibs = {}) {
    std::vector<uint64_t> out;
    ps4gnm_ahead::ScanPrograms(w.data(), w.size(), [&](uint64_t a) { out.push_back(a); },
                               [&](uint64_t a, uint32_t n, Words* to) {
                                   auto it = ibs.find(a);
                                   if (it == ibs.end() || it->second.size() < n) return false;
                                   to->assign(it->second.begin(), it->second.begin() + n);
                                   return true;
                               });
    return out;
}

static void TestScan() {
    Words w;
    w.push_back(0);                      // filler
    w.push_back(2u << 30);               // filler
    w.push_back(Header(0x10, 3));        // NOP whose body looks like a packet
    w.insert(w.end(), {Header(0x76, 2), 0x08, 0x1234});
    SetSh(w, 0x48, {0x4ebe96, 0});       // VS
    SetSh(w, 0x08, {0x6ddd93, 1, 7, 8}); // PS, the high bits, the resource words
    SetSh(w, 0x20C, {0x4f50aa});         // CS, the low half only
    SetSh(w, 0x0C, {1, 2, 3});           // user data: no program
    SetSh(w, 0x46, {1, 2, 0x777fee});    // a range that ends with VS's low half
    SetSh(w, 0x08, {0, 0});              // no PS
    const std::vector<uint64_t> got = Scan(w);
    CHECK((got == std::vector<uint64_t>{0x4ebe9600, 1ull << 40 | 0x6ddd9300, 0x4f50aa00, 0x777fee00}));

    // cut off in the middle of a packet, and words that are no packets
    for (size_t n = 0; n <= w.size(); ++n) (void)Scan(Words(w.begin(), w.begin() + (ptrdiff_t)n));
    Words noise;
    uint32_t x = 1;
    for (int i = 0; i < 100000; ++i) noise.push_back(x = x * 1664525u + 1013904223u);
    for (int i = 0; i < 64; ++i) (void)Scan(Words(noise.begin() + i * 97, noise.end()));
    CHECK(Scan({}).empty());
}

static void TestIndirect() {
    Words inner, outer, loop;
    SetSh(inner, 0x148, {0x99, 0});
    const auto call = [](Words& w, uint64_t a, uint32_t n) {
        w.insert(w.end(), {Header(0x3F, 3), (uint32_t)a, (uint32_t)(a >> 32), n});
    };
    SetSh(outer, 0x88, {0x11, 0});
    call(outer, 0x500001000ull, (uint32_t)inner.size());
    SetSh(outer, 0xC8, {0x22, 0});
    CHECK((Scan(outer, {{0x500001000ull, inner}}) == std::vector<uint64_t>{0x1100, 0x9900, 0x2200}));
    CHECK((Scan(outer) == std::vector<uint64_t>{0x1100, 0x2200})); // not readable: left out
    // a buffer that calls itself ends
    SetSh(loop, 0x108, {0x33, 0});
    call(loop, 0x2000, 7);
    CHECK(loop.size() == 8);
    call(loop, 0x2000, 0); // empty
    loop[7] = (uint32_t)loop.size();
    CHECK(Scan(loop, {{0x2000, loop}}).size() == 4);
}

static void TestSeen() {
    ps4gnm_ahead::Seen s(500);
    CHECK(s.News(1, 1000));
    CHECK(!s.News(1, 1400));
    CHECK(!s.News(1, 1900)); // met every frame: 500 after the last time, not the first
    CHECK(s.News(2, 1900));
    CHECK(s.News(1, 2500));  // away for a while: its memory may hold another program
    CHECK(!s.News(1, 2500));
}

struct Obj {
    int v = 0;
    static std::atomic<int> alive;
    explicit Obj(int x) : v(x) { ++alive; }
    ~Obj() { --alive; }
};
std::atomic<int> Obj::alive{0};
static void Destroy(Obj* o) { delete o; }

static void TestReady() {
    ps4gnm_ahead::Ready<Obj> r(Destroy, 3);
    CHECK(r.Take("a") == nullptr);
    CHECK(r.Claim("a") && !r.Claim("a"));
    r.Put("a", new Obj(1), 10);
    CHECK(!r.Claim("a"));
    Obj* o = r.Take("a");
    CHECK(o && o->v == 1 && r.Take("a") == nullptr && r.Size() == 0);
    Destroy(o);
    // asked for while it is made: the caller reads it itself, what comes late is thrown away
    CHECK(r.Claim("b"));
    CHECK(r.Take("b") == nullptr);
    r.Put("b", new Obj(2), 10);
    CHECK(Obj::alive == 0 && r.Size() == 0 && r.Take("b") == nullptr);
    // could not be made
    CHECK(r.Claim("c"));
    r.Put("c", nullptr, 10);
    CHECK(r.Size() == 0 && r.Claim("c"));
    r.Put("c", nullptr, 10);
    // no room, then too old
    for (const char* n : {"x", "y", "z"}) CHECK(r.Claim(n));
    CHECK(!r.Claim("w"));
    r.Put("x", new Obj(3), 100);
    r.Put("y", new Obj(4), 200);
    CHECK(r.Expire(150) == 1 && Obj::alive == 1 && r.Size() == 2); // z, being made, stays
    CHECK(r.Claim("w"));
    r.Put("w", nullptr, 0);
    r.Put("z", new Obj(5), 300);
    CHECK(r.Expire(1000) == 2 && Obj::alive == 0 && r.Size() == 0);
}

// Four threads make, one takes (or not): every object is destroyed once.
static void TestThreads() {
    ps4gnm_ahead::Ready<Obj> r(Destroy, 64);
    constexpr int kN = 4000;
    std::atomic<int> next{0}, taken{0};
    std::vector<std::thread> t;
    for (int k = 0; k < 4; ++k)
        t.emplace_back([&] {
            for (int i; (i = next++) < kN;)
                if (const std::string n = std::to_string(i / 2); r.Claim(n)) r.Put(n, i % 7 ? new Obj(i) : nullptr, (uint64_t)i);
        });
    t.emplace_back([&] {
        for (int i = 0; i < kN; ++i) {
            if (Obj* o = r.Take(std::to_string(i / 2))) {
                ++taken;
                Destroy(o);
            }
            if (i % 100 == 0) r.Expire((uint64_t)(i / 2));
        }
    });
    for (auto& x : t) x.join();
    r.Expire(~0ull);
    CHECK(Obj::alive == 0);
    (void)taken;
}

static void TestQos() {
    CHECK(ps4_guest_thread_qos(nullptr, nullptr, "interactive") == PS4_QOS_UNCHANGED);
    CHECK(ps4_guest_thread_qos("NdJobWorkerThread3", nullptr, nullptr) == PS4_QOS_INITIATED); // as before
    CHECK(ps4_guest_thread_qos("NdJobWorkerThread3", "", nullptr) == PS4_QOS_INITIATED);
    CHECK(ps4_guest_thread_qos("NdJobWorkerThread3", "default", nullptr) == PS4_QOS_UNCHANGED);
    CHECK(ps4_guest_thread_qos("NdJobWorkerThread3", "utility", nullptr) == PS4_QOS_UTILITY);
    CHECK(ps4_guest_thread_qos("NdJobWorkerThread3", "nonsense", nullptr) == PS4_QOS_UNCHANGED);
    CHECK(ps4_guest_thread_qos("SceFiosIO", nullptr, nullptr) == PS4_QOS_UNCHANGED);          // off by default
    CHECK(ps4_guest_thread_qos("SceFiosZlib0", nullptr, "initiated") == PS4_QOS_INITIATED);
    CHECK(ps4_guest_thread_qos("Resource Loading", "utility", "interactive") == PS4_QOS_INTERACTIVE);
    CHECK(ps4_guest_thread_qos("SceFiosIO", nullptr, "") == PS4_QOS_UNCHANGED);
    CHECK(ps4_guest_thread_qos("Game Render", "interactive", "interactive") == PS4_QOS_UNCHANGED);
    CHECK(ps4_guest_thread_qos("SceFio", nullptr, "interactive") == PS4_QOS_UNCHANGED);
}

int main() {
    TestScan();
    TestIndirect();
    TestSeen();
    TestReady();
    TestThreads();
    TestQos();
    printf("gcn_ahead_unit: %d checks passed\n", g_checks);
    return 0;
}
