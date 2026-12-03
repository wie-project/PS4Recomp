// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_IME_DIALOG_H
#define PS4_IME_DIALOG_H

#include <stdbool.h>
#include <stdint.h>
#include "../libSceIme/ps4_ime.h"
#include "recomp_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

// libSceImeDialog after shadPS4's core/libraries/ime/ime_dialog.cpp and the ImeDialogState of
// ime_dialog_ui.cpp. OrbisImeDialogParam and OrbisImeParamExtended are in ps4_ime.h; pointers in
// them are guest addresses. shadPS4's ImGui panel is the native window of ps4_ime_dialog_ui.h.

#define ORBIS_IME_DIALOG_STATUS_NONE 0u
#define ORBIS_IME_DIALOG_STATUS_RUNNING 1u
#define ORBIS_IME_DIALOG_STATUS_FINISHED 2u

#define ORBIS_IME_DIALOG_END_STATUS_OK 0u
#define ORBIS_IME_DIALOG_END_STATUS_USER_CANCELED 1u
#define ORBIS_IME_DIALOG_END_STATUS_ABORTED 2u

typedef struct OrbisImeDialogResult {
    uint32_t endstatus;
    int8_t reserved[12];
} OrbisImeDialogResult;

// `ctx` is the calling guest thread (memory base, SDK version, text filter callbacks).
int32_t sceImeDialogInit(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended);
int32_t sceImeDialogInitInternal(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended);
int32_t sceImeDialogInitInternal2(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended);
int32_t sceImeDialogInitInternal3(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended);
uint32_t sceImeDialogGetStatus(GuestContext *ctx);
int32_t sceImeDialogGetResult(GuestContext *ctx, OrbisImeDialogResult *result);
int32_t sceImeDialogAbort(GuestContext *ctx);
int32_t sceImeDialogForceClose(void);
int32_t sceImeDialogTerm(GuestContext *ctx);
int32_t sceImeDialogGetPanelSize(uint32_t sdk, const OrbisImeDialogParam *param, uint32_t *width, uint32_t *height);
int32_t sceImeDialogGetPanelSizeExtended(uint32_t sdk, const OrbisImeDialogParam *param,
                                         const OrbisImeParamExtended *extended, uint32_t *width, uint32_t *height);
int32_t sceImeDialogGetPanelPositionAndForm(uint32_t sdk, OrbisImePositionAndForm *pos_form);
int32_t sceImeDialogSetPanelPosition(int32_t posx, int32_t posy);
int32_t sceImeDialogGetCurrentStarState(uint32_t *out_state);

// Called by the window (any thread): the user edited the text, or pressed OK (ok = true) or
// Cancel. Calls for a dialog that is not running (serial mismatch) are dropped.
void ps4_ime_dialog_text_edited(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret);
void ps4_ime_dialog_finish(uint32_t serial, bool ok);

void shim_sceImeDialogInit(GuestContext *ctx);
void shim_sceImeDialogInitInternal(GuestContext *ctx);
void shim_sceImeDialogInitInternal2(GuestContext *ctx);
void shim_sceImeDialogInitInternal3(GuestContext *ctx);
void shim_sceImeDialogGetStatus(GuestContext *ctx);
void shim_sceImeDialogGetResult(GuestContext *ctx);
void shim_sceImeDialogAbort(GuestContext *ctx);
void shim_sceImeDialogForceClose(GuestContext *ctx);
void shim_sceImeDialogForTestFunction(GuestContext *ctx);
void shim_sceImeDialogTerm(GuestContext *ctx);
void shim_sceImeDialogGetPanelSize(GuestContext *ctx);
void shim_sceImeDialogGetPanelSizeExtended(GuestContext *ctx);
void shim_sceImeDialogGetPanelPositionAndForm(GuestContext *ctx);
void shim_sceImeDialogSetPanelPosition(GuestContext *ctx);
void shim_sceImeDialogGetCurrentStarState(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_IME_DIALOG_H
