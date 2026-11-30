// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNpTus against shadPS4's np_tus.cpp and np_handler_tus.cpp: title contexts and requests
// (ids, limits, delete / abort semantics), the argument checks of every operation family in
// shadPS4's variant-specific order, the signed-out completion of operations, SetData chunk
// buffering and sceNpTssGetStorageAsync without a sign-in, the shims' register and stack
// arguments; and every operation against a local shadNet server through the NP handler
// (online), with WaitAsync across threads, abort and session loss while a reply is held back.

#include "ps4_np_tus.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../host_guest_mem.h"
#include "../shadnet_fake_server.h"
#include "ps4_np_handler.h"
#include "ps4_user_service.h"

// ps4_vfs_resolve: /app0/sce_sys/npbind.dat is g_npbind_path when set (the online case).
static const char *g_npbind_path;
const char *ps4_vfs_get_app_root(void) { return NULL; }
int ps4_vfs_resolve(const char *guest_path, char *host_path, size_t host_path_sz) {
    if (!g_npbind_path || strcmp(guest_path, "/app0/sce_sys/npbind.dat") != 0) return -1;
    snprintf(host_path, host_path_sz, "%s", g_npbind_path);
    return 0;
}

// Runtime symbols the sources link against.
recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE];
static uint32_t g_sdk = 0x9508001;
uint32_t ps4_compiled_sdk_version(const GuestContext *ctx) {
    (void)ctx;
    return g_sdk;
}

void shim_sceNpTusCreateNpTitleCtx(GuestContext *ctx);
void shim_sceNpTusCreateNpTitleCtxA(GuestContext *ctx);
void shim_sceNpTusCreateRequest(GuestContext *ctx);
void shim_sceNpTusPollAsync(GuestContext *ctx);
void shim_sceNpTusGetMultiSlotVariable(GuestContext *ctx);
void shim_sceNpTusAddAndGetVariableAAsync(GuestContext *ctx);
void shim_sceNpTusTryAndSetVariableVUser(GuestContext *ctx);
void shim_sceNpTusSetDataAsync(GuestContext *ctx);
void shim_sceNpTusGetData(GuestContext *ctx);
void shim_sceNpTusGetDataVUser(GuestContext *ctx);
void shim_sceNpTusGetFriendsVariableA(GuestContext *ctx);
void shim_sceNpTusGetMultiUserVariableAVUser(GuestContext *ctx);
void shim_sceNpTssGetData(GuestContext *ctx);
void shim_sceNpTssGetSmallStorage(GuestContext *ctx);
void shim_sceNpTssGetStorageAsync(GuestContext *ctx);
void shim_sceNpTusSetTimeout(GuestContext *ctx);

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            return 1;                                                             \
        }                                                                         \
    } while (0)

// Calls a shim with up to six register arguments and the stack arguments in stack[1..]
// (stack[0] stands for the return address).
static int32_t call_args(void (*shim)(GuestContext *), const uint64_t reg[6], uint64_t *stack) {
    GuestContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem_base = GUEST_MEM;
    ctx.mem_size = ~0ull;
    ctx.rdi = reg[0];
    ctx.rsi = reg[1];
    ctx.rdx = reg[2];
    ctx.rcx = reg[3];
    ctx.r8 = reg[4];
    ctx.r9 = reg[5];
    ctx.rsp = stack ? A(stack) : 0;
    ctx.rax = 99;
    shim(&ctx);
    return (int32_t)ctx.rax;
}

static int32_t call(void (*shim)(GuestContext *), uint64_t a0, uint64_t a1) {
    const uint64_t reg[6] = {a0, a1, 0, 0, 0, 0};
    return call_args(shim, reg, NULL);
}

static OrbisNpId np_id(const char *online_id) {
    OrbisNpId id;
    memset(&id, 0, sizeof(id));
    memcpy(id.handle.data, online_id, strlen(online_id));
    return id;
}

static OrbisNpOnlineId vuser(const char *name) {
    OrbisNpOnlineId v;
    memset(&v, 0, sizeof(v));
    memcpy(v.data, name, strlen(name));
    return v;
}

static NpTusTarget by_np_id(const OrbisNpId *id) {
    NpTusTarget t = {NP_TUS_TARGET_NP_ID, id, NULL, 0};
    return t;
}

static NpTusTarget by_vuser(const OrbisNpOnlineId *v) {
    NpTusTarget t = {NP_TUS_TARGET_VUSER, NULL, v, 0};
    return t;
}

static NpTusTarget by_account(OrbisNpAccountId account) {
    NpTusTarget t = {NP_TUS_TARGET_ACCOUNT, NULL, NULL, account};
    return t;
}

#define E_INSUF NP_TUS_ERROR_INSUFFICIENT_ARGUMENT
#define E_ARG NP_TUS_ERROR_INVALID_ARGUMENT
#define E_ALIGN NP_TUS_ERROR_INVALID_ALIGNMENT
#define E_OUT NP_TUS_ERROR_SIGNED_OUT

