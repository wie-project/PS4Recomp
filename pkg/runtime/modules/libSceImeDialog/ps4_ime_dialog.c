// SPDX-License-Identifier: GPL-2.0-or-later

// libSceImeDialog after shadPS4's core/libraries/ime/ime_dialog.cpp and the ImeDialogState of
// ime_dialog_ui.cpp: the parameter checks of the Init variants, the dialog state machine
// (status, client state, result commit), the panel size and position queries, and the text
// filter. The panel is ps4_ime_dialog_ui.h. shadPS4's client to the system IME service is a
// stub that always connects; it is kept as its state number only.
//
// Not carried over: shadPS4 tracks the registration of the external keyboard filter in flags
// that nothing reads, and the connect / start fallbacks for service error codes the stub never
// returns; EmulatorSettings' ImeAccessibilityEnabled and ImeUrlMailShortPanel are off, as their
// defaults.

#include "ps4_ime_dialog.h"
#include "ps4_ime_dialog_ui.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define USER_ID_INVALID (-1)
#define USER_ID_SYSTEM 0xff
#define TEXT_CAPACITY (ORBIS_IME_MAX_TEXT_LENGTH + 1)

uint32_t ps4_compiled_sdk_version(const GuestContext *ctx);

// ImeDialogClientStub::dialog_state: 4 while the panel runs, 5 once it finished.
enum { STATE_IDLE = 0, STATE_RUNNING = 4, STATE_FINISHED = 5 };

typedef struct Dialog {
    uint8_t *mem;
    uint32_t status;
    OrbisImeDialogResult result;
    bool result_committed;
    bool client; // g_ime_dlg_client != nullptr
    bool connected;
    int client_state;
    OrbisImeDialogParam param; // position in internal (4K) coordinates
    OrbisImeParamExtended extended;
    bool has_extended;
    uint32_t serial;
    uint16_t *text_buffer; // host view of the title's input buffer
    uint32_t max_text_length;
    uint64_t filter;
    bool input_changed;
    uint16_t text[TEXT_CAPACITY];
    uint32_t len;
    uint32_t caret;
    uint16_t original[TEXT_CAPACITY];
} Dialog;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Dialog g_dlg;
static uint32_t g_next_serial;

static void *gaddr(uint8_t *mem, uint64_t addr) {
    return addr ? (void *)(mem + addr) : NULL;
}

// ---------------------------------------------------------------------------------------------
// SDK dependent masks

static uint32_t option_mask(uint32_t sdk) {
    uint32_t v8 = 0x80068ff;
    if (sdk > 0x14fffff) v8 = 0x69ff;
    uint32_t v5 = v8 & 0x80061ff;
    if (sdk > 0x174ffff) v5 = v8;
    v8 = v5 & 0x80049ff;
    if (sdk > 0x34fffff) v8 = v5;
    v5 = v8 & 0x80029ff;
    if (sdk > 0x3ffffff) v5 = v8;
    return v5;
}

static uint64_t language_mask(uint32_t sdk) {
    const uint64_t v3 = (sdk > 0x1ffffff ? 0x1000000ull : 0ull) + 0x3fe1fffffull;
    uint64_t v7 = v3 & 0x3fd1fffffull;
    if (sdk > 0x24fffff) v7 = v3;
    uint64_t v8 = v7 & 0x2031fffffull;
    if (sdk > 0x4ffffff) v8 = v7;
    v7 = v8 & 0x1ff1fffffull;
    if (sdk > 0xfffffff) v7 = v8;
    return v7;
}

static uint32_t option_mask_internal(uint32_t sdk) {
    const uint32_t mask = sdk > 0x14fffff ? 0xf7f06fffu : 0xff706effu;
    const uint32_t tmp = sdk < 0x1700000 ? (mask & 0xffe06bffu) : (mask | 0x08600000u);
    const uint32_t tmp2 = sdk > 0x174ffff ? tmp : (tmp & 0xfff067ffu);
    const uint32_t tmp3 = sdk > 0x34fffff ? tmp2 : (tmp2 & 0xfff04fffu);
    return sdk > 0x3ffffff ? tmp3 : (tmp3 & 0xfff02fffu);
}

static uint64_t language_mask_internal(uint32_t sdk) {
    const uint64_t base = (sdk > 0x1ffffff ? 0x1000000ull : 0ull) + 0x303fe1fffffull;
    uint64_t mask = sdk > 0x24fffff ? base : (base & 0x303fd1fffffull);
    mask = sdk > 0x4ffffff ? mask : (mask & 0x302031fffffull);
    return sdk > 0xfffffff ? mask : (mask & 0x301ff1fffffull);
}

