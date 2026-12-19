#include "repository/db.h"
#include "repository/share.h"
#include "service/account.h"
#include "service/place.h"
#include "service/session.h"
#include "service/share.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

static bool stub_change_ok(const PlaceRow *row, const char **payload_json,
                           int *payload_size, void *context) {
    (void)row;
    (void)context;
    *payload_json = "{}";
    *payload_size = 2;
    return true;
}

static bool stub_change_fail(const PlaceRow *row, const char **payload_json,
                             int *payload_size, void *context) {
    (void)row;
    (void)payload_json;
    (void)payload_size;
    (void)context;
    return false;
}

static bool stub_snap_ok(const PlaceRow *place, const char **snap_json,
                         int *snap_size, void *context) {
    (void)place;
    (void)context;
    *snap_json = "{\"name\":\"Cafe\",\"address\":\"HN\",\"category\":\"COFFEE\",\"note\":\"\"}";
    *snap_size = (int)strlen(*snap_json);
    return true;
}

static bool stub_snap_empty(const PlaceRow *place, const char **snap_json,
                            int *snap_size, void *context) {
    (void)place;
    (void)context;
    *snap_json = "";
    *snap_size = 0;
    return true;
}

static AccountStatus stub_tag_reply_ok(const ShareRow *shares, size_t count, void *context) {
    (void)shares;
    (void)count;
    (void)context;
    return ACCOUNT_OK;
}

static bool stub_decode_ok(const char *json, int size, PlaceRow *row) {
    (void)json;
    (void)size;
    snprintf(row->name, sizeof(row->name), "Cafe");
    row->name_size = 4;
    snprintf(row->address, sizeof(row->address), "HN");
    row->address_size = 2;
    snprintf(row->category, sizeof(row->category), "COFFEE");
    row->note[0] = '\0';
    row->note_size = 0;
    return true;
}

static bool stub_decode_fail(const char *json, int size, PlaceRow *row) {
    (void)json;
    (void)size;
    (void)row;
    return false;
}

static void test_db_error_paths(void) {
    // 1. Corrupt non-SQLite file makes PRAGMA journal_mode = WAL fail inside db_open().
    char bad_db[] = "/tmp/places-corrupt-XXXXXX";
    const int fd = mkstemp(bad_db);
    assert(fd >= 0);
    const char garbage[] = "not a sqlite database header at all";
    assert(write(fd, garbage, sizeof(garbage)) == (ssize_t)sizeof(garbage));
    assert(close(fd) == 0);
    sqlite3 *db = NULL;
    assert(db_open(bad_db, &db) == -1 && db == NULL);
    assert(unlink(bad_db) == 0);

    // 2. db_migrate path overflow (>= 1024 bytes) and oversized 001_init.sql (> 1 MiB).
    assert(db_open(":memory:", &db) == 0);
    char long_dir[1100];
    memset(long_dir, 'a', sizeof(long_dir) - 1);
    long_dir[sizeof(long_dir) - 1] = '\0';
    assert(db_migrate(db, long_dir) == DB_ERROR);

    char tmp_dir[] = "/tmp/places-migdir-XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);
    char sql_path[256];
    assert(snprintf(sql_path, sizeof(sql_path), "%s/001_init.sql", tmp_dir) > 0);
    FILE *fp = fopen(sql_path, "wb");
    assert(fp != NULL);
    assert(fseek(fp, 1024 * 1024 + 16, SEEK_SET) == 0);
    assert(fputc('\n', fp) != EOF);
    assert(fclose(fp) == 0);
    assert(db_migrate(db, tmp_dir) == DB_ERROR);
    assert(unlink(sql_path) == 0);
    assert(rmdir(tmp_dir) == 0);
    db_close(db);
}

