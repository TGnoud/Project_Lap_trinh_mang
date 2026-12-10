#include "protocol/share.h"
#include "service/place.h"

#include <json-c/json.h>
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
