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

static void test_create_validation(void) {
    PlaceRow row;
    struct json_object *payload = json_tokener_parse(
        "{\"place_id\":\"A0000000-0000-4000-8000-000000000010\","
        "\"name\":\"Cà phê A\",\"address\":\"12 Hà Nội\",\"category\":\"COFFEE\"}");
    assert(place_create_request(payload, &row));
    assert(strcmp(row.id, "a0000000-0000-4000-8000-000000000010") == 0);
    assert(row.version == 1 && strcmp(row.source_type, "OWN") == 0);
    assert(row.name_size == (int)strlen("Cà phê A") && row.note_size == 0);
    json_object_put(payload);

    char max_name[PLACE_NAME_MAX + 1];
    char max_address[PLACE_ADDRESS_MAX + 1];
    char max_note[PLACE_NOTE_MAX + 1];
    memset(max_name, 'n', PLACE_NAME_MAX);
    max_name[PLACE_NAME_MAX] = '\0';
    memset(max_address, 'a', PLACE_ADDRESS_MAX);
    max_address[PLACE_ADDRESS_MAX] = '\0';
    memset(max_note, 't', PLACE_NOTE_MAX);
    max_note[PLACE_NOTE_MAX] = '\0';

    payload = json_object_new_object();
    assert(json_object_object_add(payload, "place_id", json_object_new_string(FIRST)) == 0);
    assert(json_object_object_add(payload, "name", json_object_new_string(max_name)) == 0);
    assert(json_object_object_add(payload, "address", json_object_new_string(max_address)) == 0);
    assert(json_object_object_add(payload, "category", json_object_new_string("OTHER")) == 0);
    assert(json_object_object_add(payload, "note", json_object_new_string(max_note)) == 0);
    assert(place_create_request(payload, &row));
    assert(row.name_size == PLACE_NAME_MAX && row.address_size == PLACE_ADDRESS_MAX &&
           row.note_size == PLACE_NOTE_MAX);
    json_object_put(payload);

    payload = json_tokener_parse(
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000011\","
        "\"name\":\"Quán\",\"address\":\"HN\",\"category\":\"FOOD\",\"note\":\"ghi\\u0000chú\"}");
    assert(place_create_request(payload, &row) && row.note_size == (int)strlen("ghi") + 1 + (int)strlen("chú"));
    json_object_put(payload);

    const char *bad[] = {
        "{}",
        "{\"name\":\"A\",\"address\":\"B\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"address\":\"B\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"B\"}",
        "{\"place_id\":\"bad\",\"name\":\"A\",\"address\":\"B\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"\",\"address\":\"B\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\\u0000B\",\"address\":\"B\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"\",\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":123,\"category\":\"FOOD\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"B\",\"category\":\"CAFE\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"B\",\"category\":null}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"B\",\"category\":\"FOOD\",\"note\":1}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"B\",\"category\":\"FOOD\",\"owner_id\":2}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"A\",\"address\":\"B\",\"category\":\"FOOD\",\"version\":2}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        payload = json_tokener_parse(bad[i]);
        assert(!place_create_request(payload, &row));
        json_object_put(payload);
    }

    char over_note[PLACE_NOTE_MAX + 2];
    memset(over_note, 'x', PLACE_NOTE_MAX + 1);
    over_note[PLACE_NOTE_MAX + 1] = '\0';
    payload = json_object_new_object();
    assert(json_object_object_add(payload, "place_id", json_object_new_string(FIRST)) == 0);
    assert(json_object_object_add(payload, "name", json_object_new_string("A")) == 0);
    assert(json_object_object_add(payload, "address", json_object_new_string("B")) == 0);
    assert(json_object_object_add(payload, "category", json_object_new_string("FOOD")) == 0);
    assert(json_object_object_add(payload, "note", json_object_new_string(over_note)) == 0);
    assert(!place_create_request(payload, &row));
    json_object_put(payload);
}

