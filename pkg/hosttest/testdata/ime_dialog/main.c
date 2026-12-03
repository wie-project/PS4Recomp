// SPDX-License-Identifier: GPL-2.0-or-later

// libSceImeDialog against shadPS4's ime_dialog.cpp / ImeDialogState: the Init parameter checks,
// the panel size and position queries, the status / result state machine (Running, Finished, the
// commit of the text or the restore of the original), Abort, ForceClose, Term, the text filter
// (a guest function in the dispatch table) and the headless answer. The AppKit panel is replaced
// by recording hooks.
#include "ps4_ime_dialog.h"
#include "ps4_ime_dialog_ui.h"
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
#define BUF 0x2000ull
#define TITLE 0x3000ull
#define HOLDER 0x3100ull
#define FILTER 0x400000ull

recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE];

static uint32_t g_sdk = 0x4500000;
uint32_t ps4_compiled_sdk_version(const GuestContext *ctx) {
    (void)ctx;
    return g_sdk;
}

static uint8_t *mem;
static GuestContext ctx;

// ---- Panel hooks

static bool g_ui_available = true;
static ImeDialogView g_view;
static uint16_t g_view_text[2049], g_view_title[64], g_view_holder[64];
static int g_shown, g_dismissed, g_set_text_calls;
static uint16_t g_ui_text[2049];

bool ps4_ime_dialog_ui_show(const ImeDialogView *view) {
    if (!g_ui_available) return false;
    g_shown++;
    g_view = *view;
    memcpy(g_view_text, view->text, view->text_len * 2);
    g_view_text[view->text_len] = 0;
    g_view.text = g_view_text;
    memcpy(g_view_title, view->title ? view->title : g_view_title, view->title_len * 2);
    g_view_title[view->title_len] = 0;
    memcpy(g_view_holder, view->placeholder ? view->placeholder : g_view_holder, view->placeholder_len * 2);
    g_view_holder[view->placeholder_len] = 0;
    return true;
}

void ps4_ime_dialog_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    CHECK(serial == g_view.serial);
    (void)caret;
    g_set_text_calls++;
    memcpy(g_ui_text, text, len * 2);
    g_ui_text[len] = 0;
}

void ps4_ime_dialog_ui_dismiss(void) {
    g_dismissed++;
}

// ---- Guest text filter: upper-cases the text and turns '!' into "\r\n".

