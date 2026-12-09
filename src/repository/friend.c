#include "repository/friend.h"

#include <string.h>

#define FRIEND_REQUEST_SELECT                                                                      \
    "SELECT fr.id,fr.sender_id,fr.recipient_id,su.username,ru.username,fr.status,"                 \
    "fr.created_at,fr.responded_at FROM friend_requests fr"                                        \
    " JOIN users su ON su.id=fr.sender_id JOIN users ru ON ru.id=fr.recipient_id WHERE "

static bool read_text(sqlite3_stmt *stmt, int column, char *output, size_t capacity) {
    const unsigned char *text = sqlite3_column_text(stmt, column);
    const int bytes = sqlite3_column_bytes(stmt, column);
    if (text == NULL || (size_t)bytes >= capacity) {
        return false;
    }
    memcpy(output, text, (size_t)bytes);
    output[bytes] = '\0';
    return true;
}

static bool read_request_row(sqlite3_stmt *stmt, FriendRequestRow *row) {
    *row = (FriendRequestRow){0};
    row->id = sqlite3_column_int64(stmt, 0);
    row->sender_id = sqlite3_column_int64(stmt, 1);
    row->recipient_id = sqlite3_column_int64(stmt, 2);
    if (row->id <= 0 || row->sender_id <= 0 || row->recipient_id <= 0 ||
        !read_text(stmt, 3, row->sender_username, sizeof(row->sender_username)) ||
        !read_text(stmt, 4, row->recipient_username, sizeof(row->recipient_username)) ||
        !read_text(stmt, 5, row->status, sizeof(row->status)) ||
        !read_text(stmt, 6, row->created_at, sizeof(row->created_at))) {
        return false;
    }
    if (sqlite3_column_type(stmt, 7) != SQLITE_NULL &&
        !read_text(stmt, 7, row->responded_at, sizeof(row->responded_at))) {
        return false;
    }
    return true;
}

DbStatus friend_exists(sqlite3 *db, int64_t user_low, int64_t user_high, bool *exists) {
    static const char sql[] =
        "SELECT 1 FROM friendships WHERE user_low=?1 AND user_high=?2 LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    *exists = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    int rc = sqlite3_bind_int64(stmt, 1, user_low);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 2, user_high)) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            *exists = true;
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus friend_insert_request(sqlite3 *db, int64_t sender_id, int64_t recipient_id,
                               int64_t user_low, int64_t user_high, const char *utc,
                               int64_t *request_id) {
    // Tận dụng partial unique index trên (user_low,user_high) WHERE status='PENDING' để chặn cả lời mời trùng và chéo.
    static const char sql[] =
        "INSERT INTO friend_requests(sender_id,recipient_id,user_low,user_high,status,created_at)"
        " VALUES(?1,?2,?3,?4,'PENDING',?5)"
        " ON CONFLICT(user_low,user_high) WHERE status = 'PENDING' DO NOTHING;";
    sqlite3_stmt *stmt = NULL;
    *request_id = 0;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_int64(stmt, 1, sender_id) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 2, recipient_id) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 3, user_low) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 4, user_high) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 5, utc, -1, SQLITE_STATIC) == SQLITE_OK) {
        const int step = sqlite3_step(stmt);
        if (step == SQLITE_DONE) {
            if (sqlite3_changes(db) == 1) {
                *request_id = sqlite3_last_insert_rowid(db);
                status = DB_OK;
            } else {
                status = DB_CONSTRAINT;
            }
        } else if (db_map_error(step) == DB_BUSY) {
            status = DB_BUSY;
        }
    }
    sqlite3_finalize(stmt);
    return status;
}

DbStatus friend_select_requests(sqlite3 *db, int64_t user_id, FriendDirection direction,
                                int64_t after_id, int limit, FriendRequestRow *rows,
                                size_t *count) {
    static const char incoming_sql[] = FRIEND_REQUEST_SELECT
        "fr.recipient_id=?1 AND fr.status='PENDING' AND fr.id>?2 ORDER BY fr.id ASC LIMIT ?3;";
    static const char outgoing_sql[] = FRIEND_REQUEST_SELECT
        "fr.sender_id=?1 AND fr.status='PENDING' AND fr.id>?2 ORDER BY fr.id ASC LIMIT ?3;";
    const char *sql = direction == FRIEND_DIR_INCOMING ? incoming_sql : outgoing_sql;
    sqlite3_stmt *stmt = NULL;
    *count = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 1, user_id)) == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 2, after_id)) == SQLITE_OK &&
        (rc = sqlite3_bind_int(stmt, 3, limit + 1)) == SQLITE_OK) {
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            if (!read_request_row(stmt, &rows[*count])) {
                *count = 0;
                sqlite3_finalize(stmt);
                return DB_ERROR;
            }
            ++*count;
        }
        const DbStatus status = db_map_error(rc);
        if (status != DB_OK) {
            *count = 0;
        }
        sqlite3_finalize(stmt);
        return status;
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}
