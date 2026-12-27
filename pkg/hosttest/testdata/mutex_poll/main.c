// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of PS4_MUTEX_POLL_US (ps4_mutex_poll.h), driven by mutex_poll_test.go: one case per run,
// named by argv[1]; prints PASS or FAIL lines, exits non-zero on failure. Times are made-up ticks,
// except in "park" and "threads" (four real threads poll one pthread mutex the way idle job workers do
// while a producer posts a job every 300 us).
#include "ps4_mutex_poll.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_fail;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                            \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
            g_fail = 1;                                                                            \
        }                                                                                          \
    } while (0)

static const ps4_mpoll_cfg kCfg = {.gap = 100, .streak_min = 4};
enum { M = 0x1000, M2 = 0x2000 };

// One poll iteration: lock m at now (contended or not), unlock it 10 ticks later. Returns whether
// the lock slept.
static bool iter(ps4_mpoll_state *s, uint64_t m, uint64_t *now, bool contended, uint64_t gap_after) {
    const bool sleep = ps4_mpoll_on_lock(s, &kCfg, m, *now);
    if (contended) ps4_mpoll_on_contended(s, &kCfg, m);
    *now += 10;
    ps4_mpoll_on_unlock(s, m, *now);
    *now += gap_after;
    return sleep;
}

static void case_poll_arms(void) {
    ps4_mpoll_state s = {0};
    uint64_t now = 1000;
    int slept = 0;
    for (int i = 0; i < 4; i++) slept += iter(&s, M, &now, true, 5);
    CHECK(slept == 0, "no sleep before the streak (%d)", slept);
    CHECK(s.streak == 3, "streak %u after 3 quick relocks", s.streak);
    slept += iter(&s, M, &now, true, 5); // streak 4, contended: arms
    CHECK(slept == 0 && s.armed, "the 4th quick relock arms (slept %d armed %d)", slept, s.armed);
    for (int i = 0; i < 10; i++) slept += iter(&s, M, &now, i % 3 == 0, 5);
    CHECK(slept == 10, "armed: every quick relock sleeps, contended or not (%d)", slept);
}

static void case_uncontended_never(void) {
    // one thread relocking its own mutex in a loop (no other thread): never armed
    ps4_mpoll_state s = {0};
    uint64_t now = 1000;
    int slept = 0;
    for (int i = 0; i < 10000; i++) slept += iter(&s, M, &now, false, 5);
    CHECK(slept == 0 && !s.armed, "uncontended loop slept %d", slept);
}

static void case_gap_disarms(void) {
    ps4_mpoll_state s = {0};
    uint64_t now = 1000;
    for (int i = 0; i < 8; i++) iter(&s, M, &now, true, 5);
    CHECK(s.armed, "armed after 8 contended quick relocks");
    // the worker found a job: it runs for longer than the gap before the next lock
    iter(&s, M, &now, true, 500);
    CHECK(!iter(&s, M, &now, true, 5), "the lock after a gap does not sleep");
    CHECK(!s.armed && s.streak == 0, "a gap disarms and resets (armed %d streak %u)", s.armed, s.streak);
    int slept = 0;
    for (int i = 0; i < 3; i++) slept += iter(&s, M, &now, true, 5);
    CHECK(slept == 0, "needs a whole streak again (%d)", slept);
}

static void case_other_mutex(void) {
    ps4_mpoll_state s = {0};
    uint64_t now = 1000;
    for (int i = 0; i < 8; i++) iter(&s, M, &now, true, 5);
    CHECK(s.armed, "armed");
    CHECK(!iter(&s, M2, &now, true, 5), "a lock of another mutex does not sleep");
    CHECK(!s.armed, "another mutex disarms");
    // alternating two mutexes is not a quick relock of either
    int slept = 0;
    for (int i = 0; i < 100; i++) slept += iter(&s, i & 1 ? M : M2, &now, true, 5);
    CHECK(slept == 0 && !s.armed, "alternating mutexes slept %d", slept);
}

