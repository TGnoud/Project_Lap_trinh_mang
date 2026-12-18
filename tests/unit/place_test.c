#include "protocol/place.h"
#include "service/place.h"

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

static bool dummy_change_encoder(const PlaceRow *row, const char **payload_json,
                                 int *payload_size, void *context) {
    bool *allow = context;
    if (!*allow) {
        return false;
    }
    static char json_buf[256];
    const int n = snprintf(json_buf, sizeof(json_buf),
                           "{\"id\":\"%s\",\"version\":%lld}", row->id, (long long)row->version);
    *payload_json = json_buf;
    *payload_size = n;
    return n > 0;
}

static void test_update_delete_validation(void) {
    char id[PLACE_UUID_SIZE + 1];
    int64_t expected_version = 0;
    PlacePatch patch;

    struct json_object *payload = json_tokener_parse(
        "{\"place_id\":\"A0000000-0000-4000-8000-000000000001\","
        "\"expected_version\":2,"
        "\"patch\":{\"name\":\"Quán Mới\",\"note\":\"Tầng 2\"}}");
    assert(place_update_request(payload, id, &expected_version, &patch));
    assert(strcmp(id, FIRST) == 0 && expected_version == 2);
    assert(patch.has_name && strcmp(patch.name, "Quán Mới") == 0);
    assert(!patch.has_address && !patch.has_category && patch.has_note);
    assert(strcmp(patch.note, "Tầng 2") == 0);
    json_object_put(payload);

    payload = json_tokener_parse(
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\","
        "\"expected_version\":1,"
        "\"patch\":{\"address\":\"99 HN\",\"category\":\"COFFEE\",\"note\":\"\"}}");
    assert(place_update_request(payload, id, &expected_version, &patch));
    assert(!patch.has_name && patch.has_address && patch.has_category && patch.has_note);
    assert(patch.note_size == 0 && strcmp(patch.category, "COFFEE") == 0);
    json_object_put(payload);

    const char *bad_updates[] = {
        "{}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{},\"extra\":1}",
        "{\"place_id\":\"bad\",\"expected_version\":1,\"patch\":{\"name\":\"A\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":0,\"patch\":{\"name\":\"A\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":-1,\"patch\":{\"name\":\"A\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":\"1\",\"patch\":{\"name\":\"A\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":[]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{\"version\":9}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{\"name\":\"\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{\"address\":\"A\\u0000B\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{\"category\":\"CAFE\"}}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"patch\":{\"note\":123}}",
    };
    for (size_t i = 0; i < sizeof(bad_updates) / sizeof(bad_updates[0]); ++i) {
        payload = json_tokener_parse(bad_updates[i]);
        assert(!place_update_request(payload, id, &expected_version, &patch));
        json_object_put(payload);
    }

    payload = json_tokener_parse(
        "{\"place_id\":\"A0000000-0000-4000-8000-000000000001\",\"expected_version\":3}");
    assert(place_delete_request(payload, id, &expected_version));
    assert(strcmp(id, FIRST) == 0 && expected_version == 3);
    json_object_put(payload);

    const char *bad_deletes[] = {
        "{}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\"}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":0}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"x\":2}",
        "{\"place_id\":\"bad\",\"expected_version\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_deletes) / sizeof(bad_deletes[0]); ++i) {
        payload = json_tokener_parse(bad_deletes[i]);
        assert(!place_delete_request(payload, id, &expected_version));
        json_object_put(payload);
    }

    struct json_object *req_id = json_object_new_string("r-del");
    struct json_object *del_resp = place_delete_response(req_id, FIRST, 4, "2026-12-05T10:00:00Z");
    assert(del_resp != NULL);
    struct json_object *data = json_object_object_get(del_resp, "data");
    assert(strcmp(json_object_get_string(json_object_object_get(data, "place_id")), FIRST) == 0);
    assert(json_object_get_int64(json_object_object_get(data, "version")) == 4);
    assert(strcmp(json_object_get_string(json_object_object_get(data, "deleted_at")),
                  "2026-12-05T10:00:00Z") == 0);
    json_object_put(del_resp);

    struct json_object *conflict_resp = place_conflict_response(req_id, 5);
    assert(conflict_resp != NULL);
    struct json_object *err = json_object_object_get(conflict_resp, "error");
    assert(strcmp(json_object_get_string(json_object_object_get(err, "code")), "CONFLICT") == 0);
    assert(json_object_get_int64(json_object_object_get(err, "current_version")) == 5);
    json_object_put(conflict_resp);
    json_object_put(req_id);
}

