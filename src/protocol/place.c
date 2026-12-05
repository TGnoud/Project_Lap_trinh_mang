#include "protocol/place.h"

#include <json-c/json.h>
#include <string.h>

static const char *string_value(struct json_object *value) {
    if (!json_object_is_type(value, json_type_string)) {
        return NULL;
    }
    const char *string = json_object_get_string(value);
    return strlen(string) == (size_t)json_object_get_string_len(value) ? string : NULL;
}

static bool uuid_value(struct json_object *value, char id[PLACE_UUID_SIZE + 1]) {
    return json_object_is_type(value, json_type_string) &&
           place_normalize_uuid(json_object_get_string(value),
                                (size_t)json_object_get_string_len(value), id);
}

bool place_list_request(struct json_object *payload, PlaceFilter *filter) {
    *filter = (PlaceFilter){.limit = PLACE_DEFAULT_LIMIT};
    json_object_object_foreach(payload, key, value) {
        if (strcmp(key, "category") == 0) {
            filter->category = string_value(value);
            if (filter->category == NULL || !place_valid_category(filter->category)) {
                return false;
            }
        } else if (strcmp(key, "source_type") == 0) {
            filter->source_type = string_value(value);
            if (filter->source_type == NULL || !place_valid_source(filter->source_type)) {
                return false;
            }
        } else if (strcmp(key, "after_id") == 0) {
            if (!uuid_value(value, filter->after_id)) {
                return false;
            }
        } else if (strcmp(key, "limit") == 0) {
            const int64_t limit = json_object_get_int64(value);
            if (!json_object_is_type(value, json_type_int) || limit < 1 || limit > PLACE_MAX_LIMIT) {
                return false;
            }
            filter->limit = (int)limit;
        } else {
            return false;
        }
    }
    return true;
}

static bool copy_string_field(struct json_object *value, int min_size, int max_size,
                              bool allow_nul, char *output, int *out_size) {
    if (!json_object_is_type(value, json_type_string)) {
        return false;
    }
    const char *text = json_object_get_string(value);
    const int size = json_object_get_string_len(value);
    if (size < min_size || size > max_size ||
        (!allow_nul && strlen(text) != (size_t)size)) {
        return false;
    }
    memcpy(output, text, (size_t)size);
    output[size] = '\0';
    if (out_size != NULL) {
        *out_size = size;
    }
    return true;
}

static bool version_value(struct json_object *value, int64_t *expected_version) {
    if (!json_object_is_type(value, json_type_int)) {
        return false;
    }
    const int64_t version = json_object_get_int64(value);
    if (version < 1) {
        return false;
    }
    *expected_version = version;
    return true;
}

static bool parse_attribute_field(const char *key, struct json_object *value, PlacePatch *patch) {
    if (strcmp(key, "name") == 0) {
        if (!copy_string_field(value, 1, PLACE_NAME_MAX, false, patch->name, &patch->name_size)) {
            return false;
        }
        patch->has_name = true;
    } else if (strcmp(key, "address") == 0) {
        if (!copy_string_field(value, 1, PLACE_ADDRESS_MAX, false,
                               patch->address, &patch->address_size)) {
            return false;
        }
        patch->has_address = true;
    } else if (strcmp(key, "category") == 0) {
        const char *category = string_value(value);
        if (category == NULL || !place_valid_category(category)) {
            return false;
        }
        memcpy(patch->category, category, strlen(category) + 1);
        patch->has_category = true;
    } else if (strcmp(key, "note") == 0) {
        if (!copy_string_field(value, 0, PLACE_NOTE_MAX, true, patch->note, &patch->note_size)) {
            return false;
        }
        patch->has_note = true;
    } else {
        return false;
    }
    return true;
}

bool place_get_request(struct json_object *payload, char id[PLACE_UUID_SIZE + 1]) {
    return json_object_object_length(payload) == 1 &&
           uuid_value(json_object_object_get(payload, "place_id"), id);
}

bool place_create_request(struct json_object *payload, PlaceRow *row) {
    *row = (PlaceRow){.version = 1, .source_type = "OWN"};
    PlacePatch patch = {0};
    bool has_id = false;
    json_object_object_foreach(payload, key, value) {
        if (strcmp(key, "place_id") == 0) {
            if (!uuid_value(value, row->id)) {
                return false;
            }
            has_id = true;
        } else if (!parse_attribute_field(key, value, &patch)) {
            return false;
        }
    }
    if (!has_id || !patch.has_name || !patch.has_address || !patch.has_category) {
        return false;
    }
    memcpy(row->name, patch.name, (size_t)patch.name_size + 1);
    row->name_size = patch.name_size;
    memcpy(row->address, patch.address, (size_t)patch.address_size + 1);
    row->address_size = patch.address_size;
    memcpy(row->category, patch.category, sizeof(row->category));
    if (patch.has_note) {
        memcpy(row->note, patch.note, (size_t)patch.note_size + 1);
        row->note_size = patch.note_size;
    }
    return true;
}

bool place_update_request(struct json_object *payload, char id[PLACE_UUID_SIZE + 1],
                          int64_t *expected_version, PlacePatch *patch) {
    struct json_object *patch_obj = json_object_object_get(payload, "patch");
    if (json_object_object_length(payload) != 3 ||
        !uuid_value(json_object_object_get(payload, "place_id"), id) ||
        !version_value(json_object_object_get(payload, "expected_version"), expected_version) ||
        !json_object_is_type(patch_obj, json_type_object) ||
        json_object_object_length(patch_obj) == 0) {
        return false;
    }
    *patch = (PlacePatch){0};
    json_object_object_foreach(patch_obj, key, value) {
        if (!parse_attribute_field(key, value, patch)) {
            return false;
        }
    }
    return patch->has_name || patch->has_address || patch->has_category || patch->has_note;
}

