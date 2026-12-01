// libSceJson2 (sce::Json).
//
// A game allocates these objects itself, so their sizes are ABI: String, Array, Object and both
// iterators are one pointer, Value is 32 bytes, and the Value of an Object::Pair is 16 bytes into
// it. ValueType counts Null, Boolean, Integer, UInteger, Real, String, Array, Object. The getters
// return references, so everything they lead to lies in guest memory, taken from the title's
// MemAllocator like in the original library. Parser::parse and setNullAccessCallBack are called
// as in guest code; what the library keeps behind its pointers is our own layout.
//
// shortcut: the position of the key in an Object::Pair and the error codes are not known from a
// title, revisit when one reads the key or tests a specific code.

#include "ps4_json2.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_ERROR_NOMEM        0x80920101u
#define JSON_ERROR_INVALID_CHAR 0x80920102u
#define JSON_ERROR_NOT_INIT     0x80920103u

#define JSON_MAX_DEPTH 256

enum { T_NULL, T_BOOL, T_INT, T_UINT, T_REAL, T_STRING, T_ARRAY, T_OBJECT };

// Value; the payload is the scalar itself, or the String, Array or Object (one pointer).
#define V_TYPE     0
#define V_PAYLOAD  8
#define V_PARENT   16
#define V_CALLBACK 24 // {function, user data}, or 0
#define V_SIZE     32

// String -> {size, characters}
#define S_SIZE  0
#define S_CHARS 8

// Array, Object -> {head, tail, count}; iterators point at a node, end() is 0.
#define C_HEAD  0
#define C_TAIL  8
#define C_COUNT 16
#define C_SIZE  24
#define N_NEXT  0
#define N_KEY   8 // Pair: key, 8 bytes, Value
#define N_VALUE 24
#define N_SIZE  (N_VALUE + V_SIZE)

#define SHIM(name) void shim_##name(GuestContext *ctx)
#define RETURN(v)              \
    do {                       \
        ctx->rax = (v);        \
        SHIM_RETURN();         \
    } while (0)

static struct {
    uint64_t allocator, user_data;
    uint64_t zero; // an all-zero node: what a lookup without a result refers to
} g_json;

// ---- Memory

static uint64_t json_alloc(GuestContext *ctx, uint64_t size) {
    if (!g_json.allocator) {
        return 0;
    }
    const uint64_t vtable = MEM_U64(g_json.allocator);
    const uint64_t p = recomp_shim_call_guest(ctx, MEM_U64(vtable + 0x10), 0, g_json.allocator, size,
                                              g_json.user_data, 0);
    if (p) {
        memset(&MEM_U8(p), 0, size);
    } else {
        recomp_shim_call_guest(ctx, MEM_U64(vtable + 0x20), 0, g_json.allocator, JSON_ERROR_NOMEM, size,
                               g_json.user_data);
    }
    return p;
}

static void json_free(GuestContext *ctx, uint64_t p) {
    if (p && g_json.allocator) {
        recomp_shim_call_guest(ctx, MEM_U64(MEM_U64(g_json.allocator) + 0x18), 0, g_json.allocator, p,
                               g_json.user_data, 0);
    }
}

// ---- String: 0 is the empty string

static const char *str_chars(GuestContext *ctx, uint64_t s) {
    const uint64_t impl = MEM_U64(s);
    return impl ? (const char *)&MEM_U8(impl + S_CHARS) : "";
}

static uint64_t str_size(GuestContext *ctx, uint64_t s) {
    const uint64_t impl = MEM_U64(s);
    return impl ? MEM_U64(impl + S_SIZE) : 0;
}

static bool str_init(GuestContext *ctx, uint64_t s, const char *chars, uint64_t size) {
    uint64_t impl = 0;
    if (size) {
        impl = json_alloc(ctx, S_CHARS + size + 1);
        if (impl) {
            MEM_U64(impl + S_SIZE) = size;
            memcpy(&MEM_U8(impl + S_CHARS), chars, size);
        }
    }
    MEM_U64(s) = impl;
    return impl || !size;
}

static bool str_copy(GuestContext *ctx, uint64_t dst, uint64_t src) {
    return str_init(ctx, dst, str_chars(ctx, src), str_size(ctx, src));
}

static void str_clear(GuestContext *ctx, uint64_t s) {
    json_free(ctx, MEM_U64(s));
    MEM_U64(s) = 0;
}

// ---- Array, Object and Value

static void value_clear(GuestContext *ctx, uint64_t v);
static bool value_copy(GuestContext *ctx, uint64_t dst, uint64_t src);

static void list_clear(GuestContext *ctx, uint64_t list) {
    const uint64_t impl = MEM_U64(list);
    if (!impl) {
        return;
    }
    for (uint64_t n = MEM_U64(impl + C_HEAD); n;) {
        const uint64_t next = MEM_U64(n + N_NEXT);
        str_clear(ctx, n + N_KEY);
        value_clear(ctx, n + N_VALUE);
        json_free(ctx, MEM_U64(n + N_VALUE + V_CALLBACK));
        json_free(ctx, n);
        n = next;
    }
    json_free(ctx, impl);
    MEM_U64(list) = 0;
}

