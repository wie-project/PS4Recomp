// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_IME_H
#define PS4_IME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "recomp_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

// libSceIme after shadPS4's core/libraries/ime/ime.cpp (parameter checks, text state, event
// queue) and ime_ui.cpp (ImeState). shadPS4's ImGui panel is the native window of
// ps4_ime_ui.h here. The structures keep the guest layout: pointers are guest addresses.

#define ORBIS_IME_MAX_TEXT_LENGTH 2048u

#define ORBIS_IME_ERROR_BUSY ((int32_t)0x80bc0001)
#define ORBIS_IME_ERROR_NOT_OPENED ((int32_t)0x80bc0002)
#define ORBIS_IME_ERROR_NO_MEMORY ((int32_t)0x80bc0003)
#define ORBIS_IME_ERROR_CONNECTION_FAILED ((int32_t)0x80bc0004)
#define ORBIS_IME_ERROR_INVALID_TEXT ((int32_t)0x80bc0006)
#define ORBIS_IME_ERROR_NOT_ACTIVE ((int32_t)0x80bc0008)
#define ORBIS_IME_ERROR_IME_SUSPENDING ((int32_t)0x80bc0009)
#define ORBIS_IME_ERROR_INVALID_USER_ID ((int32_t)0x80bc0010)
#define ORBIS_IME_ERROR_INVALID_TYPE ((int32_t)0x80bc0011)
#define ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES ((int32_t)0x80bc0012)
#define ORBIS_IME_ERROR_INVALID_ENTER_LABEL ((int32_t)0x80bc0013)
#define ORBIS_IME_ERROR_INVALID_INPUT_METHOD ((int32_t)0x80bc0014)
#define ORBIS_IME_ERROR_INVALID_OPTION ((int32_t)0x80bc0015)
#define ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH ((int32_t)0x80bc0016)
#define ORBIS_IME_ERROR_INVALID_INPUT_TEXT_BUFFER ((int32_t)0x80bc0017)
#define ORBIS_IME_ERROR_INVALID_POSX ((int32_t)0x80bc0018)
#define ORBIS_IME_ERROR_INVALID_POSY ((int32_t)0x80bc0019)
#define ORBIS_IME_ERROR_INVALID_HORIZONTALIGNMENT ((int32_t)0x80bc001a)
#define ORBIS_IME_ERROR_INVALID_VERTICALALIGNMENT ((int32_t)0x80bc001b)
#define ORBIS_IME_ERROR_INVALID_EXTENDED ((int32_t)0x80bc001c)
#define ORBIS_IME_ERROR_INVALID_WORK ((int32_t)0x80bc0020)
#define ORBIS_IME_ERROR_INVALID_HANDLER ((int32_t)0x80bc0022)
#define ORBIS_IME_ERROR_INVALID_PARAM ((int32_t)0x80bc0030)
#define ORBIS_IME_ERROR_INVALID_ADDRESS ((int32_t)0x80bc0031)
#define ORBIS_IME_ERROR_INVALID_RESERVED ((int32_t)0x80bc0032)
#define ORBIS_IME_ERROR_INTERNAL ((int32_t)0x80bc00ff)
#define ORBIS_IME_ERROR_DIALOG_NOT_RUNNING ((int32_t)0x80bc0105)
#define ORBIS_IME_ERROR_DIALOG_NOT_FINISHED ((int32_t)0x80bc0106)
#define ORBIS_IME_ERROR_DIALOG_NOT_IN_USE ((int32_t)0x80bc0107)

// OrbisImeType
#define ORBIS_IME_TYPE_DEFAULT 0u
#define ORBIS_IME_TYPE_BASIC_LATIN 1u
#define ORBIS_IME_TYPE_NUMBER 4u

// OrbisImeOption
#define ORBIS_IME_OPTION_MULTILINE 1u
#define ORBIS_IME_OPTION_PASSWORD 4u
#define ORBIS_IME_OPTION_EXPANDED_PREEDIT_BUFFER 4096u
#define ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES 16384u

