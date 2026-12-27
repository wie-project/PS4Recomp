// Host test of the fixed total of the work before play (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_prepare_total.h).
#include "ps4_gnm_prepare_total.h"

#include <string>

using namespace ps4gnm_prepare_total;

static int g_fail = 0;
#define CHECK(x)                                                 \
    do {                                                         \
        if (!(x)) {                                              \
            g_fail++;                                            \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); \
        }                                                        \
    } while (0)

static void Put(std::vector<uint8_t>& p, uint32_t kind, const std::string& text) {
    const uint32_t head[3] = {0x4c534d50u, kind, (uint32_t)text.size()};
    p.insert(p.end(), (const uint8_t*)head, (const uint8_t*)head + 12);
    p.insert(p.end(), text.begin(), text.end());
}

int main() {
    // texts of a pack
    std::vector<uint8_t> pack;
    CHECK(CountTexts(pack) == 0);
    Put(pack, 1, "vertex");
    Put(pack, 2, "fragment");
    Put(pack, 3, "");
    CHECK(CountTexts(pack) == 3);
    // the second entry's header says more than is there
    CHECK(CountTexts(std::vector<uint8_t>(pack.begin(), pack.begin() + 12 + 6 + 12 + 4)) == 1);
    std::vector<uint8_t> bad = pack;
    bad[12 + 6] ^= 1; // the second entry's magic
    CHECK(CountTexts(bad) == 1);

    // the total is fixed before the work starts and never grows
    Plan p;
    const size_t a = p.Add(100), b = p.Add(0), c = p.Add(50);
    p.Start();
    CHECK(p.Total() == 150 && p.Done() == 0);
    CHECK(p.Add(999) == Plan::kPhases && p.Total() == 150); // negative control: a late phase is not counted
    p.Report(a, 40);
    CHECK(p.Done() == 40);
    p.Report(a, 500); // a phase that meets more than planned holds at its plan
    CHECK(p.Done() == 100 && p.Total() == 150);
    p.Finish(b);
    p.Report(c, 10);
    CHECK(p.Done() == 110);
    p.Finish(c); // found done, refused, or not needed: the rest of the phase counts as done
    CHECK(p.Done() == 150 && p.Done() == p.Total());
    p.Report(Plan::kPhases, 7);
    p.Finish(42);
    CHECK(p.Done() == 150);

    // counts never go down within a phase's report either way, the total stays
    Plan q;
    const size_t x = q.Add(10);
    q.Start();
    q.Report(x, 7);
    q.Report(x, 3);
    CHECK(q.Done() == 3 && q.Total() == 10);

    // a first start as the renderer counts it (PlanPrepare), on a made-up pack and list:
    //   texts of earlier sessions: 2; the pack: 5 texts, one the same library as another (found there when its
    //   turn comes) and one Metal refuses; recorded shaders: 2 permutations, one with a capture and an expansion
    //   variant (4 texts), one of them not translated; pipelines: 4, one with the integer-target variant the
    //   extractor added (in the list before the start), one found in the archive, one whose shader is missing
    std::vector<uint8_t> earlier, pk;
    Put(earlier, 1, "a"), Put(earlier, 2, "b");
    for (const char* t : {"v1", "p1", "p1 // same library", "p2", "refused"}) Put(pk, 2, t);
    Plan first;
    const size_t e = first.Add(CountTexts(earlier)), k = first.Add(CountTexts(pk)), g = first.Add(RecordedTexts({0, 2})),
                 l = first.Add(4);
    first.Start();
    CHECK(first.Total() == 2 + 5 + 4 + 4);
    const size_t total = first.Total();
    first.Report(e, 2), first.Finish(e);
    first.Report(k, 3);                   // 2 built, 1 found there (the same library)
    first.Report(k, 5), first.Finish(k);  // + 1 built, 1 refused: done either way
    first.Report(g, 3), first.Finish(g);  // 1 not translated: the phase ends, counted done
    first.Report(l, 2);                   // 1 built, 1 in the archive
    CHECK(first.Done() == 2 + 5 + 4 + 2 && first.Total() == total);
    first.Report(l, 6);                   // more than listed (none should be): holds at its plan
    first.Finish(l);
    CHECK(first.Done() == total && first.Total() == total);
    // negative control: a phase counted when it starts (as before) makes the total grow
    Plan late;
    late.Add(CountTexts(pk));
    const size_t before = late.Total();
    late.Start();
    late.Add(4);
    CHECK(late.Total() == before);
    CHECK(RecordedTexts({}) == 0 && RecordedTexts({0, 0, 3}) == 6);

    char line[128];
    Line(line, sizeof(line), 1234, 28000);
    CHECK(std::string(line) == "[gnm-prepare] 1234 of 28000 shaders and pipelines ready (4 %)");
    Line(line, sizeof(line), 0, 0);
    CHECK(std::string(line) == "[gnm-prepare] 0 of 0 shaders and pipelines ready (100 %)");

    if (g_fail) return 1;
    printf("prepare total: ok\n");
    return 0;
}
