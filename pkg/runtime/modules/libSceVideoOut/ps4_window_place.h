// SPDX-License-Identifier: GPL-2.0-or-later
//
// Where the PS4 presenter's window goes and whether it takes focus, from the environment. The pure part, no AppKit
// (ps4_metal_screen.m gathers the screens and applies the result; host test pkg/hosttest/testdata/window_place).
//
// PS4_WINDOW_SCREEN=<builtin|main|index>[:tl|:tr|:bl|:br|:corner|:center]: which display and which corner of its
// usable area; a bare display name
// centres the window; builtin is the laptop panel, falling back to the main display. Unset: the presenter's own
// place (100,100 on the main display), as before.
// PS4_WINDOW_PERCENT=1..100 (default 30): with PS4_WINDOW_SCREEN, the picture takes the largest size of its own
// aspect inside this percent of the display's usable area (at least 320x180).
// PS4_BACKGROUND_WINDOW (automated runs; the pad takes its scripts only): "visible" keeps the window at the normal
// level in front without activating the app, to be watched; any other value (1) puts it at desktop level behind
// everything.
#pragma once
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { PS4_WSCREEN_UNSET = 0, PS4_WSCREEN_BUILTIN, PS4_WSCREEN_MAIN, PS4_WSCREEN_INDEX };
enum { PS4_WCORNER_CENTER = 0, PS4_WCORNER_TL, PS4_WCORNER_TR, PS4_WCORNER_BL, PS4_WCORNER_BR };
enum { PS4_BG_NONE = 0, PS4_BG_DESKTOP, PS4_BG_VISIBLE };

typedef struct {
    int screen; // PS4_WSCREEN_*
    int index;  // PS4_WSCREEN_INDEX
    int corner; // PS4_WCORNER_*
} Ps4WindowSpec;

typedef struct {
    double x, y, w, h; // Cocoa screen coordinates: origin bottom-left, y up
} Ps4WindowRect;

// 1: *out is set from spec. 0: spec is unset or empty (*out: unset). -1: not a display (*out: unset).
static inline int ps4_window_spec_parse(const char *spec, Ps4WindowSpec *out) {
    memset(out, 0, sizeof(*out));
    if (!spec || !*spec) return 0;
    const char *colon = strchr(spec, ':');
    const size_t n = colon ? (size_t)(colon - spec) : strlen(spec);
    if (n == 7 && !strncmp(spec, "builtin", 7)) {
        out->screen = PS4_WSCREEN_BUILTIN;
    } else if (n == 4 && !strncmp(spec, "main", 4)) {
        out->screen = PS4_WSCREEN_MAIN;
    } else {
        char num[16];
        if (n == 0 || n >= sizeof(num)) return -1;
        memcpy(num, spec, n);
        num[n] = 0;
        char *end = NULL;
        const long v = strtol(num, &end, 10);
        if (end == num || *end || v < 0 || v > 15) return -1;
        out->screen = PS4_WSCREEN_INDEX;
        out->index = (int)v;
    }
    if (colon) {
        const char *w = colon + 1;
        if (!strcmp(w, "tl")) out->corner = PS4_WCORNER_TL;
        else if (!strcmp(w, "tr")) out->corner = PS4_WCORNER_TR;
        else if (!strcmp(w, "bl")) out->corner = PS4_WCORNER_BL;
        else if (!strcmp(w, "br") || !strcmp(w, "corner")) out->corner = PS4_WCORNER_BR;
        // anything else (center, ...): centred
    }
    return 1;
}

// Which of the n displays (display 0 is the main one, the menu bar's) the window goes to; -1 when there is none.
// builtin[i]: display i is the laptop panel (CGDisplayIsBuiltin).
static inline int ps4_window_choose_screen(const Ps4WindowSpec *s, const int *builtin, int n) {
    if (n <= 0) return -1;
    if (s->screen == PS4_WSCREEN_BUILTIN)
        for (int i = 0; i < n; i++)
            if (builtin[i]) return i;
    if (s->screen == PS4_WSCREEN_INDEX && s->index < n) return s->index;
    return 0;
}

static inline int ps4_window_percent(const char *env) {
    char *end = NULL;
    const long v = env && *env ? strtol(env, &end, 10) : 0;
    return env && *env && end != env && !*end && v >= 1 && v <= 100 ? (int)v : 30;
}

// The content rectangle for a src_w x src_h picture in the display's usable area `vis`. The title bar above the
// content (title_bar points high, from the window's style) stays inside `vis` too.
static inline Ps4WindowRect ps4_window_place(const Ps4WindowSpec *s, Ps4WindowRect vis, int src_w, int src_h,
                                             int percent, double title_bar) {
    if (title_bar < 0) title_bar = 0;
    double bw = floor(vis.w * percent / 100), bh = floor(vis.h * percent / 100);
    if (bw < 320) bw = 320;
    if (bh < 180) bh = 180;
    if (bh > vis.h - title_bar) bh = vis.h - title_bar;
    if (src_w <= 0 || src_h <= 0) {
        src_w = 1920;
        src_h = 1080;
    }
    double w = bw, h = bw * src_h / src_w;
    if (h > bh) {
        h = bh;
        w = bh * src_w / src_h;
    }
    Ps4WindowRect r = {0, 0, floor(w), floor(h)};
    const double room_h = vis.h - title_bar;
    r.x = vis.x + floor((vis.w - r.w) / 2);
    r.y = vis.y + floor((room_h - r.h) / 2);
    if (s->corner == PS4_WCORNER_TL || s->corner == PS4_WCORNER_BL) r.x = vis.x;
    if (s->corner == PS4_WCORNER_TR || s->corner == PS4_WCORNER_BR) r.x = vis.x + vis.w - r.w;
    if (s->corner == PS4_WCORNER_TL || s->corner == PS4_WCORNER_TR) r.y = vis.y + room_h - r.h;
    if (s->corner == PS4_WCORNER_BL || s->corner == PS4_WCORNER_BR) r.y = vis.y;
    return r;
}

static inline int ps4_background_mode(const char *env) {
    if (!env) return PS4_BG_NONE;
    return strcmp(env, "visible") == 0 ? PS4_BG_VISIBLE : PS4_BG_DESKTOP;
}