static int g_filter_calls;
static void guest_filter(GuestContext *c) {
    uint16_t *out = (uint16_t *)(mem + c->rdi);
    uint32_t *out_len = (uint32_t *)(mem + c->rsi);
    const uint16_t *src = (const uint16_t *)(mem + c->rdx);
    const uint32_t src_len = (uint32_t)c->rcx;
    CHECK(*out_len == 2048);
    uint32_t n = 0;
    for (uint32_t i = 0; i < src_len; i++) {
        if (src[i] == '!') {
            out[n++] = '\r';
            out[n++] = '\n';
        } else {
            out[n++] = src[i] >= 'a' && src[i] <= 'z' ? (uint16_t)(src[i] - 32) : src[i];
        }
    }
    *out_len = n;
    g_filter_calls++;
    c->rax = 0;
    c->rsp += 8; // RET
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

static OrbisImeDialogParam *param(void) {
    return (OrbisImeDialogParam *)(mem + PARAM);
}

static OrbisImeParamExtended *ext(void) {
    return (OrbisImeParamExtended *)(mem + EXT);
}

static void fresh_param(const char *initial) {
    memset(mem + PARAM, 0, sizeof(OrbisImeDialogParam));
    memset(mem + EXT, 0, sizeof(OrbisImeParamExtended));
    memset(mem + BUF, 0, 0x2000);
    w16(BUF, initial);
    w16(TITLE, "Name");
    w16(HOLDER, "Enter name");
    OrbisImeDialogParam *p = param();
    p->user_id = 1;
    p->max_text_length = 8;
    p->input_text_buffer = BUF;
    p->posx = 100.0f;
    p->posy = 50.0f;
    p->title = TITLE;
    p->placeholder = HOLDER;
}

static int32_t init(void) {
    return sceImeDialogInit(&ctx, param(), NULL);
}

static void edit(const char *s) {
    uint16_t buf[64];
    uint32_t n = 0;
    while (s[n]) buf[n] = (uint8_t)s[n], n++;
    ps4_ime_dialog_text_edited(g_view.serial, buf, n, n);
}

static void end_dialog(void) {
    sceImeDialogForceClose();
}

// ---- Cases

static void test_panel_size(void) {
    OrbisImeDialogParam p;
    memset(&p, 0, sizeof(p));
    uint32_t w, h;
    CHECK(sceImeDialogGetPanelSize(g_sdk, NULL, &w, &h) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    p.type = 5;
    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == ORBIS_IME_ERROR_INVALID_TYPE);
    p.type = 0;
    p.option = 0x80000000u;
    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == ORBIS_IME_ERROR_INVALID_OPTION);
    p.option = 0;
    p.supported_languages = 1ull << 40;
    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES);
    p.supported_languages = 0;

    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x319 && h == 0x210);
    p.option = ORBIS_IME_OPTION_MULTILINE;
    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x319 && h == 0x274);
    p.type = ORBIS_IME_TYPE_NUMBER;
    p.option = 0;
    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x172 && h == 0x20a);
    CHECK(sceImeDialogGetPanelSize(0x1800000, &p, &w, &h) == 0 && h == 0x209);
    CHECK(sceImeDialogGetPanelSize(0x1000000, &p, &w, &h) == 0 && h == 0x1d6);
    p.type = ORBIS_IME_TYPE_BASIC_LATIN;
    CHECK(sceImeDialogGetPanelSize(0x1000000, &p, &w, &h) == 0 && w == 0x319 && h == 0x1dc);
    p.option = ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES;
    CHECK(sceImeDialogGetPanelSize(g_sdk, &p, &w, &h) == 0 && w == 0x319 * 2 && h == 0x210 * 2);

    // Extended: accessibility panel, hidden key panel with an external keyboard, no extension.
    OrbisImeParamExtended e;
    memset(&e, 0, sizeof(e));
    p.type = 0;
    p.option = 0;
    CHECK(sceImeDialogGetPanelSizeExtended(g_sdk, &p, NULL, &w, &h) == 0 && w == 0x319 && h == 0x210);
    e.option = 0x1000 | 0x2000;
    g_sdk = 0x6000000;
    CHECK(sceImeDialogGetPanelSizeExtended(g_sdk, &p, &e, &w, &h) == 0 && w == 0x780 && h == 0x438);
    e.option = 0x400;
    p.option = 16; // EXT_KEYBOARD
    CHECK(sceImeDialogGetPanelSizeExtended(g_sdk, &p, &e, &w, &h) == 0 && w == 0x319 && h == 0xa8);
    p.type = ORBIS_IME_TYPE_BASIC_LATIN;
    CHECK(sceImeDialogGetPanelSizeExtended(g_sdk, &p, &e, &w, &h) == 0 && h == 0x67);
    p.type = ORBIS_IME_TYPE_NUMBER;
    CHECK(sceImeDialogGetPanelSizeExtended(g_sdk, &p, &e, &w, &h) == 0 && w == 0x172 && h == 0x66);
    e.option = 0x8000; // not an option
    CHECK(sceImeDialogGetPanelSizeExtended(g_sdk, &p, &e, &w, &h) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    g_sdk = 0x4500000;
    puts("PASS panel-size");
}

