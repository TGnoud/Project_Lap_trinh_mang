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

int main(void) {
    test_validation();
    test_storage();
    test_json();
    return 0;
}
