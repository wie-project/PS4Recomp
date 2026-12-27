// Host test of ps4_compile_notice.h (run by tools/compile_notice_unit.sh): when the notice appears,
// how long it stays, and what it says, with a fake clock.
#include <stdio.h>
#include <string.h>
#include "ps4_compile_notice.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static ps4_compile_notice n;
static ps4_notice_view v;
static ps4_compile_counts c;

static ps4_notice_mode at(uint64_t ms) {
    ps4_compile_notice_step(&n, ms, &c, &v);
    return v.mode;
}
static void reset(void) {
    memset(&n, 0, sizeof(n));
    memset(&c, 0, sizeof(c));
}

int main(void) {
    // nothing to do: nothing shown
    reset();
    CHECK(at(1000) == PS4_NOTICE_HIDDEN);
    CHECK(v.title[0] == '\0');

    // a compile shorter than the delay never shows, also not after its end
    reset();
    c.in_flight = 3;
    CHECK(at(1000) == PS4_NOTICE_HIDDEN);
    CHECK(at(1100) == PS4_NOTICE_HIDDEN);
    c.in_flight = 0;
    for (uint64_t t = 1149; t < 3000; t += 50) CHECK(at(t) == PS4_NOTICE_HIDDEN);

    // short compiles with pauses do not add up to a delay
    reset();
    for (uint64_t t = 1000; t < 3000; t += 200) {
        c.in_flight = 1;
        CHECK(at(t) == PS4_NOTICE_HIDDEN);
        CHECK(at(t + 100) == PS4_NOTICE_HIDDEN);
        c.in_flight = 0;
        CHECK(at(t + 150) == PS4_NOTICE_HIDDEN);
    }

    // appears after the delay, counts, holds after the end, then hides
    reset();
    c.in_flight = 1;
    at(1000);
    CHECK(at(1149) == PS4_NOTICE_HIDDEN);
    CHECK(at(1150) == PS4_NOTICE_BADGE);
    CHECK(strcmp(v.title, "COMPILING 1") == 0);
    CHECK(v.extra[0] == '\0');
    c.in_flight = 27;
    CHECK(at(1200) == PS4_NOTICE_BADGE && strcmp(v.title, "COMPILING 27") == 0);
    c.in_flight = 0;
    CHECK(at(1300) == PS4_NOTICE_BADGE && strcmp(v.title, "COMPILING 1") == 0);
    CHECK(at(2199) == PS4_NOTICE_BADGE);
    CHECK(at(2200) == PS4_NOTICE_HIDDEN);

    // compiles in a row keep it on screen without a gap
    reset();
    for (uint64_t t = 1000; t <= 1200; t += 100) c.in_flight = 1, at(t);
    CHECK(v.mode == PS4_NOTICE_BADGE);
    for (int i = 0; i < 10; i++) {
        c.in_flight = 0;
        CHECK(at(1300 + i * 600) == PS4_NOTICE_BADGE);
        c.in_flight = 2;
        CHECK(at(1700 + i * 600) == PS4_NOTICE_BADGE);
    }

    // draws left out of the picture: a second line that lasts over frames without one
    reset();
    c.in_flight = 4;
    at(1000);
    c.draws_waiting = 12;
    CHECK(at(1200) == PS4_NOTICE_BADGE && strcmp(v.extra, "DRAW WAITING") == 0);
    c.draws_waiting = 0;
    CHECK(at(1600) == PS4_NOTICE_BADGE && strcmp(v.extra, "DRAW WAITING") == 0);
    CHECK(at(1700) == PS4_NOTICE_BADGE && v.extra[0] == '\0');
    // the count of a frame long ago shows nothing once no compile runs
    c.in_flight = 0;
    c.draws_waiting = 5;
    CHECK(at(1800) == PS4_NOTICE_BADGE && v.extra[0] == '\0');
    CHECK(at(2700) == PS4_NOTICE_HIDDEN);

    // the warm-up: a card that counts, full at the end, then hidden
    reset();
    c.warm_total = 340;
    CHECK(at(1000) == PS4_NOTICE_HIDDEN);
    c.warm_done = 85;
    CHECK(at(1200) == PS4_NOTICE_CARD);
    CHECK(strcmp(v.title, "PREPARING SHADERS  85 / 340") == 0);
    CHECK(strcmp(v.widest, "PREPARING SHADERS  340 / 340") == 0);
    CHECK(v.bar == 0.25f && v.extra[0] == '\0');
    c.in_flight = 3; // live compiles meanwhile
    CHECK(at(1300) == PS4_NOTICE_CARD && strcmp(v.extra, "+3 new") == 0);
    c.in_flight = 0;
    c.warm_done = 340;
    CHECK(at(1400) == PS4_NOTICE_CARD && v.bar == 1.0f);
    CHECK(strcmp(v.title, "PREPARING SHADERS  340 / 340") == 0);
    CHECK(at(2299) == PS4_NOTICE_CARD);
    CHECK(at(2300) == PS4_NOTICE_HIDDEN);
    // later compiles get the badge
    c.in_flight = 1;
    at(5000);
    CHECK(at(5200) == PS4_NOTICE_BADGE);

    // the warm-up ends while compiles run: the badge takes over at once
    reset();
    c.warm_total = 10;
    at(1000);
    CHECK(at(1200) == PS4_NOTICE_CARD);
    c.warm_done = 10;
    c.in_flight = 6;
    CHECK(at(1300) == PS4_NOTICE_BADGE && strcmp(v.title, "COMPILING 6") == 0);

    // a quick warm-up (everything cached) shows nothing
    reset();
    c.warm_total = 50;
    at(1000);
    c.warm_done = 50;
    for (uint64_t t = 1100; t < 2000; t += 100) CHECK(at(t) == PS4_NOTICE_HIDDEN);

    // the same counts give the same view, byte for byte (the layers are laid out only on a change)
    reset();
    c.in_flight = 2;
    at(1000);
    at(1200);
    const ps4_notice_view before = v;
    memset(&v, 0xaa, sizeof(v));
    at(1300);
    CHECK(memcmp(&before, &v, sizeof(v)) == 0);

    // huge counts are cut, not overrun; a negative count is none; a clock that goes back starts over
    reset();
    c.warm_total = 4294967295u;
    c.warm_done = 4294967294u;
    c.in_flight = 2147483647;
    at(1000);
    CHECK(at(1200) == PS4_NOTICE_CARD && strlen(v.title) < sizeof(v.title) && strlen(v.extra) < sizeof(v.extra));
    reset();
    c.in_flight = -1;
    at(1000);
    CHECK(at(2000) == PS4_NOTICE_HIDDEN);
    c.in_flight = 1;
    at(3000);
    CHECK(at(3200) == PS4_NOTICE_BADGE);
    CHECK(at(100) == PS4_NOTICE_HIDDEN);

    if (!fails) puts("compile_notice: OK");
    return fails != 0;
}
