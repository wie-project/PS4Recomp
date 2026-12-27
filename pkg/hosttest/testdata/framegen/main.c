// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the frame generation policy (pkg/runtime/modules/libSceVideoOut/ps4_framegen.h): words, working
// size, pyramid, the presentation plan on fixed and fast displays, the flip-rate floor, the interpolator history
// (cuts, warm-up, frames shown as they are), the 10 s line and the dump word.
#include <stdio.h>
#include <string.h>
#include "ps4_framegen.h"

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)
#define NEAR(a, b) (fabs((a) - (b)) < 1e-9)

static const double V60 = 1.0 / 60.0, V120 = 1.0 / 120.0;

static void words(void) {
    ps4_fg_words w = ps4_fg_parse(NULL, NULL, NULL, NULL);
    CHECK(w.on == 0 && w.lines == 720 && NEAR(w.min_ms, 45.0) && w.log);
    w = ps4_fg_parse("1", "540", "30", "0");
    CHECK(w.on == 1 && w.lines == 540 && NEAR(w.min_ms, 30.0) && !w.log);
    w = ps4_fg_parse("yes", "2000", "-1", "1"); // unknown on, out-of-range lines/ms -> defaults
    CHECK(w.on == 0 && w.lines == 720 && NEAR(w.min_ms, 45.0) && w.log);
    w = ps4_fg_parse("1", "720x", "4o", NULL);
    CHECK(w.on == 1 && w.lines == 720 && NEAR(w.min_ms, 45.0));
}

static void size(void) {
    unsigned w = 0, h = 0;
    CHECK(ps4_fg_size(1920, 1080, 720, &w, &h) && w == 1280 && h == 720);
    CHECK(ps4_fg_size(1280, 720, 1080, &w, &h) && w == 1280 && h == 720); // never larger than the picture
    CHECK(ps4_fg_size(1920, 1080, 540, &w, &h) && w == 960 && h == 540);
    CHECK(ps4_fg_size(1921, 1081, 721, &w, &h) && (w & 1) == 0 && (h & 1) == 0);
    CHECK(!ps4_fg_size(0, 1080, 720, &w, &h));
    CHECK(!ps4_fg_size(8, 8, 720, &w, &h));
    unsigned lw, lh;
    ps4_fg_level_size(1280, 720, 1, &lw, &lh);
    CHECK(lw == 640 && lh == 360);
    ps4_fg_level_size(1280, 720, 4, &lw, &lh);
    CHECK(lw == 80 && lh == 45);
    ps4_fg_level_size(1279, 719, 4, &lw, &lh); // rounded up
    CHECK(lw == 80 && lh == 45);
    int r, win;
    ps4_fg_level_search(4, &r, &win);
    CHECK(r == 3 && win == 2);
    ps4_fg_level_search(1, &r, &win);
    CHECK(r == 1 && win == 1);
}

static void plan60(void) {
    // 20 fps on 60 Hz: k = 3 -> generated after 1 refresh, real after 2 more
    ps4_fg_plan p = ps4_fg_plan_frame(1, 0.050, V60, 2 * V60);
    CHECK(p.generate && p.k == 3 && NEAR(p.gen_min_s, V60) && NEAR(p.real_min_s, 2 * V60) && !p.cut);
    // 15 fps: k = 4 -> 2 + 2 (30 shown, even)
    p = ps4_fg_plan_frame(1, 0.0667, V60, 2 * V60);
    CHECK(p.generate && p.k == 4 && NEAR(p.gen_min_s, 2 * V60) && NEAR(p.real_min_s, 2 * V60));
    // 30 fps while active: k = 2 -> 1 + 1
    p = ps4_fg_plan_frame(1, 0.0333, V60, 2 * V60);
    CHECK(p.generate && p.k == 2 && NEAR(p.gen_min_s, V60) && NEAR(p.real_min_s, V60));
    // a 60 fps frame: nothing between two refreshes
    p = ps4_fg_plan_frame(1, 0.0167, V60, 0);
    CHECK(!p.generate && p.evaluate && p.k == 1); // still interpolated: MetalFX's history stays whole
    p = ps4_fg_plan_frame(1, 0.050, V60, 0);
    CHECK(p.evaluate && p.generate);
    // inactive: never, the pacing's duration kept
    p = ps4_fg_plan_frame(0, 0.050, V60, 2 * V60);
    CHECK(!p.generate && !p.evaluate && NEAR(p.real_min_s, 2 * V60));
    // unknown refresh = 60 Hz
    p = ps4_fg_plan_frame(1, 0.050, 0, 0);
    CHECK(p.generate && p.k == 3 && NEAR(p.gen_min_s, V60));
    // a 4-refresh flip-rate floor on a 3-refresh frame: the real frame waits for the rest
    p = ps4_fg_plan_frame(1, 0.050, V60, 4 * V60);
    CHECK(p.generate && NEAR(p.gen_min_s + p.real_min_s, 4 * V60));
}

