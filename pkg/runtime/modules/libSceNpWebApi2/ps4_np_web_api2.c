// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNpWebApi2 after shadPS4 np/np_web_api2 (see ps4_np_web_api2.h). The object model is
// shadPS4's: a library context owns its user contexts, push event handles and filters under
// its recursive lock; a user context owns its requests, push contexts and callbacks and uses
// its library context's lock; every object counts its users (a lookup adds one) and deletion
// waits until the deleting caller is the only one left. shadPS4's std::map containers are
// sorted vectors here (IdMap), so iteration keeps their key order.

#include "ps4_np_web_api2.h"
#include "ps4_hle_stub.h"
#include "ps4_http.h"
#include "ps4_kernel_time.h"
#include "ps4_np_common.h"
#include "ps4_np_handler.h"
#include "ps4_np_manager.h"
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define W2_ERR(...) fprintf(stderr, "[libSceNpWebApi2] " __VA_ARGS__)

#define ORBIS_USER_SERVICE_USER_ID_INVALID (-1)
#define ORBIS_NP_INVALID_SERVICE_LABEL 0xFFFFFFFFu

//=============================================================================
// IdMap: a sorted (key, pointer) vector, shadPS4's std::map<id, T*>.
//=============================================================================

typedef struct IdMap {
    int64_t *keys;
    void **vals;
    size_t len;
    size_t cap;
} IdMap;

