#include "repository/session.h"

#include <string.h>

DbStatus session_insert(sqlite3 *db, SessionRecord *session, const unsigned char *digest,
                        const char *utc) {
    static const char sql[] =
        "INSERT INTO sessions(user_id,token_hash,created_at,expires_at) VALUES(?1,?2,?3,?4);";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 1, session->user_id)) == SQLITE_OK &&
        (rc = sqlite3_bind_blob(stmt, 2, digest, SESSION_SECRET_SIZE, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 3, utc, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 4, session->expires_at, -1, SQLITE_STATIC)) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) {
            session->id = sqlite3_last_insert_rowid(db);
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus session_find(sqlite3 *db, int64_t id, const unsigned char *digest, SessionRecord *session) {
    const char *sql = digest == NULL
        ? "SELECT id,user_id,expires_at,revoked_at FROM sessions WHERE id=?1;"
        : "SELECT id,user_id,expires_at,revoked_at FROM sessions WHERE token_hash=?1;";
    *session = (SessionRecord){0};
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        rc = digest == NULL ? sqlite3_bind_int64(stmt, 1, id)
                             : sqlite3_bind_blob(stmt, 1, digest, SESSION_SECRET_SIZE, SQLITE_STATIC);
        if (rc == SQLITE_OK && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            const unsigned char *expires = sqlite3_column_text(stmt, 2);
            if (expires == NULL || sqlite3_column_bytes(stmt, 2) != ACCOUNT_UTC_SIZE - 1) {
                rc = SQLITE_ERROR;
            } else {
                session->id = sqlite3_column_int64(stmt, 0);
                session->user_id = sqlite3_column_int64(stmt, 1);
                session->revoked = sqlite3_column_type(stmt, 3) != SQLITE_NULL;
                memcpy(session->expires_at, expires, ACCOUNT_UTC_SIZE - 1);
            }
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus session_set_revoked(sqlite3 *db, int64_t id, const char *utc) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "UPDATE sessions SET revoked_at=?1 WHERE id=?2 AND revoked_at IS NULL;",
                                -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_text(stmt, 1, utc, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 2, id)) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE && sqlite3_changes(db) != 1) {
            rc = SQLITE_ERROR;
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}