static void plan120(void) {
    // 20 fps on ProMotion 120: k = 6 -> 3 + 3 (40 shown, even)
    ps4_fg_plan p = ps4_fg_plan_frame(1, 0.050, V120, 0);
    CHECK(p.generate && p.k == 6 && NEAR(p.gen_min_s, 3 * V120) && NEAR(p.real_min_s, 3 * V120));
    // 22 fps (45.5 ms): k = 5 -> 2 + 3
    p = ps4_fg_plan_frame(1, 0.0455, V120, 0);
    CHECK(p.generate && p.k == 5 && NEAR(p.gen_min_s, 2 * V120) && NEAR(p.real_min_s, 3 * V120));
}

static void cuts(void) {
    ps4_fg_plan p = ps4_fg_plan_frame(1, 0, V60, V60); // first frame
    CHECK(p.cut && !p.generate && NEAR(p.real_min_s, V60));
    p = ps4_fg_plan_frame(1, 0.300, V60, 0); // a load stall
    CHECK(p.cut && !p.generate);
    p = ps4_fg_plan_frame(1, 0.200, V60, 0); // 12 refreshes: no cut, but nothing generated
    CHECK(!p.cut && !p.generate && !p.evaluate && p.k == 12);
}

static void mode(void) {
    ps4_fg_words w = ps4_fg_parse("1", NULL, NULL, NULL);
    ps4_fg_mode m = {0, 0};
    CHECK(!ps4_fg_mode_frame(&m, &w, 0.0333)); // 30 fps: not needed
    CHECK(ps4_fg_mode_frame(&m, &w, 0.050));   // a slow frame starts it
    for (int i = 0; i < 59; i++) CHECK(ps4_fg_mode_frame(&m, &w, 0.0333)); // held through < 2 s of fast frames
    CHECK(ps4_fg_mode_frame(&m, &w, 0.0333));  // 1.998 s
    CHECK(!ps4_fg_mode_frame(&m, &w, 0.0333)); // 2 s of fast frames end it
    CHECK(ps4_fg_mode_frame(&m, &w, 0.0455));  // 45.5 ms >= 45
    CHECK(!ps4_fg_mode_frame(&m, &w, 0.300));  // a stall ends it at once
    CHECK(ps4_fg_mode_frame(&m, &w, 0.060));
    CHECK(!ps4_fg_mode_frame(&m, &w, 0));      // unknown interval (first frame) too
    ps4_fg_words off = ps4_fg_parse("0", NULL, NULL, NULL);
    ps4_fg_mode m2 = {0, 0};
    CHECK(!ps4_fg_mode_frame(&m2, &off, 0.080));
    ps4_fg_words w30 = ps4_fg_parse("1", NULL, "30", NULL);
    ps4_fg_mode m3 = {0, 0};
    CHECK(ps4_fg_mode_frame(&m3, &w30, 0.0333)); // MIN_MS=30: 30 fps frames start it
}

// Locked presented rate: simulates the presenter's chain of afterMinimumDuration presents on a display of
// refresh v (each picture shown at the first refresh >= max(arrival, previous + its minimum)) for a stream of
// real frame intervals, and returns the shown intervals (ms) and the generated count.
typedef struct sim {
    double iv_ms[4096];
    int n, gen, real;
} sim;

