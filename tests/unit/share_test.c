#include "protocol/share.h"
#include "repository/friend.h"
#include "service/share.h"

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef NDEBUG
#include <assert.h>

static const char PLACE_ONE[] = "a0000000-0000-4000-8000-000000000001";
static const char PLACE_DELETED[] = "a0000000-0000-4000-8000-000000000002";

static int count_rows(sqlite3 *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const int count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

typedef struct {
    bool fail_snapshot;
    AccountStatus reply_status;
    size_t captured_count;
    int64_t captured_versions[SHARE_MAX_RECIPIENTS];
    struct json_object *snapshot_obj;
} ShareTestContext;

static bool test_encode_snapshot(const PlaceRow *place, const char **snapshot_json,
                                 int *snapshot_size, void *context) {
    ShareTestContext *ctx = context;
    if (ctx->fail_snapshot) {
        return false;
    }
    json_object_put(ctx->snapshot_obj);
    ctx->snapshot_obj = share_snapshot_json(place);
    size_t len = 0;
    const char *json = json_object_to_json_string_length(
        ctx->snapshot_obj, JSON_C_TO_STRING_PLAIN, &len);
    assert(json != NULL);
    *snapshot_json = json;
    *snapshot_size = (int)len;
    return true;
}

static AccountStatus test_encode_reply(const ShareRow *shares, size_t count, void *context) {
    ShareTestContext *ctx = context;
    ctx->captured_count = count;
    for (size_t i = 0; i < count; ++i) {
        ctx->captured_versions[i] = shares[i].source_version;
    }
    return ctx->reply_status;
}

static void test_validation(void) {
    char place_id[PLACE_UUID_SIZE + 1];
    int64_t expected_version = 0;
    int64_t recipient_ids[SHARE_MAX_RECIPIENTS];
    size_t recipient_count = 0;

    struct json_object *payload = json_tokener_parse(
        "{\"place_id\":\"A0000000-0000-4000-8000-000000000001\","
        "\"expected_version\":3,\"recipient_ids\":[2,5,9]}");
    assert(share_tag_parse(payload, place_id, &expected_version,
                           recipient_ids, &recipient_count));
    assert(strcmp(place_id, PLACE_ONE) == 0 && expected_version == 3);
    assert(recipient_count == 3 && recipient_ids[0] == 2 &&
           recipient_ids[1] == 5 && recipient_ids[2] == 9);
    json_object_put(payload);

    // Đủ 20 recipient_ids vẫn hợp lệ.
    payload = json_object_new_object();
    struct json_object *arr = json_object_new_array();
    for (int i = 1; i <= SHARE_MAX_RECIPIENTS; ++i) {
        assert(json_object_array_add(arr, json_object_new_int64(i)) == 0);
    }
    assert(json_object_object_add(payload, "place_id", json_object_new_string(PLACE_ONE)) == 0);
    assert(json_object_object_add(payload, "expected_version", json_object_new_int64(1)) == 0);
    assert(json_object_object_add(payload, "recipient_ids", arr) == 0);
    assert(share_tag_parse(payload, place_id, &expected_version,
                           recipient_ids, &recipient_count) &&
           recipient_count == SHARE_MAX_RECIPIENTS);
    // Thêm người thứ 21 -> không hợp lệ.
    assert(json_object_array_add(arr, json_object_new_int64(21)) == 0);
    assert(!share_tag_parse(payload, place_id, &expected_version,
                            recipient_ids, &recipient_count));
    json_object_put(payload);

    const char *bad[] = {
        "{}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1}",
        "{\"place_id\":\"bad\",\"expected_version\":1,\"recipient_ids\":[2]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":0,\"recipient_ids\":[2]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":\"1\",\"recipient_ids\":[2]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"recipient_ids\":1}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"recipient_ids\":[]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"recipient_ids\":[\"2\"]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"recipient_ids\":[0]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"recipient_ids\":[2,2]}",
        "{\"place_id\":\"a0000000-0000-4000-8000-000000000001\",\"expected_version\":1,\"recipient_ids\":[2],\"x\":1}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        payload = json_tokener_parse(bad[i]);
        assert(!share_tag_parse(payload, place_id, &expected_version,
                                recipient_ids, &recipient_count));
        json_object_put(payload);
    }
}

static void test_storage(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
        " VALUES(1,'alice',X'00',X'00',600000,'2026-12-10T00:00:00Z'),"
        " (2,'bob',X'00',X'00',600000,'2026-12-10T00:00:00Z'),"
        " (3,'carol',X'00',X'00',600000,'2026-12-10T00:00:00Z'),"
        " (4,'dave',X'00',X'00',600000,'2026-12-10T00:00:00Z'),"
        " (5,'stranger',X'00',X'00',600000,'2026-12-10T00:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
        " VALUES(10,1,X'01','2026-12-10T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'02','2026-12-10T00:00:00Z','2099-01-01T00:00:00Z');"
        "INSERT INTO friendships(user_low,user_high,created_at)"
        " VALUES(1,2,'t0'),(1,3,'t0'),(1,4,'t0');"
        "INSERT INTO places(id,owner_id,name,address,category,note,version,source_type,created_at,updated_at)"
        " VALUES('a0000000-0000-4000-8000-000000000001',1,'Cà phê A','HN','COFFEE','old',1,'OWN','t0','t0');"
        "INSERT INTO places(id,owner_id,name,address,category,version,source_type,created_at,updated_at,deleted_at)"
        " VALUES('a0000000-0000-4000-8000-000000000002',1,'Đã xóa','HN','FOOD',2,'OWN','t0','t0','del');") == DB_OK);

    const AccountRequest alice_tag = {1, 1, "st1", 3, "SHARE.TAG"};
    const AccountRequest bob_tag = {2, 2, "st2", 3, "SHARE.TAG"};
    const AccountRequest anon_tag = {3, 0, "st0", 3, "SHARE.TAG"};
    ShareTestContext ctx = {.reply_status = ACCOUNT_OK};
    int64_t current_version = -1;
    const int64_t bob_only[] = {2};
    const int64_t self_only[] = {1};
    const int64_t mixed_bad[] = {2, 5};
    const int64_t bob_carol[] = {2, 3};
    const int64_t bob_dave[] = {2, 4};

    assert(share_tag(db, 0, &anon_tag, PLACE_ONE, 1, bob_only, 1, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_AUTH_REQUIRED);
    assert(share_tag(db, 20, &bob_tag, PLACE_ONE, 1, self_only, 1, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_NOT_FOUND);
    assert(share_tag(db, 10, &alice_tag, PLACE_DELETED, 2, bob_only, 1, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_NOT_FOUND);
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 9, bob_only, 1, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_CONFLICT && current_version == 1);

    // Tự tag, người lạ hoặc batch lẫn 1 người sai -> NOT_FRIENDS và rollback 0 dòng.
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 1, self_only, 1, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_NOT_FRIENDS);
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 1, mixed_bad, 2, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_NOT_FRIENDS);
    assert(count_rows(db, "SELECT COUNT(*) FROM shares;") == 0);

    // Lỗi ở encoder snapshot / reply -> rollback cả batch.
    ctx.fail_snapshot = true;
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 1, bob_carol, 2, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_INTERNAL_ERROR);
    ctx.fail_snapshot = false;
    ctx.reply_status = ACCOUNT_INVALID_PAYLOAD;
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 1, bob_carol, 2, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_INVALID_PAYLOAD);
    assert(count_rows(db, "SELECT COUNT(*) FROM shares;") == 0);

    // Tag thành công cho [bob, carol] tại v1.
    ctx.reply_status = ACCOUNT_OK;
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 1, bob_carol, 2, "t1",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version) == ACCOUNT_OK);
    assert(ctx.captured_count == 2 && ctx.captured_versions[0] == 1 && ctx.captured_versions[1] == 1);
    assert(count_rows(db, "SELECT COUNT(*) FROM shares WHERE source_version=1;") == 2);

    // Nâng places lên v2 rồi tag [bob, dave] với expected_version=2: Bob nhận share cũ v1, Dave nhận v2.
    assert(db_exec(db,
        "UPDATE places SET name='Cà phê Mới',version=2 WHERE id='a0000000-0000-4000-8000-000000000001';")
        == DB_OK);
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 2, bob_dave, 2, "t2",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version) == ACCOUNT_OK);
    assert(ctx.captured_count == 2 && ctx.captured_versions[0] == 1 && ctx.captured_versions[1] == 2);
    assert(count_rows(db, "SELECT COUNT(*) FROM shares;") == 3);

    // Hủy kết bạn với Bob -> tag lại [bob] hoặc [carol, bob] bị NOT_FRIENDS dù share cũ vẫn còn.
    assert(friend_delete_friendship(db, 1, 2) == DB_OK);
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 2, bob_only, 1, "t3",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_NOT_FRIENDS);

    // Khi audit thất bại, cả dòng mới lẫn batch rollback sạch.
    assert(db_exec(db,
        "CREATE TRIGGER block_audit BEFORE INSERT ON activity_log "
        "WHEN NEW.result_code = 'OK' BEGIN SELECT RAISE(ABORT, 'audit blocked'); END;"
        "INSERT INTO friendships(user_low,user_high,created_at) VALUES(1,5,'t3');") == DB_OK);
    const int64_t five_only[] = {5};
    assert(share_tag(db, 10, &alice_tag, PLACE_ONE, 2, five_only, 1, "t4",
                     test_encode_snapshot, test_encode_reply, &ctx, &current_version)
           == ACCOUNT_INTERNAL_ERROR);
    assert(count_rows(db, "SELECT COUNT(*) FROM shares WHERE recipient_id=5;") == 0);
    json_object_put(ctx.snapshot_obj);
    db_close(db);

    assert(db_open(":memory:", &db) == 0);
    int64_t sid = 0;
    bool found = false;
    ShareRow row = {0};
    assert(share_insert(db, 1, 2, PLACE_ONE, 1, "{}", 2, "t", &sid) == DB_ERROR);
    assert(share_find_by_source_recipient(db, PLACE_ONE, 2, &row, &found) == DB_ERROR);
    db_close(db);
}

