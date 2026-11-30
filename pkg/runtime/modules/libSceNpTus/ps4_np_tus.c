// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNpTus (TUS and TSS), following shadPS4 src/core/libraries/np/np_tus and
// np_handler/np_handler_tus.cpp.
//
// Title contexts and requests are kept as in shadPS4: ids from 1 that are never reused, at most
// NP_TUS_MAX_TITLE_CTX title contexts and NP_TUS_MAX_REQUESTS requests. A title context records
// its service label and NP id; its requests run for the signed-in user with that online id
// (NpHandler::GetUserIdByOnlineId, user -1 when none). Every operation runs shadPS4's argument
// checks in shadPS4's order, then starts a new operation context on the request (the
// TusRequestCtx a std::shared_ptr kept alive: here a reference count, so a thread in WaitAsync
// keeps it after the request is deleted). Its first result is final; PollAsync and WaitAsync
// report it, AbortRequest and DeleteRequest complete it with ORBIS_NP_COMMUNITY_ERROR_ABORTED.
//
// The operations go to the shadNet server through the NP handler (libSceNp/ps4_np_handler.c):
// the user needs a shadNet session (else ORBIS_NP_ERROR_SIGNED_OUT, or
// ORBIS_NP_COMMUNITY_ERROR_NO_LOGIN before it is authenticated) and the title an NP
// communication id for the service label in npbind.dat (else
// ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT). An operation on the title context's own user is
// sent by account id, as NpHandler does. The reply fills the caller's outputs and completes the
// operation on the client's reader thread, also when the request was aborted or deleted
// meanwhile; an operation still waiting when the session ends completes with
// ORBIS_NP_ERROR_SIGNED_OUT.
//
// SetData buffers the chunks of a transfer on the request until totalSize bytes have arrived
// (each partial chunk completes with ORBIS_OK) and then sends the whole blob. GetData and
// TssGetData continue a transfer of the same target from where the previous call stopped.
// sceNpTssGetStorageAsync completes at once with ORBIS_OK (shadPS4's FakeAsyncComplete);
// sceNpTssGetStorage, sceNpTusChangeModeForOtherSaveDataOwners, sceNpTusCreateTitleCtx,
// sceNpTusSetThreadParam and sceNpTusSetTimeout are stubs in shadPS4 and here.
//
// Deviations from shadPS4:
//  - an operation that fails after its context was created (no session, no communication id,
//    out of memory) completes that context with the error, so WaitAsync returns it instead of
//    blocking forever on a context nothing will complete;
//  - online ids are copied into an OrbisNpId whole (16 characters); shadPS4's CopyNpHandle
//    keeps 15 and cuts a 16-character id.

#include "ps4_np_tus.h"
#include "ps4_kernel_sys.h"
#include "ps4_np_handler.h"
#include "ps4_npbind.h"
#include "shadnet_client.h"
#include "shadnet_pb.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

_Static_assert(sizeof(OrbisNpId) == 36, "OrbisNpId");
_Static_assert(sizeof(OrbisNpOnlineId) == 20, "OrbisNpOnlineId / OrbisNpTusVirtualUserId");
_Static_assert(sizeof(NpTusDataInfo) == 392, "OrbisNpTusDataInfo");
_Static_assert(sizeof(NpTusVariable) == 120, "OrbisNpTusVariable");
_Static_assert(sizeof(NpTusVariableA) == 120, "OrbisNpTusVariableA");
_Static_assert(sizeof(NpTusVariableForCrossSave) == 120, "OrbisNpTusVariableForCrossSave");
_Static_assert(sizeof(NpTusDataStatus) == 496, "OrbisNpTusDataStatus");
_Static_assert(sizeof(NpTusDataStatusA) == 528, "OrbisNpTusDataStatusA");
_Static_assert(sizeof(NpTusDataStatusForCrossSave) == 528, "OrbisNpTusDataStatusForCrossSave");
_Static_assert(sizeof(NpTssDataStatus) == 24, "OrbisNpTssDataStatus");
_Static_assert(sizeof(NpTssIfModifiedSinceParam) == 16, "OrbisNpTssIfModifiedSinceParam");
_Static_assert(offsetof(NpTusVariable, last_changed_date) == 44, "OrbisNpTusVariable layout");
_Static_assert(offsetof(NpTusVariableA, last_changed_author_id) == 52, "OrbisNpTusVariableA layout");
_Static_assert(offsetof(NpTusVariableForCrossSave, variable) == 88, "OrbisNpTusVariableForCrossSave layout");
_Static_assert(offsetof(NpTusDataStatusA, owner_account_id) == 496, "OrbisNpTusDataStatusA layout");

#define ONLINE_ID_LEN ORBIS_NP_ONLINEID_MAX_LENGTH

// TusRequestCtx: the result of one operation.
typedef struct TusCtx {
    uint32_t refs;
    bool has_result;
    int32_t result;
} TusCtx;

typedef struct {
    int32_t id; // 0 = free slot
    uint32_t service_label;
    OrbisNpId np_id;
} TusTitleCtx;

// NpTusDataXfer: the SetData / GetData / TssGetData transfer of a request.
typedef struct {
    bool active;
    int32_t slot_id;
    int64_t account_id;
    char vuser[ONLINE_ID_LEN + 1]; // the virtual user or owner online id ("" by account id)
    uint8_t *send_buf;             // SetData: the chunks so far
    uint64_t send_len;
    uint64_t total_size; // SetData: totalSize of the first chunk
    uint8_t info[384];   // SetData: info of the first chunk
    uint32_t info_len;
    uint64_t recv_offset; // GetData: bytes already handed to the game
} TusXfer;

typedef struct {
    int32_t id; // 0 = free slot
    int32_t title_ctx_id;
    TusCtx *ctx; // the current operation, NULL before the first
    TusXfer xfer;
} TusRequest;

static struct {
    pthread_mutex_t mutex;
    pthread_cond_t done; // broadcast whenever an operation gets its result
    TusTitleCtx ctx[NP_TUS_MAX_TITLE_CTX];
    TusRequest req[NP_TUS_MAX_REQUESTS];
    int32_t next_ctx_id;
    int32_t next_req_id;
} g_tus = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .done = PTHREAD_COND_INITIALIZER,
    .next_ctx_id = 1,
    .next_req_id = 1,
};

// Lock held.
static TusTitleCtx *title_find(int32_t id) {
    if (id == 0) return NULL;
    for (int i = 0; i < NP_TUS_MAX_TITLE_CTX; i++) {
        if (g_tus.ctx[i].id == id) return &g_tus.ctx[i];
    }
    return NULL;
}

// Lock held.
static TusRequest *req_find(int32_t id) {
    if (id == 0) return NULL;
    for (int i = 0; i < NP_TUS_MAX_REQUESTS; i++) {
        if (g_tus.req[i].id == id) return &g_tus.req[i];
    }
    return NULL;
}

// Lock held. TusRequestCtx::SetResult: the first result is final.
static void tctx_set_result(TusCtx *c, int32_t result) {
    if (c->has_result) return;
    c->has_result = true;
    c->result = result;
    pthread_cond_broadcast(&g_tus.done);
}

// Lock held.
static void tctx_unref(TusCtx *c) {
    if (--c->refs == 0) free(c);
}

// Lock held.
static void xfer_reset(TusXfer *x) {
    free(x->send_buf);
    memset(x, 0, sizeof(*x));
}

// Lock held. NpTusDataXfer::SameTarget.
static bool xfer_same(const TusXfer *x, int32_t slot_id, int64_t account_id, const char *vuser) {
    return x->active && x->slot_id == slot_id && x->account_id == account_id && strcmp(x->vuser, vuser) == 0;
}

// Lock held. NpTusDataXfer::Begin.
static void xfer_begin(TusXfer *x, int32_t slot_id, int64_t account_id, const char *vuser) {
    xfer_reset(x);
    x->active = true;
    x->slot_id = slot_id;
    x->account_id = account_id;
    snprintf(x->vuser, sizeof(x->vuser), "%s", vuser);
}

// Lock held. Erases a request; a thread waiting on its operation keeps the context.
static void req_erase(TusRequest *q) {
    if (q->ctx) {
        tctx_set_result(q->ctx, NP_TUS_ERROR_ABORTED);
        tctx_unref(q->ctx);
    }
    xfer_reset(&q->xfer);
    memset(q, 0, sizeof(*q));
}

// An online id (at most 16 characters, not necessarily NUL-terminated) as a C string.
static void online_id_str(const char *data, char out[ONLINE_ID_LEN + 1]) {
    const size_t n = strnlen(data, ONLINE_ID_LEN);
    memcpy(out, data, n);
    out[n] = '\0';
}

//=============================================================================
// Title contexts and requests
//=============================================================================

