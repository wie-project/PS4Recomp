// SPDX-License-Identifier: GPL-2.0-or-later

// libSceNpWebApi2 after shadPS4 np/np_web_api2 (np_web_api2.cpp, np_web_api2_internal.cpp,
// np_web_api2_context.cpp, np_web_api2_push_event.cpp): library contexts over a libSceHttp2
// context, user contexts with an HTTP/2 template each, WebAPI requests sent to the shadNet
// WebAPI server through libSceHttp2, and push events (handles, filters, callbacks and push
// contexts) that the NP handler queues from shadNet notifications and sceNpCheckCallback
// delivers on the calling guest thread.
//
// Ids, as in shadPS4: a library context is 1..0x7fff, a user context (lib << 16) | n, a
// request (user << 32) | n.

#ifndef PS4_NP_WEB_API2_H
#define PS4_NP_WEB_API2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "recomp_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

// shadPS4 np_error.h
#define ORBIS_NP_WEBAPI2_ERROR_OUT_OF_MEMORY ((int32_t)0x80553401)
#define ORBIS_NP_WEBAPI2_ERROR_INVALID_ARGUMENT ((int32_t)0x80553402)
#define ORBIS_NP_WEBAPI2_ERROR_INVALID_LIB_CONTEXT_ID ((int32_t)0x80553403)
#define ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_NOT_FOUND ((int32_t)0x80553404)
#define ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_NOT_FOUND ((int32_t)0x80553405)
#define ORBIS_NP_WEBAPI2_ERROR_REQUEST_NOT_FOUND ((int32_t)0x80553406)
#define ORBIS_NP_WEBAPI2_ERROR_NOT_SIGNED_IN ((int32_t)0x80553407)
#define ORBIS_NP_WEBAPI2_ERROR_INVALID_CONTENT_PARAMETER ((int32_t)0x80553408)
#define ORBIS_NP_WEBAPI2_ERROR_ABORTED ((int32_t)0x80553409)
#define ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_ALREADY_EXIST ((int32_t)0x8055340a)
#define ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_FILTER_NOT_FOUND ((int32_t)0x8055340b)
#define ORBIS_NP_WEBAPI2_ERROR_PUSH_EVENT_CALLBACK_NOT_FOUND ((int32_t)0x8055340c)
#define ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND ((int32_t)0x8055340d)
#define ORBIS_NP_WEBAPI2_ERROR_PROHIBITED_FUNCTION_CALL ((int32_t)0x80553414)
#define ORBIS_NP_WEBAPI2_ERROR_PARAMETER_TOO_LONG ((int32_t)0x80553416)
#define ORBIS_NP_WEBAPI2_ERROR_LIB_CONTEXT_MAX ((int32_t)0x80553418)
#define ORBIS_NP_WEBAPI2_ERROR_USER_CONTEXT_MAX ((int32_t)0x80553419)
#define ORBIS_NP_WEBAPI2_ERROR_AFTER_SEND ((int32_t)0x8055341a)
#define ORBIS_NP_WEBAPI2_ERROR_TIMEOUT ((int32_t)0x8055341b)
#define ORBIS_NP_WEBAPI2_ERROR_PUSH_CONTEXT_NOT_FOUND ((int32_t)0x8055341c)

// Library context types (shadPS4 LibraryContext::LibraryContextType).
#define NP_WEBAPI2_CTX_DEBUG 0
#define NP_WEBAPI2_CTX_NORMAL 1
#define NP_WEBAPI2_CTX_INTERNAL 2
#define NP_WEBAPI2_CTX_PRESENCE 3

// Guest structures (shadPS4 np_web_api2.h); pointers are guest addresses.
typedef struct OrbisNpWebApi2IntInitializeArgs {
    int32_t lib_http_ctx_id;
    int32_t reserved;
    uint64_t pool_size;
    uint64_t name; // const char *
    uint64_t struct_size;
} OrbisNpWebApi2IntInitializeArgs;

typedef struct OrbisNpWebApi2IntInitialize2Args {
    int32_t lib_http_ctx_id;
    int32_t reserved;
    uint64_t pool_size;
    uint64_t name; // const char *
    uint32_t push_config_group;
    int32_t reserved2;
    uint64_t struct_size;
} OrbisNpWebApi2IntInitialize2Args;

typedef struct OrbisNpWebApi2ContentParameter {
    uint64_t content_length;
    uint64_t content_type; // const char *
    uint8_t reserved[16];
} OrbisNpWebApi2ContentParameter;

typedef struct OrbisNpWebApi2MemoryPoolStats {
    uint64_t pool_size;
    uint64_t max_inuse_size;
    uint64_t current_inuse_size;
    int32_t reserved;
} OrbisNpWebApi2MemoryPoolStats;

typedef struct OrbisNpWebApi2ResponseInformationOption {
    int32_t http_status;
    int32_t reserved;
    uint64_t error_object; // char *
    uint64_t error_object_size;
    uint64_t response_data_size;
} OrbisNpWebApi2ResponseInformationOption;

#define NP_WEBAPI2_DATA_TYPE_SIZE 65
#define NP_WEBAPI2_EXTD_DATA_KEY_SIZE 33

typedef struct OrbisNpWebApi2PushEventFilterParameter {
    char data_type[NP_WEBAPI2_DATA_TYPE_SIZE];
    uint64_t extd_data_key; // OrbisNpWebApi2PushEventExtdDataKey * (char[33] each)
    uint64_t extd_data_key_num;
} OrbisNpWebApi2PushEventFilterParameter;

