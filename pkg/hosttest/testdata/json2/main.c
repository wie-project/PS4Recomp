// SPDX-License-Identifier: GPL-2.0-or-later

// libSceJson2 as guest code uses it: objects of the sizes titles reserve, a guest MemAllocator,
// references into guest memory, and no allocation left behind.
#include "ps4_json2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE];

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

#define J(name) shim__ZN3sce4Json##name
#define JK(name) shim__ZNK3sce4Json##name

#define MEM_SIZE 0x400000ull
#define STACK_TOP 0x20000ull
#define ALLOCATOR 0x1000ull
#define VTABLE 0x1040ull
#define PARAM 0x1100ull
#define TEXT 0x30000ull
#define USER_DATA 0x77ull
#define FN_ALLOC 0x500000ull
#define FN_FREE 0x500010ull
#define FN_NOTIFY 0x500020ull
#define FN_NULL_ACCESS 0x500030ull

static GuestContext guest;
static GuestContext *const ctx = &guest;
static uint64_t heap = 0x40000;
static int live, notified;
static bool no_memory;

static void guest_alloc(GuestContext *c) {
    CHECK(c->rdi == ALLOCATOR && c->rdx == USER_DATA);
    c->rax = no_memory ? 0 : heap;
    if (!no_memory) {
        memset(c->mem_base + heap, 0xcc, c->rsi);
        heap += (c->rsi + 15) & ~15ull;
        CHECK(heap < MEM_SIZE);
        live++;
    }
    c->rsp += 8;
}

static void guest_free(GuestContext *c) {
    CHECK(c->rdi == ALLOCATOR && c->rsi && c->rdx == USER_DATA);
    live--;
    c->rsp += 8;
}

static void guest_notify(GuestContext *c) {
    CHECK((uint32_t)c->rsi == 0x80920101u && c->rcx == USER_DATA);
    notified++;
    c->rsp += 8;
}

static uint64_t call(void (*shim)(GuestContext *), uint64_t a0, uint64_t a1, uint64_t a2) {
    const uint64_t rsp = ctx->rsp;
    ctx->rsp -= 8;
    ctx->rdi = a0, ctx->rsi = a1, ctx->rdx = a2;
    shim(ctx);
    CHECK(ctx->rsp == rsp);
    return ctx->rax;
}

static uint64_t text(const char *s) {
    strcpy((char *)&MEM_U8(TEXT), s);
    return TEXT;
}

static void string(uint64_t at, const char *s) { call(J(6StringC1EPKc), at, text(s), 0); }

static const char *c_str(uint64_t s) { return (const char *)&MEM_U8(call(JK(6String5c_strEv), s, 0, 0)); }

static uint32_t parse(uint64_t v, const char *s) {
    return (uint32_t)call(J(6Parser5parseERNS0_5ValueEPKcm), v, text(s), strlen(s));
}

static uint32_t type_of(uint64_t v) { return (uint32_t)call(JK(5Value7getTypeEv), v, 0, 0); }

static void setup(void) {
    ctx->mem_base = calloc(1, MEM_SIZE);
    ctx->mem_size = MEM_SIZE;
    ctx->rsp = STACK_TOP;
    recomp_dispatch_set(FN_ALLOC, guest_alloc);
    recomp_dispatch_set(FN_FREE, guest_free);
    recomp_dispatch_set(FN_NOTIFY, guest_notify);
    MEM_U64(ALLOCATOR) = VTABLE;
    MEM_U64(VTABLE + 0x10) = FN_ALLOC;
    MEM_U64(VTABLE + 0x18) = FN_FREE;
    MEM_U64(VTABLE + 0x20) = FN_NOTIFY;
    MEM_U64(PARAM) = ALLOCATOR;
    MEM_U64(PARAM + 8) = USER_DATA;
    MEM_U64(PARAM + 16) = 512;
    CHECK(call(J(6Parser5parseERNS0_5ValueEPKcm), 0x2000, text("1"), 1) != 0);
    CHECK(call(J(11Initializer10initializeEPKNS0_13InitParameterE), 0x1180, PARAM, 0) == 0);
}

static void teardown(void) {
    call(J(11Initializer9terminateEv), 0x1180, 0, 0);
    CHECK(live == 0);
}

#define V 0x2000ull
#define W 0x2040ull
#define STR 0x2080ull
#define IT 0x20c0ull
#define END 0x2100ull
#define LIST 0x2140ull

