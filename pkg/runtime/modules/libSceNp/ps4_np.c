#include "ps4_np.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <pthread.h>

// Guest pointer arguments are guest addresses; translate them to host pointers.
#define NP_GPTR(ctx, a) ((a) ? (void *)((ctx)->mem_base + (a)) : NULL)

// The game polls several NP stubs every frame, and a printf to a redirected
// stdout can block a job the frame waits on. Each call site prints its first
// call in full; later calls are only counted, with a summary line at every
// 1000th call. PS4_NP_LOG_ALL=1 prints every call.
static int np_log_all(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("PS4_NP_LOG_ALL");
        v = (e && e[0] == '1') ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v;
}

#define NP_LOG(fmt, ...) ({ \
    static _Atomic unsigned np_log_calls_; \
    unsigned np_log_n_ = atomic_fetch_add_explicit(&np_log_calls_, 1, memory_order_relaxed) + 1; \
    if (np_log_n_ == 1 || np_log_all()) \
        printf("[libSceNp] " fmt "\n", ##__VA_ARGS__); \
    else if (np_log_n_ % 1000 == 0) \
        printf("[libSceNp] %s:%d: %u calls\n", __func__, __LINE__, np_log_n_); \
})


static int32_t g_matching_ctx_counter = 1;
static _Atomic int32_t g_signaling_ctx_counter = 1;
static int32_t g_webapi_user_ctx_counter = 1;
static int64_t g_webapi_req_counter = 1;

//=============================================================================
// libSceNpMatching2
//=============================================================================

int32_t sceNpMatching2Initialize(void* param) {
    (void)param;
    NP_LOG("sceNpMatching2Initialize");
    return 0;
}

int32_t sceNpMatching2Terminate(void) {
    NP_LOG("sceNpMatching2Terminate");
    return 0;
}

int32_t sceNpMatching2CreateContext(const void* param, uint16_t* ctxId) {
    (void)param;
    if (!ctxId) return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    *ctxId = (uint16_t)(g_matching_ctx_counter++);
    NP_LOG("sceNpMatching2CreateContext -> ctxId=%u", *ctxId);
    return 0;
}

int32_t sceNpMatching2CreateContextA(const void* param, uint16_t* ctxId) {
    (void)param;
    if (!ctxId) return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    *ctxId = (uint16_t)(g_matching_ctx_counter++);
    NP_LOG("sceNpMatching2CreateContextA -> ctxId=%u", *ctxId);
    return 0;
}

void shim_sceNpMatching2Initialize(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpMatching2Initialize((void*)NP_GPTR(ctx, ctx->rdi));
    SHIM_RETURN();
}

void shim_sceNpMatching2Terminate(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpMatching2Terminate();
    SHIM_RETURN();
}

void shim_sceNpMatching2CreateContext(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpMatching2CreateContext((const void*)NP_GPTR(ctx, ctx->rdi), (uint16_t*)NP_GPTR(ctx, ctx->rsi));
    SHIM_RETURN();
}

void shim_sceNpMatching2CreateContextA(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpMatching2CreateContextA((const void*)NP_GPTR(ctx, ctx->rdi), (uint16_t*)NP_GPTR(ctx, ctx->rsi));
    SHIM_RETURN();
}

//=============================================================================
// libSceNpSignaling
//=============================================================================

// Library state: initialised flag and the live contexts with their option flags.
#define SIGNALING_MAX_CTX 64
static pthread_mutex_t g_signaling_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_signaling_initialized;
static struct {
    uint32_t id; // 0 = free slot
    uint32_t flags;
} g_signaling_ctx[SIGNALING_MAX_CTX];