static uint64_t list_head(GuestContext *ctx, uint64_t list) {
    const uint64_t impl = MEM_U64(list);
    return impl ? MEM_U64(impl + C_HEAD) : 0;
}

// Appends a node with a null Value; 0 without memory. `parent` is the Value that holds the list.
static uint64_t list_append(GuestContext *ctx, uint64_t list, uint64_t parent) {
    if (!MEM_U64(list)) {
        MEM_U64(list) = json_alloc(ctx, C_SIZE);
    }
    const uint64_t impl = MEM_U64(list);
    const uint64_t n = impl ? json_alloc(ctx, N_SIZE) : 0;
    if (!n) {
        return 0;
    }
    MEM_U64(n + N_VALUE + V_PARENT) = parent;
    const uint64_t tail = MEM_U64(impl + C_TAIL);
    MEM_U64(tail ? tail + N_NEXT : impl + C_HEAD) = n;
    MEM_U64(impl + C_TAIL) = n;
    MEM_U64(impl + C_COUNT)++;
    return n;
}

static bool list_copy(GuestContext *ctx, uint64_t dst, uint64_t src, uint64_t parent) {
    MEM_U64(dst) = 0;
    for (uint64_t n = list_head(ctx, src); n; n = MEM_U64(n + N_NEXT)) {
        const uint64_t c = list_append(ctx, dst, parent);
        if (!c || !str_copy(ctx, c + N_KEY, n + N_KEY) || !value_copy(ctx, c + N_VALUE, n + N_VALUE)) {
            return false;
        }
    }
    return true;
}

static uint64_t object_find(GuestContext *ctx, uint64_t object, const char *key, uint64_t size) {
    for (uint64_t n = list_head(ctx, object); n; n = MEM_U64(n + N_NEXT)) {
        if (str_size(ctx, n + N_KEY) == size && memcmp(str_chars(ctx, n + N_KEY), key, size) == 0) {
            return n;
        }
    }
    return 0;
}

// Makes v null; its parent and its callback stay.
static void value_clear(GuestContext *ctx, uint64_t v) {
    const uint64_t type = MEM_U32(v + V_TYPE);
    if (type == T_STRING) {
        str_clear(ctx, v + V_PAYLOAD);
    } else if (type == T_ARRAY || type == T_OBJECT) {
        list_clear(ctx, v + V_PAYLOAD);
    }
    MEM_U32(v + V_TYPE) = T_NULL;
    MEM_U64(v + V_PAYLOAD) = 0;
}

// dst is a null Value that shares nothing with src.
static bool value_copy(GuestContext *ctx, uint64_t dst, uint64_t src) {
    const uint32_t type = MEM_U32(src + V_TYPE);
    MEM_U32(dst + V_TYPE) = type;
    if (type == T_STRING) {
        return str_copy(ctx, dst + V_PAYLOAD, src + V_PAYLOAD);
    }
    if (type == T_ARRAY || type == T_OBJECT) {
        return list_copy(ctx, dst + V_PAYLOAD, src + V_PAYLOAD, dst);
    }
    MEM_U64(dst + V_PAYLOAD) = MEM_U64(src + V_PAYLOAD);
    return true;
}

// Replaces v by a copy of the list or Value at src, which may be a part of v.
static void value_assign(GuestContext *ctx, uint64_t v, uint64_t src, uint32_t type) {
    uint32_t src_type = type;
    uint64_t payload = src;
    if (type == T_NULL) {
        src_type = MEM_U32(src + V_TYPE);
        payload = src + V_PAYLOAD;
    }
    const uint64_t old_type = MEM_U32(v + V_TYPE), old = MEM_U64(v + V_PAYLOAD);
    MEM_U32(v + V_TYPE) = src_type;
    if (src_type == T_STRING) {
        str_copy(ctx, v + V_PAYLOAD, payload);
    } else if (src_type == T_ARRAY || src_type == T_OBJECT) {
        // list_copy starts by clearing its destination, which here can be the source as well.
        const uint64_t tmp = json_alloc(ctx, 8);
        if (tmp) {
            list_copy(ctx, tmp, payload, v);
        }
        MEM_U64(v + V_PAYLOAD) = tmp ? MEM_U64(tmp) : 0;
        json_free(ctx, tmp);
    } else {
        MEM_U64(v + V_PAYLOAD) = MEM_U64(payload);
    }
    const uint64_t doomed = old_type >= T_STRING ? json_alloc(ctx, 8) : 0;
    if (doomed) {
        MEM_U64(doomed) = old;
        if (old_type == T_STRING) {
            str_clear(ctx, doomed);
        } else {
            list_clear(ctx, doomed);
        }
        json_free(ctx, doomed);
    }
}