static bool ext_option_2a70(uint32_t option, uint32_t sdk) {
    const uint32_t mask = sdk < 0x1560000 ? 0x41dfu : 0x4fdfu;
    if ((option & 0x4080u) == 0x4000u) return false;
    const uint32_t allow = sdk > 0x5ffffff ? mask : (mask & 0x0fdfu);
    return (~allow & option) == 0;
}

static bool ext_option_00bd0(uint32_t option, uint32_t sdk) {
    const uint32_t mask = sdk < 0x1560000 ? 0x71dfu : 0x7fdfu;
    uint32_t allow = sdk > 0x24fffff ? mask : (mask & 0x4fdfu);
    if ((option & 0x3000u) == 0x2000u || (option & 0x4080u) == 0x4000u) return false;
    allow = sdk > 0x5ffffff ? allow : (allow & 0x3fdfu);
    return (~allow & option) == 0;
}

static bool is_valid_ext_option(uint32_t sdk, uint32_t option) {
    if (sdk < 0x1500000) return (option & 0xffffff20u) == 0;
    if (sdk < 0x2500000) return ext_option_2a70(option, sdk);
    return ext_option_00bd0(option, sdk);
}

static bool is_valid_user_id(uint32_t sdk, int32_t user_id, bool internal) {
    const uint32_t uid = (uint32_t)user_id;
    if (sdk < 0x1500000) {
        if (uid + 1u < 2u || uid - 0xfeu < 2u) return true;
        return user_id >= 0;
    }
    if (!internal) {
        if (user_id == USER_ID_INVALID || user_id == USER_ID_SYSTEM) return false;
        if (user_id == 0xfe) return true;
    } else if (uid + 1u < 2u || uid - 0xfeu < 2u) {
        return true;
    }
    return user_id >= 0;
}

static bool all_zero(const int8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) return false;
    }
    return true;
}

