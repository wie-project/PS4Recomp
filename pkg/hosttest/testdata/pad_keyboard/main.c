// SPDX-License-Identifier: GPL-2.0-or-later

// The keyboard to pad layout of ps4_pad.m (README "Keyboard to DualShock 4 Mapping"), driven
// through the same entry points the window event pump calls.

#include "ps4_pad.h"
#include <IOKit/hidsystem/IOLLEvent.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

volatile uint64_t g_ps4_videoout_flip_count;
int ps4_host_setting_vibration(void) { return 1; }
volatile int g_ps4_screenshot_request;
volatile int g_ps4_gnm_dump_request;
volatile int g_ps4_gnm_gpu_capture_request;

void ps4_metal_screen_request_close(void) { abort(); }
void ps4_metal_screen_request_terminate(void) { abort(); }

// macOS virtual key codes (HIToolbox kVK_*).
enum {
    K_A = 0, K_S = 1, K_D = 2, K_F = 3, K_H = 4, K_G = 5, K_Z = 6, K_Q = 12, K_W = 13, K_E = 14,
    K_T = 17, K_1 = 18, K_2 = 19, K_3 = 20, K_4 = 21, K_TAB = 48, K_SPACE = 49, K_GRAVE = 50,
    K_ESCAPE = 53, K_LSHIFT = 56, K_LOPTION = 58, K_RSHIFT = 60, K_ROPTION = 61,
    K_LEFT = 123, K_RIGHT = 124, K_DOWN = 125, K_UP = 126,
};

static int32_t g_handle;

static OrbisPadData Read(void) {
    OrbisPadData data;
    assert(scePadReadState(g_handle, &data) == 0);
    return data;
}

static void Press(unsigned short key) { ps4_pad_handle_key(key, 1); }
static void Release(unsigned short key) { ps4_pad_handle_key(key, 0); }

static void AssertNeutral(void) {
    OrbisPadData d = Read();
    assert(d.buttons == 0);
    assert(d.leftStick.x == 128 && d.leftStick.y == 128);
    assert(d.rightStick.x == 128 && d.rightStick.y == 128);
    assert(d.analogButtons.l2 == 0 && d.analogButtons.r2 == 0);
}

// One key alone gives exactly one button.
static void AssertButton(unsigned short key, uint32_t button) {
    Press(key);
    assert(Read().buttons == button);
    Release(key);
    AssertNeutral();
}

