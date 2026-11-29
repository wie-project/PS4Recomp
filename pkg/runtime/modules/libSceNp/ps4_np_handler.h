// SPDX-License-Identifier: GPL-2.0-or-later

// NP handler, following shadPS4 src/core/libraries/np/np_handler (np_handler.cpp,
// np_handler_friends.cpp): the shadNet session of each logged-in user, which the NP libraries
// ask whether a user is signed in, for the user's NP id, account id and bearer token, and
// through which they send server requests.
//
// Configuration (shadPS4's shadNet settings): the JSON object in <data>/shadnet.json, or in
// the file PS4_SHADNET_CONFIG names, where <data> is PS4RECOMP_DATA_DIR or
// ~/Library/Application Support/PS4Recomp:
//
//   {
//     "enabled": true,                 // shadPS4 shadnet_enabled (default false: offline)
//     "server": "host:port",           // shadnet_server; port 31313 when omitted
//     "npid": "MyOnlineId",            // the account (shadPS4 per-user shadnet_npid)
//     "password": "...",               // shadnet_password
//     "token": "...",                  // shadnet_token, optional
//     "webapi_server": "http://h:p",   // shadnet_webapi_server (default
//                                      // http://srv.shadps4.net:31315)
//     "appear_offline": false,         // shadPS4's Appear-Offline preference
//     "np_country": "us",              // the profile NpManager reports (shadPS4 user
//     "np_language": "en",             // settings np_country, np_language, np_age and
//     "np_age": 13,                    // np_date_of_birth "YYYY-MM-DD"); these defaults
//     "np_date_of_birth": "2000-01-01" // apply when a value is missing or invalid
//   }
//
// The runtime logs in one user (libSceUserService), so the account is that user's. Without an
// enabled configuration with an account, every user stays signed out, as in shadPS4.

#ifndef PS4_NP_HANDLER_H
#define PS4_NP_HANDLER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ps4_np.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ORBIS_NP_COMMUNITY_ERROR_BAD_RESPONSE ((int32_t)0x80550708)
#define ORBIS_NP_COMMUNITY_SERVER_ERROR_NO_SUCH_USER_NPID ((int32_t)0x8055081B)

typedef struct Ps4ShadNetConfig {
    bool enabled;
    char server[256];
    char npid[64];
    char password[256];
    char token[256];
    char webapi_server[256];
    bool appear_offline;
    char np_country[8];
    char np_language[8];
    int32_t np_age;
    char np_date_of_birth[16];
} Ps4ShadNetConfig;

// Reads the configuration file (see above); a missing file leaves shadNet disabled.
void ps4_np_handler_load_config(Ps4ShadNetConfig *out);

// shadPS4 NpHandler::Initialize: reads the configuration (or takes config, for tests), probes
// the server and connects every logged-in user that has an account. Runs once; later calls
// return at once. Blocks until the connections are established or have failed.
void ps4_np_handler_initialize(const Ps4ShadNetConfig *config);
// The runtime's NpHandler::Initialize (shadPS4 runs it when the NP libraries load): the first
// NP library call that needs the handler runs Initialize from the configuration file; every
// caller blocks until it finished. A no-op after an explicit Initialize.
void ps4_np_handler_start(void);
// shadPS4 NpHandler::Shutdown: signs every user out and stops the worker.
void ps4_np_handler_shutdown(void);
// libSceUserService login / logout of a user.
void ps4_np_handler_on_user_logged_in(int32_t user_id);
void ps4_np_handler_on_user_logged_out(int32_t user_id);

// shadPS4 EmulatorSettings.IsShadNetEnabled: configured on and not disabled for this session
// (an unreachable or incompatible server, or a server that rejected this client).
bool ps4_np_handler_enabled(void);
// The configuration Initialize read (all zero before it ran).
const Ps4ShadNetConfig *ps4_np_handler_config(void);
// shadPS4 EmulatorSettings.GetShadNetWebApiServer: the WebAPI base URL (configured or the
// default), NUL-terminated.
const char *ps4_np_handler_webapi_server(void);
void ps4_np_handler_set_appear_offline(bool enable);
bool ps4_np_handler_appear_offline(void);

bool ps4_np_handler_is_signed_in(int32_t user_id);
bool ps4_np_handler_any_signed_in(void);
// The user's NP id (all zero when signed out).
OrbisNpId ps4_np_handler_np_id(int32_t user_id);
OrbisNpAccountId ps4_np_handler_account_id(int32_t user_id);
uint32_t ps4_np_handler_local_ip(int32_t user_id); // network byte order, 0 when signed out
// Copies into out (NUL-terminated); returns the full length (0 when signed out).
size_t ps4_np_handler_avatar_url(int32_t user_id, char *out, size_t out_size);
size_t ps4_np_handler_bearer_token(int32_t user_id, char *out, size_t out_size);
// The signed-in user with this account id / online id, or -1.
int32_t ps4_np_handler_user_by_account_id(uint64_t account_id);
int32_t ps4_np_handler_user_by_online_id(const OrbisNpOnlineId *online_id);
uint32_t ps4_np_handler_num_friends(int32_t user_id);
bool ps4_np_handler_friend_npid(int32_t user_id, uint32_t index, char *out, size_t out_size);