// What an access to v that finds no value of the wanted type refers to: the answer of the
// callback set on v or on the nearest Value that contains it, else a null Value.
static uint64_t null_access(GuestContext *ctx, uint64_t v, uint32_t type) {
    for (uint64_t p = v; p; p = MEM_U64(p + V_PARENT)) {
        const uint64_t cb = MEM_U64(p + V_CALLBACK);
        if (cb) {
            return recomp_shim_call_guest(ctx, MEM_U64(cb), 0, type, v, MEM_U64(cb + 8), 0);
        }
    }
    return g_json.zero + N_VALUE;
}

static uint64_t value_ref(GuestContext *ctx, uint64_t v, uint32_t type) {
    if (MEM_U32(v + V_TYPE) != type) {
        v = null_access(ctx, v, type);
        if (!v || MEM_U32(v + V_TYPE) != type) {
            v = g_json.zero + N_VALUE;
        }
    }
    return v + V_PAYLOAD;
}

static uint64_t value_refer(GuestContext *ctx, uint64_t v, uint32_t type) {
    if (MEM_U32(v + V_TYPE) != type) {
        value_clear(ctx, v);
        MEM_U32(v + V_TYPE) = type;
    }
    return v + V_PAYLOAD;
}

static uint64_t member(GuestContext *ctx, uint64_t v, const char *key, uint64_t size) {
    const uint64_t n =
        MEM_U32(v + V_TYPE) == T_OBJECT ? object_find(ctx, v + V_PAYLOAD, key, size) : 0;
    return n ? n + N_VALUE : null_access(ctx, v, T_NULL);
}

static void value_construct(GuestContext *ctx, uint32_t type, uint64_t payload) {
    memset(&MEM_U8(ctx->rdi), 0, V_SIZE);
    MEM_U32(ctx->rdi + V_TYPE) = type;
    MEM_U64(ctx->rdi + V_PAYLOAD) = payload;
}

// ---- Serializer

typedef struct {
    char *buf;
    size_t len, cap;
    bool failed;
} Out;

static void out_bytes(Out *o, const char *s, size_t n) {
    if (o->len + n > o->cap) {
        const size_t cap = (o->len + n) * 2 + 64;
        char *const buf = realloc(o->buf, cap);
        if (!buf) {
            o->failed = true;
            return;
        }
        o->buf = buf;
        o->cap = cap;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}

static void out_str(Out *o, const char *s) { out_bytes(o, s, strlen(s)); }

static void out_quoted(Out *o, const char *s, size_t n) {
    static const char escapes[] = "\"\"\\\\\bb\ff\nn\rr\tt";
    out_str(o, "\"");
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        const char *e = escapes;
        while (*e && (unsigned char)*e != c) {
            e += 2;
        }
        char buf[8];
        if (c && *e) {
            buf[0] = '\\';
            buf[1] = e[1];
            out_bytes(o, buf, 2);
        } else if (c < 0x20) {
            snprintf(buf, sizeof(buf), "\\u%04x", c);
            out_str(o, buf);
        } else {
            out_bytes(o, s + i, 1);
        }
    }
    out_str(o, "\"");
}

static void out_value(GuestContext *ctx, Out *o, uint64_t v) {
    const uint32_t type = MEM_U32(v + V_TYPE);
    const uint64_t payload = MEM_U64(v + V_PAYLOAD);
    char num[40];
    switch (type) {
    case T_BOOL:
        out_str(o, payload & 0xff ? "true" : "false");
        break;
    case T_INT:
        snprintf(num, sizeof(num), "%lld", (long long)payload);
        out_str(o, num);
        break;
    case T_UINT:
        snprintf(num, sizeof(num), "%llu", (unsigned long long)payload);
        out_str(o, num);
        break;
    case T_REAL: {
        double d;
        memcpy(&d, &payload, sizeof(d));
        if (!isfinite(d)) { // JSON has no such number
            out_str(o, "null");
            break;
        }
        snprintf(num, sizeof(num), "%.15g", d);
        if (strtod(num, NULL) != d) {
            snprintf(num, sizeof(num), "%.17g", d);
        }
        out_str(o, num);
        if (!strpbrk(num, ".e")) {
            out_str(o, ".0");
        }
        break;
    }
    case T_STRING:
        out_quoted(o, str_chars(ctx, v + V_PAYLOAD), str_size(ctx, v + V_PAYLOAD));
        break;
    case T_ARRAY:
    case T_OBJECT:
        out_str(o, type == T_ARRAY ? "[" : "{");
        for (uint64_t n = list_head(ctx, v + V_PAYLOAD); n; n = MEM_U64(n + N_NEXT)) {
            if (type == T_OBJECT) {
                out_quoted(o, str_chars(ctx, n + N_KEY), str_size(ctx, n + N_KEY));
                out_str(o, ":");
            }
            out_value(ctx, o, n + N_VALUE);
            if (MEM_U64(n + N_NEXT)) {
                out_str(o, ",");
            }
        }
        out_str(o, type == T_ARRAY ? "]" : "}");
        break;
    default:
        out_str(o, "null");
        break;
    }
}

