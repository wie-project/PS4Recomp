// Frame generation of the presented picture (PS4_FRAMEGEN=1, default off; docs/frame-generation.md).
// A PS4 title gives no motion vectors or depth to the presenter, so the presenter estimates the
// motion between two flipped frames itself (a block-matching pyramid on the GPU, ps4_framegen_msl.h)
// and hands it, with a flat depth, to MetalFX frame interpolation (MTLFXFrameInterpolator, macOS 26+),
// which makes ONE frame halfway between the two. The title's own frames, flips and game time are
// untouched: the generated frame only fills the display time a slow real frame would hold.
//
// Pacing on a display of refresh v: a real frame that took k refreshes (k from its flip interval) is
// shown as generated(N-1, N) after floor(k/2) v and then N after the rest (ceil(k/2) v), so the
// display gets two pictures per slow frame and the game's frame time is unchanged. Generation starts
// at the first real frame of PS4_FRAMEGEN_MIN_MS (default 45 ms = below ~22 fps) and stays on until
// the frames have been faster than that for 2 s: MetalFX frame interpolation keeps its own history,
// so an evaluation after a frame it did not see makes a wrong picture (probe 12-26); while on, every
// frame of 2+ refreshes gets its generated frame, a skipped one starts a new history (+ warm-up).
//
// Words (read once):
//   PS4_FRAMEGEN=0|1               off (default) | on
//   PS4_FRAMEGEN_LINES=<n>         working height (default 720; 360..1080); the generated frame has it
//   PS4_FRAMEGEN_MIN_MS=<ms>       shortest real frame interval that starts generation (default 45; with a
//                                  target 1.05 target periods = 35 ms at 30)
//   PS4_FRAMEGEN_TARGET=<fps>      locked presented rate (default 30; 0 = every refresh a slow frame spans,
//                                  the 12-26 mode). With a target the display gets one picture per target
//                                  period (33.3 ms at 30): the real frame when it is due, a generated frame
//                                  only in a period no real frame would reach (ps4_fg_plan_target); real frames
//                                  at the target rate get nothing added
//   PS4_FRAMEGEN_DUMP=<dir>:<skip s>:<count>  test word: the previous, generated and current frame of
//                                  `count` generations after `skip` s as raw BGRA (fg_<n>_{a,g,b}_WxH.raw)
//   PS4_FRAMEGEN_LOG=0             no 10 s line
// Pure helpers; host test pkg/hosttest/testdata/framegen (TestFrameGenPolicy).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ps4_fg_words {
    int on;        // 0 off, 1 on
    int lines;     // working height
    double min_ms; // shortest real interval that gets a generated frame
    bool log;      // the 10 s line
    int target;    // locked presented fps (0 = free: every refresh a slow frame spans)
} ps4_fg_words;

#define PS4_FG_LINES_DEFAULT 720
#define PS4_FG_MIN_MS_DEFAULT 45.0
#define PS4_FG_WARMUP 3      // MetalFX gives the current frame or a wrong one for 2-3 evaluations after a reset (probe 12-26)
#define PS4_FG_HOLD_S 2.0    // generation stays on until the frames have been fast this long
#define PS4_FG_CUT_MS 250.0  // a longer gap (load, pause, menu stall) starts a new history
#define PS4_FG_MAX_K 8       // above 8 refreshes per frame nothing is generated (loading screens)
#define PS4_FG_TARGET_DEFAULT 30
#define PS4_FG_SLOT_SNAP 0.05 // a period counts as empty when the next real frame is due > 0.05 P after it
#define PS4_FG_EMA 0.25       // weight of the newest interval in the expected one (flip jitter averages out)

// Parses the words; unknown values fall back to the default (off for PS4_FRAMEGEN).
static inline ps4_fg_words ps4_fg_parse(const char *on, const char *lines, const char *min_ms, const char *log) {
    ps4_fg_words w = {0, PS4_FG_LINES_DEFAULT, PS4_FG_MIN_MS_DEFAULT, true, 0};
    w.on = (on && !strcmp(on, "1")) ? 1 : 0;
    if (lines && *lines) {
        char *end = NULL;
        const long v = strtol(lines, &end, 10);
        if (end && !*end && v >= 360 && v <= 1080) w.lines = (int)v;
    }
    if (min_ms && *min_ms) {
        char *end = NULL;
        const double v = strtod(min_ms, &end);
        if (end && !*end && v >= 0 && v <= 1000) w.min_ms = v;
    }
    if (log && !strcmp(log, "0")) w.log = false;
    return w;
}