// The user's friend list as the server last reported it (login reply and friend
// notifications). Each name has at most PS4_NP_HANDLER_NPID_CAP - 1 characters.
#define PS4_NP_HANDLER_NPID_CAP 64
typedef struct Ps4NpFriend {
    char npid[PS4_NP_HANDLER_NPID_CAP];
    bool online;
} Ps4NpFriend;
// Copies up to cap friends into out; returns the number of friends. received / sent /
// blocked: the pending requests and blocked users, counted the same way (may be NULL).
uint32_t ps4_np_handler_friend_list(int32_t user_id, Ps4NpFriend *out, uint32_t cap, uint32_t *received,
                                    uint32_t *sent, uint32_t *blocked);

// NP state callbacks (shadPS4 RegisterStateCallback): called with ORBIS_NP_STATE_SIGNED_IN /
// SIGNED_OUT whenever a user's session starts or ends, on the thread that changed it.
typedef void (*Ps4NpStateCallback)(void *user, int32_t user_id, int32_t state);
int32_t ps4_np_handler_register_state_callback(Ps4NpStateCallback cb, void *user);
void ps4_np_handler_unregister_state_callback(int32_t handle);

// A WebAPI push event (shadPS4 NpWebApi::PushEventInput, built by
// NpHandler::OnWebApiPushEvent from a shadNet WebApiPushEvent notification). The strings are
// not NUL-terminated; everything is valid during the sink call only.
typedef struct Ps4NpPushEventKeyValue {
    const char *key;
    size_t key_len;
    const char *value;
    size_t value_len;
} Ps4NpPushEventKeyValue;

typedef struct Ps4NpPushEvent {
    int32_t target_user_id;
    const char *np_service_name; // empty for a basic push
    size_t np_service_name_len;
    OrbisNpServiceLabel np_service_label;
    const char *data_type;
    size_t data_type_len;
    const char *data;
    size_t data_len;
    OrbisNpOnlineId from_online_id;
    bool has_from;
    OrbisNpOnlineId to_online_id;
    bool has_to;
    OrbisNpAccountId from_account_id;
    OrbisNpAccountId to_account_id;
    const Ps4NpPushEventKeyValue *extd_data;
    uint32_t extd_data_count;
} Ps4NpPushEvent;

// A library's NpWebApi*::EnqueuePushEvent: called on the shadNet reader thread for every push
// event, in registration order. Returns false when all PS4_NP_HANDLER_MAX_PUSH_SINKS are taken.
#define PS4_NP_HANDLER_MAX_PUSH_SINKS 4
typedef void (*Ps4NpPushEventSink)(const Ps4NpPushEvent *ev);
bool ps4_np_handler_add_push_event_sink(Ps4NpPushEventSink sink);
// NpHandler::OnWebApiPushEvent after the notification is decoded: completes the addresses and
// hands the event to the sinks (also the entry point of tests).
void ps4_np_handler_dispatch_push_event(const Ps4NpPushEvent *ev);

// shadPS4 NpHandler::ResolveOnlineId: asks the server for an online id's account id and
// canonical spelling. on_result runs once, with ORBIS_OK or an NP error, on the client's
// reader thread or (for an immediate failure) on the caller's.
typedef void (*Ps4NpLookupResult)(void *user, int32_t result, uint64_t account_id, const char *canonical_online_id);
void ps4_np_handler_resolve_online_id(int32_t user_id, const char *online_id, Ps4NpLookupResult on_result,
                                      void *user);

// A library's server request (shadPS4's PendingAuthRequest / PendingScoreRequest and their
// On*Reply handlers). Exactly one of the two functions runs, once:
//   on_reply: the reply arrived, on the client's reader thread; error is the shadNet
//             ErrorType byte and body what follows it (a u32-prefixed protobuf blob);
//   on_fail:  no reply will come, because the user's session ended (shadPS4
//             FailPendingRequests, error ORBIS_NP_ERROR_SIGNED_OUT).
typedef struct Ps4NpReplyHandler {
    void (*on_reply)(void *user, int32_t user_id, uint8_t error, const uint8_t *body, size_t len);
    void (*on_fail)(void *user, int32_t error);
} Ps4NpReplyHandler;

struct ShadPbMessageDesc;
// The user's session: 0 when it is authenticated, ORBIS_NP_ERROR_SIGNED_OUT without one,
// ORBIS_NP_COMMUNITY_ERROR_NO_LOGIN while it is not authenticated.
int32_t ps4_np_handler_session_status(int32_t user_id);
// Sends the request cmd (payload: prefix, then msg encoded with desc and its u32 size) on the
// user's session. Returns 0 when it was sent, after which handler gets the outcome; otherwise
// the session status error, or ORBIS_NP_ERROR_OUT_OF_MEMORY when it could not be queued.
// Neither function of handler runs on failure.
int32_t ps4_np_handler_send_request(int32_t user_id, uint16_t cmd, const void *prefix, size_t prefix_len,
                                    const struct ShadPbMessageDesc *desc, const void *msg,
                                    const Ps4NpReplyHandler *handler, void *user);
// As ps4_np_handler_send_request, with the payload as given.
int32_t ps4_np_handler_send_raw(int32_t user_id, uint16_t cmd, const uint8_t *payload, size_t len,
                                const Ps4NpReplyHandler *handler, void *user);

// shadPS4 NpHandler::GetNpCommId / IsValidNpCommId: the NP communication id the service label
// selects among the title's npbind.dat entries (out of range: the first), 12 bytes. False when
// the title has none or it is blank.
bool ps4_np_handler_np_comm_id(int32_t service_label, char out[12]);

#ifdef __cplusplus
}
#endif

#endif
