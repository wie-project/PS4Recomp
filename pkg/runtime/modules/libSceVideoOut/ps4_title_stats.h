// SPDX-License-Identifier: GPL-2.0-or-later
//
// Frame rate and frame time for the window title ("<title> - 29.9 fps  33.4 ms (max 41.2)").
// Pure C, not thread-safe (the caller serialises); times are seconds of any monotonic clock.
#ifndef PS4_TITLE_STATS_H
#define PS4_TITLE_STATS_H

#include <stdbool.h>
#include <stdio.h>

typedef struct {
    double start; // start of the current window, 0 = none yet
    double last;  // previous present
    double max_s; // longest gap between two presents in the window
    unsigned frames;
} ps4_title_stats;

#define PS4_TITLE_STATS_WINDOW_S 0.5

// Counts one presented frame. True when `out` got a new text (about twice a second; after a long
// stall with the first frame that follows it).
static inline bool ps4_title_stats_present(ps4_title_stats *t, double now, char *out, size_t cap) {
    if (t->last <= 0.0 || now < t->last) { // first frame, or the clock went back: start over
        t->start = t->last = now;
        t->max_s = 0.0;
        t->frames = 0;
        return false;
    }
    const double gap = now - t->last;
    t->last = now;
    t->frames++;
    if (gap > t->max_s) t->max_s = gap;
    const double span = now - t->start;
    if (span < PS4_TITLE_STATS_WINDOW_S) return false;
    snprintf(out, cap, "%.1f fps  %.1f ms (max %.1f)", t->frames / span, span * 1000.0 / t->frames, t->max_s * 1000.0);
    t->start = now;
    t->max_s = 0.0;
    t->frames = 0;
    return true;
}

#endif
