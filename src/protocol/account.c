#include "protocol/account.h"
#include "protocol/frame.h"

#include <json-c/json.h>

bool protocol_response_fits(struct json_object *id, size_t envelope_size) {
    size_t id_size;
    return json_object_to_json_string_length(id, JSON_C_TO_STRING_PLAIN, &id_size) != NULL &&
           envelope_size + id_size <= FRAME_MAX_SIZE;
}

bool account_credentials_parse(struct json_object *payload, const char **username,
                               size_t *username_size, const char **password,
                               size_t *password_size) {
    struct json_object *name_value = json_object_object_get(payload, "username");
    struct json_object *password_value = json_object_object_get(payload, "password");
    if (json_object_object_length(payload) != 2 ||
        !json_object_is_type(name_value, json_type_string) ||
        !json_object_is_type(password_value, json_type_string)) {
        return false;
    }
    *username = json_object_get_string(name_value);
    *username_size = (size_t)json_object_get_string_len(name_value);
    *password = json_object_get_string(password_value);
    *password_size = (size_t)json_object_get_string_len(password_value);
    return true;
}

bool account_resume_parse(struct json_object *payload, const char **token, size_t *token_size) {
    struct json_object *value = json_object_object_get(payload, "token");
    if (json_object_object_length(payload) != 1 || !json_object_is_type(value, json_type_string)) {
        return false;
    }
    *token = json_object_get_string(value);
    *token_size = (size_t)json_object_get_string_len(value);
    return true;
}

bool account_empty_payload(struct json_object *payload) {
    return json_object_object_length(payload) == 0;
}

struct json_object *account_profile_response(struct json_object *id, const AccountProfile *profile) {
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

struct json_object *account_session_response(struct json_object *id, const SessionRecord *session,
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

struct json_object *account_logout_response(struct json_object *id) {
    struct json_object *data = json_object_new_object();
    if (data == NULL) {
        return NULL;
    }
    return dispatch_success(id, data);
}