static void simulate_at(const double *frame_ms, int frames, double v, int target, double start, sim *out) {
    ps4_fg_words w = ps4_fg_parse("1", NULL, NULL, NULL);
    char t[8];
    snprintf(t, sizeof t, "%d", target);
    ps4_fg_parse_target(&w, t, NULL);
    ps4_fg_mode m = {0, 0};
    ps4_fg_history h = {0, 0, 0};
    ps4_fg_clock ck = {0, 0};
    double arrive = start, last_shown = -1;
    memset(out, 0, sizeof *out);
    for (int i = 0; i < frames; i++) {
        const double iv = i ? frame_ms[i] / 1000.0 : 0;
        arrive += iv;
        const int active = ps4_fg_mode_frame(&m, &w, iv);
        const ps4_fg_plan p = ps4_fg_plan_target(active, iv, arrive, v, w.target, 2 * V60, &ck);
        int reset;
        const int eval = ps4_fg_history_frame(&h, p.cut, p.evaluate, &reset);
        const int show_gen = eval && p.generate && ps4_fg_history_showable(&h);
        double mins[2];
        int pics = 0;
        if (show_gen) mins[pics++] = p.gen_min_s;
        mins[pics++] = show_gen ? p.real_min_s : (p.cut ? 2 * V60 : p.real_min_s);
        for (int j = 0; j < pics; j++) {
            double at = arrive;
            if (last_shown >= 0 && last_shown + mins[j] > at) at = last_shown + mins[j];
            at = ceil(at / v - 1e-6) * v; // next refresh
            if (last_shown >= 0 && out->n < 4096) out->iv_ms[out->n++] = (at - last_shown) * 1000.0;
            last_shown = at;
        }
        out->gen += show_gen;
        out->real++;
    }
}

static void simulate(const double *frame_ms, int frames, double v, int target, sim *out) {
    simulate_at(frame_ms, frames, v, target, 1.0, out);
}

static int count_under(const sim *s, int from, double ms) {
    int c = 0;
    for (int i = from; i < s->n; i++) c += s->iv_ms[i] < ms;
    return c;
}