static int32_t validate(uint32_t sdk, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended,
                        bool internal) {
    const uint32_t type = param->type;
    if (!internal) {
        if (type > ORBIS_IME_TYPE_NUMBER) return ORBIS_IME_ERROR_INVALID_TYPE;
        if (param->option & (option_mask(sdk) ^ 0xfffffdffu)) return ORBIS_IME_ERROR_INVALID_OPTION;
        if (~language_mask(sdk) & param->supported_languages) return ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES;
    } else {
        if (type > ORBIS_IME_TYPE_NUMBER && type != 0x100 && type != 0x101) return ORBIS_IME_ERROR_INVALID_TYPE;
        if (~option_mask_internal(sdk) & param->option) return ORBIS_IME_ERROR_INVALID_OPTION;
        if (~language_mask_internal(sdk) & param->supported_languages) return ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES;
    }

    const bool over_2k = (param->option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES) != 0;
    const float max_x = sdk < 0x1500000 ? 1920.0f : (over_2k ? 3840.0f : 1920.0f);
    const float max_y = sdk < 0x1500000 ? 1080.0f : (over_2k ? 2160.0f : 1080.0f);
    if (param->posx < 0.0f || param->posx >= max_x) return ORBIS_IME_ERROR_INVALID_POSX;
    if (param->posy < 0.0f || param->posy >= max_y) return ORBIS_IME_ERROR_INVALID_POSY;
    if (param->horizontal_alignment >= 3) return ORBIS_IME_ERROR_INVALID_HORIZONTALIGNMENT;
    if (param->vertical_alignment >= 3) return ORBIS_IME_ERROR_INVALID_VERTICALALIGNMENT;

    const uint32_t option = param->option;
    if ((option & 0x5u) == 0x5u) return ORBIS_IME_ERROR_INVALID_PARAM;
    if ((option & 0x4u) != 0 && !(type > 3 || type == ORBIS_IME_TYPE_BASIC_LATIN)) return ORBIS_IME_ERROR_INVALID_PARAM;
    if ((option & 0x1u) != 0 && !(type <= ORBIS_IME_TYPE_BASIC_LATIN || type >= 0x100)) return ORBIS_IME_ERROR_INVALID_PARAM;

    if (!is_valid_user_id(sdk, param->user_id, internal)) return ORBIS_IME_ERROR_INVALID_USER_ID;
    if (!internal && sdk < 0x1500000 && param->user_id == USER_ID_INVALID) return ORBIS_IME_ERROR_INVALID_USER_ID;
    if (!all_zero(param->reserved, sizeof(param->reserved))) return ORBIS_IME_ERROR_INVALID_RESERVED;
    if (!param->input_text_buffer) return ORBIS_IME_ERROR_INVALID_INPUT_TEXT_BUFFER;

    if (extended) {
        if (extended->priority > 3) return ORBIS_IME_ERROR_INVALID_EXTENDED;
        if (!is_valid_ext_option(sdk, extended->option)) return ORBIS_IME_ERROR_INVALID_EXTENDED;
        if (!all_zero(extended->reserved, sizeof(extended->reserved))) return ORBIS_IME_ERROR_INVALID_EXTENDED;
        if (sdk < 0x1560000) {
            if (extended->ext_keyboard_filter != 0 || extended->disable_device != 0 || extended->ext_keyboard_mode != 0)
                return ORBIS_IME_ERROR_INVALID_EXTENDED;
        } else if ((extended->ext_keyboard_mode & 0xe3fffffcu) != 0) {
            return ORBIS_IME_ERROR_INVALID_EXTENDED;
        }
        if (extended->disable_device > 7) return ORBIS_IME_ERROR_INVALID_EXTENDED;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Panel size

// `log` is shadPS4's flag for the public query: it reports invalid options, while the internal
// call from the dialog state masks them off.
static int32_t panel_size(uint32_t sdk, const OrbisImeDialogParam *param, uint32_t *width, uint32_t *height, bool log) {
    if (!param || !width || !height) return ORBIS_IME_ERROR_INVALID_ADDRESS;
    if (param->type > ORBIS_IME_TYPE_NUMBER) return ORBIS_IME_ERROR_INVALID_TYPE;
    uint32_t option = param->option;
    const uint32_t invalid_bits = option & (option_mask(sdk) ^ 0xfffffdffu);
    if (invalid_bits != 0) {
        if (log) return ORBIS_IME_ERROR_INVALID_OPTION;
        option = (option & ~invalid_bits) | (option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES);
    }
    if ((~language_mask(sdk) & param->supported_languages) != 0 && log) return ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES;

    if (param->type == ORBIS_IME_TYPE_NUMBER) {
        *width = 0x172;
        *height = sdk > 0x16fffff ? 0x20au - (sdk < 0x2000000 ? 1u : 0u) : 0x1d6u;
    } else if (param->type != ORBIS_IME_TYPE_BASIC_LATIN && (option & 0xc0000004u) != 4) {
        *width = 0x319;
        *height = (option & 1) ? 0x274 : 0x210;
    } else {
        *width = 0x319;
        if ((option & 1) == 0) *height = sdk > 0x16fffff ? 0x210 : 0x1dc;
        else *height = sdk > 0x16fffff ? 0x274 : 0x240;
    }
    if (option & 0x4000) {
        *width <<= 1;
        *height <<= 1;
    }
    return 0;
}

int32_t sceImeDialogGetPanelSize(uint32_t sdk, const OrbisImeDialogParam *param, uint32_t *width, uint32_t *height) {
    return panel_size(sdk, param, width, height, true);
}

static int32_t panel_size_extended(uint32_t sdk, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended,
                                   uint32_t *width, uint32_t *height, bool log) {
    if (!param || !width || !height) return ORBIS_IME_ERROR_INVALID_ADDRESS;
    if (param->type > ORBIS_IME_TYPE_NUMBER) return ORBIS_IME_ERROR_INVALID_TYPE;
    const uint32_t option = param->option;
    if (option & (option_mask(sdk) ^ 0xfffffdffu)) {
        if (log) return ORBIS_IME_ERROR_INVALID_OPTION;
    }
    if ((~language_mask(sdk) & param->supported_languages) != 0 && log) return ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES;
    if (!extended) return sceImeDialogGetPanelSize(sdk, param, width, height);
    if (sdk > 0x16fffff && !is_valid_ext_option(sdk, extended->option)) return ORBIS_IME_ERROR_INVALID_EXTENDED;

    const uint32_t ext_opt = extended->option;
    // ENABLE_ACCESSIBILITY (0x1000) with ACCESSIBILITY_PANEL_FORCED (0x2000); the system
    // accessibility setting is off.
    if ((ext_opt & 0x1000u) != 0 && (ext_opt & 0x2000u) != 0) {
        *width = 0x780;
        *height = 0x438;
        if (param->option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES) {
            *width <<= 1;
            *height <<= 1;
        }
        return 0;
    }

    // OrbisImeOption::EXT_KEYBOARD and OrbisImeExtOption::HIDE_KEYPANEL_IF_EXT_KEYBOARD
    const bool hide_keypanel = (param->option & 16u) != 0 && (extended->option & 0x400u) != 0;
    const uint32_t type = param->type;
    const bool multiline = (option & 1u) != 0;
    // LLE: (type & ~BasicLatin) == (Url | bVar15); bVar15 is true as the short panel is off.
    const bool short_url_mail = (type & ~(uint32_t)ORBIS_IME_TYPE_BASIC_LATIN) == 3u;

    if (type == ORBIS_IME_TYPE_NUMBER) {
        *width = 0x172;
        if (!hide_keypanel) {
            *height = sdk > 0x16fffff ? (sdk < 0x2000000 ? 0x209u : 0x20au) : 0x1d6u;
        } else if (sdk < 0x1700000) {
            *height = 0x1d6;
        } else {
            *height = sdk < 0x2000000 ? 0x65 : 0x66;
        }
    } else {
        *width = 0x319;
        if (type == ORBIS_IME_TYPE_BASIC_LATIN || (option & 0xc0000004u) == 4u) {
            if (!multiline) {
                *height = !hide_keypanel ? (sdk > 0x16fffff ? 0x210u : 0x1dcu) : (sdk < 0x1700000 ? 0x66u : 0x67u);
            } else {
                *height = !hide_keypanel ? (sdk > 0x16fffff ? 0x274u : 0x240u) : (sdk < 0x1700000 ? 0x10au : 0xcbu);
            }
        } else if (!multiline) {
            if (!hide_keypanel) *height = 0x210;
            else if (short_url_mail) *height = sdk < 0x1700000 ? 0x66 : 0x67;
            else *height = sdk < 0x1700000 ? 0xa6 : 0xa8;
        } else {
            if (!hide_keypanel) *height = 0x274;
            else if (short_url_mail) *height = sdk < 0x1700000 ? 0xca : 0xcb;
            else *height = sdk < 0x1700000 ? 0x10a : 0x10c;
        }
    }
    if (param->option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES) {
        *width <<= 1;
        *height <<= 1;
    }
    return 0;
}

int32_t sceImeDialogGetPanelSizeExtended(uint32_t sdk, const OrbisImeDialogParam *param,
                                         const OrbisImeParamExtended *extended, uint32_t *width, uint32_t *height) {
    return panel_size_extended(sdk, param, extended, width, height, true);
}

// ---------------------------------------------------------------------------------------------
// Coordinates: the dialog keeps its position in 4K coordinates.

static bool over_2k(const OrbisImeDialogParam *p) {
    return (p->option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES) != 0;
}

static float to_internal(float v, const OrbisImeDialogParam *p) {
    return over_2k(p) ? v : v * 2.0f;
}

static float from_internal(float v, const OrbisImeDialogParam *p) {
    return over_2k(p) ? v : roundf(v * 0.5f);
}

static float clamp_x(float v) {
    return v < 0.0f ? 0.0f : v >= 3840.0f ? 3839.0f : v;
}

static float clamp_y(float v) {
    return v < 0.0f ? 0.0f : v >= 2160.0f ? 2159.0f : v;
}

// ---------------------------------------------------------------------------------------------
// Dialog state

static void reset_dialog(void) {
    const uint32_t serial = g_dlg.serial;
    memset(&g_dlg, 0, sizeof(g_dlg));
    g_dlg.serial = serial;
}

static uint32_t count_text(const uint16_t *text, uint32_t max_len) {
    uint32_t len = 0;
    while (len < max_len && text[len] != 0) len++;
    return len;
}

// ImeDialogState::CopyTextToOrbisBuffer: the (max_text_length + 1) units of the text or of the
// original.
static void copy_text_to_buffer(Dialog *d, bool use_original) {
    if (!d->text_buffer) return;
    const uint32_t n = d->max_text_length + 1;
    if (use_original) {
        memcpy(d->text_buffer, d->original, n * sizeof(uint16_t));
        return;
    }
    memset(d->text_buffer, 0, n * sizeof(uint16_t));
    memcpy(d->text_buffer, d->text, d->len * sizeof(uint16_t));
}

// \r\n and \r become \n.
static bool normalize_newlines(Dialog *d) {
    bool changed = false;
    uint32_t out = 0;
    for (uint32_t i = 0; i < d->len; i++) {
        uint16_t ch = d->text[i];
        if (ch == '\r') {
            if (i + 1 < d->len && d->text[i + 1] == '\n') i++;
            ch = '\n';
            changed = true;
        }
        d->text[out++] = ch;
    }
    d->len = out;
    d->text[out] = 0;
    return changed;
}

// ImeDialogState::CallTextFilter: the title's filter sees the edited text and may replace it.
static void call_text_filter(GuestContext *ctx, Dialog *d) {
    if (!d->filter || !d->input_changed) return;
    d->input_changed = false;

    uint16_t before[TEXT_CAPACITY];
    const uint32_t before_len = d->len;
    memcpy(before, d->text, (before_len + 1) * sizeof(uint16_t));
    uint64_t top = (ctx->rsp - 128) & ~(uint64_t)15;
    const uint64_t bytes = (TEXT_CAPACITY * sizeof(uint16_t) + 15) & ~(uint64_t)15;
    top -= bytes;
    const uint64_t g_src = top;
    top -= bytes;
    const uint64_t g_out = top;
    top = (top - 16) & ~(uint64_t)15;
    const uint64_t g_out_len = top;
    uint16_t *src = (uint16_t *)(ctx->mem_base + g_src);
    uint16_t *out = (uint16_t *)(ctx->mem_base + g_out);
    memset(src, 0, bytes);
    memset(out, 0, bytes);
    memcpy(src, d->text, d->len * sizeof(uint16_t));
    *(uint32_t *)(ctx->mem_base + g_out_len) = ORBIS_IME_MAX_TEXT_LENGTH;

    const uint64_t ret = recomp_shim_call_guest(ctx, d->filter, top, g_out, g_out_len, g_src, d->len);
    if ((int32_t)ret != 0) return;

    uint32_t out_len = *(uint32_t *)(ctx->mem_base + g_out_len);
    if (out_len > ORBIS_IME_MAX_TEXT_LENGTH) out_len = ORBIS_IME_MAX_TEXT_LENGTH;
    d->len = count_text(out, out_len);
    memcpy(d->text, out, d->len * sizeof(uint16_t));
    d->text[d->len] = 0;
    const bool newlines = normalize_newlines(d);
    const bool clamped = d->len > d->max_text_length;
    if (clamped) {
        d->len = d->max_text_length;
        d->text[d->len] = 0;
    }
    if (d->caret > d->len) d->caret = d->len;
    copy_text_to_buffer(d, false);
    const bool changed = newlines || clamped || d->len != before_len || memcmp(before, d->text, d->len * sizeof(uint16_t)) != 0;
    if (changed) ps4_ime_dialog_ui_set_text(d->serial, d->text, d->len, d->caret);
}

static void commit_result(GuestContext *ctx, Dialog *d) {
    if (d->result_committed || d->status != ORBIS_IME_DIALOG_STATUS_FINISHED) return;
    call_text_filter(ctx, d);
    copy_text_to_buffer(d, d->result.endstatus != ORBIS_IME_DIALOG_END_STATUS_OK);
    d->result_committed = true;
}

void ps4_ime_dialog_text_edited(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    pthread_mutex_lock(&g_lock);
    Dialog *d = &g_dlg;
    if (d->client && d->serial == serial && d->status == ORBIS_IME_DIALOG_STATUS_RUNNING) {
        if (len > d->max_text_length) len = d->max_text_length;
        memcpy(d->text, text, len * sizeof(uint16_t));
        d->text[len] = 0;
        d->len = len;
        d->caret = caret < len ? caret : len;
        d->input_changed = true;
    }
    pthread_mutex_unlock(&g_lock);
}

// ImeDialogUi::FinishDialog
void ps4_ime_dialog_finish(uint32_t serial, bool ok) {
    pthread_mutex_lock(&g_lock);
    Dialog *d = &g_dlg;
    if (d->client && d->serial == serial && d->status == ORBIS_IME_DIALOG_STATUS_RUNNING) {
        copy_text_to_buffer(d, !ok);
        d->status = ORBIS_IME_DIALOG_STATUS_FINISHED;
        d->result.endstatus = ok ? ORBIS_IME_DIALOG_END_STATUS_OK : ORBIS_IME_DIALOG_END_STATUS_USER_CANCELED;
    }
    pthread_mutex_unlock(&g_lock);
}

// SetupDialogState; the lock is held.
static int32_t setup_dialog(GuestContext *ctx, uint32_t sdk, const OrbisImeDialogParam *param,
                            const OrbisImeParamExtended *extended, bool internal) {
    Dialog *d = &g_dlg;
    if (param->max_text_length == 0 || param->max_text_length > ORBIS_IME_MAX_TEXT_LENGTH)
        return ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH;
    memset(&d->result, 0, sizeof(d->result));
    d->result_committed = false;

    OrbisImeDialogParam local = *param;
    if (!internal && sdk < 0x1500000) local.option &= 0x26ffffffu;
    local.posx = clamp_x(to_internal(local.posx, &local));
    local.posy = clamp_y(to_internal(local.posy, &local));
    d->param = local;
    if (extended) {
        d->extended = *extended;
        d->has_extended = true;
    } else {
        memset(&d->extended, 0, sizeof(d->extended));
        d->has_extended = false;
    }

    d->mem = ctx->mem_base;
    d->max_text_length = param->max_text_length;
    d->filter = param->filter;
    d->input_changed = false;
    d->serial = ++g_next_serial;
    const uint64_t buf_bytes = ((uint64_t)d->max_text_length + 1) * sizeof(uint16_t);
    d->text_buffer = param->input_text_buffer + buf_bytes <= ctx->mem_size ? gaddr(ctx->mem_base, param->input_text_buffer) : NULL;
    memset(d->original, 0, sizeof(d->original));
    d->len = 0;
    if (d->text_buffer) {
        d->len = count_text(d->text_buffer, d->max_text_length);
        memcpy(d->original, d->text_buffer, d->len * sizeof(uint16_t));
        memcpy(d->text, d->text_buffer, d->len * sizeof(uint16_t));
    } else {
        fprintf(stderr, "[ps4-ime-dialog] input_text_buffer is not mapped\n");
    }
    d->text[d->len] = 0;
    d->caret = d->len;

    d->status = ORBIS_IME_DIALOG_STATUS_RUNNING;
    d->client_state = STATE_RUNNING;

    const uint16_t *title = gaddr(ctx->mem_base, param->title);
    const uint16_t *placeholder = gaddr(ctx->mem_base, param->placeholder);
    const ImeDialogView view = {
        .serial = d->serial,
        .type = param->type,
        .option = param->option,
        .enter_label = param->enter_label,
        .max_text_length = d->max_text_length,
        .title = title,
        .title_len = title ? count_text(title, 512) : 0,
        .placeholder = placeholder,
        .placeholder_len = placeholder ? count_text(placeholder, 512) : 0,
        .text = d->text,
        .text_len = d->len,
        .caret = d->caret,
    };
    if (!ps4_ime_dialog_ui_show(&view)) {
        // No window system: the dialog is accepted as it is.
        copy_text_to_buffer(d, false);
        d->status = ORBIS_IME_DIALOG_STATUS_FINISHED;
        d->result.endstatus = ORBIS_IME_DIALOG_END_STATUS_OK;
    }
    return 0;
}

// ImeDialogClientStub: connecting only checks the user id.
static void destroy_client(void) {
    g_dlg.client = false;
    g_dlg.connected = false;
}

static bool is_busy(void) {
    return g_dlg.client || g_dlg.status != ORBIS_IME_DIALOG_STATUS_NONE;
}

static int32_t connect_and_setup(GuestContext *ctx, uint32_t sdk, const OrbisImeDialogParam *param,
                                 const OrbisImeParamExtended *extended, bool internal_checks, bool internal_setup,
                                 int32_t connect_error) {
    g_dlg.client = true;
    g_dlg.client_state = STATE_IDLE;
    if (!is_valid_user_id(sdk, param->user_id, internal_checks)) {
        destroy_client();
        return connect_error ? connect_error : ORBIS_IME_ERROR_INVALID_USER_ID;
    }
    g_dlg.connected = true;
    const int32_t rc = setup_dialog(ctx, sdk, param, extended, internal_setup);
    if (rc != 0) destroy_client();
    return rc;
}

// ---------------------------------------------------------------------------------------------
// sceImeDialog*

int32_t sceImeDialogInit(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended) {
    const uint32_t sdk = ps4_compiled_sdk_version(ctx);
    pthread_mutex_lock(&g_lock);
    int32_t rc;
    if (is_busy()) {
        rc = ORBIS_IME_ERROR_BUSY;
    } else if (!param) {
        rc = ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else {
        const bool legacy_sdk = sdk < 0x1500000;
        rc = validate(sdk, param, extended, legacy_sdk);
        if (rc == 0) rc = connect_and_setup(ctx, sdk, param, extended, false, false, 0);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

// InitDialogInternalWithClient: InitInternal, InitInternal2 and InitInternal3 differ in their
// extra arguments (user flags, resource id), which the client stub ignores, and in the error a
// failed connect returns (CONNECTION_FAILED for InitInternal only).
static int32_t init_internal(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended,
                             bool connect_returns_connection_failed) {
    const uint32_t sdk = ps4_compiled_sdk_version(ctx);
    pthread_mutex_lock(&g_lock);
    int32_t rc;
    if (is_busy()) {
        rc = ORBIS_IME_ERROR_BUSY;
    } else if (!param) {
        rc = ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else {
        rc = validate(sdk, param, extended, true);
        if (rc == 0) {
            rc = connect_and_setup(ctx, sdk, param, extended, true, true,
                                   connect_returns_connection_failed ? ORBIS_IME_ERROR_CONNECTION_FAILED : 0);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeDialogInitInternal(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended) {
    return init_internal(ctx, param, extended, true);
}

int32_t sceImeDialogInitInternal2(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended) {
    return init_internal(ctx, param, extended, false);
}

int32_t sceImeDialogInitInternal3(GuestContext *ctx, const OrbisImeDialogParam *param, const OrbisImeParamExtended *extended) {
    return init_internal(ctx, param, extended, false);
}

int32_t sceImeDialogAbort(GuestContext *ctx) {
    pthread_mutex_lock(&g_lock);
    Dialog *d = &g_dlg;
    int32_t rc = 0;
    if (!d->client) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    } else if (d->status != ORBIS_IME_DIALOG_STATUS_RUNNING) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_RUNNING;
    } else {
        d->status = ORBIS_IME_DIALOG_STATUS_FINISHED;
        d->result.endstatus = ORBIS_IME_DIALOG_END_STATUS_ABORTED;
        commit_result(ctx, d);
        d->client_state = STATE_FINISHED;
        ps4_ime_dialog_ui_dismiss();
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeDialogForceClose(void) {
    pthread_mutex_lock(&g_lock);
    int32_t rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    if (g_dlg.client) {
        rc = g_dlg.connected ? 0 : ORBIS_IME_ERROR_CONNECTION_FAILED;
        reset_dialog();
        ps4_ime_dialog_ui_dismiss();
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeDialogTerm(GuestContext *ctx) {
    pthread_mutex_lock(&g_lock);
    Dialog *d = &g_dlg;
    int32_t rc = 0;
    if (!d->client) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    } else if (d->status != ORBIS_IME_DIALOG_STATUS_FINISHED) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_FINISHED;
    } else {
        commit_result(ctx, d);
        reset_dialog();
        ps4_ime_dialog_ui_dismiss();
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

uint32_t sceImeDialogGetStatus(GuestContext *ctx) {
    pthread_mutex_lock(&g_lock);
    Dialog *d = &g_dlg;
    uint32_t status = ORBIS_IME_DIALOG_STATUS_NONE;
    if (d->client) {
        if (d->client_state == STATE_FINISHED) d->status = ORBIS_IME_DIALOG_STATUS_FINISHED;
        if (d->status == ORBIS_IME_DIALOG_STATUS_RUNNING) {
            call_text_filter(ctx, d);
            d->client_state = STATE_RUNNING;
        } else if (d->status == ORBIS_IME_DIALOG_STATUS_FINISHED) {
            commit_result(ctx, d);
            d->client_state = STATE_FINISHED;
        }
        status = d->status;
    }
    pthread_mutex_unlock(&g_lock);
    return status;
}

int32_t sceImeDialogGetResult(GuestContext *ctx, OrbisImeDialogResult *result) {
    pthread_mutex_lock(&g_lock);
    Dialog *d = &g_dlg;
    int32_t rc = 0;
    if (!d->client) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    } else if (!result) {
        rc = ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else if (!all_zero(result->reserved, sizeof(result->reserved))) {
        rc = ORBIS_IME_ERROR_INVALID_RESERVED;
    } else if (d->client_state == STATE_RUNNING || d->status == ORBIS_IME_DIALOG_STATUS_RUNNING) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_FINISHED;
    } else {
        if (d->status == ORBIS_IME_DIALOG_STATUS_FINISHED) d->client_state = STATE_FINISHED;
        commit_result(ctx, d);
        result->endstatus = d->result.endstatus;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeDialogGetCurrentStarState(uint32_t *out_state) {
    pthread_mutex_lock(&g_lock);
    int32_t rc = 0;
    if (!g_dlg.client) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    } else if (!out_state) {
        rc = ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else if (g_dlg.client_state == STATE_RUNNING || g_dlg.client_state == STATE_FINISHED) {
        rc = ORBIS_IME_ERROR_IME_SUSPENDING;
    } else {
        *out_state = 0;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeDialogGetPanelPositionAndForm(uint32_t sdk, OrbisImePositionAndForm *pos_form) {
    pthread_mutex_lock(&g_lock);
    int32_t rc = 0;
    if (!g_dlg.client) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    } else if (!pos_form) {
        rc = ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else {
        const OrbisImeDialogParam *p = &g_dlg.param;
        memset(pos_form, 0, sizeof(*pos_form));
        pos_form->type = 2; // OrbisImePanelType::Dialog
        pos_form->posx = from_internal(p->posx, p);
        pos_form->posy = from_internal(p->posy, p);
        pos_form->horizontal_alignment = p->horizontal_alignment;
        pos_form->vertical_alignment = p->vertical_alignment;
        OrbisImeDialogParam size_param = *p;
        size_param.option |= ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES;
        uint32_t width = 0, height = 0;
        if (g_dlg.has_extended) panel_size_extended(sdk, &size_param, &g_dlg.extended, &width, &height, false);
        else panel_size(sdk, &size_param, &width, &height, false);
        if (!over_2k(p)) {
            pos_form->width = (uint32_t)from_internal((float)width, p);
            pos_form->height = (uint32_t)from_internal((float)height, p);
        } else {
            pos_form->width = width;
            pos_form->height = height;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeDialogSetPanelPosition(int32_t posx, int32_t posy) {
    pthread_mutex_lock(&g_lock);
    int32_t rc = 0;
    if (!g_dlg.client) {
        rc = ORBIS_IME_ERROR_DIALOG_NOT_IN_USE;
    } else if (g_dlg.status == ORBIS_IME_DIALOG_STATUS_RUNNING || g_dlg.status == ORBIS_IME_DIALOG_STATUS_FINISHED ||
               g_dlg.client_state == STATE_RUNNING || g_dlg.client_state == STATE_FINISHED) {
        rc = ORBIS_IME_ERROR_IME_SUSPENDING;
    } else {
        g_dlg.param.posx = clamp_x(to_internal((float)posx, &g_dlg.param));
        g_dlg.param.posy = clamp_y(to_internal((float)posy, &g_dlg.param));
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Guest ABI

static void ret(GuestContext *ctx, int32_t rc) {
    ctx->rax = (uint64_t)(uint32_t)rc;
    SHIM_RETURN();
}

void shim_sceImeDialogInit(GuestContext *ctx) {
    ret(ctx, sceImeDialogInit(ctx, gaddr(ctx->mem_base, ctx->rdi), gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeDialogInitInternal(GuestContext *ctx) {
    ret(ctx, sceImeDialogInitInternal(ctx, gaddr(ctx->mem_base, ctx->rdi), gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeDialogInitInternal2(GuestContext *ctx) {
    ret(ctx, sceImeDialogInitInternal2(ctx, gaddr(ctx->mem_base, ctx->rdi), gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeDialogInitInternal3(GuestContext *ctx) {
    ret(ctx, sceImeDialogInitInternal3(ctx, gaddr(ctx->mem_base, ctx->rdi), gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeDialogGetStatus(GuestContext *ctx) {
    ret(ctx, (int32_t)sceImeDialogGetStatus(ctx));
}

void shim_sceImeDialogGetResult(GuestContext *ctx) {
    ret(ctx, sceImeDialogGetResult(ctx, gaddr(ctx->mem_base, ctx->rdi)));
}

void shim_sceImeDialogAbort(GuestContext *ctx) {
    ret(ctx, sceImeDialogAbort(ctx));
}

void shim_sceImeDialogForceClose(GuestContext *ctx) {
    ret(ctx, sceImeDialogForceClose());
}

void shim_sceImeDialogForTestFunction(GuestContext *ctx) {
    ret(ctx, ORBIS_IME_ERROR_INTERNAL);
}

void shim_sceImeDialogTerm(GuestContext *ctx) {
    ret(ctx, sceImeDialogTerm(ctx));
}

void shim_sceImeDialogGetPanelSize(GuestContext *ctx) {
    ret(ctx, sceImeDialogGetPanelSize(ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi),
                                      gaddr(ctx->mem_base, ctx->rsi), gaddr(ctx->mem_base, ctx->rdx)));
}

void shim_sceImeDialogGetPanelSizeExtended(GuestContext *ctx) {
    ret(ctx, sceImeDialogGetPanelSizeExtended(ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi),
                                              gaddr(ctx->mem_base, ctx->rsi), gaddr(ctx->mem_base, ctx->rdx),
                                              gaddr(ctx->mem_base, ctx->rcx)));
}

void shim_sceImeDialogGetPanelPositionAndForm(GuestContext *ctx) {
    ret(ctx, sceImeDialogGetPanelPositionAndForm(ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi)));
}

void shim_sceImeDialogSetPanelPosition(GuestContext *ctx) {
    ret(ctx, sceImeDialogSetPanelPosition((int32_t)ctx->rdi, (int32_t)ctx->rsi));
}

void shim_sceImeDialogGetCurrentStarState(GuestContext *ctx) {
    ret(ctx, sceImeDialogGetCurrentStarState(gaddr(ctx->mem_base, ctx->rdi)));
}
