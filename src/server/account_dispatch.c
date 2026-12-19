#include "server/account_dispatch.h"

#include "protocol/account.h"
#include "protocol/dispatcher.h"
#include "protocol/friend.h"
#include "protocol/place.h"
#include "protocol/share.h"
#include "service/account.h"
#include "service/friend.h"
#include "service/place.h"
#include "service/session.h"
#include "service/share.h"
#include "transport/tcp.h"

#include <json-c/json.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

static bool place_command(RequestCommand command) {
    return command == COMMAND_PLACE_LIST || command == COMMAND_PLACE_GET ||
           command == COMMAND_PLACE_CREATE || command == COMMAND_PLACE_UPDATE ||
           command == COMMAND_PLACE_DELETE || command == COMMAND_SYNC_PULL;
}

static bool friend_command(RequestCommand command) {
    return command == COMMAND_FRIEND_REQUEST || command == COMMAND_FRIEND_REQUESTS ||
           command == COMMAND_FRIEND_RESPOND || command == COMMAND_FRIEND_REMOVE ||
           command == COMMAND_FRIEND_LIST;
}

static bool share_command(RequestCommand command) {
    return command == COMMAND_SHARE_TAG || command == COMMAND_INBOX_LIST ||
           command == COMMAND_INBOX_ACK || command == COMMAND_SHARE_SAVE;
}

bool handle_server_request(Connection *client, const char *body, size_t body_size,
                            int64_t now, void *context) {
    DispatchRequest request = dispatch_request(body, body_size);
    if (request.command != COMMAND_LOCAL) {
        const PollRoute route = request.command == COMMAND_ME ||
                                place_command(request.command) ||
                                friend_command(request.command) ||
                                share_command(request.command)
                              ? POLL_ROUTE_BUSINESS : POLL_ROUTE_AUTH;
        if (poll_submit_request(context, client, route, body, body_size, now)) {
            dispatch_release(&request);
            return true;
        }
        request.response = dispatch_error(request.id, "SERVER_BUSY", "Server busy");
    }
    size_t size;
    const char *json = json_object_to_json_string_length(request.response,
                                                        JSON_C_TO_STRING_PLAIN, &size);
    const bool queued = request.response != NULL && json != NULL &&
                        connection_queue_frame(client, json, size, now);
    dispatch_release(&request);
    return queued;
}

static const char *command_name(RequestCommand command) {
    static const char *const names[] = {
        [COMMAND_REGISTER] = "AUTH.REGISTER",
        [COMMAND_ME] = "ACCOUNT.ME",
        [COMMAND_LOGIN] = "AUTH.LOGIN",
        [COMMAND_RESUME] = "AUTH.RESUME",
        [COMMAND_LOGOUT] = "AUTH.LOGOUT",
        [COMMAND_PLACE_LIST] = "PLACE.LIST",
        [COMMAND_PLACE_GET] = "PLACE.GET",
        [COMMAND_PLACE_CREATE] = "PLACE.CREATE",
        [COMMAND_PLACE_UPDATE] = "PLACE.UPDATE",
        [COMMAND_PLACE_DELETE] = "PLACE.DELETE",
        [COMMAND_SYNC_PULL] = "SYNC.PULL",
        [COMMAND_FRIEND_REQUEST] = "FRIEND.REQUEST",
        [COMMAND_FRIEND_REQUESTS] = "FRIEND.REQUESTS",
        [COMMAND_FRIEND_RESPOND] = "FRIEND.RESPOND",
        [COMMAND_FRIEND_REMOVE] = "FRIEND.REMOVE",
        [COMMAND_FRIEND_LIST] = "FRIEND.LIST",
        [COMMAND_SHARE_TAG] = "SHARE.TAG",
        [COMMAND_INBOX_LIST] = "INBOX.LIST",
        [COMMAND_INBOX_ACK] = "INBOX.ACK",
        [COMMAND_SHARE_SAVE] = "SHARE.SAVE",
    };
    return names[command];
}