static void test_init_errors(void) {
    fresh_param("");
    CHECK(sceImeDialogInit(&ctx, NULL, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    OrbisImeDialogParam *p;
#define EXPECT(mut, err)                      \
    do {                                      \
        fresh_param("");                      \
        p = param();                          \
        mut;                                  \
        CHECK(init() == (err));               \
    } while (0)
    EXPECT(p->type = 5, ORBIS_IME_ERROR_INVALID_TYPE);
    EXPECT(p->option = 0x80000000u, ORBIS_IME_ERROR_INVALID_OPTION);
    EXPECT(p->supported_languages = 1ull << 40, ORBIS_IME_ERROR_INVALID_SUPPORTED_LANGUAGES);
    EXPECT(p->posx = 1920.0f, ORBIS_IME_ERROR_INVALID_POSX);
    EXPECT(p->posy = -1.0f, ORBIS_IME_ERROR_INVALID_POSY);
    EXPECT(p->horizontal_alignment = 3, ORBIS_IME_ERROR_INVALID_HORIZONTALIGNMENT);
    EXPECT(p->vertical_alignment = 3, ORBIS_IME_ERROR_INVALID_VERTICALALIGNMENT);
    EXPECT(p->option = ORBIS_IME_OPTION_MULTILINE | ORBIS_IME_OPTION_PASSWORD, ORBIS_IME_ERROR_INVALID_PARAM);
    EXPECT(p->option = ORBIS_IME_OPTION_PASSWORD, ORBIS_IME_ERROR_INVALID_PARAM); // type Default
    EXPECT(p->user_id = -1, ORBIS_IME_ERROR_INVALID_USER_ID);
    EXPECT(p->reserved[1] = 1, ORBIS_IME_ERROR_INVALID_RESERVED);
    EXPECT(p->input_text_buffer = 0, ORBIS_IME_ERROR_INVALID_INPUT_TEXT_BUFFER);
    EXPECT(p->max_text_length = 0, ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH);
    EXPECT(p->max_text_length = 2049, ORBIS_IME_ERROR_INVALID_MAX_TEXT_LENGTH);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_NONE); // a failed Init leaves nothing

    fresh_param("");
    ext()->priority = 4;
    CHECK(sceImeDialogInit(&ctx, param(), ext()) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    ext()->disable_device = 8;
    CHECK(sceImeDialogInit(&ctx, param(), ext()) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    fresh_param("");
    ext()->ext_keyboard_mode = 4;
    CHECK(sceImeDialogInit(&ctx, param(), ext()) == ORBIS_IME_ERROR_INVALID_EXTENDED);
    g_sdk = 0x1000000; // before SDK 1.5 the user id may be 0xfe / 0xff, but not -1 for the public Init
    fresh_param("");
    param()->user_id = 0xff;
    CHECK(init() == 0);
    end_dialog();
    g_sdk = 0x4500000;

    fresh_param("");
    CHECK(init() == 0);
    CHECK(init() == ORBIS_IME_ERROR_BUSY);
    end_dialog();
    puts("PASS init-errors");
}

static void test_flow(void) {
    g_shown = g_dismissed = 0;
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_NONE);
    OrbisImeDialogResult res;
    memset(&res, 0, sizeof(res));
    CHECK(sceImeDialogGetResult(&ctx, &res) == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);
    CHECK(sceImeDialogAbort(&ctx) == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);
    CHECK(sceImeDialogTerm(&ctx) == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);
    CHECK(sceImeDialogForceClose() == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);

    // OK: the edited text goes to the title's buffer at Finish.
    fresh_param("Bob");
    CHECK(init() == 0);
    CHECK(g_shown == 1 && g_view.max_text_length == 8 && g_view.text_len == 3 && g_view.caret == 3);
    CHECK(text_is(g_view_title, "Name") && text_is(g_view_holder, "Enter name") && text_is(g_view_text, "Bob"));
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_RUNNING);
    CHECK(sceImeDialogGetResult(&ctx, &res) == ORBIS_IME_ERROR_DIALOG_NOT_FINISHED);
    CHECK(sceImeDialogTerm(&ctx) == ORBIS_IME_ERROR_DIALOG_NOT_FINISHED);
    edit("Alexander the Great"); // cut to max_text_length
    CHECK(text_is((uint16_t *)(mem + BUF), "Bob")); // the buffer changes at Finish only
    ps4_ime_dialog_finish(g_view.serial + 3, true);  // another dialog: ignored
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_RUNNING);
    ps4_ime_dialog_finish(g_view.serial, true);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_FINISHED);
    CHECK(text_is((uint16_t *)(mem + BUF), "Alexande"));
    res.reserved[2] = 1;
    CHECK(sceImeDialogGetResult(&ctx, &res) == ORBIS_IME_ERROR_INVALID_RESERVED);
    res.reserved[2] = 0;
    CHECK(sceImeDialogGetResult(&ctx, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeDialogGetResult(&ctx, &res) == 0 && res.endstatus == ORBIS_IME_DIALOG_END_STATUS_OK);
    CHECK(sceImeDialogAbort(&ctx) == ORBIS_IME_ERROR_DIALOG_NOT_RUNNING);
    CHECK(sceImeDialogTerm(&ctx) == 0 && g_dismissed >= 1);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_NONE);

    // Cancel restores the original text.
    fresh_param("Bob");
    CHECK(init() == 0);
    edit("Zed");
    ps4_ime_dialog_finish(g_view.serial, false);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_FINISHED);
    CHECK(sceImeDialogGetResult(&ctx, &res) == 0 && res.endstatus == ORBIS_IME_DIALOG_END_STATUS_USER_CANCELED);
    CHECK(text_is((uint16_t *)(mem + BUF), "Bob"));
    CHECK(sceImeDialogTerm(&ctx) == 0);

    // Abort ends a running dialog with the original text.
    fresh_param("Bob");
    CHECK(init() == 0);
    edit("Zed");
    CHECK(sceImeDialogAbort(&ctx) == 0);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_FINISHED);
    CHECK(sceImeDialogGetResult(&ctx, &res) == 0 && res.endstatus == ORBIS_IME_DIALOG_END_STATUS_ABORTED);
    CHECK(text_is((uint16_t *)(mem + BUF), "Bob"));
    CHECK(sceImeDialogTerm(&ctx) == 0);

    // ForceClose works in any state and reports the disconnect.
    fresh_param("");
    CHECK(init() == 0);
    CHECK(sceImeDialogForceClose() == 0);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_NONE);
    puts("PASS flow");
}

