#include "server/account_dispatch.h"

#include "protocol/dispatcher.h"
#include "protocol/friend.h"
#include "protocol/place.h"
#include "protocol/share.h"
#include "service/account.h"
#include "service/session.h"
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
    return command == COMMAND_SHARE_TAG;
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

static struct json_object *profile_reply(struct json_object *id, const AccountProfile *profile) {
    struct json_object *data = json_object_new_object();
    if (data == NULL ||
        !dispatch_add_field(data, "user_id", json_object_new_int64(profile->user_id)) ||
        !dispatch_add_field(data, "username", json_object_new_string(profile->username)) ||
        !dispatch_add_field(data, "created_at", json_object_new_string(profile->created_at))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

static bool request_credentials(const DispatchRequest *request, struct json_object **username,
                                struct json_object **password) {
    *username = json_object_object_get(request->payload, "username");
    *password = json_object_object_get(request->payload, "password");
    return json_object_object_length(request->payload) == 2 &&
           json_object_is_type(*username, json_type_string) &&
           json_object_is_type(*password, json_type_string);
}

static bool response_fits(struct json_object *id, size_t envelope_size) {
    size_t id_size;
    return json_object_to_json_string_length(id, JSON_C_TO_STRING_PLAIN, &id_size) != NULL &&
           envelope_size + id_size <= FRAME_MAX_SIZE;
}

static struct json_object *session_reply(struct json_object *id, const SessionRecord *session,
                                         const char *token) {
    struct json_object *data = json_object_new_object();
    if (data == NULL ||
        !dispatch_add_field(data, "user_id", json_object_new_int64(session->user_id)) ||
        !dispatch_add_field(data, "expires_at", json_object_new_string(session->expires_at)) ||
        (token != NULL && !dispatch_add_field(data, "token", json_object_new_string(token)))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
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
    };
    return names[command];
}

static AccountStatus authenticate(AccountWorkerContext *worker, const DispatchRequest *request,
                                  const AccountRequest *metadata, uint32_t ip, SessionRecord *session,
                                  char token[SESSION_TOKEN_SIZE + 1]) {
    const char *username = NULL;
    const char *password = NULL;
    size_t password_size = 0;
    unsigned char digest[SESSION_SECRET_SIZE];
    if (request->command == COMMAND_LOGIN) {
        struct json_object *name_value;
        struct json_object *password_value;
        if (!request_credentials(request, &name_value, &password_value)) {
            return ACCOUNT_INVALID_PAYLOAD;
        }
        username = json_object_get_string(name_value);
        password = json_object_get_string(password_value);
        password_size = (size_t)json_object_get_string_len(password_value);
        if (!account_valid_credentials(username, (size_t)json_object_get_string_len(name_value),
                                       password_size)) {
            return ACCOUNT_INVALID_PAYLOAD;
        }
    } else {
        struct json_object *value = json_object_object_get(request->payload, "token");
        if (json_object_object_length(request->payload) != 1 ||
            !json_object_is_type(value, json_type_string) ||
            !session_token_digest(json_object_get_string(value),
                                  (size_t)json_object_get_string_len(value), digest)) {
            return ACCOUNT_INVALID_PAYLOAD;
        }
    }
    if (metadata->user_id > 0) {
        return ACCOUNT_INVALID_STATE;
    }
    const int64_t now = monotonic_ms();
    if (now < 0) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (!auth_rate_allowed(worker->rate, username, ip, now)) {
        return ACCOUNT_RATE_LIMITED;
    }
    const AccountStatus status = username != NULL
        ? session_login(worker->db, metadata, username, password, password_size, session, token)
        : session_resume(worker->db, metadata, digest, session);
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
        !response_fits(request->id, sizeof(login_without_id) - 1 + SESSION_TOKEN_SIZE)) {
        return NULL;
    }
    if (request->command == COMMAND_LOGOUT) {
        static const char logout_without_id[] = "{\"v\":1,\"type\":\"response\",\"request_id\":,"
                                                "\"ok\":true,\"data\":{}}";
        if (!response_fits(request->id, sizeof(logout_without_id) - 1)) {
            return NULL;
        }
        AccountStatus status = ACCOUNT_INVALID_PAYLOAD;
        if (json_object_object_length(request->payload) == 0) {
            status = session_logout(worker->db, &metadata, job->identity.session_id);
        }
        if (status == ACCOUNT_OK) {
            result->effect = WORKER_REVOKE_SESSION;
            result->identity = job->identity;
            return dispatch_success(request->id, json_object_new_object());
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
        reply = session_reply(request->id, &session, request->command == COMMAND_LOGIN ? token : NULL);
    } else {
        if (request->command == COMMAND_RESUME && session.user_id > 0) {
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
    const size_t fields = json_object_object_length(request->payload);
    if (request->command == COMMAND_REGISTER) {
        struct json_object *username;
        struct json_object *password;
        if (!request_credentials(request, &username, &password)) {
            status = account_reject(db, metadata, ACCOUNT_INVALID_PAYLOAD);
        } else {
            const size_t name_size = (size_t)json_object_get_string_len(username);
            // Tính cận trên theo JSON compact với ID user dài nhất trước khi ghi tài khoản.
            static const char reply_without_id_and_name[] =
                "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,\"data\":"
                "{\"user_id\":9223372036854775807,\"username\":\"\",\"created_at\":\"0000-00-00T00:00:00Z\"}}";
            if (!response_fits(request->id, name_size + sizeof(reply_without_id_and_name) - 1)) {
                return NULL;
            }
            status = account_register(db, metadata, json_object_get_string(username), name_size,
                                      json_object_get_string(password),
                                      (size_t)json_object_get_string_len(password), &profile);
        }
    } else if (fields != 0) {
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
        return profile_reply(request->id, &profile);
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
    if (!response_fits(request->id, sizeof(reply_without_id) - 1)) {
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
    if (!response_fits(request->id, sizeof(FRIEND_REQUEST_REPLY_ENVELOPE) - 1)) {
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
    if (!response_fits(request->id, sizeof(FRIEND_REQUEST_REPLY_ENVELOPE) - 1)) {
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
    if (!response_fits(request->id, sizeof(reply_without_id) - 1)) {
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

static struct json_object *share_reply(sqlite3 *db, const DispatchRequest *request,
                                       const WorkerMessage *job, const AccountRequest *metadata) {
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
        return ctx.reply;
    }
    json_object_put(ctx.reply);
    if (status == ACCOUNT_CONFLICT) {
        return place_conflict_response(request->id, current_version);
    }
    return dispatch_error(request->id, account_status_code(status), "Share request failed");
}

bool handle_account_job(const WorkerMessage *job, WorkerMessage *result, void *context) {
    DispatchRequest request = dispatch_request(job->body, job->body_size);
    if (request.command != COMMAND_LOCAL) {
        AccountWorkerContext *worker = context;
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
            request.response = share_reply(worker->db, &request, job, &metadata);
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
