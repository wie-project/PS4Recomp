// SPDX-License-Identifier: GPL-2.0-or-later

// libSceIme after shadPS4's core/libraries/ime/ime.cpp and the ImeState part of ime_ui.cpp: the
// sceImeOpen parameter checks, the text and caret state, the event queue that sceImeUpdate hands
// to the title's handler, and the keyboard handler bookkeeping. The text panel is ps4_ime_ui.h.

#include "ps4_ime.h"
#include "ps4_hle_stub.h"
#include "ps4_ime_ui.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define USER_ID_INVALID (-1)
#define USER_ID_SYSTEM 0xff
#define IME_WORK_SIZE 0x5000u

uint32_t ps4_compiled_sdk_version(const GuestContext *ctx);

typedef struct ImeState {
    uint8_t *mem;
    OrbisImeParam param;
    OrbisImeParamExtended extended;
    uint16_t *work;        // host view of param.work
    uint16_t *text_buffer; // host view of param.inputTextBuffer
    uint32_t max_text_length;
    uint16_t text[ORBIS_IME_MAX_TEXT_LENGTH + 1];
    uint32_t len;
    uint32_t caret;
    uint32_t serial;
    OrbisImeEvent *queue;
    size_t queue_len, queue_cap;
} ImeState;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; // the open state and its queue
static ImeState *g_ime;
static bool g_keyboard_open;
static OrbisImeKeyboardParam g_keyboard_param;
static uint32_t g_next_serial;

static void *gaddr(uint8_t *mem, uint64_t addr) {
    return addr ? (void *)(mem + addr) : NULL;
}

// ---------------------------------------------------------------------------------------------
// Limits that depend on the title's SDK version (ime.cpp, anonymous namespace)

static uint32_t option_mask(uint32_t sdk) {
    uint32_t mask = (uint32_t)(sdk > 0x14fffff) << 8;
    uint32_t tmp = mask | 0x70ffu;
    if (sdk > 0x174ffff) tmp = mask | 0x78ffu;
    mask = tmp & 0x69ffu;
    if (sdk > 0x2ffffff) mask = tmp;
    tmp = mask & 0x59ffu;
    if (sdk > 0x34fffff) tmp = mask;
    mask = tmp & 0x39ffu;
    if (sdk > 0x3ffffff) mask = tmp;
    return mask;
}

static bool has_invalid_option(uint32_t sdk, uint32_t option) {
    return ((option_mask(sdk) ^ 0xfffffdffu) & option) != 0;
}

static uint64_t language_mask(uint32_t sdk) {
    uint64_t mask = (sdk > 0x1ffffff ? 0x1000000ull : 0ull) + 0x3fe1fffffull;
    uint64_t tmp = mask & 0x3fd1fffffull;
    if (sdk > 0x24fffff) tmp = mask;
    mask = tmp & 0x2031fffffull;
    if (sdk > 0x4ffffff) mask = tmp;
    tmp = mask & 0x1ff1fffffull;
    if (sdk > 0xfffffff) tmp = mask;
    return tmp;
}

static bool is_valid_ext_option(uint32_t sdk, uint32_t option) {
    uint32_t allow = sdk < 0x1560000 ? 0x41dfu : 0x4fdfu;
    if ((option & 0x4080u) == 0x4000u) return false;
    if (sdk <= 0x5ffffff) allow &= 0x0fdfu;
    return (~allow & option) == 0;
}

static bool is_valid_user_id(uint32_t sdk, int32_t user_id) {
    const uint32_t uid = (uint32_t)user_id;
    if (sdk < 0x1500000) {
        if (uid + 1u < 2u || uid - 0xfeu < 2u) return true;
        return user_id >= 0;
    }
    if (user_id == USER_ID_INVALID || user_id == USER_ID_SYSTEM) return false;
    if (user_id == 0xfe) return true;
    return user_id >= 0;
}

static uint32_t count_text(const uint16_t *text, uint32_t max_len) {
    uint32_t len = 0;
    while (len < max_len && text[len] != 0) len++;
    return len;
}