// ---- Parser

typedef struct {
    const char *p, *end;
    uint32_t error;
} In;

static bool fail(In *in, uint32_t error) {
    if (!in->error) {
        in->error = error;
    }
    return false;
}

static void skip_space(In *in) {
    while (in->p < in->end && (*in->p == ' ' || *in->p == '\t' || *in->p == '\n' || *in->p == '\r')) {
        in->p++;
    }
}

static bool take(In *in, char c) {
    if (in->p < in->end && *in->p == c) {
        in->p++;
        return true;
    }
    return false;
}

static bool is_digit(const In *in) { return in->p < in->end && *in->p >= '0' && *in->p <= '9'; }

static bool parse_hex4(In *in, uint32_t *out) {
    uint32_t v = 0;
    if (in->end - in->p < 4) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        const char c = *in->p++;
        const uint32_t lower = (uint32_t)(c | 0x20);
        if (c >= '0' && c <= '9') {
            v = v << 4 | (uint32_t)(c - '0');
        } else if (lower >= 'a' && lower <= 'f') {
            v = v << 4 | (lower - 'a' + 10);
        } else {
            return false;
        }
    }
    *out = v;
    return true;
}

static void out_utf8(Out *o, uint32_t c) {
    char b[4];
    size_t n;
    if (c < 0x80) {
        b[0] = (char)c;
        n = 1;
    } else if (c < 0x800) {
        b[0] = (char)(0xc0 | c >> 6);
        n = 2;
    } else if (c < 0x10000) {
        b[0] = (char)(0xe0 | c >> 12);
        n = 3;
    } else {
        b[0] = (char)(0xf0 | c >> 18);
        n = 4;
    }
    for (size_t i = 1; i < n; i++) {
        b[i] = (char)(0x80 | (c >> (6 * (n - 1 - i)) & 0x3f));
    }
    out_bytes(o, b, n);
}

// The characters of a string literal; the caller frees o->buf.
static bool parse_string(In *in, Out *o) {
    if (!take(in, '"')) {
        return fail(in, JSON_ERROR_INVALID_CHAR);
    }
    while (in->p < in->end && *in->p != '"') {
        const char *const run = in->p;
        while (in->p < in->end && *in->p != '"' && *in->p != '\\') {
            if ((unsigned char)*in->p++ < 0x20) {
                return fail(in, JSON_ERROR_INVALID_CHAR);
            }
        }
        if (in->p > run) {
            out_bytes(o, run, (size_t)(in->p - run));
        }
        if (!take(in, '\\')) {
            continue;
        }
        if (in->p == in->end) {
            break;
        }
        static const char escapes[] = "\"\"\\\\//b\bf\fn\nr\rt\t";
        const char c = *in->p++;
        const char *e = escapes;
        while (*e && *e != c) {
            e += 2;
        }
        if (c && *e) {
            out_bytes(o, e + 1, 1);
            continue;
        }
        uint32_t u, low;
        if (c != 'u' || !parse_hex4(in, &u)) {
            return fail(in, JSON_ERROR_INVALID_CHAR);
        }
        if (u >= 0xd800 && u < 0xe000) {
            if (u >= 0xdc00 || !take(in, '\\') || !take(in, 'u') || !parse_hex4(in, &low) || low < 0xdc00 ||
                low >= 0xe000) {
                return fail(in, JSON_ERROR_INVALID_CHAR);
            }
            u = 0x10000 + ((u - 0xd800) << 10) + (low - 0xdc00);
        }
        out_utf8(o, u);
    }
    if (o->failed) {
        return fail(in, JSON_ERROR_NOMEM);
    }
    return take(in, '"') || fail(in, JSON_ERROR_INVALID_CHAR);
}

