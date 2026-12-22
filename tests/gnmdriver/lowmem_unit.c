// Host test of PS4_LOW_MEMORY and the memory-pressure hold (ps4_gnm_membudget.h). Pure logic plus the policy
// constructors the renderer feeds with the picked words: no Metal, no GPU.
#include "ps4_gnm_membudget.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                     \
        }                                                                \
    } while (0)

static const uint64_t GiB = 1ull << 30, MiB = 1ull << 20, S = 1000000000ull;

static void test_preset_words(void) {
    ps4_lowmem_preset p;
    ps4_lowmem_preset_init(&p, 8 * GiB, NULL);
    CHECK(!p.on);
    ps4_lowmem_preset_init(&p, 8 * GiB, "0");
    CHECK(!p.on);
    ps4_lowmem_preset_init(&p, 8 * GiB, "yes"); // junk = off
    CHECK(!p.on);
    ps4_lowmem_preset_init(&p, 24 * GiB, "auto");
    CHECK(!p.on);
    ps4_lowmem_preset_init(&p, 0, "auto"); // memory size unknown: auto stays off
    CHECK(!p.on);
    ps4_lowmem_preset_init(&p, 8 * GiB, "auto");
    CHECK(p.on);
    ps4_lowmem_preset_init(&p, 24 * GiB, "1");
    CHECK(p.on);
}

static void test_preset_values(void) {
    ps4_lowmem_preset p;
    ps4_lowmem_preset_init(&p, 8 * GiB, "1");
    CHECK(p.gpu_budget_mb == 8192 / 100 * 30); // 2430
    CHECK(p.gpu_budget_mb == 2430 && p.tex_cache_mb == 607);
    CHECK(p.window_idle_s == 2 && p.scrub_s == 10);
    ps4_lowmem_preset_init(&p, 4 * GiB, "1"); // floor
    CHECK(p.gpu_budget_mb == 1536 && p.tex_cache_mb == 512);
    ps4_lowmem_preset_init(&p, 24 * GiB, "1"); // ceiling
    CHECK(p.gpu_budget_mb == 3072 && p.tex_cache_mb == 768);
}

static void test_pick(void) {
    char b[24];
    CHECK(strcmp(ps4_lowmem_pick("4096", 1, 2457, b, sizeof(b)), "4096") == 0); // explicit word wins
    CHECK(strcmp(ps4_lowmem_pick(NULL, 1, 2457, b, sizeof(b)), "2457") == 0);
    CHECK(ps4_lowmem_pick(NULL, 0, 2457, b, sizeof(b)) == NULL);              // preset off: as before
    CHECK(strcmp(ps4_lowmem_pick("0", 1, 2, b, sizeof(b)), "0") == 0);        // "0" keeps its meaning (never)
}

// The picked words give the policies the preset promises (and the stock ones without it).
static void test_policies(void) {
    ps4_lowmem_preset p;
    ps4_lowmem_preset_init(&p, 8 * GiB, "1");
    char b1[24], b2[24], b3[24];
    ps4_gpumem_policy gp;
    ps4_texcache_policy tp;
    ps4_gpumem_policy_init(&gp, 8 * GiB, NULL, ps4_lowmem_pick(NULL, p.on, p.gpu_budget_mb, b1, sizeof(b1)),
                           ps4_lowmem_pick(NULL, p.on, p.window_idle_s, b2, sizeof(b2)));
    ps4_texcache_policy_init(&tp, &gp, ps4_lowmem_pick(NULL, p.on, p.tex_cache_mb, b3, sizeof(b3)), NULL);
    CHECK(gp.budget == 2430 * MiB);
    CHECK(gp.idle_ns == 2 * S);
    CHECK(tp.budget == 607 * MiB);
    // stock 8 GB: 65% (5324 MiB), a third of it for textures, 6 s idle
    ps4_gpumem_policy_init(&gp, 8 * GiB, NULL, NULL, NULL);
    ps4_texcache_policy_init(&tp, &gp, NULL, NULL);
    CHECK(gp.budget == 8 * GiB / 100 * 65);
    CHECK(tp.budget == gp.budget / 3);
    CHECK(gp.idle_ns == 6 * S);
}

static void test_subwindow(void) {
    ps4_lowmem_preset off, on;
    ps4_lowmem_preset_init(&off, 8 * GiB, NULL);
    ps4_lowmem_preset_init(&on, 8 * GiB, "1");
    CHECK(on.window_mb == 4);
    CHECK(ps4_gnm_subwindow_bytes(NULL, &off) == 16 * MiB);  // stock unchanged
    CHECK(ps4_gnm_subwindow_bytes(NULL, NULL) == 16 * MiB);
    CHECK(ps4_gnm_subwindow_bytes(NULL, &on) == 4 * MiB);    // preset lowers it
    CHECK(ps4_gnm_subwindow_bytes("8", &on) == 8 * MiB);     // explicit word wins
    CHECK(ps4_gnm_subwindow_bytes("32", &off) == 32 * MiB);
    CHECK(ps4_gnm_subwindow_bytes("2", &off) == 2 * MiB);
    CHECK(ps4_gnm_subwindow_bytes("64", &off) == 64 * MiB);
    CHECK(ps4_gnm_subwindow_bytes("1", &off) == 16 * MiB);   // too small: ignored
    CHECK(ps4_gnm_subwindow_bytes("128", &on) == 4 * MiB);   // too large: ignored
    CHECK(ps4_gnm_subwindow_bytes("12", &off) == 16 * MiB);  // not a power of two
    CHECK(ps4_gnm_subwindow_bytes("8x", &off) == 16 * MiB);  // junk
    CHECK(ps4_gnm_subwindow_bytes("", &on) == 4 * MiB);
}

static void test_pressure(void) {
    const uint64_t now = 100 * S;
    CHECK(ps4_gpumem_pressure_until(2, now, 0) == now + 10 * S);          // WARN
    CHECK(ps4_gpumem_pressure_until(4, now, 0) == now + 30 * S);          // CRITICAL
    CHECK(ps4_gpumem_pressure_until(2 | 4, now, 0) == now + 30 * S);      // both bits: the longer hold
    CHECK(ps4_gpumem_pressure_until(2, now, now + 25 * S) == now + 25 * S); // a WARN never shortens a CRITICAL hold
    CHECK(ps4_gpumem_pressure_until(1, now, now + 25 * S) == 0);          // NORMAL ends it
    CHECK(ps4_gpumem_pressure_until(0, now, now + 5 * S) == now + 5 * S); // no level bits: unchanged
    CHECK(!ps4_gpumem_effective_over(0, now, 0));
    CHECK(ps4_gpumem_effective_over(1, now, 0));
    CHECK(ps4_gpumem_effective_over(0, now, now + 1));
    CHECK(!ps4_gpumem_effective_over(0, now, now)); // the hold has ended at its end time
}

int main(void) {
    test_preset_words();
    test_preset_values();
    test_pick();
    test_policies();
    test_subwindow();
    test_pressure();
    if (fails) {
        fprintf(stderr, "lowmem_unit: %d failure(s)\n", fails);
        return 1;
    }
    printf("lowmem_unit: OK\n");
    return 0;
}