static void target(void) {
    ps4_fg_words w = ps4_fg_parse("1", NULL, NULL, NULL);
    ps4_fg_parse_target(&w, NULL, NULL);
    CHECK(w.target == 30 && fabs(w.min_ms - 35.0) < 0.01); // default: locked at 30, starts at 1.05 periods
    w = ps4_fg_parse("1", NULL, "45", NULL);
    ps4_fg_parse_target(&w, "30", "45");
    CHECK(w.target == 30 && NEAR(w.min_ms, 45.0)); // its own MIN_MS is kept
    w = ps4_fg_parse("1", NULL, NULL, NULL);
    ps4_fg_parse_target(&w, "0", NULL);
    CHECK(w.target == 0 && NEAR(w.min_ms, 45.0)); // free mode: the 12-26 behaviour
    ps4_fg_parse_target(&w, "5", NULL);
    CHECK(w.target == 30); // out of range -> default
    ps4_fg_parse_target(&w, "60", NULL);
    CHECK(w.target == 60 && fabs(w.min_ms - 17.5) < 0.01);

    // single frames, 60 Hz, P = 2 refreshes
    ps4_fg_clock ck = {1.0333, 0}; // a picture already queued for now: the real frame takes the next period
    ps4_fg_plan p = ps4_fg_plan_target(1, 0.0333, 1.0333, V60, 30, 2 * V60, &ck);
    CHECK(!p.generate && p.evaluate && NEAR(p.real_min_s, 2 * V60) && fabs(ck.last - 1.0667) < 1e-3);
    ck.last = 1.0, ck.ema = 0;
    p = ps4_fg_plan_target(1, 0.0667, 1.0667, V60, 30, 2 * V60, &ck); // 15 fps: one generated, 2 + 2 refreshes
    CHECK(p.generate && NEAR(p.gen_min_s, 2 * V60) && NEAR(p.real_min_s, 2 * V60) && fabs(ck.last - 1.1) < 1e-3);
    ck.last = 1.0, ck.ema = 0;
    p = ps4_fg_plan_target(1, 0.050, 1.050, V60, 30, 2 * V60, &ck); // 20 fps, display idle: generated now, real next
    CHECK(p.generate && fabs(ck.last - 1.0833) < 1e-3);
    ck.last = 1.0, ck.ema = 0;
    p = ps4_fg_plan_target(1, 0.0167, 1.0167, V60, 30, 0, &ck); // an early real frame: shown, a period after the last
    CHECK(!p.generate && NEAR(p.real_min_s, 2 * V60) && fabs(ck.last - 1.0333) < 1e-3);
    ck.last = 1.0, ck.ema = 0.080; // a speed-up while the expected interval still says 12.5 fps: no generated frame
    p = ps4_fg_plan_target(1, 0.0167, 1.0167, V60, 30, 0, &ck);
    CHECK(!p.generate && p.evaluate && NEAR(p.real_min_s, 2 * V60));
    ck.last = 1.0, ck.ema = 0;
    p = ps4_fg_plan_target(0, 0.050, 1.05, V60, 30, 2 * V60, &ck); // inactive: nothing, clock still kept
    CHECK(!p.generate && !p.evaluate && NEAR(p.real_min_s, 2 * V60) && fabs(ck.last - 1.05) < 1e-3);
    p = ps4_fg_plan_target(1, 0.300, 1.35, V60, 30, 2 * V60, &ck); // stall: cut, clock restarts at now
    CHECK(p.cut && !p.generate && NEAR(ck.last, 1.35));
    ck.last = 1.0333, ck.ema = 0;
    p = ps4_fg_plan_target(1, 0.0333, 1.0333, V120, 30, 0, &ck); // ProMotion: P = 4 refreshes
    CHECK(!p.generate && NEAR(p.real_min_s, 4 * V120));
    CHECK(NEAR(ps4_fg_target_period(V120, 30), 4 * V120) && NEAR(ps4_fg_target_period(0, 30), 2 * V60));
    ck.last = 1.0, ck.ema = 0;
    p = ps4_fg_plan_target(1, 0.100, 1.1, V60, 30, 2 * V60, &ck); // 10 fps: one generated (one per real at most)
    CHECK(p.generate && NEAR(p.gen_min_s, 2 * V60) && NEAR(p.real_min_s, 2 * V60));

    // streams through the simulated display: shown intervals never under 33.3 ms (no bursts, never > 30),
    // the steady state exactly 33.3 for real rates 15-30, nothing added at >= 30 real
    static double fr[600];
    sim s;
    const double rates[] = {15.0, 17.0, 20.0, 22.0, 25.0, 28.0};
    for (int r = 0; r < 6; r++) {
        for (int i = 0; i < 600; i++) fr[i] = 1000.0 / rates[r];
        simulate(fr, 600, V60, 30, &s);
        CHECK(count_under(&s, 0, 33.0) == 0);
        int off = 0;
        for (int i = 40; i < s.n; i++) off += fabs(s.iv_ms[i] - 33.333) > 0.5;
        CHECK(off == 0); // locked, even
        const double shown_s = 600 / rates[r];
        const double gen_rate = s.gen / shown_s;
        CHECK(fabs(gen_rate - (30.0 - rates[r])) < 1.0); // generated = only what the real rate misses
        simulate(fr, 600, V120, 30, &s);
        CHECK(count_under(&s, 0, 33.0) == 0);
        simulate_at(fr, 600, V60, 30, 1.0071, &s); // frames off the refresh phase
        off = 0;
        for (int i = 40; i < s.n; i++) off += fabs(s.iv_ms[i] - 33.333) > 0.5;
        CHECK(off == 0 && count_under(&s, 0, 33.0) == 0);
    }
    // 22 fps with +-4 ms of noise: still never under a period, and at most a few 50 ms intervals
    unsigned seed = 12345;
    for (int i = 0; i < 600; i++) {
        seed = seed * 1103515245u + 12345u;
        fr[i] = 45.45 + ((double)((seed >> 16) % 801) / 100.0 - 4.0);
    }
    simulate(fr, 600, V60, 30, &s);
    {
        int off = 0;
        for (int i = 40; i < s.n; i++) off += fabs(s.iv_ms[i] - 33.333) > 0.5;
        CHECK(count_under(&s, 0, 33.0) == 0 && off <= 10);
    }
    // real at 30 with flip jitter (alternating 40 / 26.7 ms, a few long frames): nothing generated
    for (int i = 0; i < 600; i++) fr[i] = (i % 2) ? 26.67 : 40.0;
    fr[100] = 45.0, fr[101] = 21.67;
    simulate(fr, 600, V60, 30, &s);
    CHECK(s.gen == 0);
    CHECK(count_under(&s, 0, 33.0) == 0);
    for (int i = 0; i < 600; i++) fr[i] = 33.333;
    simulate(fr, 600, V60, 30, &s);
    CHECK(s.gen == 0);
    // a real 30 -> 20 -> 30 sequence: generated frames only in the slow part, none once it is back at 30
    for (int i = 0; i < 600; i++) fr[i] = (i >= 100 && i < 300) ? 50.0 : 33.333;
    simulate(fr, 600, V60, 30, &s);
    CHECK(s.gen > 90 && s.gen <= 100);
    CHECK(count_under(&s, 0, 33.0) == 0);
    // 28.6 fps real (35 ms): about 1.4 generated per second, never two pictures closer than a period
    for (int i = 0; i < 600; i++) fr[i] = 35.0;
    simulate(fr, 600, V60, 30, &s);
    CHECK(s.gen >= 18 && s.gen <= 34 && count_under(&s, 0, 33.0) == 0);
}

