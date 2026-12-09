#include "repository/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Keep assertions active in both Debug and Release builds.
#undef NDEBUG
#include <assert.h>

static void make_temp_dir(char *pattern) {
    assert(mkdtemp(pattern) != NULL);
}

static void cleanup_db_dir(const char *dir, const char *db_file) {
    static const char *const suffixes[] = {"", "-wal", "-shm"};
    char path[1024];
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        assert(snprintf(path, sizeof(path), "%s/%s%s", dir, db_file, suffixes[i]) < (int)sizeof(path));
        remove(path);
    }
    assert(rmdir(dir) == 0);
}

static int query_int(sqlite3 *db, const char *sql) {
    sqlite3_stmt *statement = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &statement, NULL) == SQLITE_OK);
    assert(sqlite3_step(statement) == SQLITE_ROW);
    const int value = sqlite3_column_int(statement, 0);
    sqlite3_finalize(statement);
    return value;
}

static void query_text(sqlite3 *db, const char *sql, char *out, size_t out_size) {
    sqlite3_stmt *statement = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &statement, NULL) == SQLITE_OK);
    assert(sqlite3_step(statement) == SQLITE_ROW);
    const unsigned char *text = sqlite3_column_text(statement, 0);
    assert(text != NULL);
    assert(snprintf(out, out_size, "%s", (const char *)text) < (int)out_size);
    sqlite3_finalize(statement);
}

static void insert_user(sqlite3 *db, const char *username, DbStatus expected) {
    sqlite3_stmt *statement = NULL;
    assert(sqlite3_prepare_v2(
               db,
               "INSERT INTO users(username, password_salt, password_hash, kdf_iterations, created_at) "
               "VALUES (?1, X'0102', X'0304', 600000, '2026-11-29T00:00:00Z');",
               -1, &statement, NULL) == SQLITE_OK);
    assert(sqlite3_bind_text(statement, 1, username, -1, SQLITE_STATIC) == SQLITE_OK);
    assert(db_map_error(sqlite3_step(statement)) == expected);
    sqlite3_finalize(statement);
}

static void test_migration_fresh_idempotent_and_errors(void) {
    assert(db_map_error(SQLITE_OK) == DB_OK);
    assert(db_map_error(SQLITE_BUSY_SNAPSHOT) == DB_BUSY);
    assert(db_map_error(SQLITE_CONSTRAINT_UNIQUE) == DB_CONSTRAINT);
    assert(db_map_error(SQLITE_ERROR) == DB_ERROR);

    sqlite3 *db = NULL;
    db_close(NULL);
    assert(db_open(NULL, &db) == -1);
    assert(db_open("", &db) == -1);
    assert(db_open("/nonexistent_places_dir/test.db", &db) == -1);

    char dir[] = "/tmp/places_db_XXXXXX";
    make_temp_dir(dir);
    char db_path[1024];
    assert(snprintf(db_path, sizeof(db_path), "%s/places.db", dir) < (int)sizeof(db_path));

    assert(db_open(db_path, &db) == 0 && db != NULL);
    assert(query_int(db, "PRAGMA foreign_keys;") == 1);
    char journal[16];
    query_text(db, "PRAGMA journal_mode;", journal, sizeof(journal));
    assert(strcmp(journal, "wal") == 0);

    int version = -1;
    assert(db_user_version(db, &version) == 0 && version == 0);
    assert(db_migrate(db, NULL) == DB_OK);
    assert(db_user_version(db, &version) == 0 && version == DB_SCHEMA_VERSION);
    assert(query_int(db,
                     "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND "
                     "name IN ('users','sessions','places','friend_requests',"
                     "'friendships','shares','change_log','activity_log');") == 8);

    // Chạy lại migration trên DB đã đúng phiên bản vẫn thành công (idempotent).
    assert(db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db, "PRAGMA user_version = 2;") == DB_OK);
    assert(db_migrate(db, NULL) == DB_ERROR);

    db_close(db);
    cleanup_db_dir(dir, "places.db");
}