// Registers a new context; false when all slots are used (the console's context limit).
static bool signaling_ctx_add(uint32_t id) {
    bool ok = false;
    pthread_mutex_lock(&g_signaling_mutex);
    for (int i = 0; i < SIGNALING_MAX_CTX; i++) {
        if (g_signaling_ctx[i].id == 0) {
            g_signaling_ctx[i].id = id;
            g_signaling_ctx[i].flags = 0;
            ok = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_signaling_mutex);
    return ok;
}

void ps4_np_signaling_ctx_forget(uint32_t id) {
    pthread_mutex_lock(&g_signaling_mutex);
    for (int i = 0; i < SIGNALING_MAX_CTX; i++) {
        if (g_signaling_ctx[i].id == id) g_signaling_ctx[i].id = 0;
    }
    pthread_mutex_unlock(&g_signaling_mutex);
}

// Option flags of a live context, or -1 when the id is not a live context.
int64_t ps4_np_signaling_ctx_flags(uint32_t id) {
    int64_t r = -1;
    pthread_mutex_lock(&g_signaling_mutex);
    for (int i = 0; i < SIGNALING_MAX_CTX; i++) {
        if (g_signaling_ctx[i].id == id && id != 0) r = g_signaling_ctx[i].flags;
    }
    pthread_mutex_unlock(&g_signaling_mutex);
    return r;
}

int32_t sceNpSignalingInitialize(int64_t memorySize, int32_t threadPriority, int32_t cpuAffinityMask, int64_t threadStackSize) {
    (void)memorySize;
    (void)threadPriority;
    (void)cpuAffinityMask;
    (void)threadStackSize;
    NP_LOG("sceNpSignalingInitialize");
    pthread_mutex_lock(&g_signaling_mutex);
    g_signaling_initialized = true;
    pthread_mutex_unlock(&g_signaling_mutex);
    return 0;
}

int32_t sceNpSignalingTerminate(void) {
    NP_LOG("sceNpSignalingTerminate");
    pthread_mutex_lock(&g_signaling_mutex);
    g_signaling_initialized = false;
    memset(g_signaling_ctx, 0, sizeof(g_signaling_ctx));
    pthread_mutex_unlock(&g_signaling_mutex);
    return 0;
}

// int sceNpSignalingSetContextOption(uint32_t ctxId, int optionId, int optionValue)
//
// The only option is CONTEXT_OPTION_FLAG (1); its value 0 clears and 1 sets bit 0x2 of the
// context's flags. Checks in the order of shadPS4 (libraries/np/np_signaling/np_signaling.cpp):
// library not initialised, unknown context, unknown option id, option value other than 0/1.
int32_t sceNpSignalingSetContextOption(uint32_t ctxId, int32_t optionId, int32_t optionValue) {
    int32_t rc = 0;
    pthread_mutex_lock(&g_signaling_mutex);
    int idx = -1;
    for (int i = 0; i < SIGNALING_MAX_CTX && ctxId != 0; i++) {
        if (g_signaling_ctx[i].id == ctxId) idx = i;
    }
    if (!g_signaling_initialized) {
        rc = (int32_t)ORBIS_NP_SIGNALING_ERROR_NOT_INITIALIZED;
    } else if (idx < 0) {
        rc = (int32_t)0x80552705; // CTX_NOT_FOUND
    } else if (optionId != 1) { // ORBIS_NP_SIGNALING_CONTEXT_OPTION_FLAG
        rc = (int32_t)ORBIS_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    } else if (optionValue == 0) {
        g_signaling_ctx[idx].flags &= ~0x2u;
    } else if (optionValue == 1) {
        g_signaling_ctx[idx].flags |= 0x2u;
    } else {
        rc = (int32_t)ORBIS_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_unlock(&g_signaling_mutex);
    return rc;
}

int32_t sceNpSignalingCreateContext(const void* npId, void* callback, void* callbackArg, uint32_t* outContextId) {
    (void)npId;
    (void)callback;
    (void)callbackArg;
    if (!outContextId) return ORBIS_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    *outContextId = (uint32_t)atomic_fetch_add(&g_signaling_ctx_counter, 1);
    if (!signaling_ctx_add(*outContextId)) {
        *outContextId = 0;
        return (int32_t)0x80552712; // ORBIS_NP_SIGNALING_ERROR_CTX_MAX
    }
    NP_LOG("sceNpSignalingCreateContext -> outContextId=%u", *outContextId);
    return 0;
}

int32_t sceNpSignalingCreateContextA(int32_t userId, void* callback, void* callbackArg, uint32_t* outContextId) {
    (void)userId;
    (void)callback;
    (void)callbackArg;
    if (!outContextId) return ORBIS_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    *outContextId = (uint32_t)atomic_fetch_add(&g_signaling_ctx_counter, 1);
    if (!signaling_ctx_add(*outContextId)) {
        *outContextId = 0;
        return (int32_t)0x80552712; // ORBIS_NP_SIGNALING_ERROR_CTX_MAX
    }
    NP_LOG("sceNpSignalingCreateContextA -> outContextId=%u", *outContextId);
    return 0;
}

void shim_sceNpSignalingInitialize(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpSignalingInitialize((int64_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx, (int64_t)ctx->rcx);
    SHIM_RETURN();
}

void shim_sceNpSignalingTerminate(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpSignalingTerminate();
    SHIM_RETURN();
}

void shim_sceNpSignalingCreateContext(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpSignalingCreateContext((const void*)NP_GPTR(ctx, ctx->rdi), (void*)NP_GPTR(ctx, ctx->rsi), (void*)NP_GPTR(ctx, ctx->rdx), (uint32_t*)NP_GPTR(ctx, ctx->rcx));
    SHIM_RETURN();
}

void shim_sceNpSignalingSetContextOption(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)sceNpSignalingSetContextOption((uint32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_sceNpSignalingCreateContextA(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpSignalingCreateContextA((int32_t)ctx->rdi, (void*)NP_GPTR(ctx, ctx->rsi), (void*)NP_GPTR(ctx, ctx->rdx), (uint32_t*)NP_GPTR(ctx, ctx->rcx));
    SHIM_RETURN();
}

//=============================================================================
// libSceNpWebApi
//=============================================================================

int32_t sceNpWebApiInitialize(int32_t libHttpCtxId, uint64_t poolSize) {
    NP_LOG("sceNpWebApiInitialize(libHttpCtxId=%d, poolSize=%llu)", libHttpCtxId, (unsigned long long)poolSize);
    return 0;
}

int32_t sceNpWebApiTerminate(int32_t libCtxId) {
    NP_LOG("sceNpWebApiTerminate(libCtxId=%d)", libCtxId);
    return 0;
}

int32_t sceNpWebApiCreateContext(int32_t libCtxId, OrbisNpOnlineId* onlineId) {
    (void)onlineId;
    int32_t id = (libCtxId << 16) | (g_webapi_user_ctx_counter++);
    NP_LOG("sceNpWebApiCreateContext -> userCtxId=%d", id);
    return id;
}

int32_t sceNpWebApiCreateContextA(int32_t libCtxId, int32_t userId) {
    (void)userId;
    int32_t id = (libCtxId << 16) | (g_webapi_user_ctx_counter++);
    NP_LOG("sceNpWebApiCreateContextA -> userCtxId=%d", id);
    return id;
}

int32_t sceNpWebApiDeleteContext(int32_t titleUserCtxId) {
    NP_LOG("sceNpWebApiDeleteContext(titleUserCtxId=%d)", titleUserCtxId);
    return 0;
}

int32_t sceNpWebApiCreateRequest(int32_t titleUserCtxId, const char* pApiGroup, const char* pPath, int32_t method, const void* pContentParameter, int64_t* pRequestId) {
    (void)pApiGroup;
    (void)method;
    (void)pContentParameter;
    if (!pRequestId) return ORBIS_NP_ERROR_INVALID_ARGUMENT;
    *pRequestId = ((int64_t)titleUserCtxId << 32) | (g_webapi_req_counter++);
    NP_LOG("sceNpWebApiCreateRequest(path=%s) -> reqId=%lld", pPath ? pPath : "null", (long long)*pRequestId);
    return 0;
}

int32_t sceNpWebApiSendRequest(int64_t requestId, const void* pData, uint64_t dataSize) {
    (void)pData;
    (void)dataSize;
    NP_LOG("sceNpWebApiSendRequest(reqId=%lld) -> NOT_SIGNED_IN", (long long)requestId);
    return ORBIS_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
}

int32_t sceNpWebApiSendRequest2(int64_t requestId, const void* pData, uint64_t dataSize, void* pRespInfoOption) {
    (void)pData;
    (void)dataSize;
    (void)pRespInfoOption;
    NP_LOG("sceNpWebApiSendRequest2(reqId=%lld) -> NOT_SIGNED_IN", (long long)requestId);
    return ORBIS_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
}

int32_t sceNpWebApiDeleteRequest(int64_t requestId) {
    NP_LOG("sceNpWebApiDeleteRequest(reqId=%lld)", (long long)requestId);
    return 0;
}

void shim_sceNpWebApiInitialize(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiInitialize((int32_t)ctx->rdi, (uint64_t)ctx->rsi);
    SHIM_RETURN();
}

void shim_sceNpWebApiTerminate(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiTerminate((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_sceNpWebApiCreateContext(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiCreateContext((int32_t)ctx->rdi, (OrbisNpOnlineId*)NP_GPTR(ctx, ctx->rsi));
    SHIM_RETURN();
}

void shim_sceNpWebApiCreateContextA(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiCreateContextA((int32_t)ctx->rdi, (int32_t)ctx->rsi);
    SHIM_RETURN();
}

void shim_sceNpWebApiDeleteContext(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiDeleteContext((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_sceNpWebApiCreateRequest(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiCreateRequest(
        (int32_t)ctx->rdi, (const char*)NP_GPTR(ctx, ctx->rsi), (const char*)NP_GPTR(ctx, ctx->rdx), (int32_t)ctx->rcx, (const void*)NP_GPTR(ctx, ctx->r8), (int64_t*)NP_GPTR(ctx, ctx->r9));
    SHIM_RETURN();
}

void shim_sceNpWebApiAddHttpRequestHeader(GuestContext *ctx) {
    NP_LOG("sceNpWebApiAddHttpRequestHeader: request headers are not supported");
    int32_t ret = (!ctx->rsi || !ctx->rdx) ? ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT
                                             : (int32_t)0x8002004e; // ORBIS_KERNEL_ERROR_ENOSYS
    ctx->rax = (uint64_t)(int64_t)ret;
    SHIM_RETURN();
}

void shim_sceNpWebApiSendRequest(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiSendRequest((int64_t)ctx->rdi, (const void*)NP_GPTR(ctx, ctx->rsi), (uint64_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_sceNpWebApiSendRequest2(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiSendRequest2((int64_t)ctx->rdi, (const void*)NP_GPTR(ctx, ctx->rsi), (uint64_t)ctx->rdx, (void*)NP_GPTR(ctx, ctx->rcx));
    SHIM_RETURN();
}

void shim_sceNpWebApiDeleteRequest(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpWebApiDeleteRequest((int64_t)ctx->rdi);
    SHIM_RETURN();
}

//=============================================================================
// libSceNpUtility & libSceNpGameIntent
//=============================================================================

int32_t sceNpGameIntentInitialize(void) {
    NP_LOG("sceNpGameIntentInitialize");
    return 0;
}

int32_t sceNpGameIntentTerminate(void) {
    NP_LOG("sceNpGameIntentTerminate");
    return 0;
}

void shim_sceNpGameIntentInitialize(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpGameIntentInitialize();
    SHIM_RETURN();
}

void shim_sceNpGameIntentTerminate(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceNpGameIntentTerminate();
    SHIM_RETURN();
}

void shim_sceNpWebApiCheckTimeout(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceNpWebApiSetRequestTimeout(GuestContext *ctx) {
    (void)ctx->rdi;
    (void)ctx->rsi;
    ctx->rax = 0;
    SHIM_RETURN();
}
