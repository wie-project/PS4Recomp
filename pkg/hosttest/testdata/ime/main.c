// SPDX-License-Identifier: GPL-2.0-or-later

// libSceIme against shadPS4's ime.cpp / ime_ui.cpp (ImeState): the panel size, the sceImeOpen
// parameter checks, the event queue that sceImeUpdate hands to the title's handler (Open,
// UpdateText with the changed range, UpdateCaret steps, PressEnter / PressClose snapshots), text
// and caret setting, and the keyboard handler. The AppKit panel is replaced by recording hooks;
// guest functions are C functions in the dispatch table.
#include "ps4_ime.h"
#include "ps4_ime_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

#define MEM_SIZE 0x100000ull
#define STACK_TOP 0x80000ull
#define PARAM 0x1000ull
#define EXT 0x1100ull
#define TEXT_BUF 0x2000ull
#define WORK 0x10000ull // IME_WORK_SIZE (0x5000) bytes
#define HANDLER 0x400000ull
#define OTHER_HANDLER 0x400010ull
#define ARG 0xabcdull

recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE];

static uint32_t g_sdk = 0x4500000;
uint32_t ps4_compiled_sdk_version(const GuestContext *ctx) {
    (void)ctx;
    return g_sdk;
}

static uint8_t *mem;
static GuestContext ctx;

// ---- Panel hooks

static ImeView g_view;
static uint16_t g_view_text[ORBIS_IME_MAX_TEXT_LENGTH + 1];
static int g_shown, g_dismissed, g_set_text_calls, g_set_caret_calls;
static uint32_t g_ui_caret;
static uint16_t g_ui_text[ORBIS_IME_MAX_TEXT_LENGTH + 1];

bool ps4_ime_ui_show(const ImeView *view) {
    g_shown++;
    g_view = *view;
    memcpy(g_view_text, view->text, view->text_len * 2);
    g_view_text[view->text_len] = 0;
    g_view.text = g_view_text;
    return true;
}

void ps4_ime_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    CHECK(serial == g_view.serial);
    g_set_text_calls++;
    memcpy(g_ui_text, text, len * 2);
    g_ui_text[len] = 0;
    g_ui_caret = caret;
}

void ps4_ime_ui_set_caret(uint32_t serial, uint32_t caret) {
    CHECK(serial == g_view.serial);
    g_set_caret_calls++;
    g_ui_caret = caret;
}

void ps4_ime_ui_dismiss(void) {
    g_dismissed++;
}

// ---- Guest handler: records the events it is called with.

static OrbisImeEvent g_events[32];
static uint64_t g_event_arg[32];
static uint16_t g_event_text[32][16]; // the work buffer as the handler saw it
static int g_nevents;

static void record(GuestContext *c) {
    CHECK(g_nevents < 32);
    const OrbisImeEvent *e = (const OrbisImeEvent *)(mem + c->rsi);
    g_events[g_nevents] = *e;
    g_event_arg[g_nevents] = c->rdi;
    if (e->id == ORBIS_IME_EVENT_UPDATE_TEXT || e->id == ORBIS_IME_EVENT_PRESS_ENTER ||
        e->id == ORBIS_IME_EVENT_PRESS_CLOSE) {
        CHECK(e->param.text.str == WORK);
        memcpy(g_event_text[g_nevents], mem + e->param.text.str, sizeof(g_event_text[0]));
    }
    g_nevents++;
    c->rsp += 8; // RET
}

static void other_handler(GuestContext *c) {
    c->rsp += 8;
}

// ---- Helpers

static void w16(uint64_t addr, const char *s) {
    uint16_t *p = (uint16_t *)(mem + addr);
    while ((*p++ = (uint8_t)*s++)) {
    }
}

static bool text_is(const uint16_t *p, const char *s) {
    for (; *s; s++, p++) {
        if (*p != (uint8_t)*s) return false;
    }
    return *p == 0;
}