int32_t ps4_np_tus_create_np_title_ctx(OrbisNpServiceLabel service_label, const OrbisNpId *np_id) {
    if (!np_id) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    if (service_label == NP_TUS_INVALID_SERVICE_LABEL) return NP_TUS_ERROR_INVALID_ARGUMENT;
    // shadPS4's NpHandler runs from boot; here it starts with the first NP library that needs it.
    ps4_np_handler_start();
    pthread_mutex_lock(&g_tus.mutex);
    int32_t r = NP_TUS_ERROR_TOO_MANY_OBJECTS;
    for (int i = 0; i < NP_TUS_MAX_TITLE_CTX; i++) {
        if (g_tus.ctx[i].id == 0) {
            g_tus.ctx[i].id = r = g_tus.next_ctx_id++;
            g_tus.ctx[i].service_label = service_label;
            g_tus.ctx[i].np_id = *np_id;
            break;
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return r;
}

int32_t ps4_np_tus_create_np_title_ctx_a(OrbisNpServiceLabel service_label, int32_t user_id, uint32_t sdk_version) {
    // sceNpGetNpId.
    if (user_id == -1) return sdk_version < 0x9000000u ? (int32_t)ORBIS_NP_ERROR_USER_NOT_FOUND : (int32_t)ORBIS_NP_ERROR_INVALID_ARGUMENT;
    ps4_np_handler_start();
    if (!ps4_np_handler_config()->enabled || !ps4_np_handler_is_signed_in(user_id)) return NP_TUS_ERROR_SIGNED_OUT;
    const OrbisNpId np_id = ps4_np_handler_np_id(user_id);
    return ps4_np_tus_create_np_title_ctx(service_label, &np_id);
}

int32_t ps4_np_tus_delete_np_title_ctx(int32_t ctx_id) {
    pthread_mutex_lock(&g_tus.mutex);
    TusTitleCtx *c = title_find(ctx_id);
    if (c) {
        for (int i = 0; i < NP_TUS_MAX_REQUESTS; i++) {
            if (g_tus.req[i].id != 0 && g_tus.req[i].title_ctx_id == ctx_id) req_erase(&g_tus.req[i]);
        }
        memset(c, 0, sizeof(*c));
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return c ? 0 : NP_TUS_ERROR_INVALID_ID;
}

int32_t ps4_np_tus_create_request(int32_t title_ctx_id) {
    pthread_mutex_lock(&g_tus.mutex);
    int32_t r = NP_TUS_ERROR_INVALID_ID;
    if (title_find(title_ctx_id)) {
        r = NP_TUS_ERROR_TOO_MANY_OBJECTS;
        for (int i = 0; i < NP_TUS_MAX_REQUESTS; i++) {
            if (g_tus.req[i].id == 0) {
                g_tus.req[i].id = r = g_tus.next_req_id++;
                g_tus.req[i].title_ctx_id = title_ctx_id;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return r;
}

int32_t ps4_np_tus_delete_request(int32_t req_id) {
    pthread_mutex_lock(&g_tus.mutex);
    TusRequest *q = req_find(req_id);
    if (q) req_erase(q);
    pthread_mutex_unlock(&g_tus.mutex);
    return q ? 0 : NP_TUS_ERROR_INVALID_ID;
}

int32_t ps4_np_tus_abort_request(int32_t req_id) {
    pthread_mutex_lock(&g_tus.mutex);
    TusRequest *q = req_find(req_id);
    if (q && q->ctx) tctx_set_result(q->ctx, NP_TUS_ERROR_ABORTED);
    pthread_mutex_unlock(&g_tus.mutex);
    return q ? 0 : NP_TUS_ERROR_INVALID_ID;
}

int32_t ps4_np_tus_poll_async(int32_t req_id, int32_t *result) {
    pthread_mutex_lock(&g_tus.mutex);
    const TusRequest *q = req_find(req_id);
    int32_t r = NP_TUS_ERROR_INVALID_ID;
    if (q) {
        r = NP_TUS_POLL_ASYNC_RUNNING; // also before the first operation
        if (q->ctx && q->ctx->has_result) {
            if (result) *result = q->ctx->result;
            r = 0;
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return r;
}

int32_t ps4_np_tus_wait_async(int32_t req_id, int32_t *result) {
    pthread_mutex_lock(&g_tus.mutex);
    const TusRequest *q = req_find(req_id);
    int32_t r = NP_TUS_ERROR_INVALID_ID;
    if (q) {
        r = NP_TUS_ERROR_INVALID_ARGUMENT; // no operation started
        TusCtx *c = q->ctx;
        if (c) {
            c->refs++;
            while (!c->has_result) {
                pthread_cond_wait(&g_tus.done, &g_tus.mutex);
            }
            if (result) *result = c->result;
            tctx_unref(c);
            r = 0;
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return r;
}

// The end of every operation: an asynchronous variant returns its start result; a synchronous
// one returns a failed start, or what WaitAsync reports.
static int32_t finish(int32_t req_id, int32_t r, bool is_async) {
    if (r < 0 || is_async) return r;
    int32_t result = 0;
    const int32_t w = ps4_np_tus_wait_async(req_id, &result);
    return w < 0 ? w : result;
}

//=============================================================================
// Replies (shadPS4 NpHandler::OnTusReply)
//=============================================================================

// An operation waiting for its reply (shadPS4 PendingTusRequest).
typedef struct TusOp {
    TusCtx *ctx; // referenced
    uint16_t cmd;
    NpTusOutKind out;
    void *array; // variables or data statuses
    uint64_t array_num;
    uint32_t *total_out; // GetFriends*: hits
    // TusGetData
    void *status;
    uint64_t status_cap;
    uint64_t data_offset;
    // TusGetData and TssGetData
    uint8_t *data_out;
    uint64_t data_guest;
    uint64_t data_cap;
    // TssGetData
    NpTssDataStatus *tss_status;
    uint64_t *content_length;
} TusOp;

static uint64_t min_u64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static void copy_np_id(OrbisNpId *dst, ShadPbBytes src) {
    memset(dst, 0, sizeof(*dst));
    memcpy(dst->handle.data, src.data, min_u64(src.len, sizeof(dst->handle.data)));
}

static void copy_online_id(OrbisNpOnlineId *dst, ShadPbBytes src) {
    memcpy(dst->data, src.data, min_u64(src.len, sizeof(dst->data)));
}

static void copy_info(NpTusDataInfo *dst, ShadPbBytes src) {
    dst->size = src.len;
    memcpy(dst->data, src.data, min_u64(src.len, sizeof(dst->data)));
}

// Response entry s into slot i of the operation's variable array.
static void fill_variable(const TusOp *op, uint64_t i, const ShadPb_TusVariable *s) {
    switch (op->out) {
    case NP_TUS_OUT_PLAIN: {
        NpTusVariable *v = (NpTusVariable *)op->array + i;
        memset(v, 0, sizeof(*v));
        copy_np_id(&v->owner_id, s->ownerNpId);
        v->has_data = s->set ? 1 : 0;
        v->last_changed_date = s->lastChangedDate;
        copy_np_id(&v->last_changed_author_id, s->lastChangedAuthorNpId);
        v->variable = s->variable;
        v->old_variable = s->oldVariable;
        v->owner_account_id = (OrbisNpAccountId)s->ownerAccountId;
        v->last_changed_author_account_id = (OrbisNpAccountId)s->lastChangedAuthorAccountId;
        break;
    }
    case NP_TUS_OUT_A: {
        NpTusVariableA *v = (NpTusVariableA *)op->array + i;
        memset(v, 0, sizeof(*v));
        copy_online_id(&v->owner_id, s->ownerNpId);
        v->has_data = s->set ? 1 : 0;
        v->last_changed_date = s->lastChangedDate;
        copy_online_id(&v->last_changed_author_id, s->lastChangedAuthorNpId);
        v->variable = s->variable;
        v->old_variable = s->oldVariable;
        v->owner_account_id = (OrbisNpAccountId)s->ownerAccountId;
        v->last_changed_author_account_id = (OrbisNpAccountId)s->lastChangedAuthorAccountId;
        break;
    }
    case NP_TUS_OUT_CROSS_SAVE: {
        NpTusVariableForCrossSave *v = (NpTusVariableForCrossSave *)op->array + i;
        memset(v, 0, sizeof(*v));
        copy_np_id(&v->owner_id, s->ownerNpId);
        v->has_data = s->set ? 1 : 0;
        v->last_changed_date = s->lastChangedDate;
        copy_np_id(&v->last_changed_author_id, s->lastChangedAuthorNpId);
        v->variable = s->variable;
        v->old_variable = s->oldVariable;
        v->owner_account_id = (OrbisNpAccountId)s->ownerAccountId;
        v->last_changed_author_account_id = (OrbisNpAccountId)s->lastChangedAuthorAccountId;
        break;
    }
    }
}

// Response status s (NULL: an absent one) into dst, a data status of the out layout.
static void fill_status(NpTusOutKind out, void *dst, const ShadPb_TusDataStatus *s) {
    static const ShadPb_TusDataStatus empty;
    if (!s) s = &empty;
    switch (out) {
    case NP_TUS_OUT_PLAIN: {
        NpTusDataStatus *d = dst;
        memset(d, 0, sizeof(*d));
        copy_np_id(&d->owner_id, s->ownerNpId);
        d->has_data = s->set ? 1 : 0;
        d->last_changed_date = s->lastChangedDate;
        copy_np_id(&d->last_changed_author_id, s->lastChangedAuthorNpId);
        d->data_size = s->dataSize;
        copy_info(&d->info, s->info);
        break;
    }
    case NP_TUS_OUT_A: {
        NpTusDataStatusA *d = dst;
        memset(d, 0, sizeof(*d));
        copy_online_id(&d->owner_id, s->ownerNpId);
        d->has_data = s->set ? 1 : 0;
        d->last_changed_date = s->lastChangedDate;
        copy_online_id(&d->last_changed_author_id, s->lastChangedAuthorNpId);
        d->data_size = s->dataSize;
        copy_info(&d->info, s->info);
        d->owner_account_id = (OrbisNpAccountId)s->ownerAccountId;
        d->last_changed_author_account_id = (OrbisNpAccountId)s->lastChangedAuthorAccountId;
        break;
    }
    case NP_TUS_OUT_CROSS_SAVE: {
        NpTusDataStatusForCrossSave *d = dst;
        memset(d, 0, sizeof(*d));
        copy_np_id(&d->owner_id, s->ownerNpId);
        d->has_data = s->set ? 1 : 0;
        d->last_changed_date = s->lastChangedDate;
        copy_np_id(&d->last_changed_author_id, s->lastChangedAuthorNpId);
        d->data_size = s->dataSize;
        copy_info(&d->info, s->info);
        d->owner_account_id = (OrbisNpAccountId)s->ownerAccountId;
        d->last_changed_author_account_id = (OrbisNpAccountId)s->lastChangedAuthorAccountId;
        break;
    }
    }
}

static size_t variable_size(NpTusOutKind out) {
    return out == NP_TUS_OUT_PLAIN ? sizeof(NpTusVariable)
                                   : out == NP_TUS_OUT_A ? sizeof(NpTusVariableA) : sizeof(NpTusVariableForCrossSave);
}

static size_t status_size(NpTusOutKind out) {
    return out == NP_TUS_OUT_PLAIN ? sizeof(NpTusDataStatus)
                                   : out == NP_TUS_OUT_A ? sizeof(NpTusDataStatusA) : sizeof(NpTusDataStatusForCrossSave);
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Decodes a u32-prefixed protobuf reply body; false when it is short or malformed.
static bool decode_body(const uint8_t *body, size_t len, const ShadPbMessageDesc *desc, void *msg, ShadPbArena *a) {
    if (len < 4) return false;
    const uint32_t n = le32(body);
    return 4 + (size_t)n <= len && shadpb_decode(desc, body + 4, n, msg, a);
}

static int32_t tus_error_from_reply(uint8_t error) {
    switch (error) {
    case SHADNET_ERR_UNAUTHORIZED: return NP_TUS_SERVER_ERROR_FORBIDDEN;
    case SHADNET_ERR_NOT_FOUND: return NP_TUS_SERVER_ERROR_USER_PROFILE_NOT_FOUND; // owner not registered
    case SHADNET_ERR_DB_FAIL: return NP_TUS_SERVER_ERROR_INTERNAL_SERVER_ERROR;
    case SHADNET_ERR_COND_FAIL: return NP_TUS_SERVER_ERROR_CONDITIONS_NOT_SATISFIED;
    default: return NP_TUS_ERROR_BAD_RESPONSE;
    }
}

// The outputs of a successful reply; returns the operation's result.
static int32_t on_reply_body(const TusOp *op, const uint8_t *body, size_t len, ShadPbArena *arena) {
    switch (op->cmd) {
    case SHADNET_CMD_TUS_GET_MULTI_SLOT_VARIABLE:
    case SHADNET_CMD_TUS_TRY_AND_SET_VARIABLE:
    case SHADNET_CMD_TUS_GET_MULTI_USER_VARIABLE:
    case SHADNET_CMD_TUS_GET_FRIENDS_VARIABLE:
    case SHADNET_CMD_TUS_ADD_AND_GET_VARIABLE: {
        ShadPb_TusVariableResponse resp;
        if (!decode_body(body, len, &shadpb_TusVariableResponse_desc, &resp, arena)) return NP_TUS_ERROR_BAD_RESPONSE;
        const uint64_t filled = op->array ? min_u64(op->array_num, resp.variables_count) : 0;
        for (uint64_t i = 0; i < filled; i++) fill_variable(op, i, &resp.variables[i]);
        // hits: the registered friends before startSerialRank and arrayNum apply.
        if (op->total_out) *op->total_out = resp.total ? resp.total : resp.variables_count;
        // The Get* operations count the variables read; AddAndGet and TryAndSet return 0.
        if (op->cmd == SHADNET_CMD_TUS_GET_MULTI_SLOT_VARIABLE || op->cmd == SHADNET_CMD_TUS_GET_MULTI_USER_VARIABLE ||
            op->cmd == SHADNET_CMD_TUS_GET_FRIENDS_VARIABLE) {
            return (int32_t)filled;
        }
        return 0;
    }
    case SHADNET_CMD_TSS_GET_DATA: {
        ShadPb_TssGetDataResponse resp;
        if (!decode_body(body, len, &shadpb_TssGetDataResponse_desc, &resp, arena)) return NP_TUS_ERROR_BAD_RESPONSE;
        if (op->data_out && resp.data.len > 0) memcpy(op->data_out, resp.data.data, min_u64(op->data_cap, resp.data.len));
        if (op->content_length) *op->content_length = resp.contentLength;
        if (op->tss_status) {
            memset(op->tss_status, 0, sizeof(*op->tss_status));
            op->tss_status->modified = resp.lastModified;
            op->tss_status->status = resp.statusCodeType;
            op->tss_status->content_length = resp.contentLength;
        }
        return 0;
    }
    case SHADNET_CMD_TUS_GET_DATA: {
        ShadPb_TusGetDataResponse resp;
        if (!decode_body(body, len, &shadpb_TusGetDataResponse_desc, &resp, arena)) return NP_TUS_ERROR_BAD_RESPONSE;
        uint64_t recv = 0;
        if (op->data_out && op->data_offset < resp.data.len) {
            recv = min_u64(op->data_cap, resp.data.len - op->data_offset);
            memcpy(op->data_out, resp.data.data + op->data_offset, recv);
        }
        if (op->status) {
            union {
                NpTusDataStatus plain;
                NpTusDataStatusA a;
                NpTusDataStatusForCrossSave cs;
            } tmp;
            fill_status(op->out, &tmp, resp.status);
            // The data field sits at the same offset in all three layouts.
            if (recv) tmp.plain.data = op->data_guest;
            const size_t full = status_size(op->out);
            memcpy(op->status, &tmp, op->status_cap ? min_u64(op->status_cap, full) : full);
        }
        return (int32_t)recv;
    }
    case SHADNET_CMD_TUS_GET_MULTI_SLOT_DATA_STATUS:
    case SHADNET_CMD_TUS_GET_MULTI_USER_DATA_STATUS:
    case SHADNET_CMD_TUS_GET_FRIENDS_DATA_STATUS: {
        ShadPb_TusDataStatusResponse resp;
        if (!decode_body(body, len, &shadpb_TusDataStatusResponse_desc, &resp, arena)) return NP_TUS_ERROR_BAD_RESPONSE;
        const uint64_t n = min_u64(op->array_num, resp.statuses_count);
        if (op->array) {
            for (uint64_t i = 0; i < n; i++) {
                fill_status(op->out, (uint8_t *)op->array + i * status_size(op->out), &resp.statuses[i]);
            }
        }
        if (op->total_out) *op->total_out = resp.total ? resp.total : resp.statuses_count;
        return (int32_t)n; // the statuses read
    }
    default:
        return 0; // Set* and Delete* carry no payload
    }
}

_Static_assert(offsetof(NpTusDataStatus, data) == offsetof(NpTusDataStatusA, data) &&
                   offsetof(NpTusDataStatus, data) == offsetof(NpTusDataStatusForCrossSave, data),
               "data status data field");

static void op_complete(TusOp *op, int32_t result) {
    pthread_mutex_lock(&g_tus.mutex);
    tctx_set_result(op->ctx, result);
    tctx_unref(op->ctx);
    pthread_mutex_unlock(&g_tus.mutex);
    free(op);
}

static void on_tus_reply(void *user, int32_t user_id, uint8_t error, const uint8_t *body, size_t len) {
    (void)user_id;
    TusOp *op = user;
    int32_t result;
    if (error != SHADNET_ERR_NO_ERROR) {
        result = tus_error_from_reply(error);
        fprintf(stderr, "[libSceNpTus] cmd %u: server error %u -> %#x\n", op->cmd, error, (unsigned)result);
    } else {
        ShadPbArena arena = {0};
        result = on_reply_body(op, body, len, &arena);
        shadpb_arena_free(&arena);
    }
    op_complete(op, result);
}

// FailPendingRequests: the session ended before the reply.
static void on_tus_fail(void *user, int32_t error) {
    op_complete(user, error);
}

static const Ps4NpReplyHandler g_tus_reply = {on_tus_reply, on_tus_fail};

//=============================================================================
// Sending (shadPS4 NpHandler::Tus* / TssGetData)
//=============================================================================

// The request an operation runs on (ResolveTus).
typedef struct {
    TusRequest *q;
    int32_t service_label;
    int32_t user_id;
    char self[ONLINE_ID_LEN + 1]; // the title context's online id
} TusCall;

// Lock held. ResolveTus.
static int32_t call_resolve(int32_t req_id, TusCall *c) {
    c->q = req_find(req_id);
    if (!c->q) return NP_TUS_ERROR_INVALID_ID;
    const TusTitleCtx *t = title_find(c->q->title_ctx_id);
    if (!t) return NP_TUS_ERROR_INVALID_ID;
    c->service_label = (int32_t)t->service_label;
    c->user_id = ps4_np_handler_user_by_online_id(&t->np_id.handle);
    online_id_str(t->np_id.handle.data, c->self);
    return 0;
}

// Lock held. A fresh operation context on the request (req->ctx = make_shared<TusRequestCtx>).
static int32_t call_new_ctx(const TusCall *c) {
    TusCtx *n = calloc(1, sizeof(*n));
    if (!n) return NP_TUS_ERROR_OUT_OF_MEMORY;
    n->refs = 1;
    if (c->q->ctx) tctx_unref(c->q->ctx);
    c->q->ctx = n;
    return 0;
}

// Lock held. A new operation record, or NULL when out of memory.
static TusOp *op_new(uint16_t cmd, NpTusOutKind out) {
    TusOp *op = calloc(1, sizeof(*op));
    if (op) {
        op->cmd = cmd;
        op->out = out;
    }
    return op;
}

// The owner fields of a request: ownerNpId always; then the virtual user, else the account id,
// else, for the session's own online id (or none), the session's account id.
typedef struct {
    ShadPbBytes owner_np_id;
    ShadPbBytes virtual_user;
    int64_t owner_account_id;
} TusOwner;

static ShadPbBytes str_bytes(const char *s) {
    ShadPbBytes b = {(const uint8_t *)s, (uint32_t)strlen(s)};
    return b;
}

static TusOwner owner_of(int32_t user_id, const char *owner_np_id, const char *vuser, int64_t account_id) {
    TusOwner o = {str_bytes(owner_np_id), {NULL, 0}, 0};
    if (vuser[0]) {
        o.virtual_user = str_bytes(vuser);
    } else if (account_id != 0) {
        o.owner_account_id = account_id;
    } else {
        const OrbisNpId own = ps4_np_handler_np_id(user_id);
        char self[ONLINE_ID_LEN + 1];
        online_id_str(own.handle.data, self);
        if (!owner_np_id[0] || strcasecmp(owner_np_id, self) == 0) {
            o.owner_account_id = (int64_t)ps4_np_handler_account_id(user_id);
        }
    }
    return o;
}

// Lock held. The session and communication id checks, then cmd with <comm id><u32 size><msg>.
// op (NULL: out of memory) belongs to the pending request on success and is freed on failure;
// a failure completes the operation context with its error.
static int32_t call_submit(const TusCall *c, TusOp *op, const ShadPbMessageDesc *desc, const void *msg) {
    TusCtx *ctx = c->q->ctx;
    int32_t r = op ? ps4_np_handler_session_status(c->user_id) : NP_TUS_ERROR_OUT_OF_MEMORY;
    char comm_id[PS4_NPBIND_COMM_ID_LEN];
    if (r == 0 && !ps4_np_handler_np_comm_id(c->service_label, comm_id)) {
        fprintf(stderr, "[libSceNpTus] no valid NP communication id (npbind.dat missing or blank); rejecting request\n");
        r = NP_TUS_ERROR_INVALID_ARGUMENT;
    }
    if (r == 0) {
        op->ctx = ctx;
        ctx->refs++;
        r = ps4_np_handler_send_request(c->user_id, op->cmd, comm_id, sizeof(comm_id), desc, msg, &g_tus_reply, op);
        if (r != 0) ctx->refs--;
    }
    if (r != 0) {
        free(op);
        tctx_set_result(ctx, r);
    }
    return r;
}

// The NP id target's owner: its online id, or the title context's when it is NULL or empty.
static void np_id_owner(const OrbisNpId *np_id, const char *self, char out[ONLINE_ID_LEN + 1]) {
    if (np_id && np_id->handle.data[0]) {
        online_id_str(np_id->handle.data, out);
    } else {
        snprintf(out, ONLINE_ID_LEN + 1, "%s", self);
    }
}

// The owner online id, virtual user and account id of a single target.
typedef struct {
    char owner[ONLINE_ID_LEN + 1];
    char vuser[ONLINE_ID_LEN + 1];
    int64_t account_id;
} TusTargetKey;

static TusTargetKey target_key(const NpTusTarget *t, const char *self) {
    TusTargetKey k;
    memset(&k, 0, sizeof(k));
    switch (t->kind) {
    case NP_TUS_TARGET_NP_ID: np_id_owner(t->np_id, self, k.owner); break;
    case NP_TUS_TARGET_VUSER: online_id_str(t->vuser->data, k.vuser); break;
    case NP_TUS_TARGET_ACCOUNT: k.account_id = (int64_t)t->account_id; break;
    }
    return k;
}

static bool any_negative(const int32_t *ids, int32_t n) {
    for (int32_t i = 0; i < n; i++) {
        if (ids[i] < 0) return true;
    }
    return false;
}

static bool vuser_empty(const OrbisNpOnlineId *v) {
    return v->data[0] == '\0';
}

// A target pointer the variant requires: the NP id or the virtual user.
static bool target_missing(const NpTusTarget *t) {
    return (t->kind == NP_TUS_TARGET_NP_ID && !t->np_id) || (t->kind == NP_TUS_TARGET_VUSER && !t->vuser);
}

// Lock held. Resolves the request, starts a new operation and sends it.
#define CALL_BEGIN(req_id, call)                      \
    int32_t r = call_resolve((req_id), &(call));      \
    if (r == 0) r = call_new_ctx(&(call))

//=============================================================================
// Variables
//=============================================================================

int32_t ps4_np_tus_get_multi_slot_variable(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                           void *variables, uint64_t variables_size, int32_t array_len,
                                           NpTusOutKind out, const void *option, bool is_async) {
    const bool vuser = target->kind == NP_TUS_TARGET_VUSER;
    if ((vuser && !target->vuser) || !slot_ids || !variables ||
        (vuser && out == NP_TUS_OUT_PLAIN && array_len < 1)) {
        return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (array_len < 1 || option) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_len > NP_TUS_MAX_SLOTS_PER_REQUEST) return NP_TUS_ERROR_TOO_MANY_SLOTID;
    if (any_negative(slot_ids, array_len)) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (variables_size != (uint64_t)array_len * variable_size(out)) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    if (vuser && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        ShadPb_TusGetMultiSlotVariableRequest msg = {
            .ownerNpId = o.owner_np_id,
            .slotIds = (int32_t *)slot_ids,
            .slotIds_count = (uint32_t)array_len,
            .ownerAccountId = o.owner_account_id,
            .virtualUser = o.virtual_user,
        };
        TusOp *op = op_new(SHADNET_CMD_TUS_GET_MULTI_SLOT_VARIABLE, out);
        if (op) {
            op->array = variables;
            op->array_num = (uint64_t)array_len;
        }
        r = call_submit(&c, op, &shadpb_TusGetMultiSlotVariableRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_set_multi_slot_variable(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                           const int64_t *variables, int32_t array_len, const void *option,
                                           bool is_async) {
    const bool vuser = target->kind == NP_TUS_TARGET_VUSER;
    if ((vuser && !target->vuser) || !slot_ids || !variables) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    if (array_len < 1 || option) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_len > NP_TUS_MAX_SLOTS_PER_REQUEST) return NP_TUS_ERROR_TOO_MANY_SLOTID;
    if (any_negative(slot_ids, array_len)) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (vuser && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        ShadPb_TusSetMultiSlotVariableRequest msg = {
            .ownerNpId = o.owner_np_id,
            .slotIds = (int32_t *)slot_ids,
            .slotIds_count = (uint32_t)array_len,
            .values = (int64_t *)variables,
            .values_count = (uint32_t)array_len,
            .ownerAccountId = o.owner_account_id,
            .virtualUser = o.virtual_user,
        };
        r = call_submit(&c, op_new(SHADNET_CMD_TUS_SET_MULTI_SLOT_VARIABLE, NP_TUS_OUT_PLAIN),
                        &shadpb_TusSetMultiSlotVariableRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_delete_multi_slot(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                     int32_t array_len, bool variables, const void *option, bool is_async) {
    const bool by_account = target->kind == NP_TUS_TARGET_ACCOUNT;
    if (target_missing(target) || !slot_ids || (!by_account && array_len < 1)) {
        return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (array_len < 1 || option) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_len > NP_TUS_MAX_SLOTS_PER_REQUEST) return NP_TUS_ERROR_TOO_MANY_SLOTID;
    if (any_negative(slot_ids, array_len)) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (target->kind == NP_TUS_TARGET_VUSER && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        if (variables) {
            ShadPb_TusDeleteMultiSlotVariableRequest msg = {
                .ownerNpId = o.owner_np_id,
                .virtualUser = o.virtual_user,
                .slotIds = (int32_t *)slot_ids,
                .slotIds_count = (uint32_t)array_len,
                .ownerAccountId = o.owner_account_id,
            };
            r = call_submit(&c, op_new(SHADNET_CMD_TUS_DELETE_MULTI_SLOT_VARIABLE, NP_TUS_OUT_PLAIN),
                            &shadpb_TusDeleteMultiSlotVariableRequest_desc, &msg);
        } else {
            ShadPb_TusDeleteMultiSlotDataRequest msg = {
                .ownerNpId = o.owner_np_id,
                .slotIds = (int32_t *)slot_ids,
                .slotIds_count = (uint32_t)array_len,
                .ownerAccountId = o.owner_account_id,
                .virtualUser = o.virtual_user,
            };
            r = call_submit(&c, op_new(SHADNET_CMD_TUS_DELETE_MULTI_SLOT_DATA, NP_TUS_OUT_PLAIN),
                            &shadpb_TusDeleteMultiSlotDataRequest_desc, &msg);
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

// The last-changed-author condition: an OrbisNpId (plain variants) or an account id.
typedef struct {
    bool has;
    int64_t account_id;
    char np_id[ONLINE_ID_LEN + 1];
} TusAuthor;

static TusAuthor author_of(const void *author, NpTusOutKind out) {
    TusAuthor a;
    memset(&a, 0, sizeof(a));
    a.has = author != NULL;
    if (author && out == NP_TUS_OUT_PLAIN) {
        online_id_str(((const OrbisNpId *)author)->handle.data, a.np_id);
    } else if (author) {
        a.account_id = (int64_t)*(const OrbisNpAccountId *)author;
    }
    return a;
}

int32_t ps4_np_tus_add_and_get_variable(int32_t req_id, const NpTusTarget *target, int32_t slot_id,
                                        int64_t in_variable, const void *author, const uint64_t *date,
                                        void *out_variable, uint64_t out_variable_size, NpTusOutKind out,
                                        const void *option, bool is_async) {
    const bool vuser = target->kind == NP_TUS_TARGET_VUSER;
    const bool missing = (vuser && !target->vuser) || !out_variable;
    if (out == NP_TUS_OUT_PLAIN) {
        if (option) return NP_TUS_ERROR_INVALID_ARGUMENT;
        if (missing) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
        if (slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
    } else if (vuser) {
        if (missing) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
        if (option || slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
    } else {
        if (option || slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
        if (missing) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (out_variable_size != variable_size(out)) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    if (vuser && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        const TusAuthor a = author_of(author, out);
        ShadPb_TusAddAndGetVariableRequest msg = {
            .ownerNpId = o.owner_np_id,
            .slotId = slot_id,
            .inValue = in_variable,
            .ownerAccountId = o.owner_account_id,
            .virtualUser = o.virtual_user,
            .hasAuthorCheck = a.has,
            .isLastChangedAuthor = a.account_id,
            .hasDateCheck = date != NULL,
            .isLastChangedDate = date ? *date : 0,
            .isLastChangedAuthorNpId = str_bytes(a.np_id),
        };
        TusOp *op = op_new(SHADNET_CMD_TUS_ADD_AND_GET_VARIABLE, out);
        if (op) {
            op->array = out_variable;
            op->array_num = 1;
        }
        r = call_submit(&c, op, &shadpb_TusAddAndGetVariableRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_try_and_set_variable(int32_t req_id, const NpTusTarget *target, int32_t slot_id, int32_t ope_type,
                                        int64_t variable, const int64_t *compare_value, const void *author,
                                        const uint64_t *date, void *result_variable, uint64_t result_variable_size,
                                        NpTusOutKind out, const void *option, bool is_async) {
    if (target_missing(target) || !result_variable) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    if (option || slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (ope_type < NP_TUS_OPETYPE_EQUAL || ope_type > NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        return out == NP_TUS_OUT_PLAIN ? NP_TUS_ERROR_INVALID_ARGUMENT : NP_TUS_ERROR_INVALID_TYPE;
    }
    if (result_variable_size != variable_size(out)) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    if (target->kind == NP_TUS_TARGET_VUSER && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        const TusAuthor a = author_of(author, out);
        // Without a compare value the server compares against the value itself.
        ShadPb_TusTryAndSetVariableRequest msg = {
            .ownerNpId = o.owner_np_id,
            .ownerAccountId = o.owner_account_id,
            .virtualUser = o.virtual_user,
            .slotId = slot_id,
            .opeType = ope_type,
            .value = variable,
            .hasCompare = compare_value != NULL,
            .compareValue = compare_value ? *compare_value : variable,
            .hasAuthorCheck = a.has,
            .isLastChangedAuthor = a.account_id,
            .hasDateCheck = date != NULL,
            .isLastChangedDate = date ? *date : 0,
            .isLastChangedAuthorNpId = str_bytes(a.np_id),
        };
        TusOp *op = op_new(SHADNET_CMD_TUS_TRY_AND_SET_VARIABLE, out);
        if (op) {
            op->array = result_variable;
            op->array_num = 1;
        }
        r = call_submit(&c, op, &shadpb_TusTryAndSetVariableRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

//=============================================================================
// Data
//=============================================================================

int32_t ps4_np_tus_get_multi_slot_data_status(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                              void *statuses, uint64_t statuses_size, int32_t array_len,
                                              NpTusOutKind out, const void *option, bool is_async) {
    const bool plain = out == NP_TUS_OUT_PLAIN;
    if (target_missing(target) || !slot_ids || !statuses || (plain && array_len < 1)) {
        return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (array_len < 1 || option) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_len > NP_TUS_MAX_SLOTS_PER_REQUEST) return plain ? NP_TUS_ERROR_TOO_MANY_NPID : NP_TUS_ERROR_TOO_MANY_SLOTID;
    if (any_negative(slot_ids, array_len)) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (statuses_size != (uint64_t)array_len * status_size(out)) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    if (target->kind == NP_TUS_TARGET_VUSER && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        ShadPb_TusGetMultiSlotDataStatusRequest msg = {
            .ownerNpId = o.owner_np_id,
            .slotIds = (int32_t *)slot_ids,
            .slotIds_count = (uint32_t)array_len,
            .ownerAccountId = o.owner_account_id,
            .virtualUser = o.virtual_user,
        };
        TusOp *op = op_new(SHADNET_CMD_TUS_GET_MULTI_SLOT_DATA_STATUS, out);
        if (op) {
            op->array = statuses;
            op->array_num = (uint64_t)array_len;
        }
        r = call_submit(&c, op, &shadpb_TusGetMultiSlotDataStatusRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_get_data(int32_t req_id, const NpTusTarget *target, int32_t slot_id, void *status,
                            uint64_t status_size, void *data, uint64_t data_guest, uint64_t recv_size,
                            NpTusOutKind out, const void *option, bool is_async) {
    const bool vuser = target->kind == NP_TUS_TARGET_VUSER;
    const bool missing = (vuser && !target->vuser) || !status || status_size == 0;
    if (out == NP_TUS_OUT_CROSS_SAVE) {
        if (option || slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
        if (missing) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
        if (status_size != sizeof(NpTusDataStatusForCrossSave)) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    } else {
        if (option) return NP_TUS_ERROR_INVALID_ARGUMENT;
        if (missing) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
        if (slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
    }
    if (vuser && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    int32_t r = call_resolve(req_id, &c);
    if (r == 0) {
        const TusTargetKey k = target_key(target, c.self);
        // The transfer key: the owner online id or virtual user, or the account id.
        const char *key = vuser ? k.vuser : k.owner;
        TusXfer *x = &c.q->xfer;
        if (!xfer_same(x, slot_id, k.account_id, key)) xfer_begin(x, slot_id, k.account_id, key);
        const uint64_t offset = x->recv_offset;
        if (data) x->recv_offset += recv_size;
        r = call_new_ctx(&c);
        if (r == 0) {
            const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
            ShadPb_TusGetDataRequest msg = {
                .ownerNpId = o.owner_np_id,
                .slotId = slot_id,
                .ownerAccountId = o.owner_account_id,
                .virtualUser = o.virtual_user,
            };
            TusOp *op = op_new(SHADNET_CMD_TUS_GET_DATA, out);
            if (op) {
                op->status = status;
                op->status_cap = status_size;
                op->data_out = data;
                op->data_guest = data_guest;
                op->data_cap = data ? recv_size : 0;
                op->data_offset = offset;
            }
            r = call_submit(&c, op, &shadpb_TusGetDataRequest_desc, &msg);
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_set_data(int32_t req_id, const NpTusTarget *target, int32_t slot_id, uint64_t total_size,
                            uint64_t send_size, const void *data, const NpTusDataInfo *info, uint64_t info_size,
                            const void *author, const uint64_t *date, NpTusOutKind out, const void *option,
                            bool is_async) {
    const bool vuser = target->kind == NP_TUS_TARGET_VUSER;
    if (option) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if ((vuser && !target->vuser) || !data || send_size == 0) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    if (slot_id < 0 || send_size > total_size) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (vuser && vuser_empty(target->vuser)) return NP_TUS_ERROR_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    int32_t r = call_resolve(req_id, &c);
    uint8_t *blob = NULL;
    uint64_t blob_len = 0;
    uint8_t info_bytes[sizeof(info->data)];
    uint32_t info_len = 0;
    bool complete = false;
    TusTargetKey k;
    if (r == 0) {
        k = target_key(target, c.self);
        const char *key = vuser ? k.vuser : k.owner;
        TusXfer *x = &c.q->xfer;
        if (!xfer_same(x, slot_id, k.account_id, key)) {
            xfer_begin(x, slot_id, k.account_id, key);
            x->total_size = total_size;
            if (info && info_size >= sizeof(NpTusDataInfo)) {
                x->info_len = (uint32_t)min_u64(info->size, sizeof(info->data));
                memcpy(x->info, info->data, x->info_len);
            }
        }
        uint8_t *grown = realloc(x->send_buf, (size_t)(x->send_len + send_size));
        if (!grown) {
            r = NP_TUS_ERROR_OUT_OF_MEMORY;
        } else {
            x->send_buf = grown;
            memcpy(x->send_buf + x->send_len, data, (size_t)send_size);
            x->send_len += send_size;
            if (x->send_len >= x->total_size) {
                blob = x->send_buf;
                blob_len = x->send_len;
                info_len = x->info_len;
                memcpy(info_bytes, x->info, info_len);
                x->send_buf = NULL;
                xfer_reset(x);
                complete = true;
            }
        }
    }
    if (r == 0) r = call_new_ctx(&c);
    if (r == 0 && !complete) {
        tctx_set_result(c.q->ctx, 0); // a partial chunk
    } else if (r == 0) {
        const TusOwner o = owner_of(c.user_id, k.owner, k.vuser, k.account_id);
        const TusAuthor a = author_of(author, out);
        ShadPb_TusSetDataRequest msg = {
            .ownerNpId = o.owner_np_id,
            .slotId = slot_id,
            .data = {blob, (uint32_t)blob_len},
            .info = {info_bytes, info_len},
            .ownerAccountId = o.owner_account_id,
            .virtualUser = o.virtual_user,
            .hasAuthorCheck = a.has,
            .isLastChangedAuthor = a.account_id,
            .hasDateCheck = date != NULL,
            .isLastChangedDate = date ? *date : 0,
            .isLastChangedAuthorNpId = str_bytes(a.np_id),
        };
        r = call_submit(&c, op_new(SHADNET_CMD_TUS_SET_DATA, out), &shadpb_TusSetDataRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    free(blob);
    return finish(req_id, r, is_async);
}

//=============================================================================
// Several users
//=============================================================================

// The owner lists of a GetMultiUser* request (TusGetMultiUserVariableRequest and
// TusGetMultiUserDataStatusRequest carry the same three lists).
typedef struct {
    char strings[NP_TUS_MAX_USERS_PER_REQUEST][ONLINE_ID_LEN + 1];
    ShadPbBytes bytes[NP_TUS_MAX_USERS_PER_REQUEST];
    int64_t accounts[NP_TUS_MAX_USERS_PER_REQUEST];
} TusOwners;

// GetMultiUserVariable (statuses false) and GetMultiUserDataStatus: the targets go to the list
// of their kind (NP ids, an empty one meaning the title context's user; virtual users; account
// ids).
static int32_t multi_user(int32_t req_id, const NpTusTargets *targets, int32_t slot_id, void *array,
                          uint64_t array_size, int32_t array_len, NpTusOutKind out, const void *option, bool statuses,
                          bool is_async) {
    const NpTusTargetKind kind = targets->kind;
    const OrbisNpId *np_ids = kind == NP_TUS_TARGET_NP_ID ? targets->np_ids : NULL;
    const OrbisNpOnlineId *vusers = kind == NP_TUS_TARGET_VUSER ? targets->vusers : NULL;
    const OrbisNpAccountId *accounts = kind == NP_TUS_TARGET_ACCOUNT ? targets->account_ids : NULL;
    if ((!np_ids && !vusers && !accounts) || !array || (out == NP_TUS_OUT_PLAIN && array_len < 1)) {
        return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || array_len < 1 || slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_len > NP_TUS_MAX_USERS_PER_REQUEST) return NP_TUS_ERROR_TOO_MANY_NPID;
    if (array_size != (uint64_t)array_len * (statuses ? status_size(out) : variable_size(out))) {
        return NP_TUS_ERROR_INVALID_ALIGNMENT;
    }
    if (vusers) {
        // An empty entry would silently fall through to account targeting.
        for (int32_t i = 0; i < array_len; i++) {
            if (vuser_empty(&vusers[i])) return NP_TUS_ERROR_INVALID_ARGUMENT;
        }
    }

    TusOwners owners;
    TusOwners *o = &owners;
    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    int32_t r = call_resolve(req_id, &c);
    if (r == 0) {
        for (int32_t i = 0; i < array_len; i++) {
            if (accounts) {
                o->accounts[i] = (int64_t)accounts[i];
                continue;
            }
            if (np_ids) {
                np_id_owner(&np_ids[i], c.self, o->strings[i]);
            } else {
                online_id_str(vusers[i].data, o->strings[i]);
            }
            o->bytes[i] = str_bytes(o->strings[i]);
        }
        r = call_new_ctx(&c);
    }
    if (r == 0) {
        const uint32_t n = (uint32_t)array_len;
        ShadPbBytes *owner_np_ids = np_ids ? o->bytes : NULL;
        ShadPbBytes *virtual_users = vusers ? o->bytes : NULL;
        int64_t *owner_accounts = accounts ? o->accounts : NULL;
        TusOp *op = op_new(statuses ? SHADNET_CMD_TUS_GET_MULTI_USER_DATA_STATUS : SHADNET_CMD_TUS_GET_MULTI_USER_VARIABLE,
                           out);
        if (op) {
            op->array = array;
            op->array_num = (uint64_t)array_len;
        }
        if (statuses) {
            ShadPb_TusGetMultiUserDataStatusRequest msg = {
                .slotId = slot_id,
                .ownerNpIds = owner_np_ids,
                .ownerNpIds_count = owner_np_ids ? n : 0,
                .virtualUsers = virtual_users,
                .virtualUsers_count = virtual_users ? n : 0,
                .ownerAccountIds = owner_accounts,
                .ownerAccountIds_count = owner_accounts ? n : 0,
            };
            r = call_submit(&c, op, &shadpb_TusGetMultiUserDataStatusRequest_desc, &msg);
        } else {
            ShadPb_TusGetMultiUserVariableRequest msg = {
                .slotId = slot_id,
                .ownerAccountIds = owner_accounts,
                .ownerAccountIds_count = owner_accounts ? n : 0,
                .virtualUsers = virtual_users,
                .virtualUsers_count = virtual_users ? n : 0,
                .ownerNpIds = owner_np_ids,
                .ownerNpIds_count = owner_np_ids ? n : 0,
            };
            r = call_submit(&c, op, &shadpb_TusGetMultiUserVariableRequest_desc, &msg);
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_get_multi_user_variable(int32_t req_id, const NpTusTargets *targets, int32_t slot_id,
                                           void *variables, uint64_t variables_size, int32_t array_len,
                                           NpTusOutKind out, const void *option, bool is_async) {
    return multi_user(req_id, targets, slot_id, variables, variables_size, array_len, out, option, false, is_async);
}

int32_t ps4_np_tus_get_multi_user_data_status(int32_t req_id, const NpTusTargets *targets, int32_t slot_id,
                                              void *statuses, uint64_t statuses_size, int32_t array_len,
                                              NpTusOutKind out, const void *option, bool is_async) {
    return multi_user(req_id, targets, slot_id, statuses, statuses_size, array_len, out, option, true, is_async);
}

//=============================================================================
// Friends
//=============================================================================

// The checks of GetFriendsVariable / GetFriendsDataStatus; *start and *hits from the option.
static int32_t friends_check(int32_t slot_id, int32_t sort_type, int32_t sort_max, const void *array,
                             uint64_t array_size, int32_t array_len, size_t elem_size, NpTusOutKind out,
                             const NpTusFriendsOpt *option, uint32_t *start, uint32_t **hits) {
    if (!array) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    if ((out == NP_TUS_OUT_PLAIN && option) || array_len < 1 || slot_id < 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_len > NP_TUS_MAX_SELECTED_FRIENDS) return NP_TUS_ERROR_TOO_MANY_NPID;
    if (sort_type < 1 || sort_type > sort_max) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (array_size != (uint64_t)array_len * elem_size) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    *start = 0;
    *hits = NULL;
    if (option) {
        if (option->size != NP_TUS_FRIENDS_OPT_SIZE) return NP_TUS_ERROR_INVALID_ALIGNMENT;
        if (option->start_serial_rank) {
            // A 1-based rank.
            if (*option->start_serial_rank == 0) return NP_TUS_ERROR_INVALID_ARGUMENT;
            *start = *option->start_serial_rank - 1;
        }
        *hits = option->hits;
    }
    return 0;
}

// Lock held. Sends a friends request; the caller's own friend list, so there is no owner.
static int32_t friends_send(int32_t req_id, uint16_t cmd, const ShadPbMessageDesc *desc, int32_t slot_id,
                            int32_t include_self, int32_t sort_type, void *array, int32_t array_len, NpTusOutKind out,
                            uint32_t start, uint32_t *hits) {
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        // TusGetFriendsVariableRequest and TusGetFriendsDataStatusRequest share their layout.
        ShadPb_TusGetFriendsVariableRequest msg = {
            .slotId = slot_id,
            .includeSelf = include_self != 0,
            .max = (uint32_t)array_len,
            .sortType = sort_type,
            .startOffset = start,
        };
        TusOp *op = op_new(cmd, out);
        if (op) {
            op->array = array;
            op->array_num = (uint64_t)array_len;
            op->total_out = hits;
        }
        r = call_submit(&c, op, desc, &msg);
    }
    return r;
}

_Static_assert(sizeof(ShadPb_TusGetFriendsVariableRequest) == sizeof(ShadPb_TusGetFriendsDataStatusRequest) &&
                   offsetof(ShadPb_TusGetFriendsVariableRequest, startOffset) ==
                       offsetof(ShadPb_TusGetFriendsDataStatusRequest, startOffset) &&
                   offsetof(ShadPb_TusGetFriendsVariableRequest, sortType) ==
                       offsetof(ShadPb_TusGetFriendsDataStatusRequest, sortType),
               "friends request layouts");

int32_t ps4_np_tus_get_friends_variable(int32_t req_id, int32_t slot_id, int32_t include_self, int32_t sort_type,
                                        void *variables, uint64_t variables_size, int32_t array_len,
                                        NpTusOutKind out, const NpTusFriendsOpt *option, bool is_async) {
    uint32_t start;
    uint32_t *hits;
    int32_t r = friends_check(slot_id, sort_type, NP_TUS_VARIABLE_SORTTYPE_ASCENDING_VALUE, variables, variables_size,
                              array_len, variable_size(out), out, option, &start, &hits);
    if (r != 0) return r;
    pthread_mutex_lock(&g_tus.mutex);
    r = friends_send(req_id, SHADNET_CMD_TUS_GET_FRIENDS_VARIABLE, &shadpb_TusGetFriendsVariableRequest_desc, slot_id,
                     include_self, sort_type, variables, array_len, out, start, hits);
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tus_get_friends_data_status(int32_t req_id, int32_t slot_id, int32_t include_self, int32_t sort_type,
                                           void *statuses, uint64_t statuses_size, int32_t array_len,
                                           NpTusOutKind out, const NpTusFriendsOpt *option, bool is_async) {
    uint32_t start;
    uint32_t *hits;
    // Data statuses sort by date only.
    int32_t r = friends_check(slot_id, sort_type, NP_TUS_DATASTATUS_SORTTYPE_ASCENDING_DATE, statuses, statuses_size,
                              array_len, status_size(out), out, option, &start, &hits);
    if (r != 0) return r;
    pthread_mutex_lock(&g_tus.mutex);
    r = friends_send(req_id, SHADNET_CMD_TUS_GET_FRIENDS_DATA_STATUS, &shadpb_TusGetFriendsDataStatusRequest_desc,
                     slot_id, include_self, sort_type, statuses, array_len, out, start, hits);
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

//=============================================================================
// TSS
//=============================================================================

int32_t ps4_np_tss_get_data(int32_t req_id, int32_t slot_id, NpTssDataStatus *status, uint64_t status_size,
                            void *data, uint64_t recv_size, const NpTssGetDataOpt *option, bool is_async) {
    if (!status) return NP_TUS_ERROR_INSUFFICIENT_ARGUMENT;
    if (status_size != sizeof(NpTssDataStatus)) return NP_TUS_ERROR_INVALID_ALIGNMENT;
    if (slot_id < 0 || slot_id > NP_TSS_MAX_SLOT_ID) return NP_TUS_ERROR_INVALID_ARGUMENT;
    ShadPb_TssGetDataRequest msg = {.slotId = slot_id};
    if (option) {
        if (option->size != NP_TSS_GET_DATA_OPT_SIZE) return NP_TUS_ERROR_INVALID_ALIGNMENT;
        if (option->offset) {
            msg.hasOffset = true;
            msg.offset = *option->offset;
        }
        if (option->last_byte) {
            msg.hasLastByte = true;
            msg.lastByte = *option->last_byte;
        }
        if (option->if_param) {
            msg.hasIfParam = true;
            msg.ifType = option->if_param->if_type;
            msg.ifLastModified = option->if_param->last_modified;
        }
    }

    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    int32_t r = call_resolve(req_id, &c);
    if (r == 0) {
        TusXfer *x = &c.q->xfer;
        if (!xfer_same(x, slot_id, 0, "")) {
            xfer_begin(x, slot_id, 0, "");
        } else if (!msg.hasOffset) {
            // The next call of a transfer continues where the previous one stopped.
            msg.hasOffset = true;
            msg.offset = x->recv_offset;
        }
        if (data) x->recv_offset += recv_size;
        r = call_new_ctx(&c);
        if (r == 0) {
            TusOp *op = op_new(SHADNET_CMD_TSS_GET_DATA, NP_TUS_OUT_PLAIN);
            if (op) {
                op->tss_status = status;
                op->data_out = data;
                op->data_cap = data ? recv_size : 0;
            }
            r = call_submit(&c, op, &shadpb_TssGetDataRequest_desc, &msg);
        }
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

int32_t ps4_np_tss_get_small_storage(int32_t req_id, void *data, uint64_t max_size, uint64_t *content_length,
                                     const void *option, bool is_async) {
    if (option) return NP_TUS_ERROR_INVALID_ARGUMENT;
    if (max_size > NP_TSS_MAX_SIZE) return NP_TUS_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_tus.mutex);
    TusCall c;
    CALL_BEGIN(req_id, c);
    if (r == 0) {
        ShadPb_TssGetDataRequest msg = {.slotId = 0};
        TusOp *op = op_new(SHADNET_CMD_TSS_GET_DATA, NP_TUS_OUT_PLAIN);
        if (op) {
            op->data_out = data;
            op->data_cap = data ? max_size : 0;
            op->content_length = content_length;
        }
        r = call_submit(&c, op, &shadpb_TssGetDataRequest_desc, &msg);
    }
    pthread_mutex_unlock(&g_tus.mutex);
    return finish(req_id, r, is_async);
}

// FakeAsyncComplete: a new operation that has already completed with ORBIS_OK.
int32_t ps4_np_tss_get_storage_async(int32_t req_id) {
    pthread_mutex_lock(&g_tus.mutex);
    TusCall c = {.q = req_find(req_id)};
    int32_t r = c.q ? call_new_ctx(&c) : NP_TUS_ERROR_INVALID_ID;
    if (r == 0) tctx_set_result(c.q->ctx, 0);
    pthread_mutex_unlock(&g_tus.mutex);
    return r;
}

//=============================================================================
// Shims
//=============================================================================

// A guest buffer of size bytes, or NULL for a guest NULL or a buffer outside guest memory.
static void *gptr(GuestContext *ctx, uint64_t addr, uint64_t size) {
    return (addr && addr < ctx->mem_size && size <= ctx->mem_size - addr) ? (void *)(ctx->mem_base + addr) : NULL;
}

// The n-th stack argument (0 = the 7th integer argument; [rsp] is the return address).
static uint64_t stack_arg(GuestContext *ctx, int n) {
    const uint64_t addr = ctx->rsp + 8 * (uint64_t)(n + 1);
    return addr + 8 <= ctx->mem_size ? *(const uint64_t *)(ctx->mem_base + addr) : 0;
}

static uint64_t gload64(GuestContext *ctx, const uint8_t *p) {
    (void)ctx;
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

#define RET(v)                                      \
    do {                                            \
        ctx->rax = (uint64_t)(int64_t)(int32_t)(v); \
        SHIM_RETURN();                              \
    } while (0)

// The target argument arg of a variant (an OrbisNpId *, an OrbisNpTusVirtualUserId * or an
// account id).
static NpTusTarget target_of(GuestContext *ctx, NpTusTargetKind kind, uint64_t arg) {
    NpTusTarget t = {.kind = kind};
    switch (kind) {
    case NP_TUS_TARGET_NP_ID: t.np_id = gptr(ctx, arg, sizeof(OrbisNpId)); break;
    case NP_TUS_TARGET_VUSER: t.vuser = gptr(ctx, arg, sizeof(OrbisNpOnlineId)); break;
    case NP_TUS_TARGET_ACCOUNT: t.account_id = arg; break;
    }
    return t;
}

// The target array argument arg of a GetMultiUser* variant.
static NpTusTargets targets_of(GuestContext *ctx, NpTusTargetKind kind, uint64_t arg) {
    NpTusTargets t = {.kind = kind};
    switch (kind) {
    case NP_TUS_TARGET_NP_ID: t.np_ids = gptr(ctx, arg, sizeof(OrbisNpId)); break;
    case NP_TUS_TARGET_VUSER: t.vusers = gptr(ctx, arg, sizeof(OrbisNpOnlineId)); break;
    case NP_TUS_TARGET_ACCOUNT: t.account_ids = gptr(ctx, arg, sizeof(OrbisNpAccountId)); break;
    }
    return t;
}

// The last-changed author argument: an OrbisNpId * (plain variants) or an OrbisNpAccountId *.
static const void *author_arg(GuestContext *ctx, NpTusOutKind out, uint64_t arg) {
    return gptr(ctx, arg, out == NP_TUS_OUT_PLAIN ? sizeof(OrbisNpId) : sizeof(OrbisNpAccountId));
}

// An OrbisNpTusGetFriends*OptParam at addr (NULL for a guest NULL).
static const NpTusFriendsOpt *friends_opt(GuestContext *ctx, uint64_t addr, NpTusFriendsOpt *buf) {
    const uint8_t *p = gptr(ctx, addr, NP_TUS_FRIENDS_OPT_SIZE);
    if (!p) return NULL;
    buf->size = gload64(ctx, p);
    buf->start_serial_rank = gptr(ctx, gload64(ctx, p + 8), sizeof(uint32_t));
    buf->hits = gptr(ctx, gload64(ctx, p + 16), sizeof(uint32_t));
    return buf;
}

// An OrbisNpTssGetDataOptParam at addr (NULL for a guest NULL).
static const NpTssGetDataOpt *tss_opt(GuestContext *ctx, uint64_t addr, NpTssGetDataOpt *buf) {
    const uint8_t *p = gptr(ctx, addr, NP_TSS_GET_DATA_OPT_SIZE);
    if (!p) return NULL;
    buf->size = gload64(ctx, p);
    buf->offset = gptr(ctx, gload64(ctx, p + 8), sizeof(uint64_t));
    buf->last_byte = gptr(ctx, gload64(ctx, p + 16), sizeof(uint64_t));
    buf->if_param = gptr(ctx, gload64(ctx, p + 24), sizeof(NpTssIfModifiedSinceParam));
    return buf;
}

// int sceNpTusCreateNpTitleCtx / sceNpTssCreateNpTitleCtx(OrbisNpServiceLabel, OrbisNpId *npId)
void shim_sceNpTusCreateNpTitleCtx(GuestContext *ctx) {
    RET(ps4_np_tus_create_np_title_ctx((uint32_t)ctx->rdi, gptr(ctx, ctx->rsi, sizeof(OrbisNpId))));
}

void shim_sceNpTssCreateNpTitleCtx(GuestContext *ctx) {
    RET(ps4_np_tus_create_np_title_ctx((uint32_t)ctx->rdi, gptr(ctx, ctx->rsi, sizeof(OrbisNpId))));
}

// int sceNpTusCreateNpTitleCtxA / sceNpTssCreateNpTitleCtxA(OrbisNpServiceLabel, UserId)
void shim_sceNpTusCreateNpTitleCtxA(GuestContext *ctx) {
    RET(ps4_np_tus_create_np_title_ctx_a((uint32_t)ctx->rdi, (int32_t)ctx->rsi, ps4_compiled_sdk_version(ctx)));
}

void shim_sceNpTssCreateNpTitleCtxA(GuestContext *ctx) {
    RET(ps4_np_tus_create_np_title_ctx_a((uint32_t)ctx->rdi, (int32_t)ctx->rsi, ps4_compiled_sdk_version(ctx)));
}

void shim_sceNpTusDeleteNpTitleCtx(GuestContext *ctx) {
    RET(ps4_np_tus_delete_np_title_ctx((int32_t)ctx->rdi));
}

void shim_sceNpTusCreateRequest(GuestContext *ctx) {
    RET(ps4_np_tus_create_request((int32_t)ctx->rdi));
}

void shim_sceNpTusDeleteRequest(GuestContext *ctx) {
    RET(ps4_np_tus_delete_request((int32_t)ctx->rdi));
}

void shim_sceNpTusAbortRequest(GuestContext *ctx) {
    RET(ps4_np_tus_abort_request((int32_t)ctx->rdi));
}

// int sceNpTusPollAsync / sceNpTusWaitAsync(int reqId, int *result)
void shim_sceNpTusPollAsync(GuestContext *ctx) {
    RET(ps4_np_tus_poll_async((int32_t)ctx->rdi, gptr(ctx, ctx->rsi, sizeof(int32_t))));
}

void shim_sceNpTusWaitAsync(GuestContext *ctx) {
    RET(ps4_np_tus_wait_async((int32_t)ctx->rdi, gptr(ctx, ctx->rsi, sizeof(int32_t))));
}

// Stubs in shadPS4.
void shim_sceNpTssGetStorage(GuestContext *ctx) {
    RET(0);
}

void shim_sceNpTusChangeModeForOtherSaveDataOwners(GuestContext *ctx) {
    RET(0);
}

void shim_sceNpTusCreateTitleCtx(GuestContext *ctx) {
    RET(0);
}

void shim_sceNpTusSetThreadParam(GuestContext *ctx) {
    RET(0);
}

void shim_sceNpTusSetTimeout(GuestContext *ctx) {
    RET(0);
}

// int sceNpTssGetStorageAsync(int reqId)
void shim_sceNpTssGetStorageAsync(GuestContext *ctx) {
    RET(ps4_np_tss_get_storage_async((int32_t)ctx->rdi));
}

// The synchronous and Async shims of a variant: fn(ctx, target kind, out kind, is_async).
#define TUS_SHIMS(name, fn, tk, out)                                                    \
    void shim_##name(GuestContext *ctx) { fn(ctx, NP_TUS_TARGET_##tk, NP_TUS_OUT_##out, false); } \
    void shim_##name##Async(GuestContext *ctx) { fn(ctx, NP_TUS_TARGET_##tk, NP_TUS_OUT_##out, true); }

// (int reqId, <target>, s32 *slotIds, <Variable> *variableArray, u64 variablesSize, int arrayLen,
//  void *option)
static void get_multi_slot_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_get_multi_slot_variable((int32_t)ctx->rdi, &t, gptr(ctx, ctx->rdx, sizeof(int32_t)),
                                           gptr(ctx, ctx->rcx, 1), ctx->r8, (int32_t)ctx->r9, out,
                                           gptr(ctx, stack_arg(ctx, 0), 1), is_async));
}
TUS_SHIMS(sceNpTusGetMultiSlotVariable, get_multi_slot_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetMultiSlotVariableVUser, get_multi_slot_variable, VUSER, PLAIN)
TUS_SHIMS(sceNpTusGetMultiSlotVariableA, get_multi_slot_variable, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetMultiSlotVariableAVUser, get_multi_slot_variable, VUSER, A)
TUS_SHIMS(sceNpTusGetMultiSlotVariableForCrossSave, get_multi_slot_variable, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusGetMultiSlotVariableForCrossSaveVUser, get_multi_slot_variable, VUSER, CROSS_SAVE)

// (int reqId, <target>, s32 *slotIds, const s64 *variables, int arrayLen, void *option)
static void set_multi_slot_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)out;
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_set_multi_slot_variable((int32_t)ctx->rdi, &t, gptr(ctx, ctx->rdx, sizeof(int32_t)),
                                           gptr(ctx, ctx->rcx, sizeof(int64_t)), (int32_t)ctx->r8,
                                           gptr(ctx, ctx->r9, 1), is_async));
}
TUS_SHIMS(sceNpTusSetMultiSlotVariable, set_multi_slot_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusSetMultiSlotVariableVUser, set_multi_slot_variable, VUSER, PLAIN)
TUS_SHIMS(sceNpTusSetMultiSlotVariableA, set_multi_slot_variable, ACCOUNT, A)

// (int reqId, <target>, s32 *slotIds, <DataStatus> *statusArray, u64 statusArraySize,
//  int arrayLen, void *option)
static void get_multi_slot_data_status(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_get_multi_slot_data_status((int32_t)ctx->rdi, &t, gptr(ctx, ctx->rdx, sizeof(int32_t)),
                                              gptr(ctx, ctx->rcx, 1), ctx->r8, (int32_t)ctx->r9, out,
                                              gptr(ctx, stack_arg(ctx, 0), 1), is_async));
}
TUS_SHIMS(sceNpTusGetMultiSlotDataStatus, get_multi_slot_data_status, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetMultiSlotDataStatusVUser, get_multi_slot_data_status, VUSER, PLAIN)
TUS_SHIMS(sceNpTusGetMultiSlotDataStatusA, get_multi_slot_data_status, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetMultiSlotDataStatusAVUser, get_multi_slot_data_status, VUSER, A)
TUS_SHIMS(sceNpTusGetMultiSlotDataStatusForCrossSave, get_multi_slot_data_status, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusGetMultiSlotDataStatusForCrossSaveVUser, get_multi_slot_data_status, VUSER, CROSS_SAVE)

// (int reqId, <target>, s32 *slotIds, int arrayLen, void *option)
static void delete_multi_slot_data(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)out;
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_delete_multi_slot((int32_t)ctx->rdi, &t, gptr(ctx, ctx->rdx, sizeof(int32_t)), (int32_t)ctx->rcx,
                                     false, gptr(ctx, ctx->r8, 1), is_async));
}
TUS_SHIMS(sceNpTusDeleteMultiSlotData, delete_multi_slot_data, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusDeleteMultiSlotDataVUser, delete_multi_slot_data, VUSER, PLAIN)
TUS_SHIMS(sceNpTusDeleteMultiSlotDataA, delete_multi_slot_data, ACCOUNT, A)

static void delete_multi_slot_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)out;
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_delete_multi_slot((int32_t)ctx->rdi, &t, gptr(ctx, ctx->rdx, sizeof(int32_t)), (int32_t)ctx->rcx,
                                     true, gptr(ctx, ctx->r8, 1), is_async));
}
TUS_SHIMS(sceNpTusDeleteMultiSlotVariable, delete_multi_slot_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusDeleteMultiSlotVariableVUser, delete_multi_slot_variable, VUSER, PLAIN)
TUS_SHIMS(sceNpTusDeleteMultiSlotVariableA, delete_multi_slot_variable, ACCOUNT, A)

// (int reqId, <target>, s32 slotId, s64 inVariable, const <author> *isLastChangedAuthor,
//  const OrbisRtcTick *isLastChangedDate, <Variable> *outVariable, u64 outVariableSize,
//  void *option)
static void add_and_get_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_add_and_get_variable((int32_t)ctx->rdi, &t, (int32_t)ctx->rdx, (int64_t)ctx->rcx,
                                        author_arg(ctx, out, ctx->r8), gptr(ctx, ctx->r9, sizeof(uint64_t)),
                                        gptr(ctx, stack_arg(ctx, 0), 1), stack_arg(ctx, 1), out,
                                        gptr(ctx, stack_arg(ctx, 2), 1), is_async));
}
TUS_SHIMS(sceNpTusAddAndGetVariable, add_and_get_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusAddAndGetVariableVUser, add_and_get_variable, VUSER, PLAIN)
TUS_SHIMS(sceNpTusAddAndGetVariableA, add_and_get_variable, ACCOUNT, A)
TUS_SHIMS(sceNpTusAddAndGetVariableAVUser, add_and_get_variable, VUSER, A)
TUS_SHIMS(sceNpTusAddAndGetVariableForCrossSave, add_and_get_variable, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusAddAndGetVariableForCrossSaveVUser, add_and_get_variable, VUSER, CROSS_SAVE)

// (int reqId, <target>, s32 slotId, s32 opeType, s64 variable, const s64 *compareValue,
//  const <author> *isLastChangedAuthor, const OrbisRtcTick *isLastChangedDate,
//  <Variable> *resultVariable, u64 resultVariableSize, void *option)
static void try_and_set_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_try_and_set_variable((int32_t)ctx->rdi, &t, (int32_t)ctx->rdx, (int32_t)ctx->rcx,
                                        (int64_t)ctx->r8, gptr(ctx, ctx->r9, sizeof(int64_t)),
                                        author_arg(ctx, out, stack_arg(ctx, 0)),
                                        gptr(ctx, stack_arg(ctx, 1), sizeof(uint64_t)),
                                        gptr(ctx, stack_arg(ctx, 2), 1), stack_arg(ctx, 3), out,
                                        gptr(ctx, stack_arg(ctx, 4), 1), is_async));
}
TUS_SHIMS(sceNpTusTryAndSetVariable, try_and_set_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusTryAndSetVariableVUser, try_and_set_variable, VUSER, PLAIN)
TUS_SHIMS(sceNpTusTryAndSetVariableA, try_and_set_variable, ACCOUNT, A)
TUS_SHIMS(sceNpTusTryAndSetVariableAVUser, try_and_set_variable, VUSER, A)
TUS_SHIMS(sceNpTusTryAndSetVariableForCrossSave, try_and_set_variable, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusTryAndSetVariableForCrossSaveVUser, try_and_set_variable, VUSER, CROSS_SAVE)

// (int reqId, <target>, s32 slotId, <DataStatus> *dataStatus, u64 dataStatusSize, void *data,
//  u64 recvSize, void *option)
static void get_data(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    void *data = gptr(ctx, ctx->r9, 1);
    RET(ps4_np_tus_get_data((int32_t)ctx->rdi, &t, (int32_t)ctx->rdx, gptr(ctx, ctx->rcx, 1), ctx->r8, data,
                            data ? ctx->r9 : 0, stack_arg(ctx, 0), out, gptr(ctx, stack_arg(ctx, 1), 1), is_async));
}
TUS_SHIMS(sceNpTusGetData, get_data, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetDataVUser, get_data, VUSER, PLAIN)
TUS_SHIMS(sceNpTusGetDataA, get_data, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetDataAVUser, get_data, VUSER, A)
TUS_SHIMS(sceNpTusGetDataForCrossSave, get_data, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusGetDataForCrossSaveVUser, get_data, VUSER, CROSS_SAVE)

// (int reqId, <target>, s32 slotId, u64 totalSize, u64 sendSize, const void *data,
//  const OrbisNpTusDataInfo *info, u64 infoStructSize, const <author> *isLastChangedAuthor,
//  const OrbisRtcTick *isLastChangedDate, void *option)
static void set_data(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTarget t = target_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_set_data((int32_t)ctx->rdi, &t, (int32_t)ctx->rdx, ctx->rcx, ctx->r8, gptr(ctx, ctx->r9, 1),
                            gptr(ctx, stack_arg(ctx, 0), sizeof(NpTusDataInfo)), stack_arg(ctx, 1),
                            author_arg(ctx, out, stack_arg(ctx, 2)), gptr(ctx, stack_arg(ctx, 3), sizeof(uint64_t)),
                            out, gptr(ctx, stack_arg(ctx, 4), 1), is_async));
}
TUS_SHIMS(sceNpTusSetData, set_data, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusSetDataVUser, set_data, VUSER, PLAIN)
TUS_SHIMS(sceNpTusSetDataA, set_data, ACCOUNT, A)
TUS_SHIMS(sceNpTusSetDataAVUser, set_data, VUSER, A)

// (int reqId, const <target> *targetArray, s32 slotId, <Variable> *variableArray,
//  u64 variableArraySize, int arrayLen, void *option)
static void get_multi_user_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTargets t = targets_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_get_multi_user_variable((int32_t)ctx->rdi, &t, (int32_t)ctx->rdx, gptr(ctx, ctx->rcx, 1), ctx->r8,
                                           (int32_t)ctx->r9, out, gptr(ctx, stack_arg(ctx, 0), 1), is_async));
}
TUS_SHIMS(sceNpTusGetMultiUserVariable, get_multi_user_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetMultiUserVariableVUser, get_multi_user_variable, VUSER, PLAIN)
TUS_SHIMS(sceNpTusGetMultiUserVariableA, get_multi_user_variable, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetMultiUserVariableAVUser, get_multi_user_variable, VUSER, A)
TUS_SHIMS(sceNpTusGetMultiUserVariableForCrossSave, get_multi_user_variable, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusGetMultiUserVariableForCrossSaveVUser, get_multi_user_variable, VUSER, CROSS_SAVE)

static void get_multi_user_data_status(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    const NpTusTargets t = targets_of(ctx, tk, ctx->rsi);
    RET(ps4_np_tus_get_multi_user_data_status((int32_t)ctx->rdi, &t, (int32_t)ctx->rdx, gptr(ctx, ctx->rcx, 1),
                                              ctx->r8, (int32_t)ctx->r9, out, gptr(ctx, stack_arg(ctx, 0), 1),
                                              is_async));
}
TUS_SHIMS(sceNpTusGetMultiUserDataStatus, get_multi_user_data_status, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetMultiUserDataStatusVUser, get_multi_user_data_status, VUSER, PLAIN)
TUS_SHIMS(sceNpTusGetMultiUserDataStatusA, get_multi_user_data_status, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetMultiUserDataStatusAVUser, get_multi_user_data_status, VUSER, A)
TUS_SHIMS(sceNpTusGetMultiUserDataStatusForCrossSave, get_multi_user_data_status, ACCOUNT, CROSS_SAVE)
TUS_SHIMS(sceNpTusGetMultiUserDataStatusForCrossSaveVUser, get_multi_user_data_status, VUSER, CROSS_SAVE)

// (int reqId, s32 slotId, s32 includeSelf, s32 sortType, <Variable> *variableArray,
//  u64 variableArraySize, int arrayLen, <OptParam> *option)
static void get_friends_variable(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)tk;
    NpTusFriendsOpt buf;
    RET(ps4_np_tus_get_friends_variable((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx, (int32_t)ctx->rcx,
                                        gptr(ctx, ctx->r8, 1), ctx->r9, (int32_t)stack_arg(ctx, 0), out,
                                        friends_opt(ctx, stack_arg(ctx, 1), &buf), is_async));
}
TUS_SHIMS(sceNpTusGetFriendsVariable, get_friends_variable, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetFriendsVariableA, get_friends_variable, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetFriendsVariableForCrossSave, get_friends_variable, ACCOUNT, CROSS_SAVE)

static void get_friends_data_status(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)tk;
    NpTusFriendsOpt buf;
    RET(ps4_np_tus_get_friends_data_status((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx,
                                           (int32_t)ctx->rcx, gptr(ctx, ctx->r8, 1), ctx->r9,
                                           (int32_t)stack_arg(ctx, 0), out, friends_opt(ctx, stack_arg(ctx, 1), &buf),
                                           is_async));
}
TUS_SHIMS(sceNpTusGetFriendsDataStatus, get_friends_data_status, NP_ID, PLAIN)
TUS_SHIMS(sceNpTusGetFriendsDataStatusA, get_friends_data_status, ACCOUNT, A)
TUS_SHIMS(sceNpTusGetFriendsDataStatusForCrossSave, get_friends_data_status, ACCOUNT, CROSS_SAVE)

// (int reqId, s32 slotId, OrbisNpTssDataStatus *dataStatus, u64 dataStatusSize, void *data,
//  u64 recvSize, OrbisNpTssGetDataOptParam *option)
static void tss_get_data(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)tk;
    (void)out;
    NpTssGetDataOpt buf;
    RET(ps4_np_tss_get_data((int32_t)ctx->rdi, (int32_t)ctx->rsi, gptr(ctx, ctx->rdx, sizeof(NpTssDataStatus)),
                            ctx->rcx, gptr(ctx, ctx->r8, 1), ctx->r9, tss_opt(ctx, stack_arg(ctx, 0), &buf), is_async));
}
TUS_SHIMS(sceNpTssGetData, tss_get_data, NP_ID, PLAIN)

// (int reqId, void *data, u64 maxSize, u64 *contentLength, void *option)
static void tss_get_small_storage(GuestContext *ctx, NpTusTargetKind tk, NpTusOutKind out, bool is_async) {
    (void)tk;
    (void)out;
    RET(ps4_np_tss_get_small_storage((int32_t)ctx->rdi, gptr(ctx, ctx->rsi, 1), ctx->rdx,
                                     gptr(ctx, ctx->rcx, sizeof(uint64_t)), gptr(ctx, ctx->r8, 1), is_async));
}
TUS_SHIMS(sceNpTssGetSmallStorage, tss_get_small_storage, NP_ID, PLAIN)
