// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host controller (GameController) -> ScePadData buttons, triggers and sticks, and the choice of
// the controller to read. Plain C: the host tests drive it.
//
// Facts:
// - GameController names the face buttons of a Nintendo pad by the label on the pad: on a Switch
//   Pro Controller and a Joy-Con pair buttonA is the RIGHT button ("A"), buttonB the bottom one
//   ("B"), buttonX the top one ("X"), buttonY the left one ("Y") (SDL's MFi backend, zlib licence,
//   src/joystick/apple/SDL_mfijoystick.m, swaps A/B and X/Y for them to get its positional
//   gamepad). On an Xbox, DualShock 4 and DualSense pad buttonA is the bottom button.
// - Layout "position" (default, PS4_PAD_LAYOUT=position, as SDL maps such pads): the bottom
//   button is Cross, right Circle, left Square, top Triangle, whatever the pad's labels say.
//   Layout "label" (PS4_PAD_LAYOUT=label): buttonA = Cross, buttonB = Circle, buttonX = Square,
//   buttonY = Triangle, by GameController's name, which puts a Nintendo pad's A on the PS4's Cross
//   (the bottom one on the PS4 pad, the right one on the Nintendo pad).
// - A single Joy-Con held sideways is positional in SDL as: buttonA bottom, buttonB left, buttonX
//   right, buttonY top.
// - A Switch Pro has no touch pad and no share button: its "-" (buttonOptions) is the touch pad
//   click and "+" (buttonMenu) is OPTIONS. ZL and ZR are digital: pressed = a fully pulled
//   trigger (L2/R2 255).
// - Sticks: a Switch Pro's sticks often reach only about 0.9. The largest stick radius seen on a
//   stick (at least PS4_PAD_STICK_MIN_RANGE) is scaled to the full range, then a radial dead zone
//   of PS4_PAD_STICK_DEADZONE is cut off and the rest stretched to 0..1. The byte of a stick at
//   rest is 128 (0 and 255 at the ends; y 0 = up).
#ifndef PS4_PAD_MAP_H
#define PS4_PAD_MAP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ScePadButton bits (the same values as ORBIS_PAD_BUTTON_* in ps4_pad.h, which asserts it).
#define PS4_PADMAP_L3 0x0002u
#define PS4_PADMAP_R3 0x0004u
#define PS4_PADMAP_OPTIONS 0x0008u
#define PS4_PADMAP_UP 0x0010u
#define PS4_PADMAP_RIGHT 0x0020u
#define PS4_PADMAP_DOWN 0x0040u
#define PS4_PADMAP_LEFT 0x0080u
#define PS4_PADMAP_L2 0x0100u
#define PS4_PADMAP_R2 0x0200u
#define PS4_PADMAP_L1 0x0400u
#define PS4_PADMAP_R1 0x0800u
#define PS4_PADMAP_TRIANGLE 0x1000u
#define PS4_PADMAP_CIRCLE 0x2000u
#define PS4_PADMAP_CROSS 0x4000u
#define PS4_PADMAP_SQUARE 0x8000u
#define PS4_PADMAP_TOUCH_PAD 0x100000u

#define PS4_PAD_STICK_DEADZONE 0.08f
#define PS4_PAD_STICK_MIN_RANGE 0.80f
#define PS4_PAD_TRIGGER_THRESHOLD 0.05f

typedef enum {
    PS4_PAD_KIND_GENERIC = 0, // Xbox, DualShock 4, DualSense, others
    PS4_PAD_KIND_NINTENDO,    // Switch Pro Controller, Joy-Con pair
    PS4_PAD_KIND_JOYCON_L,    // a single Joy-Con
    PS4_PAD_KIND_JOYCON_R,
} ps4_pad_kind;

typedef enum { PS4_PAD_LAYOUT_POSITION = 0, PS4_PAD_LAYOUT_LABEL } ps4_pad_layout;

// GCController.productCategory -> kind (NULL = generic).
ps4_pad_kind ps4_pad_kind_from_category(const char *category);
// PS4_PAD_LAYOUT value ("label" or "position"; anything else, NULL included = position).
ps4_pad_layout ps4_pad_layout_from_string(const char *s);

// One read of a controller, as GameController gives it (sticks -1..1, y up).
typedef struct ps4_pad_gc_input {
    bool a, b, x, y;
    bool l1, r1, l3, r3;
    bool menu, options;
    bool up, down, left, right;
    bool touch_click; // the DualShock 4 / DualSense touch pad button
    float l2, r2;     // trigger values 0..1
    bool l2_pressed, r2_pressed;
    float lx, ly, rx, ry;
} ps4_pad_gc_input;

// Stick range seen so far, per controller (zero-initialised = nothing seen).
typedef struct ps4_pad_cal {
    float max_radius[2]; // left, right
} ps4_pad_cal;

typedef struct ps4_pad_mapped {
    uint32_t buttons; // ScePadButton bits (L2/R2 bits included)
    uint8_t l2, r2;
    uint8_t lx, ly, rx, ry;
} ps4_pad_mapped;

void ps4_pad_map(ps4_pad_kind kind, ps4_pad_layout layout, const ps4_pad_gc_input *in, ps4_pad_cal *cal,
                 ps4_pad_mapped *out);

// A stick value pair -> ScePad bytes (the calibration and dead zone above); i is 0 = left, 1 = right.
void ps4_pad_stick(ps4_pad_cal *cal, int i, float x, float y_up, uint8_t *ox, uint8_t *oy);

// True when the read shows a person using the pad: a button down, a trigger pulled, a stick well
// off centre.
bool ps4_pad_mapped_active(const ps4_pad_mapped *m);

// True when `now` is a new use of the pad compared with the read before it (`prev`, NULL for a
// controller just connected): it became active, or a button went down. A button held or a stick
// that stays off centre (drift) is not a new use, so it cannot keep taking the pad from another one.
bool ps4_pad_fresh_use(const ps4_pad_mapped *prev, const ps4_pad_mapped *now);

// Which of n connected controllers to read: the one used last. last_active[i] is a counter that
// grows with every use (0 = never used); current is the index in use (-1 = none). A tie keeps
// current; with nothing used the current one stays (or the first when current is gone). -1 for n <= 0.
int ps4_pad_select(const uint64_t *last_active, int n, int current);

#ifdef __cplusplus
}
#endif

#endif // PS4_PAD_MAP_H
