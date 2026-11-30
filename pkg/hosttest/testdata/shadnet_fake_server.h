// SPDX-License-Identifier: GPL-2.0-or-later

// A local server speaking shadPS4's shadNet wire protocol, for host tests of the NP libraries:
// it answers the NP handler's ServerInfo probe and one login session (Login, GetToken,
// GetServerFeatures, SetClientVersion), then LookupOnlineId, GetAuthorizationCode, score, TUS and
// TSS requests, until the client hangs up. Its score service keeps one board entry: the logged-in
// account's best score with its comment, game info and game data. Its TUS service keeps variables
// and data per owner and slot; its TSS storage is FAKE_TSS_STORAGE. Include it in one test
// program; it needs shadnet_codec.c and shadnet_pb.c.

#ifndef SHADNET_FAKE_SERVER_H
#define SHADNET_FAKE_SERVER_H

#include "shadnet_client.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// TUS storage of one owner: an account id, or a virtual user (account 0).
#define FAKE_TUS_OWNERS 4
#define FAKE_TUS_SLOTS 8
#define FAKE_TUS_NAME 20
#define FAKE_TUS_DATE 777u          // the last-changed date of every TUS entry; TSS lastModified
#define FAKE_TUS_FRIEND_TOTAL 3u    // the registered friends a friends query reports
#define FAKE_TSS_STORAGE "TSS-STORAGE-0123456789"
typedef struct {
    bool used;
    uint64_t account;
    char vuser[FAKE_TUS_NAME];
    bool var_set[FAKE_TUS_SLOTS];
    int64_t var[FAKE_TUS_SLOTS];
    bool data_set[FAKE_TUS_SLOTS];
    uint8_t data[FAKE_TUS_SLOTS][32];
    uint32_t data_len[FAKE_TUS_SLOTS];
    uint8_t info[FAKE_TUS_SLOTS][16];
    uint32_t info_len[FAKE_TUS_SLOTS];
} FakeTusOwner;

typedef struct FakeShadNet {
    int listen_fd;
    uint16_t port;
    uint64_t account_id;     // LoginReply user_id
    const char *lookup_npid; // the only online id LookupOnlineId finds
    uint64_t lookup_account;
    // GetAuthorizationCode: replies with auth_code, or auth_error (an ErrorType) when set.
    const char *auth_code;
    uint8_t auth_error;
    // While set, the server holds its next GetAuthorizationCode, score or TUS reply back.
    volatile bool hold_replies;
    pthread_t thread;
    volatile bool stopping;
    // Filled by the server.
    char login_npid[32];
    char auth_client_id[160]; // of the last GetAuthorizationCode request
    char auth_scope[64];
    // Score service.
    char score_comm_id[13]; // of the last score or TUS request
    bool has_score;
    int64_t best_score;
    int32_t score_pc_id;
    char score_comment[64];
    uint8_t score_info[200];
    size_t score_info_len;
    uint8_t game_data[256];
    size_t game_data_len;
    // TUS and TSS service, and what the last requests asked for.
    FakeTusOwner tus[FAKE_TUS_OWNERS];
    int tus_requests;
    char tus_owner_np_id[FAKE_TUS_NAME];
    char tus_vuser[FAKE_TUS_NAME];
    int64_t tus_owner_account;
    bool tus_author_check;
    int64_t tus_author;
    char tus_author_np_id[FAKE_TUS_NAME];
    bool tus_date_check;
    uint64_t tus_date;
    int32_t tus_ope_type;
    bool tus_has_compare;
    int64_t tus_compare;
    uint32_t tus_users;
    bool tus_include_self;
    uint32_t tus_max;
    int32_t tus_sort;
    uint32_t tus_start_offset;
    int32_t tss_slot;
    bool tss_has_offset;
    uint64_t tss_offset;
    int sessions; // login sessions served
    int failures;
} FakeShadNet;

