// The on-screen notice of shader compiles: what it shows and when (the window's bottom-left corner;
// drawn by ps4_compile_notice_view.h). Pure C, one owner thread; times are milliseconds of any
// monotonic clock.
//   card   "PREPARING SHADERS  12 / 340" with a bar, while the start-up warm-up runs
//   badge  "COMPILING 7", while shaders or pipelines compile during play; a second line
//          "DRAW WAITING" while draws are left out of the picture until their shader is ready
// It appears after kDelay of continuous work (a short compile shows nothing) and stays kHold after
// the work ends (compiles in a row do not make it blink).
#ifndef PS4_COMPILE_NOTICE_H
#define PS4_COMPILE_NOTICE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ps4_metal_screen.h" // ps4_compile_counts

enum {
    PS4_NOTICE_DELAY_MS = 150,
    PS4_NOTICE_HOLD_MS = 1000,
    PS4_NOTICE_WAITING_MS = 500, // the second line stays this long after the last draw left out
};

typedef enum { PS4_NOTICE_HIDDEN, PS4_NOTICE_BADGE, PS4_NOTICE_CARD } ps4_notice_mode;

// What to draw. Filled completely (memset), so two views can be compared with memcmp.
typedef struct {
    ps4_notice_mode mode;
    char title[48]; // "COMPILING 7", "PREPARING SHADERS  12 / 340"
    char widest[48]; // the longest title of this card (its width does not change while it counts)
    char extra[24]; // badge: "DRAW WAITING"; card: "+3 new" (live compiles during the warm-up); or ""
    float bar;      // card: 0..1
} ps4_notice_view;

typedef struct {
    bool need;           // there is work
    uint64_t need_since; // since then, without a pause
    bool shown;
    uint64_t hold_until;
    uint64_t waiting_until;
    ps4_notice_mode mode;
    unsigned warm_total; // of the last warm-up shown
    uint64_t last;
} ps4_compile_notice;

// Advances to `now` with the renderer's counts and fills the view.
static inline void ps4_compile_notice_step(ps4_compile_notice *n, uint64_t now, const ps4_compile_counts *c,
                                           ps4_notice_view *v) {
    if (now < n->last) memset(n, 0, sizeof(*n)); // the clock went back: start over
    n->last = now;
    const bool warm = c->warm_done < c->warm_total;
    const int live = c->in_flight > 0 ? c->in_flight : 0;
    if (warm || live) {
        if (!n->need) n->need_since = now;
        n->need = true;
        if (now - n->need_since >= PS4_NOTICE_DELAY_MS) n->shown = true;
        n->hold_until = now + PS4_NOTICE_HOLD_MS;
        n->mode = warm ? PS4_NOTICE_CARD : PS4_NOTICE_BADGE;
        if (warm) n->warm_total = c->warm_total;
        if (live && c->draws_waiting) n->waiting_until = now + PS4_NOTICE_WAITING_MS;
    } else {
        n->need = false;
        if (now >= n->hold_until) n->shown = false;
    }

    memset(v, 0, sizeof(*v));
    if (!n->shown) return;
    v->mode = n->mode;
    if (v->mode == PS4_NOTICE_CARD) {
        const unsigned total = n->warm_total, done = warm ? c->warm_done : total;
        snprintf(v->title, sizeof(v->title), "PREPARING SHADERS  %u / %u", done, total);
        snprintf(v->widest, sizeof(v->widest), "PREPARING SHADERS  %u / %u", total, total);
        if (live) snprintf(v->extra, sizeof(v->extra), "+%d new", live);
        v->bar = total ? (float)done / (float)total : 1.0f;
    } else {
        snprintf(v->title, sizeof(v->title), "COMPILING %d", live > 1 ? live : 1);
        memcpy(v->widest, v->title, sizeof(v->widest));
        if (now < n->waiting_until) snprintf(v->extra, sizeof(v->extra), "DRAW WAITING");
    }
}

#endif