static size_t idmap_lower(const IdMap *m, int64_t key) {
    size_t lo = 0, hi = m->len;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (m->keys[mid] < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static void *idmap_get(const IdMap *m, int64_t key) {
    const size_t i = idmap_lower(m, key);
    return i < m->len && m->keys[i] == key ? m->vals[i] : NULL;
}

static bool idmap_contains(const IdMap *m, int64_t key) {
    const size_t i = idmap_lower(m, key);
    return i < m->len && m->keys[i] == key;
}

static bool idmap_put(IdMap *m, int64_t key, void *val) {
    const size_t i = idmap_lower(m, key);
    if (i < m->len && m->keys[i] == key) {
        m->vals[i] = val;
        return true;
    }
    if (m->len == m->cap) {
        const size_t cap = m->cap ? m->cap * 2 : 8;
        int64_t *keys = realloc(m->keys, cap * sizeof(*keys));
        if (!keys) return false;
        m->keys = keys;
        void **vals = realloc(m->vals, cap * sizeof(*vals));
        if (!vals) return false;
        m->vals = vals;
        m->cap = cap;
    }
    memmove(&m->keys[i + 1], &m->keys[i], (m->len - i) * sizeof(*m->keys));
    memmove(&m->vals[i + 1], &m->vals[i], (m->len - i) * sizeof(*m->vals));
    m->keys[i] = key;
    m->vals[i] = val;
    m->len++;
    return true;
}

static void idmap_erase(IdMap *m, int64_t key) {
    const size_t i = idmap_lower(m, key);
    if (i < m->len && m->keys[i] == key) {
        memmove(&m->keys[i], &m->keys[i + 1], (m->len - i - 1) * sizeof(*m->keys));
        memmove(&m->vals[i], &m->vals[i + 1], (m->len - i - 1) * sizeof(*m->vals));
        m->len--;
    }
}

static void idmap_free(IdMap *m) {
    free(m->keys);
    free(m->vals);
    memset(m, 0, sizeof(*m));
}

static char *dup_cstr(const char *s) {
    return strdup(s ? s : "");
}

static void usleep_us(useconds_t us) {
    usleep(us);
}

//=============================================================================
// Objects (np_web_api2_context.h, np_web_api2_push_event.h)
//=============================================================================

typedef struct PushEventHandle {
    int32_t id;
    uint32_t timeout;
    int32_t user_count;
    bool aborted;
    bool deleting;
    bool timed_out;
    uint64_t end_time;
} PushEventHandle;

typedef struct FilterParam {
    char data_type[NP_WEBAPI2_DATA_TYPE_SIZE];
    char (*keys)[NP_WEBAPI2_EXTD_DATA_KEY_SIZE]; // copied keys, NULL when none
    uint64_t key_num;
} FilterParam;

typedef struct PushEventFilter {
    int32_t id;
    uint32_t np_service_label;
    bool internal;
    char *np_service_name; // "" when none
    FilterParam *params;
    size_t param_num;
} PushEventFilter;

typedef struct PushCallback {
    int32_t id;
    int32_t filter_id;
    uint64_t cb_func;  // guest function
    uint64_t user_arg; // guest pointer
    bool is_busy;
} PushCallback;

typedef struct PushContext {
    int32_t state;
    uint32_t timeout;
    OrbisNpWebApi2PushEventPushContextId id;
    bool started;
} PushContext;

typedef struct RequestHeader {
    char *name;
    char *value;
} RequestHeader;

struct LibraryContext;

typedef struct Request {
    int64_t id;
    uint64_t content_length;
    uint64_t http_response_headers; // guest address (sceHttp2GetAllResponseHeaders)
    uint64_t http_response_header_size;
    int32_t user_count;
    int32_t http_request_id;
    uint32_t timeout;
    int32_t sent_data;
    int32_t send_state;
    bool multipart_supported;
    bool sent;
    bool aborted;
    bool expired;
    bool deleting;
    uint64_t end_time;
    struct LibraryContext *parent_ctx;
    char *api_group;
    char *path;
    char *method;
    char *content_type;
    RequestHeader *headers;
    size_t header_num;
} Request;

typedef struct UserContext {
    int32_t id;
    int32_t user_id;
    int32_t user_count;
    int32_t http_template_id;
    bool deleting;
    bool push_contexts_busy;
    struct LibraryContext *parent_ctx;
    char user_agent[0x40];
    IdMap requests;               // Request *
    IdMap push_event_callbacks;   // PushCallback *
    IdMap push_contexts;          // PushContext *, keyed by the id's first 8 bytes
    IdMap push_context_callbacks; // PushCallback *
} UserContext;

typedef struct LibraryContext {
    int32_t id;
    int32_t http_ctx_id;
    int32_t user_count;
    int32_t type;
    uint64_t pool_size;
    bool deleting;
    pthread_mutex_t lock; // recursive
    char *name;           // NULL when none
    IdMap user_contexts;      // UserContext *
    IdMap push_event_handles; // PushEventHandle *
    IdMap push_event_filters; // PushEventFilter *
} LibraryContext;

// A queued push event (shadPS4 NpWebApi::PushEventInput), with its own copies.
typedef struct PushEvent {
    struct PushEvent *next;
    int32_t target_user_id;
    char *np_service_name;
    uint32_t np_service_label;
    char *data_type;
    char *data;
    size_t data_len;
    OrbisNpOnlineId from_online_id;
    bool has_from;
    OrbisNpOnlineId to_online_id;
    bool has_to;
    OrbisNpAccountId from_account_id;
    OrbisNpAccountId to_account_id;
    char **extd_keys;
    char **extd_values;
    size_t *extd_value_lens;
    uint32_t extd_num;
} PushEvent;

// One callback call (shadPS4 PushEventDelivery). extd_values point into the event.
typedef struct Delivery {
    int32_t user_ctx_id;
    int32_t callback_id;
    uint64_t cb_func;          // push event callback, or 0
    uint64_t push_ctx_cb_func; // push context callback, or 0
    OrbisNpWebApi2PushEventPushContextId push_ctx_id;
    uint64_t user_arg;
    char np_service_name[256];
    uint32_t np_service_label;
    size_t extd_num;
    char (*extd_keys)[NP_WEBAPI2_EXTD_DATA_KEY_SIZE];
    const char **extd_values;
    size_t *extd_value_lens;
} Delivery;

static pthread_mutex_t g_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static int32_t g_current_lib_context_id;
static IdMap g_lib_contexts; // LibraryContext *
static uint64_t g_last_timeout_check;
static pthread_mutex_t g_push_event_mutex = PTHREAD_MUTEX_INITIALIZER;
static PushEvent *g_push_head, *g_push_tail;

static uint32_t g_current_push_event_handle_id;
static uint32_t g_current_push_event_filter_id;
static uint32_t g_current_push_event_callback_id;
static uint32_t g_current_push_context_callback_id;
static uint32_t g_current_user_context_id;
static uint64_t g_current_request_id;
static int64_t g_current_push_event_push_context_id;

static void lib_lock(LibraryContext *l) {
    pthread_mutex_lock(&l->lock);
}

static void lib_unlock(LibraryContext *l) {
    pthread_mutex_unlock(&l->lock);
}

static void lib_add_user(LibraryContext *l) {
    lib_lock(l);
    l->user_count++;
    lib_unlock(l);
}

static void lib_remove_user(LibraryContext *l) {
    lib_lock(l);
    l->user_count--;
    lib_unlock(l);
}

static bool lib_is_busy(LibraryContext *l) {
    lib_lock(l);
    const bool busy = l->user_count > 1;
    lib_unlock(l);
    return busy;
}

static void user_add(UserContext *u) {
    lib_lock(u->parent_ctx);
    u->user_count++;
    lib_unlock(u->parent_ctx);
}

static void user_remove(UserContext *u) {
    lib_lock(u->parent_ctx);
    u->user_count--;
    lib_unlock(u->parent_ctx);
}

static bool user_is_busy(UserContext *u) {
    lib_lock(u->parent_ctx);
    const int32_t users = u->user_count;
    lib_unlock(u->parent_ctx);
    return users > 1; // the caller is a user
}

static void req_add(Request *r) {
    lib_lock(r->parent_ctx);
    r->user_count++;
    lib_unlock(r->parent_ctx);
}

static void req_remove(Request *r) {
    lib_lock(r->parent_ctx);
    r->user_count--;
    lib_unlock(r->parent_ctx);
}

static bool req_is_busy(Request *r) {
    lib_lock(r->parent_ctx);
    const int32_t users = r->user_count;
    lib_unlock(r->parent_ctx);
    return users > 1; // the caller is a user
}

// The next id of a counter that wraps from 0xefffffff to 1 (shadPS4's handle, filter and
// callback ids).
static int32_t next_small_id(uint32_t *counter) {
    if (*counter + 1 < 0xf0000000u) {
        ++*counter;
    } else {
        *counter = 1;
    }
    return (int32_t)*counter;
}

//=============================================================================
// Push event handles and filters
//=============================================================================

static void handle_abort(PushEventHandle *h) {
    h->aborted = true;
}

static void handle_set_end_time(PushEventHandle *h) {
    if (h->timeout != 0) h->end_time = sceKernelGetProcessTime() + h->timeout;
}

static void handle_check_timeout(PushEventHandle *h, uint64_t time) {
    if (!h->timed_out && h->end_time != 0 && h->end_time < time) {
        h->timed_out = true;
        handle_abort(h);
    }
}

static void filter_free(PushEventFilter *f) {
    for (size_t i = 0; i < f->param_num; i++) free(f->params[i].keys);
    free(f->params);
    free(f->np_service_name);
    free(f);
}

// PushEventFilter::Initialize.
static int32_t filter_initialize(PushEventFilter *f, PushEventHandle *handle, const Ps4NpWebApi2FilterParam *params,
                                 uint64_t param_num) {
    if (handle->deleting) {
        W2_ERR("handle %#x is invalid\n", handle->id);
        return ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    }
    if (handle->timed_out) {
        W2_ERR("handle %#x has timed out\n", handle->id);
        return ORBIS_NP_WEBAPI2_ERROR_TIMEOUT;
    }
    if (handle->aborted) {
        W2_ERR("handle %#x was aborted\n", handle->id);
        return ORBIS_NP_WEBAPI2_ERROR_ABORTED;
    }
    f->params = calloc(param_num, sizeof(*f->params));
    if (!f->params) return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    for (uint64_t i = 0; i < param_num; i++) {
        FilterParam *p = &f->params[f->param_num++];
        memcpy(p->data_type, params[i].data_type, sizeof(p->data_type));
        if (params[i].keys && params[i].key_num != 0) {
            p->keys = malloc(params[i].key_num * sizeof(*p->keys));
            if (!p->keys) return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
            memcpy(p->keys, params[i].keys, params[i].key_num * sizeof(*p->keys));
            p->key_num = params[i].key_num;
        }
    }
    return 0;
}

// PushEventFilter::GetMatchingParameter.
static const FilterParam *filter_matching_parameter(const PushEventFilter *f, const char *service_name,
                                                    const char *data_type) {
    if (strcmp(service_name, f->np_service_name) != 0) return NULL;
    for (size_t i = 0; i < f->param_num; i++) {
        const FilterParam *p = &f->params[i];
        const size_t n = strnlen(p->data_type, sizeof(p->data_type));
        if (strlen(data_type) == n && memcmp(data_type, p->data_type, n) == 0) return p;
    }
    return NULL;
}

//=============================================================================
// Requests (np_web_api2_context.cpp, Request)
//=============================================================================

static void request_set_end_time(Request *r) {
    if (r->timeout != 0 && r->end_time == 0) r->end_time = sceKernelGetProcessTime() + r->timeout;
}

static int32_t request_abort(Request *r) {
    lib_lock(r->parent_ctx);
    int32_t result = 0;
    if (r->aborted) {
        lib_unlock(r->parent_ctx);
        return result;
    }
    r->aborted = true;
    // shadPS4 keeps a single "in an HTTP request" state (3) of the real library's several.
    if (r->send_state == 3) {
        result = sceHttp2AbortRequest(r->http_request_id);
        if (result < 0) W2_ERR("Failed to abort http request, error = %#x\n", (unsigned)result);
    }
    lib_unlock(r->parent_ctx);
    return result;
}

static void request_check_timeout(Request *r) {
    const uint64_t time = sceKernelGetProcessTime();
    if (!r->expired && r->end_time != 0 && r->end_time < time) {
        r->expired = true;
        request_abort(r);
    }
}

// Request::Delete: frees the request after its other users are gone. The HTTP request is
// deleted here, or handed to the caller through http_request when that is not NULL.
static void request_delete(Request *r, int32_t *http_request) {
    for (size_t i = 0; i < r->header_num; i++) {
        free(r->headers[i].name);
        free(r->headers[i].value);
    }
    free(r->headers);
    r->headers = NULL;
    r->header_num = 0;
    if (!http_request) {
        if (r->http_request_id) sceHttp2DeleteRequest(r->http_request_id);
    } else {
        *http_request = r->http_request_id;
    }
    while (r->user_count > 0) usleep_us(50000);
    free(r->api_group);
    free(r->path);
    free(r->method);
    free(r->content_type);
    free(r);
}

// The headers a title may only set through a library context of the IntInitialize functions.
static bool is_internal_header(const char *name) {
    static const char *const internal[] = {
        "content-type",           "user-agent",
        "authorization",          "x-psn-np-title-id",
        "x-psn-np-title-token",   "x-psn-request-id",
        "x-psn-sdk-ver",          "x-psn-debug-settings",
        "npdebug",                "x-psn-trc-check-notification-enabled",
        "x-psn-webtrace-enabled", "x-psn-npwebapi2-context",
        "x-psn-fake-rate-limit-enabled", "x-psn-fake-rate-limit-targets",
    };
    for (size_t i = 0; i < sizeof(internal) / sizeof(internal[0]); i++) {
        if (strcasecmp(name, internal[i]) == 0) return true;
    }
    return false;
}

static int32_t request_add_header(Request *r, const char *name, const char *value) {
    if (r->parent_ctx->type != NP_WEBAPI2_CTX_INTERNAL && is_internal_header(name)) {
        W2_ERR("This is not an internal context, skipping field name %s\n", name);
        return 0;
    }
    lib_lock(r->parent_ctx);
    RequestHeader *headers = realloc(r->headers, (r->header_num + 1) * sizeof(*headers));
    char *n = strdup(name), *v = strdup(value);
    if (!headers || !n || !v) {
        if (headers) r->headers = headers;
        free(n);
        free(v);
        lib_unlock(r->parent_ctx);
        return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    }
    r->headers = headers;
    r->headers[r->header_num].name = n;
    r->headers[r->header_num].value = v;
    r->header_num++;
    lib_unlock(r->parent_ctx);
    return 0;
}

static UserContext *lib_get_user_context(LibraryContext *l, int32_t user_ctx_id);

// Request::CreateHttpRequest.
static int32_t request_create_http_request(Request *r, int32_t http_template_id, const char *url) {
    const char *method = r->method[0] ? r->method : "UNKNOWN";
    const int32_t http_request_id = sceHttp2CreateRequestWithURL(http_template_id, method, url, r->content_length);
    if (http_request_id < 0) {
        W2_ERR("Failed to create Http2 request, error = %#x\n", (unsigned)http_request_id);
        return http_request_id;
    }
    r->http_request_id = http_request_id;
    int32_t result = sceHttp2AddRequestHeader(http_request_id, "Content-Type", r->content_type, 0);
    if (result < 0) {
        W2_ERR("Failed to add Content-Type request header, error = %#x\n", (unsigned)result);
        return result;
    }

    UserContext *user_ctx = lib_get_user_context(r->parent_ctx, (int32_t)(r->id >> 0x20));
    char bearer[1024];
    const size_t bearer_len =
        user_ctx ? ps4_np_handler_bearer_token(user_ctx->user_id, bearer, sizeof(bearer)) : 0;
    if (bearer_len != 0 && bearer_len < sizeof(bearer)) {
        char auth[sizeof(bearer) + 8];
        snprintf(auth, sizeof(auth), "Bearer %s", bearer);
        result = sceHttp2AddRequestHeader(http_request_id, "Authorization", auth, 0);
    }
    if (bearer_len == 0 || bearer_len >= sizeof(bearer) || result < 0) {
        W2_ERR("Failed to add Authorization request header\n");
    }

    // The real library adds several PSN headers here; shadNet does not use them.
    for (size_t i = 0; i < r->header_num; i++) {
        const int32_t rc = sceHttp2AddRequestHeader(http_request_id, r->headers[i].name, r->headers[i].value, 0);
        if (rc < 0) {
            W2_ERR("Failed to add request header, name = %s, value = %s, error = %#x\n", r->headers[i].name,
                   r->headers[i].value, (unsigned)rc);
            if (user_ctx) user_remove(user_ctx);
            return rc;
        }
    }
    if (user_ctx) user_remove(user_ctx);
    return result;
}

// Request::SendHttpRequest.
static int32_t request_send_http_request(Request *r, const void *data, uint64_t data_size) {
    int32_t result = 0;
    if (r->content_length != 0 && r->sent_data == 0) {
        result = sceHttp2SetRequestContentLength(r->http_request_id, r->content_length);
        if (result < 0) {
            W2_ERR("Failed to set content length, error = %#x\n", (unsigned)result);
            return result;
        }
    }
    if (!data || data_size == 0 || r->content_length == 0) {
        result = sceHttp2SendRequest(r->http_request_id, NULL, 0);
        if (result < 0) {
            W2_ERR("Failed to send request, error = %#x\n", (unsigned)result);
            return result;
        }
    }
    if (r->content_length <= (uint64_t)r->sent_data) return result; // nothing left to send
    const uint64_t left = r->content_length - (uint64_t)r->sent_data;
    const uint64_t actual_size = data_size < left ? data_size : left;
    result = sceHttp2SendRequest(r->http_request_id, data, actual_size);
    if (result < 0) {
        W2_ERR("Failed to send request, error = %#x\n", (unsigned)result);
        return result;
    }
    r->sent_data += (int32_t)actual_size;
    return result;
}

static int32_t request_get_all_response_headers(GuestContext *ctx, Request *r) {
    uint64_t header = 0, size = 0;
    const int32_t result = sceHttp2GetAllResponseHeaders(ctx, r->http_request_id, &header, &size);
    if (result < 0) {
        W2_ERR("Failed to get response headers, error = %#x\n", (unsigned)result);
        return result;
    }
    r->http_response_headers = header;
    r->http_response_header_size = size;
    return result;
}

static int32_t request_parse_response_headers(GuestContext *ctx, Request *r, const char *field_name, char *value,
                                              uint64_t value_size, uint64_t *value_size_out) {
    const char *headers = r->http_response_headers ? (const char *)(ctx->mem_base + r->http_response_headers) : NULL;
    const char *temp_val = NULL;
    uint64_t temp_size = 0;
    int32_t result =
        sceHttpParseResponseHeader(headers, r->http_response_header_size, field_name, &temp_val, &temp_size);
    if (result >= 0) {
        if (value) {
            memset(value, 0, value_size);
            memcpy(value, temp_val, value_size < temp_size ? value_size : temp_size);
        }
        if (value_size_out) *value_size_out = temp_size;
        result = 0;
    }
    return result;
}

//=============================================================================
// User contexts (np_web_api2_context.cpp, UserContext)
//=============================================================================

// UserContext::Initialize: the user agent and the context's HTTP/2 template. shadPS4 also sets
// a pre-send callback that only logs; its sceHttp2SetPreSendCallback is a stub returning
// ORBIS_OK, so that registration has no effect and is left out.
static int32_t user_initialize(UserContext *u) {
    char sw_version[8];
    memset(sw_version, 0, sizeof(sw_version));
    sceNpGetSdkVersion(sw_version);
    if (u->parent_ctx->name) {
        snprintf(u->user_agent, sizeof(u->user_agent), "NpWebApi2/%s (%s)", sw_version, u->parent_ctx->name);
    } else {
        snprintf(u->user_agent, sizeof(u->user_agent), "NpWebApi2/%s", sw_version);
    }
    // ORBIS_HTTP2_VERSION_2_0
    u->http_template_id = sceHttp2CreateTemplate(u->parent_ctx->http_ctx_id, u->user_agent, 2, 0);
    if (u->http_template_id < 0) {
        W2_ERR("Failed to create HTTP template, error = %#x\n", (unsigned)u->http_template_id);
        return u->http_template_id;
    }
    return 0;
}

static void user_check_timeout(UserContext *u) {
    lib_lock(u->parent_ctx);
    for (size_t i = 0; i < u->requests.len; i++) request_check_timeout(u->requests.vals[i]);
    lib_unlock(u->parent_ctx);
}

static int32_t user_create_callback(UserContext *u, IdMap *callbacks, uint32_t *counter, int32_t filter_id,
                                    uint64_t cb_func, uint64_t user_arg) {
    lib_lock(u->parent_ctx);
    const int32_t id = next_small_id(counter);
    PushCallback *cb = calloc(1, sizeof(*cb));
    if (!cb || !idmap_put(callbacks, id, cb)) {
        free(cb);
        lib_unlock(u->parent_ctx);
        return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    }
    cb->id = id;
    cb->filter_id = filter_id;
    cb->cb_func = cb_func;
    cb->user_arg = user_arg;
    lib_unlock(u->parent_ctx);
    return id;
}

static int32_t user_delete_callback(UserContext *u, IdMap *callbacks, int32_t callback_id, const char *kind) {
    lib_lock(u->parent_ctx);
    PushCallback *cb = idmap_get(callbacks, callback_id);
    if (!cb) {
        lib_unlock(u->parent_ctx);
        W2_ERR("No %s with id %#x\n", kind, (unsigned)callback_id);
        return ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_CALLBACK_NOT_FOUND;
    }
    while (cb->is_busy) {
        lib_unlock(u->parent_ctx);
        usleep_us(100000);
        lib_lock(u->parent_ctx);
    }
    idmap_erase(callbacks, callback_id);
    free(cb);
    lib_unlock(u->parent_ctx);
    return 0;
}

static int64_t push_ctx_raw_id(const OrbisNpWebApi2PushEventPushContextId *id) {
    int64_t raw;
    memcpy(&raw, id, sizeof(raw));
    return raw;
}

// UserContext::CreatePushContext. The real library registers the context with NpManager's
// Push2 API and makes a random uuid; shadPS4 stores a running number in the uuid's first
// 8 bytes instead (PushEventPushContext::Initialize).
static int32_t user_create_push_context(UserContext *u, OrbisNpWebApi2PushEventPushContextId *out) {
    lib_lock(u->parent_ctx);
    while (u->push_contexts_busy) {
        lib_unlock(u->parent_ctx);
        usleep_us(10000);
        lib_lock(u->parent_ctx);
    }
    u->push_contexts_busy = true;
    PushContext *p = calloc(1, sizeof(*p));
    int32_t result = ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    if (p) {
        p->timeout = 5000;
        ++g_current_push_event_push_context_id;
        if (g_current_push_event_push_context_id < 0) g_current_push_event_push_context_id = 1;
        const int64_t new_id = g_current_push_event_push_context_id;
        memcpy(&p->id, &new_id, sizeof(new_id));
        if (idmap_put(&u->push_contexts, new_id, p)) {
            memcpy(out, &p->id, sizeof(*out));
            result = 0;
        } else {
            free(p);
        }
    }
    u->push_contexts_busy = false;
    lib_unlock(u->parent_ctx);
    return result;
}

static PushContext *user_get_push_context(UserContext *u, const OrbisNpWebApi2PushEventPushContextId *id) {
    lib_lock(u->parent_ctx);
    PushContext *p = idmap_get(&u->push_contexts, push_ctx_raw_id(id));
    lib_unlock(u->parent_ctx);
    return p;
}

static void user_delete_push_context(UserContext *u, PushContext *p) {
    lib_lock(u->parent_ctx);
    while (u->push_contexts_busy) {
        lib_unlock(u->parent_ctx);
        usleep_us(10000);
        lib_lock(u->parent_ctx);
    }
    u->push_contexts_busy = true;
    while (p->state == 2) { // a callback is running
        lib_unlock(u->parent_ctx);
        usleep_us(100000);
        lib_lock(u->parent_ctx);
    }
    idmap_erase(&u->push_contexts, push_ctx_raw_id(&p->id));
    free(p);
    u->push_contexts_busy = false;
    lib_unlock(u->parent_ctx);
}

static Request *user_get_request(UserContext *u, int64_t request_id) {
    lib_lock(u->parent_ctx);
    Request *r = idmap_get(&u->requests, request_id);
    if (r) req_add(r);
    lib_unlock(u->parent_ctx);
    return r;
}

static bool user_has_busy_requests(UserContext *u) {
    lib_lock(u->parent_ctx);
    for (size_t i = 0; i < u->requests.len; i++) {
        Request *r = u->requests.vals[i];
        req_add(r);
        const bool busy = req_is_busy(r);
        req_remove(r);
        if (busy) {
            lib_unlock(u->parent_ctx);
            return true;
        }
    }
    lib_unlock(u->parent_ctx);
    return false;
}

static void user_abort_all_requests(UserContext *u) {
    lib_lock(u->parent_ctx);
    for (size_t i = 0; i < u->requests.len; i++) request_abort(u->requests.vals[i]);
    lib_unlock(u->parent_ctx);
}

static void lib_remove_user_context(LibraryContext *l, int32_t user_ctx_id) {
    lib_lock(l);
    idmap_erase(&l->user_contexts, user_ctx_id);
    lib_unlock(l);
}

static void free_callbacks(IdMap *m) {
    for (size_t i = 0; i < m->len; i++) free(m->vals[i]);
    idmap_free(m);
}

// UserContext::Delete.
static void user_delete(UserContext *u) {
    if (u->http_template_id != 0) sceHttp2DeleteTemplate(u->http_template_id);
    lib_remove_user_context(u->parent_ctx, u->id);
    user_remove(u);
    for (size_t i = 0; i < u->requests.len; i++) request_delete(u->requests.vals[i], NULL);
    idmap_free(&u->requests);
    free_callbacks(&u->push_contexts);
    free_callbacks(&u->push_event_callbacks);
    free_callbacks(&u->push_context_callbacks);
    free(u);
}

//=============================================================================
// Library contexts (np_web_api2_context.cpp, LibraryContext)
//=============================================================================

static UserContext *lib_get_user_context(LibraryContext *l, int32_t user_ctx_id) {
    lib_lock(l);
    UserContext *u = idmap_get(&l->user_contexts, user_ctx_id);
    if (!u || u->deleting) {
        lib_unlock(l);
        return NULL;
    }
    user_add(u);
    lib_unlock(l);
    return u;
}

static UserContext *lib_get_user_context_by_user_id(LibraryContext *l, int32_t user_id) {
    if (user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) return NULL;
    lib_lock(l);
    for (size_t i = 0; i < l->user_contexts.len; i++) {
        UserContext *u = l->user_contexts.vals[i];
        if (u->user_id == user_id) {
            user_add(u);
            lib_unlock(l);
            return u;
        }
    }
    lib_unlock(l);
    return NULL;
}

static int32_t lib_create_user_context(LibraryContext *l, int32_t user_id) {
    lib_lock(l);
    if (l->user_contexts.len >= 0x10000) {
        lib_unlock(l);
        W2_ERR("Too many user contexts\n");
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_MAX;
    }
    int32_t id = 0;
    do {
        g_current_user_context_id++;
        if (g_current_user_context_id >= 0x10000) g_current_user_context_id = 1;
        id = (l->id << 0x10) | (int32_t)g_current_user_context_id;
    } while (idmap_contains(&l->user_contexts, id));
    UserContext *u = calloc(1, sizeof(*u));
    if (!u || !idmap_put(&l->user_contexts, id, u)) {
        free(u);
        lib_unlock(l);
        return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    }
    u->id = id;
    u->user_id = user_id;
    u->parent_ctx = l;
    lib_unlock(l);
    return id;
}

static PushEventHandle *lib_get_handle(LibraryContext *l, int32_t handle_id) {
    lib_lock(l);
    PushEventHandle *h = idmap_get(&l->push_event_handles, handle_id);
    if (h) h->user_count++;
    lib_unlock(l);
    return h;
}

static PushEventFilter *lib_get_filter(LibraryContext *l, int32_t filter_id) {
    lib_lock(l);
    PushEventFilter *f = idmap_get(&l->push_event_filters, filter_id);
    lib_unlock(l);
    return f;
}

static LibraryContext *get_library_context(int32_t lib_ctx_id);

int32_t ps4_np_web_api2_abort_push_event_handle(int32_t lib_ctx_id, int32_t handle_id) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    PushEventHandle *h = lib_get_handle(l, handle_id);
    if (!h) {
        W2_ERR("No handle with id %#x\n", (unsigned)handle_id);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    }
    lib_lock(l);
    handle_abort(h);
    lib_unlock(l);
    h->user_count--;
    lib_remove_user(l);
    return 0;
}

static void lib_check_timeout(LibraryContext *l) {
    const uint64_t time = sceKernelGetProcessTime();
    lib_lock(l);
    for (size_t i = 0; i < l->user_contexts.len; i++) user_check_timeout(l->user_contexts.vals[i]);
    for (size_t i = 0; i < l->push_event_handles.len; i++) handle_check_timeout(l->push_event_handles.vals[i], time);
    lib_unlock(l);
}

static void lib_free(LibraryContext *l) {
    for (size_t i = 0; i < l->push_event_handles.len; i++) free(l->push_event_handles.vals[i]);
    idmap_free(&l->push_event_handles);
    for (size_t i = 0; i < l->push_event_filters.len; i++) filter_free(l->push_event_filters.vals[i]);
    idmap_free(&l->push_event_filters);
    idmap_free(&l->user_contexts);
    pthread_mutex_destroy(&l->lock);
    free(l->name);
    free(l);
}

//=============================================================================
// np_web_api2_internal.cpp
//=============================================================================

int32_t ps4_np_web_api2_create_library_context(int32_t http_ctx_id, int32_t type, uint64_t pool_size,
                                               const char *name) {
    pthread_mutex_lock(&g_mutex);
    if (g_lib_contexts.len >= 0x8000) {
        pthread_mutex_unlock(&g_mutex);
        W2_ERR("Too many library contexts\n");
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_MAX;
    }
    do {
        g_current_lib_context_id++;
        if (g_current_lib_context_id >= 0x8000) g_current_lib_context_id = 1;
    } while (idmap_contains(&g_lib_contexts, g_current_lib_context_id));

    LibraryContext *l = calloc(1, sizeof(*l));
    if (!l || (name && !(l->name = strdup(name)))) {
        free(l);
        pthread_mutex_unlock(&g_mutex);
        return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    }
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&l->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    l->id = g_current_lib_context_id;
    l->type = type;
    l->http_ctx_id = http_ctx_id;
    l->pool_size = pool_size;
    if (!idmap_put(&g_lib_contexts, l->id, l)) {
        lib_free(l);
        pthread_mutex_unlock(&g_mutex);
        return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    }
    const int32_t id = l->id;
    pthread_mutex_unlock(&g_mutex);
    return id;
}

static LibraryContext *get_library_context(int32_t lib_ctx_id) {
    pthread_mutex_lock(&g_mutex);
    LibraryContext *l = idmap_get(&g_lib_contexts, lib_ctx_id);
    if (!l || l->deleting) {
        pthread_mutex_unlock(&g_mutex);
        return NULL;
    }
    lib_add_user(l);
    pthread_mutex_unlock(&g_mutex);
    return l;
}

int32_t ps4_np_web_api2_get_memory_pool_stats(int32_t lib_ctx_id, OrbisNpWebApi2MemoryPoolStats *stats) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    if (stats) {
        memset(stats, 0, sizeof(*stats));
        stats->pool_size = l->pool_size;
    }
    lib_remove_user(l);
    return 0;
}

