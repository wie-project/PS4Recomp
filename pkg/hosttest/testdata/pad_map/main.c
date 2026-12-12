// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of the host controller -> ScePadData mapping (ps4_pad_map.c). Driven by pad_map_test.go:
// one case per run, named by argv[1]; prints PASS or FAIL lines, exits non-zero on failure.
#include "ps4_pad_map.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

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

static ps4_pad_mapped run(ps4_pad_kind k, ps4_pad_layout l, ps4_pad_gc_input in) {
    ps4_pad_cal cal;
    memset(&cal, 0, sizeof(cal));
    ps4_pad_mapped m;
    ps4_pad_map(k, l, &in, &cal, &m);
    return m;
}

static void case_kind(void) {
    CHECK(ps4_pad_kind_from_category("Switch Pro Controller") == PS4_PAD_KIND_NINTENDO, "pro");
    CHECK(ps4_pad_kind_from_category("Nintendo Switch Joy-Con (L/R)") == PS4_PAD_KIND_NINTENDO, "pair");
    CHECK(ps4_pad_kind_from_category("Nintendo Switch Joy-Con (L)") == PS4_PAD_KIND_JOYCON_L, "L");
    CHECK(ps4_pad_kind_from_category("Nintendo Switch Joy-Con (R)") == PS4_PAD_KIND_JOYCON_R, "R");
    CHECK(ps4_pad_kind_from_category("DualSense") == PS4_PAD_KIND_GENERIC, "dualsense");
    CHECK(ps4_pad_kind_from_category("Xbox One") == PS4_PAD_KIND_GENERIC, "xbox");
    CHECK(ps4_pad_kind_from_category(NULL) == PS4_PAD_KIND_GENERIC, "null");
    CHECK(ps4_pad_layout_from_string(NULL) == PS4_PAD_LAYOUT_POSITION, "default position");
    CHECK(ps4_pad_layout_from_string("position") == PS4_PAD_LAYOUT_POSITION, "position");
    CHECK(ps4_pad_layout_from_string("label") == PS4_PAD_LAYOUT_LABEL, "label");
    CHECK(ps4_pad_layout_from_string("junk") == PS4_PAD_LAYOUT_POSITION, "junk");
}

// every GameController face button of every kind and layout -> the PS4 button
static void case_faces(void) {
    // {GameController button, expected [kind][layout]}; kinds: generic, nintendo, joycon L; R = L
    static const struct {
        const char *name;
        int which; // 0 a, 1 b, 2 x, 3 y
        uint32_t want[3][2]; // [generic, nintendo, joycon][position, label]
    } t[] = {
        {"buttonA", 0, {{PS4_PADMAP_CROSS, PS4_PADMAP_CROSS}, {PS4_PADMAP_CIRCLE, PS4_PADMAP_CROSS}, {PS4_PADMAP_CROSS, PS4_PADMAP_CROSS}}},
        {"buttonB", 1, {{PS4_PADMAP_CIRCLE, PS4_PADMAP_CIRCLE}, {PS4_PADMAP_CROSS, PS4_PADMAP_CIRCLE}, {PS4_PADMAP_SQUARE, PS4_PADMAP_CIRCLE}}},
        {"buttonX", 2, {{PS4_PADMAP_SQUARE, PS4_PADMAP_SQUARE}, {PS4_PADMAP_TRIANGLE, PS4_PADMAP_SQUARE}, {PS4_PADMAP_CIRCLE, PS4_PADMAP_SQUARE}}},
        {"buttonY", 3, {{PS4_PADMAP_TRIANGLE, PS4_PADMAP_TRIANGLE}, {PS4_PADMAP_SQUARE, PS4_PADMAP_TRIANGLE}, {PS4_PADMAP_TRIANGLE, PS4_PADMAP_TRIANGLE}}},
    };
    const ps4_pad_kind kinds[4] = {PS4_PAD_KIND_GENERIC, PS4_PAD_KIND_NINTENDO, PS4_PAD_KIND_JOYCON_L, PS4_PAD_KIND_JOYCON_R};
    const int row[4] = {0, 1, 2, 2};
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        for (int k = 0; k < 4; k++) {
            for (int l = 0; l < 2; l++) {
                ps4_pad_gc_input in;
                memset(&in, 0, sizeof(in));
                bool *p[4] = {&in.a, &in.b, &in.x, &in.y};
                *p[t[i].which] = true;
                ps4_pad_mapped m = run(kinds[k], (ps4_pad_layout)l, in);
                CHECK(m.buttons == t[i].want[row[k]][l], "%s kind %d layout %d: got %#x want %#x", t[i].name, k, l, m.buttons,
                      t[i].want[row[k]][l]);
            }
        }
    }
    // the four buttons of a Switch Pro together, by position: all four PS4 face buttons
    ps4_pad_gc_input in;
    memset(&in, 0, sizeof(in));
    in.a = in.b = in.x = in.y = true;
    CHECK(run(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, in).buttons ==
              (PS4_PADMAP_CROSS | PS4_PADMAP_CIRCLE | PS4_PADMAP_SQUARE | PS4_PADMAP_TRIANGLE), "all four");
}