static void test_json(void) {
    const PlaceRow place = {
        .name = "Quán A", .name_size = (int)strlen("Quán A"),
        .address = "12 Hà Nội", .address_size = (int)strlen("12 Hà Nội"),
        .category = "FOOD", .note = "a\0b", .note_size = 3,
    };
    struct json_object *snap = share_snapshot_json(&place);
    assert(snap != NULL);
    assert(json_object_get_string_len(json_object_object_get(snap, "note")) == 3);
    json_object_put(snap);

    struct json_object *id = json_object_new_string("sh-1");
    const ShareRow rows[] = {
        {
            .id = 42, .sender_id = 1, .recipient_id = 2, .source_version = 1,
            .shared_by = "alice", .source_place_id = "a0000000-0000-4000-8000-000000000001",
            .created_at = "t1", .acked_at = "",
            .snapshot_json = "{\"name\":\"A\"}", .snapshot_size = 12,
        },
        {
            .id = 43, .sender_id = 1, .recipient_id = 3, .source_version = 1,
            .shared_by = "alice", .source_place_id = "a0000000-0000-4000-8000-000000000001",
            .created_at = "t1", .acked_at = "t2",
            .snapshot_json = "{\"name\":\"A\"}", .snapshot_size = 12,
        },
    };
    struct json_object *resp = share_tag_response(id, rows, 2);
    assert(resp != NULL);
    struct json_object *items = json_object_object_get(
        json_object_object_get(resp, "data"), "shares");
    assert(json_object_array_length(items) == 2);
    struct json_object *first = json_object_array_get_idx(items, 0);
    struct json_object *second = json_object_array_get_idx(items, 1);
    assert(json_object_get_int64(json_object_object_get(first, "share_id")) == 42 &&
           json_object_get_int64(json_object_object_get(first, "event_id")) == 42);
    assert(json_object_is_type(json_object_object_get(first, "acked_at"), json_type_null));
    assert(strcmp(json_object_get_string(json_object_object_get(second, "acked_at")), "t2") == 0);
    json_object_put(resp);

    const ShareRow bad[] = {
        {.id = 1, .sender_id = 1, .recipient_id = 2, .source_version = 1, .shared_by = "a",
         .source_place_id = "a0000000-0000-4000-8000-000000000001", .created_at = "t",
         .snapshot_json = NULL, .snapshot_size = 0},
        {.id = 1, .sender_id = 1, .recipient_id = 2, .source_version = 1, .shared_by = "a",
         .source_place_id = "a0000000-0000-4000-8000-000000000001", .created_at = "t",
         .snapshot_json = "{bad", .snapshot_size = 4},
        {.id = 1, .sender_id = 1, .recipient_id = 2, .source_version = 1, .shared_by = "a",
         .source_place_id = "a0000000-0000-4000-8000-000000000001", .created_at = "t",
         .snapshot_json = "[1]", .snapshot_size = 3},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        assert(share_tag_response(id, &bad[i], 1) == NULL);
    }
    json_object_put(id);

    // Kiểm tra phòng thủ recipient_count = 0 hoặc vượt SHARE_MAX_RECIPIENTS ngay tại tầng service.
    sqlite3 *db = NULL;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    const AccountRequest req = {.connection_id = 1, .user_id = 1, .action = "SHARE.TAG"};
    int64_t cur_ver = 0;
    const int64_t dummy_rec[1] = {2};
    assert(share_tag(db, 1, &req, PLACE_ONE, 1, dummy_rec, 0, "2026-12-19T00:00:00Z",
                     NULL, NULL, NULL, &cur_ver) == ACCOUNT_INVALID_PAYLOAD);
    assert(share_tag(db, 1, &req, PLACE_ONE, 1, dummy_rec, SHARE_MAX_RECIPIENTS + 1,
                     "2026-12-19T00:00:00Z", NULL, NULL, NULL, &cur_ver) == ACCOUNT_INVALID_PAYLOAD);
    db_close(db);
}

