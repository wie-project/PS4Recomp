// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_IME_DIALOG_UI_H
#define PS4_IME_DIALOG_UI_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The sceImeDialogInit panel (shadPS4's ImeDialogUi, an ImGui on-screen keyboard); the AppKit
// window is ps4_ime_dialog_ui.m. It reports through ps4_ime_dialog_text_edited and
// ps4_ime_dialog_finish (ps4_ime_dialog.h) with its view serial.
typedef struct ImeDialogView {
    uint32_t serial;
    uint32_t type;        // OrbisImeType
    uint32_t option;      // OrbisImeOption
    uint32_t enter_label; // OrbisImeEnterLabel
    uint32_t max_text_length;
    const uint16_t *title; // UTF-16, NULL or empty for the default title
    uint32_t title_len;
    const uint16_t *placeholder;
    uint32_t placeholder_len;
    const uint16_t *text;
    uint32_t text_len;
    uint32_t caret;
} ImeDialogView;

// Shows the panel; false when there is no window system (the dialog then ends with OK at once).
bool ps4_ime_dialog_ui_show(const ImeDialogView *view);
// A text filter changed the text: the panel shows it. It is not reported back.
void ps4_ime_dialog_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret);
void ps4_ime_dialog_ui_dismiss(void);

#ifdef __cplusplus
}
#endif

#endif // PS4_IME_DIALOG_UI_H