static void fake_put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static bool fake_read(int fd, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        const ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void fake_send(int fd, uint8_t type, uint16_t cmd, uint64_t id, const uint8_t *payload, size_t len) {
    uint8_t hdr[SHADNET_HEADER_SIZE];
    hdr[0] = type;
    hdr[1] = (uint8_t)cmd;
    hdr[2] = (uint8_t)(cmd >> 8);
    fake_put32(hdr + 3, (uint32_t)(SHADNET_HEADER_SIZE + len));
    for (int i = 0; i < 8; i++) hdr[7 + i] = (uint8_t)(id >> (8 * i));
    send(fd, hdr, sizeof(hdr), 0);
    if (len) send(fd, payload, len, 0);
}

static void fake_reply(int fd, uint16_t cmd, uint64_t id, uint8_t err, const ShadPbMessageDesc *desc, const void *msg) {
    uint8_t buf[2048];
    buf[0] = err;
    size_t len = 1;
    if (desc) {
        const size_t n = shadpb_encode(desc, msg, buf + 5);
        fake_put32(buf + 1, (uint32_t)n);
        len += 4 + n;
    }
    fake_send(fd, SHADNET_PACKET_REPLY, cmd, id, buf, len);
}

// Reads one request; payload gets its body (at most cap bytes).
static bool fake_request(int fd, uint16_t *cmd, uint64_t *id, uint8_t *payload, size_t cap, size_t *len) {
    uint8_t hdr[SHADNET_HEADER_SIZE];
    if (!fake_read(fd, hdr, sizeof(hdr))) return false;
    *cmd = (uint16_t)(hdr[1] | (hdr[2] << 8));
    *id = 0;
    for (int i = 0; i < 8; i++) *id |= (uint64_t)hdr[7 + i] << (8 * i);
    const uint32_t total = (uint32_t)hdr[3] | ((uint32_t)hdr[4] << 8) | ((uint32_t)hdr[5] << 16) | ((uint32_t)hdr[6] << 24);
    if (total < SHADNET_HEADER_SIZE || total - SHADNET_HEADER_SIZE > cap) return false;
    *len = total - SHADNET_HEADER_SIZE;
    return fake_read(fd, payload, *len);
}

static bool fake_decode(const uint8_t *payload, size_t len, const ShadPbMessageDesc *desc, void *msg, ShadPbArena *a) {
    if (len < 4) return false;
    const uint32_t n = (uint32_t)payload[0] | ((uint32_t)payload[1] << 8) | ((uint32_t)payload[2] << 16) |
                       ((uint32_t)payload[3] << 24);
    return len == 4 + (size_t)n && shadpb_decode(desc, payload + 4, n, msg, a);
}

static void fake_reply_raw(int fd, uint16_t cmd, uint64_t id, uint8_t err, const uint8_t *body, size_t len) {
    uint8_t buf[512];
    buf[0] = err;
    memcpy(buf + 1, body, len);
    fake_send(fd, SHADNET_PACKET_REPLY, cmd, id, buf, 1 + len);
}

// A score request: the 12-byte communication id (recorded), then a u32-prefixed message;
// *tail gets what follows it.
static bool fake_score_decode(FakeShadNet *s, const uint8_t *payload, size_t len, const ShadPbMessageDesc *desc,
                              void *msg, ShadPbArena *a, const uint8_t **tail, size_t *tail_len) {
    if (len < 16) return false;
    memcpy(s->score_comm_id, payload, 12);
    s->score_comm_id[12] = '\0';
    const uint32_t n = (uint32_t)payload[12] | ((uint32_t)payload[13] << 8) | ((uint32_t)payload[14] << 16) |
                       ((uint32_t)payload[15] << 24);
    if (16 + (size_t)n > len || !shadpb_decode(desc, payload + 16, n, msg, a)) return false;
    if (tail) {
        *tail = payload + 16 + n;
        *tail_len = len - 16 - n;
    }
    return true;
}

// The board's entry for a GetScoreResponse slot, or an empty one when entry is false.
static ShadPb_ScoreRankData fake_rank(const FakeShadNet *s, bool entry) {
    ShadPb_ScoreRankData r = {0};
    if (entry) {
        r.npId = shadpb_str(s->login_npid);
        r.pcId = s->score_pc_id;
        r.rank = 1;
        r.score = s->best_score;
        r.hasGameData = s->game_data_len > 0;
        r.recordDate = 1234;
        r.accountId = (int64_t)s->account_id;
    }
    return r;
}

// Answers a ranking with slots[i] (true: the board's entry) for each requested slot.
static void fake_ranking_reply(FakeShadNet *s, int fd, uint16_t cmd, uint64_t id, const bool *slots, uint32_t n,
                               bool with_comment, bool with_info) {
    ShadPb_ScoreRankData ranks[8];
    ShadPbBytes comments[8];
    ShadPb_ScoreInfo infos[8];
    ShadPb_GetScoreResponse resp = {.rankArray = ranks, .rankArray_count = n, .lastSortDate = 5678, .totalRecord = 1};
    for (uint32_t i = 0; i < n; i++) {
        ranks[i] = fake_rank(s, slots[i]);
        comments[i] = slots[i] ? shadpb_str(s->score_comment) : shadpb_str("");
        infos[i].data = slots[i] ? shadpb_bytes(s->score_info, s->score_info_len) : shadpb_bytes(NULL, 0);
    }
    if (with_comment) {
        resp.commentArray = comments;
        resp.commentArray_count = n;
    }
    if (with_info) {
        resp.infoArray = infos;
        resp.infoArray_count = n;
    }
    fake_reply(fd, cmd, id, 0, &shadpb_GetScoreResponse_desc, &resp);
}

// Score commands; false when the request is malformed.
static bool fake_score_request(FakeShadNet *s, int fd, uint16_t cmd, uint64_t id, const uint8_t *payload, size_t len,
                               ShadPbArena *a) {
    const uint8_t *tail;
    size_t tail_len;
    while (s->hold_replies) usleep(1000);
    switch (cmd) {
    case SHADNET_CMD_GET_BOARD_INFOS: {
        if (len != 16) return false;
        memcpy(s->score_comm_id, payload, 12);
        s->score_comm_id[12] = '\0';
        const uint32_t board = (uint32_t)payload[12] | ((uint32_t)payload[13] << 8);
        if (board == 99) {
            fake_reply(fd, cmd, id, SHADNET_ERR_NOT_FOUND, NULL, NULL);
        } else {
            ShadPb_BoardInfo bi = {.rankLimit = 100, .updateMode = 1, .sortMode = 0, .uploadNumLimit = 10,
                                   .uploadSizeLimit = 1024};
            fake_reply(fd, cmd, id, 0, &shadpb_BoardInfo_desc, &bi);
        }
        return true;
    }
    case SHADNET_CMD_RECORD_SCORE: {
        ShadPb_RecordScoreRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_RecordScoreRequest_desc, &r, a, NULL, NULL)) return false;
        if (s->has_score && r.score <= s->best_score) {
            fake_reply(fd, cmd, id, SHADNET_ERR_SCORE_NOT_BEST, NULL, NULL);
            return true;
        }
        s->has_score = true;
        s->best_score = r.score;
        s->score_pc_id = r.pcId;
        snprintf(s->score_comment, sizeof(s->score_comment), "%.*s", (int)r.comment.len, (const char *)r.comment.data);
        s->score_info_len = r.data.len < sizeof(s->score_info) ? r.data.len : sizeof(s->score_info);
        memcpy(s->score_info, r.data.data, s->score_info_len);
        const uint8_t rank[4] = {1, 0, 0, 0};
        fake_reply_raw(fd, cmd, id, 0, rank, sizeof(rank));
        return true;
    }
    case SHADNET_CMD_RECORD_SCORE_DATA: {
        ShadPb_RecordScoreGameDataRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_RecordScoreGameDataRequest_desc, &r, a, &tail, &tail_len) ||
            tail_len > sizeof(s->game_data)) {
            return false;
        }
        memcpy(s->game_data, tail, tail_len);
        s->game_data_len = tail_len;
        fake_reply_raw(fd, cmd, id, 0, NULL, 0);
        return true;
    }
    case SHADNET_CMD_GET_SCORE_DATA:
    case SHADNET_CMD_GET_SCORE_GAME_DATA_BY_ACC_ID: {
        bool mine;
        if (cmd == SHADNET_CMD_GET_SCORE_DATA) {
            ShadPb_GetScoreGameDataRequest r;
            if (!fake_score_decode(s, payload, len, &shadpb_GetScoreGameDataRequest_desc, &r, a, NULL, NULL)) return false;
            mine = r.npId.len == strlen(s->login_npid) && memcmp(r.npId.data, s->login_npid, r.npId.len) == 0;
        } else {
            ShadPb_GetScoreGameDataByAccountIdRequest r;
            if (!fake_score_decode(s, payload, len, &shadpb_GetScoreGameDataByAccountIdRequest_desc, &r, a, NULL, NULL)) {
                return false;
            }
            mine = (uint64_t)r.accountId == s->account_id;
        }
        if (!mine || s->game_data_len == 0) {
            fake_reply(fd, cmd, id, SHADNET_ERR_NOT_FOUND, NULL, NULL);
        } else {
            uint8_t body[4 + sizeof(s->game_data)];
            fake_put32(body, (uint32_t)s->game_data_len);
            memcpy(body + 4, s->game_data, s->game_data_len);
            fake_reply_raw(fd, cmd, id, 0, body, 4 + s->game_data_len);
        }
        return true;
    }
    case SHADNET_CMD_GET_SCORE_RANGE: {
        ShadPb_GetScoreRangeRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_GetScoreRangeRequest_desc, &r, a, NULL, NULL)) return false;
        const bool slot = s->has_score && r.startRank == 1;
        fake_ranking_reply(s, fd, cmd, id, &slot, slot ? 1 : 0, r.withComment, r.withGameInfo);
        return true;
    }
    case SHADNET_CMD_GET_SCORE_FRIENDS: {
        ShadPb_GetScoreFriendsRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_GetScoreFriendsRequest_desc, &r, a, NULL, NULL)) return false;
        const bool slot = s->has_score && r.includeSelf;
        fake_ranking_reply(s, fd, cmd, id, &slot, slot ? 1 : 0, r.withComment, r.withGameInfo);
        return true;
    }
    case SHADNET_CMD_GET_SCORE_NPID: {
        ShadPb_GetScoreNpIdRequest r;
        bool slots[8];
        if (!fake_score_decode(s, payload, len, &shadpb_GetScoreNpIdRequest_desc, &r, a, NULL, NULL) ||
            r.npids_count > 8) {
            return false;
        }
        for (uint32_t i = 0; i < r.npids_count; i++) {
            slots[i] = s->has_score && r.npids[i].npid.len == strlen(s->login_npid) &&
                       memcmp(r.npids[i].npid.data, s->login_npid, r.npids[i].npid.len) == 0;
        }
        fake_ranking_reply(s, fd, cmd, id, slots, r.npids_count, r.withComment, r.withGameInfo);
        return true;
    }
    case SHADNET_CMD_GET_SCORE_ACCOUNT_ID: {
        ShadPb_GetScoreAccountIdRequest r;
        bool slots[8];
        if (!fake_score_decode(s, payload, len, &shadpb_GetScoreAccountIdRequest_desc, &r, a, NULL, NULL) ||
            r.ids_count > 8) {
            return false;
        }
        for (uint32_t i = 0; i < r.ids_count; i++) slots[i] = s->has_score && (uint64_t)r.ids[i].accountId == s->account_id;
        fake_ranking_reply(s, fd, cmd, id, slots, r.ids_count, r.withComment, r.withGameInfo);
        return true;
    }
    default: return true; // not a score command
    }
}