static void test_migration_rollback_on_error(void) {
    char dir[] = "/tmp/places_mig_XXXXXX";
    make_temp_dir(dir);
    char db_path[1024];
    char sql_path[1024];
    assert(snprintf(db_path, sizeof(db_path), "%s/places.db", dir) < (int)sizeof(db_path));
    assert(snprintf(sql_path, sizeof(sql_path), "%s/001_init.sql", dir) < (int)sizeof(sql_path));

    sqlite3 *db = NULL;
    assert(db_open(db_path, &db) == 0);
    assert(db_migrate(db, "/nonexistent_places_migrations") == DB_ERROR);

    FILE *sql_file = fopen(sql_path, "wb");
    assert(sql_file != NULL);
    fputs("CREATE TABLE partial_tbl(id INTEGER PRIMARY KEY);\nINVALID SQL HERE;\n", sql_file);
    assert(fclose(sql_file) == 0);

    assert(db_migrate(db, dir) == DB_ERROR);
    int version = -1;
    assert(db_user_version(db, &version) == 0 && version == 0);
    assert(query_int(db,
                     "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='partial_tbl';") == 0);

    db_close(db);
    assert(remove(sql_path) == 0);
    cleanup_db_dir(dir, "places.db");
}

static void test_foreign_keys_and_unique_constraints(void) {
    char dir[] = "/tmp/places_fk_XXXXXX";
    make_temp_dir(dir);
    char db_path[1024];
    assert(snprintf(db_path, sizeof(db_path), "%s/places.db", dir) < (int)sizeof(db_path));

    sqlite3 *db = NULL;
    assert(db_open(db_path, &db) == 0);
    assert(db_migrate(db, NULL) == DB_OK);

    insert_user(db, "alice", DB_OK);
    insert_user(db, "bob", DB_OK);
    insert_user(db, "alice", DB_CONSTRAINT);

    // Khóa ngoại: user_id không tồn tại bị từ chối.
    assert(db_exec(db,
                   "INSERT INTO sessions(user_id, token_hash, created_at, expires_at) "
                   "VALUES (999, X'aa', '2026-11-29T00:00:00Z', '2026-11-30T00:00:00Z');") == DB_CONSTRAINT);
    assert(db_exec(db,
                   "INSERT INTO places(id, owner_id, name, address, category, created_at, updated_at) "
                   "VALUES ('p0', 999, 'X', 'HN', 'COFFEE', '2026-11-29T00:00:00Z', '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);

    // Ràng buộc category, hai bản OWN hợp lệ, shares và bản sao SHARED duy nhất theo (owner, share).
    assert(db_exec(db,
                   "INSERT INTO places(id, owner_id, name, address, category, created_at, updated_at) "
                   "VALUES ('p1', 1, 'Cafe A', 'HN', 'INVALID', '2026-11-29T00:00:00Z', '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);
    assert(db_exec(db,
                   "INSERT INTO places(id, owner_id, name, address, category, created_at, updated_at) "
                   "VALUES ('p1', 1, 'Cafe A', 'HN', 'COFFEE', '2026-11-29T00:00:00Z', '2026-11-29T00:00:00Z'), "
                   "('p2', 1, 'Quan B', 'HN', 'FOOD', '2026-11-29T00:00:00Z', '2026-11-29T00:00:00Z');") == DB_OK);

    assert(db_exec(db,
                   "INSERT INTO shares(sender_id, recipient_id, source_place_id, source_version, snapshot_json, created_at) "
                   "VALUES (1, 2, 'p1', 1, '{}', '2026-11-29T00:00:00Z');") == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO shares(sender_id, recipient_id, source_place_id, source_version, snapshot_json, created_at) "
                   "VALUES (1, 2, 'p1', 1, '{}', '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);

    assert(db_exec(db,
                   "INSERT INTO places(id, owner_id, name, address, category, created_at, updated_at, source_type, source_share_id, shared_by) "
                   "VALUES ('p3', 2, 'Cafe A', 'HN', 'COFFEE', '2026-11-29T00:00:00Z', '2026-11-29T00:00:00Z', 'SHARED', 1, 'alice');") == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO places(id, owner_id, name, address, category, created_at, updated_at, source_type, source_share_id, shared_by) "
                   "VALUES ('p4', 2, 'Cafe A', 'HN', 'COFFEE', '2026-11-29T00:00:00Z', '2026-11-29T00:00:00Z', 'SHARED', 1, 'alice');") == DB_CONSTRAINT);

    // Chặn tự mời, mời chéo khi đang PENDING, và cho phép mời lại sau REJECTED.
    assert(db_exec(db,
                   "INSERT INTO friend_requests(sender_id, recipient_id, user_low, user_high, created_at) "
                   "VALUES (1, 1, 1, 1, '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);
    assert(db_exec(db,
                   "INSERT INTO friend_requests(sender_id, recipient_id, user_low, user_high, created_at) "
                   "VALUES (1, 2, 1, 2, '2026-11-29T00:00:00Z');") == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO friend_requests(sender_id, recipient_id, user_low, user_high, created_at) "
                   "VALUES (2, 1, 1, 2, '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);
    assert(db_exec(db,
                   "UPDATE friend_requests SET status = 'REJECTED', responded_at = '2026-11-29T00:01:00Z' WHERE id = 1;") == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO friend_requests(sender_id, recipient_id, user_low, user_high, created_at) "
                   "VALUES (2, 1, 1, 2, '2026-11-29T00:02:00Z');") == DB_OK);

    // Quan hệ bạn bè chuẩn hóa low < high và bảng change_log / activity_log.
    assert(db_exec(db,
                   "INSERT INTO friendships(user_low, user_high, created_at) "
                   "VALUES (2, 1, '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);
    assert(db_exec(db,
                   "INSERT INTO friendships(user_low, user_high, created_at) "
                   "VALUES (1, 2, '2026-11-29T00:00:00Z');") == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO friendships(user_low, user_high, created_at) "
                   "VALUES (1, 2, '2026-11-29T00:00:00Z');") == DB_CONSTRAINT);
    assert(db_exec(db,
                   "INSERT INTO change_log(owner_id, place_id, version, op, payload_json, created_at) "
                   "VALUES (1, 'p1', 1, 'CREATE', '{}', '2026-11-29T00:00:00Z');") == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO activity_log(created_at, user_id, request_id, connection_id, action, result_code) "
                   "VALUES ('2026-11-29T00:00:00Z', 1, 'req-1', 1, 'PLACE.CREATE', 'OK');") == DB_OK);

    db_close(db);
    cleanup_db_dir(dir, "places.db");
}

static void test_transaction_rollback_commit_and_busy(void) {
    char dir[] = "/tmp/places_tx_XXXXXX";
    make_temp_dir(dir);
    char db_path[1024];
    assert(snprintf(db_path, sizeof(db_path), "%s/places.db", dir) < (int)sizeof(db_path));

    sqlite3 *db1 = NULL;
    sqlite3 *db2 = NULL;
    assert(db_open(db_path, &db1) == 0);
    assert(db_migrate(db1, NULL) == DB_OK);
    assert(db_open(db_path, &db2) == 0);

    // Kiểm tra rollback và commit thủ công.
    assert(db_begin_immediate(db1) == DB_OK);
    insert_user(db1, "carol", DB_OK);
    db_rollback(db1);
    db_rollback(db1);
    assert(query_int(db1, "SELECT COUNT(*) FROM users WHERE username = 'carol';") == 0);

    assert(db_begin_immediate(db1) == DB_OK);
    insert_user(db1, "carol", DB_OK);
    assert(db_commit(db1) == DB_OK);
    assert(query_int(db1, "SELECT COUNT(*) FROM users WHERE username = 'carol';") == 1);

    // Kiểm tra busy timeout 100 ms trả DB_BUSY khi kết nối khác đang giữ khóa ghi.
    assert(db_begin_immediate(db1) == DB_OK);
    assert(db_begin_immediate(db2) == DB_BUSY);
    db_rollback(db1);
    assert(db_begin_immediate(db2) == DB_OK);
    assert(db_commit(db2) == DB_OK);

    db_close(db2);
    db_close(db1);
    cleanup_db_dir(dir, "places.db");
}

int main(void) {
    test_migration_fresh_idempotent_and_errors();
    test_migration_rollback_on_error();
    test_foreign_keys_and_unique_constraints();
    test_transaction_rollback_commit_and_busy();
    return 0;
}