static int case_contexts(void) {
    OrbisNpId self = np_id("Player1");
    int32_t result = 0;
    CHECK(ps4_np_tus_create_np_title_ctx(1, NULL) == E_INSUF);
    CHECK(ps4_np_tus_create_np_title_ctx(NP_TUS_INVALID_SERVICE_LABEL, &self) == E_ARG);
    int32_t ctx[NP_TUS_MAX_TITLE_CTX];
    for (int i = 0; i < NP_TUS_MAX_TITLE_CTX; i++) {
        ctx[i] = ps4_np_tus_create_np_title_ctx(1, &self);
        CHECK(ctx[i] == i + 1);
    }
    CHECK(ps4_np_tus_create_np_title_ctx(1, &self) == NP_TUS_ERROR_TOO_MANY_OBJECTS);
    CHECK(ps4_np_tus_delete_np_title_ctx(ctx[5]) == 0);
    CHECK(ps4_np_tus_delete_np_title_ctx(ctx[5]) == NP_TUS_ERROR_INVALID_ID);
    CHECK(ps4_np_tus_create_np_title_ctx(1, &self) == NP_TUS_MAX_TITLE_CTX + 1); // ids are not reused

    CHECK(ps4_np_tus_create_request(0) == NP_TUS_ERROR_INVALID_ID);
    CHECK(ps4_np_tus_create_request(ctx[5]) == NP_TUS_ERROR_INVALID_ID);
    const int32_t req = ps4_np_tus_create_request(ctx[0]);
    CHECK(req == 1);
    // Before its first operation a request polls as running and cannot be waited on.
    CHECK(ps4_np_tus_poll_async(req, &result) == NP_TUS_POLL_ASYNC_RUNNING);
    CHECK(ps4_np_tus_wait_async(req, &result) == E_ARG);
    CHECK(ps4_np_tus_abort_request(req) == 0);
    for (int i = 1; i < NP_TUS_MAX_REQUESTS; i++) CHECK(ps4_np_tus_create_request(ctx[1]) == i + 1);
    CHECK(ps4_np_tus_create_request(ctx[0]) == NP_TUS_ERROR_TOO_MANY_OBJECTS);
    // Deleting a title context deletes its requests.
    CHECK(ps4_np_tus_delete_np_title_ctx(ctx[1]) == 0);
    CHECK(ps4_np_tus_poll_async(2, &result) == NP_TUS_ERROR_INVALID_ID);
    CHECK(ps4_np_tus_create_request(ctx[0]) == NP_TUS_MAX_REQUESTS + 1);
    CHECK(ps4_np_tus_delete_request(req) == 0);
    CHECK(ps4_np_tus_delete_request(req) == NP_TUS_ERROR_INVALID_ID);
    CHECK(ps4_np_tus_abort_request(req) == NP_TUS_ERROR_INVALID_ID);
    CHECK(ps4_np_tus_wait_async(req, &result) == NP_TUS_ERROR_INVALID_ID);

    // CreateNpTitleCtxA goes through sceNpGetNpId.
    CHECK(ps4_np_tus_create_np_title_ctx_a(1, -1, 0x8000000) == (int32_t)ORBIS_NP_ERROR_USER_NOT_FOUND);
    CHECK(ps4_np_tus_create_np_title_ctx_a(1, -1, 0x9000000) == (int32_t)ORBIS_NP_ERROR_INVALID_ARGUMENT);
    CHECK(ps4_np_tus_create_np_title_ctx_a(1, ORBIS_USER_SERVICE_INITIAL_USER_ID, g_sdk) == E_OUT);
    printf("PASS contexts\n");
    return 0;
}

