#include "protocol/friend.h"
#include "service/friend.h"

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef NDEBUG
#include <assert.h>

static int count_rows(sqlite3 *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const int count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

static size_t encoded_size(struct json_object *object) {
    size_t bytes = 0;
    assert(json_object_to_json_string_length(object, JSON_C_TO_STRING_PLAIN, &bytes) != NULL);
    return bytes;
}

static void test_validation(void) {
    char username[ACCOUNT_USERNAME_MAX + 1];
    struct json_object *payload = json_tokener_parse("{\"username\":\"bob_123\"}");
    assert(friend_request_parse(payload, username) && strcmp(username, "bob_123") == 0);
    json_object_put(payload);

    const char *bad_req[] = {
        "{}",
        "{\"username\":\"ab\"}",
        "{\"username\":\"Alice\"}",
        "{\"username\":\"bob-1\"}",
        "{\"username\":\"bob\\u0000x\"}",
        "{\"username\":123}",
        "{\"username\":\"bob\",\"extra\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_req) / sizeof(bad_req[0]); ++i) {
        payload = json_tokener_parse(bad_req[i]);
        assert(!friend_request_parse(payload, username));
        json_object_put(payload);
    }

    FriendDirection dir = FRIEND_DIR_OUTGOING;
    int64_t after_id = -1;
    int limit = -1;
    payload = json_tokener_parse("{\"direction\":\"INCOMING\"}");
    assert(friend_requests_parse(payload, &dir, &after_id, &limit));
    assert(dir == FRIEND_DIR_INCOMING && after_id == 0 && limit == FRIEND_DEFAULT_LIMIT);
    json_object_put(payload);

    payload = json_tokener_parse("{\"direction\":\"OUTGOING\",\"after_id\":7,\"limit\":50}");
    assert(friend_requests_parse(payload, &dir, &after_id, &limit));
    assert(dir == FRIEND_DIR_OUTGOING && after_id == 7 && limit == 50);
    json_object_put(payload);

    const char *bad_list[] = {
        "{}",
        "{\"limit\":10}",
        "{\"direction\":\"BOTH\"}",
        "{\"direction\":\"in\\u0000\"}",
        "{\"direction\":1}",
        "{\"direction\":\"INCOMING\",\"after_id\":0}",
        "{\"direction\":\"INCOMING\",\"after_id\":\"1\"}",
        "{\"direction\":\"INCOMING\",\"limit\":0}",
        "{\"direction\":\"INCOMING\",\"limit\":51}",
        "{\"direction\":\"INCOMING\",\"limit\":\"5\"}",
        "{\"direction\":\"INCOMING\",\"user_id\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_list) / sizeof(bad_list[0]); ++i) {
        payload = json_tokener_parse(bad_list[i]);
        assert(!friend_requests_parse(payload, &dir, &after_id, &limit));
        json_object_put(payload);
    }

    int64_t req_id = 0;
    FriendDecision decision = FRIEND_DECISION_REJECT;
    payload = json_tokener_parse("{\"friend_request_id\":9,\"decision\":\"ACCEPT\"}");
    assert(friend_respond_parse(payload, &req_id, &decision) &&
           req_id == 9 && decision == FRIEND_DECISION_ACCEPT);
    json_object_put(payload);
    payload = json_tokener_parse("{\"friend_request_id\":10,\"decision\":\"REJECT\"}");
    assert(friend_respond_parse(payload, &req_id, &decision) &&
           req_id == 10 && decision == FRIEND_DECISION_REJECT);
    json_object_put(payload);

    const char *bad_respond[] = {
        "{}",
        "{\"friend_request_id\":1}",
        "{\"friend_request_id\":0,\"decision\":\"ACCEPT\"}",
        "{\"friend_request_id\":\"1\",\"decision\":\"ACCEPT\"}",
        "{\"friend_request_id\":1,\"decision\":\"MAYBE\"}",
        "{\"friend_request_id\":1,\"decision\":\"ACCEPT\\u0000\"}",
        "{\"friend_request_id\":1,\"decision\":1}",
        "{\"friend_request_id\":1,\"decision\":\"ACCEPT\",\"x\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_respond) / sizeof(bad_respond[0]); ++i) {
        payload = json_tokener_parse(bad_respond[i]);
        assert(!friend_respond_parse(payload, &req_id, &decision));
        json_object_put(payload);
    }

    int64_t friend_id = 0;
    payload = json_tokener_parse("{\"friend_user_id\":5}");
    assert(friend_remove_parse(payload, &friend_id) && friend_id == 5);
    json_object_put(payload);
    const char *bad_remove[] = {
        "{}", "{\"friend_user_id\":0}", "{\"friend_user_id\":-1}",
        "{\"friend_user_id\":\"5\"}", "{\"friend_user_id\":5,\"x\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_remove) / sizeof(bad_remove[0]); ++i) {
        payload = json_tokener_parse(bad_remove[i]);
        assert(!friend_remove_parse(payload, &friend_id));
        json_object_put(payload);
    }

    payload = json_tokener_parse("{}");
    assert(friend_list_parse(payload, &after_id, &limit) &&
           after_id == 0 && limit == FRIEND_DEFAULT_LIMIT);
    json_object_put(payload);
    payload = json_tokener_parse("{\"after_id\":3,\"limit\":50}");
    assert(friend_list_parse(payload, &after_id, &limit) && after_id == 3 && limit == 50);
    json_object_put(payload);
    const char *bad_friends[] = {
        "{\"after_id\":0}", "{\"limit\":0}", "{\"limit\":51}", "{\"user_id\":1}",
    };
    for (size_t i = 0; i < sizeof(bad_friends) / sizeof(bad_friends[0]); ++i) {
        payload = json_tokener_parse(bad_friends[i]);
        assert(!friend_list_parse(payload, &after_id, &limit));
        json_object_put(payload);
    }
}

static void test_storage(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
        " VALUES(1,'alice',X'00',X'00',600000,'2026-12-09T00:00:00Z'),"
        " (2,'bob',X'00',X'00',600000,'2026-12-09T00:00:00Z'),"
        " (3,'carol',X'00',X'00',600000,'2026-12-09T00:00:00Z'),"
        " (4,'dave',X'00',X'00',600000,'2026-12-09T00:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
        " VALUES(10,1,X'01','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'02','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (30,3,X'03','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (40,4,X'04','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z');"
        "INSERT INTO friendships(user_low,user_high,created_at)"
        " VALUES(1,4,'2026-12-09T00:00:00Z');"
        "INSERT INTO friend_requests(sender_id,recipient_id,user_low,user_high,status,created_at,responded_at)"
        " VALUES(3,2,2,3,'REJECTED','2026-12-09T00:00:00Z','2026-12-09T00:01:00Z');") == DB_OK);

    const AccountRequest alice_req = {
        .connection_id = 1, .user_id = 1, .request_id = "f1", .request_id_size = 2,
        .action = "FRIEND.REQUEST",
    };
    const AccountRequest bob_req = {
        .connection_id = 2, .user_id = 2, .request_id = "f2", .request_id_size = 2,
        .action = "FRIEND.REQUEST",
    };
    const AccountRequest carol_req = {
        .connection_id = 3, .user_id = 3, .request_id = "f3", .request_id_size = 2,
        .action = "FRIEND.REQUEST",
    };
    const AccountRequest anon_req = {
        .connection_id = 4, .user_id = 0, .request_id = "f0", .request_id_size = 2,
        .action = "FRIEND.REQUEST",
    };

    FriendRequestRow created;
    assert(friend_send_request(db, 0, &anon_req, "bob", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_AUTH_REQUIRED);
    assert(friend_send_request(db, 10, &alice_req, "unknown", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_NOT_FOUND);
    assert(friend_send_request(db, 10, &alice_req, "alice", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_INVALID_PAYLOAD);
    assert(friend_send_request(db, 10, &alice_req, "dave", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_ALREADY_FRIENDS);

    // Alice gửi Bob thành công; gửi trùng và Bob gửi chéo lại đều trả REQUEST_PENDING.
    assert(friend_send_request(db, 10, &alice_req, "bob", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_OK);
    assert(created.id > 0 && created.sender_id == 1 && created.recipient_id == 2);
    assert(strcmp(created.sender_username, "alice") == 0 &&
           strcmp(created.recipient_username, "bob") == 0);
    assert(strcmp(created.status, "PENDING") == 0 && created.responded_at[0] == '\0');
    assert(friend_send_request(db, 10, &alice_req, "bob", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_REQUEST_PENDING);
    assert(friend_send_request(db, 20, &bob_req, "alice", "2026-12-09T01:00:00Z", &created)
           == ACCOUNT_REQUEST_PENDING);

    // Carol từng bị Bob REJECT vẫn có thể gửi lại lời mời PENDING mới.
    assert(friend_send_request(db, 30, &carol_req, "bob", "2026-12-09T01:00:01Z", &created)
           == ACCOUNT_OK);
    assert(friend_send_request(db, 30, &carol_req, "dave", "2026-12-09T01:00:02Z", &created)
           == ACCOUNT_OK);

    FriendRequestRow rows[FRIEND_MAX_LIMIT + 1];
    size_t count = 99;
    assert(friend_list_requests(db, 0, 2, FRIEND_DIR_INCOMING, 0, 10, rows, &count)
           == ACCOUNT_AUTH_REQUIRED && count == 0);

    // Bob có đúng 2 lời mời INCOMING PENDING (REJECTED bị bỏ qua), phân trang limit=1.
    assert(friend_list_requests(db, 20, 2, FRIEND_DIR_INCOMING, 0, 1, rows, &count) == ACCOUNT_OK);
    assert(count == 2 && strcmp(rows[0].sender_username, "alice") == 0);
    assert(friend_list_requests(db, 20, 2, FRIEND_DIR_INCOMING, rows[0].id, 1, rows, &count)
           == ACCOUNT_OK);
    assert(count == 1 && strcmp(rows[0].sender_username, "carol") == 0);
    assert(friend_list_requests(db, 20, 2, FRIEND_DIR_INCOMING, rows[0].id, 1, rows, &count)
           == ACCOUNT_OK && count == 0);

    // Carol xem OUTGOING có cả Bob và Dave.
    assert(friend_list_requests(db, 30, 3, FRIEND_DIR_OUTGOING, 0, 10, rows, &count) == ACCOUNT_OK);
    assert(count == 2 && strcmp(rows[0].recipient_username, "bob") == 0 &&
           strcmp(rows[1].recipient_username, "dave") == 0);

    // Khi audit thất bại, toàn bộ insert lời mời phải rollback.
    assert(db_exec(db,
        "CREATE TRIGGER block_audit BEFORE INSERT ON activity_log "
        "WHEN NEW.result_code = 'OK' BEGIN SELECT RAISE(ABORT, 'audit blocked'); END;") == DB_OK);
    assert(friend_send_request(db, 20, &bob_req, "dave", "2026-12-09T01:00:03Z", &created)
           == ACCOUNT_INTERNAL_ERROR);
    assert(count_rows(db, "SELECT COUNT(*) FROM friend_requests WHERE sender_id=2 AND recipient_id=4;")
           == 0);
    db_close(db);

    assert(db_open(":memory:", &db) == 0);
    bool exists = false;
    int64_t new_id = 0;
    FriendRow frows[5];
    assert(friend_exists(db, 1, 2, &exists) == DB_ERROR);
    assert(friend_insert_request(db, 1, 2, 1, 2, "t", &new_id) == DB_ERROR);
    assert(friend_find_request_for_recipient(db, 1, 2, rows, &exists) == DB_ERROR);
    assert(friend_update_request_status(db, 1, 2, "ACCEPTED", "t") == DB_ERROR);
    assert(friend_insert_friendship(db, 1, 2, "t") == DB_ERROR);
    assert(friend_delete_friendship(db, 1, 2) == DB_ERROR);
    assert(friend_select_requests(db, 1, FRIEND_DIR_INCOMING, 0, 10, rows, &count) == DB_ERROR);
    assert(friend_select_list(db, 1, 0, 10, frows, &count) == DB_ERROR);
    assert(account_find_by_username(db, "alice", &(AccountProfile){0}, &exists) == DB_ERROR);
    db_close(db);
}

static void test_respond_remove_list_storage(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
        "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
        " VALUES(1,'alice',X'00',X'00',600000,'2026-12-09T00:00:00Z'),"
        " (2,'bob',X'00',X'00',600000,'2026-12-09T00:00:00Z'),"
        " (3,'carol',X'00',X'00',600000,'2026-12-09T00:00:00Z'),"
        " (4,'dave',X'00',X'00',600000,'2026-12-09T00:00:00Z');"
        "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
        " VALUES(10,1,X'01','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (20,2,X'02','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (30,3,X'03','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z'),"
        " (40,4,X'04','2026-12-09T00:00:00Z','2099-01-01T00:00:00Z');") == DB_OK);

    const AccountRequest alice_req = {1, 1, "r1", 2, "FRIEND.REQUEST"};
    const AccountRequest alice_resp = {1, 1, "rs1", 3, "FRIEND.RESPOND"};
    const AccountRequest bob_resp = {2, 2, "rs2", 3, "FRIEND.RESPOND"};
    const AccountRequest carol_resp = {3, 3, "rs3", 3, "FRIEND.RESPOND"};
    const AccountRequest dave_req = {4, 4, "r4", 2, "FRIEND.REQUEST"};
    const AccountRequest alice_rem = {1, 1, "rm1", 3, "FRIEND.REMOVE"};
    const AccountRequest anon_req = {9, 0, "a0", 2, "FRIEND.RESPOND"};

    FriendRequestRow req_ab, req_cb, req_db, updated;
    assert(friend_send_request(db, 10, &alice_req, "bob", "t1", &req_ab) == ACCOUNT_OK);
    const AccountRequest carol_req = {3, 3, "r3", 2, "FRIEND.REQUEST"};
    assert(friend_send_request(db, 30, &carol_req, "bob", "t2", &req_cb) == ACCOUNT_OK);
    assert(friend_send_request(db, 40, &dave_req, "bob", "t3", &req_db) == ACCOUNT_OK);

    assert(friend_respond_request(db, 0, &anon_req, req_ab.id, FRIEND_DECISION_ACCEPT, "t4",
                                  &updated) == ACCOUNT_AUTH_REQUIRED);
    assert(friend_respond_request(db, 10, &alice_resp, req_ab.id, FRIEND_DECISION_ACCEPT, "t4",
                                  &updated) == ACCOUNT_NOT_FOUND);
    assert(friend_respond_request(db, 30, &carol_resp, req_ab.id, FRIEND_DECISION_ACCEPT, "t4",
                                  &updated) == ACCOUNT_NOT_FOUND);

    // Từ chối không tạo friendships và chuyển trạng thái để không thể ACCEPT lại.
    assert(friend_respond_request(db, 20, &bob_resp, req_cb.id, FRIEND_DECISION_REJECT, "t4",
                                  &updated) == ACCOUNT_OK);
    assert(strcmp(updated.status, "REJECTED") == 0 && strcmp(updated.responded_at, "t4") == 0);
    assert(friend_respond_request(db, 20, &bob_resp, req_cb.id, FRIEND_DECISION_ACCEPT, "t5",
                                  &updated) == ACCOUNT_INVALID_TRANSITION);

    // Chấp nhận tạo quan hệ đối xứng và hiển thị ở cả hai phía.
    assert(friend_respond_request(db, 20, &bob_resp, req_ab.id, FRIEND_DECISION_ACCEPT, "t5",
                                  &updated) == ACCOUNT_OK);
    assert(strcmp(updated.status, "ACCEPTED") == 0 && strcmp(updated.responded_at, "t5") == 0);
    assert(friend_respond_request(db, 20, &bob_resp, req_ab.id, FRIEND_DECISION_REJECT, "t6",
                                  &updated) == ACCOUNT_INVALID_TRANSITION);

    // Dave gửi Alice và Carol gửi Alice rồi Alice chấp nhận để test phân trang friend_list.
    assert(friend_send_request(db, 40, &dave_req, "alice", "t6", &req_db) == ACCOUNT_OK);
    assert(friend_send_request(db, 30, &carol_req, "alice", "t6", &req_cb) == ACCOUNT_OK);
    assert(friend_respond_request(db, 10, &alice_resp, req_db.id, FRIEND_DECISION_ACCEPT, "t7",
                                  &updated) == ACCOUNT_OK);
    assert(friend_respond_request(db, 10, &alice_resp, req_cb.id, FRIEND_DECISION_ACCEPT, "t8",
                                  &updated) == ACCOUNT_OK);

    FriendRow list[FRIEND_MAX_LIMIT + 1];
    size_t count = 99;
    assert(friend_list(db, 0, 1, 0, 10, list, &count) == ACCOUNT_AUTH_REQUIRED && count == 0);
    assert(friend_list(db, 10, 1, 0, 2, list, &count) == ACCOUNT_OK && count == 3);
    assert(list[0].user_id == 2 && strcmp(list[0].username, "bob") == 0);
    assert(list[1].user_id == 3 && strcmp(list[1].username, "carol") == 0);
    assert(friend_list(db, 10, 1, list[1].user_id, 2, list, &count) == ACCOUNT_OK && count == 1);
    assert(list[0].user_id == 4 && strcmp(list[0].username, "dave") == 0);

    // Kiểm tra hủy kết bạn hai chiều và không còn trong friend_list.
    assert(friend_remove(db, 0, &anon_req, 2, "t9") == ACCOUNT_AUTH_REQUIRED);
    assert(friend_remove(db, 10, &alice_rem, 99, "t9") == ACCOUNT_NOT_FRIENDS);
    assert(friend_remove(db, 10, &alice_rem, 2, "t9") == ACCOUNT_OK);
    assert(friend_remove(db, 10, &alice_rem, 2, "t9") == ACCOUNT_NOT_FRIENDS);
    assert(friend_list(db, 20, 2, 0, 10, list, &count) == ACCOUNT_OK && count == 0);

    // Nhánh DB_CONSTRAINT khi gọi trực tiếp repository.
    assert(friend_update_request_status(db, req_ab.id, 2, "REJECTED", "t9") == DB_CONSTRAINT);
    assert(friend_insert_friendship(db, 1, 3, "t9") == DB_CONSTRAINT);
    assert(friend_delete_friendship(db, 1, 2) == DB_CONSTRAINT);

    // Rollback khi audit thất bại ở ACCEPT và REMOVE.
    FriendRequestRow req_bc;
    const AccountRequest bob_req = {2, 2, "r2", 2, "FRIEND.REQUEST"};
    assert(friend_send_request(db, 20, &bob_req, "carol", "t9", &req_bc) == ACCOUNT_OK);
    assert(db_exec(db,
        "CREATE TRIGGER block_audit BEFORE INSERT ON activity_log "
        "WHEN NEW.result_code = 'OK' BEGIN SELECT RAISE(ABORT, 'audit blocked'); END;") == DB_OK);
    assert(friend_respond_request(db, 30, &carol_resp, req_bc.id, FRIEND_DECISION_ACCEPT, "t10",
                                  &updated) == ACCOUNT_INTERNAL_ERROR);
    assert(count_rows(db, "SELECT COUNT(*) FROM friendships WHERE user_low=2 AND user_high=3;") == 0);
    assert(friend_remove(db, 10, &alice_rem, 3, "t10") == ACCOUNT_INTERNAL_ERROR);
    assert(count_rows(db, "SELECT COUNT(*) FROM friendships WHERE user_low=1 AND user_high=3;") == 1);
    db_close(db);
}

static void test_responses_and_budget(void) {
    struct json_object *id = json_object_new_string("fr-1");
    const FriendRequestRow responded = {
        .id = 42, .sender_id = 1, .recipient_id = 2,
        .sender_username = "alice", .recipient_username = "bob",
        .status = "ACCEPTED", .created_at = "2026-12-09T00:00:00Z",
        .responded_at = "2026-12-09T00:05:00Z",
    };
    struct json_object *resp = friend_request_response(id, &responded);
    assert(resp != NULL);
    struct json_object *req_obj = json_object_object_get(
        json_object_object_get(resp, "data"), "request");
    assert(strcmp(json_object_get_string(json_object_object_get(req_obj, "responded_at")),
                  "2026-12-09T00:05:00Z") == 0);
    json_object_put(resp);

    FriendRequestRow rows[5];
    for (size_t i = 0; i < 5; ++i) {
        rows[i] = (FriendRequestRow){
            .id = (int64_t)(10000 + i),
            .sender_id = (int64_t)(i + 1),
            .recipient_id = 99,
            .sender_username = "01234567890123456789012345678901",
            .recipient_username = "01234567890123456789012345678902",
            .status = "PENDING",
            .created_at = "2026-12-09T00:00:00Z",
        };
    }

    assert(friend_requests_response(id, rows, 3, 2, &resp) == ACCOUNT_OK);
    struct json_object *data = json_object_object_get(resp, "data");
    assert(json_object_array_length(json_object_object_get(data, "items")) == 2);
    assert(json_object_get_int64(json_object_object_get(data, "next_cursor")) == rows[1].id);
    json_object_put(resp);

    assert(friend_requests_response(id, rows, 1, 10, &resp) == ACCOUNT_OK);
    const size_t base_bytes = encoded_size(resp);
    json_object_put(resp);
    json_object_put(id);

    // Đẩy gần sát 60 KiB để 1 mục vừa khít nhưng mục thứ 2 vượt ngân sách.
    const size_t pad_len = FRIEND_PAGE_BODY_MAX - base_bytes;
    char *pad = malloc(pad_len + 100);
    assert(pad != NULL);
    memset(pad, 'x', pad_len + 99);
    struct json_object *tight_id = json_object_new_string_len(pad, (int)pad_len);
    assert(friend_requests_response(tight_id, rows, 2, 10, &resp) == ACCOUNT_OK);
    assert(encoded_size(resp) <= FRIEND_PAGE_BODY_MAX);
    data = json_object_object_get(resp, "data");
    assert(json_object_array_length(json_object_object_get(data, "items")) == 1);
    assert(json_object_get_int64(json_object_object_get(data, "next_cursor")) == rows[0].id);
    json_object_put(resp);
    json_object_put(tight_id);

    // Mục đầu tiên cũng vượt 60 KiB -> ACCOUNT_INVALID_PAYLOAD.
    struct json_object *over_first = json_object_new_string_len(pad, (int)pad_len + 20);
    assert(friend_requests_response(over_first, rows, 1, 10, &resp) == ACCOUNT_INVALID_PAYLOAD &&
           resp == NULL);
    json_object_put(over_first);

    // Ngay cả trang rỗng vượt 60 KiB -> ACCOUNT_INVALID_PAYLOAD.
    struct json_object *over_empty = json_object_new_string_len(pad, FRIEND_PAGE_BODY_MAX);
    assert(friend_requests_response(over_empty, rows, 0, 10, &resp) == ACCOUNT_INVALID_PAYLOAD &&
           resp == NULL);
    json_object_put(over_empty);
    free(pad);

    struct json_object *rid = json_object_new_string("rm-1");
    struct json_object *rem = friend_remove_response(rid, 7);
    assert(rem != NULL);
    struct json_object *rdata = json_object_object_get(rem, "data");
    assert(json_object_get_int64(json_object_object_get(rdata, "friend_user_id")) == 7 &&
           json_object_get_boolean(json_object_object_get(rdata, "removed")));
    json_object_put(rem);

    const FriendRow friends[] = {
        {.user_id = 10001, .username = "01234567890123456789012345678901", .created_at = "t1"},
        {.user_id = 10002, .username = "01234567890123456789012345678902", .created_at = "t2"},
        {.user_id = 10003, .username = "01234567890123456789012345678903", .created_at = "t3"},
    };
    assert(friend_list_response(rid, friends, 3, 2, &resp) == ACCOUNT_OK);
    data = json_object_object_get(resp, "data");
    assert(json_object_array_length(json_object_object_get(data, "items")) == 2);
    assert(json_object_get_int64(json_object_object_get(data, "next_cursor")) == 10002);
    json_object_put(resp);
    json_object_put(rid);

    // Kiểm tra phòng thủ giới hạn limit ở tầng service và repository.
    FriendRequestRow req_rows[2];
    FriendRow fr_rows[2];
    size_t out_count = 99;
    assert(friend_list_requests(NULL, 1, 1, FRIEND_DIR_INCOMING, 0, 0, req_rows, &out_count) ==
               ACCOUNT_INVALID_PAYLOAD && out_count == 0);
    assert(friend_list(NULL, 1, 1, 0, FRIEND_MAX_LIMIT + 1, fr_rows, &out_count) ==
               ACCOUNT_INVALID_PAYLOAD && out_count == 0);
    assert(friend_select_requests(NULL, 1, FRIEND_DIR_INCOMING, 0, -1, req_rows, &out_count) ==
           DB_ERROR);
    assert(friend_select_list(NULL, 1, 0, 0, fr_rows, &out_count) == DB_ERROR);
}

int main(void) {
    test_validation();
    test_storage();
    test_respond_remove_list_storage();
    test_responses_and_budget();
    return 0;
}
