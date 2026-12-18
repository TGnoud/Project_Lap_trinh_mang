#include "protocol/friend.h"

#include <json-c/json.h>
#include <stdio.h>
#include <string.h>

static const char *string_value(struct json_object *value, int *out_len) {
    if (!json_object_is_type(value, json_type_string)) {
        return NULL;
    }
    const char *text = json_object_get_string(value);
    const int length = json_object_get_string_len(value);
    if (strlen(text) != (size_t)length) {
        return NULL;
    }
    if (out_len != NULL) {
        *out_len = length;
    }
    return text;
}

static bool positive_id(struct json_object *value, int64_t *out) {
    if (!json_object_is_type(value, json_type_int)) {
        return false;
    }
    const int64_t parsed = json_object_get_int64(value);
    if (parsed < 1) {
        return false;
    }
    *out = parsed;
    return true;
}

static bool limit_value(struct json_object *value, int *limit) {
    if (!json_object_is_type(value, json_type_int)) {
        return false;
    }
    const int64_t parsed = json_object_get_int64(value);
    if (parsed < 1 || parsed > FRIEND_MAX_LIMIT) {
        return false;
    }
    *limit = (int)parsed;
    return true;
}

bool friend_request_parse(struct json_object *payload, char username[ACCOUNT_USERNAME_MAX + 1]) {
    if (json_object_object_length(payload) != 1) {
        return false;
    }
    int length = 0;
    const char *text = string_value(json_object_object_get(payload, "username"), &length);
    if (text == NULL || !account_valid_username(text, (size_t)length)) {
        return false;
    }
    memcpy(username, text, (size_t)length + 1);
    return true;
}