static void case_buttons(void) {
    static const struct { const char *name; size_t off; uint32_t want; } t[] = {
        {"up", offsetof(ps4_pad_gc_input, up), PS4_PADMAP_UP},       {"down", offsetof(ps4_pad_gc_input, down), PS4_PADMAP_DOWN},
        {"left", offsetof(ps4_pad_gc_input, left), PS4_PADMAP_LEFT}, {"right", offsetof(ps4_pad_gc_input, right), PS4_PADMAP_RIGHT},
        {"l1", offsetof(ps4_pad_gc_input, l1), PS4_PADMAP_L1},       {"r1", offsetof(ps4_pad_gc_input, r1), PS4_PADMAP_R1},
        {"l3", offsetof(ps4_pad_gc_input, l3), PS4_PADMAP_L3},       {"r3", offsetof(ps4_pad_gc_input, r3), PS4_PADMAP_R3},
        {"menu", offsetof(ps4_pad_gc_input, menu), PS4_PADMAP_OPTIONS},
    };
    const ps4_pad_kind kinds[3] = {PS4_PAD_KIND_GENERIC, PS4_PAD_KIND_NINTENDO, PS4_PAD_KIND_JOYCON_L};
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        for (int k = 0; k < 3; k++) {
            for (int l = 0; l < 2; l++) {
                ps4_pad_gc_input in;
                memset(&in, 0, sizeof(in));
                *(bool *)((char *)&in + t[i].off) = true;
                CHECK(run(kinds[k], (ps4_pad_layout)l, in).buttons == t[i].want, "%s kind %d layout %d", t[i].name, k, l);
            }
        }
    }
    ps4_pad_gc_input in;
    memset(&in, 0, sizeof(in));
    CHECK(run(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, in).buttons == 0, "nothing pressed");
}

static void case_touchpad(void) {
    ps4_pad_gc_input in;
    memset(&in, 0, sizeof(in));
    in.options = true; // Switch Pro "-" = touch pad click, "+" = options
    CHECK(run(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, in).buttons == PS4_PADMAP_TOUCH_PAD, "pro minus = touch pad");
    CHECK(run(PS4_PAD_KIND_JOYCON_R, PS4_PAD_LAYOUT_POSITION, in).buttons == PS4_PADMAP_TOUCH_PAD, "joy-con minus");
    CHECK(run(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, in).buttons == PS4_PADMAP_OPTIONS, "xbox view = options (as before)");
    memset(&in, 0, sizeof(in));
    in.menu = true;
    CHECK(run(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_LABEL, in).buttons == PS4_PADMAP_OPTIONS, "pro plus = options");
    memset(&in, 0, sizeof(in));
    in.touch_click = true; // DualSense
    CHECK(run(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, in).buttons == PS4_PADMAP_TOUCH_PAD, "dualsense touch pad");
}

static void case_triggers(void) {
    ps4_pad_gc_input in;
    memset(&in, 0, sizeof(in));
    // digital ZL/ZR of a Switch Pro: pressed = full pull
    in.l2_pressed = true;
    in.l2 = 1;
    ps4_pad_mapped m = run(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, in);
    CHECK(m.l2 == 255 && (m.buttons & PS4_PADMAP_L2) && m.r2 == 0 && !(m.buttons & PS4_PADMAP_R2), "ZL full: %d %#x", m.l2, m.buttons);
    // a digital trigger that reports only isPressed
    memset(&in, 0, sizeof(in));
    in.r2_pressed = true;
    m = run(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, in);
    CHECK(m.r2 == 255 && (m.buttons & PS4_PADMAP_R2), "ZR pressed only: %d", m.r2);
    // analog trigger of a DualSense: value scaled, bit above the threshold
    memset(&in, 0, sizeof(in));
    in.l2 = 0.5f;
    m = run(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, in);
    CHECK(m.l2 == 128 && (m.buttons & PS4_PADMAP_L2), "analog half: %d", m.l2);
    in.l2 = 0.04f;
    m = run(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, in);
    CHECK(!(m.buttons & PS4_PADMAP_L2) && m.l2 == 0, "below the threshold: no bit, value 0: %d", m.l2);
    in.l2 = 1.0f;
    m = run(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, in);
    CHECK(m.l2 == 255, "analog full");
}