static void test_account_and_session_error_paths(void) {
    sqlite3 *empty_db = NULL;
    assert(sqlite3_open(":memory:", &empty_db) == SQLITE_OK);

    AccountProfile profile = {0};
    const AccountRequest me_anon = {
        .connection_id = 1, .user_id = 0, .request_id = "me-0", .request_id_size = 4,
        .action = "ACCOUNT.ME",
    };
    const AccountRequest me_valid = {
        .connection_id = 1, .user_id = 1, .request_id = "me-1", .request_id_size = 4,
        .action = "ACCOUNT.ME",
    };
    assert(account_me(empty_db, &me_anon, &profile) == ACCOUNT_AUTH_REQUIRED);
    assert(account_me(empty_db, &me_valid, &profile) == ACCOUNT_INTERNAL_ERROR);

    SessionRecord sess = {0};
    char token[SESSION_TOKEN_SIZE + 1] = {0};
    unsigned char digest[SESSION_SECRET_SIZE] = {1};
    const AccountRequest login_req = {
        .connection_id = 1, .user_id = 0, .request_id = "l1", .request_id_size = 2,
        .action = "AUTH.LOGIN",
    };
    const AccountRequest resume_req = {
        .connection_id = 1, .user_id = 0, .request_id = "r1", .request_id_size = 2,
        .action = "AUTH.RESUME",
    };
    const AccountRequest logout_req = {
        .connection_id = 1, .user_id = 1, .request_id = "o1", .request_id_size = 2,
        .action = "AUTH.LOGOUT",
    };
    assert(session_check(empty_db, 1, 1) == ACCOUNT_INTERNAL_ERROR);
    assert(session_login(empty_db, &login_req, "alice", "secret123", 9, &sess, token) ==
           ACCOUNT_INTERNAL_ERROR);
    assert(session_resume(empty_db, &resume_req, digest, &sess) == ACCOUNT_INTERNAL_ERROR);
    assert(session_logout(empty_db, &logout_req, 1) == ACCOUNT_INTERNAL_ERROR);
    sqlite3_close(empty_db);

    sqlite3 *db = NULL;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
                   " VALUES(1,'alice',X'00',X'00',600000,'2026-12-19T00:00:00Z');"
                   "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
                   " VALUES(10,1,X'0100000000000000000000000000000000000000000000000000000000000000',"
                   " '2026-12-19T00:00:00Z','2099-01-01T00:00:00Z');") == DB_OK);

    // account_me: missing user -> NOT_FOUND; clock failure -> INTERNAL_ERROR.
    const AccountRequest me_missing = {
        .connection_id = 1, .user_id = 999, .request_id = "me-miss", .request_id_size = 7,
        .action = "ACCOUNT.ME",
    };
    assert(account_me(db, &me_missing, &profile) == ACCOUNT_NOT_FOUND);

    clock_fails = true;
    assert(account_me(db, &me_valid, &profile) == ACCOUNT_INTERNAL_ERROR);
    assert(session_resume(db, &resume_req, digest, &sess) == ACCOUNT_INTERNAL_ERROR);
    clock_fails = false;

    // account_register: trigger raising ABORT (non-constraint DB error) -> INTERNAL_ERROR.
    assert(db_exec(db,
                   "CREATE TRIGGER fail_user_insert BEFORE INSERT ON users BEGIN"
                   "  SELECT RAISE(ABORT,'user insert blocked');"
                   "END;") == DB_OK);
    const AccountRequest reg_req = {
        .connection_id = 1, .user_id = 0, .request_id = "reg-err", .request_id_size = 7,
        .action = "AUTH.REGISTER",
    };
    assert(account_register(db, &reg_req, "bob", 3, "secret123", 9, &profile) ==
           ACCOUNT_INTERNAL_ERROR);
    db_close(db);
}