static bool parse_number(GuestContext *ctx, In *in, uint64_t v) {
    const char *const start = in->p;
    const bool negative = take(in, '-');
    bool integer = true;
    if (!is_digit(in)) {
        return fail(in, JSON_ERROR_INVALID_CHAR);
    }
    if (!take(in, '0')) {
        while (is_digit(in)) {
            in->p++;
        }
    }
    if (take(in, '.')) {
        integer = false;
        if (!is_digit(in)) {
            return fail(in, JSON_ERROR_INVALID_CHAR);
        }
        while (is_digit(in)) {
            in->p++;
        }
    }
    if (take(in, 'e') || take(in, 'E')) {
        integer = false;
        if (!take(in, '+')) {
            take(in, '-');
        }
        if (!is_digit(in)) {
            return fail(in, JSON_ERROR_INVALID_CHAR);
        }
        while (is_digit(in)) {
            in->p++;
        }
    }
    // The text is not terminated; a number that does not fit the buffer is not an integer.
    char small[64];
    const size_t n = (size_t)(in->p - start);
    char *const text = n < sizeof(small) ? small : malloc(n + 1);
    if (!text) {
        return fail(in, JSON_ERROR_NOMEM);
    }
    memcpy(text, start, n);
    text[n] = 0;
    errno = 0;
    uint32_t type = T_REAL;
    uint64_t payload = 0;
    if (integer) {
        payload = (uint64_t)strtoll(text, NULL, 10);
        type = T_INT;
        if (errno == ERANGE) {
            errno = 0;
            payload = strtoull(text, NULL, 10);
            type = errno == ERANGE || negative ? T_REAL : T_UINT;
        }
    }
    if (type == T_REAL) {
        const double d = strtod(text, NULL);
        memcpy(&payload, &d, sizeof(d));
    }
    if (text != small) {
        free(text);
    }
    MEM_U32(v + V_TYPE) = type;
    MEM_U64(v + V_PAYLOAD) = payload;
    return true;
}

static bool parse_value(GuestContext *ctx, In *in, uint64_t v, int depth);

// Elements of an array or members of an object into v, up to and with the closing bracket.
static bool parse_list(GuestContext *ctx, In *in, uint64_t v, int depth, bool object) {
    const char close = object ? '}' : ']';
    MEM_U32(v + V_TYPE) = object ? T_OBJECT : T_ARRAY;
    skip_space(in);
    if (take(in, close)) {
        return true;
    }
    for (;;) {
        uint64_t n = 0;
        if (object) {
            Out key = {0};
            skip_space(in);
            bool ok = parse_string(in, &key);
            if (ok) {
                n = object_find(ctx, v + V_PAYLOAD, key.buf ? key.buf : "", key.len);
                if (!n) {
                    n = list_append(ctx, v + V_PAYLOAD, v);
                    ok = (n && str_init(ctx, n + N_KEY, key.buf, key.len)) || fail(in, JSON_ERROR_NOMEM);
                } else {
                    value_clear(ctx, n + N_VALUE);
                }
            }
            free(key.buf);
            skip_space(in);
            if (!ok || !take(in, ':')) {
                return fail(in, JSON_ERROR_INVALID_CHAR);
            }
        } else {
            n = list_append(ctx, v + V_PAYLOAD, v);
            if (!n) {
                return fail(in, JSON_ERROR_NOMEM);
            }
        }
        if (!parse_value(ctx, in, n + N_VALUE, depth + 1)) {
            return false;
        }
        skip_space(in);
        if (take(in, close)) {
            return true;
        }
        if (!take(in, ',')) {
            return fail(in, JSON_ERROR_INVALID_CHAR);
        }
    }
}

static bool parse_value(GuestContext *ctx, In *in, uint64_t v, int depth) {
    skip_space(in);
    if (in->p == in->end || depth > JSON_MAX_DEPTH) {
        return fail(in, JSON_ERROR_INVALID_CHAR);
    }
    if (*in->p == '"') {
        Out s = {0};
        const bool ok = parse_string(in, &s) &&
                        (str_init(ctx, v + V_PAYLOAD, s.buf, s.len) || fail(in, JSON_ERROR_NOMEM));
        if (ok) {
            MEM_U32(v + V_TYPE) = T_STRING;
        }
        free(s.buf);
        return ok;
    }
    if (take(in, '{')) {
        return parse_list(ctx, in, v, depth, true);
    }
    if (take(in, '[')) {
        return parse_list(ctx, in, v, depth, false);
    }
    static const struct {
        const char *text;
        uint32_t type;
        uint64_t payload;
    } words[] = {{"true", T_BOOL, 1}, {"false", T_BOOL, 0}, {"null", T_NULL, 0}};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        const size_t n = strlen(words[i].text);
        if ((size_t)(in->end - in->p) >= n && memcmp(in->p, words[i].text, n) == 0) {
            in->p += n;
            MEM_U32(v + V_TYPE) = words[i].type;
            MEM_U64(v + V_PAYLOAD) = words[i].payload;
            return true;
        }
    }
    return parse_number(ctx, in, v);
}

// ---- Initializer, InitParameter2, MemAllocator

static uint32_t initialize(GuestContext *ctx) {
    g_json.allocator = MEM_U64(ctx->rsi);
    g_json.user_data = MEM_U64(ctx->rsi + 8);
    g_json.zero = json_alloc(ctx, N_SIZE);
    return g_json.zero ? 0 : JSON_ERROR_NOMEM;
}

static void terminate(GuestContext *ctx) {
    json_free(ctx, g_json.zero);
    memset(&g_json, 0, sizeof(g_json));
}

