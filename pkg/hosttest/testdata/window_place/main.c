// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the presenter window's placement helpers (pkg/runtime/modules/libSceVideoOut/ps4_window_place.h):
// PS4_WINDOW_SCREEN (which display, which corner), PS4_WINDOW_PERCENT (size) and PS4_BACKGROUND_WINDOW (focus).
// Pure arithmetic: no AppKit, no window. Run by TestWindowPlace (window_place_test.go).
#include <assert.h>
#include <stdio.h>

#include "ps4_window_place.h"

static Ps4WindowSpec Parse(const char *s, int want) {
    Ps4WindowSpec w;
    const int got = ps4_window_spec_parse(s, &w);
    if (got != want) {
        fprintf(stderr, "parse(\"%s\") = %d, want %d\n", s ? s : "(null)", got, want);
        assert(0);
    }
    return w;
}

// The rectangle lies inside the usable area, title bar (28 pt) included, with the picture's aspect.
static void CheckInside(Ps4WindowRect r, Ps4WindowRect vis, int w, int h) {
    assert(r.w >= 1 && r.h >= 1);
    assert(r.x >= vis.x && r.x + r.w <= vis.x + vis.w);
    assert(r.y >= vis.y && r.y + r.h + 28 <= vis.y + vis.h);
    assert(r.w * h <= r.h * w + w + h && r.h * w <= r.w * h + w + h); // aspect, up to the floor of a point
}

int main(void) {
    // PS4_WINDOW_SCREEN
    Parse(NULL, 0);
    Parse("", 0);
    Ps4WindowSpec s = Parse("builtin", 1);
    assert(s.screen == PS4_WSCREEN_BUILTIN && s.corner == PS4_WCORNER_CENTER);
    s = Parse("builtin:tl", 1);
    assert(s.screen == PS4_WSCREEN_BUILTIN && s.corner == PS4_WCORNER_TL);
    assert(Parse("main:tr", 1).corner == PS4_WCORNER_TR);
    assert(Parse("main:bl", 1).corner == PS4_WCORNER_BL);
    assert(Parse("main:br", 1).corner == PS4_WCORNER_BR);
    assert(Parse("main:corner", 1).corner == PS4_WCORNER_BR);
    assert(Parse("main:center", 1).corner == PS4_WCORNER_CENTER);
    assert(Parse("main:sideways", 1).corner == PS4_WCORNER_CENTER); // an unknown place -> centred
    s = Parse("2:tl", 1);
    assert(s.screen == PS4_WSCREEN_INDEX && s.index == 2 && s.corner == PS4_WCORNER_TL);
    Parse("left", -1);
    Parse("-1", -1);
    Parse("1x", -1);
    Parse(":tl", -1);
    printf("[+] PS4_WINDOW_SCREEN: displays and corners\n");

    // Which display: the laptop panel wherever it is listed, else the main one; an index when it exists.
    const int lid_second[3] = {0, 1, 0}, no_lid[2] = {0, 0};
    assert(ps4_window_choose_screen(&(Ps4WindowSpec){.screen = PS4_WSCREEN_BUILTIN}, lid_second, 3) == 1);
    assert(ps4_window_choose_screen(&(Ps4WindowSpec){.screen = PS4_WSCREEN_BUILTIN}, no_lid, 2) == 0);
    assert(ps4_window_choose_screen(&(Ps4WindowSpec){.screen = PS4_WSCREEN_MAIN}, lid_second, 3) == 0);
    assert(ps4_window_choose_screen(&(Ps4WindowSpec){.screen = PS4_WSCREEN_INDEX, .index = 2}, lid_second, 3) == 2);
    assert(ps4_window_choose_screen(&(Ps4WindowSpec){.screen = PS4_WSCREEN_INDEX, .index = 7}, lid_second, 3) == 0);
    assert(ps4_window_choose_screen(&(Ps4WindowSpec){.screen = PS4_WSCREEN_BUILTIN}, no_lid, 0) == -1);
    printf("[+] display choice: built-in panel, main fallback, index\n");

    // PS4_WINDOW_PERCENT
    assert(ps4_window_percent(NULL) == 30 && ps4_window_percent("") == 30 && ps4_window_percent("75") == 75);
    assert(ps4_window_percent("100") == 100 && ps4_window_percent("0") == 30 && ps4_window_percent("101") == 30);
    assert(ps4_window_percent("50%") == 30);

    // Placement on a laptop panel left of the main display (negative x), menu bar excluded: 1512x949 usable.
    const Ps4WindowRect lid = {-1512, 0, 1512, 949};
    const int percents[] = {1, 30, 60, 75, 100};
    for (int i = 0; i < (int)(sizeof(percents) / sizeof(percents[0])); i++)
        for (int c = PS4_WCORNER_CENTER; c <= PS4_WCORNER_BR; c++) {
            const Ps4WindowSpec sp = {.screen = PS4_WSCREEN_BUILTIN, .corner = c};
            CheckInside(ps4_window_place(&sp, lid, 1920, 1080, percents[i], 28), lid, 1920, 1080);
        }
    Ps4WindowRect r = ps4_window_place(&(Ps4WindowSpec){.corner = PS4_WCORNER_CENTER}, lid, 1920, 1080, 50, 28);
    assert(r.w == 756 && r.h == 425); // 50% of 1512 wide, the picture's aspect
    assert(r.x == -1512 + 378 && r.y == (949 - 28 - 425) / 2);
    r = ps4_window_place(&(Ps4WindowSpec){.corner = PS4_WCORNER_TL}, lid, 1920, 1080, 50, 28);
    assert(r.x == -1512 && r.y + r.h + 28 == 949); // title bar against the top of the usable area
    r = ps4_window_place(&(Ps4WindowSpec){.corner = PS4_WCORNER_BR}, lid, 1920, 1080, 50, 28);
    assert(r.x + r.w == 0 && r.y == 0);
    r = ps4_window_place(&(Ps4WindowSpec){.corner = PS4_WCORNER_CENTER}, lid, 0, 0, 30, 28);
    CheckInside(r, lid, 1920, 1080); // no picture size yet: 16:9
    // a taller title bar (another macOS version or style) is kept inside the usable area as well
    r = ps4_window_place(&(Ps4WindowSpec){.corner = PS4_WCORNER_TL}, lid, 1920, 1080, 100, 52);
    assert(r.y >= 0 && r.y + r.h + 52 == 949 && r.h <= 949 - 52);
    printf("[+] placement: inside the usable area with the title bar, the picture's aspect, each corner\n");

    // PS4_BACKGROUND_WINDOW
    assert(ps4_background_mode(NULL) == PS4_BG_NONE);
    assert(ps4_background_mode("1") == PS4_BG_DESKTOP && ps4_background_mode("") == PS4_BG_DESKTOP);
    assert(ps4_background_mode("visible") == PS4_BG_VISIBLE);
    printf("[+] PS4_BACKGROUND_WINDOW: unset, desktop level, visible\n");

    printf("[window-place] all passed\n");
    return 0;
}