// TUS: the owner a request names (its virtual user, else its account id, else a registered online
// id: the logged-in one or the one LookupOnlineId knows), created on first use; NULL for an unknown online id.
static FakeTusOwner *fake_tus_owner(FakeShadNet *s, ShadPbBytes np_id, ShadPbBytes vuser, int64_t account) {
    uint64_t acc = 0;
    char vu[FAKE_TUS_NAME] = "";
    if (vuser.len) {
        snprintf(vu, sizeof(vu), "%.*s", (int)vuser.len, (const char *)vuser.data);
    } else if (account) {
        acc = (uint64_t)account;
    } else if (s->lookup_npid && np_id.len == strlen(s->lookup_npid) &&
               strncasecmp((const char *)np_id.data, s->lookup_npid, np_id.len) == 0) {
        acc = s->lookup_account;
    } else if (np_id.len && np_id.len == strlen(s->login_npid) &&
               strncasecmp((const char *)np_id.data, s->login_npid, np_id.len) == 0) {
        acc = s->account_id;
    } else {
        return NULL;
    }
    FakeTusOwner *free_slot = NULL;
    for (int i = 0; i < FAKE_TUS_OWNERS; i++) {
        FakeTusOwner *o = &s->tus[i];
        if (o->used && o->account == acc && strcmp(o->vuser, vu) == 0) return o;
        if (!o->used && !free_slot) free_slot = o;
    }
    if (free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->used = true;
        free_slot->account = acc;
        snprintf(free_slot->vuser, sizeof(free_slot->vuser), "%s", vu);
    }
    return free_slot;
}