static void history(void) {
    ps4_fg_history h = {0, 0, 0};
    int reset;
    CHECK(!ps4_fg_history_frame(&h, 1, 1, &reset) && !reset); // first frame: nothing before it
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && reset);   // first evaluation resets the interpolator
    CHECK(!ps4_fg_history_showable(&h));
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && !reset);
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && !reset);
    CHECK(!ps4_fg_history_showable(&h)); // 3 warm-up evaluations
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && !reset);
    CHECK(ps4_fg_history_showable(&h));
    // a frame not evaluated: the next evaluation resets (MetalFX's own history would be a frame behind)
    CHECK(!ps4_fg_history_frame(&h, 0, 0, &reset) && !reset);
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && reset && !ps4_fg_history_showable(&h));
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && !reset && !ps4_fg_history_showable(&h));
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && !reset && !ps4_fg_history_showable(&h));
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && !reset && ps4_fg_history_showable(&h));
    // a cut starts over: no previous frame, then a reset and the warm-up again
    CHECK(!ps4_fg_history_frame(&h, 1, 1, &reset));
    CHECK(ps4_fg_history_frame(&h, 0, 1, &reset) && reset && !ps4_fg_history_showable(&h));
    // fast frames only after a cut: never an evaluation, never a reset
    ps4_fg_history f = {0, 0, 0};
    for (int i = 0; i < 5; i++) CHECK(!ps4_fg_history_frame(&f, i == 0, 0, &reset) && !reset);
    CHECK(f.evals == 0 && f.frames == 2);
}

static void line(void) {
    ps4_fg_interval iv;
    memset(&iv, 0, sizeof iv);
    iv.real = 200;
    iv.generated = 190;
    iv.warmup = 3;
    iv.fast = 7;
    iv.held = 12;
    iv.gpu_ms[0] = 4.0;
    iv.gpu_ms[1] = 2.0;
    iv.gpu_ms[2] = 3.0;
    iv.gpu_n = 3;
    char buf[384];
    ps4_fg_format_line(&iv, 10.0, 55.2, buf, sizeof buf);
    CHECK(strstr(buf, "200 real, 190 generated (39.0 shown/s)") != NULL);
    CHECK(strstr(buf, "refused 0, held 12; GPU") != NULL);
    CHECK(strstr(buf, "GPU 3.00 ms median, 4.00 max (3 samples); 55.2 MiB") != NULL);
    memset(&iv, 0, sizeof iv);
    ps4_fg_format_line(&iv, 0, 0, buf, sizeof buf); // empty, no division by zero
    CHECK(strstr(buf, "(0.0 shown/s)") != NULL);
}

static void dump(void) {
    char d[64];
    double skip;
    long n;
    CHECK(ps4_fg_dump_parse("/tmp/x:30:12", d, sizeof d, &skip, &n) && !strcmp(d, "/tmp/x") && NEAR(skip, 30) && n == 12);
    CHECK(ps4_fg_dump_parse("/a:b/c:1.5:2", d, sizeof d, &skip, &n) && !strcmp(d, "/a:b/c") && NEAR(skip, 1.5) && n == 2);
    CHECK(!ps4_fg_dump_parse("/tmp/x:30", d, sizeof d, &skip, &n));
    CHECK(!ps4_fg_dump_parse("/tmp/x:30:0", d, sizeof d, &skip, &n));
    CHECK(!ps4_fg_dump_parse(":30:2", d, sizeof d, &skip, &n));
    CHECK(!ps4_fg_dump_parse(NULL, d, sizeof d, &skip, &n));
    char small[4];
    CHECK(!ps4_fg_dump_parse("/tmp/x:1:1", small, sizeof small, &skip, &n));
}

int main(int argc, char **argv) {
    const char *c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "words")) words();
    else if (!strcmp(c, "size")) size();
    else if (!strcmp(c, "plan-60hz")) plan60();
    else if (!strcmp(c, "plan-120hz")) plan120();
    else if (!strcmp(c, "cuts")) cuts();
    else if (!strcmp(c, "mode")) mode();
    else if (!strcmp(c, "history")) history();
    else if (!strcmp(c, "line")) line();
    else if (!strcmp(c, "dump")) dump();
    else if (!strcmp(c, "target")) target();
    else {
        fprintf(stderr, "unknown case %s\n", c);
        return 2;
    }
    if (fails) return 1;
    printf("PASS %s\n", c);
    return 0;
}