static OrbisImeParam *param(void) {
    return (OrbisImeParam *)(mem + PARAM);
}

static OrbisImeParamExtended *ext(void) {
    return (OrbisImeParamExtended *)(mem + EXT);
}

static void fresh_param(const char *initial) {
    memset(mem + PARAM, 0, sizeof(OrbisImeParam));
    memset(mem + EXT, 0, sizeof(OrbisImeParamExtended));
    memset(mem + TEXT_BUF, 0, 0x2000);
    w16(TEXT_BUF, initial);
    OrbisImeParam *p = param();
    sceImeParamInit(p);
    p->user_id = 1;
    p->maxTextLength = 16;
    p->inputTextBuffer = TEXT_BUF;
    p->posx = 100.0f;
    p->posy = 50.0f;
    p->work = WORK;
    p->arg = ARG;
    p->handler = HANDLER;
}

static int32_t open_ime(bool with_ext) {
    return sceImeOpen(mem, g_sdk, param(), with_ext ? ext() : NULL);
}

static int32_t update(uint64_t handler) {
    return sceImeUpdate(&ctx, handler);
}

static void reset_events(void) {
    g_nevents = 0;
}

static void edit(const char *s, uint32_t caret) {
    uint16_t buf[64];
    uint32_t n = 0;
    while (s[n]) buf[n] = (uint8_t)s[n], n++;
    ps4_ime_text_edited(g_view.serial, buf, n, caret);
}

// ---- Cases