// Records the owner fields of the last TUS request.
static void fake_tus_note(FakeShadNet *s, ShadPbBytes np_id, ShadPbBytes vuser, int64_t account) {
    snprintf(s->tus_owner_np_id, sizeof(s->tus_owner_np_id), "%.*s", (int)np_id.len, (const char *)np_id.data);
    snprintf(s->tus_vuser, sizeof(s->tus_vuser), "%.*s", (int)vuser.len, (const char *)vuser.data);
    s->tus_owner_account = account;
}

static void fake_tus_note_conditions(FakeShadNet *s, bool author_check, int64_t author, ShadPbBytes author_np_id,
                                     bool date_check, uint64_t date) {
    s->tus_author_check = author_check;
    s->tus_author = author;
    snprintf(s->tus_author_np_id, sizeof(s->tus_author_np_id), "%.*s", (int)author_np_id.len,
             (const char *)author_np_id.data);
    s->tus_date_check = date_check;
    s->tus_date = date;
}

static const char *fake_tus_owner_npid(const FakeShadNet *s, const FakeTusOwner *o) {
    if (o->vuser[0]) return "";
    if (o->account == s->account_id) return s->login_npid;
    return o->account == s->lookup_account && s->lookup_npid ? s->lookup_npid : "";
}

// Slot slot of owner o as a TusVariable whose previous value was old.
static ShadPb_TusVariable fake_tus_var(const FakeShadNet *s, const FakeTusOwner *o, int32_t slot, int64_t old) {
    ShadPb_TusVariable v = {.ownerNpId = shadpb_str(fake_tus_owner_npid(s, o)), .ownerAccountId = (int64_t)o->account,
                            .oldVariable = old};
    if (o->var_set[slot]) {
        v.set = true;
        v.variable = o->var[slot];
        v.lastChangedDate = FAKE_TUS_DATE;
        v.lastChangedAuthorNpId = shadpb_str(s->login_npid);
        v.lastChangedAuthorAccountId = (int64_t)s->account_id;
    }
    return v;
}

static ShadPb_TusDataStatus fake_tus_status(const FakeShadNet *s, const FakeTusOwner *o, int32_t slot) {
    ShadPb_TusDataStatus d = {.ownerNpId = shadpb_str(fake_tus_owner_npid(s, o)), .ownerAccountId = (int64_t)o->account};
    if (o->data_set[slot]) {
        d.set = true;
        d.lastChangedDate = FAKE_TUS_DATE;
        d.lastChangedAuthorNpId = shadpb_str(s->login_npid);
        d.lastChangedAuthorAccountId = (int64_t)s->account_id;
        d.dataSize = o->data_len[slot];
        d.info = shadpb_bytes(o->info[slot], o->info_len[slot]);
    }
    return d;
}

static bool fake_tus_slots_ok(const int32_t *slots, uint32_t n) {
    if (n > FAKE_TUS_SLOTS) return false;
    for (uint32_t i = 0; i < n; i++) {
        if (slots[i] < 0 || slots[i] >= FAKE_TUS_SLOTS) return false;
    }
    return true;
}

static bool fake_tus_cmp(int32_t ope, int64_t a, int64_t b) {
    switch (ope) {
    case 1: return a == b;
    case 2: return a != b;
    case 3: return a > b;
    case 4: return a >= b;
    case 5: return a < b;
    default: return a <= b;
    }
}