SHIM(_ZN3sce4Json11InitializerC1Ev) { RETURN(ctx->rdi); }
SHIM(_ZN3sce4Json11InitializerD1Ev) {
    terminate(ctx);
    RETURN(0);
}
SHIM(_ZN3sce4Json11Initializer10initializeEPKNS0_13InitParameterE) { RETURN(initialize(ctx)); }
SHIM(_ZN3sce4Json11Initializer10initializeEPKNS0_14InitParameter2E) { RETURN(initialize(ctx)); }
SHIM(_ZN3sce4Json11Initializer9terminateEv) {
    terminate(ctx);
    RETURN(0);
}

SHIM(_ZN3sce4Json14InitParameter2C1Ev) {
    memset(&MEM_U8(ctx->rdi), 0, 24);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json14InitParameter212setAllocatorEPNS0_12MemAllocatorEPv) {
    MEM_U64(ctx->rdi) = ctx->rsi;
    MEM_U64(ctx->rdi + 8) = ctx->rdx;
    RETURN(0);
}
SHIM(_ZN3sce4Json14InitParameter217setFileBufferSizeEm) {
    MEM_U64(ctx->rdi + 16) = ctx->rsi;
    RETURN(0);
}

// The base class has no state, and its notification does nothing until a title overrides it.
SHIM(_ZN3sce4Json12MemAllocatorC2Ev) { RETURN(ctx->rdi); }
SHIM(_ZN3sce4Json12MemAllocatorD2Ev) { RETURN(0); }
SHIM(_ZN3sce4Json12MemAllocator11notifyErrorEimPv) { SHIM_RETURN(); }

// ---- String

SHIM(_ZN3sce4Json6StringC1Ev) {
    MEM_U64(ctx->rdi) = 0;
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json6StringC1EPKc) {
    const char *const s = ctx->rsi ? (const char *)&MEM_U8(ctx->rsi) : "";
    str_init(ctx, ctx->rdi, s, strlen(s));
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json6StringC1ERKS1_) {
    str_copy(ctx, ctx->rdi, ctx->rsi);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json6StringD1Ev) {
    str_clear(ctx, ctx->rdi);
    RETURN(0);
}
// The pointer of an empty String is zero, so the object itself is its terminator.
SHIM(_ZNK3sce4Json6String5c_strEv) {
    const uint64_t impl = MEM_U64(ctx->rdi);
    RETURN(impl ? impl + S_CHARS : ctx->rdi);
}
SHIM(_ZNK3sce4Json6String6lengthEv) { RETURN(str_size(ctx, ctx->rdi)); }
SHIM(_ZNK3sce4Json6String4sizeEv) { RETURN(str_size(ctx, ctx->rdi)); }
SHIM(_ZN3sce4Json6StringaSERKS1_) {
    if (ctx->rdi != ctx->rsi) {
        str_clear(ctx, ctx->rdi);
        str_copy(ctx, ctx->rdi, ctx->rsi);
    }
    RETURN(ctx->rdi);
}

// ---- Value

SHIM(_ZN3sce4Json5ValueC1Ev) {
    value_construct(ctx, T_NULL, 0);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1El) {
    value_construct(ctx, T_INT, ctx->rsi);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1Em) {
    value_construct(ctx, T_UINT, ctx->rsi);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1Ed) {
    value_construct(ctx, T_REAL, ctx->xmm[0].u64[0]);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1Eb) {
    value_construct(ctx, T_BOOL, (ctx->rsi & 0xff) != 0);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1EPKc) {
    const char *const s = ctx->rsi ? (const char *)&MEM_U8(ctx->rsi) : "";
    value_construct(ctx, T_STRING, 0);
    str_init(ctx, ctx->rdi + V_PAYLOAD, s, strlen(s));
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1ERKNS0_6StringE) {
    value_construct(ctx, T_STRING, 0);
    str_copy(ctx, ctx->rdi + V_PAYLOAD, ctx->rsi);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1ERKNS0_6ObjectE) {
    value_construct(ctx, T_OBJECT, 0);
    list_copy(ctx, ctx->rdi + V_PAYLOAD, ctx->rsi, ctx->rdi);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueC1ERKNS0_5ArrayE) {
    value_construct(ctx, T_ARRAY, 0);
    list_copy(ctx, ctx->rdi + V_PAYLOAD, ctx->rsi, ctx->rdi);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ValueD1Ev) {
    value_clear(ctx, ctx->rdi);
    json_free(ctx, MEM_U64(ctx->rdi + V_CALLBACK));
    MEM_U64(ctx->rdi + V_CALLBACK) = 0;
    RETURN(0);
}
SHIM(_ZN3sce4Json5ValueaSERKS1_) {
    if (ctx->rdi != ctx->rsi) {
        value_assign(ctx, ctx->rdi, ctx->rsi, T_NULL);
    }
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5Value5clearEv) {
    value_clear(ctx, ctx->rdi);
    RETURN(0);
}
SHIM(_ZN3sce4Json5Value3setENS0_9ValueTypeE) {
    value_clear(ctx, ctx->rdi);
    MEM_U32(ctx->rdi + V_TYPE) = (uint32_t)ctx->rsi <= T_OBJECT ? (uint32_t)ctx->rsi : T_NULL;
    RETURN(0);
}
SHIM(_ZN3sce4Json5Value3setERKNS0_6ObjectE) {
    value_assign(ctx, ctx->rdi, ctx->rsi, T_OBJECT);
    RETURN(0);
}
SHIM(_ZN3sce4Json5Value21setNullAccessCallBackEPFRKS1_NS0_9ValueTypeEPS2_PvES6_) {
    const uint64_t slot = ctx->rdi + V_CALLBACK;
    if (!ctx->rsi) {
        json_free(ctx, MEM_U64(slot));
        MEM_U64(slot) = 0;
        RETURN(0);
    }
    if (!MEM_U64(slot)) {
        MEM_U64(slot) = json_alloc(ctx, 16);
    }
    if (!MEM_U64(slot)) {
        RETURN(JSON_ERROR_NOMEM);
    }
    MEM_U64(MEM_U64(slot)) = ctx->rsi;
    MEM_U64(MEM_U64(slot) + 8) = ctx->rdx;
    RETURN(0);
}