static int near(int a, int b, int tol) { return a - b <= tol && b - a <= tol; }

static void case_sticks(void) {
    ps4_pad_cal cal;
    uint8_t x, y;
    memset(&cal, 0, sizeof(cal));
    ps4_pad_stick(&cal, 0, 0, 0, &x, &y);
    CHECK(x == 128 && y == 128, "rest is 128: %d %d", x, y);
    // inside the dead zone: still centre
    ps4_pad_stick(&cal, 0, 0.05f, -0.05f, &x, &y);
    CHECK(x == 128 && y == 128, "dead zone: %d %d", x, y);
    // just outside the dead zone: small, not a jump to the dead zone's edge
    ps4_pad_stick(&cal, 0, 0.12f, 0, &x, &y);
    CHECK(x > 128 && x < 140, "just outside: %d", x);
    // a normal stick reaching the full range
    memset(&cal, 0, sizeof(cal));
    ps4_pad_stick(&cal, 0, 1.0f, 0, &x, &y);
    CHECK(x == 255 && y == 128, "full right: %d %d", x, y);
    ps4_pad_stick(&cal, 0, -1.0f, 0, &x, &y);
    CHECK(x == 0, "full left: %d", x);
    // y: GameController up (+1) = PS4 0
    ps4_pad_stick(&cal, 0, 0, 1.0f, &x, &y);
    CHECK(y == 0, "up = 0: %d", y);
    ps4_pad_stick(&cal, 0, 0, -1.0f, &x, &y);
    CHECK(y == 255, "down = 255: %d", y);
    // a Switch Pro stick that reaches only 0.9: after the first full push it reads full range
    memset(&cal, 0, sizeof(cal));
    ps4_pad_stick(&cal, 1, 0.9f, 0, &x, &y);
    CHECK(x == 255, "0.9 reaches 255 once seen: %d", x);
    ps4_pad_stick(&cal, 1, 0, -0.9f, &x, &y);
    CHECK(y == 255 && x == 128, "0.9 down: %d %d", x, y);
    ps4_pad_stick(&cal, 1, 0.45f, 0, &x, &y); // half of the range
    CHECK(near(x, 128 + (int)((0.5f - 0.08f) / 0.92f * 127.5f), 2), "half: %d", x);
    // left and right sticks are calibrated apart
    ps4_pad_stick(&cal, 0, 0.9f, 0, &x, &y);
    CHECK(x == 255, "left stick learns its own 0.9: %d", x);
    // the range floor: a tiny first push does not blow up
    memset(&cal, 0, sizeof(cal));
    ps4_pad_stick(&cal, 0, 0.4f, 0, &x, &y);
    CHECK(x < 200, "floor limits the scale: %d", x);
    // a diagonal of a square gate (|v| > 1) stays inside the circle
    memset(&cal, 0, sizeof(cal));
    ps4_pad_stick(&cal, 0, 1.0f, 1.0f, &x, &y);
    CHECK(x > 128 && x <= 255 && y < 128, "diagonal: %d %d", x, y);
    CHECK(near(255 - x, y, 1) || near(x - 128, 128 - y, 2), "diagonal symmetric %d %d", x, y);
    // through ps4_pad_map: both sticks and the byte order
    ps4_pad_gc_input in;
    memset(&in, 0, sizeof(in));
    in.lx = 1;
    in.ry = -1;
    ps4_pad_cal c2;
    memset(&c2, 0, sizeof(c2));
    ps4_pad_mapped m;
    ps4_pad_map(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    CHECK(m.lx == 255 && m.ly == 128 && m.rx == 128 && m.ry == 255, "map sticks: %d %d %d %d", m.lx, m.ly, m.rx, m.ry);
    // a DualSense or Xbox stick pushed slowly to 0.85 is not a full push (no range learning there)
    memset(&in, 0, sizeof(in));
    memset(&c2, 0, sizeof(c2));
    in.lx = 0.85f;
    ps4_pad_map(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    CHECK(m.lx > 128 && m.lx < 245, "generic 0.85: %d", m.lx);
    memset(&c2, 0, sizeof(c2));
    ps4_pad_map(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    CHECK(m.lx == 255, "nintendo 0.85 seen as its range: %d", m.lx);
    memset(&in, 0, sizeof(in));
    in.lx = 1;
    in.ry = -1;
    ps4_pad_map(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    // active: a stick pushed far = a person, noise at rest is not
    CHECK(ps4_pad_mapped_active(&m), "stick pushed");
    memset(&in, 0, sizeof(in));
    in.lx = 0.07f;
    ps4_pad_map(PS4_PAD_KIND_NINTENDO, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    CHECK(!ps4_pad_mapped_active(&m), "drift at rest is not use");
    in.r2 = 0.9f;
    ps4_pad_map(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    CHECK(ps4_pad_mapped_active(&m), "trigger pulled");
    memset(&in, 0, sizeof(in));
    in.a = true;
    ps4_pad_map(PS4_PAD_KIND_GENERIC, PS4_PAD_LAYOUT_POSITION, &in, &c2, &m);
    CHECK(ps4_pad_mapped_active(&m), "button down");
}

// which controller is read: the one used last; unplug, replug
static void case_select(void) {
    uint64_t last[3] = {0, 0, 0};
    CHECK(ps4_pad_select(last, 0, -1) == -1, "none connected");
    CHECK(ps4_pad_select(last, 1, -1) == 0, "one controller, nothing selected yet");
    CHECK(ps4_pad_select(last, 2, 1) == 1, "nothing used: current stays");
    CHECK(ps4_pad_select(last, 2, 5) == 0, "current gone: the first");
    last[0] = 3; last[1] = 0;
    CHECK(ps4_pad_select(last, 2, 1) == 0, "the used one wins over current");
    last[1] = 7;
    CHECK(ps4_pad_select(last, 2, 0) == 1, "the newest use wins (DualSense then Switch Pro)");
    last[0] = 9;
    CHECK(ps4_pad_select(last, 2, 1) == 0, "switch back");
    last[0] = last[1] = 9;
    CHECK(ps4_pad_select(last, 2, 1) == 1, "tie keeps current");
    CHECK(ps4_pad_select(last, 2, 0) == 0, "tie keeps current (0)");
    // unplug the controller in use: the list shrinks, the other one is read
    uint64_t after[1] = {7};
    CHECK(ps4_pad_select(after, 1, -1) == 0, "after unplug, current gone");
    // replug as a new entry with no use yet: the one used before stays selected
    uint64_t replug[2] = {7, 0};
    CHECK(ps4_pad_select(replug, 2, 0) == 0, "replugged idle one does not steal");
    replug[1] = 11;
    CHECK(ps4_pad_select(replug, 2, 0) == 1, "replugged one used: read");
    // a new use is an edge: a held button or a drifting stick does not keep taking the pad
    {
        ps4_pad_mapped rest, held, drift, both;
        memset(&rest, 0, sizeof(rest));
        rest.lx = rest.ly = rest.rx = rest.ry = 128;
        held = rest;
        held.buttons = PS4_PADMAP_CROSS;
        drift = rest;
        drift.lx = 200;
        both = held;
        both.buttons |= PS4_PADMAP_CIRCLE;
        CHECK(!ps4_pad_fresh_use(NULL, &rest), "connected at rest: no use");
        CHECK(ps4_pad_fresh_use(NULL, &held), "connected with a button down: use");
        CHECK(ps4_pad_fresh_use(&rest, &held), "button pressed: use");
        CHECK(!ps4_pad_fresh_use(&held, &held), "button held: no new use");
        CHECK(ps4_pad_fresh_use(&held, &both), "another button pressed: use");
        CHECK(ps4_pad_fresh_use(&rest, &drift), "stick pushed: use");
        CHECK(!ps4_pad_fresh_use(&drift, &drift), "stick stays off centre: no new use");
        CHECK(!ps4_pad_fresh_use(&held, &rest), "released: no use");
    }
    // three controllers
    last[0] = 4; last[1] = 12; last[2] = 8;
    CHECK(ps4_pad_select(last, 3, 0) == 1, "three");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: %s case\n", argv[0]);
        return 2;
    }
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        {"kind", case_kind}, {"faces", case_faces}, {"buttons", case_buttons}, {"triggers", case_triggers},
        {"sticks", case_sticks}, {"touchpad", case_touchpad}, {"select", case_select},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (!strcmp(argv[1], cases[i].name)) {
            cases[i].fn();
            if (g_fail) return 1;
            printf("PASS %s\n", argv[1]);
            return 0;
        }
    }
    printf("unknown case %s\n", argv[1]);
    return 2;
}