// Walks a parsed document the way Wipeout Omega Collection does.
static void case_read(void) {
    call(J(5ValueC1Ev), V, 0, 0);
    MEM_U64(V + 32) = 0x1122334455667788ull; // what follows a 32-byte Value
    CHECK(parse(V, " {\"code\": 401, \"big\": 18446744073709551615, \"neg\": -7, \"r\": 2.5e1,"
                   "\"t\": true, \"s\": \"a\\n\\u00e9\\ud83d\\ude00\", \"list\": [null, {\"k\": \"v\"}]} ") == 0);
    CHECK(type_of(V) == 7);
    const uint64_t object = call(JK(5Value9getObjectEv), V, 0, 0);
    static const struct { const char *key; uint32_t type; } keys[] = {
        {"code", 2}, {"big", 3}, {"neg", 2}, {"r", 4}, {"t", 1}, {"s", 5}, {"list", 6}};
    uint64_t value[7];
    for (int i = 0; i < 7; i++) {
        string(STR, keys[i].key);
        MEM_U64(IT + 8) = 0x55;
        CHECK(call(JK(6Object4findERKNS0_6StringE), IT, object, STR) == IT);
        call(J(6StringD1Ev), STR, 0, 0);
        CHECK(MEM_U64(IT + 8) == 0x55);
        call(JK(6Object3endEv), END, object, 0);
        CHECK(call(JK(6Object8iteratorneERKS2_), IT, END, 0) == 1);
        value[i] = call(JK(6Object8iteratorptEv), IT, 0, 0) + 0x10;
        CHECK(type_of(value[i]) == keys[i].type);
    }
    CHECK(MEM_U64(call(JK(5Value10getIntegerEv), value[0], 0, 0)) == 401);
    CHECK(MEM_U64(call(JK(5Value11getUIntegerEv), value[1], 0, 0)) == UINT64_MAX);
    CHECK(MEM_U64(call(JK(5Value10getIntegerEv), value[2], 0, 0)) == (uint64_t)-7);
    CHECK(*(double *)&MEM_U64(call(JK(5Value7getRealEv), value[3], 0, 0)) == 25.0);
    CHECK(MEM_U8(call(JK(5Value10getBooleanEv), value[4], 0, 0)) == 1);
    CHECK(strcmp(c_str(call(JK(5Value9getStringEv), value[5], 0, 0)), "a\n\xc3\xa9\xf0\x9f\x98\x80") == 0);

    call(J(5ArrayC1ERKS1_), LIST, call(JK(5Value8getArrayEv), value[6], 0, 0), 0);
    CHECK(call(JK(5Array4sizeEv), LIST, 0, 0) == 2);
    call(JK(5Array5beginEv), IT, LIST, 0);
    call(JK(5Array3endEv), END, LIST, 0);
    CHECK(type_of(call(JK(5Array8iteratorptEv), IT, 0, 0)) == 0);
    call(J(5Array8iteratorppEv), IT, 0, 0);
    CHECK(call(JK(5Array8iteratorneERKS2_), IT, END, 0) == 1);
    string(STR, "k");
    const uint64_t v = call(JK(5Value8getValueERKNS0_6StringE), call(JK(5Array8iteratorptEv), IT, 0, 0), STR, 0);
    CHECK(strcmp(c_str(call(JK(5Value9getStringEv), v, 0, 0)), "v") == 0);
    call(J(6StringD1Ev), STR, 0, 0);
    call(J(5Array8iteratorppEv), IT, 0, 0);
    CHECK(call(JK(5Array8iteratorneERKS2_), IT, END, 0) == 0);
    call(J(5ArrayD1Ev), LIST, 0, 0);

    // A missing key: the title reads the type of *end() before it compares.
    string(STR, "none");
    call(JK(6Object4findERKNS0_6StringE), IT, object, STR);
    call(J(6StringD1Ev), STR, 0, 0);
    call(JK(6Object3endEv), END, object, 0);
    CHECK(call(JK(6Object8iteratoreqERKS2_), IT, END, 0) == 1);
    CHECK(type_of(call(JK(6Object8iteratorptEv), IT, 0, 0) + 0x10) == 0);
    CHECK(MEM_U64(call(JK(5Value10getIntegerEv), value[5], 0, 0)) == 0);
    CHECK(c_str(call(JK(5Value9getStringEv), value[0], 0, 0))[0] == 0);

    CHECK(MEM_U64(V + 32) == 0x1122334455667788ull);
    call(J(5ValueD1Ev), V, 0, 0);
}

