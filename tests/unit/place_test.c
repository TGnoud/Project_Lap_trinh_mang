#include "protocol/place.h"

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef NDEBUG
#include <assert.h>

static const char FIRST[] = "a0000000-0000-4000-8000-000000000001";
static const char SECOND[] = "a0000000-0000-4000-8000-000000000002";
static const char THIRD[] = "a0000000-0000-4000-8000-000000000003";

static void test_validation(void) {
    PlaceFilter filter;
    char id[PLACE_UUID_SIZE + 1];
    struct json_object *payload = json_tokener_parse("{}");
    assert(place_list_request(payload, &filter));
    assert(filter.limit == 20 && filter.category == NULL && filter.source_type == NULL);
    assert(filter.after_id[0] == '\0');
    assert(!place_get_request(payload, id));
    json_object_put(payload);

    payload = json_tokener_parse("{\"category\":\"COFFEE\",\"source_type\":\"SHARED\",\"limit\":50,"
                                 "\"after_id\":\"A0000000-0000-4000-8000-000000000001\"}");
    assert(place_list_request(payload, &filter) && filter.limit == 50);
    assert(strcmp(filter.category, "COFFEE") == 0 && strcmp(filter.source_type, "SHARED") == 0);
    assert(strcmp(filter.after_id, FIRST) == 0);
    json_object_put(payload);

    payload = json_tokener_parse("{\"place_id\":\"A0000000-0000-4000-8000-000000000002\"}");
    assert(place_get_request(payload, id) && strcmp(id, SECOND) == 0);
    json_object_put(payload);

    const char *bad[] = {
        "{\"limit\":0}", "{\"limit\":51}", "{\"limit\":1.0}", "{\"limit\":true}",
        "{\"limit\":4294967297}", "{\"limit\":null}", "{\"category\":null}",
        "{\"category\":\"COFFEE\\u0000junk\"}", "{\"category\":\"coffee\"}",
        "{\"source_type\":[]}", "{\"source_type\":\"PRIVATE\"}", "{\"after_id\":123}",
        "{\"after_id\":\"a0000000_0000-4000-8000-000000000001\"}",
        "{\"after_id\":\"z0000000-0000-4000-8000-000000000001\"}", "{\"owner_id\":2}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        payload = json_tokener_parse(bad[i]);
        assert(!place_list_request(payload, &filter));
        json_object_put(payload);
    }
}

static void test_scope_and_order(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db, "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
                       " VALUES(1,'alice',X'00',X'00',600000,'2026-12-03T01:00:00Z'),"
                       " (2,'bob',X'00',X'00',600000,'2026-12-03T01:00:00Z');") == DB_OK);
    assert(db_exec(db,
        "INSERT INTO places(id,owner_id,name,address,category,created_at,updated_at,deleted_at) VALUES"
        " ('a0000000-0000-4000-8000-000000000003',1,'C','3','FOOD','now','now',NULL),"
        " ('a0000000-0000-4000-8000-000000000001',1,'A','1','FOOD','now','now',NULL),"
        " ('a0000000-0000-4000-8000-000000000002',1,'B','2','FOOD','now','now','deleted'),"
        " ('a0000000-0000-4000-8000-000000000004',2,'D','4','FOOD','now','now',NULL);") == DB_OK);
    PlaceFilter filter = {.limit = 1, .category = "FOOD", .source_type = "OWN"};
    PlaceRow rows[2];
    size_t count;
    assert(place_select_page(db, 1, &filter, rows, &count) == DB_OK && count == 2);
    assert(strcmp(rows[0].id, FIRST) == 0 && strcmp(rows[1].id, THIRD) == 0);
    strcpy(filter.after_id, SECOND);
    assert(place_select_page(db, 1, &filter, rows, &count) == DB_OK && count == 1);
    assert(strcmp(rows[0].id, THIRD) == 0);
    filter.source_type = "SHARED";
    assert(place_select_page(db, 1, &filter, rows, &count) == DB_OK && count == 0);
    assert(place_select_one(db, 1, FIRST, rows, &count) == DB_OK && count == 1);
    assert(place_select_one(db, 2, FIRST, rows, &count) == DB_OK && count == 0);
    assert(place_select_one(db, 1, SECOND, rows, &count) == DB_OK && count == 0);
    db_close(db);

    assert(db_open(":memory:", &db) == 0);
    assert(place_select_one(db, 1, FIRST, rows, &count) == DB_ERROR);
    assert(place_select_page(db, 1, &filter, rows, &count) == DB_ERROR);
    db_close(db);
}

static size_t encoded_size(struct json_object *object) {
    size_t bytes;
    assert(json_object_to_json_string_length(object, JSON_C_TO_STRING_PLAIN, &bytes) != NULL);
    return bytes;
}

static void test_page_budget(void) {
    PlaceRow rows[6];
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        rows[i] = (PlaceRow){
            .name = "hàng", .name_size = (int)strlen("hàng"), .address = "1", .address_size = 1,
            .category = "FOOD", .source_type = "OWN", .version = 1, .note_size = PLACE_NOTE_MAX,
            .created_at = "2026-12-03T01:00:00Z", .updated_at = "2026-12-03T01:00:00Z",
        };
        assert(snprintf(rows[i].id, sizeof(rows[i].id), "a0000000-0000-4000-8000-%012zu", i)
               == PLACE_UUID_SIZE);
        // Mỗi byte điều khiển được json-c mã hóa thành sáu byte.
        memset(rows[i].note, '\1', PLACE_NOTE_MAX);
    }
    struct json_object *id = json_object_new_string("q");
    struct json_object *response;
    assert(place_list_response(id, rows, 6, 50, &response) == ACCOUNT_OK);
    struct json_object *data = json_object_object_get(response, "data");
    struct json_object *items = json_object_object_get(data, "items");
    const size_t count = json_object_array_length(items);
    assert(count > 0 && count < 6 && encoded_size(response) <= PLACE_PAGE_BODY_MAX);
    assert(strcmp(json_object_get_string(json_object_object_get(data, "next_cursor")),
                  rows[count - 1].id) == 0);
    json_object_put(response);

    assert(place_list_response(id, rows, 2, 1, &response) == ACCOUNT_OK);
    data = json_object_object_get(response, "data");
    assert(json_object_array_length(json_object_object_get(data, "items")) == 1);
    assert(strcmp(json_object_get_string(json_object_object_get(data, "next_cursor")), rows[0].id) == 0);
    json_object_put(response);

    assert(place_list_response(id, rows, 1, 50, &response) == ACCOUNT_OK);
    const size_t extra = PLACE_PAGE_BODY_MAX - encoded_size(response);
    json_object_put(response);
    json_object_put(id);
    char *long_id = malloc(extra + 2);
    assert(long_id != NULL);
    memset(long_id, 'q', extra + 2);
    id = json_object_new_string_len(long_id, (int)extra + 1);
    assert(place_list_response(id, rows, 1, 50, &response) == ACCOUNT_OK);
    assert(encoded_size(response) == PLACE_PAGE_BODY_MAX);
    data = json_object_object_get(response, "data");
    assert(json_object_object_get(data, "next_cursor") == NULL);
    json_object_put(response);
    json_object_put(id);
    id = json_object_new_string_len(long_id, (int)extra + 2);
    assert(place_list_response(id, rows, 1, 50, &response) == ACCOUNT_INVALID_PAYLOAD && response == NULL);
    json_object_put(id);
    free(long_id);
}

int main(void) {
    test_validation();
    test_scope_and_order();
    test_page_budget();
    return 0;
}
