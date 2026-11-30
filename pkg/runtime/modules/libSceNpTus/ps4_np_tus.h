// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNpTus (TUS and TSS), following shadPS4 src/core/libraries/np/np_tus. See ps4_np_tus.c.

#ifndef PS4_NP_TUS_H
#define PS4_NP_TUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ps4_np.h"
#include "recomp_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

// NP error codes (shadPS4 np_error.h).
#define NP_TUS_ERROR_SIGNED_OUT                         ((int32_t)0x80550006)
#define NP_TUS_ERROR_OUT_OF_MEMORY                      ((int32_t)0x80550703)
#define NP_TUS_ERROR_INVALID_ARGUMENT                   ((int32_t)0x80550704)
#define NP_TUS_ERROR_NO_LOGIN                           ((int32_t)0x80550705)
#define NP_TUS_ERROR_TOO_MANY_OBJECTS                   ((int32_t)0x80550706)
#define NP_TUS_ERROR_ABORTED                            ((int32_t)0x80550707)
#define NP_TUS_ERROR_BAD_RESPONSE                       ((int32_t)0x80550708)
#define NP_TUS_ERROR_INSUFFICIENT_ARGUMENT              ((int32_t)0x8055070C)
#define NP_TUS_ERROR_INVALID_ID                         ((int32_t)0x8055070E)
#define NP_TUS_ERROR_INVALID_TYPE                       ((int32_t)0x80550711)
#define NP_TUS_ERROR_INVALID_ALIGNMENT                  ((int32_t)0x80550714)
#define NP_TUS_ERROR_TOO_MANY_SLOTID                    ((int32_t)0x80550718)
#define NP_TUS_ERROR_TOO_MANY_NPID                      ((int32_t)0x80550719)
#define NP_TUS_SERVER_ERROR_FORBIDDEN                   ((int32_t)0x80550806)
#define NP_TUS_SERVER_ERROR_INTERNAL_SERVER_ERROR       ((int32_t)0x80550807)
#define NP_TUS_SERVER_ERROR_USER_PROFILE_NOT_FOUND      ((int32_t)0x8055080D)
#define NP_TUS_SERVER_ERROR_CONDITIONS_NOT_SATISFIED    ((int32_t)0x80550873)

// Limits (shadPS4 np_tus.cpp).
#define NP_TUS_MAX_TITLE_CTX 32
#define NP_TUS_MAX_REQUESTS 256
#define NP_TUS_MAX_SLOTS_PER_REQUEST 64
#define NP_TUS_MAX_SELECTED_FRIENDS 100
#define NP_TUS_MAX_USERS_PER_REQUEST 101
#define NP_TSS_MAX_SIZE (64u * 1024u)
#define NP_TSS_MAX_SLOT_ID 15
#define NP_TUS_INVALID_SERVICE_LABEL 0xFFFFFFFFu

// OrbisNpTusOpeType, OrbisNpTusDataStatusSortType, OrbisNpTusVariableSortType.
#define NP_TUS_OPETYPE_EQUAL 1
#define NP_TUS_OPETYPE_LESS_OR_EQUAL 6
#define NP_TUS_DATASTATUS_SORTTYPE_DESCENDING_DATE 1
#define NP_TUS_DATASTATUS_SORTTYPE_ASCENDING_DATE 2
#define NP_TUS_VARIABLE_SORTTYPE_DESCENDING_DATE 1
#define NP_TUS_VARIABLE_SORTTYPE_ASCENDING_VALUE 4

// sceNpTusPollAsync result while the operation runs.
#define NP_TUS_POLL_ASYNC_RUNNING 1

// Guest structures (shadPS4 np_tus.h).
typedef struct NpTusDataInfo {
    uint64_t size;
    uint8_t data[384];
} NpTusDataInfo;

#pragma pack(push, 4)
typedef struct NpTusVariable {
    OrbisNpId owner_id;
    int32_t has_data;
    uint8_t pad[4];
    uint64_t last_changed_date;
    OrbisNpId last_changed_author_id;
    int64_t variable;
    int64_t old_variable;
    OrbisNpAccountId owner_account_id;
    OrbisNpAccountId last_changed_author_account_id;
} NpTusVariable;

typedef struct NpTusVariableA {
    OrbisNpOnlineId owner_id;
    uint8_t reserved1[16];
    int32_t has_data;
    uint64_t last_changed_date;
    uint8_t pad[4];
    OrbisNpOnlineId last_changed_author_id;
    uint8_t reserved2[16];
    int64_t variable;
    int64_t old_variable;
    OrbisNpAccountId owner_account_id;
    OrbisNpAccountId last_changed_author_account_id;
} NpTusVariableA;
#pragma pack(pop)

