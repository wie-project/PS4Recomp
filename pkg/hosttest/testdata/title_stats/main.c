// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of ps4_title_stats.h, run by TestTitleStats (window_place_test.go). Pure arithmetic: no window, no GPU.
#include <stdio.h>
#include <string.h>
#include "ps4_title_stats.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    char s[96] = "";
    ps4_title_stats t = {0};
    // steady 20 fps: no text before half a second, then 20.0 fps / 50 ms
    double now = 100.0;
    int texts = 0;
    for (int i = 0; i <= 11; i++, now += 0.05) {
        if (ps4_title_stats_present(&t, now, s, sizeof(s))) texts++;
    }
    CHECK(texts == 1);
    CHECK(strcmp(s, "20.0 fps  50.0 ms (max 50.0)") == 0);

    // one long frame shows up in max, and the window ends with it
    memset(&t, 0, sizeof(t));
    CHECK(!ps4_title_stats_present(&t, 10.0, s, sizeof(s)));
    CHECK(!ps4_title_stats_present(&t, 10.1, s, sizeof(s)));
    CHECK(ps4_title_stats_present(&t, 11.0, s, sizeof(s)));
    CHECK(strcmp(s, "2.0 fps  500.0 ms (max 900.0)") == 0);
    // max starts again in the next window
    for (double n = 11.1; n < 11.65; n += 0.1) ps4_title_stats_present(&t, n, s, sizeof(s));
    CHECK(strstr(s, "(max 100.0)") != NULL);

    // a clock that goes back restarts without a text or a division by zero
    CHECK(!ps4_title_stats_present(&t, 5.0, s, sizeof(s)));
    CHECK(t.frames == 0);
    // a small buffer is not overrun
    char tiny[8];
    memset(&t, 0, sizeof(t));
    ps4_title_stats_present(&t, 1.0, tiny, sizeof(tiny));
    CHECK(ps4_title_stats_present(&t, 2.0, tiny, sizeof(tiny)));
    CHECK(strlen(tiny) < sizeof(tiny));
    if (!fails) puts("title_stats: OK");
    return fails != 0;
}