static void test_update_delete_storage(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
        " VALUES(1,'alice',X'00',X'00',600000,'2026-12-03T01:00:00Z'),"
        " (2,'bob',X'00',X'00',600000,'2026-12-03T01:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
        " VALUES(10,1,X'01','2026-12-03T01:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'02','2026-12-03T01:00:00Z','2099-01-01T00:00:00Z');"
        "INSERT INTO places(id,owner_id,name,address,category,version,source_type,created_at,updated_at)"
        " VALUES('a0000000-0000-4000-8000-000000000009',2,'Bob Source','HN','FOOD',1,'OWN','t0','t0');"
        "INSERT INTO shares(id,sender_id,recipient_id,source_place_id,source_version,snapshot_json,created_at)"
        " VALUES(77,2,1,'a0000000-0000-4000-8000-000000000009',1,'{}','now');"
        "INSERT INTO places(id,owner_id,name,address,category,note,version,source_type,created_at,updated_at)"
        " VALUES('a0000000-0000-4000-8000-000000000001',1,'Cafe A','HN','COFFEE','old',1,'OWN','t0','t0');"
        "INSERT INTO places(id,owner_id,name,address,category,version,source_type,created_at,updated_at,deleted_at)"
        " VALUES('a0000000-0000-4000-8000-000000000002',1,'Tombstone','HN','FOOD',2,'OWN','t0','t0','del');"
        "INSERT INTO places(id,owner_id,name,address,category,note,version,source_type,source_share_id,shared_by,created_at,updated_at)"
        " VALUES('a0000000-0000-4000-8000-000000000003',1,'Shared','HN','FOOD','',1,'SHARED',77,'bob','t0','t0');") == DB_OK);

    const AccountRequest alice_upd = {
        .connection_id = 1, .user_id = 1, .request_id = "u1", .request_id_size = 2,
        .action = "PLACE.UPDATE",
    };
    const AccountRequest alice_del = {
        .connection_id = 1, .user_id = 1, .request_id = "d1", .request_id_size = 2,
        .action = "PLACE.DELETE",
    };
    const AccountRequest bob_req = {
        .connection_id = 2, .user_id = 2, .request_id = "b1", .request_id_size = 2,
        .action = "PLACE.UPDATE",
    };
    const AccountRequest anon_req = {
        .connection_id = 3, .user_id = 0, .request_id = "a0", .request_id_size = 2,
        .action = "PLACE.UPDATE",
    };

    PlacePatch patch = {
        .has_name = true, .name = "Cafe Moi", .name_size = 8,
        .has_note = true, .note = "Tang 2", .note_size = 6,
    };
    PlaceRow updated;
    int64_t current_version = -1;
    int64_t new_version = -1;
    bool allow_encode = true;

    assert(place_update(db, 0, &anon_req, FIRST, 1, &patch, "t1",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_AUTH_REQUIRED);
    assert(place_update(db, 20, &bob_req, FIRST, 1, &patch, "t1",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_NOT_FOUND);
    assert(place_update(db, 10, &alice_upd, SECOND, 2, &patch, "t1",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_NOT_FOUND);
    assert(place_update(db, 10, &alice_upd, FIRST, 9, &patch, "t1",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_CONFLICT);
    assert(current_version == 1);

    assert(place_update(db, 10, &alice_upd, FIRST, 1, &patch, "t1",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_OK);
    assert(updated.version == 2 && strcmp(updated.name, "Cafe Moi") == 0 &&
           strcmp(updated.address, "HN") == 0 && strcmp(updated.note, "Tang 2") == 0 &&
           strcmp(updated.updated_at, "t1") == 0);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log WHERE place_id='a0000000-0000-4000-8000-000000000001' AND op='UPDATE' AND version=2;") == 1);
    assert(place_update(db, 10, &alice_upd, FIRST, 1, &patch, "t2",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_CONFLICT);
    assert(current_version == 2);

    PlacePatch shared_patch = {
        .has_address = true, .address = "HCM", .address_size = 3,
        .has_category = true, .category = "OTHER",
    };
    assert(place_update(db, 10, &alice_upd, THIRD, 1, &shared_patch, "t2",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_OK);
    assert(updated.version == 2 && strcmp(updated.source_type, "SHARED") == 0 &&
           strcmp(updated.shared_by, "bob") == 0 && updated.source_share_id == 77);

    allow_encode = false;
    assert(place_update(db, 10, &alice_upd, FIRST, 2, &patch, "t3",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_INTERNAL_ERROR);
    allow_encode = true;
    assert(count_rows(db, "SELECT version FROM places WHERE id='a0000000-0000-4000-8000-000000000001';") == 2);

    // Kiểm tra nhánh không khớp CAS ở tầng repository.
    assert(place_update_cas(db, 1, &updated, 99) == DB_CONSTRAINT);
    assert(place_mark_deleted(db, 1, FIRST, 99, 100, "t3") == DB_CONSTRAINT);

    assert(place_delete(db, 0, &anon_req, FIRST, 2, "t3", &new_version, &current_version) == ACCOUNT_AUTH_REQUIRED);
    assert(place_delete(db, 20, &bob_req, FIRST, 2, "t3", &new_version, &current_version) == ACCOUNT_NOT_FOUND);
    assert(place_delete(db, 10, &alice_del, FIRST, 1, "t3", &new_version, &current_version) == ACCOUNT_CONFLICT);
    assert(current_version == 2);
    assert(place_delete(db, 10, &alice_del, FIRST, 2, "t3", &new_version, &current_version) == ACCOUNT_OK);
    assert(new_version == 3);
    assert(count_rows(db, "SELECT COUNT(*) FROM places WHERE id='a0000000-0000-4000-8000-000000000001' AND deleted_at='t3' AND version=3;") == 1);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log WHERE place_id='a0000000-0000-4000-8000-000000000001' AND op='DELETE' AND version=3 AND payload_json IS NULL;") == 1);
    assert(place_delete(db, 10, &alice_del, FIRST, 3, "t4", &new_version, &current_version) == ACCOUNT_NOT_FOUND);

    // Khi audit thất bại, toàn bộ update/delete và change_log phải rollback.
    assert(db_exec(db,
        "CREATE TRIGGER block_audit BEFORE INSERT ON activity_log "
        "WHEN NEW.result_code = 'OK' BEGIN SELECT RAISE(ABORT, 'audit blocked'); END;") == DB_OK);
    assert(place_update(db, 10, &alice_upd, THIRD, 2, &patch, "t4",
                        dummy_change_encoder, &allow_encode, &updated, &current_version) == ACCOUNT_INTERNAL_ERROR);
    assert(place_delete(db, 10, &alice_del, THIRD, 2, "t4", &new_version, &current_version) == ACCOUNT_INTERNAL_ERROR);
    assert(count_rows(db, "SELECT COUNT(*) FROM places WHERE id='a0000000-0000-4000-8000-000000000003' AND version=2 AND deleted_at IS NULL;") == 1);
    db_close(db);

    assert(db_open(":memory:", &db) == 0);
    assert(place_update_cas(db, 1, &updated, 1) == DB_ERROR);
    assert(place_mark_deleted(db, 1, FIRST, 1, 2, "t4") == DB_ERROR);
    db_close(db);
}

static void test_sync_validation(void) {
    int64_t cursor = -1;
    int limit = 0;

    struct json_object *payload = json_tokener_parse("{\"cursor\":0}");
    assert(place_sync_request(payload, &cursor, &limit));
    assert(cursor == 0 && limit == PLACE_DEFAULT_LIMIT);
    json_object_put(payload);

    payload = json_tokener_parse("{\"cursor\":42,\"limit\":50}");
    assert(place_sync_request(payload, &cursor, &limit));
    assert(cursor == 42 && limit == 50);
    json_object_put(payload);

    const char *bad_sync[] = {
        "{}",
        "{\"limit\":10}",
        "{\"cursor\":-1}",
        "{\"cursor\":\"0\"}",
        "{\"cursor\":1.5}",
        "{\"cursor\":true}",
        "{\"cursor\":0,\"limit\":0}",
        "{\"cursor\":0,\"limit\":51}",
        "{\"cursor\":0,\"limit\":\"5\"}",
        "{\"cursor\":0,\"owner_id\":2}",
    };
    for (size_t i = 0; i < sizeof(bad_sync) / sizeof(bad_sync[0]); ++i) {
        payload = json_tokener_parse(bad_sync[i]);
        assert(!place_sync_request(payload, &cursor, &limit));
        json_object_put(payload);
    }
}

static void test_sync_storage_and_budget(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
        " VALUES(1,'alice',X'00',X'00',600000,'2026-12-03T01:00:00Z'),"
        " (2,'bob',X'00',X'00',600000,'2026-12-03T01:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
        " VALUES(10,1,X'01','2026-12-03T01:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'02','2026-12-03T01:00:00Z','2099-01-01T00:00:00Z');") == DB_OK);

    PlaceChangeRow rows[PLACE_MAX_LIMIT + 1];
    size_t count = 99;
    assert(place_sync(db, 0, 1, 0, 10, rows, &count) == ACCOUNT_AUTH_REQUIRED && count == 0);
    assert(place_sync(db, 10, 1, 5, 10, rows, &count) == ACCOUNT_OK && count == 0);

    struct json_object *req_id = json_object_new_string("s0");
    struct json_object *response = NULL;
    assert(place_sync_response(req_id, 5, rows, 0, 10, &response) == ACCOUNT_OK);
    struct json_object *data = json_object_object_get(response, "data");
    assert(json_object_array_length(json_object_object_get(data, "changes")) == 0);
    assert(json_object_get_int64(json_object_object_get(data, "next_cursor")) == 5);
    assert(!json_object_get_boolean(json_object_object_get(data, "has_more")));
    json_object_put(response);

    const AccountRequest alice_create = {
        .connection_id = 1, .user_id = 1, .request_id = "sc", .request_id_size = 2,
        .action = "PLACE.CREATE",
    };
    const AccountRequest alice_upd = {
        .connection_id = 1, .user_id = 1, .request_id = "su", .request_id_size = 2,
        .action = "PLACE.UPDATE",
    };
    const AccountRequest alice_del = {
        .connection_id = 1, .user_id = 1, .request_id = "sd", .request_id_size = 2,
        .action = "PLACE.DELETE",
    };
    const AccountRequest bob_create = {
        .connection_id = 2, .user_id = 2, .request_id = "bc", .request_id_size = 2,
        .action = "PLACE.CREATE",
    };

    PlaceRow p1 = {
        .name = "P1", .name_size = 2, .address = "A1", .address_size = 2,
        .category = "FOOD", .note = "", .note_size = 0, .version = 1,
        .source_type = "OWN", .created_at = "t1", .updated_at = "t1",
    };
    strcpy(p1.id, FIRST);
    assert(place_create(db, 10, &alice_create, &p1, "{\"id\":\"p1\"}", 11) == ACCOUNT_OK);

    PlaceRow b1 = p1;
    strcpy(b1.id, "a0000000-0000-4000-8000-000000000099");
    assert(place_create(db, 20, &bob_create, &b1, "{\"id\":\"b1\"}", 11) == ACCOUNT_OK);

    PlaceRow p2 = p1;
    strcpy(p2.id, SECOND);
    assert(place_create(db, 10, &alice_create, &p2, "{\"id\":\"p2\"}", 11) == ACCOUNT_OK);

    PlacePatch patch = {.has_name = true, .name = "P1-v2", .name_size = 5};
    bool allow = true;
    int64_t current_version = 0;
    int64_t deleted_version = 0;
    assert(place_update(db, 10, &alice_upd, FIRST, 1, &patch, "t2",
                        dummy_change_encoder, &allow, NULL, &current_version) == ACCOUNT_OK);
    assert(place_delete(db, 10, &alice_del, SECOND, 1, "t3",
                        &deleted_version, &current_version) == ACCOUNT_OK);
    assert(deleted_version == 2);

    // Trang 1 (limit=2): có lookahead nên has_more=true, next_cursor bằng seq phần tử thứ 2.
    assert(place_sync(db, 10, 1, 0, 2, rows, &count) == ACCOUNT_OK && count == 3);
    assert(strcmp(rows[0].place_id, FIRST) == 0 && strcmp(rows[0].op, "CREATE") == 0);
    assert(strcmp(rows[1].place_id, SECOND) == 0 && strcmp(rows[1].op, "CREATE") == 0);
    assert(place_sync_response(req_id, 0, rows, count, 2, &response) == ACCOUNT_OK);
    data = json_object_object_get(response, "data");
    struct json_object *changes = json_object_object_get(data, "changes");
    assert(json_object_array_length(changes) == 2);
    const int64_t c1 = json_object_get_int64(json_object_object_get(data, "next_cursor"));
    assert(c1 == rows[1].seq && json_object_get_boolean(json_object_object_get(data, "has_more")));
    json_object_put(response);
    place_changes_free(rows, count);

    // Trang 2 (cursor=c1, limit=2): nhận 2 dòng cuối (UPDATE, DELETE), hết dữ liệu.
    assert(place_sync(db, 10, 1, c1, 2, rows, &count) == ACCOUNT_OK && count == 2);
    assert(strcmp(rows[0].op, "UPDATE") == 0 && rows[0].version == 2);
    assert(strcmp(rows[1].op, "DELETE") == 0 && rows[1].version == 2 && rows[1].payload_json == NULL);
    assert(place_sync_response(req_id, c1, rows, count, 2, &response) == ACCOUNT_OK);
    data = json_object_object_get(response, "data");
    changes = json_object_object_get(data, "changes");
    assert(json_object_array_length(changes) == 2);
    assert(json_object_is_type(
        json_object_object_get(json_object_array_get_idx(changes, 1), "place"), json_type_null));
    const int64_t c2 = json_object_get_int64(json_object_object_get(data, "next_cursor"));
    assert(c2 == rows[1].seq && !json_object_get_boolean(json_object_object_get(data, "has_more")));
    json_object_put(response);
    place_changes_free(rows, count);

    assert(place_sync(db, 10, 1, c2, 2, rows, &count) == ACCOUNT_OK && count == 0);

    // Kiểm tra trần byte 60 KiB khi các change_log có note dài.
    PlaceRow row_tmpl = {
        .name = "x", .name_size = 1, .address = "1", .address_size = 1,
        .category = "FOOD", .source_type = "OWN", .version = 1, .note_size = PLACE_NOTE_MAX,
        .created_at = "2026-12-03T01:00:00Z", .updated_at = "2026-12-03T01:00:00Z",
    };
    strcpy(row_tmpl.id, FIRST);
    memset(row_tmpl.note, '\1', PLACE_NOTE_MAX);
    struct json_object *place_resp = place_get_response(req_id, &row_tmpl);
    size_t large_len = 0;
    const char *large_place = json_object_to_json_string_length(
        json_object_object_get(json_object_object_get(place_resp, "data"), "place"),
        JSON_C_TO_STRING_PLAIN, &large_len);
    assert(large_place != NULL);
    PlaceChangeRow big_rows[6];
    for (size_t i = 0; i < 6; ++i) {
        big_rows[i] = (PlaceChangeRow){
            .seq = (int64_t)(i + 1), .version = 1, .op = "CREATE",
            .created_at = "2026-12-03T01:00:00Z",
            .payload_json = (char *)large_place, .payload_size = (int)large_len,
        };
        assert(snprintf(big_rows[i].place_id, sizeof(big_rows[i].place_id),
                        "a0000000-0000-4000-8000-%012zu", i) == PLACE_UUID_SIZE);
    }
    assert(place_sync_response(req_id, 0, big_rows, 6, 50, &response) == ACCOUNT_OK);
    data = json_object_object_get(response, "data");
    const size_t emitted = json_object_array_length(json_object_object_get(data, "changes"));
    assert(emitted > 0 && emitted < 6 && encoded_size(response) <= PLACE_PAGE_BODY_MAX);
    assert(json_object_get_int64(json_object_object_get(data, "next_cursor")) == (int64_t)emitted);
    assert(json_object_get_boolean(json_object_object_get(data, "has_more")));
    json_object_put(response);

    char huge_id[PLACE_PAGE_BODY_MAX + 1];
    memset(huge_id, 'q', sizeof(huge_id));
    struct json_object *bad_id = json_object_new_string_len(huge_id, PLACE_PAGE_BODY_MAX - 100);
    assert(place_sync_response(bad_id, 0, big_rows, 1, 50, &response) == ACCOUNT_INVALID_PAYLOAD &&
           response == NULL);
    json_object_put(bad_id);
    bad_id = json_object_new_string_len(huge_id, PLACE_PAGE_BODY_MAX);
    assert(place_sync_response(bad_id, 0, big_rows, 0, 50, &response) == ACCOUNT_INVALID_PAYLOAD &&
           response == NULL);
    json_object_put(bad_id);
    json_object_put(place_resp);

    // Kiểm tra từ chối payload_json hỏng trong change_log.
    const PlaceChangeRow bad_rows[] = {
        {.seq = 1, .version = 1, .place_id = "a0000000-0000-4000-8000-000000000001",
         .op = "CREATE", .created_at = "t", .payload_json = "{bad", .payload_size = 4},
        {.seq = 1, .version = 1, .place_id = "a0000000-0000-4000-8000-000000000001",
         .op = "CREATE", .created_at = "t", .payload_json = "[1]", .payload_size = 3},
        {.seq = 1, .version = 1, .place_id = "a0000000-0000-4000-8000-000000000001",
         .op = "CREATE", .created_at = "t", .payload_json = NULL, .payload_size = 0},
        {.seq = 1, .version = 1, .place_id = "a0000000-0000-4000-8000-000000000001",
         .op = "DELETE", .created_at = "t", .payload_json = "{}", .payload_size = 2},
    };
    for (size_t i = 0; i < sizeof(bad_rows) / sizeof(bad_rows[0]); ++i) {
        assert(place_sync_response(req_id, 0, &bad_rows[i], 1, 10, &response) == ACCOUNT_INTERNAL_ERROR &&
               response == NULL);
    }
    json_object_put(req_id);
    db_close(db);

    assert(db_open(":memory:", &db) == 0);
    assert(place_select_changes(db, 1, 0, 10, rows, &count) == DB_ERROR && count == 0);
    assert(place_select_changes(db, 1, 0, 0, rows, &count) == DB_ERROR && count == 0);
    assert(place_sync(db, 1, 1, 0, 0, rows, &count) == ACCOUNT_INVALID_PAYLOAD);
    PlaceRow page_rows[2];
    const PlaceFilter bad_filter = {.limit = 0};
    assert(place_select_page(db, 1, &bad_filter, page_rows, &count) == DB_ERROR);
    assert(place_read(db, 1, 1, NULL, &bad_filter, page_rows, &count) == ACCOUNT_INVALID_PAYLOAD);
    db_close(db);

    // Kiểm tra phòng thủ apply_patch khi gọi trực tiếp service/place với tham số bất hợp lệ.
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db, "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
                       " VALUES(1,'alice',X'01',X'02',1,'2026-12-01T00:00:00Z');"
                       "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
                       " VALUES(1,1,X'03','2026-12-01T00:00:00Z','2099-01-01T00:00:00Z');"
                       "INSERT INTO places(id,owner_id,name,address,category,note,version,created_at,updated_at,source_type)"
                       " VALUES('a0000000-0000-4000-8000-000000000001',1,'A','B','FOOD','',1,'t','t','OWN');") == DB_OK);
    const AccountRequest upd_req = {.connection_id = 1, .user_id = 1, .action = "PLACE.UPDATE"};
    int64_t cur_ver = 0;
    assert(place_update(db, 1, &upd_req, FIRST, 1, NULL, "2026-12-19T00:00:00Z",
                        NULL, NULL, NULL, &cur_ver) == ACCOUNT_INVALID_PAYLOAD);
    const PlacePatch bad_patches[] = {
        {.has_name = true, .name_size = 0},
        {.has_address = true, .address_size = 0},
        {.has_category = true, .category = "BAD"},
        {.has_note = true, .note_size = -1},
    };
    for (size_t i = 0; i < sizeof(bad_patches) / sizeof(bad_patches[0]); ++i) {
        assert(place_update(db, 1, &upd_req, FIRST, 1, &bad_patches[i], "2026-12-19T00:00:00Z",
                            NULL, NULL, NULL, &cur_ver) == ACCOUNT_INVALID_PAYLOAD);
    }
    assert(!place_valid_category(NULL));
    assert(!place_valid_source(NULL));
    db_close(db);
}

int main(void) {
    test_validation();
    test_create_validation();
    test_update_delete_validation();
    test_sync_validation();
    test_scope_and_order();
    test_create_storage();
    test_update_delete_storage();
    test_sync_storage_and_budget();
    test_page_budget();
    return 0;
}