SHIM(_ZNK3sce4Json5Value7getTypeEv) { RETURN(MEM_U32(ctx->rdi + V_TYPE)); }
SHIM(_ZNK3sce4Json5Value10getBooleanEv) { RETURN(value_ref(ctx, ctx->rdi, T_BOOL)); }
SHIM(_ZNK3sce4Json5Value10getIntegerEv) { RETURN(value_ref(ctx, ctx->rdi, T_INT)); }
SHIM(_ZNK3sce4Json5Value11getUIntegerEv) { RETURN(value_ref(ctx, ctx->rdi, T_UINT)); }
SHIM(_ZNK3sce4Json5Value7getRealEv) { RETURN(value_ref(ctx, ctx->rdi, T_REAL)); }
SHIM(_ZNK3sce4Json5Value9getStringEv) { RETURN(value_ref(ctx, ctx->rdi, T_STRING)); }
SHIM(_ZNK3sce4Json5Value8getArrayEv) { RETURN(value_ref(ctx, ctx->rdi, T_ARRAY)); }
SHIM(_ZNK3sce4Json5Value9getObjectEv) { RETURN(value_ref(ctx, ctx->rdi, T_OBJECT)); }
SHIM(_ZN3sce4Json5Value10referArrayEv) { RETURN(value_refer(ctx, ctx->rdi, T_ARRAY)); }
SHIM(_ZN3sce4Json5Value11referObjectEv) { RETURN(value_refer(ctx, ctx->rdi, T_OBJECT)); }

SHIM(_ZNK3sce4Json5ValueixEPKc) {
    const char *const key = ctx->rsi ? (const char *)&MEM_U8(ctx->rsi) : "";
    RETURN(member(ctx, ctx->rdi, key, strlen(key)));
}
SHIM(_ZNK3sce4Json5Value8getValueERKNS0_6StringE) {
    RETURN(member(ctx, ctx->rdi, str_chars(ctx, ctx->rsi), str_size(ctx, ctx->rsi)));
}
SHIM(_ZNK3sce4Json5ValueixEm) {
    uint64_t n = 0;
    if (MEM_U32(ctx->rdi + V_TYPE) == T_ARRAY) {
        n = list_head(ctx, ctx->rdi + V_PAYLOAD);
        for (uint64_t i = ctx->rsi; n && i; i--) {
            n = MEM_U64(n + N_NEXT);
        }
    }
    RETURN(n ? n + N_VALUE : null_access(ctx, ctx->rdi, T_NULL));
}
SHIM(_ZN3sce4Json5Value9serializeERNS0_6StringE) {
    Out o = {0};
    out_value(ctx, &o, ctx->rdi);
    str_clear(ctx, ctx->rsi);
    const bool ok = !o.failed && str_init(ctx, ctx->rsi, o.buf, o.len);
    free(o.buf);
    RETURN(ok ? 0 : JSON_ERROR_NOMEM);
}

// ---- Array and Object

SHIM(_ZN3sce4Json5ArrayC1Ev) {
    MEM_U64(ctx->rdi) = 0;
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ArrayC1ERKS1_) {
    list_copy(ctx, ctx->rdi, ctx->rsi, 0);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json5ArrayD1Ev) {
    list_clear(ctx, ctx->rdi);
    RETURN(0);
}
SHIM(_ZNK3sce4Json5Array4sizeEv) {
    const uint64_t impl = MEM_U64(ctx->rdi);
    RETURN(impl ? MEM_U64(impl + C_COUNT) : 0);
}
SHIM(_ZNK3sce4Json5Array4backEv) {
    const uint64_t impl = MEM_U64(ctx->rdi);
    const uint64_t n = impl ? MEM_U64(impl + C_TAIL) : 0;
    RETURN((n ? n : g_json.zero) + N_VALUE);
}
SHIM(_ZN3sce4Json5Array9push_backERKNS0_5ValueE) {
    const uint64_t n = list_append(ctx, ctx->rdi, 0);
    if (n) {
        value_copy(ctx, n + N_VALUE, ctx->rsi);
    }
    SHIM_RETURN();
}