static void test_filter(void) {
    g_filter_calls = 0;
    g_set_text_calls = 0;
    fresh_param("");
    param()->filter = FILTER;
    param()->option = ORBIS_IME_OPTION_MULTILINE;
    param()->max_text_length = 16;
    CHECK(init() == 0);
    // GetStatus runs the filter once per edit.
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_RUNNING && g_filter_calls == 0);
    edit("hi!yo");
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_RUNNING && g_filter_calls == 1);
    CHECK(g_set_text_calls == 1 && text_is(g_ui_text, "HI\nYO")); // \r\n became \n
    CHECK(text_is((uint16_t *)(mem + BUF), "HI\nYO"));
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_RUNNING && g_filter_calls == 1);
    // A text edited right before the end is filtered when the result is committed.
    edit("ab");
    ps4_ime_dialog_finish(g_view.serial, true);
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_FINISHED && g_filter_calls == 2);
    CHECK(text_is((uint16_t *)(mem + BUF), "AB"));
    CHECK(sceImeDialogTerm(&ctx) == 0);
    puts("PASS filter");
}

static void test_position(void) {
    OrbisImePositionAndForm pf;
    CHECK(sceImeDialogGetPanelPositionAndForm(g_sdk, &pf) == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);
    CHECK(sceImeDialogSetPanelPosition(1, 1) == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);
    uint32_t star = 7;
    CHECK(sceImeDialogGetCurrentStarState(&star) == ORBIS_IME_ERROR_DIALOG_NOT_IN_USE);

    fresh_param("");
    param()->horizontal_alignment = 1;
    CHECK(init() == 0);
    CHECK(sceImeDialogGetPanelPositionAndForm(g_sdk, NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    CHECK(sceImeDialogGetPanelPositionAndForm(g_sdk, &pf) == 0);
    // The position is kept in 4K coordinates and reported back in the title's.
    CHECK(pf.type == 2 && pf.posx == 100.0f && pf.posy == 50.0f && pf.horizontal_alignment == 1);
    CHECK(pf.width == 0x319 && pf.height == 0x210);
    CHECK(sceImeDialogSetPanelPosition(5, 5) == ORBIS_IME_ERROR_IME_SUSPENDING); // while it runs
    CHECK(sceImeDialogGetCurrentStarState(&star) == ORBIS_IME_ERROR_IME_SUSPENDING);
    CHECK(sceImeDialogGetCurrentStarState(NULL) == ORBIS_IME_ERROR_INVALID_ADDRESS);
    end_dialog();

    // The 2K option keeps the coordinates as given.
    fresh_param("");
    param()->option = ORBIS_IME_OPTION_USE_OVER_2K_COORDINATES;
    param()->posx = 3000.0f;
    CHECK(init() == 0);
    CHECK(sceImeDialogGetPanelPositionAndForm(g_sdk, &pf) == 0 && pf.posx == 3000.0f);
    CHECK(pf.width == 0x319 * 2 && pf.height == 0x210 * 2);
    end_dialog();
    puts("PASS position");
}

static void test_headless(void) {
    g_ui_available = false;
    fresh_param("Bob");
    CHECK(init() == 0);
    // No window: the dialog is accepted as it is.
    OrbisImeDialogResult res;
    memset(&res, 0, sizeof(res));
    CHECK(sceImeDialogGetStatus(&ctx) == ORBIS_IME_DIALOG_STATUS_FINISHED);
    CHECK(sceImeDialogGetResult(&ctx, &res) == 0 && res.endstatus == ORBIS_IME_DIALOG_END_STATUS_OK);
    CHECK(text_is((uint16_t *)(mem + BUF), "Bob"));
    CHECK(sceImeDialogTerm(&ctx) == 0);
    g_ui_available = true;
    puts("PASS headless");
}

static void test_shims(void) {
    const uint64_t rsp = STACK_TOP - 8;
    fresh_param("x");
    ctx.rsp = rsp, ctx.rdi = PARAM, ctx.rsi = 0;
    shim_sceImeDialogInit(&ctx);
    CHECK((int32_t)ctx.rax == 0 && ctx.rsp == rsp + 8);
    ctx.rsp = rsp;
    shim_sceImeDialogGetStatus(&ctx);
    CHECK(ctx.rax == ORBIS_IME_DIALOG_STATUS_RUNNING);
    ctx.rsp = rsp, ctx.rdi = 0x4000;
    shim_sceImeDialogGetCurrentStarState(&ctx);
    CHECK((int32_t)ctx.rax == ORBIS_IME_ERROR_IME_SUSPENDING);
    ctx.rsp = rsp;
    shim_sceImeDialogForTestFunction(&ctx);
    CHECK((int32_t)ctx.rax == ORBIS_IME_ERROR_INTERNAL);
    ctx.rsp = rsp;
    shim_sceImeDialogForceClose(&ctx);
    CHECK((int32_t)ctx.rax == 0);
    // InitInternal accepts the internal types 0x100 / 0x101 and reports a bad user id as
    // CONNECTION_FAILED; Internal2 gives the user id error itself.
    fresh_param("");
    param()->type = 0x100;
    ctx.rsp = rsp, ctx.rdi = PARAM, ctx.rsi = 0;
    shim_sceImeDialogInitInternal(&ctx);
    CHECK((int32_t)ctx.rax == 0);
    end_dialog();
    puts("PASS shims");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(mem != MAP_FAILED);
    ctx.mem_base = mem;
    ctx.mem_size = MEM_SIZE;
    ctx.rsp = STACK_TOP;
    recomp_dispatch_set(FILTER, guest_filter);
    if (strcmp(argv[1], "panel-size") == 0) test_panel_size();
    else if (strcmp(argv[1], "init-errors") == 0) test_init_errors();
    else if (strcmp(argv[1], "flow") == 0) test_flow();
    else if (strcmp(argv[1], "filter") == 0) test_filter();
    else if (strcmp(argv[1], "position") == 0) test_position();
    else if (strcmp(argv[1], "headless") == 0) test_headless();
    else if (strcmp(argv[1], "shims") == 0) test_shims();
    else return 2;
    return 0;
}