static bool is_valid_text(const uint16_t *text, uint32_t length, bool multiline, uint32_t sdk) {
    const bool allow_new_line = sdk >= 0x1560000 && multiline;
    for (uint32_t i = 0; i < length; i++) {
        const uint16_t ch = text[i];
        if (!allow_new_line && (ch == '\n' || ch == '\r')) return false;
        if ((ch & 0xf800u) == 0xd800u) return false;
        if (ch == 0) break;
    }
    return true;
}

static bool has_invalid_work_overlap(const OrbisImeParam *param, uint32_t sdk) {
    (void)sdk;
    if (!param->inputTextBuffer || !param->work) return false;
    const bool expanded = (param->option & ORBIS_IME_OPTION_EXPANDED_PREEDIT_BUFFER) != 0;
    const uint64_t scratch_chars = (uint64_t)param->maxTextLength + (expanded ? 0x79u : 0x1fu);
    if (param->inputTextBuffer <= param->work) {
        if (param->work < param->inputTextBuffer + scratch_chars * sizeof(uint16_t)) return true;
    }
    return param->work <= param->inputTextBuffer && param->inputTextBuffer <= param->work + 0x4fffu;
}

// ---------------------------------------------------------------------------------------------
// ImeState

static bool queue_event(ImeState *s, const OrbisImeEvent *ev) {
    if (s->queue_len == s->queue_cap) {
        const size_t cap = s->queue_cap ? s->queue_cap * 2 : 16;
        OrbisImeEvent *q = realloc(s->queue, cap * sizeof(*q));
        if (!q) {
            fprintf(stderr, "[ps4-ime] out of memory, event dropped\n");
            return false;
        }
        s->queue = q;
        s->queue_cap = cap;
    }
    s->queue[s->queue_len++] = *ev;
    return true;
}

// Copies the text into the work and input buffers (max_text_length + 1 units, zero filled).
static void sync_buffers(ImeState *s) {
    const uint32_t n = s->max_text_length + 1;
    memset(s->work, 0, n * sizeof(uint16_t));
    memcpy(s->work, s->text, s->len * sizeof(uint16_t));
    if (s->text_buffer) {
        memset(s->text_buffer, 0, n * sizeof(uint16_t));
        memcpy(s->text_buffer, s->text, s->len * sizeof(uint16_t));
    }
}

// PressEnter / PressClose carry a snapshot of the text, as ImeState::SendEnterEvent and
// SendCloseEvent build it.
static void queue_snapshot_event(ImeState *s, uint32_t id) {
    sync_buffers(s);
    OrbisImeEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    ev.param.text.str = s->param.work;
    ev.param.text.caret_index = s->caret < s->len ? s->caret : s->len;
    ev.param.text.area_num = 1;
    ev.param.text.text_area[0].mode = ORBIS_IME_TEXT_AREA_EDIT;
    ev.param.text.text_area[0].index = ev.param.text.caret_index;
    ev.param.text.text_area[0].length = 0;
    queue_event(s, &ev);
}

// The text became `text` (len units, already clamped): queues the UpdateText event for the
// changed range (the common prefix and suffix are kept, as ImeUi::DrawInputText diffs them) and
// writes the buffers. No event for an unchanged text.
static void apply_text(ImeState *s, const uint16_t *text, uint32_t len, uint32_t caret) {
    uint32_t prefix = 0;
    while (prefix < s->len && prefix < len && s->text[prefix] == text[prefix]) prefix++;
    uint32_t old_tail = s->len, new_tail = len;
    while (old_tail > prefix && new_tail > prefix && s->text[old_tail - 1] == text[new_tail - 1]) {
        old_tail--;
        new_tail--;
    }
    const bool changed = s->len != len || prefix != len;
    memmove(s->text, text, len * sizeof(uint16_t));
    s->text[len] = 0;
    s->len = len;
    s->caret = caret < len ? caret : len;
    sync_buffers(s);
    if (!changed) return;
    OrbisImeEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = ORBIS_IME_EVENT_UPDATE_TEXT;
    ev.param.text.str = s->param.work;
    ev.param.text.caret_index = s->caret;
    ev.param.text.area_num = 1;
    ev.param.text.text_area[0].mode = ORBIS_IME_TEXT_AREA_EDIT;
    ev.param.text.text_area[0].index = prefix;
    ev.param.text.text_area[0].length = (int32_t)(new_tail - prefix) - (int32_t)(old_tail - prefix);
    queue_event(s, &ev);
}