// TUS and TSS commands; false when the request is malformed.
static bool fake_tus_request(FakeShadNet *s, int fd, uint16_t cmd, uint64_t id, const uint8_t *payload, size_t len,
                             ShadPbArena *a) {
    while (s->hold_replies) usleep(1000);
    s->tus_requests++;
    FakeTusOwner *o = NULL;
    switch (cmd) {
    case SHADNET_CMD_TUS_SET_MULTI_SLOT_VARIABLE: {
        ShadPb_TusSetMultiSlotVariableRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_TusSetMultiSlotVariableRequest_desc, &r, a, NULL, NULL) ||
            !fake_tus_slots_ok(r.slotIds, r.slotIds_count) || r.values_count != r.slotIds_count) {
            return false;
        }
        fake_tus_note(s, r.ownerNpId, r.virtualUser, r.ownerAccountId);
        if (!(o = fake_tus_owner(s, r.ownerNpId, r.virtualUser, r.ownerAccountId))) break;
        for (uint32_t i = 0; i < r.slotIds_count; i++) {
            o->var_set[r.slotIds[i]] = true;
            o->var[r.slotIds[i]] = r.values[i];
        }
        fake_reply(fd, cmd, id, 0, NULL, NULL);
        return true;
    }
    case SHADNET_CMD_TUS_GET_MULTI_SLOT_VARIABLE: {
        ShadPb_TusGetMultiSlotVariableRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_TusGetMultiSlotVariableRequest_desc, &r, a, NULL, NULL) ||
            !fake_tus_slots_ok(r.slotIds, r.slotIds_count)) {
            return false;
        }
        fake_tus_note(s, r.ownerNpId, r.virtualUser, r.ownerAccountId);
        if (!(o = fake_tus_owner(s, r.ownerNpId, r.virtualUser, r.ownerAccountId))) break;
        ShadPb_TusVariable vars[FAKE_TUS_SLOTS];
        for (uint32_t i = 0; i < r.slotIds_count; i++) vars[i] = fake_tus_var(s, o, r.slotIds[i], 0);
        ShadPb_TusVariableResponse resp = {.variables = vars, .variables_count = r.slotIds_count};
        fake_reply(fd, cmd, id, 0, &shadpb_TusVariableResponse_desc, &resp);
        return true;
    }
    case SHADNET_CMD_TUS_ADD_AND_GET_VARIABLE:
    case SHADNET_CMD_TUS_TRY_AND_SET_VARIABLE: {
        ShadPbBytes np_id, vuser, author_np_id;
        int64_t account, author;
        int32_t slot;
        bool author_check, date_check;
        uint64_t date;
        ShadPb_TusAddAndGetVariableRequest add;
        ShadPb_TusTryAndSetVariableRequest try_set;
        if (cmd == SHADNET_CMD_TUS_ADD_AND_GET_VARIABLE) {
            if (!fake_score_decode(s, payload, len, &shadpb_TusAddAndGetVariableRequest_desc, &add, a, NULL, NULL)) {
                return false;
            }
            np_id = add.ownerNpId, vuser = add.virtualUser, account = add.ownerAccountId, slot = add.slotId;
            author_check = add.hasAuthorCheck, author = add.isLastChangedAuthor, author_np_id = add.isLastChangedAuthorNpId;
            date_check = add.hasDateCheck, date = add.isLastChangedDate;
        } else {
            if (!fake_score_decode(s, payload, len, &shadpb_TusTryAndSetVariableRequest_desc, &try_set, a, NULL, NULL)) {
                return false;
            }
            np_id = try_set.ownerNpId, vuser = try_set.virtualUser, account = try_set.ownerAccountId;
            slot = try_set.slotId, author_check = try_set.hasAuthorCheck, author = try_set.isLastChangedAuthor;
            author_np_id = try_set.isLastChangedAuthorNpId, date_check = try_set.hasDateCheck;
            date = try_set.isLastChangedDate;
            s->tus_ope_type = try_set.opeType;
            s->tus_has_compare = try_set.hasCompare;
            s->tus_compare = try_set.compareValue;
        }
        if (slot < 0 || slot >= FAKE_TUS_SLOTS) return false;
        fake_tus_note(s, np_id, vuser, account);
        fake_tus_note_conditions(s, author_check, author, author_np_id, date_check, date);
        if (!(o = fake_tus_owner(s, np_id, vuser, account))) break;
        if (date_check && date != FAKE_TUS_DATE) {
            fake_reply(fd, cmd, id, SHADNET_ERR_COND_FAIL, NULL, NULL);
            return true;
        }
        const int64_t old = o->var_set[slot] ? o->var[slot] : 0;
        if (cmd == SHADNET_CMD_TUS_ADD_AND_GET_VARIABLE) {
            o->var[slot] = old + add.inValue;
            o->var_set[slot] = true;
        } else if (fake_tus_cmp(try_set.opeType, old, try_set.compareValue)) {
            o->var[slot] = try_set.value;
            o->var_set[slot] = true;
        }
        ShadPb_TusVariable v = fake_tus_var(s, o, slot, old);
        ShadPb_TusVariableResponse resp = {.variables = &v, .variables_count = 1};
        fake_reply(fd, cmd, id, 0, &shadpb_TusVariableResponse_desc, &resp);
        return true;
    }
    case SHADNET_CMD_TUS_DELETE_MULTI_SLOT_VARIABLE:
    case SHADNET_CMD_TUS_DELETE_MULTI_SLOT_DATA: {
        ShadPb_TusDeleteMultiSlotVariableRequest var;
        ShadPb_TusDeleteMultiSlotDataRequest data;
        const int32_t *slots;
        uint32_t n;
        if (cmd == SHADNET_CMD_TUS_DELETE_MULTI_SLOT_VARIABLE) {
            if (!fake_score_decode(s, payload, len, &shadpb_TusDeleteMultiSlotVariableRequest_desc, &var, a, NULL, NULL)) {
                return false;
            }
            fake_tus_note(s, var.ownerNpId, var.virtualUser, var.ownerAccountId);
            o = fake_tus_owner(s, var.ownerNpId, var.virtualUser, var.ownerAccountId);
            slots = var.slotIds, n = var.slotIds_count;
        } else {
            if (!fake_score_decode(s, payload, len, &shadpb_TusDeleteMultiSlotDataRequest_desc, &data, a, NULL, NULL)) {
                return false;
            }
            fake_tus_note(s, data.ownerNpId, data.virtualUser, data.ownerAccountId);
            o = fake_tus_owner(s, data.ownerNpId, data.virtualUser, data.ownerAccountId);
            slots = data.slotIds, n = data.slotIds_count;
        }
        if (!fake_tus_slots_ok(slots, n)) return false;
        if (!o) break;
        for (uint32_t i = 0; i < n; i++) {
            if (cmd == SHADNET_CMD_TUS_DELETE_MULTI_SLOT_VARIABLE) {
                o->var_set[slots[i]] = false;
            } else {
                o->data_set[slots[i]] = false;
            }
        }
        fake_reply(fd, cmd, id, 0, NULL, NULL);
        return true;
    }
    case SHADNET_CMD_TUS_SET_DATA: {
        ShadPb_TusSetDataRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_TusSetDataRequest_desc, &r, a, NULL, NULL) || r.slotId < 0 ||
            r.slotId >= FAKE_TUS_SLOTS || r.data.len > sizeof(o->data[0]) || r.info.len > sizeof(o->info[0])) {
            return false;
        }
        fake_tus_note(s, r.ownerNpId, r.virtualUser, r.ownerAccountId);
        fake_tus_note_conditions(s, r.hasAuthorCheck, r.isLastChangedAuthor, r.isLastChangedAuthorNpId, r.hasDateCheck,
                                 r.isLastChangedDate);
        if (!(o = fake_tus_owner(s, r.ownerNpId, r.virtualUser, r.ownerAccountId))) break;
        o->data_set[r.slotId] = true;
        memcpy(o->data[r.slotId], r.data.data, r.data.len);
        o->data_len[r.slotId] = r.data.len;
        memcpy(o->info[r.slotId], r.info.data, r.info.len);
        o->info_len[r.slotId] = r.info.len;
        fake_reply(fd, cmd, id, 0, NULL, NULL);
        return true;
    }
    case SHADNET_CMD_TUS_GET_DATA: {
        ShadPb_TusGetDataRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_TusGetDataRequest_desc, &r, a, NULL, NULL) || r.slotId < 0 ||
            r.slotId >= FAKE_TUS_SLOTS) {
            return false;
        }
        fake_tus_note(s, r.ownerNpId, r.virtualUser, r.ownerAccountId);
        if (!(o = fake_tus_owner(s, r.ownerNpId, r.virtualUser, r.ownerAccountId))) break;
        ShadPb_TusDataStatus st = fake_tus_status(s, o, r.slotId);
        ShadPb_TusGetDataResponse resp = {.status = &st};
        if (o->data_set[r.slotId]) resp.data = shadpb_bytes(o->data[r.slotId], o->data_len[r.slotId]);
        fake_reply(fd, cmd, id, 0, &shadpb_TusGetDataResponse_desc, &resp);
        return true;
    }
    case SHADNET_CMD_TUS_GET_MULTI_SLOT_DATA_STATUS: {
        ShadPb_TusGetMultiSlotDataStatusRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_TusGetMultiSlotDataStatusRequest_desc, &r, a, NULL, NULL) ||
            !fake_tus_slots_ok(r.slotIds, r.slotIds_count)) {
            return false;
        }
        fake_tus_note(s, r.ownerNpId, r.virtualUser, r.ownerAccountId);
        if (!(o = fake_tus_owner(s, r.ownerNpId, r.virtualUser, r.ownerAccountId))) break;
        ShadPb_TusDataStatus sts[FAKE_TUS_SLOTS];
        for (uint32_t i = 0; i < r.slotIds_count; i++) sts[i] = fake_tus_status(s, o, r.slotIds[i]);
        ShadPb_TusDataStatusResponse resp = {.statuses = sts, .statuses_count = r.slotIds_count};
        fake_reply(fd, cmd, id, 0, &shadpb_TusDataStatusResponse_desc, &resp);
        return true;
    }
    case SHADNET_CMD_TUS_GET_MULTI_USER_VARIABLE:
    case SHADNET_CMD_TUS_GET_MULTI_USER_DATA_STATUS: {
        ShadPb_TusGetMultiUserVariableRequest var;
        ShadPb_TusGetMultiUserDataStatusRequest data;
        const ShadPbBytes *np_ids, *vusers;
        const int64_t *accounts;
        uint32_t n_np, n_vu, n_acc;
        int32_t slot;
        if (cmd == SHADNET_CMD_TUS_GET_MULTI_USER_VARIABLE) {
            if (!fake_score_decode(s, payload, len, &shadpb_TusGetMultiUserVariableRequest_desc, &var, a, NULL, NULL)) {
                return false;
            }
            np_ids = var.ownerNpIds, vusers = var.virtualUsers, accounts = var.ownerAccountIds, slot = var.slotId;
            n_np = var.ownerNpIds_count, n_vu = var.virtualUsers_count, n_acc = var.ownerAccountIds_count;
        } else {
            if (!fake_score_decode(s, payload, len, &shadpb_TusGetMultiUserDataStatusRequest_desc, &data, a, NULL,
                                   NULL)) {
                return false;
            }
            np_ids = data.ownerNpIds, vusers = data.virtualUsers, accounts = data.ownerAccountIds, slot = data.slotId;
            n_np = data.ownerNpIds_count, n_vu = data.virtualUsers_count, n_acc = data.ownerAccountIds_count;
        }
        const uint32_t n = n_np + n_vu + n_acc;
        if (slot < 0 || slot >= FAKE_TUS_SLOTS || n > FAKE_TUS_OWNERS || (n_np && n_vu) || (n_np && n_acc) ||
            (n_vu && n_acc)) {
            return false;
        }
        s->tus_users = n;
        ShadPb_TusVariable vars[FAKE_TUS_OWNERS];
        ShadPb_TusDataStatus sts[FAKE_TUS_OWNERS];
        for (uint32_t i = 0; i < n; i++) {
            const ShadPbBytes none = {NULL, 0};
            o = fake_tus_owner(s, n_np ? np_ids[i] : none, n_vu ? vusers[i] : none, n_acc ? accounts[i] : 0);
            if (!o) break;
            vars[i] = fake_tus_var(s, o, slot, 0);
            sts[i] = fake_tus_status(s, o, slot);
        }
        if (!o && n) break;
        if (cmd == SHADNET_CMD_TUS_GET_MULTI_USER_VARIABLE) {
            ShadPb_TusVariableResponse resp = {.variables = vars, .variables_count = n};
            fake_reply(fd, cmd, id, 0, &shadpb_TusVariableResponse_desc, &resp);
        } else {
            ShadPb_TusDataStatusResponse resp = {.statuses = sts, .statuses_count = n};
            fake_reply(fd, cmd, id, 0, &shadpb_TusDataStatusResponse_desc, &resp);
        }
        return true;
    }
    case SHADNET_CMD_TUS_GET_FRIENDS_VARIABLE:
    case SHADNET_CMD_TUS_GET_FRIENDS_DATA_STATUS: {
        // The account has no friends with data: only its own entry, when includeSelf; the total
        // reports FAKE_TUS_FRIEND_TOTAL registered friends.
        ShadPb_TusGetFriendsVariableRequest r;
        const ShadPbMessageDesc *desc = cmd == SHADNET_CMD_TUS_GET_FRIENDS_VARIABLE
                                            ? &shadpb_TusGetFriendsVariableRequest_desc
                                            : &shadpb_TusGetFriendsDataStatusRequest_desc;
        if (!fake_score_decode(s, payload, len, desc, &r, a, NULL, NULL) || r.slotId < 0 || r.slotId >= FAKE_TUS_SLOTS) {
            return false;
        }
        s->tus_include_self = r.includeSelf;
        s->tus_max = r.max;
        s->tus_sort = r.sortType;
        s->tus_start_offset = r.startOffset;
        const ShadPbBytes none = {NULL, 0};
        o = fake_tus_owner(s, none, none, (int64_t)s->account_id);
        const uint32_t n = r.includeSelf ? 1 : 0;
        if (cmd == SHADNET_CMD_TUS_GET_FRIENDS_VARIABLE) {
            ShadPb_TusVariable v = fake_tus_var(s, o, r.slotId, 0);
            ShadPb_TusVariableResponse resp = {.variables = &v, .variables_count = n, .total = FAKE_TUS_FRIEND_TOTAL};
            fake_reply(fd, cmd, id, 0, &shadpb_TusVariableResponse_desc, &resp);
        } else {
            ShadPb_TusDataStatus st = fake_tus_status(s, o, r.slotId);
            ShadPb_TusDataStatusResponse resp = {.statuses = &st, .statuses_count = n, .total = FAKE_TUS_FRIEND_TOTAL};
            fake_reply(fd, cmd, id, 0, &shadpb_TusDataStatusResponse_desc, &resp);
        }
        return true;
    }
    case SHADNET_CMD_TSS_GET_DATA: {
        // The title's storage is FAKE_TSS_STORAGE; a request with an offset gets the rest of it
        // (PARTIAL), one without all of it (OK).
        ShadPb_TssGetDataRequest r;
        if (!fake_score_decode(s, payload, len, &shadpb_TssGetDataRequest_desc, &r, a, NULL, NULL)) return false;
        s->tss_slot = r.slotId;
        s->tss_has_offset = r.hasOffset;
        s->tss_offset = r.offset;
        const size_t total = strlen(FAKE_TSS_STORAGE);
        const size_t from = r.hasOffset && r.offset < total ? (size_t)r.offset : (r.hasOffset ? total : 0);
        ShadPb_TssGetDataResponse resp = {.statusCodeType = r.hasOffset ? 1 : 0,
                                          .lastModified = FAKE_TUS_DATE,
                                          .contentLength = total,
                                          .data = shadpb_bytes(&FAKE_TSS_STORAGE[from], total - from)};
        fake_reply(fd, cmd, id, 0, &shadpb_TssGetDataResponse_desc, &resp);
        return true;
    }
    default: return true; // not a TUS command
    }
    fake_reply(fd, cmd, id, SHADNET_ERR_NOT_FOUND, NULL, NULL); // an unknown owner
    return true;
}