int32_t ps4_np_web_api2_create_push_event_handle(int32_t lib_ctx_id) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    lib_lock(l);
    const int32_t id = next_small_id(&g_current_push_event_handle_id);
    PushEventHandle *h = calloc(1, sizeof(*h));
    int32_t result = id;
    if (!h || !idmap_put(&l->push_event_handles, id, h)) {
        free(h);
        result = ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    } else {
        h->id = id;
    }
    lib_unlock(l);
    lib_remove_user(l);
    return result;
}

int32_t ps4_np_web_api2_set_handle_timeout(int32_t lib_ctx_id, int32_t handle_id, uint32_t timeout) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    PushEventHandle *h = lib_get_handle(l, handle_id);
    if (!h) {
        W2_ERR("No handle with id %#x\n", (unsigned)handle_id);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    }
    lib_lock(l);
    h->timeout = timeout;
    h->user_count--;
    lib_unlock(l);
    lib_remove_user(l);
    return 0;
}

int32_t ps4_np_web_api2_delete_push_event_handle(int32_t lib_ctx_id, int32_t handle_id) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    PushEventHandle *h = lib_get_handle(l, handle_id);
    if (!h) {
        W2_ERR("No handle with id %#x\n", (unsigned)handle_id);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    }
    // LibraryContext::DeletePushEventHandle.
    int32_t result = 0;
    lib_lock(l);
    if (h->deleting) {
        lib_unlock(l);
        W2_ERR("handle with id %#x is already deleted\n", (unsigned)handle_id);
        result = ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    } else {
        h->deleting = true;
        handle_abort(h);
        while (h->user_count > 1) {
            h->user_count--;
            lib_unlock(l);
            usleep_us(50000);
            lib_lock(l);
            h->user_count++;
        }
        idmap_erase(&l->push_event_handles, handle_id);
        free(h);
        lib_unlock(l);
    }
    lib_remove_user(l);
    return result;
}