static ImeState *state_for_serial(uint32_t serial) {
    return g_ime && g_ime->serial == serial ? g_ime : NULL;
}

void ps4_ime_text_edited(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    pthread_mutex_lock(&g_lock);
    ImeState *s = state_for_serial(serial);
    if (s) {
        if (len > s->max_text_length) len = s->max_text_length;
        apply_text(s, text, len, caret);
    }
    pthread_mutex_unlock(&g_lock);
}

// One UpdateCaret event per UTF-16 unit of movement.
void ps4_ime_caret_moved(uint32_t serial, uint32_t caret) {
    pthread_mutex_lock(&g_lock);
    ImeState *s = state_for_serial(serial);
    if (s) {
        if (caret > s->len) caret = s->len;
        const bool right = caret > s->caret;
        const uint32_t steps = right ? caret - s->caret : s->caret - caret;
        for (uint32_t i = 0; i < steps; i++) {
            OrbisImeEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.id = ORBIS_IME_EVENT_UPDATE_CARET;
            ev.param.caret_move = right ? ORBIS_IME_CARET_RIGHT : ORBIS_IME_CARET_LEFT;
            queue_event(s, &ev);
        }
        s->caret = caret;
    }
    pthread_mutex_unlock(&g_lock);
}

void ps4_ime_enter_pressed(uint32_t serial) {
    pthread_mutex_lock(&g_lock);
    ImeState *s = state_for_serial(serial);
    if (s) queue_snapshot_event(s, ORBIS_IME_EVENT_PRESS_ENTER);
    pthread_mutex_unlock(&g_lock);
}

void ps4_ime_close_pressed(uint32_t serial) {
    pthread_mutex_lock(&g_lock);
    ImeState *s = state_for_serial(serial);
    if (s) queue_snapshot_event(s, ORBIS_IME_EVENT_PRESS_CLOSE);
    pthread_mutex_unlock(&g_lock);
}

// ---------------------------------------------------------------------------------------------
// sceIme*

int32_t sceImeGetPanelSize(uint32_t sdk, const OrbisImeParam *param, uint32_t *width, uint32_t *height) {
    if (!param || !width || !height) return ORBIS_IME_ERROR_INVALID_ADDRESS;
    if (param->type > ORBIS_IME_TYPE_NUMBER) return ORBIS_IME_ERROR_INVALID_TYPE;
    const uint32_t option = param->option;
    if (has_invalid_option(sdk, option)) return ORBIS_IME_ERROR_INVALID_OPTION;
    if (param->type == ORBIS_IME_TYPE_NUMBER) {
        *width = 0x172u;
        *height = sdk > 0x16fffffu ? 0x192u : 0x170u;
    } else if (param->type == ORBIS_IME_TYPE_BASIC_LATIN || (option & 0xc0000004u) == 4u) {
        *width = 0x319u;
        *height = sdk > 0x16fffffu ? 0x198u : 0x170u;
    } else {
        *width = 0x319u;
        *height = 0x198u;
    }
    if (option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES) {
        *width <<= 1;
        *height <<= 1;
    }
    return 0;
}

static bool all_zero(const int8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) return false;
    }
    return true;
}