SHIM(_ZN3sce4Json6ObjectC1Ev) {
    MEM_U64(ctx->rdi) = 0;
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json6ObjectC1ERKS1_) {
    list_copy(ctx, ctx->rdi, ctx->rsi, 0);
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json6ObjectD1Ev) {
    list_clear(ctx, ctx->rdi);
    RETURN(0);
}
SHIM(_ZN3sce4Json6Object5clearEv) {
    list_clear(ctx, ctx->rdi);
    RETURN(0);
}
SHIM(_ZN3sce4Json6ObjectaSERKS1_) {
    if (ctx->rdi != ctx->rsi) {
        list_clear(ctx, ctx->rdi);
        list_copy(ctx, ctx->rdi, ctx->rsi, 0);
    }
    RETURN(ctx->rdi);
}
SHIM(_ZN3sce4Json6ObjectixERKNS0_6StringE) {
    const uint64_t key = ctx->rsi;
    uint64_t n = object_find(ctx, ctx->rdi, str_chars(ctx, key), str_size(ctx, key));
    if (!n) {
        n = list_append(ctx, ctx->rdi, 0);
        if (n) {
            str_copy(ctx, n + N_KEY, key);
        }
    }
    RETURN((n ? n : g_json.zero) + N_VALUE);
}

// ---- Iterators. begin, end and find return them through the hidden first argument.

static void iterator_return(GuestContext *ctx, uint64_t n) {
    MEM_U64(ctx->rdi) = n;
    RETURN(ctx->rdi);
}

SHIM(_ZNK3sce4Json5Array5beginEv) { iterator_return(ctx, list_head(ctx, ctx->rsi)); }
SHIM(_ZNK3sce4Json5Array3endEv) { iterator_return(ctx, 0); }
SHIM(_ZNK3sce4Json6Object3endEv) { iterator_return(ctx, 0); }
SHIM(_ZNK3sce4Json6Object4findERKNS0_6StringE) {
    iterator_return(ctx, object_find(ctx, ctx->rsi, str_chars(ctx, ctx->rdx), str_size(ctx, ctx->rdx)));
}
SHIM(_ZN3sce4Json6Object8iteratorC1ERKS2_) { iterator_return(ctx, MEM_U64(ctx->rsi)); }
SHIM(_ZN3sce4Json6Object8iteratorD1Ev) { RETURN(0); }
SHIM(_ZN3sce4Json5Array8iteratorD1Ev) { RETURN(0); }
SHIM(_ZNK3sce4Json6Object8iteratoreqERKS2_) { RETURN(MEM_U64(ctx->rdi) == MEM_U64(ctx->rsi)); }
SHIM(_ZNK3sce4Json6Object8iteratorneERKS2_) { RETURN(MEM_U64(ctx->rdi) != MEM_U64(ctx->rsi)); }
SHIM(_ZNK3sce4Json5Array8iteratorneERKS2_) { RETURN(MEM_U64(ctx->rdi) != MEM_U64(ctx->rsi)); }
SHIM(_ZN3sce4Json5Array8iteratorppEv) {
    const uint64_t n = MEM_U64(ctx->rdi);
    if (n) {
        MEM_U64(ctx->rdi) = MEM_U64(n + N_NEXT);
    }
    RETURN(ctx->rdi);
}
// Titles read the type of *end(): it refers to a null Value.
SHIM(_ZNK3sce4Json6Object8iteratorptEv) {
    const uint64_t n = MEM_U64(ctx->rdi);
    RETURN((n ? n : g_json.zero) + N_KEY);
}
SHIM(_ZNK3sce4Json5Array8iteratorptEv) {
    const uint64_t n = MEM_U64(ctx->rdi);
    RETURN((n ? n : g_json.zero) + N_VALUE);
}

// Static: Parser::parse(Value &, const char *, size_t)
SHIM(_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm) {
    if (!g_json.zero) {
        RETURN(JSON_ERROR_NOT_INIT);
    }
    const uint64_t v = ctx->rdi;
    value_clear(ctx, v);
    In in = {.p = (const char *)&MEM_U8(ctx->rsi), .end = (const char *)&MEM_U8(ctx->rsi) + ctx->rdx};
    if (!ctx->rsi || !parse_value(ctx, &in, v, 0)) {
        fail(&in, JSON_ERROR_INVALID_CHAR);
    } else {
        skip_space(&in);
        // A terminator counted in the size is the end of the text.
        if (in.p < in.end && *in.p) {
            fail(&in, JSON_ERROR_INVALID_CHAR);
        }
    }
    if (in.error) {
        value_clear(ctx, v);
    }
    RETURN(in.error);
}
