// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the presenter's pacing policies (ps4_present_queue.c, PS4_PRESENT_PACE) with a fake
// clock; run by TestPresentPace (present_pace_test.go). No window, no GPU.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps4_present_queue.h"
#include "ps4_vblank_clock.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

enum { MS = 1000000 };
static const ps4_display_info kPro = {120, true}; // adaptive 120 Hz: the guest timeline paces

static void test_parse(void) {
    ps4_pace_spec s;
    CHECK(ps4_pace_parse(NULL, &s) && s.kind == PS4_PACE_VBLANK);
    CHECK(ps4_pace_parse("", &s) && s.kind == PS4_PACE_VBLANK);
    CHECK(ps4_pace_parse("vblank", &s) && s.kind == PS4_PACE_VBLANK);
    CHECK(ps4_pace_parse("late", &s) && s.kind == PS4_PACE_LATE);
    CHECK(ps4_pace_parse("ticks:0x1000", &s) && s.kind == PS4_PACE_TICKS && s.addr == 0x1000 && s.lag == 1);
    CHECK(ps4_pace_parse("ticks:0x1000:0", &s) && s.lag == 0);
    CHECK(ps4_pace_parse("ticks:4096:3", &s) && s.addr == 4096 && s.lag == 3);
    static const char *const bad[] = {"ticks", "ticks:", "ticks:0", "ticks:0x1001", "ticks:0x1000:", "ticks:0x1000:4",
                                      "ticks:0x1000:-1", "ticks:0x1000:1x", "ticks:0x1000x", "fast"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!ps4_pace_parse(bad[i], &s) && s.kind == PS4_PACE_VBLANK);
}

static void test_steps(void) {
    ps4_step_counter c = {0};
    // the steps of a frame, lag 0: since the previous flip; 0 until that is known
    CHECK(ps4_step_counter_next(&c, 100, 0) == 0);
    CHECK(ps4_step_counter_next(&c, 103, 0) == 3);
    CHECK(ps4_step_counter_next(&c, 107, 0) == 4);
    CHECK(ps4_step_counter_next(&c, 107, 0) == 0); // paused: no steps
    memset(&c, 0, sizeof(c));
    // lag 1: the step before that
    static const uint32_t v[] = {10, 13, 17, 20, 20};
    static const uint32_t want[] = {0, 0, 3, 4, 3};
    for (int i = 0; i < 5; i++) CHECK(ps4_step_counter_next(&c, v[i], 1) == want[i]);
    // the 32-bit word wraps; a word that was set (not counted) gives no steps
    memset(&c, 0, sizeof(c));
    ps4_step_counter_next(&c, 0xFFFFFFFEu, 0);
    CHECK(ps4_step_counter_next(&c, 1, 0) == 3);
    CHECK(ps4_step_counter_next(&c, 0, 0) == 0);
    CHECK(ps4_step_counter_next(&c, 100000, 0) == 0);
    // never past the history
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < 10; i++) CHECK(ps4_step_counter_next(&c, (uint32_t)i * 2, PS4_PACE_MAX_LAG) == (i > PS4_PACE_MAX_LAG ? 2u : 0u));
}

// The vblank pacing is as before, and late_now changes late frames only.
static void test_flip_pacer(void) {
    ps4_flip_pacer p;
    ps4_flip_pacer_init(&p, 0);
    // 30 Hz guest, frames 57 ms apart: each waits for the next vblank
    uint64_t prev = 0;
    int uneven = 0;
    for (int i = 1; i < 40; i++) {
        const uint64_t now = (uint64_t)i * 57 * MS;
        const ps4_present_plan pl = ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, kPro, now);
        CHECK(pl.not_before_ns > now && pl.not_before_ns <= now + 17 * MS);
        if (prev && llabs((long long)(pl.not_before_ns - prev) - 57 * MS) > 5 * MS) uneven++;
        prev = pl.not_before_ns;
    }
    CHECK(uneven > 30); // 50 or 67 ms, never 57
    ps4_flip_pacer_init(&p, 0);
    p.late_now = true;
    for (int i = 1; i < 40; i++) // the same frames: at once
        CHECK(ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, kPro, (uint64_t)i * 57 * MS).not_before_ns == 0);
    // frames that come early keep the flip rate's interval, also after a late one
    const uint64_t last = 39ull * 57 * MS;
    const uint64_t a = ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, kPro, last + 5 * MS).not_before_ns;
    CHECK(llabs((long long)(a - last) - 33333333) < 2);
    const uint64_t b = ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, kPro, last + 6 * MS).not_before_ns;
    CHECK(llabs((long long)(b - a) - 33333333) < 2);
    // immediate flips and the other modes are not paced either way
    CHECK(ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_HSYNC, kPro, last + 7 * MS).not_before_ns == 0);
    CHECK(ps4_flip_pacer_plan(&p, PS4_PRESENT_UNCAPPED, 1, PS4_FLIP_MODE_VSYNC, kPro, last + 7 * MS).not_before_ns == 0);
    // back to vblanks: on a vblank again, after the frame before
    p.late_now = false;
    const uint64_t c = ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, kPro, last + 8 * MS).not_before_ns;
    CHECK(c > b && c == ps4_vblank_tick_ns(0, ps4_vblank_ticks_at(0, c)));
    // a display that paces the guest alone is left to it
    ps4_flip_pacer_init(&p, 0);
    p.late_now = true;
    const ps4_display_info fixed = {60, false};
    const ps4_present_plan pl = ps4_flip_pacer_plan(&p, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, fixed, 100 * MS);
    CHECK(pl.not_before_ns == 0 && pl.min_duration > 0.024 && pl.min_duration < 0.026);
}