// OrbisImeEnterLabel: Default, Send, Search, Go
#define ORBIS_IME_ENTER_LABEL_GO 3u

// OrbisImePanelPriority
#define ORBIS_IME_PANEL_PRIORITY_ACCENT 3u

// OrbisImeKeyboardOption: Repeat | RepeatEachKey | AddOsk | EffectiveWithIme | DisableResume |
// DisableCapslockWithoutShift.
#define ORBIS_IME_KEYBOARD_OPTION_MASK 0x3fu

// OrbisImeEventId
#define ORBIS_IME_EVENT_OPEN 0u
#define ORBIS_IME_EVENT_UPDATE_TEXT 1u
#define ORBIS_IME_EVENT_UPDATE_CARET 2u
#define ORBIS_IME_EVENT_PRESS_CLOSE 4u
#define ORBIS_IME_EVENT_PRESS_ENTER 5u
#define ORBIS_IME_EVENT_KEYBOARD_OPEN 256u

// OrbisImeTextAreaMode
#define ORBIS_IME_TEXT_AREA_DISABLE 0u
#define ORBIS_IME_TEXT_AREA_EDIT 1u
#define ORBIS_IME_TEXT_AREA_PREEDIT 2u
#define ORBIS_IME_TEXT_AREA_SELECT 3u

// OrbisImeCaretMovementDirection
#define ORBIS_IME_CARET_LEFT 1u
#define ORBIS_IME_CARET_RIGHT 2u

typedef struct OrbisImeRect {
    float x;
    float y;
    uint32_t width;
    uint32_t height;
} OrbisImeRect;

typedef struct OrbisImeColor {
    uint8_t r, g, b, a;
} OrbisImeColor;

typedef struct OrbisImeTextAreaProperty {
    uint32_t mode;
    uint32_t index;
    int32_t length;
} OrbisImeTextAreaProperty;

typedef struct OrbisImeEditText {
    uint64_t str; // char16_t*
    uint32_t caret_index;
    uint32_t area_num;
    OrbisImeTextAreaProperty text_area[4];
} OrbisImeEditText;

typedef struct OrbisImeKeyboardResourceIdArray {
    int32_t user_id;
    uint32_t resource_id[5];
} OrbisImeKeyboardResourceIdArray;

typedef struct OrbisImeKeyboardInfo {
    int32_t user_id;
    uint32_t device;
    uint32_t type;
    uint32_t repeat_delay;
    uint32_t repeat_rate;
    uint32_t status;
    int8_t reserved[12];
} OrbisImeKeyboardInfo;

typedef union OrbisImeEventParam {
    OrbisImeRect rect;
    OrbisImeEditText text;
    uint32_t caret_move;
    OrbisImeKeyboardResourceIdArray resource_id_array;
    int8_t reserved[64];
} OrbisImeEventParam;

typedef struct OrbisImeEvent {
    uint32_t id;
    OrbisImeEventParam param;
} OrbisImeEvent;

typedef struct OrbisImeKeyboardParam {
    uint32_t option;
    int8_t reserved1[4];
    uint64_t arg;
    uint64_t handler;
    int8_t reserved2[8];
} OrbisImeKeyboardParam;

typedef struct OrbisImeParam {
    int32_t user_id;
    uint32_t type;
    uint64_t supported_languages;
    uint32_t enter_label;
    uint32_t input_method;
    uint64_t filter;
    uint32_t option;
    uint32_t maxTextLength;
    uint64_t inputTextBuffer; // char16_t*
    float posx;
    float posy;
    uint32_t horizontal_alignment;
    uint32_t vertical_alignment;
    uint64_t work;
    uint64_t arg;
    uint64_t handler;
    int8_t reserved[8];
} OrbisImeParam;