static void fake_session(FakeShadNet *s, int fd) {
    uint8_t payload[1024];
    size_t len;
    uint16_t cmd;
    uint64_t id;
    ShadPbArena arena = {0};
    // The probe hangs up after the ServerInfo packet: no request arrives.
    if (!fake_request(fd, &cmd, &id, payload, sizeof(payload), &len)) return;
    ShadPb_LoginRequest login;
    if (cmd != SHADNET_CMD_LOGIN || !fake_decode(payload, len, &shadpb_LoginRequest_desc, &login, &arena)) {
        s->failures++;
        return;
    }
    const size_t n = login.npid.len < sizeof(s->login_npid) - 1 ? login.npid.len : sizeof(s->login_npid) - 1;
    memcpy(s->login_npid, login.npid.data, n);
    s->login_npid[n] = '\0';
    ShadPb_LoginReply reply = {.user_id = s->account_id, .avatar_url = shadpb_str("http://avatar")};
    fake_reply(fd, SHADNET_CMD_LOGIN, id, 0, &shadpb_LoginReply_desc, &reply);
    s->sessions++;
    while (fake_request(fd, &cmd, &id, payload, sizeof(payload), &len)) {
        if (cmd == SHADNET_CMD_GET_TOKEN) {
            ShadPb_GetTokenReply token = {.token = shadpb_str("token")};
            fake_reply(fd, cmd, id, 0, &shadpb_GetTokenReply_desc, &token);
        } else if (cmd == SHADNET_CMD_GET_SERVER_FEATURES) {
            ShadPb_ServerFeaturesReply features = {0};
            fake_reply(fd, cmd, id, 0, &shadpb_ServerFeaturesReply_desc, &features);
        } else if (cmd == SHADNET_CMD_LOOKUP_ONLINE_ID) {
            ShadPb_LookupOnlineIdRequest req;
            if (!fake_decode(payload, len, &shadpb_LookupOnlineIdRequest_desc, &req, &arena)) {
                fake_reply(fd, cmd, id, SHADNET_ERR_MALFORMED, NULL, NULL);
            } else if (s->lookup_npid && req.npid.len == strlen(s->lookup_npid) &&
                       strncasecmp((const char *)req.npid.data, s->lookup_npid, req.npid.len) == 0) {
                ShadPb_LookupOnlineIdReply r = {.account_id = s->lookup_account, .npid = shadpb_str(s->lookup_npid)};
                fake_reply(fd, cmd, id, 0, &shadpb_LookupOnlineIdReply_desc, &r);
            } else {
                fake_reply(fd, cmd, id, SHADNET_ERR_NOT_FOUND, NULL, NULL);
            }
        } else if (cmd == SHADNET_CMD_GET_AUTHORIZATION_CODE) {
            ShadPb_GetAuthorizationCodeRequest req;
            if (!fake_decode(payload, len, &shadpb_GetAuthorizationCodeRequest_desc, &req, &arena)) {
                s->failures++;
                continue;
            }
            snprintf(s->auth_client_id, sizeof(s->auth_client_id), "%.*s", (int)req.client_id.len,
                     (const char *)req.client_id.data);
            snprintf(s->auth_scope, sizeof(s->auth_scope), "%.*s", (int)req.scope.len, (const char *)req.scope.data);
            while (s->hold_replies) usleep(1000);
            if (s->auth_error) {
                fake_reply(fd, cmd, id, s->auth_error, NULL, NULL);
            } else {
                ShadPb_GetAuthorizationCodeReply r = {.code = shadpb_str(s->auth_code), .expires_in = 300};
                fake_reply(fd, cmd, id, 0, &shadpb_GetAuthorizationCodeReply_desc, &r);
            }
        } else if (cmd >= SHADNET_CMD_GET_BOARD_INFOS && cmd <= SHADNET_CMD_GET_SCORE_GAME_DATA_BY_ACC_ID) {
            if (!fake_score_request(s, fd, cmd, id, payload, len, &arena)) s->failures++;
        } else if (cmd >= SHADNET_CMD_TUS_SET_DATA && cmd <= SHADNET_CMD_TSS_GET_DATA) {
            if (!fake_tus_request(s, fd, cmd, id, payload, len, &arena)) s->failures++;
        }
        // SetClientVersion and other requests get no reply.
    }
    shadpb_arena_free(&arena);
}