static void test_place_error_paths(void) {
    sqlite3 *empty_db = NULL;
    assert(sqlite3_open(":memory:", &empty_db) == SQLITE_OK);
    PlaceRow out_rows[2];
    size_t count = 0;
    assert(place_read(empty_db, 10, 1, "a0000000-0000-4000-8000-000000000001", NULL,
                      out_rows, &count) == ACCOUNT_INTERNAL_ERROR);
    sqlite3_close(empty_db);

    sqlite3 *db = NULL;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_exec(db,
                   "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
                   " VALUES(1,'alice',X'00',X'00',600000,'2026-12-19T00:00:00Z');"
                   "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
                   " VALUES(10,1,X'01','2026-12-19T00:00:00Z','2099-01-01T00:00:00Z'),"
                   " (11,1,X'02','2026-12-19T00:00:00Z','2000-01-01T00:00:00Z');") == DB_OK);

    PlaceRow row = {
        .id = "a0000000-0000-4000-8000-000000000001",
        .name = "Cafe", .name_size = 4, .address = "HN", .address_size = 2,
        .category = "COFFEE", .note = "", .note_size = 0, .version = 1,
        .source_type = "OWN", .created_at = "2026-12-19T00:00:00Z",
        .updated_at = "2026-12-19T00:00:00Z",
    };
    const AccountRequest create_req = {
        .connection_id = 1, .user_id = 1, .request_id = "pc", .request_id_size = 2,
        .action = "PLACE.CREATE",
    };
    const AccountRequest upd_req = {
        .connection_id = 1, .user_id = 1, .request_id = "pu", .request_id_size = 2,
        .action = "PLACE.UPDATE",
    };
    const AccountRequest del_req = {
        .connection_id = 1, .user_id = 1, .request_id = "pd", .request_id_size = 2,
        .action = "PLACE.DELETE",
    };

    // Expired session inside BEGIN IMMEDIATE for create/update/delete.
    assert(place_create(db, 11, &create_req, &row, "{}", 2) == ACCOUNT_SESSION_EXPIRED);
    PlacePatch patch = {.has_note = true, .note = "ok", .note_size = 2};
    int64_t cur_ver = 0;
    int64_t new_ver = 0;
    assert(place_update(db, 11, &upd_req, row.id, 1, &patch, "2026-12-19T00:00:01Z",
                        stub_change_ok, NULL, NULL, &cur_ver) == ACCOUNT_SESSION_EXPIRED);
    assert(place_delete(db, 11, &del_req, row.id, 1, "2026-12-19T00:00:01Z",
                        &new_ver, &cur_ver) == ACCOUNT_SESSION_EXPIRED);

    // Trigger abort on places INSERT -> non-constraint error in place_create.
    assert(db_exec(db,
                   "CREATE TRIGGER fail_place_ins BEFORE INSERT ON places BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(place_create(db, 10, &create_req, &row, "{}", 2) == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_place_ins;") == DB_OK);

    // Trigger abort on change_log INSERT -> rollback in finish_place_mutation.
    assert(db_exec(db,
                   "CREATE TRIGGER fail_chg_ins BEFORE INSERT ON change_log BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(place_create(db, 10, &create_req, &row, "{}", 2) == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_chg_ins;") == DB_OK);

    // Insert valid place, then trigger abort on places UPDATE (covers both update & delete write error).
    assert(place_create(db, 10, &create_req, &row, "{}", 2) == ACCOUNT_OK);
    assert(db_exec(db,
                   "CREATE TRIGGER fail_place_upd BEFORE UPDATE ON places BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(place_update(db, 10, &upd_req, row.id, 1, &patch, "2026-12-19T00:00:02Z",
                        stub_change_ok, NULL, NULL, &cur_ver) == ACCOUNT_INTERNAL_ERROR);
    assert(place_delete(db, 10, &del_req, row.id, 1, "2026-12-19T00:00:02Z",
                        &new_ver, &cur_ver) == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_place_upd;") == DB_OK);

    // Drop places table while sessions exists -> place_select_one fails in place_read & begin_owned_cas.
    assert(db_exec(db, "PRAGMA foreign_keys = OFF; DROP TABLE places;") == DB_OK);
    assert(place_read(db, 10, 1, row.id, NULL, out_rows, &count) == ACCOUNT_INTERNAL_ERROR);
    assert(place_update(db, 10, &upd_req, row.id, 1, &patch, "2026-12-19T00:00:03Z",
                        stub_change_ok, NULL, NULL, &cur_ver) == ACCOUNT_INTERNAL_ERROR);
    db_close(db);
}

