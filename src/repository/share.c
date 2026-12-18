#include "repository/share.h"

#include <stdlib.h>
#include <string.h>

void share_rows_free(ShareRow *rows, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(rows[i].snapshot_json);
        rows[i].snapshot_json = NULL;
    }
}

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

static bool read_share_row(sqlite3_stmt *stmt, ShareRow *row) {
    *row = (ShareRow){
        .id = sqlite3_column_int64(stmt, 0),
        .sender_id = sqlite3_column_int64(stmt, 1),
        .recipient_id = sqlite3_column_int64(stmt, 3),
        .source_version = sqlite3_column_int64(stmt, 5),
    };
    if (row->id <= 0 || row->sender_id <= 0 || row->recipient_id <= 0 ||
        row->source_version <= 0 ||
        !read_text(stmt, 2, row->shared_by, sizeof(row->shared_by)) ||
        !read_text(stmt, 4, row->source_place_id, sizeof(row->source_place_id)) ||
        strlen(row->source_place_id) != PLACE_UUID_SIZE ||
        !read_text(stmt, 7, row->created_at, sizeof(row->created_at))) {
        return false;
    }
    if (sqlite3_column_type(stmt, 8) != SQLITE_NULL &&
        !read_text(stmt, 8, row->acked_at, sizeof(row->acked_at))) {
        return false;
    }
    const unsigned char *snap = sqlite3_column_text(stmt, 6);
    const int bytes = sqlite3_column_bytes(stmt, 6);
    if (snap == NULL || bytes <= 0) {
        return false;
    }
    row->snapshot_json = malloc((size_t)bytes + 1);
    if (row->snapshot_json == NULL) {
        return false;
    }
    memcpy(row->snapshot_json, snap, (size_t)bytes);
    row->snapshot_json[bytes] = '\0';
    row->snapshot_size = bytes;
    return true;
}

DbStatus share_insert(sqlite3 *db, int64_t sender_id, int64_t recipient_id,
                      const char *source_place_id, int64_t source_version,
                      const char *snapshot_json, int snapshot_size,
                      const char *utc, int64_t *share_id) {
    static const char sql[] =
        "INSERT INTO shares(sender_id,recipient_id,source_place_id,source_version,"
        "snapshot_json,created_at) VALUES(?1,?2,?3,?4,?5,?6)"
        " ON CONFLICT(source_place_id,recipient_id) DO NOTHING;";
    sqlite3_stmt *stmt = NULL;
    *share_id = 0;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_int64(stmt, 1, sender_id) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 2, recipient_id) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 3, source_place_id, PLACE_UUID_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 4, source_version) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 5, snapshot_json, snapshot_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 6, utc, -1, SQLITE_STATIC) == SQLITE_OK) {
        const int step = sqlite3_step(stmt);
        if (step == SQLITE_DONE) {
            if (sqlite3_changes(db) == 1) {
                *share_id = sqlite3_last_insert_rowid(db);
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

DbStatus share_find_by_source_recipient(sqlite3 *db, const char *source_place_id,
                                        int64_t recipient_id, ShareRow *row, bool *found) {
    static const char sql[] =
        "SELECT s.id,s.sender_id,u.username,s.recipient_id,s.source_place_id,"
        "s.source_version,s.snapshot_json,s.created_at,s.acked_at"
        " FROM shares s JOIN users u ON u.id=s.sender_id"
        " WHERE s.source_place_id=?1 AND s.recipient_id=?2;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    int rc = sqlite3_bind_text(stmt, 1, source_place_id, PLACE_UUID_SIZE, SQLITE_STATIC);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 2, recipient_id)) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            if (read_share_row(stmt, row)) {
                *found = true;
            } else {
                rc = SQLITE_ERROR;
            }
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

#define SHARE_SELECT_COLUMNS                                                                       \
    "SELECT s.id,s.sender_id,u.username,s.recipient_id,s.source_place_id,"                         \
    "s.source_version,s.snapshot_json,s.created_at,s.acked_at"                                     \
    " FROM shares s JOIN users u ON u.id=s.sender_id WHERE "

DbStatus share_find_for_recipient(sqlite3 *db, int64_t share_id, int64_t recipient_id,
                                  ShareRow *row, bool *found) {
    static const char sql[] = SHARE_SELECT_COLUMNS "s.id=?1 AND s.recipient_id=?2;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    int rc = sqlite3_bind_int64(stmt, 1, share_id);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 2, recipient_id)) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            if (read_share_row(stmt, row)) {
                *found = true;
            } else {
                rc = SQLITE_ERROR;
            }
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus share_select_inbox(sqlite3 *db, int64_t recipient_id, bool unacked_only,
                            int64_t after_id, int limit, ShareRow *rows, size_t *count) {
    static const char sql[] = SHARE_SELECT_COLUMNS
        "s.recipient_id=?1 AND s.id>?2 AND (?3=0 OR s.acked_at IS NULL)"
        " ORDER BY s.id ASC LIMIT ?4;";
    *count = 0;
    if (limit < 1 || limit > INBOX_MAX_LIMIT) {
        return DB_ERROR;
    }
    const size_t capacity = (size_t)limit + 1;
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 1, recipient_id)) == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 2, after_id)) == SQLITE_OK &&
        (rc = sqlite3_bind_int(stmt, 3, unacked_only ? 1 : 0)) == SQLITE_OK &&
        (rc = sqlite3_bind_int(stmt, 4, limit + 1)) == SQLITE_OK) {
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            if (*count >= capacity || !read_share_row(stmt, &rows[*count])) {
                share_rows_free(rows, *count);
                *count = 0;
                sqlite3_finalize(stmt);
                return DB_ERROR;
            }
            ++*count;
        }
        const DbStatus status = db_map_error(rc);
        if (status != DB_OK) {
            share_rows_free(rows, *count);
            *count = 0;
        }
        sqlite3_finalize(stmt);
        return status;
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus share_mark_acked(sqlite3 *db, int64_t share_id, int64_t recipient_id,
                          const char *utc, bool *found) {
    static const char sql[] =
        "UPDATE shares SET acked_at=COALESCE(acked_at,?1) WHERE id=?2 AND recipient_id=?3;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_text(stmt, 1, utc, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 2, share_id) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 3, recipient_id) == SQLITE_OK) {
        const int step = sqlite3_step(stmt);
        if (step == SQLITE_DONE) {
            *found = sqlite3_changes(db) == 1;
            status = DB_OK;
        } else if (db_map_error(step) == DB_BUSY) {
            status = DB_BUSY;
        }
    }
    sqlite3_finalize(stmt);
    return status;
}

DbStatus share_select_next_unacked(sqlite3 *db, int64_t recipient_id, ShareRow *row, bool *found) {
    static const char sql[] = SHARE_SELECT_COLUMNS
        "s.recipient_id=?1 AND s.acked_at IS NULL ORDER BY s.id ASC LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    int rc = sqlite3_bind_int64(stmt, 1, recipient_id);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            if (read_share_row(stmt, row)) {
                *found = true;
            } else {
                rc = SQLITE_ERROR;
            }
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}