static int count_rows(sqlite3 *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const int count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

static void test_create_storage(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
        " VALUES(1,'alice',X'00',X'00',600000,'2026-12-03T01:00:00Z'),"
        " (2,'bob',X'00',X'00',600000,'2026-12-03T01:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
        " VALUES(10,1,X'01','2026-12-03T01:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'02','2026-12-03T01:00:00Z','2099-01-01T00:00:00Z');"
        "INSERT INTO places(id,owner_id,name,address,category,created_at,updated_at,deleted_at)"
        " VALUES('a0000000-0000-4000-8000-000000000002',1,'T','HN','FOOD','now','now','deleted');") == DB_OK);

    PlaceRow row = {
        .name = "Cafe A", .name_size = 6, .address = "HN", .address_size = 2,
        .category = "COFFEE", .note = "n", .note_size = 1, .version = 1,
        .source_type = "OWN", .created_at = "2026-12-05T00:00:00Z",
        .updated_at = "2026-12-05T00:00:00Z",
    };
    strcpy(row.id, FIRST);
    const AccountRequest alice_req = {
        .connection_id = 1, .user_id = 1, .request_id = "c1", .request_id_size = 2,
        .action = "PLACE.CREATE",
    };
    const AccountRequest bob_req = {
        .connection_id = 2, .user_id = 2, .request_id = "c2", .request_id_size = 2,
        .action = "PLACE.CREATE",
    };
    const AccountRequest anon_req = {
        .connection_id = 3, .user_id = 0, .request_id = "c0", .request_id_size = 2,
        .action = "PLACE.CREATE",
    };

    assert(place_create(db, 0, &anon_req, &row, "{}", 2) == ACCOUNT_AUTH_REQUIRED);
    assert(place_create(db, 10, &alice_req, &row, "{\"id\":\"first\"}", 14) == ACCOUNT_OK);
    assert(count_rows(db, "SELECT COUNT(*) FROM places WHERE owner_id=1 AND deleted_at IS NULL;") == 1);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log WHERE owner_id=1 AND op='CREATE';") == 1);
    assert(count_rows(db, "SELECT COUNT(*) FROM activity_log WHERE request_id='c1' AND result_code='OK';") == 1);

    // Tạo lại cùng ID hoặc trùng tombstone hoặc trùng ID của người khác đều trả ID_CONFLICT.
    assert(place_create(db, 10, &alice_req, &row, "{}", 2) == ACCOUNT_ID_CONFLICT);
    assert(place_create(db, 20, &bob_req, &row, "{}", 2) == ACCOUNT_ID_CONFLICT);
    strcpy(row.id, SECOND);
    assert(place_create(db, 10, &alice_req, &row, "{}", 2) == ACCOUNT_ID_CONFLICT);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log;") == 1);

    // Khi ghi audit thất bại, toàn bộ mutation places và change_log phải rollback.
    assert(db_exec(db,
        "CREATE TRIGGER block_audit BEFORE INSERT ON activity_log "
        "WHEN NEW.result_code = 'OK' BEGIN SELECT RAISE(ABORT, 'audit blocked'); END;") == DB_OK);
    strcpy(row.id, THIRD);
    assert(place_create(db, 10, &alice_req, &row, "{}", 2) == ACCOUNT_INTERNAL_ERROR);
    assert(count_rows(db, "SELECT COUNT(*) FROM places WHERE id='a0000000-0000-4000-8000-000000000003';") == 0);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log;") == 1);
    db_close(db);

    assert(db_open(":memory:", &db) == 0);
    assert(place_insert_own(db, 1, &row) == DB_ERROR);
    assert(place_insert_change(db, 1, row.id, 1, "CREATE", NULL, 0, row.created_at) == DB_ERROR);
    db_close(db);
}

int main(void) {
    test_validation();
    test_create_validation();
    test_scope_and_order();
    test_create_storage();
    test_page_budget();
    return 0;
}