// PS4_FRAMEGEN_TARGET (default 30, 0 = free, 10..120) on top of ps4_fg_parse; with a target and no valid
// PS4_FRAMEGEN_MIN_MS of its own, generation starts at 1.05 target periods (35 ms at 30).
static inline void ps4_fg_parse_target(ps4_fg_words *w, const char *target, const char *min_ms) {
    w->target = PS4_FG_TARGET_DEFAULT;
    if (target && *target) {
        char *end = NULL;
        const long v = strtol(target, &end, 10);
        if (end && !*end && (v == 0 || (v >= 10 && v <= 120))) w->target = (int)v;
    }
    if (!w->target) return;
    int own = 0;
    if (min_ms && *min_ms) {
        char *end = NULL;
        const double v = strtod(min_ms, &end);
        own = end && !*end && v >= 0 && v <= 1000;
    }
    if (!own) w->min_ms = 1.05 * 1000.0 / w->target;
}

// The working size for a picture of sw x sh: its aspect at `lines` lines (never larger than the
// picture), width even. 0 = no picture.
static inline int ps4_fg_size(unsigned sw, unsigned sh, int lines, unsigned *w, unsigned *h) {
    if (!sw || !sh || lines <= 0) return 0;
    unsigned oh = (unsigned)lines < sh ? (unsigned)lines : sh;
    unsigned ow = (unsigned)llround((double)sw * oh / sh);
    ow &= ~1u;
    oh &= ~1u;
    if (ow < 16 || oh < 16) return 0;
    *w = ow;
    *h = oh;
    return 1;
}

// The pyramid of the motion search: level 1 is half the working size, each next level half again
// (rounded up), 4 levels.
#define PS4_FG_LEVELS 4
#ifndef PS4_FG_MEDIAN_FINEST
#define PS4_FG_MEDIAN_FINEST 1 // 3 x 3 median of the finest level's vectors too
#endif
#define PS4_FG_FINEST_DEFAULT 2 // PS4_FRAMEGEN_FINEST=1|2 (test word): the finest level searched
static inline void ps4_fg_level_size(unsigned w, unsigned h, int level, unsigned *lw, unsigned *lh) {
    unsigned x = w, y = h;
    for (int i = 0; i < level; i++) {
        x = (x + 1) / 2;
        y = (y + 1) / 2;
    }
    *lw = x ? x : 1;
    *lh = y ? y : 1;
}

// Search radius / window radius per level (1 = finest). Coarsest: +-3 px at 1/16 size (+-48 px of
// the working size, +-70 with the finer levels) without a prior; finer levels refine around 2x the
// coarser vector.
static inline void ps4_fg_level_search(int level, int *radius, int *window) {
    switch (level) {
    case 4: *radius = 3; *window = 2; break;
    case 3: *radius = 2; *window = 2; break;
    case 2: *radius = 1; *window = 2; break;
    default: *radius = 1; *window = 1; break;
    }
}

// On/off of generation with a hold (ps4_fg_words.min_ms starts it, PS4_FG_HOLD_S of fast frames ends it).
typedef struct ps4_fg_mode {
    int active;
    double fast_s; // time of fast frames in a row while active
} ps4_fg_mode;

static inline int ps4_fg_mode_frame(ps4_fg_mode *m, const ps4_fg_words *w, double interval_s) {
    if (!w->on || interval_s <= 0 || interval_s * 1000.0 > PS4_FG_CUT_MS) {
        m->active = 0;
        m->fast_s = 0;
        return 0;
    }
    if (interval_s * 1000.0 + 0.5 >= w->min_ms) {
        m->active = 1;
        m->fast_s = 0;
    } else if (m->active) {
        m->fast_s += interval_s;
        if (m->fast_s >= PS4_FG_HOLD_S) {
            m->active = 0;
            m->fast_s = 0;
        }
    }
    return m->active;
}

// The presentation plan of one real frame.
typedef struct ps4_fg_plan {
    int evaluate;       // 1: interpolate (keeps MetalFX's history: also 1-refresh frames while on)
    int generate;       // 1: show a generated frame before this one (evaluate and k >= 2)
    int k;              // refreshes this frame took (its flip interval rounded), 0 = unknown
    double gen_min_s;   // the generated frame's afterMinimumDuration (after the previous picture)
    double real_min_s;  // the real frame's afterMinimumDuration (after the generated one, else as paced)
    int cut;            // 1: start a new history (gap, first frame)
} ps4_fg_plan;