static int32_t check_extended(uint32_t sdk, const OrbisImeParamExtended *e) {
    if (e->priority > ORBIS_IME_PANEL_PRIORITY_ACCENT) return ORBIS_IME_ERROR_INVALID_EXTENDED;
    if (!is_valid_ext_option(sdk, e->option)) return ORBIS_IME_ERROR_INVALID_EXTENDED;
    if ((e->ext_keyboard_mode & 0xe3fffffcu) != 0) return ORBIS_IME_ERROR_INVALID_EXTENDED;
    if (!all_zero(e->reserved, sizeof(e->reserved))) return ORBIS_IME_ERROR_INVALID_EXTENDED;
    if (sdk < 0x1560000) {
        if (e->ext_keyboard_filter != 0 || e->disable_device != 0 || e->ext_keyboard_mode != 0)
            return ORBIS_IME_ERROR_INVALID_EXTENDED;
    } else if (e->disable_device > 7u) {
        return ORBIS_IME_ERROR_INVALID_EXTENDED;
    }
    return 0;
}

static int32_t check_param(uint8_t *mem, uint32_t sdk, const OrbisImeParam *param,
                           const OrbisImeParamExtended *extended) {
    if (!is_valid_user_id(sdk, param->user_id)) return ORBIS_IME_ERROR_INVALID_USER_ID;
    if (param->type > ORBIS_IME_TYPE_NUMBER) return ORBIS_IME_ERROR_INVALID_TYPE;
    if (~language_mask(sdk) & param->supported_languages) return ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES;
    if (param->enter_label > ORBIS_IME_ENTER_LABEL_GO) return ORBIS_IME_ERROR_INVALID_ENTER_LABEL;
    if (param->input_method != 0) return ORBIS_IME_ERROR_INVALID_INPUT_METHOD;
    const uint32_t option = param->option;
    if (has_invalid_option(sdk, option)) return ORBIS_IME_ERROR_INVALID_OPTION;
    const bool multiline = (option & ORBIS_IME_OPTION_MULTILINE) != 0;
    const bool password = (option & ORBIS_IME_OPTION_PASSWORD) != 0;
    if (multiline && password) return ORBIS_IME_ERROR_INVALID_PARAM;
    if (multiline && param->type != ORBIS_IME_TYPE_DEFAULT && param->type != ORBIS_IME_TYPE_BASIC_LATIN)
        return ORBIS_IME_ERROR_INVALID_PARAM;
    if (password && param->type != ORBIS_IME_TYPE_BASIC_LATIN && param->type != ORBIS_IME_TYPE_NUMBER)
        return ORBIS_IME_ERROR_INVALID_PARAM;
    if (param->maxTextLength == 0 || param->maxTextLength > ORBIS_IME_MAX_TEXT_LENGTH)
        return ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH;
    if (!param->inputTextBuffer) return ORBIS_IME_ERROR_INVALID_INPUT_TEXT_BUFFER;

    float max_width = 1920.0f, max_height = 1080.0f;
    if (sdk >= 0x1500000) {
        const bool high_res = (option & ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES) != 0;
        max_width = high_res ? 3840.0f : 1920.0f;
        max_height = high_res ? 2160.0f : 1080.0f;
    }
    if (param->posx < 0.0f || param->posx >= max_width) return ORBIS_IME_ERROR_INVALID_POSX;
    if (param->posy < 0.0f || param->posy >= max_height) return ORBIS_IME_ERROR_INVALID_POSY;
    if (param->horizontal_alignment > 2u) return ORBIS_IME_ERROR_INVALID_HORIZONTALIGNMENT;
    if (param->vertical_alignment > 2u) return ORBIS_IME_ERROR_INVALID_VERTICALALIGNMENT;
    if (extended) {
        const int32_t rc = check_extended(sdk, extended);
        if (rc != 0) return rc;
    }
    if (!param->work || (param->work & 3u) != 0) return ORBIS_IME_ERROR_INVALID_WORK;
    if (!param->handler) return ORBIS_IME_ERROR_INVALID_HANDLER;
    if (!all_zero(param->reserved, sizeof(param->reserved))) return ORBIS_IME_ERROR_INVALID_RESERVED;
    if (has_invalid_work_overlap(param, sdk)) return ORBIS_IME_ERROR_INVALID_PARAM;
    if (!is_valid_text(gaddr(mem, param->inputTextBuffer), param->maxTextLength, multiline, sdk))
        return ORBIS_IME_ERROR_INVALID_TEXT;
    return 0;
}