int32_t ps4_np_web_api2_create_push_event_filter(int32_t lib_ctx_id, int32_t handle_id, const char *np_service_name,
                                                 uint32_t np_service_label, const Ps4NpWebApi2FilterParam *params,
                                                 uint64_t param_num, bool internal) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    // LibraryContext::SetHandleEndTime.
    lib_lock(l);
    PushEventHandle *h = idmap_get(&l->push_event_handles, handle_id);
    if (h) handle_set_end_time(h);

    // LibraryContext::CreatePushEventFilter.
    int32_t result;
    if (!h) {
        W2_ERR("No push event handle with id %#x\n", (unsigned)handle_id);
        result = ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    } else {
        h->user_count++;
        const int32_t id = next_small_id(&g_current_push_event_filter_id);
        PushEventFilter *f = calloc(1, sizeof(*f));
        if (!f || !(f->np_service_name = dup_cstr(np_service_name)) || !idmap_put(&l->push_event_filters, id, f)) {
            if (f) free(f->np_service_name);
            free(f);
            result = ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
        } else {
            f->id = id;
            f->np_service_label = np_service_label;
            f->internal = internal;
            result = filter_initialize(f, h, params, param_num);
            if (result < 0) {
                idmap_erase(&l->push_event_filters, id);
                filter_free(f);
            } else {
                result = id;
            }
        }
        h->user_count--;
    }
    lib_unlock(l);
    lib_remove_user(l);
    return result;
}

int32_t ps4_np_web_api2_delete_push_event_filter(int32_t lib_ctx_id, int32_t filter_id) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    lib_lock(l);
    PushEventFilter *f = idmap_get(&l->push_event_filters, filter_id);
    if (!f) {
        lib_unlock(l);
        W2_ERR("No filter with id %#x\n", (unsigned)filter_id);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_FILTER_NOT_FOUND;
    }
    idmap_erase(&l->push_event_filters, filter_id);
    filter_free(f);
    lib_unlock(l);
    lib_remove_user(l);
    return 0;
}

int32_t ps4_np_web_api2_terminate(int32_t lib_ctx_id) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    lib_lock(l);
    // LibraryContext::DeleteAllUserContexts: deleteUserContext removes each one from the map,
    // so the ids are taken first.
    const size_t n_users = l->user_contexts.len;
    int32_t *user_ids = n_users ? malloc(n_users * sizeof(*user_ids)) : NULL;
    for (size_t i = 0; user_ids && i < n_users; i++) user_ids[i] = (int32_t)l->user_contexts.keys[i];
    for (size_t i = 0; user_ids && i < n_users; i++) ps4_np_web_api2_delete_user_context(user_ids[i]);
    free(user_ids);
    l->user_contexts.len = 0;
    // LibraryContext::AbortAllPushEventHandles.
    for (size_t i = 0; i < l->push_event_handles.len; i++) {
        ps4_np_web_api2_abort_push_event_handle(l->id, (int32_t)l->push_event_handles.keys[i]);
    }
    if (l->deleting) {
        W2_ERR("Library context with id %#x is already deleted\n", (unsigned)lib_ctx_id);
        lib_unlock(l);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    l->deleting = true;
    for (;;) {
        bool handles_busy = false;
        for (size_t i = 0; i < l->push_event_handles.len && !handles_busy; i++) {
            handles_busy = ((PushEventHandle *)l->push_event_handles.vals[i])->user_count > 1;
        }
        if (!lib_is_busy(l) && !handles_busy) break;
        lib_unlock(l);
        usleep_us(50000);
        lib_lock(l);
    }
    lib_unlock(l);
    lib_remove_user(l);

    pthread_mutex_lock(&g_mutex);
    idmap_erase(&g_lib_contexts, lib_ctx_id);
    pthread_mutex_unlock(&g_mutex);
    lib_free(l);
    return 0;
}

int32_t ps4_np_web_api2_create_user_context(int32_t lib_ctx_id, int32_t user_id) {
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context with id %#x\n", (unsigned)lib_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    UserContext *u = lib_get_user_context_by_user_id(l, user_id);
    if (u) {
        W2_ERR("User context already exists for user id %d\n", user_id);
        user_remove(u);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_ALREADY_EXIST;
    }
    const int32_t user_ctx_id = lib_create_user_context(l, user_id);
    if (user_ctx_id < 0) {
        lib_remove_user(l);
        return user_ctx_id;
    }
    u = lib_get_user_context(l, user_ctx_id);
    user_remove(u);
    if (user_initialize(u) < 0) {
        // shadPS4 destroys the context and still returns its id.
        lib_remove_user_context(l, user_ctx_id);
        free(u);
    }
    lib_remove_user(l);
    return user_ctx_id;
}