bool friend_requests_parse(struct json_object *payload, FriendDirection *direction,
                           int64_t *after_id, int *limit) {
    *after_id = 0;
    *limit = FRIEND_DEFAULT_LIMIT;
    bool has_direction = false;
    json_object_object_foreach(payload, key, value) {
        if (strcmp(key, "direction") == 0) {
            const char *dir = string_value(value, NULL);
            if (dir == NULL) {
                return false;
            }
            if (strcmp(dir, "INCOMING") == 0) {
                *direction = FRIEND_DIR_INCOMING;
            } else if (strcmp(dir, "OUTGOING") == 0) {
                *direction = FRIEND_DIR_OUTGOING;
            } else {
                return false;
            }
            has_direction = true;
        } else if (strcmp(key, "after_id") == 0) {
            if (!positive_id(value, after_id)) {
                return false;
            }
        } else if (strcmp(key, "limit") == 0) {
            if (!limit_value(value, limit)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return has_direction;
}

bool friend_respond_parse(struct json_object *payload, int64_t *friend_request_id,
                          FriendDecision *decision) {
    if (json_object_object_length(payload) != 2 ||
        !positive_id(json_object_object_get(payload, "friend_request_id"), friend_request_id)) {
        return false;
    }
    const char *text = string_value(json_object_object_get(payload, "decision"), NULL);
    if (text == NULL) {
        return false;
    }
    if (strcmp(text, "ACCEPT") == 0) {
        *decision = FRIEND_DECISION_ACCEPT;
        return true;
    }
    if (strcmp(text, "REJECT") == 0) {
        *decision = FRIEND_DECISION_REJECT;
        return true;
    }
    return false;
}

bool friend_remove_parse(struct json_object *payload, int64_t *friend_user_id) {
    return json_object_object_length(payload) == 1 &&
           positive_id(json_object_object_get(payload, "friend_user_id"), friend_user_id);
}

bool friend_list_parse(struct json_object *payload, int64_t *after_id, int *limit) {
    *after_id = 0;
    *limit = FRIEND_DEFAULT_LIMIT;
    json_object_object_foreach(payload, key, value) {
        if (strcmp(key, "after_id") == 0) {
            if (!positive_id(value, after_id)) {
                return false;
            }
        } else if (strcmp(key, "limit") == 0) {
            if (!limit_value(value, limit)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

static struct json_object *friend_request_json(const FriendRequestRow *row) {
    struct json_object *item = json_object_new_object();
    if (item == NULL) {
        return NULL;
    }
    const bool added_responded = row->responded_at[0] == '\0'
        ? json_object_object_add(item, "responded_at", NULL) == 0
        : dispatch_add_field(item, "responded_at", json_object_new_string(row->responded_at));
    if (!added_responded ||
        !dispatch_add_field(item, "id", json_object_new_int64(row->id)) ||
        !dispatch_add_field(item, "sender_id", json_object_new_int64(row->sender_id)) ||
        !dispatch_add_field(item, "sender_username", json_object_new_string(row->sender_username)) ||
        !dispatch_add_field(item, "recipient_id", json_object_new_int64(row->recipient_id)) ||
        !dispatch_add_field(item, "recipient_username",
                            json_object_new_string(row->recipient_username)) ||
        !dispatch_add_field(item, "status", json_object_new_string(row->status)) ||
        !dispatch_add_field(item, "created_at", json_object_new_string(row->created_at))) {
        json_object_put(item);
        return NULL;
    }
    return item;
}

struct json_object *friend_request_response(struct json_object *id, const FriendRequestRow *row) {
    struct json_object *data = json_object_new_object();
    if (data == NULL || !dispatch_add_field(data, "request", friend_request_json(row))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

struct json_object *friend_remove_response(struct json_object *id, int64_t friend_user_id) {
    struct json_object *data = json_object_new_object();
    if (data == NULL ||
        !dispatch_add_field(data, "friend_user_id", json_object_new_int64(friend_user_id)) ||
        !dispatch_add_field(data, "removed", json_object_new_boolean(true))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

static struct json_object *friend_json(const FriendRow *row) {
    struct json_object *item = json_object_new_object();
    if (item == NULL ||
        !dispatch_add_field(item, "user_id", json_object_new_int64(row->user_id)) ||
        !dispatch_add_field(item, "username", json_object_new_string(row->username)) ||
        !dispatch_add_field(item, "created_at", json_object_new_string(row->created_at))) {
        json_object_put(item);
        return NULL;
    }
    return item;
}

typedef struct json_object *(*FriendItemEncoder)(const void *row, int64_t *cursor_id);

static struct json_object *encode_request_item(const void *row, int64_t *cursor_id) {
    const FriendRequestRow *req = row;
    *cursor_id = req->id;
    return friend_request_json(req);
}

static struct json_object *encode_friend_item(const void *row, int64_t *cursor_id) {
    const FriendRow *friend_row = row;
    *cursor_id = friend_row->user_id;
    return friend_json(friend_row);
}

static size_t int64_digits(int64_t value) {
    char buffer[32];
    const int n = snprintf(buffer, sizeof(buffer), "%lld", (long long)value);
    return n > 0 ? (size_t)n : 0;
}

static AccountStatus fill_friend_page(struct json_object *page, struct json_object *data,
                                      struct json_object *items, const void *rows, size_t stride,
                                      size_t count, size_t limit, FriendItemEncoder encode_item) {
    size_t body_size;
    if (json_object_to_json_string_length(page, JSON_C_TO_STRING_PLAIN, &body_size) == NULL) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (body_size > FRIEND_PAGE_BODY_MAX) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    const char *cursor = rows;
    size_t emitted = 0;
    int64_t last_id = 0;
    while (emitted < count && emitted < limit) {
        int64_t item_cursor = 0;
        struct json_object *item = encode_item(cursor + emitted * stride, &item_cursor);
        size_t item_size;
        if (item == NULL ||
            json_object_to_json_string_length(item, JSON_C_TO_STRING_PLAIN, &item_size) == NULL) {
            json_object_put(item);
            return ACCOUNT_INTERNAL_ERROR;
        }
        const size_t item_bytes = item_size + (emitted != 0 ? 1 : 0);
        // Body ban đầu có next_cursor:null (4 byte). Nếu còn mục sau, thay null bằng số chữ số của ID.
        const size_t id_bytes = int64_digits(item_cursor);
        const size_t cursor_bytes =
            emitted + 1 < count && id_bytes > sizeof("null") - 1
                ? id_bytes - (sizeof("null") - 1) : 0;
        if (body_size + item_bytes + cursor_bytes > FRIEND_PAGE_BODY_MAX) {
            json_object_put(item);
            break;
        }
        if (json_object_array_add(items, item) != 0) {
            json_object_put(item);
            return ACCOUNT_INTERNAL_ERROR;
        }
        last_id = item_cursor;
        body_size += item_bytes;
        ++emitted;
    }
    if (emitted < count) {
        if (emitted == 0) {
            return ACCOUNT_INVALID_PAYLOAD;
        }
        if (!dispatch_add_field(data, "next_cursor", json_object_new_int64(last_id))) {
            return ACCOUNT_INTERNAL_ERROR;
        }
    }
    return ACCOUNT_OK;
}

static AccountStatus build_friend_page(struct json_object *id, const void *rows, size_t stride,
                                       size_t count, size_t limit, FriendItemEncoder encode_item,
                                       struct json_object **response) {
    *response = NULL;
    struct json_object *data = json_object_new_object();
    if (data == NULL) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    struct json_object *items = json_object_new_array();
    if (!dispatch_add_field(data, "items", items) ||
        json_object_object_add(data, "next_cursor", NULL) != 0) {
        json_object_put(data);
        return ACCOUNT_INTERNAL_ERROR;
    }
    struct json_object *page = dispatch_success(id, data);
    if (page == NULL) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    const AccountStatus status = fill_friend_page(
        page, data, items, rows, stride, count, limit, encode_item);
    if (status != ACCOUNT_OK) {
        json_object_put(page);
    } else {
        *response = page;
    }
    return status;
}

AccountStatus friend_requests_response(struct json_object *id, const FriendRequestRow *rows,
                                       size_t count, size_t limit,
                                       struct json_object **response) {
    return build_friend_page(id, rows, sizeof(rows[0]), count, limit,
                             encode_request_item, response);
}

AccountStatus friend_list_response(struct json_object *id, const FriendRow *rows,
                                   size_t count, size_t limit,
                                   struct json_object **response) {
    return build_friend_page(id, rows, sizeof(rows[0]), count, limit,
                             encode_friend_item, response);
}
