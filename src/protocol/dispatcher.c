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
static bool add_field(struct json_object *object, const char *key, struct json_object *value) {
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
        !add_field(response, "v", json_object_new_int(1)) ||
        !add_field(response, "type", json_object_new_string("response")) ||
        !add_field(response, "request_id", json_object_get(id)) ||
        !add_field(response, "ok", json_object_new_boolean(ok))) {
        json_object_put(detail);
        json_object_put(response);
        return NULL;
    }
    if (!add_field(response, ok ? "data" : "error", detail)) {
        json_object_put(response);
        return NULL;
    }
    return response;
}

static struct json_object *error_response(struct json_object *id, const char *code,
                                          const char *message) {
    struct json_object *error = json_object_new_object();
    if (error == NULL || !add_field(error, "code", json_object_new_string(code)) ||
        !add_field(error, "message", json_object_new_string(message))) {
        json_object_put(error);
        return NULL;
    }
    return make_response(id, false, error);
}

static struct json_object *ping(struct json_object *id, struct json_object *payload) {
    if (json_object_object_length(payload) != 0) {
        return error_response(id, "VALIDATION_ERROR", "PING requires an empty payload");
    }
    const time_t now = time(NULL);
    struct tm utc;
    char server_time[21];
    if (now == (time_t)-1 || gmtime_r(&now, &utc) == NULL ||
        strftime(server_time, sizeof(server_time), "%Y-%m-%dT%H:%M:%SZ", &utc) != 20) {
        return error_response(id, "INTERNAL_ERROR", "Server time is unavailable");
    }
    struct json_object *data = json_object_new_object();
    if (data == NULL || !add_field(data, "server_time", json_object_new_string(server_time))) {
        json_object_put(data);
        return NULL;
    }
    return make_response(id, true, data);
}

static struct json_object *dispatch_object(struct json_object *request) {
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
        return error_response(id, "INVALID_REQUEST", "Invalid request envelope");
    }
    if (json_object_get_int64(version) != 1) {
        return error_response(id, "UNSUPPORTED_VERSION", "Protocol version must be 1");
    }

    // Bảng tên lệnh và con trỏ hàm theo bài 1-Chap1/lab05_function_pointer.c.
    static const struct {
        const char *name;
        struct json_object *(*handle)(struct json_object *, struct json_object *);
    } commands[] = {{"PING", ping}};
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (string_is(command, commands[i].name)) {
            return commands[i].handle(id, payload);
        }
    }
    return error_response(id, "UNKNOWN_COMMAND", "Unknown command");
}

struct json_object *dispatch_request(const char *body, size_t body_size) {
    if (body_size == 0 || body_size > FRAME_MAX_SIZE) {
        return NULL;
    }
    struct json_tokener *tokener = json_tokener_new();
    if (tokener == NULL) {
        return NULL;
    }
    // FrameReader đã kiểm cú pháp và UTF-8. Đọc lại byte gốc để giữ nguyên ID.
    struct json_object *request = json_tokener_parse_ex(tokener, body, (int)body_size);
    const bool valid = json_tokener_get_error(tokener) == json_tokener_success &&
                       json_tokener_get_parse_end(tokener) == body_size &&
                       json_object_is_type(request, json_type_object);
    json_tokener_free(tokener);
    struct json_object *response = valid ? dispatch_object(request) : NULL;
    json_object_put(request);
    return response;
}
