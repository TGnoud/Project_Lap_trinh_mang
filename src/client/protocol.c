#include "client/protocol.h"

#include "protocol/frame.h"

#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool add_field(struct json_object *object, const char *key, struct json_object *value) {
    if (value != NULL && json_object_object_add(object, key, value) == 0) {
        return true;
    }
    json_object_put(value);
    return false;
}

static const char *json_cstr(struct json_object *object, const char *key) {
    struct json_object *value = json_object_object_get(object, key);
    if (!json_object_is_type(value, json_type_string)) {
        return NULL;
    }
    const char *text = json_object_get_string(value);
    return strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static bool copy_json_string(struct json_object *object, const char *key,
                             char *out, size_t capacity) {
    struct json_object *value = json_object_object_get(object, key);
    if (!json_object_is_type(value, json_type_string)) {
        return false;
    }
    const char *text = json_object_get_string(value);
    const size_t len = (size_t)json_object_get_string_len(value);
    if (len >= capacity) {
        return false;
    }
    memcpy(out, text, len);
    out[len] = '\0';
    return true;
}

bool client_generate_uuid(char out[CLIENT_UUID_SIZE + 1]) {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) {
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    const int n = snprintf(
        out, CLIENT_UUID_SIZE + 1,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
        bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
    return n == CLIENT_UUID_SIZE;
}

bool client_normalize_uuid(const char *text, char out[CLIENT_UUID_SIZE + 1]) {
    if (text == NULL || strlen(text) != CLIENT_UUID_SIZE) {
        return false;
    }
    for (size_t i = 0; i < CLIENT_UUID_SIZE; ++i) {
        char c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else {
            if (c >= 'A' && c <= 'F') {
                c = (char)(c - 'A' + 'a');
            }
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return false;
            }
        }
        out[i] = c;
    }
    out[CLIENT_UUID_SIZE] = '\0';
    return true;
}

bool client_build_request(const char *request_id, const char *command,
                          struct json_object *payload, char **out_json, size_t *out_size) {
    *out_json = NULL;
    *out_size = 0;
    struct json_object *root = json_object_new_object();
    if (root == NULL || payload == NULL ||
        !add_field(root, "v", json_object_new_int(1)) ||
        !add_field(root, "type", json_object_new_string("request")) ||
        !add_field(root, "request_id", json_object_new_string(request_id)) ||
        !add_field(root, "command", json_object_new_string(command)) ||
        !add_field(root, "payload", payload)) {
        if (root == NULL) {
            json_object_put(payload);
        }
        json_object_put(root);
        return false;
    }
    size_t len = 0;
    const char *serialized = json_object_to_json_string_length(root, JSON_C_TO_STRING_PLAIN, &len);
    if (serialized == NULL || len == 0 || len > FRAME_MAX_SIZE) {
        json_object_put(root);
        return false;
    }
    char *copy = malloc(len + 1);
    if (copy == NULL) {
        json_object_put(root);
        return false;
    }
    memcpy(copy, serialized, len);
    copy[len] = '\0';
    json_object_put(root);
    *out_json = copy;
    *out_size = len;
    return true;
}

bool client_parse_frame(const char *body, size_t body_size, ClientFrame *out) {
    memset(out, 0, sizeof(*out));
    if (body == NULL || body_size == 0 || body_size > FRAME_MAX_SIZE) {
        return false;
    }
    struct json_tokener *tokener = json_tokener_new();
    if (tokener == NULL) {
        return false;
    }
    struct json_object *root = json_tokener_parse_ex(tokener, body, (int)body_size);
    const bool valid = root != NULL &&
                       json_tokener_get_error(tokener) == json_tokener_success &&
                       json_tokener_get_parse_end(tokener) == body_size &&
                       json_object_is_type(root, json_type_object);
    json_tokener_free(tokener);
    if (!valid) {
        json_object_put(root);
        return false;
    }

    struct json_object *version = json_object_object_get(root, "v");
    const char *type = json_cstr(root, "type");
    if (!json_object_is_type(version, json_type_int) || json_object_get_int64(version) != 1 ||
        type == NULL) {
        json_object_put(root);
        return false;
    }

    if (strcmp(type, "response") == 0) {
        const char *req_id = json_cstr(root, "request_id");
        struct json_object *ok_val = json_object_object_get(root, "ok");
        if (req_id == NULL || req_id[0] == '\0' || !json_object_is_type(ok_val, json_type_boolean)) {
            json_object_put(root);
            return false;
        }
        out->kind = CLIENT_FRAME_RESPONSE;
        out->root = root;
        out->request_id = req_id;
        out->ok = json_object_get_boolean(ok_val);
        if (out->ok) {
            struct json_object *data = json_object_object_get(root, "data");
            if (!json_object_is_type(data, json_type_object)) {
                client_frame_release(out);
                return false;
            }
            out->data = data;
            return true;
        }
        struct json_object *error = json_object_object_get(root, "error");
        const char *code = json_object_is_type(error, json_type_object)
                               ? json_cstr(error, "code") : NULL;
        const char *message = json_object_is_type(error, json_type_object)
                                  ? json_cstr(error, "message") : NULL;
        if (code == NULL || code[0] == '\0' || message == NULL) {
            client_frame_release(out);
            return false;
        }
        out->error_code = code;
        out->error_message = message;
        struct json_object *cur_ver = json_object_object_get(error, "current_version");
        if (json_object_is_type(cur_ver, json_type_int)) {
            out->current_version = json_object_get_int64(cur_ver);
        }
        return true;
    }

    if (strcmp(type, "event") == 0) {
        const char *event_name = json_cstr(root, "event");
        struct json_object *event_id = json_object_object_get(root, "event_id");
        struct json_object *data = json_object_object_get(root, "data");
        if (event_name == NULL || event_name[0] == '\0' ||
            !json_object_is_type(event_id, json_type_int) ||
            json_object_get_int64(event_id) <= 0 ||
            !json_object_is_type(data, json_type_object)) {
            json_object_put(root);
            return false;
        }
        out->kind = CLIENT_FRAME_EVENT;
        out->root = root;
        out->event_name = event_name;
        out->event_id = json_object_get_int64(event_id);
        out->data = data;
        return true;
    }

    json_object_put(root);
    return false;
}

void client_frame_release(ClientFrame *frame) {
    json_object_put(frame->root);
    memset(frame, 0, sizeof(*frame));
}

bool client_parse_place_json(struct json_object *object, ClientPlace *place) {
    memset(place, 0, sizeof(*place));
    if (!json_object_is_type(object, json_type_object)) {
        return false;
    }
    const char *id = json_cstr(object, "id");
    struct json_object *version = json_object_object_get(object, "version");
    if (!client_normalize_uuid(id, place->id) ||
        !json_object_is_type(version, json_type_int) ||
        json_object_get_int64(version) < 1 ||
        !copy_json_string(object, "name", place->name, sizeof(place->name)) ||
        !copy_json_string(object, "address", place->address, sizeof(place->address)) ||
        !copy_json_string(object, "category", place->category, sizeof(place->category)) ||
        !copy_json_string(object, "note", place->note, sizeof(place->note)) ||
        !copy_json_string(object, "source_type", place->source_type, sizeof(place->source_type)) ||
        !copy_json_string(object, "created_at", place->created_at, sizeof(place->created_at)) ||
        !copy_json_string(object, "updated_at", place->updated_at, sizeof(place->updated_at))) {
        return false;
    }
    place->version = json_object_get_int64(version);
    if (strcmp(place->source_type, "SHARED") == 0) {
        struct json_object *share_id = json_object_object_get(object, "source_share_id");
        if (!json_object_is_type(share_id, json_type_int) ||
            json_object_get_int64(share_id) <= 0 ||
            !copy_json_string(object, "shared_by", place->shared_by, sizeof(place->shared_by))) {
            return false;
        }
        place->source_share_id = json_object_get_int64(share_id);
    }
    return true;
}
