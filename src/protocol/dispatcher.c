#include "protocol/dispatcher.h"

#include "protocol/frame.h"

#include <json-c/json.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

static bool string_is(struct json_object *value, const char *expected) {
    const size_t length = strlen(expected);
    return json_object_is_type(value, json_type_string) &&
           (size_t)json_object_get_string_len(value) == length &&
           memcmp(json_object_get_string(value), expected, length) == 0;
}

/* json-c takes ownership on success. */
bool dispatch_add_field(struct json_object *object, const char *key, struct json_object *value) {
    if (value != NULL && json_object_object_add(object, key, value) == 0) {
        return true;
    }
    json_object_put(value);
    return false;
}

static struct json_object *make_response(struct json_object *id, bool ok,
                                         struct json_object *detail) {
    struct json_object *response = json_object_new_object();
    if (detail == NULL || response == NULL ||
        !dispatch_add_field(response, "v", json_object_new_int(1)) ||
        !dispatch_add_field(response, "type", json_object_new_string("response")) ||
        !dispatch_add_field(response, "request_id", json_object_get(id)) ||
        !dispatch_add_field(response, "ok", json_object_new_boolean(ok))) {
        json_object_put(detail);
        json_object_put(response);
        return NULL;
    }
    if (!dispatch_add_field(response, ok ? "data" : "error", detail)) {
        json_object_put(response);
        return NULL;
    }
    return response;
}

struct json_object *dispatch_success(struct json_object *id, struct json_object *data) {
    return make_response(id, true, data);
}

struct json_object *dispatch_error(struct json_object *id, const char *code, const char *message) {
    struct json_object *error = json_object_new_object();
    if (error == NULL || !dispatch_add_field(error, "code", json_object_new_string(code)) ||
        !dispatch_add_field(error, "message", json_object_new_string(message))) {
        json_object_put(error);
        return NULL;
    }
    return make_response(id, false, error);
}

struct json_object *dispatch_event(const char *event_name, int64_t event_id,
                                   struct json_object *data) {
    struct json_object *event = json_object_new_object();
    if (event_name == NULL || event_id < 1 || data == NULL || event == NULL ||
        !dispatch_add_field(event, "v", json_object_new_int(1)) ||
        !dispatch_add_field(event, "type", json_object_new_string("event")) ||
        !dispatch_add_field(event, "event", json_object_new_string(event_name)) ||
        !dispatch_add_field(event, "event_id", json_object_new_int64(event_id))) {
        json_object_put(data);
        json_object_put(event);
        return NULL;
    }
    if (!dispatch_add_field(event, "data", data)) {
        json_object_put(event);
        return NULL;
    }
    return event;
}

