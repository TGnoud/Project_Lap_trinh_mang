#include "protocol/share.h"

#include <json-c/json.h>
#include <stdio.h>
#include <string.h>

static bool parse_recipients(struct json_object *array, int64_t recipient_ids[SHARE_MAX_RECIPIENTS],
                             size_t *recipient_count) {
    if (!json_object_is_type(array, json_type_array)) {
        return false;
    }
    const size_t length = json_object_array_length(array);
    if (length == 0 || length > SHARE_MAX_RECIPIENTS) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        struct json_object *entry = json_object_array_get_idx(array, i);
        if (!json_object_is_type(entry, json_type_int)) {
            return false;
        }
        const int64_t uid = json_object_get_int64(entry);
        if (uid < 1) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (recipient_ids[j] == uid) {
                return false;
            }
        }
        recipient_ids[i] = uid;
    }
    *recipient_count = length;
    return true;
}

bool share_tag_parse(struct json_object *payload, char place_id[PLACE_UUID_SIZE + 1],
                     int64_t *expected_version, int64_t recipient_ids[SHARE_MAX_RECIPIENTS],
                     size_t *recipient_count) {
    if (json_object_object_length(payload) != 3) {
        return false;
    }
    struct json_object *pid = json_object_object_get(payload, "place_id");
    struct json_object *ver = json_object_object_get(payload, "expected_version");
    struct json_object *rec = json_object_object_get(payload, "recipient_ids");
    if (!json_object_is_type(pid, json_type_string) ||
        !place_normalize_uuid(json_object_get_string(pid),
                              (size_t)json_object_get_string_len(pid), place_id) ||
        !json_object_is_type(ver, json_type_int)) {
        return false;
    }
    const int64_t version = json_object_get_int64(ver);
    if (version < 1) {
        return false;
    }
    *expected_version = version;
    return parse_recipients(rec, recipient_ids, recipient_count);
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

bool inbox_list_parse(struct json_object *payload, bool *unacked_only, int64_t *after_id,
                      int *limit) {
    *unacked_only = false;
    *after_id = 0;
    *limit = INBOX_DEFAULT_LIMIT;
    json_object_object_foreach(payload, key, value) {
        if (strcmp(key, "unacked_only") == 0) {
            if (!json_object_is_type(value, json_type_boolean)) {
                return false;
            }
            *unacked_only = json_object_get_boolean(value);
        } else if (strcmp(key, "after_id") == 0) {
            if (!positive_id(value, after_id)) {
                return false;
            }
        } else if (strcmp(key, "limit") == 0) {
            if (!json_object_is_type(value, json_type_int)) {
                return false;
            }
            const int64_t parsed = json_object_get_int64(value);
            if (parsed < 1 || parsed > INBOX_MAX_LIMIT) {
                return false;
            }
            *limit = (int)parsed;
        } else {
            return false;
        }
    }
    return true;
}

bool inbox_ack_parse(struct json_object *payload, int64_t *event_id) {
    return json_object_object_length(payload) == 1 &&
           positive_id(json_object_object_get(payload, "event_id"), event_id);
}

bool share_save_parse(struct json_object *payload, int64_t *share_id) {
    return json_object_object_length(payload) == 1 &&
           positive_id(json_object_object_get(payload, "share_id"), share_id);
}

static bool copy_snapshot_str(struct json_object *value, int min_size, int max_size,
                              bool allow_nul, char *output, int *out_size) {
    if (!json_object_is_type(value, json_type_string)) {
        return false;
    }
    const char *text = json_object_get_string(value);
    const int size = json_object_get_string_len(value);
    if (size < min_size || size > max_size || (!allow_nul && strlen(text) != (size_t)size)) {
        return false;
    }
    memcpy(output, text, (size_t)size);
    output[size] = '\0';
    if (out_size != NULL) {
        *out_size = size;
    }
    return true;
}

bool share_snapshot_decode(const char *snapshot_json, int snapshot_size, PlaceRow *row) {
    if (snapshot_json == NULL || snapshot_size <= 0) {
        return false;
    }
    struct json_tokener *tokener = json_tokener_new();
    if (tokener == NULL) {
        return false;
    }
    struct json_object *obj = json_tokener_parse_ex(tokener, snapshot_json, snapshot_size);
    const bool parsed = obj != NULL &&
                        json_tokener_get_error(tokener) == json_tokener_success &&
                        json_tokener_get_parse_end(tokener) == (size_t)snapshot_size &&
                        json_object_is_type(obj, json_type_object);
    json_tokener_free(tokener);
    if (!parsed) {
        json_object_put(obj);
        return false;
    }
    int cat_len = 0;
    const bool valid =
        copy_snapshot_str(json_object_object_get(obj, "name"), 1, PLACE_NAME_MAX, false,
                          row->name, &row->name_size) &&
        copy_snapshot_str(json_object_object_get(obj, "address"), 1, PLACE_ADDRESS_MAX, false,
                          row->address, &row->address_size) &&
        copy_snapshot_str(json_object_object_get(obj, "category"), 1, (int)sizeof(row->category) - 1,
                          false, row->category, &cat_len) &&
        place_valid_category(row->category) &&
        copy_snapshot_str(json_object_object_get(obj, "note"), 0, PLACE_NOTE_MAX, true,
                          row->note, &row->note_size);
    json_object_put(obj);
    return valid;
}

struct json_object *share_snapshot_json(const PlaceRow *row) {
    struct json_object *snapshot = json_object_new_object();
    if (snapshot == NULL ||
        !dispatch_add_field(snapshot, "name",
                            json_object_new_string_len(row->name, row->name_size)) ||
        !dispatch_add_field(snapshot, "address",
                            json_object_new_string_len(row->address, row->address_size)) ||
        !dispatch_add_field(snapshot, "category", json_object_new_string(row->category)) ||
        !dispatch_add_field(snapshot, "note",
                            json_object_new_string_len(row->note, row->note_size))) {
        json_object_put(snapshot);
        return NULL;
    }
    return snapshot;
}

static struct json_object *parse_snapshot(const ShareRow *row) {
    if (row->snapshot_json == NULL || row->snapshot_size <= 0) {
        return NULL;
    }
    struct json_tokener *tokener = json_tokener_new();
    if (tokener == NULL) {
        return NULL;
    }
    struct json_object *obj = json_tokener_parse_ex(
        tokener, row->snapshot_json, row->snapshot_size);
    const bool valid = obj != NULL &&
                       json_tokener_get_error(tokener) == json_tokener_success &&
                       json_tokener_get_parse_end(tokener) == (size_t)row->snapshot_size &&
                       json_object_is_type(obj, json_type_object);
    json_tokener_free(tokener);
    if (!valid) {
        json_object_put(obj);
        return NULL;
    }
    return obj;
}

struct json_object *share_item_json(const ShareRow *row) {
    struct json_object *snapshot = parse_snapshot(row);
    if (snapshot == NULL) {
        return NULL;
    }
    struct json_object *item = json_object_new_object();
    if (item == NULL) {
        json_object_put(snapshot);
        return NULL;
    }
    const bool added_acked = row->acked_at[0] == '\0'
        ? json_object_object_add(item, "acked_at", NULL) == 0
        : dispatch_add_field(item, "acked_at", json_object_new_string(row->acked_at));
    if (!dispatch_add_field(item, "snapshot", snapshot) || !added_acked ||
        !dispatch_add_field(item, "share_id", json_object_new_int64(row->id)) ||
        !dispatch_add_field(item, "event_id", json_object_new_int64(row->id)) ||
        !dispatch_add_field(item, "sender_id", json_object_new_int64(row->sender_id)) ||
        !dispatch_add_field(item, "shared_by", json_object_new_string(row->shared_by)) ||
        !dispatch_add_field(item, "recipient_id", json_object_new_int64(row->recipient_id)) ||
        !dispatch_add_field(item, "source_place_id",
                            json_object_new_string(row->source_place_id)) ||
        !dispatch_add_field(item, "source_version", json_object_new_int64(row->source_version)) ||
        !dispatch_add_field(item, "created_at", json_object_new_string(row->created_at))) {
        json_object_put(item);
        return NULL;
    }
    return item;
}

struct json_object *share_tag_response(struct json_object *id, const ShareRow *rows, size_t count) {
    struct json_object *data = json_object_new_object();
    if (data == NULL) {
        return NULL;
    }
    struct json_object *items = json_object_new_array();
    if (!dispatch_add_field(data, "shares", items)) {
        json_object_put(data);
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        struct json_object *item = share_item_json(&rows[i]);
        if (item == NULL || json_object_array_add(items, item) != 0) {
            json_object_put(item);
            json_object_put(data);
            return NULL;
        }
    }
    return dispatch_success(id, data);
}

static size_t int64_digits(int64_t value) {
    char buffer[32];
    const int n = snprintf(buffer, sizeof(buffer), "%lld", (long long)value);
    return n > 0 ? (size_t)n : 0;
}

static AccountStatus fill_inbox_page(struct json_object *page, struct json_object *data,
                                     struct json_object *items, const ShareRow *rows,
                                     size_t count, size_t limit) {
    size_t body_size;
    if (json_object_to_json_string_length(page, JSON_C_TO_STRING_PLAIN, &body_size) == NULL) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (body_size > INBOX_PAGE_BODY_MAX) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    size_t emitted = 0;
    int64_t last_id = 0;
    while (emitted < count && emitted < limit) {
        struct json_object *item = share_item_json(&rows[emitted]);
        size_t item_size;
        if (item == NULL ||
            json_object_to_json_string_length(item, JSON_C_TO_STRING_PLAIN, &item_size) == NULL) {
            json_object_put(item);
            return ACCOUNT_INTERNAL_ERROR;
        }
        const size_t item_bytes = item_size + (emitted != 0 ? 1 : 0);
        const size_t id_bytes = int64_digits(rows[emitted].id);
        const size_t cursor_bytes =
            emitted + 1 < count && id_bytes > sizeof("null") - 1
                ? id_bytes - (sizeof("null") - 1) : 0;
        if (body_size + item_bytes + cursor_bytes > INBOX_PAGE_BODY_MAX) {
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

AccountStatus inbox_list_response(struct json_object *id, const ShareRow *rows, size_t count,
                                  size_t limit, struct json_object **response) {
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
    const AccountStatus status = fill_inbox_page(page, data, items, rows, count, limit);
    if (status != ACCOUNT_OK) {
        json_object_put(page);
    } else {
        *response = page;
    }
    return status;
}

struct json_object *inbox_ack_response(struct json_object *id, int64_t event_id) {
    struct json_object *data = json_object_new_object();
    if (data == NULL || !dispatch_add_field(data, "event_id", json_object_new_int64(event_id))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

struct json_object *share_tagged_event(const ShareRow *row) {
    struct json_object *snapshot = parse_snapshot(row);
    if (snapshot == NULL) {
        return NULL;
    }
    struct json_object *place_name = json_object_object_get(snapshot, "name");
    if (!json_object_is_type(place_name, json_type_string)) {
        json_object_put(snapshot);
        return NULL;
    }
    struct json_object *data = json_object_new_object();
    if (data == NULL) {
        json_object_put(snapshot);
        return NULL;
    }
    if (!dispatch_add_field(data, "snapshot", snapshot) ||
        !dispatch_add_field(data, "share_id", json_object_new_int64(row->id)) ||
        !dispatch_add_field(data, "shared_by", json_object_new_string(row->shared_by)) ||
        !dispatch_add_field(data, "place_name", json_object_get(place_name)) ||
        !dispatch_add_field(data, "source_place_id", json_object_new_string(row->source_place_id)) ||
        !dispatch_add_field(data, "source_version", json_object_new_int64(row->source_version)) ||
        !dispatch_add_field(data, "created_at", json_object_new_string(row->created_at))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_event("TAGGED_PLACE", row->id, data);
}