static void case_write(void) {
    MEM_U64(LIST + 8) = 0x55; // what follows a one-pointer Object
    call(J(6ObjectC1Ev), LIST, 0, 0);
    string(STR, "n\"\x01");
    call(J(5ValueC1Em), W, 5, 0);
    call(J(5ValueaSERKS1_), call(J(6ObjectixERKNS0_6StringE), LIST, STR, 0), W, 0);
    call(J(5ValueC1El), W, (uint64_t)-5, 0);
    call(J(5ValueaSERKS1_), call(J(6ObjectixERKNS0_6StringE), LIST, STR, 0), W, 0); // same key again
    call(J(6StringD1Ev), STR, 0, 0);
    string(STR, "s");
    call(J(5ValueC1ERKNS0_6StringE), W, STR, 0);
    call(J(5ValueaSERKS1_), call(J(6ObjectixERKNS0_6StringE), LIST, STR, 0), W, 0);
    call(J(5ValueD1Ev), W, 0, 0);
    call(J(5ValueC1Ev), V, 0, 0);
    call(J(5Value3setERKNS0_6ObjectE), V, LIST, 0);
    CHECK(MEM_U64(LIST + 8) == 0x55);
    call(J(6ObjectD1Ev), LIST, 0, 0); // V keeps a copy

    // [V, 2.0, 0.1], then V becomes its own first element.
    call(J(5ArrayC1Ev), LIST, 0, 0);
    call(J(5Array9push_backERKNS0_5ValueE), LIST, V, 0);
    ctx->xmm[0].f64[0] = 2.0;
    call(J(5ValueC1Ed), W, 0, 0);
    call(J(5Array9push_backERKNS0_5ValueE), LIST, W, 0);
    ctx->xmm[0].f64[0] = 0.1;
    call(J(5ValueC1Ed), W, 0, 0);
    call(J(5Array9push_backERKNS0_5ValueE), LIST, W, 0);
    call(J(5ValueD1Ev), V, 0, 0);
    call(J(5ValueC1ERKNS0_5ArrayE), V, LIST, 0);
    call(J(5ArrayD1Ev), LIST, 0, 0);
    CHECK(call(J(5Value9serializeERNS0_6StringE), V, STR, 0) == 0);
    const char *const want = "[{\"n\\\"\\u0001\":-5,\"s\":\"s\"},2.0,0.1]";
    CHECK(strcmp(c_str(STR), want) == 0);
    CHECK(call(JK(6String4sizeEv), STR, 0, 0) == strlen(want));
    call(J(5ValueaSERKS1_), V, call(JK(5ValueixEm), V, 0, 0), 0);
    CHECK(call(J(5Value9serializeERNS0_6StringE), V, STR, 0) == 0);
    CHECK(strcmp(c_str(STR), "{\"n\\\"\\u0001\":-5,\"s\":\"s\"}") == 0);
    call(J(5Value5clearEv), V, 0, 0);
    CHECK(type_of(V) == 0);
    call(J(5ValueD1Ev), V, 0, 0);
    call(J(6StringD1Ev), STR, 0, 0);
}

static void case_invalid(void) {
    static const char *const bad[] = {"", "{", "[1,]", "{\"a\" 1}", "{\"a\":1,}", "01", "-", "1.", "1e", "\"a",
                                      "\"\\x\"", "\"\\ud800\"", "\"\n\"", "tru", "[1] x", "{1:2}"};
    call(J(5ValueC1Ev), V, 0, 0);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(parse(V, bad[i]) != 0);
        CHECK(type_of(V) == 0);
    }
    char deep[4096];
    memset(deep, '[', sizeof(deep) - 1);
    deep[sizeof(deep) - 1] = 0;
    CHECK(parse(V, deep) != 0);
    no_memory = true;
    CHECK(parse(V, "[\"text\"]") != 0 && notified > 0);
    no_memory = false;
    call(J(5ValueD1Ev), V, 0, 0);
}

static uint64_t null_access_for;

static void null_access(GuestContext *c) {
    CHECK(c->rdx == 0x99 && c->rsi != 0);
    null_access_for = c->rsi;
    c->rax = W;
    c->rsp += 8;
}

static void case_null_access(void) {
    recomp_dispatch_set(FN_NULL_ACCESS, null_access);
    call(J(5ValueC1Ev), V, 0, 0);
    call(J(5ValueC1El), W, 12, 0);
    CHECK(call(J(5Value21setNullAccessCallBackEPFRKS1_NS0_9ValueTypeEPS2_PvES6_), V, FN_NULL_ACCESS, 0x99) == 0);
    CHECK(parse(V, "[{\"a\": \"x\"}]") == 0);
    const uint64_t first = call(JK(5ValueixEm), V, 0, 0);
    CHECK(call(JK(5ValueixEPKc), first, text("b"), 0) == W); // the callback of the root
    CHECK(null_access_for == first);
    const uint64_t a = call(JK(5ValueixEPKc), first, text("a"), 0);
    CHECK(MEM_U64(call(JK(5Value10getIntegerEv), a, 0, 0)) == 12);
    call(J(5ValueD1Ev), V, 0, 0);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    setup();
    if (strcmp(argv[1], "read") == 0) {
        case_read();
    } else if (strcmp(argv[1], "write") == 0) {
        case_write();
    } else if (strcmp(argv[1], "invalid") == 0) {
        case_invalid();
    } else if (strcmp(argv[1], "null-access") == 0) {
        case_null_access();
    } else {
        return 2;
    }
    teardown();
    printf("PASS %s\n", argv[1]);
    return 0;
}