typedef struct OrbisImeDialogParam {
    int32_t user_id;
    uint32_t type;
    uint64_t supported_languages;
    uint32_t enter_label;
    uint32_t input_method;
    uint64_t filter;
    uint32_t option;
    uint32_t max_text_length;
    uint64_t input_text_buffer; // char16_t*
    float posx;
    float posy;
    uint32_t horizontal_alignment;
    uint32_t vertical_alignment;
    uint64_t placeholder; // const char16_t*
    uint64_t title;       // const char16_t*
    int8_t reserved[16];
} OrbisImeDialogParam;

typedef struct OrbisImeParamExtended {
    uint32_t option;
    OrbisImeColor color_base;
    OrbisImeColor color_line;
    OrbisImeColor color_text_field;
    OrbisImeColor color_preedit;
    OrbisImeColor color_button_default;
    OrbisImeColor color_button_function;
    OrbisImeColor color_button_symbol;
    OrbisImeColor color_text;
    OrbisImeColor color_special;
    uint32_t priority;
    uint64_t additional_dictionary_path;
    uint64_t ext_keyboard_filter;
    uint32_t disable_device;
    uint32_t ext_keyboard_mode;
    int8_t reserved[60];
} OrbisImeParamExtended;

typedef struct OrbisImeCaret {
    float x;
    float y;
    uint32_t height;
    uint32_t index;
} OrbisImeCaret;

typedef struct OrbisImeTextGeometry {
    float x;
    float y;
    uint32_t width;
    uint32_t height;
} OrbisImeTextGeometry;

typedef struct OrbisImePositionAndForm {
    uint32_t type;
    float posx;
    float posy;
    uint32_t horizontal_alignment;
    uint32_t vertical_alignment;
    uint32_t width;
    uint32_t height;
} OrbisImePositionAndForm;

// The library functions. `mem` is the guest memory base (guest addresses inside the structures
// are offsets into it); `sdk` is the title's compiled SDK version (sceKernelGetCompiledSdkVersion).
int32_t sceImeOpen(uint8_t *mem, uint32_t sdk, const OrbisImeParam *param, const OrbisImeParamExtended *extended);
int32_t sceImeClose(void);
int32_t sceImeUpdate(GuestContext *ctx, uint64_t handler);
int32_t sceImeGetPanelSize(uint32_t sdk, const OrbisImeParam *param, uint32_t *width, uint32_t *height);
void sceImeParamInit(OrbisImeParam *param);
int32_t sceImeSetCaret(uint32_t sdk, const OrbisImeCaret *caret);
int32_t sceImeSetText(uint32_t sdk, const uint16_t *text, uint32_t length);
int32_t sceImeSetTextGeometry(uint32_t mode, const OrbisImeTextGeometry *geometry);
int32_t sceImeKeyboardOpen(int32_t user_id, const OrbisImeKeyboardParam *param);
int32_t sceImeKeyboardClose(int32_t user_id);
int32_t sceImeKeyboardGetResourceId(int32_t user_id, OrbisImeKeyboardResourceIdArray *array);

// Called by the window (any thread): the user edited the text, moved the caret, pressed the Enter
// button or closed the panel. `serial` is the panel's view serial; calls for a closed panel are
// dropped. text is UTF-16, `len` its length in units.
void ps4_ime_text_edited(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret);
void ps4_ime_caret_moved(uint32_t serial, uint32_t caret);
void ps4_ime_enter_pressed(uint32_t serial);
void ps4_ime_close_pressed(uint32_t serial);

void shim_sceImeOpen(GuestContext *ctx);
void shim_sceImeClose(GuestContext *ctx);
void shim_sceImeUpdate(GuestContext *ctx);
void shim_sceImeGetPanelSize(GuestContext *ctx);
void shim_sceImeParamInit(GuestContext *ctx);
void shim_sceImeSetCaret(GuestContext *ctx);
void shim_sceImeSetText(GuestContext *ctx);
void shim_sceImeSetTextGeometry(GuestContext *ctx);
void shim_sceImeKeyboardOpen(GuestContext *ctx);
void shim_sceImeKeyboardClose(GuestContext *ctx);
void shim_sceImeKeyboardGetInfo(GuestContext *ctx);
void shim_sceImeKeyboardGetResourceId(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_IME_H