static void test_step_pacer(void) {
    ps4_step_pacer p = {0};
    CHECK(ps4_step_pacer_plan(&p, 3, 1000 * MS) == 1000ull * MS); // the first frame: at once
    CHECK(llabs((long long)ps4_step_pacer_plan(&p, 4, 1057 * MS) - (1000 * MS + 66666666)) < 2);
    CHECK(llabs((long long)ps4_step_pacer_plan(&p, 3, 1114 * MS) - (1000 * MS + 116666666)) < 3);
    // a late frame is shown at once, and the next one counts from there
    CHECK(ps4_step_pacer_plan(&p, 3, 1200 * MS) == 1200ull * MS);
    CHECK(llabs((long long)ps4_step_pacer_plan(&p, 3, 1245 * MS) - 1250 * MS) < 2);
    // no step count, or a hitch's many steps: at once; the wait is bounded
    CHECK(ps4_step_pacer_plan(&p, 0, 1260 * MS) == 1260ull * MS);
    CHECK(ps4_step_pacer_plan(&p, PS4_STEP_MAX + 1, 1270 * MS) == 1270ull * MS);
    CHECK(ps4_step_pacer_plan(&p, 2, 1272 * MS) == 1272ull * MS + PS4_STEP_HOLD_NS);
    CHECK(llabs((long long)ps4_step_pacer_plan(&p, 5, 1296 * MS) - 1346 * MS) < 2); // three fifths of 5 steps
    CHECK(ps4_step_pacer_plan(&p, 12, 1350 * MS) == 1350ull * MS + PS4_STEP_HOLD_MAX_NS);
    p.hold_ns = PS4_STEP_HOLD_MAX_NS;
    CHECK(ps4_step_pacer_plan(&p, 6, 1310 * MS) == 1310ull * MS + PS4_STEP_HOLD_MAX_NS);
    CHECK(ps4_pace_hold_parse("67") == 67ull * MS && ps4_pace_hold_parse("22") == 22ull * MS);
    static const char *const bad[] = {NULL, "", "0", "68", "-1", "22ms", "x"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(ps4_pace_hold_parse(bad[i]) == 0);

    // even 57 ms frames whose steps are whole: 3 or 4 each
    memset(&p, 0, sizeof(p));
    uint64_t prev = 0, worst_wait = 0;
    int wrong = 0;
    for (int i = 0; i < 400; i++) {
        const uint64_t ready = 5000ull * MS + (uint64_t)i * 57 * MS;
        const uint32_t steps = (uint32_t)(ps4_vblank_ticks_at(0, ready) - ps4_vblank_ticks_at(0, ready - 57 * MS));
        const uint64_t due = ps4_step_pacer_plan(&p, steps, ready);
        CHECK(due >= ready);
        if (i > 20) {
            if (due - ready > worst_wait) worst_wait = due - ready;
            if (llabs((long long)(due - prev) - (long long)(steps * 1000000000ull / 60)) > 1500000) wrong++;
        }
        prev = due;
    }
    CHECK(wrong == 0);
    CHECK(worst_wait < 21 * MS);
    // a wait left over from a slow phase is given back
    memset(&p, 0, sizeof(p));
    ps4_step_pacer_plan(&p, 3, 0);
    uint64_t wait = 0;
    for (int i = 1; i < 200; i++) {
        const uint64_t ready = (uint64_t)i * 50 * MS - 40 * MS; // 40 ms early from now on
        wait = ps4_step_pacer_plan(&p, 3, ready) - ready;
    }
    CHECK(wait < 5 * MS);
}

// A recorded timeline (2026-12-10): when the renderer had each frame ready (ms), and how many of
// the title's 1/60 s steps it holds (measured: the camera's motion in the pictures). 25 -> 17 fps.
static const double kReady[] = {
    0.0, 59.0, 116.0, 173.7, 231.3, 290.9, 349.5, 400.5, 450.9, 505.4, 557.9, 610.2, 662.7, 721.0, 772.1, 827.7, 882.0,
    933.8, 987.5, 1040.3, 1095.9, 1149.0, 1204.7, 1258.9, 1309.3, 1360.2, 1412.2, 1463.7, 1517.2, 1570.5, 1615.8, 1654.5,
    1691.1, 1729.8, 1769.7, 1810.0, 1850.2, 1891.9, 1935.1, 1976.7, 2021.2, 2066.8, 2112.6, 2157.9, 2199.4, 2236.6, 2277.9,
    2318.7, 2358.5, 2398.6, 2435.7, 2474.3, 2513.9, 2550.0, 2588.3, 2625.6, 2663.3, 2699.9, 2736.3, 2772.2, 2812.5, 2853.1,
    2891.8, 2930.1, 2968.0, 3006.6};
static const unsigned char kSteps[] = {4, 3, 3, 4, 3, 4, 3, 4, 3, 3, 3, 4, 3, 3, 3, 4, 3, 3, 3, 3, 4, 3, 3, 4, 4, 3, 3, 3, 3, 3, 3, 3, 3,
                                       3, 2, 2, 2, 3, 2, 3, 2, 3, 3, 2, 3, 3, 2, 2, 3, 2, 3, 2, 2, 3, 2, 2, 2, 3, 2, 2, 2, 3, 2, 2, 3, 2};
enum { kFrames = sizeof(kReady) / sizeof(kReady[0]) };

static int by_value(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

typedef struct { double mean, p95, speed_off, wait; } Judder;

// Shows the recording under one policy on an `hz` display that starts `phase` into its refresh:
// how far (ms) the time between two frames on the screen is from the time the picture moved by.
static Judder replay(ps4_pace_kind kind, double hz, double phase) {
    ps4_flip_pacer fp;
    ps4_flip_pacer_init(&fp, 0);
    fp.late_now = kind == PS4_PACE_LATE;
    ps4_step_pacer sp = {0};
    double err[kFrames], prev = 0, wait = 0, sum = 0;
    uint64_t prev_at = 0;
    int n = 0, off = 0;
    for (int i = 0; i < (int)kFrames; i++) {
        const uint64_t rendered = 1000ull * MS + (uint64_t)(kReady[i] * 1e6);
        const uint64_t ready = rendered > prev_at ? rendered : prev_at; // the presenter shows one after the other
        uint64_t at = ready;
        if (kind == PS4_PACE_TICKS) {
            at = ps4_step_pacer_plan(&sp, kSteps[i], ready);
        } else {
            const uint64_t nb = ps4_flip_pacer_plan(&fp, PS4_PRESENT_VSYNC, 1, PS4_FLIP_MODE_VSYNC, kPro, ready).not_before_ns;
            if (nb > at) at = nb;
        }
        // on the screen at the next refresh
        const double refresh = 1000.0 / hz, t = at / 1e6 - phase * refresh;
        const double shown = (double)(long long)(t / refresh + 0.999999) * refresh;
        wait += shown + phase * refresh - rendered / 1e6;
        prev_at = at;
        if (i >= 8) { // once settled
            const double moved = kSteps[i] * 1000.0 / 60, seen = shown - prev;
            err[n] = seen > moved ? seen - moved : moved - seen;
            sum += err[n];
            if (err[n++] > 0.2 * moved) off++;
        }
        prev = shown;
    }
    qsort(err, (size_t)n, sizeof(err[0]), by_value);
    return (Judder){sum / n, err[n * 95 / 100], 100.0 * off / n, wait / kFrames};
}

static void test_replay(void) {
    static const double hz[] = {120, 75};
    for (int h = 0; h < 2; h++) {
        Judder sum[3] = {{0, 0, 0, 0}};
        enum { kPhases = 8 };
        for (int k = 0; k < 3; k++)
            for (int ph = 0; ph < kPhases; ph++) {
                const Judder j = replay((ps4_pace_kind)k, hz[h], (double)ph / kPhases);
                sum[k].mean += j.mean / kPhases, sum[k].p95 += j.p95 / kPhases;
                sum[k].speed_off += j.speed_off / kPhases, sum[k].wait += j.wait / kPhases;
            }
        static const char *const name[] = {"vblank", "late", "ticks"};
        for (int k = 0; k < 3; k++)
            printf("replay %3.0f Hz %-6s: |time on screen - time moved| mean %4.1f p95 %4.1f ms; %2.0f%% of frames over 20%% off; "
                   "render to screen %.1f ms\n",
                   hz[h], name[k], sum[k].mean, sum[k].p95, sum[k].speed_off, sum[k].wait);
        CHECK(sum[PS4_PACE_TICKS].mean < 0.7 * sum[PS4_PACE_VBLANK].mean);
        CHECK(sum[PS4_PACE_TICKS].speed_off < 0.5 * sum[PS4_PACE_VBLANK].speed_off);
        CHECK(sum[PS4_PACE_TICKS].wait < sum[PS4_PACE_VBLANK].wait + 25.0); // well below one frame
    }
}

// The title and the presenter together. The title waits for its flips (a frame starts once the flip
// `ahead` frames before the last one has completed; 0: the last one), needs work_ms[i] for a frame and puts the 1/60 s
// steps into it that went by since the frame before. A flip completes when its frame is rendered
// while a present slot is free (3), else when the frame is shown. Returns the time (ms) from frame
// `from` until 20 frames in a row came at `want_ms` or faster.
static double recover(uint64_t hold_ns, int ahead, const double *work_ms, int frames, int from, double want_ms) {
    enum { kMaxFrames = 2000, kSlots = 3, kLag = 1 };
    static uint64_t shown[kMaxFrames], start[kMaxFrames], flipped[kMaxFrames];
    ps4_step_pacer sp = {.hold_ns = hold_ns};
    ps4_step_counter sc = {0};
    uint64_t free_at = 1000ull * MS; // when the title may start its next frame
    int quick = 0;
    for (int i = 0; i < frames; i++) {
        start[i] = free_at;
        const uint64_t rendered = start[i] + (uint64_t)(work_ms[i] * 1e6);
        const uint32_t steps = ps4_step_counter_next(&sc, (uint32_t)(start[i] * 60 / 1000000000ull), kLag);
        const uint64_t taken = i && shown[i - 1] > rendered ? shown[i - 1] : rendered;
        shown[i] = ps4_step_pacer_plan(&sp, steps, taken);
        if (shown[i] < taken) shown[i] = taken;
        int busy = 0; // slots of frames still waiting for the display
        for (int k = i > 8 ? i - 8 : 0; k < i; k++) busy += shown[k] + MS > rendered;
        flipped[i] = busy < kSlots ? rendered : shown[i] + MS;
        if (i && flipped[i] < flipped[i - 1]) flipped[i] = flipped[i - 1]; // in order
        free_at = rendered;
        if (i >= ahead && flipped[i - ahead] > free_at) free_at = flipped[i - ahead];
        if (i <= from) continue;
        quick = (double)(start[i] - start[i - 1]) / 1e6 <= want_ms ? quick + 1 : 0;
        if (quick == 20) return (double)(start[i] - start[from]) / 1e6;
    }
    return 1e9;
}

static void test_scene_change(void) {
    enum { kLoad = 28, kAll = 1500 };
    static double work[kAll];
    for (int ahead = 0; ahead < 2; ahead++) {
        // a title that could run at 60 fps and more, after two seconds at 14 fps (a scene loads)
        for (int i = 0; i < kAll; i++) work[i] = i < kLoad ? 70 : 12;
        const double was = recover(PS4_STEP_HOLD_MAX_NS, ahead, work, kAll, kLoad, 18.5);
        const double now = recover(0, ahead, work, kAll, kLoad, 18.5);
        // the same from one long frame
        for (int i = 0; i < kAll; i++) work[i] = i == kLoad ? 170 : 12;
        const double was1 = recover(PS4_STEP_HOLD_MAX_NS, ahead, work, kAll, kLoad, 18.5);
        const double now1 = recover(0, ahead, work, kAll, kLoad, 18.5);
        printf("scene change (%d flips ahead): 20 frames in a row at 60 fps after %.1f s, after one long frame %.1f s "
               "(with a wait of 67 ms: %s, %s)\n", ahead, now / 1000, now1 / 1000,
               was < 1e9 ? "later" : "never", was1 < 1e9 ? "later" : "never");
        CHECK(now < 1500 && now1 < 1500);
        CHECK(ahead || was > 3000); // the fault the limit is for
        // a title at 40 ms a frame is never held back (each frame starts as soon as the one before is done)
        for (int i = 0; i < kAll; i++) work[i] = 40;
        CHECK(recover(0, ahead, work, kAll, 10, 40.01) < 1000);
    }
    // a limit of two steps would keep the rate down for good
    CHECK(PS4_STEP_HOLD_NS < 2 * 1000000000ull / 60);
}

int main(void) {
    test_scene_change();
    test_parse();
    test_steps();
    test_flip_pacer();
    test_step_pacer();
    test_replay();
    if (!fails) puts("present_pace: OK");
    return fails != 0;
}
