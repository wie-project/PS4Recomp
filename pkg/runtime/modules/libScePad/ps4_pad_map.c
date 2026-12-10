// SPDX-License-Identifier: GPL-2.0-or-later
//
// See ps4_pad_map.h.
#include "ps4_pad_map.h"

#include <math.h>
#include <string.h>

ps4_pad_kind ps4_pad_kind_from_category(const char *c) {
    if (!c) return PS4_PAD_KIND_GENERIC;
    if (!strcmp(c, "Switch Pro Controller") || !strcmp(c, "Nintendo Switch Joy-Con (L/R)")) return PS4_PAD_KIND_NINTENDO;
    if (!strcmp(c, "Nintendo Switch Joy-Con (L)")) return PS4_PAD_KIND_JOYCON_L;
    if (!strcmp(c, "Nintendo Switch Joy-Con (R)")) return PS4_PAD_KIND_JOYCON_R;
    return PS4_PAD_KIND_GENERIC;
}

ps4_pad_layout ps4_pad_layout_from_string(const char *s) {
    return s && !strcmp(s, "label") ? PS4_PAD_LAYOUT_LABEL : PS4_PAD_LAYOUT_POSITION;
}

static uint8_t to_byte(float v) { // -1..1 -> 0..255, 0 -> 128
    float f = (v + 1.0f) * 127.5f;
    if (f < 0) f = 0;
    if (f > 255) f = 255;
    return (uint8_t)lroundf(f);
}

void ps4_pad_stick(ps4_pad_cal *cal, int i, float x, float y_up, uint8_t *ox, uint8_t *oy) {
    float r = hypotf(x, y_up);
    if (r > cal->max_radius[i]) cal->max_radius[i] = r > 1.0f ? 1.0f : r;
    float range = cal->max_radius[i] > PS4_PAD_STICK_MIN_RANGE ? cal->max_radius[i] : PS4_PAD_STICK_MIN_RANGE;
    float m = r / range;
    if (m > 1.0f) m = 1.0f;
    float out = 0;
    if (m > PS4_PAD_STICK_DEADZONE) out = (m - PS4_PAD_STICK_DEADZONE) / (1.0f - PS4_PAD_STICK_DEADZONE);
    float sx = r > 0 ? x / r * out : 0, sy = r > 0 ? y_up / r * out : 0;
    *ox = to_byte(sx);
    *oy = to_byte(-sy);
}

void ps4_pad_map(ps4_pad_kind kind, ps4_pad_layout layout, const ps4_pad_gc_input *in, ps4_pad_cal *cal,
                 ps4_pad_mapped *out) {
    memset(out, 0, sizeof(*out));
    uint32_t b = 0;
    // face buttons: south (bottom) / east (right) / west (left) / north (top) of GameController's
    // names for this kind of pad
    bool south = in->a, east = in->b, west = in->x, north = in->y; // Xbox / PlayStation and "label"
    if (layout == PS4_PAD_LAYOUT_POSITION) {
        if (kind == PS4_PAD_KIND_NINTENDO) {
            south = in->b, east = in->a, west = in->y, north = in->x;
        } else if (kind == PS4_PAD_KIND_JOYCON_L || kind == PS4_PAD_KIND_JOYCON_R) {
            south = in->a, east = in->x, west = in->b, north = in->y;
        }
    }
    if (south) b |= PS4_PADMAP_CROSS;
    if (east) b |= PS4_PADMAP_CIRCLE;
    if (west) b |= PS4_PADMAP_SQUARE;
    if (north) b |= PS4_PADMAP_TRIANGLE;

    if (in->up) b |= PS4_PADMAP_UP;
    if (in->down) b |= PS4_PADMAP_DOWN;
    if (in->left) b |= PS4_PADMAP_LEFT;
    if (in->right) b |= PS4_PADMAP_RIGHT;
    if (in->l1) b |= PS4_PADMAP_L1;
    if (in->r1) b |= PS4_PADMAP_R1;
    if (in->l3) b |= PS4_PADMAP_L3;
    if (in->r3) b |= PS4_PADMAP_R3;
    if (in->menu) b |= PS4_PADMAP_OPTIONS;
    if (in->options) b |= kind == PS4_PAD_KIND_GENERIC ? PS4_PADMAP_OPTIONS : PS4_PADMAP_TOUCH_PAD;
    if (in->touch_click) b |= PS4_PADMAP_TOUCH_PAD;

    float t[2] = {in->l2, in->r2};
    const bool pressed[2] = {in->l2_pressed, in->r2_pressed};
    uint8_t tb[2];
    for (int i = 0; i < 2; i++) {
        float v = t[i] < 0 ? 0 : t[i] > 1 ? 1 : t[i];
        if (kind != PS4_PAD_KIND_GENERIC) v = pressed[i] || v > PS4_PAD_TRIGGER_THRESHOLD ? 1.0f : 0.0f; // digital ZL/ZR
        else if (pressed[i] && v <= PS4_PAD_TRIGGER_THRESHOLD) v = 1.0f;
        if (v <= PS4_PAD_TRIGGER_THRESHOLD) v = 0; // a trigger at rest reads 0, as without this mapping
        tb[i] = (uint8_t)lroundf(v * 255.0f);
        if (v > 0) b |= i ? PS4_PADMAP_R2 : PS4_PADMAP_L2;
    }
    out->l2 = tb[0];
    out->r2 = tb[1];
    out->buttons = b;
    // Only Nintendo pads learn their sticks' range (theirs stop short of 1.0); on other pads a slow
    // push must not read as a full one, so their range is the full 1.0.
    if (kind == PS4_PAD_KIND_GENERIC) cal->max_radius[0] = cal->max_radius[1] = 1.0f;
    ps4_pad_stick(cal, 0, in->lx, in->ly, &out->lx, &out->ly);
    ps4_pad_stick(cal, 1, in->rx, in->ry, &out->rx, &out->ry);
}

bool ps4_pad_mapped_active(const ps4_pad_mapped *m) {
    if (m->buttons) return true;
    if (m->l2 > 80 || m->r2 > 80) return true;
    const uint8_t s[4] = {m->lx, m->ly, m->rx, m->ry};
    for (int i = 0; i < 4; i++)
        if (s[i] < 128 - 40 || s[i] > 128 + 40) return true;
    return false;
}

bool ps4_pad_fresh_use(const ps4_pad_mapped *prev, const ps4_pad_mapped *now) {
    if (!ps4_pad_mapped_active(now)) return false;
    if (!prev || !ps4_pad_mapped_active(prev)) return true;
    return (now->buttons & ~prev->buttons) != 0;
}

int ps4_pad_select(const uint64_t *last_active, int n, int current) {
    if (n <= 0) return -1;
    int best = current >= 0 && current < n ? current : 0;
    for (int i = 0; i < n; i++)
        if (last_active[i] > last_active[best]) best = i;
    return best;
}