typedef struct NpTusVariableForCrossSave {
    OrbisNpId owner_id;
    int32_t has_data;
    uint64_t last_changed_date;
    uint8_t pad[4];
    OrbisNpId last_changed_author_id;
    int64_t variable;
    int64_t old_variable;
    OrbisNpAccountId owner_account_id;
    OrbisNpAccountId last_changed_author_account_id;
} NpTusVariableForCrossSave;

typedef struct NpTusDataStatus {
    OrbisNpId owner_id;
    int32_t has_data;
    uint64_t last_changed_date;
    OrbisNpId last_changed_author_id;
    uint8_t pad[4];
    uint64_t data; // guest address
    uint64_t data_size;
    NpTusDataInfo info;
} NpTusDataStatus;

typedef struct NpTusDataStatusA {
    OrbisNpOnlineId owner_id;
    uint8_t reserved1[16];
    int32_t has_data;
    uint64_t last_changed_date;
    OrbisNpOnlineId last_changed_author_id;
    uint8_t reserved2[20];
    uint64_t data; // guest address
    uint64_t data_size;
    NpTusDataInfo info;
    OrbisNpAccountId owner_account_id;
    OrbisNpAccountId last_changed_author_account_id;
    uint8_t reserved[16];
} NpTusDataStatusA;

typedef struct NpTusDataStatusForCrossSave {
    OrbisNpId owner_id;
    int32_t has_data;
    uint64_t last_changed_date;
    OrbisNpId last_changed_author_id;
    uint8_t pad[4];
    uint64_t data; // guest address
    uint64_t data_size;
    NpTusDataInfo info;
    OrbisNpAccountId owner_account_id;
    OrbisNpAccountId last_changed_author_account_id;
    uint8_t reserved[16];
} NpTusDataStatusForCrossSave;

typedef struct NpTssDataStatus {
    uint64_t modified;
    int32_t status; // OrbisNpTssStatus
    uint64_t content_length;
} NpTssDataStatus;

typedef struct NpTssIfModifiedSinceParam {
    int32_t if_type;
    int8_t padding[4];
    uint64_t last_modified;
} NpTssIfModifiedSinceParam;

// Guest sizes of the option structures (OrbisNpTusGetFriends*OptParam, OrbisNpTssGetDataOptParam).
#define NP_TUS_FRIENDS_OPT_SIZE 24
#define NP_TSS_GET_DATA_OPT_SIZE 32

// The host view of an OrbisNpTusGetFriendsVariableOptParam / ...DataStatusOptParam (its guest
// pointers translated, NULL for a guest NULL).
typedef struct NpTusFriendsOpt {
    uint64_t size;
    const uint32_t *start_serial_rank;
    uint32_t *hits;
} NpTusFriendsOpt;

// The host view of an OrbisNpTssGetDataOptParam.
typedef struct NpTssGetDataOpt {
    uint64_t size;
    const uint64_t *offset;
    const uint64_t *last_byte;
    const NpTssIfModifiedSinceParam *if_param;
} NpTssGetDataOpt;

// Who an operation targets: the plain variants name an NP id, the VUser variants a virtual
// user, the A and ForCrossSave variants an account id.
typedef enum NpTusTargetKind {
    NP_TUS_TARGET_NP_ID,
    NP_TUS_TARGET_VUSER,
    NP_TUS_TARGET_ACCOUNT,
} NpTusTargetKind;

typedef struct NpTusTarget {
    NpTusTargetKind kind;
    const OrbisNpId *np_id;         // NP_TUS_TARGET_NP_ID (may be NULL: the title context's user)
    const OrbisNpOnlineId *vuser;   // NP_TUS_TARGET_VUSER (OrbisNpTusVirtualUserId)
    OrbisNpAccountId account_id;    // NP_TUS_TARGET_ACCOUNT
} NpTusTarget;

// The several users of a GetMultiUser* operation: arrays of the target kind.
typedef struct NpTusTargets {
    NpTusTargetKind kind;
    const OrbisNpId *np_ids;
    const OrbisNpOnlineId *vusers;
    const OrbisNpAccountId *account_ids;
} NpTusTargets;

// The output layout: plain (NpTusVariable / NpTusDataStatus, whose last-changed author is an
// OrbisNpId), A (NpTusVariableA / NpTusDataStatusA, author by account id) or ForCrossSave.
typedef enum NpTusOutKind {
    NP_TUS_OUT_PLAIN,
    NP_TUS_OUT_A,
    NP_TUS_OUT_CROSS_SAVE,
} NpTusOutKind;