// interval_s: this frame's flip interval (render stamp minus the previous one; <= 0 = unknown/first);
// refresh_s: the display's refresh interval (0 = 1/60); active: ps4_fg_mode_frame; paced_min_s: what
// the presenter's pacing would give the frame without frame generation.
static inline ps4_fg_plan ps4_fg_plan_frame(int active, double interval_s, double refresh_s, double paced_min_s) {
    ps4_fg_plan p = {0, 0, 0, 0.0, paced_min_s, 0};
    if (refresh_s <= 0) refresh_s = 1.0 / 60.0;
    if (interval_s <= 0 || interval_s * 1000.0 > PS4_FG_CUT_MS) {
        p.cut = 1;
        return p;
    }
    int k = (int)llround(interval_s / refresh_s);
    if (k < 1) k = 1;
    p.k = k;
    if (!active || k > PS4_FG_MAX_K) return p;
    p.evaluate = 1;
    if (k < 2) return p; // nothing fits between two refreshes; interpolated all the same (history)
    p.generate = 1;
    const int first = k / 2, second = k - first;
    p.gen_min_s = first * refresh_s;
    p.real_min_s = second * refresh_s;
    // the frame as a whole is never shown sooner than the pacing allows (a flip-rate cap)
    if (paced_min_s > p.gen_min_s + p.real_min_s) p.real_min_s = paced_min_s - p.gen_min_s;
    return p;
}

// Locked presented rate (ps4_fg_words.target): the display gets at most one picture per target period
// P (the period rounded to whole refreshes: 2 at 60 Hz, 4 at 120), each real frame at least P after the
// previous picture (never above the target, no 2-picture bursts). The presenter's own estimate of when
// its last picture is shown (`clock`) says whether the display would go without a picture: if the real
// frame alone (at max(last + P, now)) would leave a period empty before the next real frame is due
// (now + the expected interval, a running average so a capped title's flip jitter does not count),
// a generated frame takes the earlier period and the real frame the next, P later. Real frames at the
// target rate never leave a period empty and get nothing added; at 20 fps every second real frame
// gets one (R G R R G R ...: 33.3 ms throughout), at 25 fps every fifth.
typedef struct ps4_fg_clock {
    double last; // estimated display time of the last picture (s, presenter clock), 0 = unknown
    double ema;  // expected real frame interval (s), 0 = none yet
} ps4_fg_clock;

static inline double ps4_fg_target_period(double refresh_s, int target) {
    if (refresh_s <= 0) refresh_s = 1.0 / 60.0;
    if (target <= 0) target = PS4_FG_TARGET_DEFAULT;
    int pr = (int)llround(1.0 / (target * refresh_s));
    if (pr < 1) pr = 1;
    return pr * refresh_s;
}

// now_s: when the real frame reached the presenter (same clock as clock->last).
static inline ps4_fg_plan ps4_fg_plan_target(int active, double interval_s, double now_s, double refresh_s, int target,
                                             double paced_min_s, ps4_fg_clock *clock) {
    ps4_fg_plan p = {0, 0, 0, 0.0, paced_min_s, 0};
    if (refresh_s <= 0) refresh_s = 1.0 / 60.0;
    const double P = ps4_fg_target_period(refresh_s, target);
    const double L = clock->last;
    if (interval_s <= 0 || interval_s * 1000.0 > PS4_FG_CUT_MS) {
        p.cut = 1;
        clock->last = now_s;
        clock->ema = 0;
        return p;
    }
    clock->ema = clock->ema > 0 ? clock->ema + PS4_FG_EMA * (interval_s - clock->ema) : interval_s;
    int k = (int)llround(interval_s / refresh_s);
    if (k < 1) k = 1;
    p.k = k;
    if (!active) {
        clock->last = (L > 0 && L + paced_min_s > now_s) ? L + paced_min_s : now_s;
        return p;
    }
    p.evaluate = k <= PS4_FG_MAX_K; // every frame while on: MetalFX's history stays whole
    // the earliest period this frame can take; the next real frame is due at now + the expected interval
    // and reaches the screen up to a refresh later (the presenter does not know the refresh phase)
    const double first = (L > 0 && L + P > now_s) ? L + P : now_s;
    const double next_shown = now_s + clock->ema + refresh_s;
    // a frame faster than the period never takes a generated one (the expected interval lags a speed-up)
    if (p.evaluate && interval_s > P && next_shown > first + P + PS4_FG_SLOT_SNAP * P) {
        p.generate = 1;
        p.gen_min_s = P;
        p.real_min_s = P;
        clock->last = first + P;
        return p;
    }
    if (p.real_min_s < P) p.real_min_s = P;
    clock->last = (L > 0 && L + p.real_min_s > now_s) ? L + p.real_min_s : now_s;
    return p;
}

