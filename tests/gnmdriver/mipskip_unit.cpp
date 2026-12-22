// Host test of PS4_GNM_TEX_MIP_SKIP (pkg/runtime/modules/libSceGnmDriver/ps4_gnm_mipskip.h). Pure logic.
#include "ps4_gnm_mipskip.h"

#include <cstdio>

static int fails;
#define CHECK(c)                                                                        \
    do {                                                                                \
        if (!(c)) {                                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                                    \
        }                                                                               \
    } while (0)

using namespace ps4gnm_mipskip;

int main() {
    // words
    CHECK(ParsePolicy(nullptr, nullptr).skip == 0);
    CHECK(ParsePolicy("0", nullptr).skip == 0);
    CHECK(ParsePolicy("4", nullptr).skip == 0);  // over 3: off, not clamped
    CHECK(ParsePolicy("1x", nullptr).skip == 0); // junk: off
    CHECK(ParsePolicy("2", nullptr).skip == 2);
    CHECK(ParsePolicy("1", nullptr).min_dim == 1024);
    CHECK(ParsePolicy("1", "2048").min_dim == 2048);
    CHECK(ParsePolicy("1", "32").min_dim == 1024);  // too small: default
    CHECK(ParsePolicy("1", "abc").min_dim == 1024);

    const Policy off = ParsePolicy(nullptr, nullptr), one = ParsePolicy("1", nullptr), three = ParsePolicy("3", nullptr);
    // off changes nothing
    CHECK(LevelsToSkip(off, 4096, 4096, 13) == 0);
    // big textures lose the requested levels
    CHECK(LevelsToSkip(one, 2048, 2048, 12) == 1);
    CHECK(LevelsToSkip(one, 1024, 256, 11) == 1); // the larger side decides
    CHECK(LevelsToSkip(three, 4096, 4096, 13) == 3);
    // small ones are left alone
    CHECK(LevelsToSkip(one, 512, 512, 10) == 0);
    CHECK(LevelsToSkip(one, 1023, 1023, 10) == 0);
    // never the only level / the last level
    CHECK(LevelsToSkip(one, 2048, 2048, 1) == 0);
    CHECK(LevelsToSkip(three, 2048, 2048, 2) == 1);
    // never under one 4x4 block on the small side
    CHECK(LevelsToSkip(three, 2048, 8, 12) == 1); // 8 -> 4 ok, 4 -> 2 not
    CHECK(LevelsToSkip(three, 2048, 4, 12) == 0);
    // view base level when levels were left out
    CHECK(ViewBaseLevel(0, 0) == 0);
    CHECK(ViewBaseLevel(3, 3) == 0);  // streamed: BASE_LEVEL is the first present level
    CHECK(ViewBaseLevel(0, 1) == 0);  // skipped: LOD 0 reads the first present level (no unsigned wrap)
    CHECK(ViewBaseLevel(1, 2) == 0);
    CHECK(ViewBaseLevel(4, 1) == 3);
    if (fails) {
        std::fprintf(stderr, "mipskip_unit: %d failure(s)\n", fails);
        return 1;
    }
    std::printf("mipskip_unit: OK\n");
    return 0;
}
