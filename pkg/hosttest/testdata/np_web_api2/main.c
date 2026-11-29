// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNpWebApi2 against shadPS4's np_web_api2, over the real libSceHttp2 / libSceHttp and the
// NP handler.
//
//  objects  library / user context ids and errors, the shims' argument checks, requests
//           (ids, the API group limit, headers before and after a send, the signed-out send,
//           abort and delete), push event handles and filters (an aborted handle), callbacks
//           and push contexts, and Terminate releasing all of it.
//  push     push events from the NP handler: only callbacks whose filter matches the service
//           name and data type of the event and whose user is the target are called, with the
//           requested extended data only, on the guest thread that runs the pump (the
//           sceNpCheckCallback hook); push context callbacks once their context is started;
//           nothing after unregistering or Terminate.
//  online   signed in to a local shadNet server, a request goes to the configured WebAPI
//           server with the bearer token, the user agent and the title's headers; status,
//           header lookup and data; an HTTP error status as 0x82f00000 | status.

#include "ps4_np_web_api2.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../host_guest_mem.h"
#include "../shadnet_fake_server.h"
#include "ps4_http.h"
#include "ps4_np_handler.h"
#include "ps4_np_manager.h"

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            return 1;                                                             \
        }                                                                         \
    } while (0)

#define USER 0x10000000 // ORBIS_USER_SERVICE_INITIAL_USER_ID: the user the handler signs in

// ---- Runtime symbols the sources link against.

recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE];
static GuestContext g_thread_ctx;
GuestContext *recomp_get_current_ctx(void) { return &g_thread_ctx; }

uint64_t recomp_vm_alloc(GuestContext *ctx, size_t size) {
    (void)ctx;
    void *p = calloc(1, size);
    return p ? A(p) : (uint64_t)-1;
}

int recomp_vm_free(GuestContext *ctx, uint64_t addr, size_t size) {
    (void)ctx;
    (void)size;
    free(host_ptr(addr));
    return 0;
}

uint32_t ps4_compiled_sdk_version(const GuestContext *ctx) {
    (void)ctx;
    return 0x4500000;
}

void ps4_http_title_id(char *out, size_t out_size) { snprintf(out, out_size, "%s", ""); }

// ps4_sfo_find_and_load (the title the handler logs in with): no application.
const char *ps4_vfs_get_app_root(void) { return NULL; }
int ps4_vfs_resolve(const char *guest_path, char *host_path, size_t host_path_sz) {
    (void)guest_path;
    (void)host_path;
    (void)host_path_sz;
    return -1;
}

int32_t sceKernelIsNeoMode(void) { return 0; } // ps4_kernel_time.c's CPU frequency (unused here)

// libSceNpCommon's version string of firmware 11.00 (ps4_np_common.c, which needs libkernel).
void sceNpGetSdkVersion(char *version_buf) { snprintf(version_buf, 8, "11.00"); }

// NpManager's RegisterNpCallback: the library registers its push event pump at load.
static char g_pump_key[32];
static Ps4NpLibCallback g_pump;
void ps4_np_manager_register_np_callback(const char *key, Ps4NpLibCallback cb) {
    snprintf(g_pump_key, sizeof(g_pump_key), "%s", key);
    g_pump = cb;
}

// ---- Guest context and shims.

static uint8_t g_stack[0x10000] __attribute__((aligned(16)));

static GuestContext guest_ctx(void) {
    GuestContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem_base = GUEST_MEM;
    ctx.mem_size = ~0ull;
    ctx.rsp = A(g_stack + sizeof(g_stack) - 64);
    return ctx;
}