int32_t ps4_np_web_api2_delete_user_context(int32_t user_ctx_id) {
    LibraryContext *l = get_library_context(user_ctx_id >> 0x10);
    if (!l) {
        W2_ERR("No library context for user context id %#x\n", (unsigned)user_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    lib_lock(l);
    UserContext *u = lib_get_user_context(l, user_ctx_id);
    if (!u) {
        W2_ERR("No user context with id %#x\n", (unsigned)user_ctx_id);
        lib_unlock(l);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    user_abort_all_requests(u);
    if (u->deleting) {
        W2_ERR("User context with id %#x is already deleted\n", (unsigned)user_ctx_id);
        user_remove(u);
        lib_unlock(l);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    u->deleting = true;
    while (user_is_busy(u) || user_has_busy_requests(u)) {
        lib_unlock(l);
        usleep_us(50000);
        lib_lock(l);
    }
    user_delete(u);
    lib_unlock(l);
    lib_remove_user(l);
    return 0;
}

// The library and user context of a user context id, both with a user added; the error when
// either is missing (nothing is held then).
static int32_t get_user_context(int32_t user_ctx_id, LibraryContext **lib_out, UserContext **user_out) {
    LibraryContext *l = get_library_context(user_ctx_id >> 0x10);
    if (!l) {
        W2_ERR("No library context for user context id %#x\n", (unsigned)user_ctx_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    UserContext *u = lib_get_user_context(l, user_ctx_id);
    if (!u) {
        W2_ERR("No user context with id %#x\n", (unsigned)user_ctx_id);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    *lib_out = l;
    *user_out = u;
    return 0;
}

static void put_user_context(LibraryContext *l, UserContext *u) {
    user_remove(u);
    lib_remove_user(l);
}

static int32_t register_callback(int32_t user_ctx_id, int32_t filter_id, uint64_t cb_func, uint64_t user_arg,
                                 bool push_context) {
    LibraryContext *l;
    UserContext *u;
    int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    if (!lib_get_filter(l, filter_id)) {
        W2_ERR("No push event filter with id %#x\n", (unsigned)filter_id);
        put_user_context(l, u);
        return ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_FILTER_NOT_FOUND;
    }
    if (push_context) {
        result = user_create_callback(u, &u->push_context_callbacks, &g_current_push_context_callback_id, filter_id,
                                      cb_func, user_arg);
    } else {
        result = user_create_callback(u, &u->push_event_callbacks, &g_current_push_event_callback_id, filter_id,
                                      cb_func, user_arg);
    }
    put_user_context(l, u);
    return result;
}

int32_t ps4_np_web_api2_register_push_event_callback(int32_t user_ctx_id, int32_t filter_id, uint64_t cb_func,
                                                     uint64_t user_arg) {
    return register_callback(user_ctx_id, filter_id, cb_func, user_arg, false);
}

int32_t ps4_np_web_api2_register_push_context_callback(int32_t user_ctx_id, int32_t filter_id, uint64_t cb_func,
                                                       uint64_t user_arg) {
    return register_callback(user_ctx_id, filter_id, cb_func, user_arg, true);
}

int32_t ps4_np_web_api2_unregister_push_event_callback(int32_t user_ctx_id, int32_t callback_id) {
    LibraryContext *l;
    UserContext *u;
    int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    result = user_delete_callback(u, &u->push_event_callbacks, callback_id, "push event callback");
    put_user_context(l, u);
    return result;
}

int32_t ps4_np_web_api2_unregister_push_context_callback(int32_t user_ctx_id, int32_t callback_id) {
    LibraryContext *l;
    UserContext *u;
    int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    result = user_delete_callback(u, &u->push_context_callbacks, callback_id, "push event push context callback");
    put_user_context(l, u);
    return result;
}

int32_t ps4_np_web_api2_create_push_context(int32_t user_ctx_id, OrbisNpWebApi2PushEventPushContextId *push_ctx_id) {
    LibraryContext *l;
    UserContext *u;
    int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    result = user_create_push_context(u, push_ctx_id);
    put_user_context(l, u);
    return result;
}

int32_t ps4_np_web_api2_start_push_context_callback(int32_t user_ctx_id,
                                                    const OrbisNpWebApi2PushEventPushContextId *push_ctx_id) {
    LibraryContext *l;
    UserContext *u;
    const int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    PushContext *p = user_get_push_context(u, push_ctx_id);
    if (!p) {
        W2_ERR("No push context with id %lld\n", (long long)push_ctx_raw_id(push_ctx_id));
        put_user_context(l, u);
        return ORBIS_NP_WEBAPI2_ERROR_PUSH_CONTEXT_NOT_FOUND;
    }
    p->started = true;
    put_user_context(l, u);
    return 0;
}

int32_t ps4_np_web_api2_delete_push_context(int32_t user_ctx_id, const OrbisNpWebApi2PushEventPushContextId *push_ctx_id) {
    LibraryContext *l;
    UserContext *u;
    const int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    PushContext *p = user_get_push_context(u, push_ctx_id);
    if (!p) {
        W2_ERR("No push context with id %lld\n", (long long)push_ctx_raw_id(push_ctx_id));
        put_user_context(l, u);
        return ORBIS_NP_WEBAPI2_ERROR_PUSH_CONTEXT_NOT_FOUND;
    }
    user_delete_push_context(u, p);
    put_user_context(l, u);
    return 0;
}

//=============================================================================
// Push event delivery
//=============================================================================

static void push_event_free(PushEvent *ev) {
    for (uint32_t i = 0; i < ev->extd_num; i++) {
        free(ev->extd_keys[i]);
        free(ev->extd_values[i]);
    }
    free(ev->extd_keys);
    free(ev->extd_values);
    free(ev->extd_value_lens);
    free(ev->np_service_name);
    free(ev->data_type);
    free(ev->data);
    free(ev);
}

static char *dup_n(const char *s, size_t n) {
    char *d = malloc(n + 1);
    if (d) {
        if (n) memcpy(d, s, n);
        d[n] = '\0';
    }
    return d;
}

// NpWebApi2::EnqueuePushEvent (the NP handler's push event sink).
static void enqueue_push_event(const Ps4NpPushEvent *in) {
    pthread_mutex_lock(&g_mutex);
    const bool none = g_lib_contexts.len == 0;
    pthread_mutex_unlock(&g_mutex);
    if (none) return;

    PushEvent *ev = calloc(1, sizeof(*ev));
    if (!ev) goto oom;
    ev->target_user_id = in->target_user_id;
    ev->np_service_label = in->np_service_label;
    ev->data_len = in->data_len;
    ev->from_online_id = in->from_online_id;
    ev->has_from = in->has_from;
    ev->to_online_id = in->to_online_id;
    ev->has_to = in->has_to;
    ev->from_account_id = in->from_account_id;
    ev->to_account_id = in->to_account_id;
    ev->np_service_name = dup_n(in->np_service_name, in->np_service_name_len);
    ev->data_type = dup_n(in->data_type, in->data_type_len);
    ev->data = dup_n(in->data, in->data_len);
    if (!ev->np_service_name || !ev->data_type || !ev->data) goto oom;
    if (in->extd_data_count) {
        ev->extd_keys = calloc(in->extd_data_count, sizeof(*ev->extd_keys));
        ev->extd_values = calloc(in->extd_data_count, sizeof(*ev->extd_values));
        ev->extd_value_lens = calloc(in->extd_data_count, sizeof(*ev->extd_value_lens));
        if (!ev->extd_keys || !ev->extd_values || !ev->extd_value_lens) goto oom;
        for (uint32_t i = 0; i < in->extd_data_count; i++) {
            const Ps4NpPushEventKeyValue *kv = &in->extd_data[i];
            ev->extd_num = i + 1;
            ev->extd_keys[i] = dup_n(kv->key, kv->key_len);
            ev->extd_values[i] = dup_n(kv->value, kv->value_len);
            ev->extd_value_lens[i] = kv->value_len;
            if (!ev->extd_keys[i] || !ev->extd_values[i]) goto oom;
        }
    }
    pthread_mutex_lock(&g_push_event_mutex);
    if (g_push_tail) {
        g_push_tail->next = ev;
    } else {
        g_push_head = ev;
    }
    g_push_tail = ev;
    pthread_mutex_unlock(&g_push_event_mutex);
    return;
oom:
    if (ev) push_event_free(ev);
    W2_ERR("out of memory, push event dropped\n");
}

typedef struct DeliveryList {
    Delivery *items;
    size_t len;
    size_t cap;
} DeliveryList;

static void delivery_list_free(DeliveryList *dl) {
    for (size_t i = 0; i < dl->len; i++) {
        free(dl->items[i].extd_keys);
        free(dl->items[i].extd_values);
        free(dl->items[i].extd_value_lens);
    }
    free(dl->items);
    memset(dl, 0, sizeof(*dl));
}

// The add_delivery lambda of UserContext::CollectPushEventDeliveries.
static Delivery *add_delivery(UserContext *u, const PushEvent *ev, DeliveryList *dl, int32_t callback_id,
                              int32_t filter_id, uint64_t user_arg) {
    PushEventFilter *f = lib_get_filter(u->parent_ctx, filter_id);
    if (!f) return NULL;
    const FilterParam *param = filter_matching_parameter(f, ev->np_service_name, ev->data_type);
    if (!param) return NULL;
    if (dl->len == dl->cap) {
        const size_t cap = dl->cap ? dl->cap * 2 : 4;
        Delivery *items = realloc(dl->items, cap * sizeof(*items));
        if (!items) return NULL;
        dl->items = items;
        dl->cap = cap;
    }
    Delivery *d = &dl->items[dl->len];
    memset(d, 0, sizeof(*d));
    d->user_ctx_id = u->id;
    d->callback_id = callback_id;
    d->user_arg = user_arg;
    snprintf(d->np_service_name, sizeof(d->np_service_name), "%s", f->np_service_name);
    d->np_service_label = f->np_service_label;
    if (ev->extd_num) {
        d->extd_keys = calloc(ev->extd_num, sizeof(*d->extd_keys));
        d->extd_values = calloc(ev->extd_num, sizeof(*d->extd_values));
        d->extd_value_lens = calloc(ev->extd_num, sizeof(*d->extd_value_lens));
        if (!d->extd_keys || !d->extd_values || !d->extd_value_lens) {
            free(d->extd_keys);
            free(d->extd_values);
            free(d->extd_value_lens);
            return NULL;
        }
    }
    // The extended data the filter parameter asks for, in the event's order.
    for (uint32_t i = 0; i < ev->extd_num; i++) {
        bool requested = false;
        for (uint64_t k = 0; k < param->key_num && !requested; k++) {
            const size_t n = strnlen(param->keys[k], NP_WEBAPI2_EXTD_DATA_KEY_SIZE);
            requested = strlen(ev->extd_keys[i]) == n && memcmp(ev->extd_keys[i], param->keys[k], n) == 0;
        }
        if (!requested) continue;
        snprintf(d->extd_keys[d->extd_num], NP_WEBAPI2_EXTD_DATA_KEY_SIZE, "%s", ev->extd_keys[i]);
        d->extd_values[d->extd_num] = ev->extd_values[i];
        d->extd_value_lens[d->extd_num] = ev->extd_value_lens[i];
        d->extd_num++;
    }
    dl->len++;
    return d;
}

// UserContext::CollectPushEventDeliveries.
static void user_collect_deliveries(UserContext *u, const PushEvent *ev, DeliveryList *dl) {
    lib_lock(u->parent_ctx);
    if (u->deleting || u->user_id != ev->target_user_id) {
        lib_unlock(u->parent_ctx);
        return;
    }
    for (size_t i = 0; i < u->push_event_callbacks.len; i++) {
        const PushCallback *cb = u->push_event_callbacks.vals[i];
        Delivery *d = add_delivery(u, ev, dl, cb->id, cb->filter_id, cb->user_arg);
        if (d) d->cb_func = cb->cb_func;
    }
    for (size_t p = 0; p < u->push_contexts.len; p++) {
        const PushContext *pc = u->push_contexts.vals[p];
        if (!pc->started) continue;
        for (size_t i = 0; i < u->push_context_callbacks.len; i++) {
            const PushCallback *cb = u->push_context_callbacks.vals[i];
            Delivery *d = add_delivery(u, ev, dl, cb->id, cb->filter_id, cb->user_arg);
            if (d) {
                d->push_ctx_cb_func = cb->cb_func;
                d->push_ctx_id = pc->id;
            }
        }
    }
    lib_unlock(u->parent_ctx);
}

// UserContext::CanDeliverPushEvent through canDeliverPushEvent.
static bool can_deliver(const Delivery *d) {
    LibraryContext *l;
    UserContext *u;
    if (get_user_context(d->user_ctx_id, &l, &u) < 0) return false;
    lib_lock(l);
    bool registered;
    if (d->push_ctx_cb_func) {
        registered = idmap_contains(&u->push_context_callbacks, d->callback_id) &&
                     idmap_contains(&u->push_contexts, push_ctx_raw_id(&d->push_ctx_id));
    } else {
        registered = idmap_contains(&u->push_event_callbacks, d->callback_id);
    }
    lib_unlock(l);
    put_user_context(l, u);
    return registered;
}

// The guest copies of a callback's arguments, allocated downwards on the calling thread's
// stack below its red zone.
typedef struct GuestFrame {
    GuestContext *ctx;
    uint64_t top;
} GuestFrame;

static uint64_t frame_put(GuestFrame *f, const void *src, size_t size, size_t align) {
    f->top = (f->top - size) & ~(uint64_t)(align - 1);
    memcpy(f->ctx->mem_base + f->top, src, size);
    return f->top;
}

typedef struct OrbisNpPeerAddressA {
    OrbisNpAccountId account_id;
    int32_t platform;
    char padding[4];
} OrbisNpPeerAddressA;

static void deliver(GuestContext *ctx, const PushEvent *ev, const Delivery *d) {
    GuestFrame f = {ctx, (ctx->rsp - 128) & ~(uint64_t)15};
    const uint64_t data = ev->data_len ? frame_put(&f, ev->data, ev->data_len + 1, 1) : 0;
    char data_type[NP_WEBAPI2_DATA_TYPE_SIZE] = {0};
    snprintf(data_type, sizeof(data_type), "%s", ev->data_type);
    const uint64_t g_data_type = frame_put(&f, data_type, sizeof(data_type), 1);
    const uint64_t service =
        d->np_service_name[0] ? frame_put(&f, d->np_service_name, strlen(d->np_service_name) + 1, 1) : 0;
    OrbisNpPeerAddressA to = {.account_id = ev->to_account_id, .platform = ORBIS_NP_PLATFORM_TYPE_PS4};
    OrbisNpPeerAddressA from = {.account_id = ev->from_account_id, .platform = ORBIS_NP_PLATFORM_TYPE_PS4};
    const uint64_t g_to = ev->to_account_id ? frame_put(&f, &to, sizeof(to), 8) : 0;
    const uint64_t g_from = ev->from_account_id ? frame_put(&f, &from, sizeof(from), 8) : 0;
    const uint64_t g_to_online = ev->has_to ? frame_put(&f, &ev->to_online_id, sizeof(ev->to_online_id), 4) : 0;
    const uint64_t g_from_online =
        ev->has_from ? frame_put(&f, &ev->from_online_id, sizeof(ev->from_online_id), 4) : 0;
    uint64_t g_extd = 0;
    if (d->extd_num) {
        uint64_t *values = malloc(d->extd_num * sizeof(*values));
        if (!values) {
            W2_ERR("out of memory, push event delivery skipped\n");
            return;
        }
        for (size_t i = 0; i < d->extd_num; i++) {
            values[i] = frame_put(&f, d->extd_values[i], d->extd_value_lens[i] + 1, 1);
        }
        f.top = (f.top - d->extd_num * sizeof(OrbisNpWebApi2PushEventExtdData)) & ~(uint64_t)15;
        g_extd = f.top;
        for (size_t i = 0; i < d->extd_num; i++) {
            OrbisNpWebApi2PushEventExtdData e;
            memset(&e, 0, sizeof(e));
            memcpy(e.extd_data_key, d->extd_keys[i], sizeof(e.extd_data_key));
            e.data = values[i];
            e.data_len = d->extd_value_lens[i];
            memcpy(ctx->mem_base + g_extd + i * sizeof(e), &e, sizeof(e));
        }
        free(values);
    }
    if (d->push_ctx_cb_func) {
        const uint64_t g_push_ctx_id = frame_put(&f, &d->push_ctx_id, sizeof(d->push_ctx_id), 8);
        const uint64_t args[16] = {
            (uint64_t)(int64_t)d->user_ctx_id, (uint64_t)(int64_t)d->callback_id, g_push_ctx_id,
            NP_WEBAPI2_PUSH_CONTEXT_CALLBACK_RECEIVED, service, d->np_service_label, g_to, g_to_online, g_from,
            g_from_online, g_data_type, data, ev->data_len, g_extd, d->extd_num, d->user_arg,
        };
        const uint64_t rsp = (f.top - 10 * 8) & ~(uint64_t)15;
        recomp_shim_call_guest_n(ctx, d->push_ctx_cb_func, rsp, args, 16);
    } else {
        const uint64_t args[14] = {
            (uint64_t)(int64_t)d->user_ctx_id, (uint64_t)(int64_t)d->callback_id, service, d->np_service_label,
            g_to, g_to_online, g_from, g_from_online, g_data_type, data, ev->data_len, g_extd, d->extd_num,
            d->user_arg,
        };
        const uint64_t rsp = (f.top - 8 * 8) & ~(uint64_t)15;
        recomp_shim_call_guest_n(ctx, d->cb_func, rsp, args, 14);
    }
}

void ps4_np_web_api2_process_push_events(GuestContext *ctx) {
    pthread_mutex_lock(&g_push_event_mutex);
    PushEvent *events = g_push_head;
    g_push_head = g_push_tail = NULL;
    pthread_mutex_unlock(&g_push_event_mutex);

    while (events) {
        PushEvent *ev = events;
        events = ev->next;

        pthread_mutex_lock(&g_mutex);
        const size_t n_libs = g_lib_contexts.len;
        int32_t *lib_ids = n_libs ? malloc(n_libs * sizeof(*lib_ids)) : NULL;
        for (size_t i = 0; lib_ids && i < n_libs; i++) lib_ids[i] = (int32_t)g_lib_contexts.keys[i];
        pthread_mutex_unlock(&g_mutex);

        DeliveryList dl = {0};
        for (size_t i = 0; lib_ids && i < n_libs; i++) {
            LibraryContext *l = get_library_context(lib_ids[i]);
            if (!l) continue;
            // LibraryContext::CollectPushEventDeliveries.
            lib_lock(l);
            for (size_t k = 0; k < l->user_contexts.len; k++) user_collect_deliveries(l->user_contexts.vals[k], ev, &dl);
            lib_unlock(l);
            lib_remove_user(l);
        }
        free(lib_ids);

        for (size_t i = 0; i < dl.len; i++) {
            if (can_deliver(&dl.items[i])) deliver(ctx, ev, &dl.items[i]);
        }
        delivery_list_free(&dl);
        push_event_free(ev);
    }
}

//=============================================================================
// Requests (np_web_api2_internal.cpp)
//=============================================================================

int32_t ps4_np_web_api2_create_request(int32_t user_ctx_id, const char *api_group, const char *path, const char *method,
                                       bool has_content, uint64_t content_length, const char *content_type,
                                       bool multipart, int64_t *request_id) {
    LibraryContext *l;
    UserContext *u;
    const int32_t result = get_user_context(user_ctx_id, &l, &u);
    if (result < 0) return result;
    if (strlen(api_group) >= 63) {
        W2_ERR("API group is too long\n");
        put_user_context(l, u);
        return ORBIS_NP_WEBAPI2_ERROR_PARAMETER_TOO_LONG;
    }

    // UserContext::CreateRequest.
    lib_lock(l);
    int64_t id = 0;
    do {
        g_current_request_id++;
        if (g_current_request_id >> 0x20 != 0) g_current_request_id = 1;
        id = ((int64_t)u->id << 0x20) | (int64_t)g_current_request_id;
    } while (idmap_contains(&u->requests, id));
    Request *r = calloc(1, sizeof(*r));
    if (r) {
        r->id = id;
        r->parent_ctx = l;
        r->multipart_supported = multipart;
        r->api_group = dup_cstr(api_group);
        r->path = dup_cstr(path);
        r->method = dup_cstr(method);
        r->content_type = dup_cstr(has_content ? content_type : "");
        r->content_length = has_content ? content_length : 0;
    }
    if (!r || !r->api_group || !r->path || !r->method || !r->content_type || !idmap_put(&u->requests, id, r)) {
        if (r) request_delete(r, NULL);
        lib_unlock(l);
        put_user_context(l, u);
        return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
    }
    lib_unlock(l);
    if (request_id) *request_id = id;
    put_user_context(l, u);
    return 0;
}

// The contexts and request of a request id, each with a user added; the error when one is
// missing (nothing is held then).
static int32_t get_request(int64_t request_id, LibraryContext **lib_out, UserContext **user_out, Request **req_out) {
    const int32_t lib_ctx_id = (int32_t)(request_id >> 0x30);
    const int32_t user_ctx_id = (int32_t)(request_id >> 0x20);
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context for request id %#llx\n", (unsigned long long)request_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    UserContext *u = lib_get_user_context(l, user_ctx_id);
    if (!u) {
        W2_ERR("No user context for request id %#llx\n", (unsigned long long)request_id);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    Request *r = user_get_request(u, request_id);
    if (!r) {
        W2_ERR("No request with id %#llx\n", (unsigned long long)request_id);
        put_user_context(l, u);
        return ORBIS_NP_WEBAPI2_ERROR_REQUEST_NOT_FOUND;
    }
    *lib_out = l;
    *user_out = u;
    *req_out = r;
    return 0;
}

static void put_request(LibraryContext *l, UserContext *u, Request *r) {
    req_remove(r);
    put_user_context(l, u);
}

int32_t ps4_np_web_api2_add_http_request_header(int64_t request_id, const char *field_name, const char *field_value) {
    LibraryContext *l;
    UserContext *u;
    Request *r;
    int32_t result = get_request(request_id, &l, &u, &r);
    if (result < 0) return result;
    if (r->sent) {
        W2_ERR("Request is already sent\n");
        put_request(l, u, r);
        return ORBIS_NP_WEBAPI2_ERROR_AFTER_SEND;
    }
    result = request_add_header(r, field_name, field_value);
    put_request(l, u, r);
    return result;
}

int32_t ps4_np_web_api2_set_request_timeout(int64_t request_id, uint32_t timeout) {
    LibraryContext *l;
    UserContext *u;
    Request *r;
    const int32_t result = get_request(request_id, &l, &u, &r);
    if (result < 0) return result;
    r->timeout = timeout;
    put_request(l, u, r);
    return 0;
}

// checkRequestStatus: the timeout or abort error, after which the request and its contexts
// are released; 0 otherwise.
static int32_t check_request_status(LibraryContext *l, UserContext *u, Request *r) {
    if (r->expired) {
        W2_ERR("Request timed out\n");
        put_request(l, u, r);
        return ORBIS_NP_WEBAPI2_ERROR_TIMEOUT;
    }
    if (r->aborted) {
        W2_ERR("Request aborted\n");
        put_request(l, u, r);
        return ORBIS_NP_WEBAPI2_ERROR_ABORTED;
    }
    return 0;
}

// Sets the send state and checks the request status under the lock.
static int32_t set_state_and_check(LibraryContext *l, UserContext *u, Request *r, int32_t state) {
    lib_lock(l);
    r->send_state = state;
    const int32_t result = check_request_status(l, u, r);
    lib_unlock(l);
    return result;
}

int32_t ps4_np_web_api2_send_request(GuestContext *ctx, int64_t request_id, int32_t part_index, const void *data,
                                     uint64_t data_size, OrbisNpWebApi2ResponseInformationOption *resp_info_option) {
    LibraryContext *l;
    UserContext *u;
    Request *r;
    int32_t result = get_request(request_id, &l, &u, &r);
    if (result < 0) return result;

    request_set_end_time(r);
    if (r->multipart_supported && part_index == 0) {
        W2_ERR("part_index 0 is prohibited for multipart requests\n");
        put_request(l, u, r);
        return ORBIS_NP_WEBAPI2_ERROR_PROHIBITED_FUNCTION_CALL;
    }
    // shadPS4 does not implement multipart sends yet: a multipart request sends nothing.
    if (!r->sent) r->sent = true;

    if ((result = set_state_and_check(l, u, r, 0)) != 0) return result;

    ps4_np_handler_start();
    if (!ps4_np_handler_enabled()) {
        W2_ERR("Cannot send request, you are not signed in to shadNet\n");
        put_request(l, u, r);
        return ORBIS_NP_WEBAPI2_ERROR_NOT_SIGNED_IN;
    }

    if (r->http_request_id == 0) {
        // shadPS4: base URL + path (shadNet does not use the API group in its endpoints).
        const char *base_url = ps4_np_handler_webapi_server();
        const size_t url_len = strlen(base_url) + strlen(r->path) + 1;
        char *url = malloc(url_len);
        if (!url) {
            put_request(l, u, r);
            return ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY;
        }
        snprintf(url, url_len, "%s%s", base_url, r->path);
        result = request_create_http_request(r, u->http_template_id, url);
        free(url);
        if (result < 0) {
            put_request(l, u, r);
            return result;
        }
    }

    if ((result = set_state_and_check(l, u, r, 3)) != 0) return result;

    if (!r->multipart_supported) result = request_send_http_request(r, data, data_size);

    if (result >= 0 && r->content_length == (uint64_t)r->sent_data) {
        result = request_get_all_response_headers(ctx, r);
        if (result >= 0) {
            int32_t http_status = 0;
            result = sceHttp2GetStatusCode(r->http_request_id, &http_status);
            if (result >= 0) {
                if (resp_info_option) resp_info_option->http_status = http_status;
                if (http_status >= 400) result = (int32_t)((uint32_t)http_status | 0x82f00000u);
            } else {
                W2_ERR("Failed to get http status code, error = %#x\n", (unsigned)result);
            }
        }
    }

    const int32_t result2 = set_state_and_check(l, u, r, 0);
    if (result2 != 0) return result2;
    r->end_time = 0;
    put_request(l, u, r);
    return result;
}

int32_t ps4_np_web_api2_get_http_response_header_data(GuestContext *ctx, int64_t request_id, const char *field_name,
                                                      char *value, uint64_t value_size, uint64_t *value_size_out) {
    LibraryContext *l;
    UserContext *u;
    Request *r;
    int32_t result = get_request(request_id, &l, &u, &r);
    if (result < 0) return result;
    result = request_parse_response_headers(ctx, r, field_name, value, value_size, value_size_out);
    put_request(l, u, r);
    return result;
}

int32_t ps4_np_web_api2_read_data(int64_t request_id, void *data, uint64_t size) {
    LibraryContext *l;
    UserContext *u;
    Request *r;
    int32_t result = get_request(request_id, &l, &u, &r);
    if (result < 0) return result;
    request_set_end_time(r);
    if ((result = set_state_and_check(l, u, r, 3)) != 0) return result;
    const int32_t result2 = sceHttp2ReadData(r->http_request_id, data, size);
    if ((result = set_state_and_check(l, u, r, 0)) != 0) return result;
    r->end_time = 0;
    put_request(l, u, r);
    return result2;
}

int32_t ps4_np_web_api2_abort_request(int64_t request_id) {
    LibraryContext *l;
    UserContext *u;
    Request *r;
    int32_t result = get_request(request_id, &l, &u, &r);
    if (result < 0) return result;
    req_remove(r);
    result = request_abort(r);
    put_user_context(l, u);
    return result;
}

int32_t ps4_np_web_api2_delete_request(int64_t request_id) {
    const int32_t lib_ctx_id = (int32_t)(request_id >> 0x30);
    const int32_t user_ctx_id = (int32_t)(request_id >> 0x20);
    LibraryContext *l = get_library_context(lib_ctx_id);
    if (!l) {
        W2_ERR("No library context for request id %#llx\n", (unsigned long long)request_id);
        return ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND;
    }
    lib_lock(l);
    UserContext *u = lib_get_user_context(l, user_ctx_id);
    if (!u) {
        W2_ERR("No user context for request id %#llx\n", (unsigned long long)request_id);
        lib_unlock(l);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND;
    }
    Request *r = user_get_request(u, request_id);
    if (!r) {
        W2_ERR("No request with id %#llx\n", (unsigned long long)request_id);
        user_remove(u);
        lib_unlock(l);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_REQUEST_NOT_FOUND;
    }
    if (r->deleting) {
        W2_ERR("Request with id %#llx is already being deleted\n", (unsigned long long)request_id);
        req_remove(r);
        user_remove(u);
        lib_unlock(l);
        lib_remove_user(l);
        return ORBIS_NP_WEBAPI2_ERROR_REQUEST_NOT_FOUND;
    }
    r->deleting = true;
    request_abort(r);
    while (req_is_busy(r)) {
        lib_unlock(l);
        usleep_us(50000);
        lib_lock(l);
    }
    idmap_erase(&u->requests, request_id);
    req_remove(r);
    int32_t http_request_id = 0;
    request_delete(r, &http_request_id);
    user_remove(u);
    lib_unlock(l);
    lib_remove_user(l);
    if (http_request_id != 0) sceHttp2DeleteRequest(http_request_id);
    return 0;
}

void ps4_np_web_api2_check_timeout(void) {
    const uint64_t current_time = sceKernelGetProcessTime();
    if (current_time < g_last_timeout_check + 1000) return; // too soon
    pthread_mutex_lock(&g_mutex);
    g_last_timeout_check = current_time;
    for (size_t i = 0; i < g_lib_contexts.len; i++) lib_check_timeout(g_lib_contexts.vals[i]);
    pthread_mutex_unlock(&g_mutex);
}

// RegisterLib: the push event pump runs from sceNpCheckCallback, and the NP handler queues
// the push events it receives.
__attribute__((constructor)) static void np_web_api2_register(void) {
    ps4_np_manager_register_np_callback("npwebapi2_push", ps4_np_web_api2_process_push_events);
    ps4_np_handler_add_push_event_sink(enqueue_push_event);
}

//=============================================================================
// Shims (np_web_api2.cpp)
//=============================================================================

static inline void *g2h(const GuestContext *ctx, uint64_t addr) {
    return addr ? (void *)(ctx->mem_base + addr) : NULL;
}

#define RET(expr)                             \
    do {                                      \
        ctx->rax = (uint64_t)(int64_t)(expr); \
        SHIM_RETURN();                        \
    } while (0)

void shim_sceNpWebApi2AbortRequest(GuestContext *ctx) {
    RET(ps4_np_web_api2_abort_request((int64_t)ctx->rdi));
}

void shim_sceNpWebApi2AddHttpRequestHeader(GuestContext *ctx) {
    const char *name = g2h(ctx, ctx->rsi), *value = g2h(ctx, ctx->rdx);
    if (!name || !value) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_add_http_request_header((int64_t)ctx->rdi, name, value));
}

void shim_sceNpWebApi2AddWebTraceTag(GuestContext *ctx) {
    const char *value = g2h(ctx, ctx->rsi);
    if (!value) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_add_http_request_header((int64_t)ctx->rdi, "X-Psn-WebTrace-Tag", value));
}

void shim_sceNpWebApi2CheckTimeout(GuestContext *ctx) {
    ps4_np_web_api2_check_timeout();
    SHIM_RETURN();
}

void shim_sceNpWebApi2CreateMultipartRequest(GuestContext *ctx) {
    const char *api_group = g2h(ctx, ctx->rsi), *path = g2h(ctx, ctx->rdx), *method = g2h(ctx, ctx->rcx);
    if (!api_group || !path || !method) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    int64_t id = 0;
    const int32_t result =
        ps4_np_web_api2_create_request((int32_t)ctx->rdi, api_group, path, method, false, 0, NULL, true, &id);
    if (result == 0 && ctx->r8) *(int64_t *)g2h(ctx, ctx->r8) = id;
    RET(result);
}

void shim_sceNpWebApi2CreateRequest(GuestContext *ctx) {
    const char *api_group = g2h(ctx, ctx->rsi), *path = g2h(ctx, ctx->rdx), *method = g2h(ctx, ctx->rcx);
    const OrbisNpWebApi2ContentParameter *content = g2h(ctx, ctx->r8);
    if (!api_group || !path || !method) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    if (content && content->content_length != 0 && !content->content_type) {
        RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_CONTENT_PARAMETER);
    }
    int64_t id = 0;
    const int32_t result = ps4_np_web_api2_create_request(
        (int32_t)ctx->rdi, api_group, path, method, content != NULL, content ? content->content_length : 0,
        content ? (const char *)g2h(ctx, content->content_type) : NULL, false, &id);
    if (result == 0 && ctx->r9) *(int64_t *)g2h(ctx, ctx->r9) = id;
    RET(result);
}

void shim_sceNpWebApi2CreateUserContext(GuestContext *ctx) {
    const int32_t lib_ctx_id = (int32_t)ctx->rdi, user_id = (int32_t)ctx->rsi;
    if (lib_ctx_id >= 0x8000) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_LIB_CONTEXT_ID);
    if (user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_create_user_context(lib_ctx_id, user_id));
}

void shim_sceNpWebApi2DeleteRequest(GuestContext *ctx) {
    RET(ps4_np_web_api2_delete_request((int64_t)ctx->rdi));
}

void shim_sceNpWebApi2DeleteUserContext(GuestContext *ctx) {
    RET(ps4_np_web_api2_delete_user_context((int32_t)ctx->rdi));
}

void shim_sceNpWebApi2GetHttpResponseHeaderValue(GuestContext *ctx) {
    const char *field = g2h(ctx, ctx->rsi);
    char *value = g2h(ctx, ctx->rdx);
    if (!field || !value || ctx->rcx == 0) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_get_http_response_header_data(ctx, (int64_t)ctx->rdi, field, value, ctx->rcx, NULL));
}

void shim_sceNpWebApi2GetHttpResponseHeaderValueLength(GuestContext *ctx) {
    const char *field = g2h(ctx, ctx->rsi);
    uint64_t *length = g2h(ctx, ctx->rdx);
    if (!field || !length) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_get_http_response_header_data(ctx, (int64_t)ctx->rdi, field, NULL, 0, length));
}

void shim_sceNpWebApi2GetMemoryPoolStats(GuestContext *ctx) {
    RET(ps4_np_web_api2_get_memory_pool_stats((int32_t)ctx->rdi, g2h(ctx, ctx->rsi)));
}

// The real library enables its debug type through sceLncUtilGetAppStatus; shadPS4 creates a
// normal context.
void shim_sceNpWebApi2Initialize(GuestContext *ctx) {
    RET(ps4_np_web_api2_create_library_context((int32_t)ctx->rdi, NP_WEBAPI2_CTX_NORMAL, ctx->rsi, NULL));
}

void shim_sceNpWebApi2InitializeForPresence(GuestContext *ctx) {
    RET(ps4_np_web_api2_create_library_context((int32_t)ctx->rdi, NP_WEBAPI2_CTX_PRESENCE, ctx->rsi, NULL));
}

void shim_sceNpWebApi2IntInitialize(GuestContext *ctx) {
    const OrbisNpWebApi2IntInitializeArgs *args = g2h(ctx, ctx->rdi);
    if (!args || args->struct_size != sizeof(*args)) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_create_library_context(args->lib_http_ctx_id, NP_WEBAPI2_CTX_INTERNAL, args->pool_size,
                                               g2h(ctx, args->name)));
}

void shim_sceNpWebApi2IntInitialize2(GuestContext *ctx) {
    const OrbisNpWebApi2IntInitialize2Args *args = g2h(ctx, ctx->rdi);
    if (!args || args->struct_size != sizeof(*args)) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_create_library_context(args->lib_http_ctx_id, NP_WEBAPI2_CTX_INTERNAL, args->pool_size,
                                               g2h(ctx, args->name)));
}

