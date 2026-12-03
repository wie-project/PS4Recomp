// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_IME_UI_H
#define PS4_IME_UI_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The text panel of sceImeOpen (shadPS4's ImeUi, an ImGui on-screen keyboard); ps4_ime_ui.m is
// the AppKit window. The panel reports through ps4_ime_text_edited, ps4_ime_caret_moved,
// ps4_ime_enter_pressed and ps4_ime_close_pressed (ps4_ime.h) with its view serial.
typedef struct ImeView {
    uint32_t serial;
    uint32_t type;           // OrbisImeType
    uint32_t option;         // OrbisImeOption
    uint32_t enter_label;    // OrbisImeEnterLabel
    uint32_t max_text_length;
    float posx, posy;        // OrbisImeParam position and alignment, in 1920x1080 (or 4K) game pixels
    uint32_t horizontal_alignment, vertical_alignment;
    uint32_t panel_width, panel_height;
    const uint16_t *text;    // the initial text, UTF-16
    uint32_t text_len;
    uint32_t caret;
} ImeView;

// Shows the panel; false when there is no window system (the library then runs without one).
bool ps4_ime_ui_show(const ImeView *view);
// The title called sceImeSetText / sceImeSetCaret: the panel shows the text and caret (UTF-16
// units). The panel does not report these changes back.
void ps4_ime_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret);
void ps4_ime_ui_set_caret(uint32_t serial, uint32_t caret);
void ps4_ime_ui_dismiss(void);

#ifdef __cplusplus
}
#endif

#endif // PS4_IME_UI_H