static int64_t call(void (*shim)(GuestContext *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                    uint64_t a5) {
    GuestContext ctx = guest_ctx();
    ctx.rdi = a0;
    ctx.rsi = a1;
    ctx.rdx = a2;
    ctx.rcx = a3;
    ctx.r8 = a4;
    ctx.r9 = a5;
    ctx.rax = 99;
    const uint64_t rsp = ctx.rsp;
    shim(&ctx);
    if (ctx.rsp != rsp + 8) {
        fprintf(stderr, "shim did not return like a guest function\n");
        exit(1);
    }
    return (int64_t)ctx.rax;
}

#define CALL6(shim, a0, a1, a2, a3, a4, a5) \
    (int32_t) call(shim, (uint64_t)(a0), (uint64_t)(a1), (uint64_t)(a2), (uint64_t)(a3), (uint64_t)(a4), (uint64_t)(a5))
#define CALL(shim, a0, a1, a2, a3) CALL6(shim, a0, a1, a2, a3, 0, 0)

void shim_sceNpWebApi2Initialize(GuestContext *ctx);
void shim_sceNpWebApi2IntInitialize(GuestContext *ctx);
void shim_sceNpWebApi2CreateUserContext(GuestContext *ctx);
void shim_sceNpWebApi2CreateRequest(GuestContext *ctx);
void shim_sceNpWebApi2AddHttpRequestHeader(GuestContext *ctx);
void shim_sceNpWebApi2SendRequest(GuestContext *ctx);
void shim_sceNpWebApi2PushEventCreateFilter(GuestContext *ctx);
void shim_sceNpWebApi2PushEventRegisterCallback(GuestContext *ctx);
void shim_sceNpWebApi2PushEventCreatePushContext(GuestContext *ctx);
void shim_sceNpWebApi2ReadData(GuestContext *ctx);
void shim_sceNpWebApi2AddMultipartPart(GuestContext *ctx);
void shim_Func_E0DF39A36F087DB9(GuestContext *ctx);

// ---- objects

static int case_objects(void) {
    CHECK(strcmp(g_pump_key, "npwebapi2_push") == 0 && g_pump == ps4_np_web_api2_process_push_events);
    const int32_t http = sceHttp2Init(1, 1, 64 * 1024, 4);
    CHECK(http > 0);

    // Library contexts count from 1; IntInitialize checks its argument size.
    const int32_t lib = CALL(shim_sceNpWebApi2Initialize, http, 0x10000, 0, 0);
    CHECK(lib == 1);
    OrbisNpWebApi2IntInitializeArgs args = {.lib_http_ctx_id = http, .pool_size = 0x2000,
                                            .name = A("tool"), .struct_size = sizeof(args) - 8};
    CHECK(CALL(shim_sceNpWebApi2IntInitialize, A(&args), 0, 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    args.struct_size = sizeof(args);
    const int32_t internal = CALL(shim_sceNpWebApi2IntInitialize, A(&args), 0, 0, 0);
    CHECK(internal == 2);
    OrbisNpWebApi2MemoryPoolStats stats;
    memset(&stats, 0xEE, sizeof(stats));
    CHECK(ps4_np_web_api2_get_memory_pool_stats(internal, &stats) == 0 && stats.pool_size == 0x2000 &&
          stats.current_inuse_size == 0);
    CHECK(ps4_np_web_api2_get_memory_pool_stats(9, &stats) == ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND);

    // User contexts: (lib << 16) | n, one per user.
    CHECK(CALL(shim_sceNpWebApi2CreateUserContext, 0x8000, USER, 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_LIB_CONTEXT_ID);
    CHECK(CALL(shim_sceNpWebApi2CreateUserContext, lib, -1, 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    CHECK(CALL(shim_sceNpWebApi2CreateUserContext, 7, USER, 0, 0) == ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND);
    const int32_t user = CALL(shim_sceNpWebApi2CreateUserContext, lib, USER, 0, 0);
    CHECK(user == ((lib << 16) | 1));
    CHECK(ps4_np_web_api2_create_user_context(lib, USER) == ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_ALREADY_EXIST);
    const int32_t user2 = ps4_np_web_api2_create_user_context(lib, USER + 1);
    CHECK(user2 == ((lib << 16) | 2));

    // Requests: (user << 32) | n.
    int64_t req = 0;
    CHECK(CALL6(shim_sceNpWebApi2CreateRequest, user, 0, A("/v1/x"), A("GET"), 0, A(&req)) ==
          ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    OrbisNpWebApi2ContentParameter content = {.content_length = 4};
    CHECK(CALL6(shim_sceNpWebApi2CreateRequest, user, A("sessionManager"), A("/v1/x"), A("POST"), A(&content),
                A(&req)) == ORBIS_NP_WEBAPI2_ERROR_INVALID_CONTENT_PARAMETER);
    char long_group[64];
    memset(long_group, 'g', 63);
    long_group[63] = 0;
    CHECK(CALL6(shim_sceNpWebApi2CreateRequest, user, A(long_group), A("/v1/x"), A("GET"), 0, A(&req)) ==
          ORBIS_NP_WEBAPI2_ERROR_PARAMETER_TOO_LONG);
    CHECK(CALL6(shim_sceNpWebApi2CreateRequest, user + 9, A("g"), A("/v1/x"), A("GET"), 0, A(&req)) ==
          ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND);
    CHECK(CALL6(shim_sceNpWebApi2CreateRequest, user, A("sessionManager"), A("/v1/x"), A("GET"), 0, A(&req)) == 0);
    CHECK(req == (((int64_t)user << 32) | 1));
    CHECK(CALL(shim_sceNpWebApi2AddHttpRequestHeader, req, A("X-Game"), 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    CHECK(CALL(shim_sceNpWebApi2AddHttpRequestHeader, req, A("X-Game"), A("1"), 0) == 0);
    CHECK(ps4_np_web_api2_add_http_request_header(req + 5, "X-Game", "1") == ORBIS_NP_WEBAPI2_ERROR_REQUEST_NOT_FOUND);
    CHECK(ps4_np_web_api2_set_request_timeout(req, 0) == 0);

    // Without a shadNet sign-in the send fails, after which headers are refused.
    OrbisNpWebApi2ResponseInformationOption info = {.http_status = -1};
    CHECK(CALL(shim_sceNpWebApi2SendRequest, req, 0, 0, A(&info)) == ORBIS_NP_WEBAPI2_ERROR_NOT_SIGNED_IN);
    CHECK(info.http_status == -1);
    CHECK(ps4_np_web_api2_add_http_request_header(req, "X-Late", "1") == ORBIS_NP_WEBAPI2_ERROR_AFTER_SEND);
    char buf[8];
    CHECK(CALL(shim_sceNpWebApi2ReadData, req, A(buf), 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    // An aborted request reports ABORTED until it is deleted.
    CHECK(ps4_np_web_api2_abort_request(req) == 0);
    CHECK(ps4_np_web_api2_send_request(NULL, req, 0, NULL, 0, NULL) == ORBIS_NP_WEBAPI2_ERROR_ABORTED);
    CHECK(ps4_np_web_api2_delete_request(req) == 0);
    CHECK(ps4_np_web_api2_delete_request(req) == ORBIS_NP_WEBAPI2_ERROR_REQUEST_NOT_FOUND);
    int64_t req2 = 0;
    CHECK(ps4_np_web_api2_create_request(user, "g", "/p", "PUT", true, 3, "application/json", false, &req2) == 0);
    CHECK(req2 == (((int64_t)user << 32) | 2));
    // A multipart request refuses part 0.
    int64_t multi = 0;
    CHECK(ps4_np_web_api2_create_request(user, "g", "/p", "POST", false, 0, NULL, true, &multi) == 0);
    CHECK(ps4_np_web_api2_send_request(NULL, multi, 0, NULL, 0, NULL) == ORBIS_NP_WEBAPI2_ERROR_PROHIBITED_FUNCTION_CALL);

    // Push event handles and filters.
    const int32_t handle = ps4_np_web_api2_create_push_event_handle(lib);
    CHECK(handle == 1);
    CHECK(ps4_np_web_api2_create_push_event_handle(99) == ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND);
    OrbisNpWebApi2PushEventFilterParameter params[2];
    memset(params, 0, sizeof(params));
    strcpy(params[0].data_type, "np:service:friendlist:friend");
    strcpy(params[1].data_type, "np:service:presence:onlineStatus");
    CHECK(CALL6(shim_sceNpWebApi2PushEventCreateFilter, lib, handle, 0, 0, A(params), 0) ==
          ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    CHECK(CALL6(shim_sceNpWebApi2PushEventCreateFilter, lib, handle, A("svc"), 0xFFFFFFFFu, A(params), 2) ==
          ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    CHECK(CALL6(shim_sceNpWebApi2PushEventCreateFilter, lib, handle + 1, 0, 0, A(params), 2) ==
          ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND);
    const int32_t filter = CALL6(shim_sceNpWebApi2PushEventCreateFilter, lib, handle, 0, 0, A(params), 2);
    CHECK(filter == 1);
    CHECK(ps4_np_web_api2_set_handle_timeout(lib, handle, 0) == 0);
    CHECK(ps4_np_web_api2_set_handle_timeout(lib, handle + 3, 0) == ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND);
    // An aborted handle takes no more filters.
    const int32_t handle2 = ps4_np_web_api2_create_push_event_handle(lib);
    CHECK(handle2 == 2 && ps4_np_web_api2_abort_push_event_handle(lib, handle2) == 0);
    CHECK(CALL6(shim_sceNpWebApi2PushEventCreateFilter, lib, handle2, 0, 0, A(params), 1) ==
          ORBIS_NP_WEBAPI2_ERROR_ABORTED);
    CHECK(ps4_np_web_api2_delete_push_event_handle(lib, handle2) == 0);
    CHECK(ps4_np_web_api2_delete_push_event_handle(lib, handle2) == ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND);

    // Callbacks need a filter of the library context and a function.
    CHECK(CALL(shim_sceNpWebApi2PushEventRegisterCallback, user, filter, 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    CHECK(CALL(shim_sceNpWebApi2PushEventRegisterCallback, user, filter + 4, 0x1000, 0) ==
          ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_FILTER_NOT_FOUND);
    const int32_t cb = CALL(shim_sceNpWebApi2PushEventRegisterCallback, user, filter, 0x1000, 0);
    CHECK(cb == 1);
    CHECK(ps4_np_web_api2_unregister_push_event_callback(user, cb + 1) ==
          ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_CALLBACK_NOT_FOUND);
    CHECK(ps4_np_web_api2_unregister_push_event_callback(user, cb) == 0);
    const int32_t pcb = ps4_np_web_api2_register_push_context_callback(user, filter, 0x1000, 0);
    CHECK(pcb == 1 && ps4_np_web_api2_unregister_push_context_callback(user, pcb) == 0);

    // Push contexts: shadPS4's running number in the uuid's first 8 bytes.
    OrbisNpWebApi2PushEventPushContextId pctx;
    memset(&pctx, 0xEE, sizeof(pctx));
    CHECK(CALL(shim_sceNpWebApi2PushEventCreatePushContext, user, 0, 0, 0) == ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT);
    CHECK(CALL(shim_sceNpWebApi2PushEventCreatePushContext, user, A(&pctx), 0, 0) == 0);
    int64_t raw;
    memcpy(&raw, &pctx, sizeof(raw));
    CHECK(raw == 1 && pctx.uuid[8] == 0 && pctx.uuid[36] == 0);
    CHECK(ps4_np_web_api2_start_push_context_callback(user, &pctx) == 0);
    OrbisNpWebApi2PushEventPushContextId unknown;
    memset(&unknown, 0, sizeof(unknown));
    unknown.uuid[0] = 9;
    CHECK(ps4_np_web_api2_start_push_context_callback(user, &unknown) == ORBIS_NP_WEBAPI2_ERROR_PUSH_CONTEXT_NOT_FOUND);
    CHECK(ps4_np_web_api2_delete_push_context(user, &pctx) == 0);
    CHECK(ps4_np_web_api2_delete_push_context(user, &pctx) == ORBIS_NP_WEBAPI2_ERROR_PUSH_CONTEXT_NOT_FOUND);
    CHECK(ps4_np_web_api2_delete_push_event_filter(lib, filter) == 0);
    CHECK(ps4_np_web_api2_delete_push_event_filter(lib, filter) == ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_FILTER_NOT_FOUND);

    // Deleting a user context; Terminate deletes the rest.
    CHECK(ps4_np_web_api2_delete_user_context(user2) == 0);
    CHECK(ps4_np_web_api2_delete_user_context(user2) == ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND);
    CHECK(ps4_np_web_api2_terminate(lib) == 0);
    CHECK(ps4_np_web_api2_terminate(lib) == ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND);
    CHECK(ps4_np_web_api2_delete_request(req2) == ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND);
    CHECK(ps4_np_web_api2_create_push_event_handle(lib) == ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND);
    // The next library context takes the next id.
    CHECK(ps4_np_web_api2_create_library_context(http, NP_WEBAPI2_CTX_NORMAL, 0, NULL) == 3);
    CHECK(ps4_np_web_api2_terminate(3) == 0 && ps4_np_web_api2_terminate(internal) == 0);

    // Stubs, as in shadPS4.
    CHECK(CALL(shim_sceNpWebApi2AddMultipartPart, 0, 0, 0, 0) == 0);
    CHECK(CALL(shim_Func_E0DF39A36F087DB9, 0, 0, 0, 0) == 0);
    CHECK(sceHttp2Term(http) == 0);
    printf("PASS objects\n");
    return 0;
}

// ---- push

#define GUEST_PUSH_CB 0x7000000ull
#define GUEST_PUSH_CTX_CB 0x7000010ull

typedef struct PushCall {
    bool push_ctx;
    int32_t user_ctx_id, callback_id, cb_type;
    char push_ctx_id[NP_WEBAPI2_PUSH_CONTEXT_ID_SIZE];
    char service[64];
    bool has_service;
    uint32_t label;
    uint64_t to_account, from_account;
    bool has_to, has_from;
    char to_online[17], from_online[17];
    char data_type[NP_WEBAPI2_DATA_TYPE_SIZE];
    char data[64];
    uint64_t data_len;
    char extd_key[2][NP_WEBAPI2_EXTD_DATA_KEY_SIZE];
    char extd_value[2][32];
    uint64_t extd_num;
    uint64_t user_arg;
    uint64_t rsp_mod16; // the callback's stack pointer, mod 16, after the return address
} PushCall;

static PushCall g_calls[8];
static int g_ncalls;

static uint64_t guest_arg(GuestContext *c, int i) {
    const uint64_t regs[6] = {c->rdi, c->rsi, c->rdx, c->rcx, c->r8, c->r9};
    if (i < 6) return regs[i];
    return *(uint64_t *)(c->mem_base + c->rsp + 8 + (uint64_t)(i - 6) * 8);
}

static void copy_guest_str(char *out, size_t cap, GuestContext *c, uint64_t addr) {
    snprintf(out, cap, "%s", (const char *)(c->mem_base + addr));
}

// Records one callback; base is the index of np_service_name in its arguments.
static void record_call(GuestContext *c, bool push_ctx) {
    PushCall *p = &g_calls[g_ncalls < 8 ? g_ncalls++ : 7];
    memset(p, 0, sizeof(*p));
    p->push_ctx = push_ctx;
    p->user_ctx_id = (int32_t)guest_arg(c, 0);
    p->callback_id = (int32_t)guest_arg(c, 1);
    int i = 2;
    if (push_ctx) {
        memcpy(p->push_ctx_id, c->mem_base + guest_arg(c, 2), sizeof(p->push_ctx_id));
        p->cb_type = (int32_t)guest_arg(c, 3);
        i = 4;
    }
    const uint64_t service = guest_arg(c, i);
    p->has_service = service != 0;
    if (service) copy_guest_str(p->service, sizeof(p->service), c, service);
    p->label = (uint32_t)guest_arg(c, i + 1);
    const uint64_t to = guest_arg(c, i + 2), to_online = guest_arg(c, i + 3);
    const uint64_t from = guest_arg(c, i + 4), from_online = guest_arg(c, i + 5);
    if (to) p->to_account = *(uint64_t *)(c->mem_base + to);
    if (from) p->from_account = *(uint64_t *)(c->mem_base + from);
    p->has_to = to_online != 0;
    p->has_from = from_online != 0;
    if (to_online) snprintf(p->to_online, sizeof(p->to_online), "%.16s", (const char *)(c->mem_base + to_online));
    if (from_online) {
        snprintf(p->from_online, sizeof(p->from_online), "%.16s", (const char *)(c->mem_base + from_online));
    }
    memcpy(p->data_type, c->mem_base + guest_arg(c, i + 6), sizeof(p->data_type));
    const uint64_t data = guest_arg(c, i + 7);
    p->data_len = guest_arg(c, i + 8);
    if (data) copy_guest_str(p->data, sizeof(p->data), c, data);
    const uint64_t extd = guest_arg(c, i + 9);
    p->extd_num = guest_arg(c, i + 10);
    for (uint64_t k = 0; k < p->extd_num && k < 2; k++) {
        const OrbisNpWebApi2PushEventExtdData *e =
            (const OrbisNpWebApi2PushEventExtdData *)(c->mem_base + extd + k * sizeof(*e));
        memcpy(p->extd_key[k], e->extd_data_key, sizeof(p->extd_key[k]));
        snprintf(p->extd_value[k], sizeof(p->extd_value[k]), "%.*s", (int)e->data_len,
                 (const char *)(c->mem_base + e->data));
    }
    p->user_arg = guest_arg(c, i + 11);
    p->rsp_mod16 = (c->rsp + 8) % 16;
}

static void guest_push_cb(GuestContext *c) {
    record_call(c, false);
    c->rsp += 8; // RET
}

static void guest_push_ctx_cb(GuestContext *c) {
    record_call(c, true);
    c->rsp += 8; // RET
}

static void register_entry(uint64_t addr, recomp_fn_t fn) {
    const uint64_t l1 = (addr >> DISPATCH_L1_SHIFT) & DISPATCH_LEVEL_MASK;
    const uint64_t l2 = (addr >> DISPATCH_L2_SHIFT) & DISPATCH_LEVEL_MASK;
    if (!g_dispatch_l1[l1]) g_dispatch_l1[l1] = calloc(DISPATCH_LEVEL_SIZE, sizeof(recomp_fn_t *));
    if (!g_dispatch_l1[l1][l2]) g_dispatch_l1[l1][l2] = calloc(DISPATCH_LEVEL_SIZE, sizeof(recomp_fn_t));
    g_dispatch_l1[l1][l2][addr & DISPATCH_LEVEL_MASK] = fn;
}

// The sceNpCheckCallback hook on a guest thread; the caller's registers survive it.
static int pump(void) {
    GuestContext ctx = guest_ctx();
    ctx.rbx = 0x1111;
    ctx.r12 = 0x2222;
    ctx.rdi = 0x3333;
    const uint64_t rsp = ctx.rsp;
    g_pump(&ctx);
    CHECK(ctx.rsp == rsp && ctx.rbx == 0x1111 && ctx.r12 == 0x2222 && ctx.rdi == 0x3333);
    return 0;
}

static void dispatch(int32_t user, const char *service, const char *type, const char *data, const Ps4NpPushEventKeyValue *kv,
                     uint32_t kv_num) {
    Ps4NpPushEvent ev = {
        .target_user_id = user,
        .np_service_name = service,
        .np_service_name_len = strlen(service),
        .np_service_label = 0,
        .data_type = type,
        .data_type_len = strlen(type),
        .data = data,
        .data_len = strlen(data),
        .to_account_id = 0x1234,
        .from_account_id = 0x5678,
        .extd_data = kv,
        .extd_data_count = kv_num,
    };
    memcpy(ev.from_online_id.data, "Friend", 6);
    ev.has_from = true;
    ps4_np_handler_dispatch_push_event(&ev);
}

static int case_push(void) {
    register_entry(GUEST_PUSH_CB, guest_push_cb);
    register_entry(GUEST_PUSH_CTX_CB, guest_push_ctx_cb);
    // Events before any library context are dropped.
    dispatch(USER, "", "np:service:friendlist:friend", "{}", NULL, 0);

    const int32_t http = sceHttp2Init(1, 1, 64 * 1024, 4);
    const int32_t lib = ps4_np_web_api2_create_library_context(http, NP_WEBAPI2_CTX_NORMAL, 0, NULL);
    const int32_t user = ps4_np_web_api2_create_user_context(lib, USER);
    const int32_t other = ps4_np_web_api2_create_user_context(lib, USER + 1);
    CHECK(lib > 0 && user > 0 && other > 0);
    const int32_t handle = ps4_np_web_api2_create_push_event_handle(lib);

    // A filter on the basic (unnamed) service for friend events, asking for one extended key.
    char keys[2][NP_WEBAPI2_EXTD_DATA_KEY_SIZE] = {"sessionId", "unused"};
    Ps4NpWebApi2FilterParam basic = {.keys = keys, .key_num = 2};
    strcpy(basic.data_type, "np:service:friendlist:friend");
    const int32_t f_basic = ps4_np_web_api2_create_push_event_filter(lib, handle, NULL, 0, &basic, 1, false);
    // A filter of a named service.
    Ps4NpWebApi2FilterParam named = {0};
    strcpy(named.data_type, "np:service:invitation");
    const int32_t f_named = ps4_np_web_api2_create_push_event_filter(lib, handle, "sessionInvitation", 7, &named, 1, false);
    CHECK(f_basic > 0 && f_named > 0);

    const int32_t cb_basic = ps4_np_web_api2_register_push_event_callback(user, f_basic, GUEST_PUSH_CB, 0xAA);
    const int32_t cb_named = ps4_np_web_api2_register_push_event_callback(user, f_named, GUEST_PUSH_CB, 0xBB);
    const int32_t cb_other = ps4_np_web_api2_register_push_event_callback(other, f_basic, GUEST_PUSH_CB, 0xCC);
    const int32_t cb_ctx = ps4_np_web_api2_register_push_context_callback(user, f_basic, GUEST_PUSH_CTX_CB, 0xDD);
    CHECK(cb_basic > 0 && cb_named > 0 && cb_other > 0 && cb_ctx > 0);
    OrbisNpWebApi2PushEventPushContextId pctx;
    CHECK(ps4_np_web_api2_create_push_context(user, &pctx) == 0);

    // A friend event for USER: the basic callback only (the push context is not started), with
    // the requested extended data.
    const Ps4NpPushEventKeyValue kv[2] = {
        {"fromAccountId", 13, "22136", 5},
        {"sessionId", 9, "S-1", 3},
    };
    dispatch(USER, "", "np:service:friendlist:friend", "{\"a\":1}", kv, 2);
    CHECK(g_ncalls == 0); // delivered on the next pump only
    CHECK(pump() == 0);
    CHECK(g_ncalls == 1);
    const PushCall *c = &g_calls[0];
    CHECK(!c->push_ctx && c->user_ctx_id == user && c->callback_id == cb_basic && c->user_arg == 0xAA);
    CHECK(!c->has_service && c->label == 0);
    CHECK(c->to_account == 0x1234 && c->from_account == 0x5678);
    // A recipient account id makes the user's NP id the recipient (empty while signed out).
    CHECK(c->has_to && c->to_online[0] == 0 && c->has_from && strcmp(c->from_online, "Friend") == 0);
    CHECK(strcmp(c->data_type, "np:service:friendlist:friend") == 0);
    CHECK(strcmp(c->data, "{\"a\":1}") == 0 && c->data_len == 7);
    CHECK(c->extd_num == 1 && strcmp(c->extd_key[0], "sessionId") == 0 && strcmp(c->extd_value[0], "S-1") == 0);
    CHECK(c->rsp_mod16 == 0);

    // Once started, the push context callback is called too, with the context id.
    CHECK(ps4_np_web_api2_start_push_context_callback(user, &pctx) == 0);
    g_ncalls = 0;
    dispatch(USER, "", "np:service:friendlist:friend", "", NULL, 0);
    CHECK(pump() == 0);
    CHECK(g_ncalls == 2 && !g_calls[0].push_ctx && g_calls[1].push_ctx);
    c = &g_calls[1];
    CHECK(c->callback_id == cb_ctx && c->user_arg == 0xDD && c->cb_type == NP_WEBAPI2_PUSH_CONTEXT_CALLBACK_RECEIVED);
    CHECK(memcmp(c->push_ctx_id, &pctx, sizeof(pctx)) == 0);
    CHECK(c->data_len == 0 && c->data[0] == 0 && c->extd_num == 0);

    // The named service's event reaches its own callback, with the service name and label.
    g_ncalls = 0;
    dispatch(USER, "sessionInvitation", "np:service:invitation", "x", NULL, 0);
    CHECK(pump() == 0);
    CHECK(g_ncalls == 1 && g_calls[0].callback_id == cb_named && g_calls[0].has_service &&
          strcmp(g_calls[0].service, "sessionInvitation") == 0 && g_calls[0].label == 7);

    // No match: another data type, another service, or another user without a callback.
    g_ncalls = 0;
    dispatch(USER, "", "np:service:presence", "x", NULL, 0);
    dispatch(USER, "other", "np:service:friendlist:friend", "x", NULL, 0);
    dispatch(USER + 7, "", "np:service:friendlist:friend", "x", NULL, 0);
    CHECK(pump() == 0 && g_ncalls == 0);
    // The other user's callback for its own events.
    dispatch(USER + 1, "", "np:service:friendlist:friend", "x", NULL, 0);
    CHECK(pump() == 0 && g_ncalls == 1 && g_calls[0].callback_id == cb_other && g_calls[0].user_arg == 0xCC);

    // Unregistered callbacks and deleted push contexts are not called.
    g_ncalls = 0;
    CHECK(ps4_np_web_api2_unregister_push_event_callback(user, cb_basic) == 0);
    CHECK(ps4_np_web_api2_delete_push_context(user, &pctx) == 0);
    dispatch(USER, "", "np:service:friendlist:friend", "x", NULL, 0);
    CHECK(pump() == 0 && g_ncalls == 0);

    // After Terminate nothing is queued.
    CHECK(ps4_np_web_api2_terminate(lib) == 0);
    dispatch(USER + 1, "", "np:service:friendlist:friend", "x", NULL, 0);
    CHECK(pump() == 0 && g_ncalls == 0);
    CHECK(sceHttp2Term(http) == 0);
    printf("PASS push\n");
    return 0;
}

// ---- online: a local WebAPI server.

static int g_listen_fd = -1;
static uint16_t g_port;
static char g_last_request[4096];

static void respond(int fd, const char *status, const char *body) {
    char head[256];
    const int n = snprintf(head, sizeof(head),
                           "HTTP/1.1 %s\r\nContent-Length: %zu\r\nX-Psn-Answer: 42\r\nConnection: close\r\n\r\n", status,
                           strlen(body));
    (void)!write(fd, head, (size_t)n);
    (void)!write(fd, body, strlen(body));
}

static void *server_main(void *arg) {
    (void)arg;
    for (;;) {
        const int fd = accept(g_listen_fd, NULL, NULL);
        if (fd < 0) return NULL;
        char req[4096];
        size_t got = 0;
        while (got < sizeof(req) - 1) {
            const ssize_t r = read(fd, req + got, sizeof(req) - 1 - got);
            if (r <= 0) break;
            got += (size_t)r;
            req[got] = 0;
            const char *end = strstr(req, "\r\n\r\n");
            if (!end) continue;
            const char *cl = strcasestr(req, "\r\nContent-Length:");
            const size_t body = cl && cl < end ? strtoul(cl + 17, NULL, 10) : 0;
            if (got >= (size_t)(end - req) + 4 + body) break;
        }
        req[got] = 0;
        memcpy(g_last_request, req, got + 1);
        if (strstr(req, " /v1/missing ")) {
            respond(fd, "404 Not Found", "{}");
        } else {
            respond(fd, "200 OK", "{\"ok\":true}");
        }
        close(fd);
    }
}

static int start_server(void) {
    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(sa);
    if (g_listen_fd < 0 || bind(g_listen_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(g_listen_fd, 8) != 0 ||
        getsockname(g_listen_fd, (struct sockaddr *)&sa, &len) != 0)
        return 1;
    g_port = ntohs(sa.sin_port);
    pthread_t th;
    return pthread_create(&th, NULL, server_main, NULL) != 0;
}

static int write_config(char *path, uint16_t shadnet_port, uint16_t webapi_port) {
    const int fd = mkstemp(path);
    if (fd < 0) return 1;
    char json[512];
    const int n = snprintf(json, sizeof(json),
                           "{\"enabled\": true, \"server\": \"127.0.0.1:%u\", \"npid\": \"Player1\", "
                           "\"password\": \"pw\", \"webapi_server\": \"http://127.0.0.1:%u\"}",
                           (unsigned)shadnet_port, (unsigned)webapi_port);
    const bool ok = write(fd, json, (size_t)n) == n;
    close(fd);
    setenv("PS4_SHADNET_CONFIG", path, 1);
    return ok ? 0 : 1;
}

static int case_online(void) {
    setenv("PS4_NETWORK", "1", 1);
    FakeShadNet shadnet = {.account_id = 0x1234};
    CHECK(fake_shadnet_start(&shadnet) == 0);
    CHECK(start_server() == 0);
    char path[] = "/tmp/ps4recomp_np_web_api2_XXXXXX";
    CHECK(write_config(path, shadnet.port, g_port) == 0);
    ps4_np_handler_start();
    CHECK(ps4_np_handler_enabled() && ps4_np_handler_is_signed_in(USER));
    CHECK(strcmp(ps4_np_handler_webapi_server(), "http://127.0.0.1:") > 0);
    // The bearer token arrives after the login.
    char token[64];
    for (int i = 0; i < 200 && ps4_np_handler_bearer_token(USER, token, sizeof(token)) == 0; i++) usleep(10000);
    CHECK(strcmp(token, "token") == 0);

    const int32_t http = sceHttp2Init(1, 1, 64 * 1024, 4);
    const int32_t lib = ps4_np_web_api2_create_library_context(http, NP_WEBAPI2_CTX_NORMAL, 0, NULL);
    const int32_t user = ps4_np_web_api2_create_user_context(lib, USER);
    CHECK(http > 0 && lib > 0 && user > 0);

    // A POST with a body; a title may not set internal headers such as User-Agent.
    int64_t req = 0;
    CHECK(ps4_np_web_api2_create_request(user, "sessionManager", "/v1/sessions", "POST", true, 4, "application/json",
                                         false, &req) == 0);
    CHECK(ps4_np_web_api2_add_http_request_header(req, "X-Game", "hogwarts") == 0);
    CHECK(ps4_np_web_api2_add_http_request_header(req, "User-Agent", "spoofed") == 0);
    GuestContext g = guest_ctx();
    OrbisNpWebApi2ResponseInformationOption info = {.http_status = -1};
    CHECK(ps4_np_web_api2_send_request(&g, req, 0, "body", 4, &info) == 0);
    CHECK(info.http_status == 200);
    CHECK(strncmp(g_last_request, "POST /v1/sessions HTTP/1.1\r\n", 28) == 0);
    CHECK(strcasestr(g_last_request, "\r\nAuthorization: Bearer token\r\n") != NULL);
    CHECK(strcasestr(g_last_request, "\r\nContent-Type: application/json\r\n") != NULL);
    CHECK(strcasestr(g_last_request, "\r\nX-Game: hogwarts\r\n") != NULL);
    // The template's user agent, which libSceHttp extends with its own.
    CHECK(strcasestr(g_last_request, "\r\nUser-Agent: NpWebApi2/11.00 libhttp/") != NULL);
    CHECK(strstr(g_last_request, "spoofed") == NULL);
    CHECK(strstr(g_last_request, "\r\n\r\nbody") != NULL);

    // The response: a header and the data.
    uint64_t len = 0;
    CHECK(ps4_np_web_api2_get_http_response_header_data(&g, req, "X-Psn-Answer", NULL, 0, &len) == 0 && len == 2);
    char value[8];
    memset(value, 'x', sizeof(value));
    CHECK(ps4_np_web_api2_get_http_response_header_data(&g, req, "X-Psn-Answer", value, sizeof(value), NULL) == 0);
    CHECK(strcmp(value, "42") == 0);
    char body[32] = {0};
    CHECK(ps4_np_web_api2_read_data(req, body, sizeof(body)) == 11 && strcmp(body, "{\"ok\":true}") == 0);
    CHECK(ps4_np_web_api2_add_http_request_header(req, "X-Late", "1") == ORBIS_NP_WEBAPI2_ERROR_AFTER_SEND);
    CHECK(ps4_np_web_api2_delete_request(req) == 0);

    // An HTTP error status is returned as 0x82f00000 | status.
    int64_t missing = 0;
    CHECK(ps4_np_web_api2_create_request(user, "g", "/v1/missing", "GET", false, 0, NULL, false, &missing) == 0);
    info.http_status = -1;
    CHECK(ps4_np_web_api2_send_request(&g, missing, 0, NULL, 0, &info) == (int32_t)0x82f00194);
    CHECK(info.http_status == 404);
    CHECK(ps4_np_web_api2_delete_request(missing) == 0);

    CHECK(ps4_np_web_api2_terminate(lib) == 0);
    CHECK(sceHttp2Term(http) == 0);
    ps4_np_handler_shutdown();
    fake_shadnet_stop(&shadnet);
    unlink(path);
    CHECK(shadnet.failures == 0);
    printf("PASS online\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (strcmp(argv[1], "online") == 0) return case_online();
    // The other cases run with shadNet off.
    setenv("PS4_SHADNET_CONFIG", "/nonexistent/shadnet.json", 1);
    if (strcmp(argv[1], "objects") == 0) return case_objects();
    if (strcmp(argv[1], "push") == 0) return case_push();
    return 2;
}