int32_t ps4_np_tus_create_np_title_ctx(OrbisNpServiceLabel service_label, const OrbisNpId *np_id);
// sdk_version: the game's compiled SDK version (sceNpGetNpId's invalid-user error depends on it).
int32_t ps4_np_tus_create_np_title_ctx_a(OrbisNpServiceLabel service_label, int32_t user_id, uint32_t sdk_version);
int32_t ps4_np_tus_delete_np_title_ctx(int32_t ctx_id);
int32_t ps4_np_tus_create_request(int32_t title_ctx_id);
int32_t ps4_np_tus_delete_request(int32_t req_id);
int32_t ps4_np_tus_abort_request(int32_t req_id);
int32_t ps4_np_tus_poll_async(int32_t req_id, int32_t *result);
int32_t ps4_np_tus_wait_async(int32_t req_id, int32_t *result);

// Every operation below is the Async variant when is_async, else the synchronous one (the
// Async variant, then WaitAsync).
int32_t ps4_np_tus_get_multi_slot_variable(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                           void *variables, uint64_t variables_size, int32_t array_len,
                                           NpTusOutKind out, const void *option, bool is_async);
int32_t ps4_np_tus_set_multi_slot_variable(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                           const int64_t *variables, int32_t array_len, const void *option,
                                           bool is_async);
int32_t ps4_np_tus_get_multi_slot_data_status(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                              void *statuses, uint64_t statuses_size, int32_t array_len,
                                              NpTusOutKind out, const void *option, bool is_async);
// DeleteMultiSlotVariable when variables, else DeleteMultiSlotData.
int32_t ps4_np_tus_delete_multi_slot(int32_t req_id, const NpTusTarget *target, const int32_t *slot_ids,
                                     int32_t array_len, bool variables, const void *option, bool is_async);
// author: const OrbisNpId * for NP_TUS_OUT_PLAIN, else const OrbisNpAccountId *.
int32_t ps4_np_tus_add_and_get_variable(int32_t req_id, const NpTusTarget *target, int32_t slot_id,
                                        int64_t in_variable, const void *author, const uint64_t *date,
                                        void *out_variable, uint64_t out_variable_size, NpTusOutKind out,
                                        const void *option, bool is_async);
int32_t ps4_np_tus_try_and_set_variable(int32_t req_id, const NpTusTarget *target, int32_t slot_id, int32_t ope_type,
                                        int64_t variable, const int64_t *compare_value, const void *author,
                                        const uint64_t *date, void *result_variable, uint64_t result_variable_size,
                                        NpTusOutKind out, const void *option, bool is_async);
// data_guest: the guest address of data (stored in the status's data field).
int32_t ps4_np_tus_get_data(int32_t req_id, const NpTusTarget *target, int32_t slot_id, void *status,
                            uint64_t status_size, void *data, uint64_t data_guest, uint64_t recv_size,
                            NpTusOutKind out, const void *option, bool is_async);
// out selects the author type (NP_TUS_OUT_PLAIN: OrbisNpId, NP_TUS_OUT_A: account id).
int32_t ps4_np_tus_set_data(int32_t req_id, const NpTusTarget *target, int32_t slot_id, uint64_t total_size,
                            uint64_t send_size, const void *data, const NpTusDataInfo *info, uint64_t info_size,
                            const void *author, const uint64_t *date, NpTusOutKind out, const void *option,
                            bool is_async);
int32_t ps4_np_tus_get_multi_user_variable(int32_t req_id, const NpTusTargets *targets, int32_t slot_id,
                                           void *variables, uint64_t variables_size, int32_t array_len,
                                           NpTusOutKind out, const void *option, bool is_async);
int32_t ps4_np_tus_get_multi_user_data_status(int32_t req_id, const NpTusTargets *targets, int32_t slot_id,
                                              void *statuses, uint64_t statuses_size, int32_t array_len,
                                              NpTusOutKind out, const void *option, bool is_async);
// option: NULL, or the guest option (for NP_TUS_OUT_PLAIN any option is an invalid argument).
int32_t ps4_np_tus_get_friends_variable(int32_t req_id, int32_t slot_id, int32_t include_self, int32_t sort_type,
                                        void *variables, uint64_t variables_size, int32_t array_len,
                                        NpTusOutKind out, const NpTusFriendsOpt *option, bool is_async);
int32_t ps4_np_tus_get_friends_data_status(int32_t req_id, int32_t slot_id, int32_t include_self, int32_t sort_type,
                                           void *statuses, uint64_t statuses_size, int32_t array_len,
                                           NpTusOutKind out, const NpTusFriendsOpt *option, bool is_async);
int32_t ps4_np_tss_get_data(int32_t req_id, int32_t slot_id, NpTssDataStatus *status, uint64_t status_size,
                            void *data, uint64_t recv_size, const NpTssGetDataOpt *option, bool is_async);
int32_t ps4_np_tss_get_small_storage(int32_t req_id, void *data, uint64_t max_size, uint64_t *content_length,
                                     const void *option, bool is_async);
int32_t ps4_np_tss_get_storage_async(int32_t req_id);

#ifdef __cplusplus
}
#endif

#endif