typedef struct OrbisNpWebApi2PushEventExtdData {
    char extd_data_key[NP_WEBAPI2_EXTD_DATA_KEY_SIZE];
    uint64_t data; // char *
    uint64_t data_len;
} OrbisNpWebApi2PushEventExtdData;

#define NP_WEBAPI2_PUSH_CONTEXT_ID_SIZE 37
typedef struct OrbisNpWebApi2PushEventPushContextId {
    char uuid[NP_WEBAPI2_PUSH_CONTEXT_ID_SIZE];
} OrbisNpWebApi2PushEventPushContextId;

// OrbisNpWebApi2PushEventPushContextCallbackType
#define NP_WEBAPI2_PUSH_CONTEXT_CALLBACK_RECEIVED 0

// A filter parameter with host pointers: the shim copies the guest array (keys points at
// key_num char[33] keys, or is NULL).
typedef struct Ps4NpWebApi2FilterParam {
    char data_type[NP_WEBAPI2_DATA_TYPE_SIZE];
    const char (*keys)[NP_WEBAPI2_EXTD_DATA_KEY_SIZE];
    uint64_t key_num;
} Ps4NpWebApi2FilterParam;

// Host side of the entry points (shadPS4 np_web_api2_internal.h). Pointers are host pointers;
// callbacks and their arguments are guest addresses. ctx is the calling guest context where a
// function reads libSceHttp2 results that live in guest memory.
int32_t ps4_np_web_api2_create_library_context(int32_t http_ctx_id, int32_t type, uint64_t pool_size,
                                               const char *name);
int32_t ps4_np_web_api2_terminate(int32_t lib_ctx_id);
int32_t ps4_np_web_api2_get_memory_pool_stats(int32_t lib_ctx_id, OrbisNpWebApi2MemoryPoolStats *stats);
int32_t ps4_np_web_api2_create_user_context(int32_t lib_ctx_id, int32_t user_id);
int32_t ps4_np_web_api2_delete_user_context(int32_t user_ctx_id);

int32_t ps4_np_web_api2_create_push_event_handle(int32_t lib_ctx_id);
int32_t ps4_np_web_api2_set_handle_timeout(int32_t lib_ctx_id, int32_t handle_id, uint32_t timeout);
int32_t ps4_np_web_api2_abort_push_event_handle(int32_t lib_ctx_id, int32_t handle_id);
int32_t ps4_np_web_api2_delete_push_event_handle(int32_t lib_ctx_id, int32_t handle_id);
int32_t ps4_np_web_api2_create_push_event_filter(int32_t lib_ctx_id, int32_t handle_id, const char *np_service_name,
                                                 uint32_t np_service_label, const Ps4NpWebApi2FilterParam *params,
                                                 uint64_t param_num, bool internal);
int32_t ps4_np_web_api2_delete_push_event_filter(int32_t lib_ctx_id, int32_t filter_id);
int32_t ps4_np_web_api2_register_push_event_callback(int32_t user_ctx_id, int32_t filter_id, uint64_t cb_func,
                                                     uint64_t user_arg);
int32_t ps4_np_web_api2_unregister_push_event_callback(int32_t user_ctx_id, int32_t callback_id);
int32_t ps4_np_web_api2_create_push_context(int32_t user_ctx_id, OrbisNpWebApi2PushEventPushContextId *push_ctx_id);
int32_t ps4_np_web_api2_start_push_context_callback(int32_t user_ctx_id,
                                                    const OrbisNpWebApi2PushEventPushContextId *push_ctx_id);
int32_t ps4_np_web_api2_delete_push_context(int32_t user_ctx_id, const OrbisNpWebApi2PushEventPushContextId *push_ctx_id);
int32_t ps4_np_web_api2_register_push_context_callback(int32_t user_ctx_id, int32_t filter_id, uint64_t cb_func,
                                                       uint64_t user_arg);
int32_t ps4_np_web_api2_unregister_push_context_callback(int32_t user_ctx_id, int32_t callback_id);
// processPushEvents: delivers the queued push events to the matching guest callbacks on ctx's
// thread (registered with NpManager as "npwebapi2_push").
void ps4_np_web_api2_process_push_events(GuestContext *ctx);

int32_t ps4_np_web_api2_create_request(int32_t user_ctx_id, const char *api_group, const char *path, const char *method,
                                       bool has_content, uint64_t content_length, const char *content_type,
                                       bool multipart, int64_t *request_id);
int32_t ps4_np_web_api2_add_http_request_header(int64_t request_id, const char *field_name, const char *field_value);
int32_t ps4_np_web_api2_set_request_timeout(int64_t request_id, uint32_t timeout);
int32_t ps4_np_web_api2_send_request(GuestContext *ctx, int64_t request_id, int32_t part_index, const void *data,
                                     uint64_t data_size, OrbisNpWebApi2ResponseInformationOption *resp_info_option);
int32_t ps4_np_web_api2_get_http_response_header_data(GuestContext *ctx, int64_t request_id, const char *field_name,
                                                      char *value, uint64_t value_size, uint64_t *value_size_out);
int32_t ps4_np_web_api2_read_data(int64_t request_id, void *data, uint64_t size);
int32_t ps4_np_web_api2_abort_request(int64_t request_id);
int32_t ps4_np_web_api2_delete_request(int64_t request_id);
void ps4_np_web_api2_check_timeout(void);

#ifdef __cplusplus
}
#endif

#endif // PS4_NP_WEB_API2_H
