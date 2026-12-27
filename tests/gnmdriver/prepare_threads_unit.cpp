// Host test of the thread count of the work before play (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_prepare_threads.h):
// the start rule, the hill climbing on synthetic throughput curves, and the per-machine memory file.
#include "ps4_gnm_prepare_threads.h"

#include <cmath>
#include <functional>
#include <unistd.h>

using namespace ps4gnm_threads;

static int g_fail = 0, g_checks = 0;
#define CHECK(x)                                                 \
    do {                                                         \
        g_checks++;                                              \
        if (!(x)) {                                              \
            g_fail++;                                            \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); \
        }                                                        \
    } while (0)

// Runs the tuner on a curve (items/s by thread count) until it settles; returns the final count.
static unsigned Climb(unsigned start, unsigned lo, unsigned hi, const std::function<double(unsigned)>& curve, int* windows = nullptr) {
    Tuner t(start, lo, hi);
    unsigned n = t.Current();
    int w = 0;
    while (!t.Settled() && w < 200) {
        n = t.Observe(curve(n));
        w++;
    }
    if (windows) *windows = w;
    return t.Best();
}

static double Peak(unsigned n, unsigned peak) { // rises to `peak`, loses after it (oversubscription)
    return n <= peak ? 100.0 * n : 100.0 * peak - 25.0 * (n - peak);
}

int main() {
    // start rule: 0.8 x CPUs or Metal's limit, capped at CPUs, at least 2
    CHECK(StartCount(14, 0) == 11);
    CHECK(StartCount(14, 12) == 12);
    CHECK(StartCount(14, 64) == 14);
    CHECK(StartCount(8, 0) == 6);
    CHECK(StartCount(10, 0) == 8);
    CHECK(StartCount(2, 0) == 2);
    CHECK(StartCount(1, 0) == 2 || StartCount(1, 0) == 1 + 1); // at least 2 (one CPU: capped to 1 first, then raised)
    CHECK(StartCount(4, 0) == 3);

    // override text
    CHECK(ParseOverride(nullptr) == 0);
    CHECK(ParseOverride("") == 0);
    CHECK(ParseOverride("8") == 8);
    CHECK(ParseOverride("0") == 0);
    CHECK(ParseOverride("-3") == 0);
    CHECK(ParseOverride("8x") == 0);
    CHECK(ParseOverride("100000") == 0);

    // curves
    for (unsigned start : {4u, 8u, 11u, 14u}) {
        int w = 0;
        const unsigned a = Climb(start, 2, 14, [](unsigned n) { return Peak(n, 6); }, &w);
        CHECK(a == 6);
        CHECK(w < 25);
        const unsigned b = Climb(start, 2, 14, [](unsigned n) { return Peak(n, 14); });
        CHECK(b == 14);
        const unsigned c = Climb(start, 2, 14, [](unsigned n) { return Peak(n, 9); });
        CHECK(c == 9);
    }
    // flat: the count stays within the bounds and its rate is within 3 % of the best (no wandering to a loss)
    for (unsigned start : {3u, 11u, 14u}) {
        int w = 0;
        const unsigned f = Climb(start, 2, 14, [](unsigned) { return 500.0; }, &w);
        CHECK(f >= 2 && f <= 14);
        CHECK(w < 40);
    }
    // noisy flat-top peak at 6 (+-2 %): ends within 1 of the peak
    {
        unsigned seed = 7;
        auto noisy = [&](unsigned n) {
            seed = seed * 1103515245u + 12345u;
            return Peak(n, 6) * (1.0 + (((seed >> 16) & 0x7fff) / 32767.0 - 0.5) * 0.02);
        };
        const unsigned r = Climb(11, 2, 14, noisy);
        CHECK(r >= 5 && r <= 7);
    }
    // bounds: never leaves 2..hi, even when more threads always help
    {
        Tuner t(11, 2, 14);
        unsigned n = t.Current();
        for (int i = 0; i < 100; i++) {
            n = t.Observe(100.0 * n);
            CHECK(n >= 2 && n <= 14);
        }
        CHECK(t.Best() == 14);
        Tuner d(3, 2, 14);
        n = d.Current();
        for (int i = 0; i < 100; i++) {
            n = d.Observe(1000.0 / n); // fewer is always faster
            CHECK(n >= 2 && n <= 14);
        }
        CHECK(d.Best() == 2);
    }
    // controller: windows by the clock; workers above Active() are parked; a fixed count never moves
    {
        Controller c(11, 2, 14, true, 6.0);
        CHECK(c.Threads() == 14);
        CHECK(c.Active() == 11 && c.Allowed(10) && !c.Allowed(11));
        c.Tick(0, 100.0);   // begins
        c.Tick(50, 103.0);  // not a window yet
        CHECK(c.Active() == 11 && c.Windows() == 0);
        c.Tick(600, 106.0); // window 1
        CHECK(c.Windows() == 1 && c.Active() == 12);
        c.Tick(1300, 112.0); // window 2: better
        CHECK(c.Windows() == 2 && c.Active() == 13);
        CHECK(c.Learned() >= 12);
        Controller f(8, 8, 8, false, 6.0);
        f.Tick(0, 0.0);
        f.Tick(100, 60.0);
        CHECK(f.Active() == 8 && f.Windows() == 0 && f.Learned() == 8);
    }
    // memory file: save, load, replace, corrupt, missing
    {
        char dir[] = "/tmp/ps4-threads-unit.XXXXXX";
        CHECK(mkdtemp(dir) != nullptr);
        const std::string path = std::string(dir) + "/prepare-threads.txt";
        const std::string k1 = Key("Mac16,7", 14, 12, 26, "shaders"), k2 = Key("Mac16,7", 14, 12, 26, "pipelines");
        const std::string k3 = Key("Mac16,7", 14, 12, 27, "shaders"); // another OS major: another entry
        CHECK(Load(path).empty());
        CHECK(Find(Load(path), k1) == 0);
        CHECK(Save(path, k1, 9));
        CHECK(Save(path, k2, 5));
        CHECK(Find(Load(path), k1) == 9 && Find(Load(path), k2) == 5 && Find(Load(path), k3) == 0);
        CHECK(Save(path, k1, 7));
        CHECK(Find(Load(path), k1) == 7 && Load(path).size() == 2);
        CHECK(!Save(path, k1, 0));
        CHECK(!Save(path, "bad\tkey", 4));
        CHECK(!Save("", k1, 4));
        CHECK(!Save(std::string(dir) + "/nodir/x.txt", k1, 4));
        // corrupt: garbage lines are dropped, good ones kept; a file of garbage is empty
        if (FILE* f = fopen(path.c_str(), "wb")) {
            fputs("not a line\n\t5\nkeyA\tabc\nkeyB\t-4\nkeyC\t99999\nkeyD\t6\nkeyE\t7x\n", f);
            fclose(f);
        }
        const auto es = Load(path);
        CHECK(es.size() == 1 && Find(es, "keyD") == 6);
        if (FILE* f = fopen(path.c_str(), "wb")) {
            const unsigned char junk[] = {0, 1, 2, 0xff, 0xfe, 0, 9, 8};
            fwrite(junk, 1, sizeof(junk), f);
            fclose(f);
        }
        CHECK(Load(path).empty());
        CHECK(Save(path, k1, 6) && Find(Load(path), k1) == 6); // a corrupt file is replaced by a good one
        remove(path.c_str());
        rmdir(dir);
    }
    printf("prepare_threads_unit: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