static bool test_save_encoder(const PlaceRow *row, const char **payload_json,
                              int *payload_size, void *context) {
    bool *fail = context;
    if (fail != NULL && *fail) {
        return false;
    }
    static char buf[256];
    const int n = snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"name\":\"%s\"}", row->id, row->name);
    *payload_json = buf;
    *payload_size = n;
    return n > 0;
}

static void test_inbox_save_and_push(void) {
    // 1. Parse & decode validation cho INBOX.LIST, INBOX.ACK, SHARE.SAVE, snapshot.
    bool unacked = true;
    int64_t after_id = 99;
    int limit = 0;
    struct json_object *p = json_tokener_parse("{}");
    assert(inbox_list_parse(p, &unacked, &after_id, &limit));
    assert(!unacked && after_id == 0 && limit == INBOX_DEFAULT_LIMIT);
    json_object_put(p);

    p = json_tokener_parse("{\"unacked_only\":true,\"after_id\":5,\"limit\":50}");
    assert(inbox_list_parse(p, &unacked, &after_id, &limit));
    assert(unacked && after_id == 5 && limit == 50);
    json_object_put(p);

    const char *bad_inbox[] = {
        "{\"unacked_only\":1}", "{\"after_id\":0}", "{\"after_id\":\"1\"}",
        "{\"limit\":0}", "{\"limit\":51}", "{\"limit\":\"5\"}", "{\"extra\":true}",
    };
    for (size_t i = 0; i < sizeof(bad_inbox) / sizeof(bad_inbox[0]); ++i) {
        p = json_tokener_parse(bad_inbox[i]);
        assert(!inbox_list_parse(p, &unacked, &after_id, &limit));
        json_object_put(p);
    }

    int64_t eid = 0;
    p = json_tokener_parse("{\"event_id\":42}");
    assert(inbox_ack_parse(p, &eid) && eid == 42);
    json_object_put(p);
    p = json_tokener_parse("{\"event_id\":0}");
    assert(!inbox_ack_parse(p, &eid));
    json_object_put(p);

    int64_t sid = 0;
    p = json_tokener_parse("{\"share_id\":7}");
    assert(share_save_parse(p, &sid) && sid == 7);
    json_object_put(p);
    p = json_tokener_parse("{\"share_id\":-1}");
    assert(!share_save_parse(p, &sid));
    json_object_put(p);

    PlaceRow decoded = {0};
    const char snap_ok[] =
        "{\"name\":\"Cafe\",\"address\":\"12 HN\",\"category\":\"COFFEE\",\"note\":\"a\\u0000b\"}";
    assert(share_snapshot_decode(snap_ok, (int)strlen(snap_ok), &decoded));
    assert(strcmp(decoded.name, "Cafe") == 0 && decoded.note_size == 3 &&
           memcmp(decoded.note, "a\0b", 3) == 0);
    assert(!share_snapshot_decode(NULL, 0, &decoded));
    assert(!share_snapshot_decode("{bad", 4, &decoded));
    const char snap_bad_cat[] = "{\"name\":\"A\",\"address\":\"B\",\"category\":\"NOPE\",\"note\":\"\"}";
    assert(!share_snapshot_decode(snap_bad_cat, (int)strlen(snap_bad_cat), &decoded));

    // 2. Service & repository flow: inbox list, push fetch, ACK idempotent, SHARE.SAVE & GONE.
    sqlite3 *db = NULL;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at) VALUES"
        " (1,'alice',X'01',X'02',1,'2026-12-01T00:00:00Z'),"
        " (2,'bob',X'01',X'02',1,'2026-12-01T00:00:00Z'),"
        " (3,'carol',X'01',X'02',1,'2026-12-01T00:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at) VALUES"
        " (10,1,X'10','2026-12-01T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'20','2026-12-01T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (30,3,X'30','2026-12-01T00:00:00Z','2099-01-01T00:00:00Z');"
        "INSERT INTO places(id,owner_id,name,address,category,note,version,created_at,updated_at,source_type) VALUES"
        " ('a0000000-0000-4000-8000-000000000001',1,'Cafe','12 HN','COFFEE','',1,'t','t','OWN'),"
        " ('a0000000-0000-4000-8000-000000000002',1,'Bistro','13 HN','FOOD','',1,'t','t','OWN');"
        "INSERT INTO shares(id,sender_id,recipient_id,source_place_id,source_version,snapshot_json,created_at) VALUES"
        " (101,1,2,'a0000000-0000-4000-8000-000000000001',1,"
        "  '{\"name\":\"Cafe\",\"address\":\"12 HN\",\"category\":\"COFFEE\",\"note\":\"ok\"}','2026-12-19T00:00:01Z'),"
        " (102,1,2,'a0000000-0000-4000-8000-000000000002',1,"
        "  '{\"name\":\"Bistro\",\"address\":\"13 HN\",\"category\":\"FOOD\",\"note\":\"\"}','2026-12-19T00:00:02Z');"
        ) == DB_OK);

    // Kiểm tra phòng thủ giới hạn limit.
    ShareRow rows[4];
    size_t count = 0;
    assert(share_list_inbox(db, 20, 2, false, 0, 0, rows, &count) == ACCOUNT_INVALID_PAYLOAD);
    assert(share_select_inbox(db, 2, false, 0, -1, rows, &count) == DB_ERROR);
    assert(share_list_inbox(db, 0, 0, false, 0, 10, rows, &count) == ACCOUNT_AUTH_REQUIRED);

    // Bob đọc trang inbox 2 mục và đẩy event tiếp theo chưa ACK là 101.
    assert(share_list_inbox(db, 20, 2, true, 0, 1, rows, &count) == ACCOUNT_OK && count == 2);
    struct json_object *req_id = json_object_new_string("inb-1");
    struct json_object *page = NULL;
    assert(inbox_list_response(req_id, rows, count, 1, &page) == ACCOUNT_OK && page != NULL);
    struct json_object *pdata = json_object_object_get(page, "data");
    assert(json_object_array_length(json_object_object_get(pdata, "items")) == 1);
    assert(json_object_get_int64(json_object_object_get(pdata, "next_cursor")) == 101);
    json_object_put(page);

    struct json_object *ev = share_tagged_event(&rows[0]);
    assert(ev != NULL);
    assert(strcmp(json_object_get_string(json_object_object_get(ev, "type")), "event") == 0);
    assert(json_object_get_int64(json_object_object_get(ev, "event_id")) == 101);
    struct json_object *ev_data = json_object_object_get(ev, "data");
    assert(strcmp(json_object_get_string(json_object_object_get(ev_data, "place_name")), "Cafe") == 0);
    assert(strcmp(json_object_get_string(json_object_object_get(ev_data, "shared_by")), "alice") == 0);
    json_object_put(ev);
    share_rows_free(rows, count);

    ShareRow next_push = {0};
    bool has_push = false;
    assert(share_next_unacked_for_push(db, 20, 2, &next_push, &has_push) == ACCOUNT_OK && has_push &&
           next_push.id == 101);
    share_rows_free(&next_push, 1);

    // ACK: người khác (carol) -> NOT_FOUND; Bob ACK 101 hai lần -> idempotent OK, push kế tiếp sang 102.
    const AccountRequest carol_ack = {.connection_id = 3, .user_id = 3, .action = "INBOX.ACK"};
    const AccountRequest bob_ack = {.connection_id = 2, .user_id = 2, .action = "INBOX.ACK"};
    assert(share_ack(db, 30, &carol_ack, 101, "2026-12-19T00:01:00Z") == ACCOUNT_NOT_FOUND);
    assert(share_ack(db, 0, &bob_ack, 0, "2026-12-19T00:01:00Z") == ACCOUNT_INVALID_PAYLOAD);
    assert(share_ack(db, 20, &bob_ack, 101, "2026-12-19T00:01:00Z") == ACCOUNT_OK);
    assert(share_ack(db, 20, &bob_ack, 101, "2026-12-19T00:02:00Z") == ACCOUNT_OK);
    assert(share_next_unacked_for_push(db, 20, 2, &next_push, &has_push) == ACCOUNT_OK && has_push &&
           next_push.id == 102);
    share_rows_free(&next_push, 1);

    struct json_object *ack_resp = inbox_ack_response(req_id, 101);
    assert(ack_resp != NULL);
    assert(json_object_get_int64(json_object_object_get(json_object_object_get(ack_resp, "data"),
                                                        "event_id")) == 101);
    json_object_put(ack_resp);

    // SHARE.SAVE: carol -> NOT_FOUND; Bob lưu 101 -> tạo bản sao SHARED + change_log; lưu lặp -> trả bản cũ; xóa -> GONE.
    const AccountRequest carol_save = {.connection_id = 3, .user_id = 3, .action = "SHARE.SAVE"};
    const AccountRequest bob_save = {.connection_id = 2, .user_id = 2, .action = "SHARE.SAVE"};
    bool fail_enc = false;
    PlaceRow saved1 = {0}, saved2 = {0};
    assert(share_save(db, 30, &carol_save, 101, "2026-12-19T00:03:00Z",
                      share_snapshot_decode, test_save_encoder, &fail_enc, &saved1) == ACCOUNT_NOT_FOUND);
    assert(share_save(db, 20, &bob_save, 0, "2026-12-19T00:03:00Z",
                      share_snapshot_decode, test_save_encoder, &fail_enc, &saved1) == ACCOUNT_INVALID_PAYLOAD);
    assert(share_save(db, 20, &bob_save, 101, "2026-12-19T00:03:00Z",
                      share_snapshot_decode, test_save_encoder, &fail_enc, &saved1) == ACCOUNT_OK);
    assert(strcmp(saved1.source_type, "SHARED") == 0 && strcmp(saved1.shared_by, "alice") == 0 &&
           saved1.source_share_id == 101 && saved1.version == 1);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log WHERE owner_id=2") == 1);

    // Save lặp trả đúng UUID cũ, không thêm change_log.
    assert(share_save(db, 20, &bob_save, 101, "2026-12-19T00:04:00Z",
                      share_snapshot_decode, test_save_encoder, &fail_enc, &saved2) == ACCOUNT_OK);
    assert(strcmp(saved1.id, saved2.id) == 0);
    assert(count_rows(db, "SELECT COUNT(*) FROM change_log WHERE owner_id=2") == 1);

    // Xóa bản sao rồi save lại -> GONE.
    const AccountRequest bob_del = {.connection_id = 2, .user_id = 2, .action = "PLACE.DELETE"};
    int64_t new_ver = 0, cur_ver = 0;
    assert(place_delete(db, 20, &bob_del, saved1.id, 1, "2026-12-19T00:05:00Z",
                        &new_ver, &cur_ver) == ACCOUNT_OK);
    assert(share_save(db, 20, &bob_save, 101, "2026-12-19T00:06:00Z",
                      share_snapshot_decode, test_save_encoder, &fail_enc, &saved2) == ACCOUNT_GONE);
    assert(strcmp(account_status_code(ACCOUNT_GONE), "GONE") == 0);

    // Kiểm tra inbox_list_response khi vượt trần 60 KiB.
    char *pad = malloc(INBOX_PAGE_BODY_MAX + 1);
    assert(pad != NULL);
    memset(pad, 'x', INBOX_PAGE_BODY_MAX);
    struct json_object *huge_id = json_object_new_string_len(pad, INBOX_PAGE_BODY_MAX);
    assert(inbox_list_response(huge_id, NULL, 0, 10, &page) == ACCOUNT_INVALID_PAYLOAD && page == NULL);
    json_object_put(huge_id);
    free(pad);

    // Snapshot thiếu trường "name" -> share_tagged_event trả NULL.
    const ShareRow bad_ev = {
        .id = 9, .sender_id = 1, .recipient_id = 2, .source_version = 1, .shared_by = "alice",
        .source_place_id = "a0000000-0000-4000-8000-000000000001", .created_at = "t",
        .snapshot_json = "{\"address\":\"A\"}", .snapshot_size = 15,
    };
    assert(share_tagged_event(&bad_ev) == NULL);

    json_object_put(req_id);
    db_close(db);
}

int main(void) {
    test_validation();
    test_storage();
    test_json();
    test_inbox_save_and_push();
    return 0;
}
