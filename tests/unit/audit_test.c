#include "repository/db.h"
#include "service/audit.h"
#include "service/place.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern time_t __real_time(time_t *out);
static bool clock_fails;

time_t __wrap_time(time_t *out) {
    if (clock_fails) {
        if (out != NULL) {
            *out = (time_t)-1;
        }
        return (time_t)-1;
    }
    return __real_time(out);
}

static int64_t query_count(sqlite3 *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const int64_t count = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

static void assert_last_row(sqlite3 *db, int64_t expected_user_id, const char *expected_req_id,
                            int64_t expected_conn, const char *expected_action,
                            const char *expected_result) {
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(
               db,
               "SELECT created_at,user_id,request_id,connection_id,action,result_code"
               " FROM activity_log ORDER BY id DESC LIMIT 1;",
               -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const unsigned char *created = sqlite3_column_text(stmt, 0);
    assert(created != NULL && strlen((const char *)created) == ACCOUNT_UTC_SIZE - 1);
    assert(created[4] == '-' && created[7] == '-' && created[10] == 'T' && created[19] == 'Z');
    if (expected_user_id > 0) {
        assert(sqlite3_column_type(stmt, 1) == SQLITE_INTEGER);
        assert(sqlite3_column_int64(stmt, 1) == expected_user_id);
    } else {
        assert(sqlite3_column_type(stmt, 1) == SQLITE_NULL);
    }
    if (expected_req_id != NULL) {
        assert(sqlite3_column_type(stmt, 2) == SQLITE_TEXT);
        assert(strcmp((const char *)sqlite3_column_text(stmt, 2), expected_req_id) == 0);
    } else {
        assert(sqlite3_column_type(stmt, 2) == SQLITE_NULL);
    }
    assert(sqlite3_column_int64(stmt, 3) == expected_conn);
    assert(strcmp((const char *)sqlite3_column_text(stmt, 4), expected_action) == 0);
    assert(strcmp((const char *)sqlite3_column_text(stmt, 5), expected_result) == 0);
    sqlite3_finalize(stmt);
}

static void test_allowlist(void) {
    static const char *const allowed[] = {
        "AUTH.REGISTER", "ACCOUNT.ME", "AUTH.LOGIN", "AUTH.RESUME", "AUTH.LOGOUT",
        "PLACE.LIST", "PLACE.GET", "PLACE.CREATE", "PLACE.UPDATE", "PLACE.DELETE", "SYNC.PULL",
        "FRIEND.REQUEST", "FRIEND.REQUESTS", "FRIEND.RESPOND", "FRIEND.REMOVE", "FRIEND.LIST",
        "SHARE.TAG", "INBOX.LIST", "INBOX.ACK", "SHARE.SAVE",
    };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
        assert(audit_action_allowed(allowed[i]));
    }
    assert(!audit_action_allowed("PING"));
    assert(!audit_action_allowed(""));
    assert(!audit_action_allowed(NULL));
    assert(!audit_action_allowed("UNKNOWN"));
    assert(!audit_action_allowed("AUTH.LOGIN "));
    assert(!audit_action_allowed("{\"password\":\"secret\"}"));
}

static void test_utc_and_storage_error(void) {
    char ts[ACCOUNT_UTC_SIZE];
    assert(account_format_utc((time_t)0, ts));
    assert(strcmp(ts, "1970-01-01T00:00:00Z") == 0);
    assert(account_format_utc((time_t)1797638400, ts));
    assert(strcmp(ts, "2026-12-19T00:00:00Z") == 0);
    assert(!account_format_utc((time_t)-1, ts));

    assert(account_storage_error(DB_BUSY) == ACCOUNT_DB_BUSY);
    assert(account_storage_error(DB_ERROR) == ACCOUNT_INTERNAL_ERROR);
    assert(account_storage_error(DB_CONSTRAINT) == ACCOUNT_INTERNAL_ERROR);
}

static void test_metadata_and_redaction(sqlite3 *db) {
    assert(db_exec(db,
                   "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
                   " VALUES(1,'alice',X'00',X'00',600000,'2026-12-19T00:00:00Z');"
                   "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
                   " VALUES(10,1,X'01','2026-12-19T00:00:00Z','2099-01-01T00:00:00Z');") == DB_OK);

    const AccountRequest ok_req = {
        .connection_id = 7,
        .user_id = 1,
        .request_id = "req-ok-1",
        .request_id_size = 8,
        .action = "PLACE.CREATE",
    };
    assert(account_audit_success(db, &ok_req, "2026-12-19T01:02:03Z") == ACCOUNT_OK);
    assert_last_row(db, 1, "req-ok-1", 7, "PLACE.CREATE", "OK");

    const AccountRequest null_req = {
        .connection_id = 8,
        .user_id = 0,
        .request_id = NULL,
        .request_id_size = 0,
        .action = "AUTH.LOGIN",
    };
    assert(account_reject(db, &null_req, ACCOUNT_INVALID_CREDENTIALS) == ACCOUNT_INVALID_CREDENTIALS);
    assert_last_row(db, 0, NULL, 8, "AUTH.LOGIN", "INVALID_CREDENTIALS");

    const AccountRequest empty_req = {
        .connection_id = 9,
        .user_id = 0,
        .request_id = "",
        .request_id_size = 0,
        .action = "AUTH.RESUME",
    };
    assert(account_reject(db, &empty_req, ACCOUNT_INVALID_PAYLOAD) == ACCOUNT_INVALID_PAYLOAD);
    assert_last_row(db, 0, NULL, 9, "AUTH.RESUME", "VALIDATION_ERROR");

    const AccountRequest ctrl_newline = {
        .connection_id = 10, .user_id = 1, .request_id = "bad\nid", .request_id_size = 6,
        .action = "ACCOUNT.ME",
    };
    assert(account_audit_success(db, &ctrl_newline, "2026-12-19T01:02:04Z") == ACCOUNT_OK);
    assert_last_row(db, 1, "[REDACTED]", 10, "ACCOUNT.ME", "OK");

    const char nul_id[] = {'b', 'a', 'd', '\0', 'i', 'd'};
    const AccountRequest ctrl_nul = {
        .connection_id = 11, .user_id = 1, .request_id = nul_id, .request_id_size = 6,
        .action = "PLACE.LIST",
    };
    assert(account_audit_success(db, &ctrl_nul, "2026-12-19T01:02:05Z") == ACCOUNT_OK);
    assert_last_row(db, 1, "[REDACTED]", 11, "PLACE.LIST", "OK");

    const AccountRequest ctrl_del = {
        .connection_id = 12, .user_id = 1, .request_id = "bad\x7fid", .request_id_size = 6,
        .action = "PLACE.GET",
    };
    assert(account_reject(db, &ctrl_del, ACCOUNT_NOT_FOUND) == ACCOUNT_NOT_FOUND);
    assert_last_row(db, 1, "[REDACTED]", 12, "PLACE.GET", "NOT_FOUND");

    const char raw_json[] = "{\"password\":\"SuperSecret!99\",\"token\":\"deadbeef\"}";
    const AccountRequest json_req = {
        .connection_id = 13, .user_id = 0, .request_id = raw_json,
        .request_id_size = (int)(sizeof(raw_json) - 1), .action = "AUTH.LOGIN",
    };
    assert(account_reject(db, &json_req, ACCOUNT_INVALID_PAYLOAD) == ACCOUNT_INVALID_PAYLOAD);
    assert_last_row(db, 0, "[REDACTED]", 13, "AUTH.LOGIN", "VALIDATION_ERROR");
    assert(query_count(db, "SELECT count(*) FROM activity_log WHERE request_id LIKE '%SuperSecret%'") == 0);

    char max_ok[AUDIT_REQUEST_ID_MAX + 1];
    memset(max_ok, 'b', AUDIT_REQUEST_ID_MAX);
    max_ok[AUDIT_REQUEST_ID_MAX] = '\0';
    const AccountRequest boundary_ok = {
        .connection_id = 14, .user_id = 1, .request_id = max_ok,
        .request_id_size = AUDIT_REQUEST_ID_MAX, .action = "SYNC.PULL",
    };
    assert(account_audit_success(db, &boundary_ok, "2026-12-19T01:02:06Z") == ACCOUNT_OK);
    assert_last_row(db, 1, max_ok, 14, "SYNC.PULL", "OK");

    char too_long[AUDIT_REQUEST_ID_MAX + 2];
    memset(too_long, 'a', AUDIT_REQUEST_ID_MAX + 1);
    too_long[AUDIT_REQUEST_ID_MAX + 1] = '\0';
    const AccountRequest boundary_over = {
        .connection_id = 15, .user_id = 1, .request_id = too_long,
        .request_id_size = AUDIT_REQUEST_ID_MAX + 1, .action = "SYNC.PULL",
    };
    assert(account_reject(db, &boundary_over, ACCOUNT_INVALID_PAYLOAD) == ACCOUNT_INVALID_PAYLOAD);
    assert_last_row(db, 1, "[REDACTED]", 15, "SYNC.PULL", "VALIDATION_ERROR");

    const int64_t before_disallowed = query_count(db, "SELECT count(*) FROM activity_log");
    const AccountRequest ping_req = {
        .connection_id = 16, .user_id = 1, .request_id = "ping-1", .request_id_size = 6,
        .action = "PING",
    };
    assert(account_audit_success(db, &ping_req, "2026-12-19T01:02:07Z") == ACCOUNT_INTERNAL_ERROR);
    assert(account_audit_success(db, NULL, "2026-12-19T01:02:07Z") == ACCOUNT_INTERNAL_ERROR);
    assert(account_reject(db, &ping_req, ACCOUNT_INVALID_PAYLOAD) == ACCOUNT_INVALID_PAYLOAD);
    assert(account_reject(db, NULL, ACCOUNT_INTERNAL_ERROR) == ACCOUNT_INTERNAL_ERROR);
    assert(query_count(db, "SELECT count(*) FROM activity_log") == before_disallowed);
}

static void test_db_and_clock_errors(const char *db_path, sqlite3 *db) {
    const AccountRequest req = {
        .connection_id = 20, .user_id = 1, .request_id = "err-case", .request_id_size = 8,
        .action = "PLACE.CREATE",
    };

    const int64_t before_clock = query_count(db, "SELECT count(*) FROM activity_log");
    clock_fails = true;
    assert(account_reject(db, &req, ACCOUNT_NOT_FOUND) == ACCOUNT_NOT_FOUND);
    clock_fails = false;
    assert(query_count(db, "SELECT count(*) FROM activity_log") == before_clock);

    sqlite3 *empty_db = NULL;
    assert(sqlite3_open(":memory:", &empty_db) == SQLITE_OK);
    assert(account_audit_success(empty_db, &req, "2026-12-19T01:02:08Z") == ACCOUNT_INTERNAL_ERROR);
    assert(account_reject(empty_db, &req, ACCOUNT_NOT_FOUND) == ACCOUNT_NOT_FOUND);
    sqlite3_close(empty_db);

    sqlite3 *locker = NULL;
    assert(db_open(db_path, &locker) == 0);
    assert(db_begin_immediate(locker) == DB_OK);
    sqlite3_busy_timeout(db, 1);
    assert(account_audit_success(db, &req, "2026-12-19T01:02:09Z") == ACCOUNT_DB_BUSY);
    assert(account_reject(db, &req, ACCOUNT_AUTH_REQUIRED) == ACCOUNT_AUTH_REQUIRED);
    db_rollback(locker);
    db_close(locker);
    sqlite3_busy_timeout(db, 5000);

    assert(db_exec(db,
                   "CREATE TRIGGER abort_ok_audit BEFORE INSERT ON activity_log"
                   " WHEN NEW.result_code='OK' BEGIN"
                   "   SELECT RAISE(ABORT,'secret-trigger-msg');"
                   " END;") == DB_OK);
    PlaceRow row = {
        .id = "b0000000-0000-4000-8000-000000000001",
        .name = "Cafe Rollback", .name_size = 13,
        .address = "HN", .address_size = 2,
        .category = "COFFEE",
        .note = "Test", .note_size = 4,
        .version = 1,
        .source_type = "OWN",
        .created_at = "2026-12-19T01:02:10Z",
        .updated_at = "2026-12-19T01:02:10Z",
    };
    const AccountRequest create_req = {
        .connection_id = 21, .user_id = 1, .request_id = "create-rollback",
        .request_id_size = 15, .action = "PLACE.CREATE",
    };
    assert(place_create(db, 10, &create_req, &row, "{}", 2) == ACCOUNT_INTERNAL_ERROR);
    assert(query_count(db, "SELECT count(*) FROM places") == 0);
    assert(query_count(db, "SELECT count(*) FROM change_log") == 0);
    assert(query_count(db, "SELECT count(*) FROM activity_log WHERE request_id='create-rollback'") == 0);
    assert(db_exec(db, "DROP TRIGGER abort_ok_audit;") == DB_OK);
}

int main(void) {
    test_allowlist();
    test_utc_and_storage_error();

    char filename[] = "/tmp/places-audit-unit-XXXXXX";
    const int fd = mkstemp(filename);
    assert(fd >= 0 && close(fd) == 0);

    sqlite3 *db = NULL;
    assert(db_open(filename, &db) == 0 && db_migrate(db, NULL) == DB_OK);
    test_metadata_and_redaction(db);
    test_db_and_clock_errors(filename, db);
    db_close(db);
    assert(unlink(filename) == 0);
    return 0;
}
