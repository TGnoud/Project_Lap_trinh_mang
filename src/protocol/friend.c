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
            const int64_t parsed = json_object_get_int64(value);
            if (!json_object_is_type(value, json_type_int) || parsed < 1) {
                return false;
            }
            *after_id = parsed;
        } else if (strcmp(key, "limit") == 0) {
            const int64_t parsed = json_object_get_int64(value);
            if (!json_object_is_type(value, json_type_int) || parsed < 1 ||
                parsed > FRIEND_MAX_LIMIT) {
                return false;
            }
            *limit = (int)parsed;
        } else {
            return false;
        }
    }
    return has_direction;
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

static size_t int64_digits(int64_t value) {
    char buffer[32];
    const int n = snprintf(buffer, sizeof(buffer), "%lld", (long long)value);
    return n > 0 ? (size_t)n : 0;
}

static AccountStatus fill_requests_page(struct json_object *page, struct json_object *data,
                                        struct json_object *items, const FriendRequestRow *rows,
                                        size_t count, size_t limit) {
    size_t body_size;
    if (json_object_to_json_string_length(page, JSON_C_TO_STRING_PLAIN, &body_size) == NULL) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (body_size > FRIEND_PAGE_BODY_MAX) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    size_t emitted = 0;
    int64_t last_id = 0;
    while (emitted < count && emitted < limit) {
        struct json_object *item = friend_request_json(&rows[emitted]);
        size_t item_size;
        if (item == NULL ||
            json_object_to_json_string_length(item, JSON_C_TO_STRING_PLAIN, &item_size) == NULL) {
            json_object_put(item);
            return ACCOUNT_INTERNAL_ERROR;
        }
        const size_t item_bytes = item_size + (emitted != 0 ? 1 : 0);
        // Body ban đầu có next_cursor:null (4 byte). Nếu còn mục sau, thay null bằng số chữ số của ID.
        const size_t id_bytes = int64_digits(rows[emitted].id);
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
        last_id = rows[emitted].id;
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

AccountStatus friend_requests_response(struct json_object *id, const FriendRequestRow *rows,
                                       size_t count, size_t limit,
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
    const AccountStatus status = fill_requests_page(page, data, items, rows, count, limit);
    if (status != ACCOUNT_OK) {
        json_object_put(page);
    } else {
        *response = page;
    }
    return status;
}