void shim_sceNpWebApi2PushEventAbortHandle(GuestContext *ctx) {
    RET(ps4_np_web_api2_abort_push_event_handle((int32_t)ctx->rdi, (int32_t)ctx->rsi));
}

void shim_sceNpWebApi2PushEventCreateFilter(GuestContext *ctx) {
    const char *service = g2h(ctx, ctx->rdx);
    const uint32_t label = (uint32_t)ctx->rcx;
    const OrbisNpWebApi2PushEventFilterParameter *in = g2h(ctx, ctx->r8);
    const uint64_t num = ctx->r9;
    if ((service && label == ORBIS_NP_INVALID_SERVICE_LABEL) || !in || num == 0) {
        RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    }
    Ps4NpWebApi2FilterParam *params = calloc(num, sizeof(*params));
    if (!params) RET(ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY);
    for (uint64_t i = 0; i < num; i++) {
        memcpy(params[i].data_type, in[i].data_type, sizeof(params[i].data_type));
        params[i].keys = g2h(ctx, in[i].extd_data_key);
        params[i].key_num = in[i].extd_data_key_num;
    }
    const int32_t result = ps4_np_web_api2_create_push_event_filter((int32_t)ctx->rdi, (int32_t)ctx->rsi, service,
                                                                    label, params, num, false);
    free(params);
    RET(result);
}