static void test_panel_size(void) {
    OrbisImeParam p;
    uint32_t w = 0, h = 0;
    memset(&p, 0, sizeof(p));
    CHECK(sceImeGetPanelSize(g_sdk, NULL, &w, &h) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeGetPanelSize(g_sdk, &p, NULL, &h) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    p.type = 5;
    CHECK(sceImeGetPanelSize(g_sdk, &p, &w, &h) == ORBIS_IME_ERROR_INVALID_TYPE);
    p.type = ORBIS_IME_TYPE_DEFAULT;
    p.option = 0x80000000u; // not an option on any SDK
    CHECK(sceImeGetPanelSize(g_sdk, &p, &w, &h) == ORBIS_IME_ERROR_INVALID_OPTION);

    p.option = 0;
    CHECK(sceImeGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x319 && h == 0x198);
    p.type = ORBIS_IME_TYPE_NUMBER;
    CHECK(sceImeGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x172 && h == 0x192);
    CHECK(sceImeGetPanelSize(0x1000000, &p, &w, &h) == 0 && w == 0x172 && h == 0x170);
    p.type = ORBIS_IME_TYPE_BASIC_LATIN;
    CHECK(sceImeGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x319 && h == 0x198);
    CHECK(sceImeGetPanelSize(0x1000000, &p, &w, &h) == 0 && w == 0x319 && h == 0x170);
    // The password option selects the Latin layout for the other types as well.
    p.type = ORBIS_IME_TYPE_DEFAULT;
    p.option = ORBIS_IME_OPTION_PASSWORD;
    CHECK(sceImeGetPanelSize(0x1000000, &p, &w, &h) == 0 && w == 0x319 && h == 0x170);
    p.option = ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES;
    CHECK(sceImeGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x319 * 2 && h == 0x198 * 2);
    puts("PASS panel-size");
}

static void test_open_errors(void) {
    fresh_param("");
    CHECK(sceImeOpen(mem, g_sdk, NULL, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    OrbisImeParam *p = param();

#define EXPECT(mut, err)                      \
    do {                                      \
        fresh_param("");                      \
        p = param();                          \
        mut;                                  \
        CHECK(open_ime(false) == (err));      \
    } while (0)
    EXPECT(p->user_id = -1, ORBIS_IME_ERROR_INVALID_USER_ID);
    EXPECT(p->user_id = 0xff, ORBIS_IME_ERROR_INVALID_USER_ID);
    EXPECT(p->type = 5, ORBIS_IME_ERROR_INVALID_TYPE);
    EXPECT(p->supported_languages = 1ull << 40, ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES);
    EXPECT(p->enter_label = 4, ORBIS_IME_ERROR_INVALID_ENTER_LABEL);
    EXPECT(p->input_method = 1, ORBIS_IME_ERROR_INVALID_INPUT_METHOD);
    EXPECT(p->option = 0x80000000u, ORBIS_IME_ERROR_INVALID_OPTION);
    EXPECT(p->option = ORBIS_IME_OPTION_MULTILINE | ORBIS_IME_OPTION_PASSWORD, ORBIS_IME_ERROR_INVALID_PARAM);
    EXPECT((p->option = ORBIS_IME_OPTION_MULTILINE, p->type = ORBIS_IME_TYPE_NUMBER), ORBIS_IME_ERROR_INVALID_PARAM);
    EXPECT(p->option = ORBIS_IME_OPTION_PASSWORD, ORBIS_IME_ERROR_INVALID_PARAM); // type Default
    EXPECT(p->maxTextLength = 0, ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH);
    EXPECT(p->maxTextLength = 2049, ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH);
    EXPECT(p->inputTextBuffer = 0, ORBIS_IME_ERROR_INVALID_INPUT_TEXT_BUFFER);
    EXPECT(p->posx = -1.0f, ORBIS_IME_ERROR_INVALID_POSX);
    EXPECT(p->posx = 1920.0f, ORBIS_IME_ERROR_INVALID_POSX);
    EXPECT(p->posy = 1080.0f, ORBIS_IME_ERROR_INVALID_POSY);
    EXPECT(p->horizontal_alignment = 3, ORBIS_IME_ERROR_INVALID_HORIZONTALIGNMENT);
    EXPECT(p->vertical_alignment = 3, ORBIS_IME_ERROR_INVALID_VERTICALALIGNMENT);
    EXPECT(p->work = 0, ORBIS_IME_ERROR_INVALID_WORK);
    EXPECT(p->work = WORK + 2, ORBIS_IME_ERROR_INVALID_WORK);
    EXPECT(p->handler = 0, ORBIS_IME_ERROR_INVALID_HANDLER);
    EXPECT(p->reserved[3] = 1, ORBIS_IME_ERROR_INVALID_RESERVED);
    EXPECT(p->work = TEXT_BUF + 8, ORBIS_IME_ERROR_INVALID_PARAM); // work inside the input buffer
    EXPECT(p->work = TEXT_BUF - 0x1000, ORBIS_IME_ERROR_INVALID_PARAM); // input buffer inside the work area
    // 2K coordinates are accepted from SDK 0x1500000 on.
    EXPECT((p->posx = 2000.0f, p->option = ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES), 0);
    CHECK(sceImeClose() == 0);
    // A line break in a single line text, and an unpaired surrogate.
    fresh_param("a");
    ((uint16_t *)(mem + TEXT_BUF))[1] = '\n';
    CHECK(open_ime(false) == ORBIS_IME_ERROR_INVALID_TEXT);
    fresh_param("a");
    ((uint16_t *)(mem + TEXT_BUF))[1] = 0xd800;
    CHECK(open_ime(false) == ORBIS_IME_ERROR_INVALID_TEXT);
    // ... and a line break in a multiline text is fine on SDK >= 0x1560000.
    fresh_param("a");
    ((uint16_t *)(mem + TEXT_BUF))[1] = '\n';
    param()->option = ORBIS_IME_OPTION_MULTILINE;
    CHECK(open_ime(false) == 0);
    CHECK(sceImeClose() == 0);

    // Extended parameters.
    fresh_param("");
    ext()->priority = 4;
    CHECK(open_ime(true) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    ext()->option = 0x4000; // ImeDialog only
    CHECK(open_ime(true) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    ext()->ext_keyboard_mode = 4;
    CHECK(open_ime(true) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    ext()->reserved[0] = 1;
    CHECK(open_ime(true) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    ext()->disable_device = 8;
    CHECK(open_ime(true) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    g_sdk = 0x1500000; // before 0x1560000 the keyboard fields must be zero
    ext()->disable_device = 1;
    CHECK(open_ime(true) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    g_sdk = 0x4500000;

    // Opening twice.
    fresh_param("");
    CHECK(open_ime(false) == 0);
    CHECK(open_ime(false) == ORBIS_IME_ERROR_BUSY);
    CHECK(sceImeClose() == 0);
    CHECK(sceImeClose() == ORBIS_IME_ERROR_NOT_OPENED);
    puts("PASS open-errors");
}

static void test_events(void) {
    reset_events();
    g_shown = g_dismissed = 0;
    CHECK(update(HANDLER) == ORBIS_IME_ERROR_NOT_OPENED);
    fresh_param("Hi");
    memset(mem + WORK, 0xee, 0x5000);
    CHECK(open_ime(false) == 0);
    // The work area is cleared; the panel shows the initial text with the caret behind it.
    CHECK(((uint8_t *)mem)[WORK] == 0 && ((uint8_t *)mem)[WORK + 0x4fff] == 0);
    CHECK(g_shown == 1 && g_view.max_text_length == 16 && g_view.text_len == 2 && g_view.caret == 2);
    CHECK(text_is(g_view.text, "Hi") && g_view.panel_width == 0x319 && g_view.panel_height == 0x198);

    // The Open event is delivered by the first sceImeUpdate, with the handler argument.
    CHECK(update(HANDLER) == 0);
    CHECK(g_nevents == 1 && g_events[0].id == ORBIS_IME_EVENT_OPEN && g_event_arg[0] == ARG);
    CHECK(g_events[0].param.rect.x == 100.0f && g_events[0].param.rect.y == 50.0f);
    CHECK(g_events[0].param.rect.width == 0x319 && g_events[0].param.rect.height == 0x198);
    CHECK(update(HANDLER) == 0 && g_nevents == 1);

    // Typing "Hi" -> "Hey": the common prefix "H" stays, "i" becomes "ey".
    reset_events();
    edit("Hey", 3);
    CHECK(update(HANDLER) == 0 && g_nevents == 1);
    CHECK(g_events[0].id == ORBIS_IME_EVENT_UPDATE_TEXT);
    CHECK(g_events[0].param.text.caret_index == 3 && g_events[0].param.text.area_num == 1);
    CHECK(g_events[0].param.text.text_area[0].mode == ORBIS_IME_TEXT_AREA_EDIT);
    CHECK(g_events[0].param.text.text_area[0].index == 1 && g_events[0].param.text.text_area[0].length == 1);
    CHECK(text_is(g_event_text[0], "Hey"));
    CHECK(text_is((uint16_t *)(mem + TEXT_BUF), "Hey")); // the input buffer follows

    // Deleting from the middle: "Hey" -> "Hy".
    reset_events();
    edit("Hy", 1);
    CHECK(update(HANDLER) == 0 && g_nevents == 1);
    CHECK(g_events[0].param.text.text_area[0].index == 1 && g_events[0].param.text.text_area[0].length == -1);
    CHECK(g_events[0].param.text.caret_index == 1);
    // The same text again: no event. A text over the limit is cut to maxTextLength.
    reset_events();
    edit("Hy", 2);
    edit("Hy 0123456789abcdefXYZ", 22);
    CHECK(update(HANDLER) == 0 && g_nevents == 1);
    CHECK(g_events[0].param.text.text_area[0].index == 2 && g_events[0].param.text.text_area[0].length == 14);
    CHECK(text_is((uint16_t *)(mem + TEXT_BUF), "Hy 0123456789abc"));
    edit("Hy", 2);
    CHECK(update(HANDLER) == 0 && g_nevents == 2 && g_events[1].param.text.text_area[0].length == -14);

    // Caret moves are one event per unit; a move onto the same place is none.
    reset_events();
    ps4_ime_caret_moved(g_view.serial, 0);
    ps4_ime_caret_moved(g_view.serial, 0);
    ps4_ime_caret_moved(g_view.serial, 2);
    CHECK(update(HANDLER) == 0 && g_nevents == 4);
    CHECK(g_events[0].id == ORBIS_IME_EVENT_UPDATE_CARET && g_events[0].param.caret_move == ORBIS_IME_CARET_LEFT);
    CHECK(g_events[1].param.caret_move == ORBIS_IME_CARET_LEFT);
    CHECK(g_events[2].param.caret_move == ORBIS_IME_CARET_RIGHT && g_events[3].param.caret_move == ORBIS_IME_CARET_RIGHT);

    // Enter and Close carry a snapshot of the text; events of an old panel are dropped.
    reset_events();
    ps4_ime_enter_pressed(g_view.serial);
    ps4_ime_close_pressed(g_view.serial);
    ps4_ime_enter_pressed(g_view.serial + 7);
    CHECK(update(HANDLER) == 0 && g_nevents == 2);
    CHECK(g_events[0].id == ORBIS_IME_EVENT_PRESS_ENTER && g_events[1].id == ORBIS_IME_EVENT_PRESS_CLOSE);
    CHECK(g_events[0].param.text.caret_index == 2 && g_events[0].param.text.area_num == 1);
    CHECK(g_events[0].param.text.text_area[0].index == 2 && g_events[0].param.text.text_area[0].length == 0);
    CHECK(text_is(g_event_text[0], "Hy"));

    // A handler other than the title's one: nothing is delivered, and from SDK 0x1500000 on
    // sceImeUpdate reports no open handler for it.
    reset_events();
    edit("Hyp", 3);
    CHECK(update(OTHER_HANDLER) == ORBIS_IME_ERROR_NOT_OPENED && g_nevents == 0);
    g_sdk = 0x1000000;
    CHECK(update(OTHER_HANDLER) == 0 && g_nevents == 0);
    g_sdk = 0x4500000;
    CHECK(update(HANDLER) == 0 && g_nevents == 1);

    // After sceImeClose nothing is left.
    CHECK(sceImeClose() == 0 && g_dismissed == 1);
    ps4_ime_enter_pressed(g_view.serial);
    CHECK(update(HANDLER) == ORBIS_IME_ERROR_NOT_OPENED);
    puts("PASS events");
}

static void test_set_text(void) {
    reset_events();
    g_set_text_calls = g_set_caret_calls = 0;
    uint16_t t[8] = {'a', 'b', 'c', 0};
    CHECK(sceImeSetText(g_sdk, t, 3) == ORBIS_IME_ERROR_NOT_OPENED);
    OrbisImeCaret caret = {0, 0, 0, 0};
    CHECK(sceImeSetCaret(g_sdk, &caret) == ORBIS_IME_ERROR_NOT_OPENED);
    OrbisImeTextGeometry geo = {10, 10, 5, 5};
    CHECK(sceImeSetTextGeometry(ORBIS_IME_TEXT_AREA_SELECT, &geo) == ORBIS_IME_ERROR_NOT_OPENED);

    fresh_param("xyz");
    CHECK(open_ime(false) == 0);
    CHECK(update(HANDLER) == 0);
    reset_events();
    CHECK(sceImeSetText(g_sdk, NULL, 3) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeSetText(0x1500000, t, 0) == ORBIS_IME_ERROR_INVALID_PARAM);
    uint16_t bad[4] = {'a', '\n', 0, 0};
    CHECK(sceImeSetText(g_sdk, bad, 2) == ORBIS_IME_ERROR_INVALID_TEXT);

    // The new text goes to the panel and the buffers, and the diff is reported as an edit.
    CHECK(sceImeSetText(g_sdk, t, 3) == 0);
    CHECK(g_set_text_calls == 1 && text_is(g_ui_text, "abc") && g_ui_caret == 3);
    CHECK(update(HANDLER) == 0 && g_nevents == 1);
    CHECK(g_events[0].id == ORBIS_IME_EVENT_UPDATE_TEXT);
    CHECK(g_events[0].param.text.text_area[0].index == 0 && g_events[0].param.text.text_area[0].length == 0);
    CHECK(text_is(g_event_text[0], "abc") && text_is((uint16_t *)(mem + TEXT_BUF), "abc"));
    // Only `length` units are taken, up to the first zero.
    reset_events();
    CHECK(sceImeSetText(g_sdk, t, 2) == 0 && text_is(g_ui_text, "ab"));
    CHECK(update(HANDLER) == 0 && g_nevents == 1);
    CHECK(g_events[0].param.text.text_area[0].index == 2 && g_events[0].param.text.text_area[0].length == -1);
    // An empty text from SDK 0x1560000 on.
    CHECK(sceImeSetText(g_sdk, t, 0) == 0 && g_ui_text[0] == 0);

    // The caret: checked against the text in the input buffer; no event for an API move.
    reset_events();
    CHECK(sceImeSetText(g_sdk, t, 3) == 0);
    CHECK(update(HANDLER) == 0);
    reset_events();
    caret.index = 1;
    CHECK(sceImeSetCaret(g_sdk, &caret) == 0 && g_set_caret_calls == 1 && g_ui_caret == 1);
    caret.index = 9;
    CHECK(sceImeSetCaret(g_sdk, &caret) == ORBIS_IME_ERROR_INVALID_PARAM);
    CHECK(sceImeSetCaret(g_sdk, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeSetCaret(0x1000000, NULL) == ORBIS_IME_ERROR_INVALID_PARAM);
    CHECK(update(HANDLER) == 0 && g_nevents == 0);

    // Text area geometry.
    CHECK(sceImeSetTextGeometry(ORBIS_IME_TEXT_AREA_SELECT, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeSetTextGeometry(ORBIS_IME_TEXT_AREA_SELECT, &geo) == 0);
    CHECK(sceImeSetTextGeometry(ORBIS_IME_TEXT_AREA_PREEDIT, &geo) == 0);
    CHECK(sceImeSetTextGeometry(ORBIS_IME_TEXT_AREA_EDIT, &geo) == ORBIS_IME_ERROR_INVALID_PARAM);
    geo.x = 1920.0f;
    CHECK(sceImeSetTextGeometry(ORBIS_IME_TEXT_AREA_SELECT, &geo) == ORBIS_IME_ERROR_INVALID_PARAM);
    CHECK(sceImeClose() == 0);

    // ParamInit clears the structure and marks the user invalid.
    memset(mem + PARAM, 0x55, sizeof(OrbisImeParam));
    sceImeParamInit(param());
    CHECK(param()->user_id == -1 && param()->handler == 0 && param()->maxTextLength == 0);
    puts("PASS set-text");
}

static void test_keyboard(void) {
    OrbisImeKeyboardParam kp;
    memset(&kp, 0, sizeof(kp));
    OrbisImeKeyboardResourceIdArray ids;
    CHECK(sceImeKeyboardClose(1) == ORBIS_IME_ERROR_NOT_OPENED);
    CHECK(sceImeKeyboardGetResourceId(1, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeKeyboardGetResourceId(-1, &ids) == ORBIS_IME_ERROR_INVALID_USER_ID);
    memset(&ids, 0x77, sizeof(ids));
    CHECK(sceImeKeyboardGetResourceId(1, &ids) == ORBIS_IME_ERROR_NOT_OPENED);
    CHECK(ids.user_id == 1 && ids.resource_id[0] == 0 && ids.resource_id[4] == 0);

    CHECK(sceImeKeyboardOpen(1, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeKeyboardOpen(1, &kp) == ORBIS_IME_ERROR_INVALID_HANDLER);
    kp.handler = HANDLER;
    kp.option = 0x40;
    CHECK(sceImeKeyboardOpen(1, &kp) == ORBIS_IME_ERROR_INVALID_OPTION);
    kp.option = 0x3f;
    CHECK(sceImeKeyboardOpen(-1, &kp) == ORBIS_IME_ERROR_INVALID_USER_ID);
    kp.reserved1[2] = 1;
    CHECK(sceImeKeyboardOpen(1, &kp) == ORBIS_IME_ERROR_INVALID_RESERVED);
    kp.reserved1[2] = 0;
    kp.reserved2[7] = 1;
    CHECK(sceImeKeyboardOpen(1, &kp) == ORBIS_IME_ERROR_INVALID_RESERVED);
    kp.reserved2[7] = 0;
    CHECK(sceImeKeyboardOpen(1, &kp) == 0);
    CHECK(sceImeKeyboardOpen(1, &kp) == ORBIS_IME_ERROR_BUSY);

    // No external keyboard is connected.
    CHECK(sceImeKeyboardGetResourceId(1, &ids) == ORBIS_IME_ERROR_CONNECTION_FAILED);
    // sceImeUpdate with only a keyboard open succeeds and delivers nothing.
    reset_events();
    CHECK(update(HANDLER) == 0 && g_nevents == 0);
    // With an IME open as well, another handler counts as the keyboard's.
    fresh_param("");
    CHECK(open_ime(false) == 0);
    CHECK(update(OTHER_HANDLER) == 0 && g_nevents == 0);
    CHECK(sceImeClose() == 0);
    CHECK(sceImeKeyboardClose(-1) == ORBIS_IME_ERROR_INVALID_USER_ID);
    CHECK(sceImeKeyboardClose(1) == 0);
    CHECK(sceImeKeyboardClose(1) == ORBIS_IME_ERROR_NOT_OPENED);
    CHECK(update(HANDLER) == ORBIS_IME_ERROR_NOT_OPENED);
    puts("PASS keyboard");
}

static void test_shims(void) {
    // The guest ABI: sceImeOpen through its shim, GetInfo clearing the structure.
    fresh_param("q");
    uint64_t rsp = STACK_TOP - 8;
    ctx.rsp = rsp;
    ctx.rdi = PARAM;
    ctx.rsi = 0;
    shim_sceImeOpen(&ctx);
    CHECK((int32_t)ctx.rax == 0 && ctx.rsp == rsp + 8);
    ctx.rsp = rsp;
    ctx.rdi = HANDLER;
    shim_sceImeUpdate(&ctx);
    CHECK((int32_t)ctx.rax == 0 && g_nevents >= 1);
    ctx.rsp = rsp;
    shim_sceImeClose(&ctx);
    CHECK((int32_t)ctx.rax == 0);
    OrbisImeKeyboardInfo *info = (OrbisImeKeyboardInfo *)(mem + 0x3000);
    memset(info, 0x66, sizeof(*info));
    ctx.rsp = rsp;
    ctx.rdi = 5;
    ctx.rsi = 0x3000;
    shim_sceImeKeyboardGetInfo(&ctx);
    CHECK(ctx.rax == 0 && info->user_id == 0 && info->type == 0 && info->status == 0);
    puts("PASS shims");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(mem != MAP_FAILED);
    ctx.mem_base = mem;
    ctx.mem_size = MEM_SIZE;
    ctx.rsp = STACK_TOP;
    recomp_dispatch_set(HANDLER, record);
    recomp_dispatch_set(OTHER_HANDLER, other_handler);
    if (strcmp(argv[1], "panel-size") == 0) test_panel_size();
    else if (strcmp(argv[1], "open-errors") == 0) test_open_errors();
    else if (strcmp(argv[1], "events") == 0) test_events();
    else if (strcmp(argv[1], "set-text") == 0) test_set_text();
    else if (strcmp(argv[1], "keyboard") == 0) test_keyboard();
    else if (strcmp(argv[1], "shims") == 0) test_shims();
    else return 2;
    return 0;
}