bool place_delete_request(struct json_object *payload, char id[PLACE_UUID_SIZE + 1],
                          int64_t *expected_version) {
    return json_object_object_length(payload) == 2 &&
           uuid_value(json_object_object_get(payload, "place_id"), id) &&
           version_value(json_object_object_get(payload, "expected_version"), expected_version);
}

static struct json_object *place_json(const PlaceRow *row) {
    struct json_object *place = json_object_new_object();
    if (place == NULL ||
        !dispatch_add_field(place, "id", json_object_new_string(row->id)) ||
        !dispatch_add_field(place, "name", json_object_new_string_len(row->name, row->name_size)) ||
        !dispatch_add_field(place, "address", json_object_new_string_len(row->address, row->address_size)) ||
        !dispatch_add_field(place, "category", json_object_new_string(row->category)) ||
        !dispatch_add_field(place, "note", json_object_new_string_len(row->note, row->note_size)) ||
        !dispatch_add_field(place, "version", json_object_new_int64(row->version)) ||
        !dispatch_add_field(place, "source_type", json_object_new_string(row->source_type)) ||
        !dispatch_add_field(place, "created_at", json_object_new_string(row->created_at)) ||
        !dispatch_add_field(place, "updated_at", json_object_new_string(row->updated_at))) {
        json_object_put(place);
        return NULL;
    }
    if (strcmp(row->source_type, "SHARED") == 0 &&
        (!dispatch_add_field(place, "shared_by", json_object_new_string_len(row->shared_by, row->shared_by_size)) ||
         !dispatch_add_field(place, "source_share_id", json_object_new_int64(row->source_share_id)))) {
        json_object_put(place);
        return NULL;
    }
    return place;
}

struct json_object *place_get_response(struct json_object *id, const PlaceRow *row) {
    struct json_object *data = json_object_new_object();
    if (data == NULL || !dispatch_add_field(data, "place", place_json(row))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

struct json_object *place_delete_response(struct json_object *id, const char *place_id,
                                          int64_t version, const char *deleted_at) {
    struct json_object *data = json_object_new_object();
    if (data == NULL ||
        !dispatch_add_field(data, "place_id", json_object_new_string(place_id)) ||
        !dispatch_add_field(data, "version", json_object_new_int64(version)) ||
        !dispatch_add_field(data, "deleted_at", json_object_new_string(deleted_at))) {
        json_object_put(data);
        return NULL;
    }
    return dispatch_success(id, data);
}

struct json_object *place_conflict_response(struct json_object *id, int64_t current_version) {
    struct json_object *response = dispatch_error(id, "CONFLICT", "Place version conflict");
    if (response == NULL) {
        return NULL;
    }
    struct json_object *error = json_object_object_get(response, "error");
    if (!dispatch_add_field(error, "current_version", json_object_new_int64(current_version))) {
        json_object_put(response);
        return NULL;
    }
    return response;
}

static AccountStatus fill_page(struct json_object *page, struct json_object *data,
                               struct json_object *items, const PlaceRow *rows,
                               size_t count, size_t limit) {
    size_t body_size;
    if (json_object_to_json_string_length(page, JSON_C_TO_STRING_PLAIN, &body_size) == NULL) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    if (body_size > PLACE_PAGE_BODY_MAX) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    size_t emitted = 0;
    struct json_object *last_id = NULL;
    while (emitted < count && emitted < limit) {
        struct json_object *item = place_json(&rows[emitted]);
        size_t item_size;
        size_t id_size;
        struct json_object *item_id = json_object_object_get(item, "id");
        if (item == NULL || json_object_to_json_string_length(item, JSON_C_TO_STRING_PLAIN, &item_size) == NULL ||
            json_object_to_json_string_length(item_id, JSON_C_TO_STRING_PLAIN, &id_size) == NULL) {
            json_object_put(item);
            return ACCOUNT_INTERNAL_ERROR;
        }
        const size_t item_bytes = item_size + (emitted != 0 ? 1 : 0);
        // Body ban đầu có next_cursor:null. Nếu còn mục, thay null bằng UUID đã mã hóa.
        const size_t cursor_bytes = emitted + 1 < count ? id_size - (sizeof("null") - 1) : 0;
        if (body_size + item_bytes + cursor_bytes > PLACE_PAGE_BODY_MAX) {
            json_object_put(item);
            break;
        }
        if (json_object_array_add(items, item) != 0) {
            json_object_put(item);
            return ACCOUNT_INTERNAL_ERROR;
        }
        last_id = item_id;
        body_size += item_bytes;
        ++emitted;
    }
    if (emitted < count) {
        if (emitted == 0) {
            return ACCOUNT_INVALID_PAYLOAD;
        }
        if (!dispatch_add_field(data, "next_cursor", json_object_get(last_id))) {
            return ACCOUNT_INTERNAL_ERROR;
        }
    }
    return ACCOUNT_OK;
}

AccountStatus place_list_response(struct json_object *id, const PlaceRow *rows, size_t count,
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
    const AccountStatus status = fill_page(page, data, items, rows, count, limit);
    if (status != ACCOUNT_OK) {
        json_object_put(page);
    } else {
        *response = page;
    }
    return status;
}