static AccountStatus authenticate(AccountWorkerContext *worker, const DispatchRequest *request,
                                  const AccountRequest *metadata, uint32_t ip, SessionRecord *session,
                                  char token[SESSION_TOKEN_SIZE + 1]) {
    const char *username = NULL;
    const char *password = NULL;
    size_t username_size = 0;
    size_t password_size = 0;
    unsigned char digest[SESSION_SECRET_SIZE] = {0};
    if (request->command == COMMAND_LOGIN) {
        if (!account_credentials_parse(request->payload, &username, &username_size,
                                       &password, &password_size) ||
            !account_valid_credentials(username, username_size, password_size)) {
            return ACCOUNT_INVALID_PAYLOAD;
        }
    } else {
        const char *raw_token = NULL;
        size_t raw_token_size = 0;
        if (!account_resume_parse(request->payload, &raw_token, &raw_token_size) ||
            !session_token_digest(raw_token, raw_token_size, digest)) {
            OPENSSL_cleanse(digest, sizeof(digest));
            return ACCOUNT_INVALID_PAYLOAD;
        }
    }
    if (metadata->user_id > 0) {
        OPENSSL_cleanse(digest, sizeof(digest));
        return ACCOUNT_INVALID_STATE;
    }
    const int64_t now = monotonic_ms();
    if (now < 0) {
        OPENSSL_cleanse(digest, sizeof(digest));
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (!auth_rate_allowed(worker->rate, username, ip, now)) {
        OPENSSL_cleanse(digest, sizeof(digest));
        return ACCOUNT_RATE_LIMITED;
    }
    const AccountStatus status = username != NULL
        ? session_login(worker->db, metadata, username, password, password_size, session, token)
        : session_resume(worker->db, metadata, digest, session);
    OPENSSL_cleanse(digest, sizeof(digest));
    if (status == ACCOUNT_INVALID_CREDENTIALS) {
        const int64_t failed_at = monotonic_ms();
        auth_rate_record(worker->rate, username, ip, failed_at < now ? now : failed_at);
    }
    return status;
}

static struct json_object *auth_reply(AccountWorkerContext *worker, const DispatchRequest *request,
                                      AccountRequest metadata, const WorkerMessage *job,
                                      WorkerMessage *result) {
    // Kiểm cận trên của phản hồi LOGIN trước khi tạo phiên.
    static const char login_without_id[] =
        "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,\"data\":"
        "{\"user_id\":9223372036854775807,\"expires_at\":\"0000-00-00T00:00:00Z\",\"token\":\"\"}}";
    if (request->command == COMMAND_LOGIN &&
        !protocol_response_fits(request->id, sizeof(login_without_id) - 1 + SESSION_TOKEN_SIZE)) {
        return NULL;
    }
    if (request->command == COMMAND_LOGOUT) {
        static const char logout_without_id[] = "{\"v\":1,\"type\":\"response\",\"request_id\":,"
                                                "\"ok\":true,\"data\":{}}";
        if (!protocol_response_fits(request->id, sizeof(logout_without_id) - 1)) {
            return NULL;
        }
        AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
        if (account_empty_payload(request->payload)) {
            status = session_logout(worker->db, &metadata, job->identity.session_id);
        }
        if (status == ACCOUNT_OK) {
            result->effect = WORKER_REVOKE_SESSION;
            result->identity = job->identity;
            return account_logout_response(request->id);
        }
        account_reject(worker->db, &metadata, status);
        return dispatch_error(request->id, account_status_code(status), "Account request failed");
    }

    SessionRecord session = {0};
    char token[SESSION_TOKEN_SIZE + 1] = {0};
    const AccountStatus status = authenticate(worker, request, &metadata, job->identity.peer_ipv4,
                                               &session, token);
    struct json_object *reply;
    if (status == ACCOUNT_OK) {
        result->effect = WORKER_ATTACH_SESSION;
        result->identity.session_id = session.id;
        result->identity.user_id = session.user_id;
        reply = account_session_response(request->id, &session,
                                         request->command == COMMAND_LOGIN ? token : NULL);
    } else {
        if ((request->command == COMMAND_LOGIN || request->command == COMMAND_RESUME) &&
            session.user_id > 0) {
            metadata.user_id = session.user_id;
        }
        account_reject(worker->db, &metadata, status);
        reply = dispatch_error(request->id, account_status_code(status), "Account request failed");
    }
    OPENSSL_cleanse(token, sizeof(token));
    return reply;
}

static struct json_object *account_reply(sqlite3 *db, const DispatchRequest *request,
                                         const WorkerMessage *job, const AccountRequest *metadata) {
    AccountProfile profile;
    AccountStatus status;
    if (request->command == COMMAND_REGISTER) {
        const char *username = NULL;
        const char *password = NULL;
        size_t name_size = 0;
        size_t password_size = 0;
        if (!account_credentials_parse(request->payload, &username, &name_size,
                                       &password, &password_size)) {
            status = account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        } else {
            // Tính cận trên theo JSON compact với ID user dài nhất trước khi ghi tài khoản.
            static const char reply_without_id_and_name[] =
                "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,\"data\":"
                "{\"user_id\":9223372036854775807,\"username\":\"\",\"created_at\":\"0000-00-00T00:00:00Z\"}}";
            if (!protocol_response_fits(request->id,
                                        name_size + sizeof(reply_without_id_and_name) - 1)) {
                return NULL;
            }
            status = account_register(db, metadata, username, name_size,
                                      password, password_size, &profile);
        }
    } else if (!account_empty_payload(request->payload)) {
        status = account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
    } else {
        status = session_check(db, job->identity.session_id, metadata->user_id);
        if (status == ACCOUNT_OK) {
            status = account_me(db, metadata, &profile);
        } else {
            account_reject(db, metadata, status);
        }
    }
    if (status == ACCOUNT_OK) {
        return account_profile_response(request->id, &profile);
    }
    return dispatch_error(request->id, account_status_code(status), "Account request failed");
}

static struct json_object *place_create_reply(sqlite3 *db, const DispatchRequest *request,
                                              const WorkerMessage *job,
                                              const AccountRequest *metadata) {
    PlaceRow row;
    if (!place_create_request(request->payload, &row)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Place request failed");
    }
    if (!account_format_utc(time(NULL), row.created_at)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Place request failed");
    }
    memcpy(row.updated_at, row.created_at, sizeof(row.updated_at));

    struct json_object *reply = place_get_response(request->id, &row);
    size_t reply_size = 0;
    if (reply == NULL ||
        json_object_to_json_string_length(reply, JSON_C_TO_STRING_PLAIN, &reply_size) == NULL ||
        reply_size > FRAME_MAX_SIZE) {
        json_object_put(reply);
        return NULL;
    }

    struct json_object *data = json_object_object_get(reply, "data");
    struct json_object *place = json_object_object_get(data, "place");
    size_t change_size = 0;
    const char *change_json = json_object_to_json_string_length(
        place, JSON_C_TO_STRING_PLAIN, &change_size);
    if (change_json == NULL) {
        json_object_put(reply);
        return NULL;
    }

    const AccountStatus status = place_create(
        db, job->identity.session_id, metadata, &row, change_json, (int)change_size);
    if (status == ACCOUNT_OK) {
        return reply;
    }
    json_object_put(reply);
    return dispatch_error(request->id, account_status_code(status), "Place request failed");
}

typedef struct {
    struct json_object *request_id;
    struct json_object *reply;
    bool oversized;
} PlaceUpdateEncodeContext;

static bool encode_update_change(const PlaceRow *row, const char **payload_json,
                                 int *payload_size, void *context) {
    PlaceUpdateEncodeContext *ctx = context;
    struct json_object *reply = place_get_response(ctx->request_id, row);
    size_t reply_size = 0;
    if (reply == NULL ||
        json_object_to_json_string_length(reply, JSON_C_TO_STRING_PLAIN, &reply_size) == NULL) {
        json_object_put(reply);
        return false;
    }
    if (reply_size > FRAME_MAX_SIZE) {
        json_object_put(reply);
        ctx->oversized = true;
        return false;
    }
    struct json_object *data = json_object_object_get(reply, "data");
    struct json_object *place = json_object_object_get(data, "place");
    size_t change_size = 0;
    const char *change_json = json_object_to_json_string_length(
        place, JSON_C_TO_STRING_PLAIN, &change_size);
    if (change_json == NULL) {
        json_object_put(reply);
        return false;
    }
    ctx->reply = reply;
    *payload_json = change_json;
    *payload_size = (int)change_size;
    return true;
}

static struct json_object *place_update_reply(sqlite3 *db, const DispatchRequest *request,
                                              const WorkerMessage *job,
                                              const AccountRequest *metadata) {
    char id[PLACE_UUID_SIZE + 1];
    int64_t expected_version = 0;
    PlacePatch patch;
    if (!place_update_request(request->payload, id, &expected_version, &patch)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Place request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Place request failed");
    }
    PlaceUpdateEncodeContext ctx = {.request_id = request->id};
    int64_t current_version = 0;
    const AccountStatus status = place_update(
        db, job->identity.session_id, metadata, id, expected_version, &patch, utc,
        encode_update_change, &ctx, NULL, &current_version);
    if (status == ACCOUNT_OK) {
        return ctx.reply;
    }
    json_object_put(ctx.reply);
    if (ctx.oversized) {
        return NULL;
    }
    if (status == ACCOUNT_CONFLICT) {
        return place_conflict_response(request->id, current_version);
    }
    return dispatch_error(request->id, account_status_code(status), "Place request failed");
}

static struct json_object *place_delete_reply(sqlite3 *db, const DispatchRequest *request,
                                              const WorkerMessage *job,
                                              const AccountRequest *metadata) {
    char id[PLACE_UUID_SIZE + 1];
    int64_t expected_version = 0;
    if (!place_delete_request(request->payload, id, &expected_version)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Place request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Place request failed");
    }
    // Tính cận trên theo JSON compact của place_delete_response trước khi xóa.
    static const char reply_without_id[] =
        "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,\"data\":"
        "{\"place_id\":\"00000000-0000-0000-0000-000000000000\","
        "\"version\":9223372036854775807,\"deleted_at\":\"0000-00-00T00:00:00Z\"}}";
    if (!protocol_response_fits(request->id, sizeof(reply_without_id) - 1)) {
        return NULL;
    }
    int64_t new_version = 0;
    int64_t current_version = 0;
    const AccountStatus status = place_delete(
        db, job->identity.session_id, metadata, id, expected_version, utc,
        &new_version, &current_version);
    if (status == ACCOUNT_OK) {
        return place_delete_response(request->id, id, new_version, utc);
    }
    if (status == ACCOUNT_CONFLICT) {
        return place_conflict_response(request->id, current_version);
    }
    return dispatch_error(request->id, account_status_code(status), "Place request failed");
}

static struct json_object *finish_read_reply(sqlite3 *db, const DispatchRequest *request,
                                             const AccountRequest *metadata, AccountStatus status,
                                             struct json_object *reply, const char *message) {
    if (status == ACCOUNT_OK) {
        char utc[ACCOUNT_UTC_SIZE];
        if (account_format_utc(time(NULL), utc)) {
            status = account_audit_success(db, metadata, utc);
        } else {
            status = ACCOUNT_INTERNAL_ERROR;
        }
    } else {
        account_reject(db, metadata, status);
    }
    if (status == ACCOUNT_OK) {
        return reply;
    }
    json_object_put(reply);
    return dispatch_error(request->id, account_status_code(status), message);
}

static struct json_object *place_sync_reply(sqlite3 *db, const DispatchRequest *request,
                                            const WorkerMessage *job,
                                            const AccountRequest *metadata) {
    int64_t cursor = 0;
    int limit = PLACE_DEFAULT_LIMIT;
    AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
    struct json_object *reply = NULL;
    if (place_sync_request(request->payload, &cursor, &limit)) {
        PlaceChangeRow rows[PLACE_MAX_LIMIT + 1];
        size_t count = 0;
        status = place_sync(db, job->identity.session_id, metadata->user_id,
                            cursor, limit, rows, &count);
        if (status == ACCOUNT_OK) {
            status = place_sync_response(request->id, cursor, rows, count, (size_t)limit, &reply);
        }
        place_changes_free(rows, count);
    }
    return finish_read_reply(db, request, metadata, status, reply, "Place request failed");
}

static struct json_object *place_reply(sqlite3 *db, const DispatchRequest *request,
                                       const WorkerMessage *job, const AccountRequest *metadata) {
    if (request->command == COMMAND_PLACE_CREATE) {
        return place_create_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_PLACE_UPDATE) {
        return place_update_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_PLACE_DELETE) {
        return place_delete_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_SYNC_PULL) {
        return place_sync_reply(db, request, job, metadata);
    }
    const bool single = request->command == COMMAND_PLACE_GET;
    char id[PLACE_UUID_SIZE + 1];
    PlaceFilter filter;
    const bool valid = single ? place_get_request(request->payload, id)
                              : place_list_request(request->payload, &filter);
    AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
    struct json_object *reply = NULL;
    if (valid) {
        PlaceRow rows[PLACE_MAX_LIMIT + 1];
        size_t count;
        status = place_read(db, job->identity.session_id, metadata->user_id, single ? id : NULL,
                            single ? NULL : &filter, rows, &count);
        if (status == ACCOUNT_OK && single) {
            reply = place_get_response(request->id, rows);
            if (reply == NULL) {
                status = ACCOUNT_INTERNAL_ERROR;
            }
        } else if (status == ACCOUNT_OK) {
            status = place_list_response(request->id, rows, count, (size_t)filter.limit, &reply);
        }
    }
    return finish_read_reply(db, request, metadata, status, reply, "Place request failed");
}

static const char FRIEND_REQUEST_REPLY_ENVELOPE[] =
    "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,\"data\":{\"request\":{"
    "\"id\":9223372036854775807,\"sender_id\":9223372036854775807,"
    "\"sender_username\":\"01234567890123456789012345678901\","
    "\"recipient_id\":9223372036854775807,"
    "\"recipient_username\":\"01234567890123456789012345678901\","
    "\"status\":\"ACCEPTED\",\"created_at\":\"0000-00-00T00:00:00Z\","
    "\"responded_at\":\"0000-00-00T00:00:00Z\"}}}";

static struct json_object *friend_request_reply(sqlite3 *db, const DispatchRequest *request,
                                                const WorkerMessage *job,
                                                const AccountRequest *metadata) {
    char username[ACCOUNT_USERNAME_MAX + 1];
    if (!friend_request_parse(request->payload, username)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Friend request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Friend request failed");
    }
    if (!protocol_response_fits(request->id, sizeof(FRIEND_REQUEST_REPLY_ENVELOPE) - 1)) {
        return NULL;
    }
    FriendRequestRow created;
    const AccountStatus status = friend_send_request(
        db, job->identity.session_id, metadata, username, utc, &created);
    if (status == ACCOUNT_OK) {
        return friend_request_response(request->id, &created);
    }
    return dispatch_error(request->id, account_status_code(status), "Friend request failed");
}

static struct json_object *friend_respond_reply(sqlite3 *db, const DispatchRequest *request,
                                                const WorkerMessage *job,
                                                const AccountRequest *metadata) {
    int64_t request_id = 0;
    FriendDecision decision = FRIEND_DECISION_ACCEPT;
    if (!friend_respond_parse(request->payload, &request_id, &decision)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Friend request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Friend request failed");
    }
    if (!protocol_response_fits(request->id, sizeof(FRIEND_REQUEST_REPLY_ENVELOPE) - 1)) {
        return NULL;
    }
    FriendRequestRow updated;
    const AccountStatus status = friend_respond_request(
        db, job->identity.session_id, metadata, request_id, decision, utc, &updated);
    if (status == ACCOUNT_OK) {
        return friend_request_response(request->id, &updated);
    }
    return dispatch_error(request->id, account_status_code(status), "Friend request failed");
}

static struct json_object *friend_remove_reply(sqlite3 *db, const DispatchRequest *request,
                                               const WorkerMessage *job,
                                               const AccountRequest *metadata) {
    int64_t friend_user_id = 0;
    if (!friend_remove_parse(request->payload, &friend_user_id)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Friend request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Friend request failed");
    }
    static const char reply_without_id[] =
        "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,"
        "\"data\":{\"friend_user_id\":9223372036854775807,\"removed\":true}}";
    if (!protocol_response_fits(request->id, sizeof(reply_without_id) - 1)) {
        return NULL;
    }
    const AccountStatus status = friend_remove(
        db, job->identity.session_id, metadata, friend_user_id, utc);
    if (status == ACCOUNT_OK) {
        return friend_remove_response(request->id, friend_user_id);
    }
    return dispatch_error(request->id, account_status_code(status), "Friend request failed");
}

static struct json_object *friend_requests_reply(sqlite3 *db, const DispatchRequest *request,
                                                 const WorkerMessage *job,
                                                 const AccountRequest *metadata) {
    FriendDirection direction = FRIEND_DIR_INCOMING;
    int64_t after_id = 0;
    int limit = FRIEND_DEFAULT_LIMIT;
    AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
    struct json_object *reply = NULL;
    if (friend_requests_parse(request->payload, &direction, &after_id, &limit)) {
        FriendRequestRow rows[FRIEND_MAX_LIMIT + 1];
        size_t count = 0;
        status = friend_list_requests(db, job->identity.session_id, metadata->user_id,
                                      direction, after_id, limit, rows, &count);
        if (status == ACCOUNT_OK) {
            status = friend_requests_response(request->id, rows, count, (size_t)limit, &reply);
        }
    }
    return finish_read_reply(db, request, metadata, status, reply, "Friend request failed");
}

static struct json_object *friend_list_reply(sqlite3 *db, const DispatchRequest *request,
                                             const WorkerMessage *job,
                                             const AccountRequest *metadata) {
    int64_t after_id = 0;
    int limit = FRIEND_DEFAULT_LIMIT;
    AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
    struct json_object *reply = NULL;
    if (friend_list_parse(request->payload, &after_id, &limit)) {
        FriendRow rows[FRIEND_MAX_LIMIT + 1];
        size_t count = 0;
        status = friend_list(db, job->identity.session_id, metadata->user_id,
                             after_id, limit, rows, &count);
        if (status == ACCOUNT_OK) {
            status = friend_list_response(request->id, rows, count, (size_t)limit, &reply);
        }
    }
    return finish_read_reply(db, request, metadata, status, reply, "Friend request failed");
}

static struct json_object *friend_reply(sqlite3 *db, const DispatchRequest *request,
                                        const WorkerMessage *job, const AccountRequest *metadata) {
    if (request->command == COMMAND_FRIEND_REQUEST) {
        return friend_request_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_FRIEND_RESPOND) {
        return friend_respond_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_FRIEND_REMOVE) {
        return friend_remove_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_FRIEND_LIST) {
        return friend_list_reply(db, request, job, metadata);
    }
    return friend_requests_reply(db, request, job, metadata);
}

typedef struct {
    struct json_object *request_id;
    struct json_object *snapshot_obj;
    struct json_object *reply;
} ShareTagEncodeContext;

static bool encode_share_snapshot(const PlaceRow *place, const char **snapshot_json,
                                  int *snapshot_size, void *context) {
    ShareTagEncodeContext *ctx = context;
    ctx->snapshot_obj = share_snapshot_json(place);
    size_t bytes = 0;
    const char *json = ctx->snapshot_obj != NULL
        ? json_object_to_json_string_length(ctx->snapshot_obj, JSON_C_TO_STRING_PLAIN, &bytes)
        : NULL;
    if (json == NULL) {
        return false;
    }
    *snapshot_json = json;
    *snapshot_size = (int)bytes;
    return true;
}

static AccountStatus encode_share_tag_reply(const ShareRow *shares, size_t count, void *context) {
    ShareTagEncodeContext *ctx = context;
    struct json_object *reply = share_tag_response(ctx->request_id, shares, count);
    size_t reply_size = 0;
    if (reply == NULL ||
        json_object_to_json_string_length(reply, JSON_C_TO_STRING_PLAIN, &reply_size) == NULL) {
        json_object_put(reply);
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (reply_size > FRAME_MAX_SIZE) {
        json_object_put(reply);
        return ACCOUNT_INVALID_PAYLOAD;
    }
    ctx->reply = reply;
    return ACCOUNT_OK;
}

static struct json_object *inbox_list_reply(sqlite3 *db, const DispatchRequest *request,
                                            const WorkerMessage *job,
                                            const AccountRequest *metadata) {
    bool unacked_only = false;
    int64_t after_id = 0;
    int limit = INBOX_DEFAULT_LIMIT;
    AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
    struct json_object *reply = NULL;
    if (inbox_list_parse(request->payload, &unacked_only, &after_id, &limit)) {
        ShareRow rows[INBOX_MAX_LIMIT + 1];
        size_t count = 0;
        status = share_list_inbox(db, job->identity.session_id, metadata->user_id,
                                  unacked_only, after_id, limit, rows, &count);
        if (status == ACCOUNT_OK) {
            status = inbox_list_response(request->id, rows, count, (size_t)limit, &reply);
        }
        share_rows_free(rows, count);
    }
    return finish_read_reply(db, request, metadata, status, reply, "Inbox request failed");
}

static struct json_object *inbox_ack_reply(sqlite3 *db, const DispatchRequest *request,
                                           const WorkerMessage *job,
                                           const AccountRequest *metadata,
                                           WorkerMessage *result) {
    int64_t event_id = 0;
    if (!inbox_ack_parse(request->payload, &event_id)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Inbox request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Inbox request failed");
    }
    static const char reply_without_id[] =
        "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,"
        "\"data\":{\"event_id\":9223372036854775807}}";
    if (!protocol_response_fits(request->id, sizeof(reply_without_id) - 1)) {
        return NULL;
    }
    const AccountStatus status = share_ack(db, job->identity.session_id, metadata, event_id, utc);
    if (status == ACCOUNT_OK) {
        result->effect = WORKER_ACK_EVENT;
        result->event_id = event_id;
        result->identity = job->identity;
        return inbox_ack_response(request->id, event_id);
    }
    return dispatch_error(request->id, account_status_code(status), "Inbox request failed");
}

static struct json_object *share_save_reply(sqlite3 *db, const DispatchRequest *request,
                                            const WorkerMessage *job,
                                            const AccountRequest *metadata) {
    int64_t share_id = 0;
    if (!share_save_parse(request->payload, &share_id)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Share request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Share request failed");
    }
    PlaceUpdateEncodeContext ctx = {.request_id = request->id};
    const AccountStatus status = share_save(
        db, job->identity.session_id, metadata, share_id, utc,
        share_snapshot_decode, encode_update_change, &ctx, NULL);
    if (status == ACCOUNT_OK) {
        return ctx.reply;
    }
    json_object_put(ctx.reply);
    if (ctx.oversized) {
        return NULL;
    }
    return dispatch_error(request->id, account_status_code(status), "Share request failed");
}

static struct json_object *share_reply(sqlite3 *db, const DispatchRequest *request,
                                       const WorkerMessage *job, const AccountRequest *metadata,
                                       WorkerMessage *result) {
    if (request->command == COMMAND_INBOX_LIST) {
        return inbox_list_reply(db, request, job, metadata);
    }
    if (request->command == COMMAND_INBOX_ACK) {
        return inbox_ack_reply(db, request, job, metadata, result);
    }
    if (request->command == COMMAND_SHARE_SAVE) {
        return share_save_reply(db, request, job, metadata);
    }
    char place_id[PLACE_UUID_SIZE + 1];
    int64_t expected_version = 0;
    int64_t recipient_ids[SHARE_MAX_RECIPIENTS];
    size_t recipient_count = 0;
    if (!share_tag_parse(request->payload, place_id, &expected_version,
                         recipient_ids, &recipient_count)) {
        account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INVALID_PAYLOAD),
                              "Share request failed");
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        account_reject(db, metadata, ACCOUNT_INTERNAL_ERROR);
        return dispatch_error(request->id, account_status_code(ACCOUNT_INTERNAL_ERROR),
                              "Share request failed");
    }
    ShareTagEncodeContext ctx = {.request_id = request->id};
    int64_t current_version = 0;
    const AccountStatus status = share_tag(
        db, job->identity.session_id, metadata, place_id, expected_version,
        recipient_ids, recipient_count, utc, encode_share_snapshot, encode_share_tag_reply,
        &ctx, &current_version);
    json_object_put(ctx.snapshot_obj);
    if (status == ACCOUNT_OK) {
        result->effect = WORKER_NOTIFY_SHARE;
        result->notify_count = recipient_count;
        memcpy(result->notify_user_ids, recipient_ids, recipient_count * sizeof(recipient_ids[0]));
        return ctx.reply;
    }
    json_object_put(ctx.reply);
    if (status == ACCOUNT_CONFLICT) {
        return place_conflict_response(request->id, current_version);
    }
    return dispatch_error(request->id, account_status_code(status), "Share request failed");
}