// Every family's checks, where the variants of shadPS4 differ in order and error. A call that
// passes them fails at the server step with SIGNED_OUT (no sign-in).
static int case_checks(void) {
    OrbisNpId self = np_id("Player1");
    const int32_t req = ps4_np_tus_create_request(ps4_np_tus_create_np_title_ctx(1, &self));
    CHECK(req > 0);
    int32_t slots[2] = {0, 1}, neg[2] = {0, -1};
    int64_t vals[2] = {1, 2};
    NpTusVariable v[2];
    NpTusVariableA va[2];
    NpTusVariableForCrossSave vc[2];
    NpTusDataStatus ds[2];
    NpTusDataStatusA dsa[2];
    NpTusDataStatusForCrossSave dsc[2];
    const OrbisNpOnlineId guest = vuser("Guest"), empty = vuser("");
    const OrbisNpOnlineId vus[2] = {guest, empty};
    const NpTusTarget self_t = by_np_id(NULL), none_t = by_np_id(NULL), guest_t = by_vuser(&guest);
    const NpTusTarget no_vu = by_vuser(NULL), empty_t = by_vuser(&empty), acc_t = by_account(0x1234);
    const NpTusTarget np_t = by_np_id(&self);
    const uint64_t opt = 0;
    uint8_t buf[16] = {0};

    // GetMultiSlotVariable: the NP id may be NULL; the VUser variant counts a zero length as an
    // insufficient argument, the others as an invalid one.
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v), 2, NP_TUS_OUT_PLAIN, NULL, false) == E_OUT);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v), 0, NP_TUS_OUT_PLAIN, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v), 65, NP_TUS_OUT_PLAIN, NULL, false) ==
          NP_TUS_ERROR_TOO_MANY_SLOTID);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, neg, v, sizeof(v), 2, NP_TUS_OUT_PLAIN, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v) - 1, 2, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_ALIGN);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v), 2, NP_TUS_OUT_PLAIN, &opt, false) == E_ARG);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &guest_t, slots, v, sizeof(v), 0, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_INSUF);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &guest_t, slots, va, sizeof(va), 0, NP_TUS_OUT_A, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &no_vu, slots, va, sizeof(va), 2, NP_TUS_OUT_A, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &empty_t, slots, va, sizeof(va), 2, NP_TUS_OUT_A, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &acc_t, slots, vc, sizeof(vc), 2, NP_TUS_OUT_CROSS_SAVE, NULL, false) ==
          E_OUT);
    CHECK(ps4_np_tus_get_multi_slot_variable(99, &acc_t, slots, va, sizeof(va), 2, NP_TUS_OUT_A, NULL, false) ==
          NP_TUS_ERROR_INVALID_ID);

    // SetMultiSlotVariable.
    CHECK(ps4_np_tus_set_multi_slot_variable(req, &self_t, slots, NULL, 2, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_set_multi_slot_variable(req, &self_t, slots, vals, 65, NULL, false) == NP_TUS_ERROR_TOO_MANY_SLOTID);
    CHECK(ps4_np_tus_set_multi_slot_variable(req, &empty_t, slots, vals, 2, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_set_multi_slot_variable(req, &acc_t, slots, vals, 2, NULL, false) == E_OUT);

    // GetMultiSlotDataStatus: the plain variants need the NP id and count too many slots as too
    // many NP ids.
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &none_t, slots, ds, sizeof(ds), 2, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_INSUF);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &np_t, slots, ds, sizeof(ds), 0, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_INSUF);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &np_t, slots, ds, sizeof(ds), 65, NP_TUS_OUT_PLAIN, NULL, false) ==
          NP_TUS_ERROR_TOO_MANY_NPID);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &acc_t, slots, dsa, sizeof(dsa), 0, NP_TUS_OUT_A, NULL, false) ==
          E_ARG);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &acc_t, slots, dsa, sizeof(dsa), 65, NP_TUS_OUT_A, NULL, false) ==
          NP_TUS_ERROR_TOO_MANY_SLOTID);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &acc_t, slots, dsc, sizeof(ds), 2, NP_TUS_OUT_CROSS_SAVE, NULL,
                                                false) == E_ALIGN);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &np_t, slots, ds, sizeof(ds), 2, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_OUT);

    // DeleteMultiSlotData / Variable.
    CHECK(ps4_np_tus_delete_multi_slot(req, &none_t, slots, 2, false, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_delete_multi_slot(req, &np_t, slots, 0, true, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_delete_multi_slot(req, &acc_t, slots, 0, true, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_delete_multi_slot(req, &acc_t, neg, 2, false, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_delete_multi_slot(req, &guest_t, slots, 2, true, NULL, false) == E_OUT);

    // AddAndGetVariable: the plain and account variants check the option before the output,
    // the AVUser variant after it.
    CHECK(ps4_np_tus_add_and_get_variable(req, &self_t, 0, 1, NULL, NULL, NULL, sizeof(v[0]), NP_TUS_OUT_PLAIN, &opt,
                                          false) == E_ARG);
    CHECK(ps4_np_tus_add_and_get_variable(req, &acc_t, 0, 1, NULL, NULL, NULL, sizeof(va[0]), NP_TUS_OUT_A, &opt,
                                          false) == E_ARG);
    CHECK(ps4_np_tus_add_and_get_variable(req, &guest_t, 0, 1, NULL, NULL, NULL, sizeof(va[0]), NP_TUS_OUT_A, &opt,
                                          false) == E_INSUF);
    CHECK(ps4_np_tus_add_and_get_variable(req, &self_t, 0, 1, NULL, NULL, &v[0], sizeof(v[0]) - 1, NP_TUS_OUT_PLAIN,
                                          NULL, false) == E_ALIGN);
    CHECK(ps4_np_tus_add_and_get_variable(req, &acc_t, -1, 1, NULL, NULL, &va[0], sizeof(va[0]), NP_TUS_OUT_A, NULL,
                                          false) == E_ARG);
    CHECK(ps4_np_tus_add_and_get_variable(req, &self_t, 0, 1, NULL, NULL, &v[0], sizeof(v[0]), NP_TUS_OUT_PLAIN, NULL,
                                          false) == E_OUT);

    // TryAndSetVariable: an operation type out of range is an invalid argument for the plain
    // variants and an invalid type for the others.
    CHECK(ps4_np_tus_try_and_set_variable(req, &none_t, 0, 1, 5, NULL, NULL, NULL, &v[0], sizeof(v[0]),
                                          NP_TUS_OUT_PLAIN, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_try_and_set_variable(req, &np_t, 0, 7, 5, NULL, NULL, NULL, &v[0], sizeof(v[0]), NP_TUS_OUT_PLAIN,
                                          NULL, false) == E_ARG);
    CHECK(ps4_np_tus_try_and_set_variable(req, &acc_t, 0, 0, 5, NULL, NULL, NULL, &va[0], sizeof(va[0]), NP_TUS_OUT_A,
                                          NULL, false) == NP_TUS_ERROR_INVALID_TYPE);
    CHECK(ps4_np_tus_try_and_set_variable(req, &guest_t, 0, 1, 5, NULL, NULL, NULL, &vc[0], sizeof(v[0]) + 8,
                                          NP_TUS_OUT_CROSS_SAVE, NULL, false) == E_ALIGN);
    CHECK(ps4_np_tus_try_and_set_variable(req, &guest_t, 0, 1, 5, NULL, NULL, NULL, &vc[0], sizeof(vc[0]),
                                          NP_TUS_OUT_CROSS_SAVE, NULL, false) == E_OUT);

    // GetData: only the ForCrossSave variants check the status size, before the slot.
    CHECK(ps4_np_tus_get_data(req, &self_t, 0, &ds[0], sizeof(ds[0]), buf, 0, 4, NP_TUS_OUT_PLAIN, &opt, false) == E_ARG);
    CHECK(ps4_np_tus_get_data(req, &self_t, 0, &ds[0], 0, buf, 0, 4, NP_TUS_OUT_PLAIN, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_get_data(req, &self_t, -1, &ds[0], sizeof(ds[0]), buf, 0, 4, NP_TUS_OUT_PLAIN, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_data(req, &acc_t, -1, NULL, 0, buf, 0, 4, NP_TUS_OUT_CROSS_SAVE, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_data(req, &acc_t, 0, &dsc[0], sizeof(ds[0]), buf, 0, 4, NP_TUS_OUT_CROSS_SAVE, NULL, false) ==
          E_ALIGN);
    CHECK(ps4_np_tus_get_data(req, &acc_t, 0, &dsa[0], 1, NULL, 0, 0, NP_TUS_OUT_A, NULL, false) == E_OUT);

    // SetData.
    CHECK(ps4_np_tus_set_data(req, &self_t, 0, 4, 4, NULL, NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_set_data(req, &self_t, 0, 4, 0, buf, NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_set_data(req, &self_t, 0, 4, 5, buf, NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_set_data(req, &empty_t, 0, 4, 4, buf, NULL, 0, NULL, NULL, NP_TUS_OUT_A, NULL, false) == E_ARG);

    // GetMultiUser*: the plain variants count a zero length as an insufficient argument; every
    // virtual user must be named.
    const NpTusTargets np_users = {NP_TUS_TARGET_NP_ID, &self, NULL, NULL};
    const NpTusTargets vu_users = {NP_TUS_TARGET_VUSER, NULL, vus, NULL};
    const OrbisNpAccountId accounts[2] = {1, 2};
    const NpTusTargets acc_users = {NP_TUS_TARGET_ACCOUNT, NULL, NULL, accounts};
    CHECK(ps4_np_tus_get_multi_user_variable(req, &np_users, 0, v, sizeof(v), 0, NP_TUS_OUT_PLAIN, NULL, false) == E_INSUF);
    CHECK(ps4_np_tus_get_multi_user_variable(req, &acc_users, 0, va, sizeof(va), 0, NP_TUS_OUT_A, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_multi_user_data_status(req, &acc_users, 0, dsa, sizeof(dsa), 102, NP_TUS_OUT_A, NULL, false) ==
          NP_TUS_ERROR_TOO_MANY_NPID);
    CHECK(ps4_np_tus_get_multi_user_data_status(req, &vu_users, 0, ds, sizeof(ds), 2, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_ARG);
    CHECK(ps4_np_tus_get_multi_user_data_status(req, &vu_users, 0, ds, sizeof(ds), 1, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_ALIGN);
    CHECK(ps4_np_tus_get_multi_user_variable(req, &acc_users, 0, vc, sizeof(vc), 2, NP_TUS_OUT_CROSS_SAVE, NULL, false) ==
          E_OUT);

    // GetFriends*: the plain variants take no option; the others read startSerialRank (1-based)
    // and check the option's size.
    const uint32_t rank0 = 0;
    NpTusFriendsOpt fopt = {NP_TUS_FRIENDS_OPT_SIZE, &rank0, NULL};
    CHECK(ps4_np_tus_get_friends_variable(req, 0, 1, 1, v, sizeof(v), 2, NP_TUS_OUT_PLAIN, &fopt, false) == E_ARG);
    CHECK(ps4_np_tus_get_friends_variable(req, 0, 1, 1, va, sizeof(va), 2, NP_TUS_OUT_A, &fopt, false) == E_ARG);
    fopt.size = NP_TUS_FRIENDS_OPT_SIZE - 1;
    CHECK(ps4_np_tus_get_friends_variable(req, 0, 1, 1, va, sizeof(va), 2, NP_TUS_OUT_A, &fopt, false) == E_ALIGN);
    CHECK(ps4_np_tus_get_friends_variable(req, 0, 1, 1, va, sizeof(va), 101, NP_TUS_OUT_A, NULL, false) ==
          NP_TUS_ERROR_TOO_MANY_NPID);
    CHECK(ps4_np_tus_get_friends_variable(req, 0, 1, 5, v, sizeof(v), 2, NP_TUS_OUT_PLAIN, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_friends_variable(req, 0, 1, 4, v, sizeof(v), 2, NP_TUS_OUT_PLAIN, NULL, false) == E_OUT);
    CHECK(ps4_np_tus_get_friends_data_status(req, 0, 1, 3, ds, sizeof(ds), 2, NP_TUS_OUT_PLAIN, NULL, false) == E_ARG);
    CHECK(ps4_np_tus_get_friends_data_status(req, 0, 1, 2, dsc, sizeof(dsc), 2, NP_TUS_OUT_CROSS_SAVE, NULL, false) ==
          E_OUT);

    // TSS.
    NpTssDataStatus tss;
    NpTssGetDataOpt topt = {NP_TSS_GET_DATA_OPT_SIZE - 1, NULL, NULL, NULL};
    CHECK(ps4_np_tss_get_data(req, 0, NULL, sizeof(tss), buf, 4, NULL, false) == E_INSUF);
    CHECK(ps4_np_tss_get_data(req, 0, &tss, sizeof(tss) - 1, buf, 4, NULL, false) == E_ALIGN);
    CHECK(ps4_np_tss_get_data(req, NP_TSS_MAX_SLOT_ID + 1, &tss, sizeof(tss), buf, 4, NULL, false) == E_ARG);
    CHECK(ps4_np_tss_get_data(req, 0, &tss, sizeof(tss), buf, 4, &topt, false) == E_ALIGN);
    CHECK(ps4_np_tss_get_small_storage(req, buf, NP_TSS_MAX_SIZE + 1, NULL, NULL, false) == E_ARG);
    CHECK(ps4_np_tss_get_small_storage(req, buf, 4, NULL, &opt, false) == E_ARG);
    CHECK(ps4_np_tss_get_small_storage(req, buf, 4, NULL, NULL, false) == E_OUT);
    printf("PASS checks\n");
    return 0;
}

// Without a sign-in an operation completes with SIGNED_OUT; SetData chunks and
// sceNpTssGetStorageAsync complete locally.
static int case_offline(void) {
    OrbisNpId self = np_id("Player1");
    const int32_t req = ps4_np_tus_create_request(ps4_np_tus_create_np_title_ctx(1, &self));
    const NpTusTarget self_t = by_np_id(NULL);
    int32_t slots[1] = {0};
    NpTusVariable v[1];
    int32_t result = 0;
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v), 1, NP_TUS_OUT_PLAIN, NULL, true) == E_OUT);
    CHECK(ps4_np_tus_poll_async(req, &result) == 0 && result == E_OUT);
    CHECK(ps4_np_tus_wait_async(req, &result) == 0 && result == E_OUT);

    // A chunk short of totalSize completes at once; the last one needs the server.
    CHECK(ps4_np_tus_set_data(req, &self_t, 0, 10, 4, "abcd", NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, true) == 0);
    CHECK(ps4_np_tus_poll_async(req, &result) == 0 && result == 0);
    CHECK(ps4_np_tus_set_data(req, &self_t, 0, 10, 6, "efghij", NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) ==
          E_OUT);
    // The transfer ended with that chunk: the next one of 4 bytes starts a new one.
    CHECK(ps4_np_tus_set_data(req, &self_t, 0, 10, 4, "abcd", NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) == 0);
    // Another slot starts a new transfer too.
    CHECK(ps4_np_tus_set_data(req, &self_t, 1, 8, 4, "abcd", NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) == 0);
    // The first result is final: an abort after completion changes nothing.
    CHECK(ps4_np_tus_abort_request(req) == 0);
    CHECK(ps4_np_tus_poll_async(req, &result) == 0 && result == 0);

    CHECK(ps4_np_tss_get_storage_async(req) == 0);
    CHECK(ps4_np_tus_wait_async(req, &result) == 0 && result == 0);
    CHECK(ps4_np_tss_get_storage_async(req + 100) == NP_TUS_ERROR_INVALID_ID);
    printf("PASS offline\n");
    return 0;
}

static int case_shims(void) {
    int32_t result = 0;
    const OrbisNpId self = np_id("Player1");
    CHECK(call(shim_sceNpTusCreateNpTitleCtx, 1, 0) == E_INSUF);
    const int32_t ctx = call(shim_sceNpTusCreateNpTitleCtx, 1, A(&self));
    CHECK(ctx > 0);
    const int32_t req = call(shim_sceNpTusCreateRequest, (uint64_t)ctx, 0);
    CHECK(req > 0);
    g_sdk = 0x8000000;
    CHECK(call(shim_sceNpTusCreateNpTitleCtxA, 1, (uint64_t)(int64_t)-1) == (int32_t)ORBIS_NP_ERROR_USER_NOT_FOUND);
    g_sdk = 0x9508001;
    CHECK(call(shim_sceNpTusCreateNpTitleCtxA, 1, (uint64_t)(int64_t)-1) == (int32_t)ORBIS_NP_ERROR_INVALID_ARGUMENT);

    const uint64_t opt = 0;
    int32_t slots[2] = {0, 1};
    NpTusVariable v[2];
    NpTusVariableA va[2];
    uint8_t buf[16] = {0};

    // GetMultiSlotVariable: option is the first stack argument.
    uint64_t stack[8] = {0};
    const uint64_t gmsv[6] = {(uint64_t)req, 0, A(slots), A(v), sizeof(v), 2};
    CHECK(call_args(shim_sceNpTusGetMultiSlotVariable, gmsv, stack) == E_OUT);
    stack[1] = A(&opt);
    CHECK(call_args(shim_sceNpTusGetMultiSlotVariable, gmsv, stack) == E_ARG);

    // AddAndGetVariableAAsync: the account id by value; outVariable, its size and option on the
    // stack.
    uint64_t add_stack[4] = {0, A(&va[0]), sizeof(va[0]), 0};
    const uint64_t add[6] = {(uint64_t)req, 0x1234, 0, 5, 0, 0};
    CHECK(call_args(shim_sceNpTusAddAndGetVariableAAsync, add, add_stack) == E_OUT);
    CHECK(call(shim_sceNpTusPollAsync, (uint64_t)req, A(&result)) == 0 && result == E_OUT);
    add_stack[2] = sizeof(va[0]) - 1;
    CHECK(call_args(shim_sceNpTusAddAndGetVariableAAsync, add, add_stack) == E_ALIGN);
    add_stack[2] = sizeof(va[0]);
    add_stack[3] = A(&opt);
    CHECK(call_args(shim_sceNpTusAddAndGetVariableAAsync, add, add_stack) == E_ARG);

    // TryAndSetVariableVUser: author, date, resultVariable, its size and option on the stack.
    const OrbisNpOnlineId guest = vuser("Guest");
    uint64_t try_stack[6] = {0, 0, 0, A(&v[0]), sizeof(v[0]), 0};
    uint64_t try_reg[6] = {(uint64_t)req, A(&guest), 0, 1, 7, 0};
    CHECK(call_args(shim_sceNpTusTryAndSetVariableVUser, try_reg, try_stack) == E_OUT);
    try_stack[4] = sizeof(v[0]) + 1;
    CHECK(call_args(shim_sceNpTusTryAndSetVariableVUser, try_reg, try_stack) == E_ALIGN);
    try_stack[4] = sizeof(v[0]);
    try_reg[3] = 9;
    CHECK(call_args(shim_sceNpTusTryAndSetVariableVUser, try_reg, try_stack) == E_ARG);

    // SetDataAsync: info, infoStructSize, author, date and option on the stack.
    NpTusDataInfo info;
    memset(&info, 0, sizeof(info));
    uint64_t set_stack[6] = {0, A(&info), sizeof(info), 0, 0, 0};
    uint64_t set_reg[6] = {(uint64_t)req, 0, 0, 8, 8, A(buf)};
    CHECK(call_args(shim_sceNpTusSetDataAsync, set_reg, set_stack) == E_OUT);
    set_stack[5] = A(&opt);
    CHECK(call_args(shim_sceNpTusSetDataAsync, set_reg, set_stack) == E_ARG);
    set_stack[5] = 0;
    set_reg[4] = 9;
    CHECK(call_args(shim_sceNpTusSetDataAsync, set_reg, set_stack) == E_ARG);

    // GetDataVUser: recvSize and option on the stack.
    NpTusDataStatus ds;
    uint64_t get_stack[3] = {0, sizeof(buf), 0};
    const uint64_t get_reg[6] = {(uint64_t)req, A(&guest), 0, A(&ds), sizeof(ds), A(buf)};
    CHECK(call_args(shim_sceNpTusGetDataVUser, get_reg, get_stack) == E_OUT);
    get_stack[2] = A(&opt);
    CHECK(call_args(shim_sceNpTusGetDataVUser, get_reg, get_stack) == E_ARG);

    // GetFriendsVariableA: arrayLen and the option on the stack; the option's startSerialRank
    // and size are read through guest memory.
    const uint32_t rank0 = 0;
    uint64_t fopt[3] = {NP_TUS_FRIENDS_OPT_SIZE, A(&rank0), 0};
    uint64_t f_stack[3] = {0, 1, A(fopt)};
    const uint64_t f_reg[6] = {(uint64_t)req, 0, 1, 1, A(va), sizeof(va[0])};
    CHECK(call_args(shim_sceNpTusGetFriendsVariableA, f_reg, f_stack) == E_ARG);
    fopt[1] = 0;
    CHECK(call_args(shim_sceNpTusGetFriendsVariableA, f_reg, f_stack) == E_OUT);
    fopt[0] = NP_TUS_FRIENDS_OPT_SIZE - 1;
    CHECK(call_args(shim_sceNpTusGetFriendsVariableA, f_reg, f_stack) == E_ALIGN);

    // GetMultiUserVariableAVUser: the virtual user array.
    const OrbisNpOnlineId vus[2] = {vuser("A"), vuser("B")};
    uint64_t mu_stack[2] = {0, 0};
    const uint64_t mu_reg[6] = {(uint64_t)req, A(vus), 0, A(va), sizeof(va), 2};
    CHECK(call_args(shim_sceNpTusGetMultiUserVariableAVUser, mu_reg, mu_stack) == E_OUT);

    // TssGetData: the option on the stack, its size read through guest memory.
    NpTssDataStatus tss;
    const uint64_t offset = 4;
    uint64_t topt[4] = {NP_TSS_GET_DATA_OPT_SIZE, A(&offset), 0, 0};
    uint64_t t_stack[2] = {0, A(topt)};
    const uint64_t t_reg[6] = {(uint64_t)req, 0, A(&tss), sizeof(tss), A(buf), sizeof(buf)};
    CHECK(call_args(shim_sceNpTssGetData, t_reg, t_stack) == E_OUT);
    topt[0] = NP_TSS_GET_DATA_OPT_SIZE - 1;
    CHECK(call_args(shim_sceNpTssGetData, t_reg, t_stack) == E_ALIGN);

    uint64_t content_length = 0;
    const uint64_t ss_reg[6] = {(uint64_t)req, A(buf), NP_TSS_MAX_SIZE + 1, A(&content_length), 0, 0};
    CHECK(call_args(shim_sceNpTssGetSmallStorage, ss_reg, NULL) == E_ARG);

    CHECK(call(shim_sceNpTssGetStorageAsync, (uint64_t)req, 0) == 0);
    CHECK(call(shim_sceNpTusPollAsync, (uint64_t)req, A(&result)) == 0 && result == 0);
    CHECK(call(shim_sceNpTusSetTimeout, (uint64_t)req, 0) == 0); // a stub in shadPS4
    printf("PASS shim-args\n");
    return 0;
}

// An npbind.dat with one communication id; returns its size.
static size_t make_npbind(uint8_t *out, const char *id) {
    memset(out, 0, 0x80);
    const uint8_t magic[4] = {0xD2, 0x94, 0xA0, 0x18};
    memcpy(out, magic, 4);
    out[31] = 1;
    size_t at = 0x80;
    static const uint16_t sizes[4] = {12, 12, 176, 16};
    for (int e = 0; e < 4; e++) {
        out[at] = 0;
        out[at + 1] = (uint8_t)(0x10 + e);
        out[at + 2] = (uint8_t)(sizes[e] >> 8);
        out[at + 3] = (uint8_t)sizes[e];
        memset(out + at + 4, 0, sizes[e]);
        if (e == 0) memcpy(out + at + 4, id, 12);
        at += 4 + sizes[e];
    }
    memset(out + at, 0, 0x98);
    return at + 0x98;
}

typedef struct {
    int32_t req;
    int32_t ret;
    int32_t result;
} Waiter;

static void *waiter_main(void *arg) {
    Waiter *w = arg;
    w->ret = ps4_np_tus_wait_async(w->req, &w->result);
    return NULL;
}

// Signed in as Player1 (account 0x1234) to a local shadNet server, for a title whose npbind.dat
// lists NPWR12345_00. Friend1 (account 0x5678) is another registered user.
static int case_online(void) {
    FakeShadNet server = {.account_id = 0x1234, .lookup_npid = "Friend1", .lookup_account = 0x5678};
    CHECK(fake_shadnet_start(&server) == 0);
    static uint8_t bind[1024];
    static char bind_path[] = "/tmp/ps4recomp_npbind_XXXXXX"; // g_npbind_path refers to it
    int fd = mkstemp(bind_path);
    CHECK(fd >= 0);
    const size_t bind_len = make_npbind(bind, "NPWR12345_00");
    CHECK(write(fd, bind, bind_len) == (ssize_t)bind_len);
    close(fd);
    g_npbind_path = bind_path;
    char path[] = "/tmp/ps4recomp_np_tus_XXXXXX";
    fd = mkstemp(path);
    CHECK(fd >= 0);
    char json[256];
    const int n = snprintf(json, sizeof(json),
                           "{\"enabled\": true, \"server\": \"127.0.0.1:%u\", \"npid\": \"Player1\", "
                           "\"password\": \"pw\"}",
                           (unsigned)server.port);
    CHECK(write(fd, json, (size_t)n) == n);
    close(fd);
    setenv("PS4_SHADNET_CONFIG", path, 1);

    // Title contexts: from an NP id (the first one signs in) or by user id once signed in.
    const OrbisNpId self = np_id("Player1");
    const int32_t ctx = ps4_np_tus_create_np_title_ctx(2, &self);
    CHECK(ctx > 0 && server.sessions == 1);
    const int32_t user = ORBIS_USER_SERVICE_INITIAL_USER_ID;
    CHECK(ps4_np_tus_create_np_title_ctx_a(2, user + 1, g_sdk) == E_OUT);
    CHECK(ps4_np_tus_create_np_title_ctx_a(2, user, g_sdk) > 0);
    const int32_t req = ps4_np_tus_create_request(ctx);
    int32_t result = 0;

    // Variables of the title context's own user go by account id; the request carries the
    // communication id.
    const NpTusTarget self_t = by_np_id(NULL);
    int32_t slots[3] = {0, 1, 2};
    int64_t vals[2] = {10, 20};
    CHECK(ps4_np_tus_set_multi_slot_variable(req, &self_t, slots, vals, 2, NULL, false) == 0);
    CHECK(strcmp(server.score_comm_id, "NPWR12345_00") == 0);
    CHECK(server.tus_owner_account == 0x1234 && strcmp(server.tus_owner_np_id, "Player1") == 0);
    NpTusVariable v[3];
    memset(v, 0xEE, sizeof(v));
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(v), 3, NP_TUS_OUT_PLAIN, NULL, false) == 3);
    CHECK(v[0].has_data == 1 && v[0].variable == 10 && v[1].variable == 20 && v[2].has_data == 0);
    CHECK(strcmp(v[0].owner_id.handle.data, "Player1") == 0 && v[0].owner_account_id == 0x1234);
    CHECK(v[0].last_changed_date == FAKE_TUS_DATE && strcmp(v[0].last_changed_author_id.handle.data, "Player1") == 0);
    CHECK(v[0].last_changed_author_account_id == 0x1234 && v[0].pad[0] == 0);

    // AddAndGet by account id, with author and date conditions; the variable comes back with
    // its previous value. A date condition the server rejects is CONDITIONS_NOT_SATISFIED.
    const NpTusTarget acc_t = by_account(0x1234);
    const OrbisNpAccountId author = 0x1234;
    uint64_t date = FAKE_TUS_DATE;
    NpTusVariableA va;
    CHECK(ps4_np_tus_add_and_get_variable(req, &acc_t, 0, 5, &author, &date, &va, sizeof(va), NP_TUS_OUT_A, NULL,
                                          false) == 0);
    CHECK(va.variable == 15 && va.old_variable == 10 && va.has_data == 1 && strcmp(va.owner_id.data, "Player1") == 0);
    CHECK(server.tus_author_check && server.tus_author == 0x1234 && server.tus_date_check && server.tus_date == date);
    date = 1;
    CHECK(ps4_np_tus_add_and_get_variable(req, &acc_t, 0, 5, NULL, &date, &va, sizeof(va), NP_TUS_OUT_A, NULL, false) ==
          NP_TUS_SERVER_ERROR_CONDITIONS_NOT_SATISFIED);
    // A plain variant's author is an NP id.
    const OrbisNpId author_id = np_id("Player1");
    CHECK(ps4_np_tus_add_and_get_variable(req, &self_t, 1, 1, &author_id, NULL, &v[0], sizeof(v[0]), NP_TUS_OUT_PLAIN,
                                          NULL, false) == 0);
    CHECK(v[0].variable == 21 && server.tus_author_check && server.tus_author == 0 &&
          strcmp(server.tus_author_np_id, "Player1") == 0 && !server.tus_date_check);

    // TryAndSet: compared with compareValue, or with the value itself when it is absent.
    NpTusVariableForCrossSave vc;
    const int64_t fifteen = 15;
    CHECK(ps4_np_tus_try_and_set_variable(req, &acc_t, 0, NP_TUS_OPETYPE_EQUAL, 99, &fifteen, NULL, NULL, &vc,
                                          sizeof(vc), NP_TUS_OUT_CROSS_SAVE, NULL, false) == 0);
    CHECK(vc.variable == 99 && vc.old_variable == 15 && server.tus_has_compare && server.tus_compare == 15);
    CHECK(ps4_np_tus_try_and_set_variable(req, &acc_t, 0, NP_TUS_OPETYPE_EQUAL, 50, NULL, NULL, NULL, &vc, sizeof(vc),
                                          NP_TUS_OUT_CROSS_SAVE, NULL, false) == 0);
    CHECK(vc.variable == 99 && !server.tus_has_compare && server.tus_compare == 50);

    // A virtual user.
    const OrbisNpOnlineId guest = vuser("Guest");
    const NpTusTarget guest_t = by_vuser(&guest);
    int64_t seven = 7;
    CHECK(ps4_np_tus_set_multi_slot_variable(req, &guest_t, &slots[2], &seven, 1, NULL, false) == 0);
    CHECK(strcmp(server.tus_vuser, "Guest") == 0 && server.tus_owner_account == 0);
    NpTusVariableA vas[1];
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &guest_t, &slots[2], vas, sizeof(vas), 1, NP_TUS_OUT_A, NULL, false) ==
          1);
    CHECK(vas[0].variable == 7 && vas[0].owner_id.data[0] == '\0');

    // Several users: Friend1 by NP id and the own user by an empty one; an unknown NP id is
    // USER_PROFILE_NOT_FOUND.
    OrbisNpId users[2] = {np_id("Friend1"), np_id("")};
    const NpTusTargets np_users = {NP_TUS_TARGET_NP_ID, users, NULL, NULL};
    NpTusVariable uv[2];
    CHECK(ps4_np_tus_get_multi_user_variable(req, &np_users, 0, uv, sizeof(uv), 2, NP_TUS_OUT_PLAIN, NULL, false) == 2);
    CHECK(server.tus_users == 2 && uv[0].has_data == 0 && strcmp(uv[0].owner_id.handle.data, "Friend1") == 0);
    CHECK(uv[0].owner_account_id == 0x5678 && uv[1].variable == 99);
    users[0] = np_id("Nobody");
    CHECK(ps4_np_tus_get_multi_user_variable(req, &np_users, 0, uv, sizeof(uv), 2, NP_TUS_OUT_PLAIN, NULL, false) ==
          NP_TUS_SERVER_ERROR_USER_PROFILE_NOT_FOUND);

    // SetData in two chunks: only the last one reaches the server, with the first one's info.
    NpTusDataInfo info;
    memset(&info, 0, sizeof(info));
    info.size = 3;
    memcpy(info.data, "inf", 3);
    const int before = server.tus_requests;
    CHECK(ps4_np_tus_set_data(req, &self_t, 1, 10, 5, "hello", &info, sizeof(info), NULL, NULL, NP_TUS_OUT_PLAIN, NULL,
                              false) == 0);
    CHECK(server.tus_requests == before);
    CHECK(ps4_np_tus_set_data(req, &self_t, 1, 10, 5, "world", NULL, 0, NULL, NULL, NP_TUS_OUT_PLAIN, NULL, false) == 0);
    CHECK(server.tus_requests == before + 1);
    CHECK(server.tus[0].data_len[1] == 10 && memcmp(server.tus[0].data[1], "helloworld", 10) == 0);
    CHECK(server.tus[0].info_len[1] == 3 && memcmp(server.tus[0].info[1], "inf", 3) == 0);

    // GetData through the shim: the status names the guest buffer; the next call of the same
    // target continues the transfer.
    NpTusDataStatus ds;
    char data[8];
    memset(data, 0, sizeof(data));
    uint64_t get_stack[3] = {0, 4, 0};
    const uint64_t get_reg[6] = {(uint64_t)req, 0, 1, A(&ds), sizeof(ds), A(data)};
    CHECK(call_args(shim_sceNpTusGetData, get_reg, get_stack) == 4);
    CHECK(memcmp(data, "hell", 4) == 0 && ds.data == guest_addr((uintptr_t)data) && ds.has_data == 1);
    CHECK(ds.data_size == 10 && ds.info.size == 3 && memcmp(ds.info.data, "inf", 3) == 0);
    CHECK(strcmp(ds.owner_id.handle.data, "Player1") == 0 && ds.last_changed_date == FAKE_TUS_DATE);
    char rest[8];
    CHECK(ps4_np_tus_get_data(req, &self_t, 1, &ds, sizeof(ds), rest, 0, sizeof(rest), NP_TUS_OUT_PLAIN, NULL, false) == 6);
    CHECK(memcmp(rest, "oworld", 6) == 0);
    // Another target starts over; a status capacity shorter than the structure is honoured.
    NpTusDataStatusA dsa;
    memset(&dsa, 0xEE, sizeof(dsa));
    CHECK(ps4_np_tus_get_data(req, &acc_t, 1, &dsa, 64, rest, 0, 2, NP_TUS_OUT_A, NULL, false) == 2);
    CHECK(memcmp(rest, "he", 2) == 0 && dsa.has_data == 1 && dsa.data_size == 0xEEEEEEEEEEEEEEEEull);

    // Data statuses of several slots; DeleteMultiSlotData clears one.
    NpTusDataStatusA st[2];
    const NpTusTarget acc_t2 = by_account(0x1234);
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &acc_t2, &slots[1], st, sizeof(st), 2, NP_TUS_OUT_A, NULL, false) ==
          2);
    CHECK(st[0].has_data == 1 && st[0].data_size == 10 && st[0].owner_account_id == 0x1234 && st[1].has_data == 0);
    const NpTusTarget np_t = by_np_id(&self);
    CHECK(ps4_np_tus_delete_multi_slot(req, &np_t, &slots[1], 1, false, NULL, false) == 0);
    NpTusDataStatus pst[1];
    CHECK(ps4_np_tus_get_multi_slot_data_status(req, &np_t, &slots[1], pst, sizeof(pst), 1, NP_TUS_OUT_PLAIN, NULL,
                                                false) == 1);
    CHECK(pst[0].has_data == 0);
    CHECK(ps4_np_tus_delete_multi_slot(req, &acc_t2, slots, 1, true, NULL, false) == 0);
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &self_t, slots, v, sizeof(NpTusVariable), 1, NP_TUS_OUT_PLAIN, NULL,
                                             false) == 1);
    CHECK(v[0].has_data == 0);

    // Friends: startSerialRank becomes a 0-based offset; hits is the server's total.
    const uint32_t rank3 = 3;
    uint32_t hits = 0;
    const NpTusFriendsOpt fopt = {NP_TUS_FRIENDS_OPT_SIZE, &rank3, &hits};
    NpTusVariableA fv[2];
    CHECK(ps4_np_tus_get_friends_variable(req, 1, 1, 4, fv, sizeof(fv), 2, NP_TUS_OUT_A, &fopt, false) == 1);
    CHECK(server.tus_start_offset == 2 && server.tus_max == 2 && server.tus_sort == 4 && server.tus_include_self);
    CHECK(hits == FAKE_TUS_FRIEND_TOTAL && fv[0].variable == 21);
    NpTusDataStatus fds[2];
    CHECK(ps4_np_tus_get_friends_data_status(req, 1, 0, 1, fds, sizeof(fds), 2, NP_TUS_OUT_PLAIN, NULL, false) == 0);
    CHECK(!server.tus_include_self && server.tus_start_offset == 0);

    // TSS: a transfer continues from where the previous call stopped.
    NpTssDataStatus tss;
    char tdata[9] = {0};
    CHECK(ps4_np_tss_get_data(req, 3, &tss, sizeof(tss), tdata, 8, NULL, false) == 0);
    CHECK(memcmp(tdata, "TSS-STOR", 8) == 0 && server.tss_slot == 3 && !server.tss_has_offset);
    CHECK(tss.status == 0 && tss.modified == FAKE_TUS_DATE && tss.content_length == strlen(FAKE_TSS_STORAGE));
    CHECK(ps4_np_tss_get_data(req, 3, &tss, sizeof(tss), tdata, 8, NULL, false) == 0);
    CHECK(memcmp(tdata, "AGE-0123", 8) == 0 && server.tss_has_offset && server.tss_offset == 8 && tss.status == 1);
    const uint64_t offset = 12;
    const NpTssGetDataOpt topt = {NP_TSS_GET_DATA_OPT_SIZE, &offset, NULL, NULL};
    CHECK(ps4_np_tss_get_data(req, 4, &tss, sizeof(tss), tdata, 8, &topt, false) == 0);
    CHECK(memcmp(tdata, "01234567", 8) == 0 && server.tss_offset == 12);
    char small[32] = {0};
    uint64_t content_length = 0;
    CHECK(ps4_np_tss_get_small_storage(req, small, sizeof(small), &content_length, NULL, false) == 0);
    CHECK(strcmp(small, FAKE_TSS_STORAGE) == 0 && content_length == strlen(FAKE_TSS_STORAGE) && server.tss_slot == 0);

    // Asynchronous: PollAsync runs until the reply arrives, WaitAsync returns its result.
    server.hold_replies = true;
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &guest_t, &slots[2], vas, sizeof(vas), 1, NP_TUS_OUT_A, NULL, true) ==
          0);
    CHECK(ps4_np_tus_poll_async(req, &result) == NP_TUS_POLL_ASYNC_RUNNING);
    server.hold_replies = false;
    CHECK(ps4_np_tus_wait_async(req, &result) == 0 && result == 1);

    // An abort completes the operation at once; the late reply still fills the output.
    server.hold_replies = true;
    memset(vas, 0, sizeof(vas));
    CHECK(ps4_np_tus_get_multi_slot_variable(req, &guest_t, &slots[2], vas, sizeof(vas), 1, NP_TUS_OUT_A, NULL, true) ==
          0);
    CHECK(ps4_np_tus_abort_request(req) == 0);
    CHECK(ps4_np_tus_poll_async(req, &result) == 0 && result == NP_TUS_ERROR_ABORTED);
    server.hold_replies = false;
    for (int i = 0; i < 2000 && vas[0].variable != 7; i++) usleep(1000); // the reply arrives
    CHECK(vas[0].variable == 7);
    CHECK(ps4_np_tus_poll_async(req, &result) == 0 && result == NP_TUS_ERROR_ABORTED);

    // A thread in WaitAsync gets ABORTED when the request is deleted.
    const int32_t doomed = ps4_np_tus_create_request(ctx);
    server.hold_replies = true;
    CHECK(ps4_np_tus_get_multi_slot_variable(doomed, &guest_t, &slots[2], vas, sizeof(vas), 1, NP_TUS_OUT_A, NULL,
                                             true) == 0);
    Waiter w = {.req = doomed, .ret = 1};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, waiter_main, &w) == 0);
    usleep(20000);
    CHECK(ps4_np_tus_delete_request(doomed) == 0);
    pthread_join(t, NULL);
    CHECK(w.ret == 0 && w.result == NP_TUS_ERROR_ABORTED);
    server.hold_replies = false;

    // A title context of a user without a session is signed out.
    const OrbisNpId stranger = np_id("Stranger");
    const int32_t other = ps4_np_tus_create_request(ps4_np_tus_create_np_title_ctx(2, &stranger));
    CHECK(ps4_np_tus_get_multi_slot_variable(other, &self_t, slots, v, sizeof(NpTusVariable), 1, NP_TUS_OUT_PLAIN, NULL,
                                             false) == E_OUT);

    // An operation in flight when the session ends completes signed out.
    server.hold_replies = true;
    const int32_t pending = ps4_np_tus_create_request(ctx);
    CHECK(ps4_np_tus_get_multi_slot_variable(pending, &guest_t, &slots[2], vas, sizeof(vas), 1, NP_TUS_OUT_A, NULL,
                                             true) == 0);
    ps4_np_handler_shutdown();
    server.hold_replies = false;
    CHECK(ps4_np_tus_wait_async(pending, &result) == 0 && result == E_OUT);

    fake_shadnet_stop(&server);
    unlink(path);
    unlink(bind_path);
    g_npbind_path = NULL;
    CHECK(server.failures == 0);
    printf("PASS online\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (strcmp(argv[1], "online") == 0) return case_online();
    // The other cases run with shadNet off.
    setenv("PS4_SHADNET_CONFIG", "/nonexistent/shadnet.json", 1);
    if (strcmp(argv[1], "contexts") == 0) return case_contexts();
    if (strcmp(argv[1], "checks") == 0) return case_checks();
    if (strcmp(argv[1], "offline") == 0) return case_offline();
    if (strcmp(argv[1], "shim-args") == 0) return case_shims();
    return 2;
}