static void free_state(ImeState *s) {
    if (!s) return;
    free(s->queue);
    free(s);
}

int32_t sceImeOpen(uint8_t *mem, uint32_t sdk, const OrbisImeParam *param, const OrbisImeParamExtended *extended) {
    pthread_mutex_lock(&g_lock);
    if (g_ime) {
        pthread_mutex_unlock(&g_lock);
        return ORBIS_IME_ERROR_BUSY;
    }
    if (!param) {
        pthread_mutex_unlock(&g_lock);
        return ORBIS_IME_ERROR_INVALID_ADDRESS;
    }
    const int32_t rc = check_param(mem, sdk, param, extended);
    if (rc != 0) {
        pthread_mutex_unlock(&g_lock);
        return rc;
    }
    ImeState *s = calloc(1, sizeof(*s));
    if (!s) {
        pthread_mutex_unlock(&g_lock);
        return ORBIS_IME_ERROR_NO_MEMORY;
    }
    s->mem = mem;
    s->param = *param;
    if (extended) s->extended = *extended;
    s->work = gaddr(mem, param->work);
    s->text_buffer = gaddr(mem, param->inputTextBuffer);
    s->max_text_length = param->maxTextLength;
    s->serial = ++g_next_serial;
    memset(s->work, 0, IME_WORK_SIZE);

    // ImeState: the initial text is the input buffer, the caret goes behind it.
    uint32_t len = count_text(s->text_buffer, ORBIS_IME_MAX_TEXT_LENGTH);
    if (len > s->max_text_length) len = s->max_text_length;
    memcpy(s->text, s->text_buffer, len * sizeof(uint16_t));
    s->len = len;
    s->caret = len;

    // The Open event carries the panel rectangle; sceImeUpdate delivers it.
    OrbisImeEvent open;
    memset(&open, 0, sizeof(open));
    open.id = ORBIS_IME_EVENT_OPEN;
    sceImeGetPanelSize(sdk, &s->param, &open.param.rect.width, &open.param.rect.height);
    open.param.rect.x = s->param.posx;
    open.param.rect.y = s->param.posy;
    queue_event(s, &open);
    g_ime = s;

    const ImeView view = {
        .serial = s->serial,
        .type = param->type,
        .option = param->option,
        .enter_label = param->enter_label,
        .max_text_length = s->max_text_length,
        .posx = param->posx,
        .posy = param->posy,
        .horizontal_alignment = param->horizontal_alignment,
        .vertical_alignment = param->vertical_alignment,
        .panel_width = open.param.rect.width,
        .panel_height = open.param.rect.height,
        .text = s->text,
        .text_len = s->len,
        .caret = s->caret,
    };
    ps4_ime_ui_show(&view);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int32_t sceImeClose(void) {
    pthread_mutex_lock(&g_lock);
    if (!g_ime) {
        pthread_mutex_unlock(&g_lock);
        return ORBIS_IME_ERROR_NOT_OPENED;
    }
    ImeState *s = g_ime;
    g_ime = NULL;
    pthread_mutex_unlock(&g_lock);
    ps4_ime_ui_dismiss();
    free_state(s);
    return 0;
}

// The event lives in the guest stack below the red zone while the handler runs.
static void deliver(GuestContext *ctx, uint64_t handler, uint64_t arg, const OrbisImeEvent *ev) {
    uint64_t top = (ctx->rsp - 128) & ~(uint64_t)15;
    top = (top - sizeof(*ev)) & ~(uint64_t)15;
    memcpy(ctx->mem_base + top, ev, sizeof(*ev));
    recomp_shim_call_guest(ctx, handler, top, arg, top, 0, 0);
}

// ImeHandler::Update: hands every queued event to `handler`, one at a time with the lock
// released (a handler may call sceImeSetText).
static void dispatch_events(GuestContext *ctx, uint64_t handler) {
    for (;;) {
        pthread_mutex_lock(&g_lock);
        ImeState *s = g_ime;
        if (!s || s->queue_len == 0) {
            pthread_mutex_unlock(&g_lock);
            return;
        }
        const OrbisImeEvent ev = s->queue[0];
        memmove(s->queue, s->queue + 1, --s->queue_len * sizeof(*s->queue));
        const uint64_t arg = s->param.arg;
        pthread_mutex_unlock(&g_lock);
        deliver(ctx, handler, arg, &ev);
    }
}

int32_t sceImeUpdate(GuestContext *ctx, uint64_t handler) {
    const uint32_t sdk = ps4_compiled_sdk_version(ctx);
    pthread_mutex_lock(&g_lock);
    const bool ime_open = g_ime != NULL;
    const bool keyboard_open = g_keyboard_open;
    const uint64_t ime_handler = ime_open ? g_ime->param.handler : 0;
    pthread_mutex_unlock(&g_lock);
    if (!ime_open && !keyboard_open) return ORBIS_IME_ERROR_NOT_OPENED;

    bool ime_dispatched = false;
    if (ime_open) {
        if (handler == ime_handler) {
            dispatch_events(ctx, handler);
            ime_dispatched = true;
        } else if (sdk < 0x1500000u) {
            ime_dispatched = true;
        } else if (!keyboard_open) {
            return ORBIS_IME_ERROR_NOT_OPENED;
        }
    }
    // The keyboard handler has no events of its own.
    if (!ime_dispatched && !keyboard_open) return ORBIS_IME_ERROR_NOT_OPENED;
    return 0;
}

void sceImeParamInit(OrbisImeParam *param) {
    if (!param) return;
    memset(param, 0, sizeof(*param));
    param->user_id = USER_ID_INVALID;
}

int32_t sceImeSetCaret(uint32_t sdk, const OrbisImeCaret *caret) {
    pthread_mutex_lock(&g_lock);
    ImeState *s = g_ime;
    int32_t rc = 0;
    if (!s) {
        rc = ORBIS_IME_ERROR_NOT_OPENED;
    } else if (!caret) {
        rc = sdk < 0x1500000u ? ORBIS_IME_ERROR_INVALID_PARAM : ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else if (caret->index > count_text(s->text_buffer, s->max_text_length)) {
        rc = ORBIS_IME_ERROR_INVALID_PARAM;
    } else {
        // ImeState::SetCaret clamps to the text it holds; no event for an API caret change.
        s->caret = caret->index < s->len ? caret->index : s->len;
        ps4_ime_ui_set_caret(s->serial, s->caret);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeSetText(uint32_t sdk, const uint16_t *text, uint32_t length) {
    pthread_mutex_lock(&g_lock);
    ImeState *s = g_ime;
    int32_t rc = 0;
    if (!s) {
        rc = ORBIS_IME_ERROR_NOT_OPENED;
    } else if (!text) {
        rc = ORBIS_IME_ERROR_INVALID_ADDRESS;
    } else if (sdk < 0x1560000u && length == 0) {
        rc = ORBIS_IME_ERROR_INVALID_PARAM;
    } else if (length != 0 && !is_valid_text(text, length, (s->param.option & ORBIS_IME_OPTION_MULTILINE) != 0, sdk)) {
        rc = ORBIS_IME_ERROR_INVALID_TEXT;
    } else {
        // ImeState::SetText reads at most max_text_length units, up to the first zero.
        uint32_t n = 0;
        const uint32_t limit = length < s->max_text_length ? length : s->max_text_length;
        while (n < limit && text[n] != 0) n++;
        apply_text(s, text, n, s->caret);
        ps4_ime_ui_set_text(s->serial, s->text, s->len, s->caret);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeSetTextGeometry(uint32_t mode, const OrbisImeTextGeometry *geometry) {
    pthread_mutex_lock(&g_lock);
    const bool open = g_ime != NULL;
    pthread_mutex_unlock(&g_lock);
    if (!open) return ORBIS_IME_ERROR_NOT_OPENED;
    if (!geometry) return ORBIS_IME_ERROR_INVALID_ADDRESS;
    if (geometry->x < 0.0f || geometry->x >= 1920.0f || geometry->y < 0.0f || geometry->y >= 1080.0f)
        return ORBIS_IME_ERROR_INVALID_PARAM;
    if (mode != ORBIS_IME_TEXT_AREA_SELECT && mode != ORBIS_IME_TEXT_AREA_PREEDIT) return ORBIS_IME_ERROR_INVALID_PARAM;
    return 0;
}

int32_t sceImeKeyboardOpen(int32_t user_id, const OrbisImeKeyboardParam *param) {
    if (!param) return ORBIS_IME_ERROR_INVALID_ADDRESS;
    if (!param->handler) return ORBIS_IME_ERROR_INVALID_HANDLER;
    if (param->option & ~ORBIS_IME_KEYBOARD_OPTION_MASK) return ORBIS_IME_ERROR_INVALID_OPTION;
    if (user_id == USER_ID_INVALID) return ORBIS_IME_ERROR_INVALID_USER_ID;
    if (!all_zero(param->reserved1, sizeof(param->reserved1)) || !all_zero(param->reserved2, sizeof(param->reserved2)))
        return ORBIS_IME_ERROR_INVALID_RESERVED;
    pthread_mutex_lock(&g_lock);
    int32_t rc = 0;
    if (g_keyboard_open) {
        rc = ORBIS_IME_ERROR_BUSY;
    } else {
        g_keyboard_param = *param;
        g_keyboard_open = true;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sceImeKeyboardClose(int32_t user_id) {
    pthread_mutex_lock(&g_lock);
    int32_t rc = 0;
    if (!g_keyboard_open) {
        rc = ORBIS_IME_ERROR_NOT_OPENED;
    } else if (user_id == USER_ID_INVALID) {
        rc = ORBIS_IME_ERROR_INVALID_USER_ID;
    } else {
        g_keyboard_open = false;
        memset(&g_keyboard_param, 0, sizeof(g_keyboard_param));
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

// No external keyboard is ever connected (shadPS4 answers CONNECTION_FAILED for the Unity
// engine's sake).
int32_t sceImeKeyboardGetResourceId(int32_t user_id, OrbisImeKeyboardResourceIdArray *array) {
    if (!array) return ORBIS_IME_ERROR_INVALID_ADDRESS;
    if (user_id == USER_ID_INVALID) return ORBIS_IME_ERROR_INVALID_USER_ID;
    pthread_mutex_lock(&g_lock);
    const bool open = g_keyboard_open;
    pthread_mutex_unlock(&g_lock);
    array->user_id = user_id;
    memset(array->resource_id, 0, sizeof(array->resource_id));
    return open ? ORBIS_IME_ERROR_CONNECTION_FAILED : ORBIS_IME_ERROR_NOT_OPENED;
}

// ---------------------------------------------------------------------------------------------
// Guest ABI

static void ret(GuestContext *ctx, int32_t rc) {
    ctx->rax = (uint64_t)(uint32_t)rc;
    SHIM_RETURN();
}

void shim_sceImeOpen(GuestContext *ctx) {
    ret(ctx, sceImeOpen(ctx->mem_base, ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi),
                        gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeClose(GuestContext *ctx) {
    ret(ctx, sceImeClose());
}

void shim_sceImeUpdate(GuestContext *ctx) {
    ret(ctx, sceImeUpdate(ctx, ctx->rdi));
}

void shim_sceImeGetPanelSize(GuestContext *ctx) {
    ret(ctx, sceImeGetPanelSize(ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi),
                                gaddr(ctx->mem_base, ctx->rsi), gaddr(ctx->mem_base, ctx->rdx)));
}

void shim_sceImeParamInit(GuestContext *ctx) {
    sceImeParamInit(gaddr(ctx->mem_base, ctx->rdi));
    SHIM_RETURN();
}

void shim_sceImeSetCaret(GuestContext *ctx) {
    ret(ctx, sceImeSetCaret(ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi)));
}

void shim_sceImeSetText(GuestContext *ctx) {
    ret(ctx, sceImeSetText(ps4_compiled_sdk_version(ctx), gaddr(ctx->mem_base, ctx->rdi), (uint32_t)ctx->rsi));
}

void shim_sceImeSetTextGeometry(GuestContext *ctx) {
    ret(ctx, sceImeSetTextGeometry((uint32_t)ctx->rdi, gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeKeyboardOpen(GuestContext *ctx) {
    ret(ctx, sceImeKeyboardOpen((int32_t)ctx->rdi, gaddr(ctx->mem_base, ctx->rsi)));
}

void shim_sceImeKeyboardClose(GuestContext *ctx) {
    ret(ctx, sceImeKeyboardClose((int32_t)ctx->rdi));
}

void shim_sceImeKeyboardGetResourceId(GuestContext *ctx) {
    ret(ctx, sceImeKeyboardGetResourceId((int32_t)ctx->rdi, gaddr(ctx->mem_base, ctx->rsi)));
}

// shadPS4 clears the info and reports success without a keyboard behind it.
void shim_sceImeKeyboardGetInfo(GuestContext *ctx) {
    OrbisImeKeyboardInfo *info = gaddr(ctx->mem_base, ctx->rsi);
    if (info) memset(info, 0, sizeof(*info));
    ctx->rax = 0;
    SHIM_RETURN();
}

// shadPS4 registers these as "(STUBBED)": they log and return ORBIS_OK.
PS4_HLE_STUB(FinalizeImeModule)
PS4_HLE_STUB(InitializeImeModule)
PS4_HLE_STUB(sceImeCheckFilterText)
PS4_HLE_STUB(sceImeCheckRemoteEventParam)
PS4_HLE_STUB(sceImeCheckUpdateTextInfo)
PS4_HLE_STUB(sceImeConfigGet)
PS4_HLE_STUB(sceImeConfigSet)
PS4_HLE_STUB(sceImeConfirmCandidate)
PS4_HLE_STUB(sceImeDicAddWord)
PS4_HLE_STUB(sceImeDicDeleteLearnDics)
PS4_HLE_STUB(sceImeDicDeleteUserDics)
PS4_HLE_STUB(sceImeDicDeleteWord)
PS4_HLE_STUB(sceImeDicGetWords)
PS4_HLE_STUB(sceImeDicReplaceWord)
PS4_HLE_STUB(sceImeDisableController)
PS4_HLE_STUB(sceImeFilterText)
PS4_HLE_STUB(sceImeForTestFunction)
PS4_HLE_STUB(sceImeGetPanelPositionAndForm)
PS4_HLE_STUB(sceImeKeyboardOpenInternal)
PS4_HLE_STUB(sceImeKeyboardSetMode)
PS4_HLE_STUB(sceImeKeyboardUpdate)
PS4_HLE_STUB(sceImeOpenInternal)
PS4_HLE_STUB(sceImeSetCandidateIndex)
PS4_HLE_STUB(sceImeVshClearPreedit)
PS4_HLE_STUB(sceImeVshClose)
PS4_HLE_STUB(sceImeVshConfirmPreedit)
PS4_HLE_STUB(sceImeVshDisableController)
PS4_HLE_STUB(sceImeVshGetPanelPositionAndForm)
PS4_HLE_STUB(sceImeVshInformConfirmdString)
PS4_HLE_STUB(sceImeVshInformConfirmdString2)
PS4_HLE_STUB(sceImeVshOpen)
PS4_HLE_STUB(sceImeVshSendTextInfo)
PS4_HLE_STUB(sceImeVshSetCaretGeometry)
PS4_HLE_STUB(sceImeVshSetCaretIndexInPreedit)
PS4_HLE_STUB(sceImeVshSetPanelPosition)
PS4_HLE_STUB(sceImeVshSetParam)
PS4_HLE_STUB(sceImeVshSetPreeditGeometry)
PS4_HLE_STUB(sceImeVshSetSelectGeometry)
PS4_HLE_STUB(sceImeVshSetSelectionText)
PS4_HLE_STUB(sceImeVshUpdate)
PS4_HLE_STUB(sceImeVshUpdateContext)
PS4_HLE_STUB(sceImeVshUpdateContext2)