static struct json_object *ping(struct json_object *id, struct json_object *payload) {
    if (json_object_object_length(payload) != 0) {
        return dispatch_error(id, "VALIDATION_ERROR", "PING requires an empty payload");
    }
    const time_t now = time(NULL);
    struct tm utc;
    char server_time[21];
    if (now == (time_t)-1 || gmtime_r(&now, &utc) == NULL ||
        strftime(server_time, sizeof(server_time), "%Y-%m-%dT%H:%M:%SZ", &utc) != 20) {
        return dispatch_error(id, "INTERNAL_ERROR", "Server time is unavailable");
    }
    struct json_object *data = json_object_new_object();
    if (data == NULL || !dispatch_add_field(data, "server_time", json_object_new_string(server_time))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

static struct json_object *dispatch_object(struct json_object *request, DispatchRequest *dispatch) {
    struct json_object *id = json_object_object_get(request, "request_id");
    if (!json_object_is_type(id, json_type_string) || json_object_get_string_len(id) == 0) {
        return NULL;
    }
    struct json_object *version = json_object_object_get(request, "v");
    struct json_object *type = json_object_object_get(request, "type");
    struct json_object *command = json_object_object_get(request, "command");
    struct json_object *payload = json_object_object_get(request, "payload");
    if (!json_object_is_type(version, json_type_int) || !string_is(type, "request") ||
        !json_object_is_type(command, json_type_string) || json_object_get_string_len(command) == 0 ||
        !json_object_is_type(payload, json_type_object)) {
        return dispatch_error(id, "INVALID_REQUEST", "Invalid request envelope");
    }
    if (json_object_get_int64(version) != 1) {
        return dispatch_error(id, "UNSUPPORTED_VERSION", "Protocol version must be 1");
    }

    // Bảng tên lệnh và con trỏ hàm theo bài 1-Chap1/lab05_function_pointer.c.
    static const struct {
        const char *name;
        RequestCommand command;
        struct json_object *(*handle)(struct json_object *, struct json_object *);
    } commands[] = {
        {"PING", COMMAND_LOCAL, ping},
        {"AUTH.REGISTER", COMMAND_REGISTER, NULL},
        {"ACCOUNT.ME", COMMAND_ME, NULL},
        {"AUTH.LOGIN", COMMAND_LOGIN, NULL},
        {"AUTH.RESUME", COMMAND_RESUME, NULL},
        {"AUTH.LOGOUT", COMMAND_LOGOUT, NULL},
        {"PLACE.LIST", COMMAND_PLACE_LIST, NULL},
        {"PLACE.GET", COMMAND_PLACE_GET, NULL},
        {"PLACE.CREATE", COMMAND_PLACE_CREATE, NULL},
        {"PLACE.UPDATE", COMMAND_PLACE_UPDATE, NULL},
        {"PLACE.DELETE", COMMAND_PLACE_DELETE, NULL},
        {"SYNC.PULL", COMMAND_SYNC_PULL, NULL},
        {"FRIEND.REQUEST", COMMAND_FRIEND_REQUEST, NULL},
        {"FRIEND.REQUESTS", COMMAND_FRIEND_REQUESTS, NULL},
        {"FRIEND.RESPOND", COMMAND_FRIEND_RESPOND, NULL},
        {"FRIEND.REMOVE", COMMAND_FRIEND_REMOVE, NULL},
        {"FRIEND.LIST", COMMAND_FRIEND_LIST, NULL},
        {"SHARE.TAG", COMMAND_SHARE_TAG, NULL},
        {"INBOX.LIST", COMMAND_INBOX_LIST, NULL},
        {"INBOX.ACK", COMMAND_INBOX_ACK, NULL},
        {"SHARE.SAVE", COMMAND_SHARE_SAVE, NULL},
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (string_is(command, commands[i].name)) {
            dispatch->id = id;
            dispatch->payload = payload;
            dispatch->command = commands[i].command;
            return commands[i].handle != NULL ? commands[i].handle(id, payload) : NULL;
        }
    }
    return dispatch_error(id, "UNKNOWN_COMMAND", "Unknown command");
}

DispatchRequest dispatch_request(const char *body, size_t body_size) {
    DispatchRequest dispatch = {0};
    if (body_size == 0 || body_size > FRAME_MAX_SIZE) {
        return dispatch;
    }
    struct json_tokener *tokener = json_tokener_new();
    if (tokener == NULL) {
        return dispatch;
    }
    // FrameReader đã kiểm cú pháp và UTF-8. Đọc lại byte gốc để giữ nguyên ID.
    struct json_object *request = json_tokener_parse_ex(tokener, body, (int)body_size);
    const bool valid = json_tokener_get_error(tokener) == json_tokener_success &&
                       json_tokener_get_parse_end(tokener) == body_size &&
                       json_object_is_type(request, json_type_object);
    json_tokener_free(tokener);
    dispatch.root = request;
    if (valid) {
        dispatch.response = dispatch_object(request, &dispatch);
    }
    return dispatch;
}

void dispatch_release(DispatchRequest *request) {
    json_object_put(request->response);
    json_object_put(request->root);
}