static void test_share_error_paths(void) {
    // 1. Unmigrated DB prepare failures in repository/share.c.
    sqlite3 *empty_db = NULL;
    assert(sqlite3_open(":memory:", &empty_db) == SQLITE_OK);
    ShareRow row = {0};
    ShareRow rows[4] = {0};
    bool found = false;
    size_t count = 0;
    assert(share_find_for_recipient(empty_db, 1, 2, &row, &found) == DB_ERROR);
    assert(share_select_inbox(empty_db, 2, false, 0, 10, rows, &count) == DB_ERROR);
    assert(share_mark_acked(empty_db, 1, 2, "2026-12-19T00:00:00Z", &found) == DB_ERROR);
    assert(share_select_next_unacked(empty_db, 2, &row, &found) == DB_ERROR);
    sqlite3_close(empty_db);

    // 2. File-backed DB for DB_BUSY + service/repository error paths.
    char db_file[] = "/tmp/places-share-err-XXXXXX";
    const int fd = mkstemp(db_file);
    assert(fd >= 0 && close(fd) == 0);
    sqlite3 *db = NULL;
    sqlite3 *locker = NULL;
    assert(db_open(db_file, &db) == 0 && db_migrate(db, NULL) == DB_OK);
    assert(db_open(db_file, &locker) == 0);

    assert(db_exec(db,
                   "INSERT INTO users(id,username,password_salt,password_hash,kdf_iterations,created_at)"
                   " VALUES(1,'alice',X'00',X'00',600000,'2026-12-19T00:00:00Z'),"
                   " (2,'bob',X'00',X'00',600000,'2026-12-19T00:00:00Z');"
                   "INSERT INTO sessions(id,user_id,token_hash,created_at,expires_at)"
                   " VALUES(10,1,X'01','2026-12-19T00:00:00Z','2099-01-01T00:00:00Z'),"
                   " (20,2,X'02','2026-12-19T00:00:00Z','2099-01-01T00:00:00Z'),"
                   " (21,2,X'03','2026-12-19T00:00:00Z','2000-01-01T00:00:00Z');"
                   "INSERT INTO friendships(user_low,user_high,created_at) VALUES(1,2,'2026-12-19T00:00:00Z');"
                   "INSERT INTO places(id,owner_id,name,address,category,note,version,source_type,created_at,updated_at)"
                   " VALUES('a0000000-0000-4000-8000-000000000001',1,'Cafe','HN','COFFEE','',1,'OWN','t0','t0');") == DB_OK);

    const char *p1 = "a0000000-0000-4000-8000-000000000001";
    const int64_t bob_only[1] = {2};
    int64_t cur_ver = 0;
    const AccountRequest tag_req = {
        .connection_id = 1, .user_id = 1, .request_id = "st", .request_id_size = 2,
        .action = "SHARE.TAG",
    };
    const AccountRequest ack_req = {
        .connection_id = 2, .user_id = 2, .request_id = "sa", .request_id_size = 2,
        .action = "INBOX.ACK",
    };
    const AccountRequest save_req = {
        .connection_id = 2, .user_id = 2, .request_id = "ss", .request_id_size = 2,
        .action = "SHARE.SAVE",
    };

    // share_tag: empty snapshot from encoder (build_new_share_row -> DB_ERROR).
    assert(share_tag(db, 10, &tag_req, p1, 1, bob_only, 1, "2026-12-19T00:00:00Z",
                     stub_snap_empty, stub_tag_reply_ok, NULL, &cur_ver) == ACCOUNT_INTERNAL_ERROR);

    // share_tag: trigger abort on shares INSERT.
    assert(db_exec(db,
                   "CREATE TRIGGER fail_share_ins BEFORE INSERT ON shares BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(share_tag(db, 10, &tag_req, p1, 1, bob_only, 1, "2026-12-19T00:00:00Z",
                     stub_snap_ok, stub_tag_reply_ok, NULL, &cur_ver) == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_share_ins;") == DB_OK);

    // Create 1 real share id=1.
    assert(share_tag(db, 10, &tag_req, p1, 1, bob_only, 1, "2026-12-19T00:00:00Z",
                     stub_snap_ok, stub_tag_reply_ok, NULL, &cur_ver) == ACCOUNT_OK);

    // DB_BUSY checks for share_insert, share_mark_acked, share_ack, share_save.
    assert(db_begin_immediate(locker) == DB_OK);
    sqlite3_busy_timeout(db, 1);
    int64_t new_sid = 0;
    assert(share_insert(db, 1, 2, p1, 1, "{}", 2, "t", &new_sid) == DB_BUSY);
    assert(share_mark_acked(db, 1, 2, "t", &found) == DB_BUSY);
    assert(share_ack(db, 20, &ack_req, 1, "2026-12-19T00:00:01Z") == ACCOUNT_DB_BUSY);
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_ok, stub_change_ok, NULL, NULL) == ACCOUNT_DB_BUSY);
    db_rollback(locker);
    db_close(locker);
    sqlite3_busy_timeout(db, 5000);

    // Expired session in share_ack, share_save, share_next_unacked_for_push.
    assert(share_ack(db, 21, &ack_req, 1, "2026-12-19T00:00:01Z") == ACCOUNT_SESSION_EXPIRED);
    assert(share_save(db, 21, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_ok, stub_change_ok, NULL, NULL) == ACCOUNT_SESSION_EXPIRED);
    assert(share_next_unacked_for_push(db, 21, 2, &row, &found) == ACCOUNT_SESSION_EXPIRED);

    // share_ack trigger abort on shares UPDATE.
    assert(db_exec(db,
                   "CREATE TRIGGER fail_share_upd BEFORE UPDATE ON shares BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(share_ack(db, 20, &ack_req, 1, "2026-12-19T00:00:01Z") == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_share_upd;") == DB_OK);

    // share_save error paths: decode fail, encode fail (new), place insert fail, change_log fail, encode fail (repeat).
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_fail, stub_change_ok, NULL, NULL) == ACCOUNT_INTERNAL_ERROR);
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_ok, stub_change_fail, NULL, NULL) == ACCOUNT_INTERNAL_ERROR);

    assert(db_exec(db,
                   "CREATE TRIGGER fail_sh_place BEFORE INSERT ON places BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_ok, stub_change_ok, NULL, NULL) == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_sh_place;") == DB_OK);

    assert(db_exec(db,
                   "CREATE TRIGGER fail_sh_chg BEFORE INSERT ON change_log BEGIN"
                   "  SELECT RAISE(ABORT,'blocked');"
                   "END;") == DB_OK);
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_ok, stub_change_ok, NULL, NULL) == ACCOUNT_INTERNAL_ERROR);
    assert(db_exec(db, "DROP TRIGGER fail_sh_chg;") == DB_OK);

    // Succeed once, then test encode_change failure on idempotent repeat save.
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:01Z",
                      stub_decode_ok, stub_change_ok, NULL, NULL) == ACCOUNT_OK);
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:02Z",
                      stub_decode_ok, stub_change_fail, NULL, NULL) == ACCOUNT_INTERNAL_ERROR);

    // Corrupt shares rows to test read_share_row validation across all SELECT helpers.
    assert(db_exec(db, "UPDATE shares SET snapshot_json='' WHERE id=1;") == DB_OK);
    assert(share_find_by_source_recipient(db, p1, 2, &row, &found) == DB_ERROR);
    assert(share_find_for_recipient(db, 1, 2, &row, &found) == DB_ERROR);
    assert(share_select_inbox(db, 2, false, 0, 10, rows, &count) == DB_ERROR);
    assert(share_select_next_unacked(db, 2, &row, &found) == DB_ERROR);
    assert(share_save(db, 20, &save_req, 1, "2026-12-19T00:00:02Z",
                      stub_decode_ok, stub_change_ok, NULL, NULL) == ACCOUNT_INTERNAL_ERROR);
    assert(share_tag(db, 10, &tag_req, p1, 1, bob_only, 1, "2026-12-19T00:00:02Z",
                     stub_snap_ok, stub_tag_reply_ok, NULL, &cur_ver) == ACCOUNT_INTERNAL_ERROR);

    // Overlong acked_at (>= 40 bytes) & overlong shared_by (>= 33 bytes).
    assert(db_exec(db,
                   "UPDATE shares SET snapshot_json='{}',"
                   " acked_at='01234567890123456789012345678901234567890' WHERE id=1;") == DB_OK);
    assert(share_find_for_recipient(db, 1, 2, &row, &found) == DB_ERROR);

    assert(db_exec(db,
                   "UPDATE shares SET acked_at=NULL WHERE id=1;"
                   "UPDATE users SET username='0123456789012345678901234567890123456789' WHERE id=1;") == DB_OK);
    assert(share_find_for_recipient(db, 1, 2, &row, &found) == DB_ERROR);

    // Drop places table while sessions exists -> place_select_one error in share_tag.
    assert(db_exec(db, "PRAGMA foreign_keys = OFF; DROP TABLE places;") == DB_OK);
    assert(share_tag(db, 10, &tag_req, p1, 1, bob_only, 1, "2026-12-19T00:00:03Z",
                     stub_snap_ok, stub_tag_reply_ok, NULL, &cur_ver) == ACCOUNT_INTERNAL_ERROR);

    db_close(db);
    assert(unlink(db_file) == 0);
}

int main(void) {
    test_db_error_paths();
    test_account_and_session_error_paths();
    test_place_error_paths();
    test_share_error_paths();
    return 0;
}