void shim_sceNpWebApi2PushEventCreateHandle(GuestContext *ctx) {
    RET(ps4_np_web_api2_create_push_event_handle((int32_t)ctx->rdi));
}

void shim_sceNpWebApi2PushEventCreatePushContext(GuestContext *ctx) {
    OrbisNpWebApi2PushEventPushContextId *id = g2h(ctx, ctx->rsi);
    if (!id) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_create_push_context((int32_t)ctx->rdi, id));
}

void shim_sceNpWebApi2PushEventDeleteFilter(GuestContext *ctx) {
    RET(ps4_np_web_api2_delete_push_event_filter((int32_t)ctx->rdi, (int32_t)ctx->rsi));
}

void shim_sceNpWebApi2PushEventDeleteHandle(GuestContext *ctx) {
    RET(ps4_np_web_api2_delete_push_event_handle((int32_t)ctx->rdi, (int32_t)ctx->rsi));
}

void shim_sceNpWebApi2PushEventDeletePushContext(GuestContext *ctx) {
    const OrbisNpWebApi2PushEventPushContextId *id = g2h(ctx, ctx->rsi);
    if (!id) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_delete_push_context((int32_t)ctx->rdi, id));
}

void shim_sceNpWebApi2PushEventRegisterCallback(GuestContext *ctx) {
    if (!ctx->rdx) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_register_push_event_callback((int32_t)ctx->rdi, (int32_t)ctx->rsi, ctx->rdx, ctx->rcx));
}