static void case_first_lock(void) {
    ps4_mpoll_state s = {0};
    CHECK(!ps4_mpoll_on_lock(&s, &kCfg, M, 0), "first lock at time 0");
    CHECK(!ps4_mpoll_on_lock(&s, &kCfg, 0, 0), "mutex 0");
    ps4_mpoll_on_contended(&s, &kCfg, M);
    CHECK(!s.armed, "a contended first lock does not arm");
    // a clock going backwards is not a quick relock
    ps4_mpoll_on_unlock(&s, M, 5000);
    CHECK(!ps4_mpoll_on_lock(&s, &kCfg, M, 4000) && s.streak == 0, "earlier time");
}

static void case_should_wake(void) {
    ps4_mpoll_state s = {0};
    CHECK(!ps4_mpoll_should_wake(&s, 0), "nobody parked: no wake");
    CHECK(ps4_mpoll_should_wake(&s, 2), "a thread that does not poll wakes the parked ones");
    s.armed = true;
    CHECK(!ps4_mpoll_should_wake(&s, 2), "a polling thread's release wakes nobody");
}

static ps4_mpoll_hub g_hub = PS4_MPOLL_HUB_INIT;

static void *park_timeout(void *arg) {
    (void)arg;
    const bool woke = ps4_mpoll_park(&g_hub, 2000000); // 2 ms
    return (void *)(uintptr_t)woke;
}

static void case_park(void) {
    // nobody wakes: the park ends by the time
    pthread_t t;
    pthread_create(&t, NULL, park_timeout, NULL);
    void *r;
    pthread_join(t, &r);
    CHECK(!r, "an unannounced park times out");
    CHECK(atomic_load(&g_hub.parked) == 0, "parked count back to 0");
    // a wake ends a long park early
    ps4_mpoll_hub *h = &g_hub;
    pthread_create(&t, NULL, park_timeout, NULL);
    while (atomic_load(&h->parked) == 0) {}
    ps4_mpoll_wake(h);
    pthread_join(t, &r);
    CHECK(r, "a wake ends the park");
}

// ---- four real threads polling one pthread mutex for jobs a producer posts, with and without the throttle
static pthread_mutex_t g_q = PTHREAD_MUTEX_INITIALIZER;
static ps4_mpoll_hub g_qhub = PS4_MPOLL_HUB_INIT;
static atomic_bool g_stop;
static atomic_bool g_throttle;
static atomic_ulong g_locks, g_parks, g_lat_ns, g_taken;
enum { MAXJ = 4096 };
static uint64_t g_post_t[MAXJ];
static int g_posted, g_next; // under g_q

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns) {
    const uint64_t t = now_ns();
    while (now_ns() - t < ns) {}
}

static const ps4_mpoll_cfg kThreadCfg = {.gap = 4000 /* 4 us in ns */, .streak_min = 32};

// lock / unlock with the throttle as ps4_sync.c does it
static void q_lock(ps4_mpoll_state *s, bool throttle, unsigned long *parks) {
    if (throttle) {
        bool park = ps4_mpoll_on_lock(s, &kThreadCfg, M, now_ns());
        if (!park && atomic_load(&g_qhub.parked)) {
            ps4_mpoll_on_contended(s, &kThreadCfg, M);
            park = s->armed;
        }
        if (park) {
            ps4_mpoll_park(&g_qhub, 500000); // at most 500 us
            (*parks)++;
        }
    }
    if (pthread_mutex_trylock(&g_q) != 0) {
        if (throttle) ps4_mpoll_on_contended(s, &kThreadCfg, M);
        pthread_mutex_lock(&g_q);
    }
}

static void q_unlock(ps4_mpoll_state *s, bool throttle) {
    pthread_mutex_unlock(&g_q);
    if (!throttle) return;
    if (ps4_mpoll_should_wake(s, atomic_load(&g_qhub.parked))) ps4_mpoll_wake(&g_qhub);
    ps4_mpoll_on_unlock(s, M, now_ns());
}