static void *fake_main(void *arg) {
    FakeShadNet *s = arg;
    for (;;) {
        const int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) return NULL;
        // The client may hang up between the two sends of a reply.
        const int nosigpipe = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
        if (s->stopping) {
            close(fd);
            return NULL;
        }
        uint8_t ver[4];
        fake_put32(ver, SHADNET_PROTOCOL_VERSION);
        fake_send(fd, SHADNET_PACKET_SERVER_INFO, 0, 0, ver, sizeof(ver));
        fake_session(s, fd);
        close(fd);
    }
}

static int fake_shadnet_start(FakeShadNet *s) {
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0) return 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(s->listen_fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s->listen_fd, 4) != 0) return 1;
    socklen_t len = sizeof(a);
    getsockname(s->listen_fd, (struct sockaddr *)&a, &len);
    s->port = ntohs(a.sin_port);
    return pthread_create(&s->thread, NULL, fake_main, s) != 0;
}

// Call once the clients hung up: wakes the accept loop with a connection of its own.
static void fake_shadnet_stop(FakeShadNet *s) {
    s->stopping = true;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(s->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd >= 0) connect(fd, (struct sockaddr *)&a, sizeof(a));
    pthread_join(s->thread, NULL);
    if (fd >= 0) close(fd);
    close(s->listen_fd);
}

#endif