static bool handle_push_fetch(const WorkerMessage *job, WorkerMessage *result,
                              AccountWorkerContext *worker) {
    result->effect = WORKER_PUSH_EVENT;
    result->identity = job->identity;
    ShareRow row = {0};
    bool found = false;
    const AccountStatus status = share_next_unacked_for_push(
        worker->db, job->identity.session_id, job->identity.user_id, &row, &found);
    if (status == ACCOUNT_OK && found) {
        struct json_object *event = share_tagged_event(&row);
        size_t size = 0;
        const char *json = event != NULL
            ? json_object_to_json_string_length(event, JSON_C_TO_STRING_PLAIN, &size)
            : NULL;
        if (json != NULL && size <= FRAME_MAX_SIZE) {
            result->body = malloc(size);
            if (result->body != NULL) {
                memcpy(result->body, json, size);
                result->body_size = size;
                result->event_id = row.id;
            }
        }
        json_object_put(event);
        share_rows_free(&row, 1);
    }
    return true;
}

bool handle_account_job(const WorkerMessage *job, WorkerMessage *result, void *context) {
    AccountWorkerContext *worker = context;
    if (job->kind == WORKER_JOB_PUSH_FETCH) {
        return handle_push_fetch(job, result, worker);
    }
    DispatchRequest request = dispatch_request(job->body, job->body_size);
    if (request.command != COMMAND_LOCAL) {
        const AccountRequest metadata = {
            .connection_id = job->connection_id,
            .user_id = job->identity.user_id,
            .request_id = json_object_get_string(request.id),
            .request_id_size = json_object_get_string_len(request.id),
            .action = command_name(request.command),
        };
        if (place_command(request.command)) {
            request.response = place_reply(worker->db, &request, job, &metadata);
        } else if (friend_command(request.command)) {
            request.response = friend_reply(worker->db, &request, job, &metadata);
        } else if (share_command(request.command)) {
            request.response = share_reply(worker->db, &request, job, &metadata, result);
        } else if (request.command == COMMAND_REGISTER || request.command == COMMAND_ME) {
            request.response = account_reply(worker->db, &request, job, &metadata);
        } else {
            request.response = auth_reply(worker, &request, metadata, job, result);
        }
    }
    size_t size;
    const char *json = json_object_to_json_string_length(request.response,
                                                        JSON_C_TO_STRING_PLAIN, &size);
    if (request.response != NULL && json != NULL && size <= FRAME_MAX_SIZE) {
        result->body = malloc(size);
        if (result->body != NULL) {
            memcpy(result->body, json, size);
            result->body_size = size;
        }
    }
    dispatch_release(&request);
    return true;
}