static void *poller(void *arg) {
    (void)arg;
    ps4_mpoll_state s = {0};
    unsigned long locks = 0, parks = 0, lat = 0, taken = 0;
    const bool throttle = atomic_load(&g_throttle);
    while (!atomic_load(&g_stop)) {
        q_lock(&s, throttle, &parks);
        int got = -1;
        if (g_next < g_posted) got = g_next++;
        q_unlock(&s, throttle);
        locks++;
        if (got >= 0) { // a job: 50 us of work
            lat += now_ns() - g_post_t[got];
            taken++;
            spin_ns(50000);
        }
    }
    atomic_fetch_add(&g_locks, locks);
    atomic_fetch_add(&g_parks, parks);
    atomic_fetch_add(&g_lat_ns, lat);
    atomic_fetch_add(&g_taken, taken);
    return NULL;
}

static void *producer(void *arg) {
    (void)arg;
    ps4_mpoll_state s = {0};
    unsigned long parks = 0;
    const bool throttle = atomic_load(&g_throttle);
    for (int i = 0; i < 1000; i++) { // one job every 300 us
        spin_ns(150000);
        usleep(150);
        q_lock(&s, throttle, &parks);
        g_post_t[g_posted] = now_ns();
        g_posted++;
        q_unlock(&s, throttle);
    }
    return NULL;
}

static double cpu_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

typedef struct { double cpu, lat_us; unsigned long locks, parks, taken; } RunResult;

static RunResult run_pollers(bool throttle) {
    atomic_store(&g_stop, false);
    atomic_store(&g_throttle, throttle);
    atomic_store(&g_locks, 0);
    atomic_store(&g_parks, 0);
    atomic_store(&g_lat_ns, 0);
    atomic_store(&g_taken, 0);
    g_posted = g_next = 0;
    const double c0 = cpu_s();
    pthread_t t[4], p;
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, poller, NULL);
    pthread_create(&p, NULL, producer, NULL);
    pthread_join(p, NULL);
    usleep(5000);
    atomic_store(&g_stop, true);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    RunResult r = {cpu_s() - c0, 0, atomic_load(&g_locks), atomic_load(&g_parks), atomic_load(&g_taken)};
    r.lat_us = r.taken ? atomic_load(&g_lat_ns) / 1000.0 / r.taken : 0;
    return r;
}

static void case_threads(void) {
    const RunResult off = run_pollers(false), on = run_pollers(true);
    printf("threads: off %.3f s CPU, %lu locks, pickup %.1f us; on %.3f s CPU, %lu locks, %lu parks, pickup %.1f us; "
           "taken %lu / %lu\n", off.cpu, off.locks, off.lat_us, on.cpu, on.locks, on.parks, on.lat_us, off.taken, on.taken);
    CHECK(off.taken == 1000 && on.taken == 1000, "all jobs taken (off %lu, on %lu)", off.taken, on.taken);
    CHECK(on.parks > 0, "the throttle parked");
    CHECK(on.locks * 10 < off.locks, "the throttle cuts the lock rate by 10x or more");
    CHECK(on.cpu < off.cpu * 0.6, "the throttle cuts the pollers' CPU (off %.3f on %.3f)", off.cpu, on.cpu);
    CHECK(on.lat_us < 150.0, "a posted job is picked up within 150 us on average (%.1f us; the park is 500 us)", on.lat_us);
}

int main(int argc, char **argv) {
    const char *c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "poll-arms")) case_poll_arms();
    else if (!strcmp(c, "uncontended-never")) case_uncontended_never();
    else if (!strcmp(c, "gap-disarms")) case_gap_disarms();
    else if (!strcmp(c, "other-mutex")) case_other_mutex();
    else if (!strcmp(c, "first-lock")) case_first_lock();
    else if (!strcmp(c, "should-wake")) case_should_wake();
    else if (!strcmp(c, "park")) case_park();
    else if (!strcmp(c, "threads")) case_threads();
    else { printf("FAIL unknown case %s\n", c); return 2; }
    if (g_fail) return 1;
    printf("PASS %s\n", c);
    return 0;
}