void shim_sceNpWebApi2PushEventRegisterPushContextCallback(GuestContext *ctx) {
    if (!ctx->rdx) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_register_push_context_callback((int32_t)ctx->rdi, (int32_t)ctx->rsi, ctx->rdx, ctx->rcx));
}

void shim_sceNpWebApi2PushEventSetHandleTimeout(GuestContext *ctx) {
    RET(ps4_np_web_api2_set_handle_timeout((int32_t)ctx->rdi, (int32_t)ctx->rsi, (uint32_t)ctx->rdx));
}

void shim_sceNpWebApi2PushEventStartPushContextCallback(GuestContext *ctx) {
    const OrbisNpWebApi2PushEventPushContextId *id = g2h(ctx, ctx->rsi);
    if (!id) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_start_push_context_callback((int32_t)ctx->rdi, id));
}

void shim_sceNpWebApi2PushEventUnregisterCallback(GuestContext *ctx) {
    RET(ps4_np_web_api2_unregister_push_event_callback((int32_t)ctx->rdi, (int32_t)ctx->rsi));
}

void shim_sceNpWebApi2PushEventUnregisterPushContextCallback(GuestContext *ctx) {
    RET(ps4_np_web_api2_unregister_push_context_callback((int32_t)ctx->rdi, (int32_t)ctx->rsi));
}

void shim_sceNpWebApi2ReadData(GuestContext *ctx) {
    void *data = g2h(ctx, ctx->rsi);
    if (!data || ctx->rdx == 0) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_read_data((int64_t)ctx->rdi, data, ctx->rdx));
}

void shim_sceNpWebApi2SendMultipartRequest(GuestContext *ctx) {
    const int32_t part_index = (int32_t)ctx->rsi;
    void *data = g2h(ctx, ctx->rdx);
    if (part_index <= 0 || !data || ctx->rcx == 0) RET(ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    RET(ps4_np_web_api2_send_request(ctx, (int64_t)ctx->rdi, part_index, data, ctx->rcx, g2h(ctx, ctx->r8)));
}

void shim_sceNpWebApi2SendRequest(GuestContext *ctx) {
    RET(ps4_np_web_api2_send_request(ctx, (int64_t)ctx->rdi, 0, g2h(ctx, ctx->rsi), ctx->rdx, g2h(ctx, ctx->rcx)));
}

void shim_sceNpWebApi2SetRequestTimeout(GuestContext *ctx) {
    RET(ps4_np_web_api2_set_request_timeout((int64_t)ctx->rdi, (uint32_t)ctx->rsi));
}

void shim_sceNpWebApi2Terminate(GuestContext *ctx) {
    RET(ps4_np_web_api2_terminate((int32_t)ctx->rdi));
}

// Stubs in shadPS4 as well.
PS4_HLE_STUB(sceNpWebApi2AddMultipartPart)
PS4_HLE_STUB(sceNpWebApi2IntCreateRequest)
PS4_HLE_STUB(sceNpWebApi2IntPushEventCreateCtxIndFilter)
PS4_HLE_STUB(sceNpWebApi2SetMultipartContentType)
PS4_HLE_STUB(Func_A9A31C5F6FBA6620)
// libSceNpWebApi2AsyncRestricted
PS4_HLE_STUB(Func_03D22863300D2B73)
PS4_HLE_STUB(Func_97296F7578AAD541)
PS4_HLE_STUB(Func_E0DF39A36F087DB9)