int main(void) {
    assert(setenv("PS4_BACKGROUND_WINDOW", "1", 1) == 0); // no GameController input
    g_handle = scePadOpen(1, 0, 0, NULL);
    assert(g_handle > 0);
    AssertNeutral();

    // Left stick: WASD moves only the stick, not the D-pad.
    Press(K_W);
    Press(K_D);
    OrbisPadData d = Read();
    assert(d.leftStick.x == 255 && d.leftStick.y == 0 && d.buttons == 0);
    Press(K_S); // opposite directions cancel out
    d = Read();
    assert(d.leftStick.x == 255 && d.leftStick.y == 128);
    Release(K_W);
    Release(K_S);
    Press(K_A);
    assert(Read().leftStick.x == 128);
    Release(K_D);
    assert(Read().leftStick.x == 0);
    Release(K_A);
    AssertNeutral();

    // Right stick: arrow keys.
    Press(K_UP);
    Press(K_LEFT);
    d = Read();
    assert(d.rightStick.x == 0 && d.rightStick.y == 0 && d.buttons == 0);
    assert(d.leftStick.x == 128 && d.leftStick.y == 128);
    Release(K_UP);
    Release(K_LEFT);
    Press(K_DOWN);
    Press(K_RIGHT);
    d = Read();
    assert(d.rightStick.x == 255 && d.rightStick.y == 255);
    Release(K_DOWN);
    Release(K_RIGHT);
    AssertNeutral();

    // Face buttons, shoulders, D-pad and Options: one key each.
    AssertButton(K_SPACE, ORBIS_PAD_BUTTON_CROSS);
    AssertButton(K_G, ORBIS_PAD_BUTTON_CIRCLE);
    AssertButton(K_F, ORBIS_PAD_BUTTON_SQUARE);
    AssertButton(K_T, ORBIS_PAD_BUTTON_TRIANGLE);
    AssertButton(K_Q, ORBIS_PAD_BUTTON_L1);
    AssertButton(K_E, ORBIS_PAD_BUTTON_R1);
    AssertButton(K_1, ORBIS_PAD_BUTTON_LEFT);
    AssertButton(K_2, ORBIS_PAD_BUTTON_UP);
    AssertButton(K_3, ORBIS_PAD_BUTTON_DOWN);
    AssertButton(K_4, ORBIS_PAD_BUTTON_RIGHT);
    AssertButton(K_ESCAPE, ORBIS_PAD_BUTTON_OPTIONS);
    AssertButton(K_Z, 0); // unmapped

    // Held buttons combine, and releasing one keeps the others.
    Press(K_SPACE);
    Press(K_Q);
    assert(Read().buttons == (ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_L1));
    Release(K_SPACE);
    assert(Read().buttons == ORBIS_PAD_BUTTON_L1);
    Release(K_Q);
    AssertNeutral();

    // Triggers and stick clicks arrive as modifier flag changes; each side is its own key.
    ps4_pad_handle_flags(K_LSHIFT, NX_SHIFTMASK | NX_DEVICELSHIFTKEYMASK);
    d = Read();
    assert(d.buttons == ORBIS_PAD_BUTTON_L2 && d.analogButtons.l2 == 255 && d.analogButtons.r2 == 0);
    ps4_pad_handle_flags(K_RSHIFT, NX_SHIFTMASK | NX_DEVICELSHIFTKEYMASK | NX_DEVICERSHIFTKEYMASK);
    d = Read();
    assert(d.buttons == (ORBIS_PAD_BUTTON_L2 | ORBIS_PAD_BUTTON_R2));
    assert(d.analogButtons.l2 == 255 && d.analogButtons.r2 == 255);
    ps4_pad_handle_flags(K_LSHIFT, NX_SHIFTMASK | NX_DEVICERSHIFTKEYMASK);
    d = Read();
    assert(d.buttons == ORBIS_PAD_BUTTON_R2 && d.analogButtons.l2 == 0 && d.analogButtons.r2 == 255);
    ps4_pad_handle_flags(K_RSHIFT, 0);
    AssertNeutral();

    ps4_pad_handle_flags(K_LOPTION, NX_ALTERNATEMASK | NX_DEVICELALTKEYMASK);
    assert(Read().buttons == ORBIS_PAD_BUTTON_L3);
    ps4_pad_handle_flags(K_ROPTION, NX_ALTERNATEMASK | NX_DEVICELALTKEYMASK | NX_DEVICERALTKEYMASK);
    assert(Read().buttons == (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3));
    ps4_pad_handle_flags(K_LOPTION, NX_ALTERNATEMASK | NX_DEVICERALTKEYMASK);
    assert(Read().buttons == ORBIS_PAD_BUTTON_R3);
    ps4_pad_handle_flags(K_ROPTION, 0);
    AssertNeutral();

    // Touch pad click: Tab with a finger on the left half, ` on the right half.
    Press(K_TAB);
    d = Read();
    assert(d.buttons == ORBIS_PAD_BUTTON_TOUCH_PAD && d.touch.fingers == 1 && d.touch.touch[0].x < 960);
    Release(K_TAB);
    AssertNeutral();
    Press(K_GRAVE);
    d = Read();
    assert(d.buttons == ORBIS_PAD_BUTTON_TOUCH_PAD && d.touch.fingers == 1 && d.touch.touch[0].x >= 960);
    Release(K_GRAVE);
    AssertNeutral();

    // Losing the window focus lets go of every held key.
    Press(K_W);
    Press(K_RIGHT);
    Press(K_SPACE);
    ps4_pad_handle_flags(K_LSHIFT, NX_SHIFTMASK | NX_DEVICELSHIFTKEYMASK);
    Press(K_H);
    d = Read();
    assert(d.buttons == (ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_L2));
    assert(d.leftStick.y == 0 && d.rightStick.x == 255);
    ps4_pad_release_keys();
    AssertNeutral();

    puts("pad keyboard layout ok");
    return 0;
}
