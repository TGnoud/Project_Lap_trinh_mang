#include "repository/place.h"

#include <stdbool.h>
#include <string.h>

#define PLACE_COLUMNS "id,name,address,category,note,version,source_type,created_at,updated_at," \
                      "shared_by,source_share_id"

static bool read_text(sqlite3_stmt *stmt, int column, char *output, size_t capacity, int *length) {
    const unsigned char *text = sqlite3_column_text(stmt, column);
    const int bytes = sqlite3_column_bytes(stmt, column);
    if (text == NULL || (size_t)bytes >= capacity) {
        return false;
    }
    memcpy(output, text, (size_t)bytes);
    output[bytes] = '\0';
    if (length != NULL) {
        *length = bytes;
    }
    return true;
}

static bool read_place(sqlite3_stmt *stmt, PlaceRow *row) {
    if (!read_text(stmt, 0, row->id, sizeof(row->id), NULL) ||
        strlen(row->id) != PLACE_UUID_SIZE ||
        !read_text(stmt, 1, row->name, sizeof(row->name), &row->name_size) ||
        !read_text(stmt, 2, row->address, sizeof(row->address), &row->address_size) ||
        !read_text(stmt, 3, row->category, sizeof(row->category), NULL) ||
        !read_text(stmt, 4, row->note, sizeof(row->note), &row->note_size) ||
        !read_text(stmt, 6, row->source_type, sizeof(row->source_type), NULL) ||
        !read_text(stmt, 7, row->created_at, sizeof(row->created_at), NULL) ||
        !read_text(stmt, 8, row->updated_at, sizeof(row->updated_at), NULL)) {
        return false;
    }
    row->version = sqlite3_column_int64(stmt, 5);
    if (strcmp(row->source_type, "SHARED") == 0) {
        row->source_share_id = sqlite3_column_int64(stmt, 10);
        return row->source_share_id > 0 &&
               read_text(stmt, 9, row->shared_by, sizeof(row->shared_by), &row->shared_by_size);
    }
    return true;
}

static DbStatus read_places(sqlite3_stmt *stmt, PlaceRow *rows, size_t *count) {
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (!read_place(stmt, &rows[*count])) {
            return DB_ERROR;
        }
        ++*count;
    }
    return db_map_error(rc);
}

DbStatus place_select_page(sqlite3 *db, int64_t owner, const PlaceFilter *filter,
                           PlaceRow *rows, size_t *count) {
    static const char sql[] =
        "SELECT " PLACE_COLUMNS " FROM places WHERE owner_id=?1 AND id>?2 AND deleted_at IS NULL"
        " AND (?3 IS NULL OR category=?3) AND (?4 IS NULL OR source_type=?4)"
        " ORDER BY id ASC LIMIT ?5;";
    sqlite3_stmt *stmt = NULL;
    *count = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 1, owner)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 2, filter->after_id, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 3, filter->category, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 4, filter->source_type, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_int(stmt, 5, filter->limit + 1)) == SQLITE_OK) {
        const DbStatus status = read_places(stmt, rows, count);
        sqlite3_finalize(stmt);
        return status;
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus place_select_one(sqlite3 *db, int64_t owner, const char *id, PlaceRow *row, size_t *count) {
    static const char sql[] = "SELECT " PLACE_COLUMNS
                              " FROM places WHERE owner_id=?1 AND id=?2 AND deleted_at IS NULL;";
    sqlite3_stmt *stmt = NULL;
    *count = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 1, owner)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 2, id, -1, SQLITE_STATIC)) == SQLITE_OK) {
        const DbStatus status = read_places(stmt, row, count);
        sqlite3_finalize(stmt);
        return status;
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}
