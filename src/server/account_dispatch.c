#include "server/account_dispatch.h"

#include "protocol/dispatcher.h"
#include "service/account.h"

#include <json-c/json.h>
#include <stdlib.h>
#include <string.h>

bool handle_server_request(Connection *client, const char *body, size_t body_size,
                            int64_t now, void *context) {
    DispatchRequest request = dispatch_request(body, body_size);
    if (request.command != COMMAND_LOCAL) {
        const PollRoute route = request.command == COMMAND_REGISTER ? POLL_ROUTE_AUTH
                                                                     : POLL_ROUTE_BUSINESS;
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

static bool add_profile_field(struct json_object *data, const char *key, struct json_object *value) {
    if (value != NULL && json_object_object_add(data, key, value) == 0) {
        return true;
    }
    json_object_put(value);
    return false;
}

static struct json_object *profile_reply(struct json_object *id, const AccountProfile *profile) {
    struct json_object *data = json_object_new_object();
    if (data == NULL ||
        !add_profile_field(data, "user_id", json_object_new_int64(profile->user_id)) ||
        !add_profile_field(data, "username", json_object_new_string(profile->username)) ||
        !add_profile_field(data, "created_at", json_object_new_string(profile->created_at))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

static struct json_object *account_reply(sqlite3 *db, const DispatchRequest *request,
                                         const WorkerMessage *job) {
    AccountRequest metadata = {
        .connection_id = job->connection_id,
        .user_id = job->user_id,
        .request_id = json_object_get_string(request->id),
        .request_id_size = json_object_get_string_len(request->id),
        .action = request->command == COMMAND_REGISTER ? "AUTH.REGISTER" : "ACCOUNT.ME",
    };
    AccountProfile profile;
    AccountStatus status;
    const size_t fields = json_object_object_length(request->payload);
    if (request->command == COMMAND_REGISTER) {
        struct json_object *username = json_object_object_get(request->payload, "username");
        struct json_object *password = json_object_object_get(request->payload, "password");
        if (fields != 2 || !json_object_is_type(username, json_type_string) ||
            !json_object_is_type(password, json_type_string)) {
            status = account_reject(db, &metadata, ACCOUNT_INVALID_PAYLOAD);
        } else {
            const size_t name_size = (size_t)json_object_get_string_len(username);
            // Tính cận trên theo JSON compact với ID user dài nhất trước khi ghi tài khoản.
            static const char reply_without_id_and_name[] =
                "{\"v\":1,\"type\":\"response\",\"request_id\":,\"ok\":true,\"data\":"
                "{\"user_id\":9223372036854775807,\"username\":\"\",\"created_at\":\"0000-00-00T00:00:00Z\"}}";
            size_t id_size;
            if (json_object_to_json_string_length(request->id, JSON_C_TO_STRING_PLAIN, &id_size) == NULL ||
                id_size + name_size + sizeof(reply_without_id_and_name) - 1 > FRAME_MAX_SIZE) {
                return NULL;
            }
            status = account_register(db, &metadata, json_object_get_string(username), name_size,
                                      json_object_get_string(password),
                                      (size_t)json_object_get_string_len(password), &profile);
        }
    } else if (fields != 0) {
        status = account_reject(db, &metadata, ACCOUNT_INVALID_PAYLOAD);
    } else {
        status = account_me(db, &metadata, &profile);
    }
    if (status == ACCOUNT_OK) {
        return profile_reply(request->id, &profile);
    }
    return dispatch_error(request->id, account_status_code(status), "Account request failed");
}

bool handle_account_job(const WorkerMessage *job, WorkerMessage *result, void *context) {
    DispatchRequest request = dispatch_request(job->body, job->body_size);
    if (request.command != COMMAND_LOCAL) {
        request.response = account_reply(context, &request, job);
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