// History of the interpolator: a cut (or the first frame) resets it; the first PS4_FG_WARMUP
// evaluations after a reset are encoded but not shown.
typedef struct ps4_fg_history {
    int frames;  // real frames in the ring since the last reset (0..2)
    int evals;   // evaluations since the last reset
    int last;    // the previous frame was evaluated
} ps4_fg_history;

// A new real frame enters the ring (cut: a new history first). Returns 1 when the frame is to be
// interpolated with the previous one: there is one and `want` (the plan generates). *reset tells the
// interpolator to drop its history: its first evaluation since the cut, or after a frame it did not
// evaluate (its own history would be one frame behind).
static inline int ps4_fg_history_frame(ps4_fg_history *h, int cut, int want, int *reset) {
    *reset = 0;
    if (cut) {
        h->frames = 0;
        h->evals = 0;
        h->last = 0;
    }
    if (h->frames < 2) h->frames++;
    if (h->frames < 2 || !want) {
        h->last = 0;
        return 0;
    }
    if (!h->last) h->evals = 0;
    if (h->evals == 0) *reset = 1;
    h->evals++;
    h->last = 1;
    return 1;
}

// Whether the evaluation just counted is past the warm-up.
static inline int ps4_fg_history_showable(const ps4_fg_history *h) {
    return h->evals > PS4_FG_WARMUP;
}

// The 10 s line's counters.
typedef struct ps4_fg_interval {
    uint64_t real, generated, warmup, fast, cut, refused, held; // held: real frames shown from the held queue
    double gpu_ms[40];
    int gpu_n;
} ps4_fg_interval;

static inline int ps4_fg_cmp_double(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

// "[framegen] 10.0 s: 200 real, 190 generated (39.0 shown/s), warm-up 3, fast 7, cuts 1, refused 0, held 0;
// GPU 3.10 ms median, 4.20 max (12 samples); 61.2 MiB"
static inline int ps4_fg_format_line(ps4_fg_interval *iv, double secs, double mib, char *out, size_t n) {
    double med = 0, mx = 0;
    if (iv->gpu_n > 0) {
        qsort(iv->gpu_ms, (size_t)iv->gpu_n, sizeof(double), ps4_fg_cmp_double);
        med = iv->gpu_ms[iv->gpu_n / 2];
        mx = iv->gpu_ms[iv->gpu_n - 1];
    }
    const double shown = secs > 0 ? (double)(iv->real + iv->generated) / secs : 0;
    return snprintf(out, n,
                    "[framegen] %.1f s: %llu real, %llu generated (%.1f shown/s), warm-up %llu, fast %llu, cuts %llu, "
                    "refused %llu, held %llu; GPU %.2f ms median, %.2f max (%d samples); %.1f MiB",
                    secs, (unsigned long long)iv->real, (unsigned long long)iv->generated, shown,
                    (unsigned long long)iv->warmup, (unsigned long long)iv->fast, (unsigned long long)iv->cut,
                    (unsigned long long)iv->refused, (unsigned long long)iv->held, med, mx, iv->gpu_n, mib);
}

// PS4_FRAMEGEN_DUMP=<dir>:<skip s>:<count>. Returns 1 with the parts.
static inline int ps4_fg_dump_parse(const char *s, char *dir, size_t dir_sz, double *skip, long *count) {
    if (!s || !*s) return 0;
    const char *c2 = strrchr(s, ':');
    if (!c2 || c2 == s) return 0;
    const char *c1 = c2 - 1;
    while (c1 > s && *c1 != ':') c1--;
    if (*c1 != ':' || c1 == s) return 0;
    const size_t dl = (size_t)(c1 - s);
    if (dl + 1 > dir_sz) return 0;
    char *e1 = NULL, *e2 = NULL;
    const double sk = strtod(c1 + 1, &e1);
    const long ct = strtol(c2 + 1, &e2, 10);
    if (e1 != c2 || !e2 || *e2 || sk < 0 || ct <= 0) return 0;
    memcpy(dir, s, dl);
    dir[dl] = 0;
    *skip = sk;
    *count = ct;
    return 1;
}
