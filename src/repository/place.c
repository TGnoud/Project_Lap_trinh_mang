#include "repository/place.h"

#include <stdbool.h>
#include <stdlib.h>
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
    *row = (PlaceRow){0};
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
    if (row->version <= 0) {
        return false;
    }
    if (strcmp(row->source_type, "SHARED") == 0) {
        row->source_share_id = sqlite3_column_int64(stmt, 10);
        return row->source_share_id > 0 &&
               read_text(stmt, 9, row->shared_by, sizeof(row->shared_by), &row->shared_by_size);
    }
    return true;
}

static DbStatus read_places(sqlite3_stmt *stmt, PlaceRow *rows, size_t capacity, size_t *count) {
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (*count >= capacity || !read_place(stmt, &rows[*count])) {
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
    *count = 0;
    if (filter == NULL || filter->limit < 1 || filter->limit > PLACE_MAX_LIMIT) {
        return DB_ERROR;
    }
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 1, owner)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 2, filter->after_id, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 3, filter->category, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_text(stmt, 4, filter->source_type, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_bind_int(stmt, 5, filter->limit + 1)) == SQLITE_OK) {
        const DbStatus status = read_places(stmt, rows, (size_t)filter->limit + 1, count);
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
        const DbStatus status = read_places(stmt, row, 1, count);
        sqlite3_finalize(stmt);
        return status;
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus place_find_by_share(sqlite3 *db, int64_t owner, int64_t source_share_id,
                             PlaceRow *row, bool *found, bool *deleted) {
    static const char sql[] = "SELECT " PLACE_COLUMNS ",deleted_at"
                              " FROM places WHERE owner_id=?1 AND source_share_id=?2;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    *deleted = false;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_int64(stmt, 1, owner)) == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 2, source_share_id)) == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            *deleted = sqlite3_column_type(stmt, 11) != SQLITE_NULL;
            if (*deleted || read_place(stmt, row)) {
                *found = true;
            } else {
                rc = SQLITE_ERROR;
            }
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

static DbStatus finish_cas_write(sqlite3 *db, int step) {
    if (step == SQLITE_DONE) {
        return sqlite3_changes(db) == 1 ? DB_OK : DB_CONSTRAINT;
    }
    return db_map_error(step) == DB_BUSY ? DB_BUSY : DB_ERROR;
}

DbStatus place_insert_own(sqlite3 *db, int64_t owner, const PlaceRow *row) {
    static const char sql[] =
        "INSERT INTO places(id,owner_id,name,address,category,note,version,created_at,updated_at,source_type)"
        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,'OWN') ON CONFLICT(id) DO NOTHING;";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_text(stmt, 1, row->id, PLACE_UUID_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 2, owner) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 3, row->name, row->name_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 4, row->address, row->address_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 5, row->category, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 6, row->note, row->note_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 7, row->version) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 8, row->created_at, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 9, row->updated_at, -1, SQLITE_STATIC) == SQLITE_OK) {
        status = finish_cas_write(db, sqlite3_step(stmt));
    }
    sqlite3_finalize(stmt);
    return status;
}

DbStatus place_insert_shared(sqlite3 *db, int64_t owner, const PlaceRow *row) {
    static const char sql[] =
        "INSERT INTO places(id,owner_id,name,address,category,note,version,created_at,updated_at,"
        "source_type,source_share_id,shared_by)"
        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,'SHARED',?10,?11)"
        " ON CONFLICT(owner_id,source_share_id) DO NOTHING;";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_text(stmt, 1, row->id, PLACE_UUID_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 2, owner) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 3, row->name, row->name_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 4, row->address, row->address_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 5, row->category, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 6, row->note, row->note_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 7, row->version) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 8, row->created_at, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 9, row->updated_at, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 10, row->source_share_id) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 11, row->shared_by, row->shared_by_size, SQLITE_STATIC) == SQLITE_OK) {
        status = finish_cas_write(db, sqlite3_step(stmt));
    }
    sqlite3_finalize(stmt);
    return status;
}

DbStatus place_update_cas(sqlite3 *db, int64_t owner, const PlaceRow *row,
                          int64_t expected_version) {
    // Khớp cả version và deleted_at IS NULL để đảm bảo CAS không ghi đè tombstone.
    static const char sql[] =
        "UPDATE places SET name=?1,address=?2,category=?3,note=?4,version=?5,updated_at=?6"
        " WHERE id=?7 AND owner_id=?8 AND version=?9 AND deleted_at IS NULL;";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_text(stmt, 1, row->name, row->name_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 2, row->address, row->address_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 3, row->category, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 4, row->note, row->note_size, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 5, row->version) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 6, row->updated_at, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 7, row->id, PLACE_UUID_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 8, owner) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 9, expected_version) == SQLITE_OK) {
        status = finish_cas_write(db, sqlite3_step(stmt));
    }
    sqlite3_finalize(stmt);
    return status;
}

DbStatus place_mark_deleted(sqlite3 *db, int64_t owner, const char *id, int64_t expected_version,
                            int64_t new_version, const char *utc) {
    static const char sql[] =
        "UPDATE places SET version=?1,updated_at=?2,deleted_at=?2"
        " WHERE id=?3 AND owner_id=?4 AND version=?5 AND deleted_at IS NULL;";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_int64(stmt, 1, new_version) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 2, utc, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 3, id, PLACE_UUID_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 4, owner) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 5, expected_version) == SQLITE_OK) {
        status = finish_cas_write(db, sqlite3_step(stmt));
    }
    sqlite3_finalize(stmt);
    return status;
}

DbStatus place_insert_change(sqlite3 *db, int64_t owner, const char *place_id, int64_t version,
                             const char *op, const char *payload_json, int payload_size,
                             const char *utc) {
    static const char sql[] =
        "INSERT INTO change_log(owner_id,place_id,version,op,payload_json,created_at)"
        " VALUES(?1,?2,?3,?4,?5,?6);";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    const int payload_bind = payload_json != NULL
        ? sqlite3_bind_text(stmt, 5, payload_json, payload_size, SQLITE_STATIC)
        : sqlite3_bind_null(stmt, 5);
    DbStatus status = DB_ERROR;
    if (payload_bind == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 1, owner) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 2, place_id, PLACE_UUID_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 3, version) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 4, op, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 6, utc, -1, SQLITE_STATIC) == SQLITE_OK) {
        status = db_map_error(sqlite3_step(stmt));
    }
    sqlite3_finalize(stmt);
    return status;
}

void place_changes_free(PlaceChangeRow *rows, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(rows[i].payload_json);
        rows[i].payload_json = NULL;
    }
}

static bool read_change(sqlite3_stmt *stmt, PlaceChangeRow *row) {
    *row = (PlaceChangeRow){0};
    row->seq = sqlite3_column_int64(stmt, 0);
    row->version = sqlite3_column_int64(stmt, 2);
    if (row->seq <= 0 || row->version <= 0 ||
        !read_text(stmt, 1, row->place_id, sizeof(row->place_id), NULL) ||
        strlen(row->place_id) != PLACE_UUID_SIZE ||
        !read_text(stmt, 3, row->op, sizeof(row->op), NULL) ||
        !read_text(stmt, 5, row->created_at, sizeof(row->created_at), NULL)) {
        return false;
    }
    if (sqlite3_column_type(stmt, 4) == SQLITE_NULL) {
        return true;
    }
    const unsigned char *payload = sqlite3_column_text(stmt, 4);
    const int bytes = sqlite3_column_bytes(stmt, 4);
    if (payload == NULL || bytes <= 0) {
        return false;
    }
    row->payload_json = malloc((size_t)bytes + 1);
    if (row->payload_json == NULL) {
        return false;
    }
    memcpy(row->payload_json, payload, (size_t)bytes);
    row->payload_json[bytes] = '\0';
    row->payload_size = bytes;
    return true;
}

DbStatus place_select_changes(sqlite3 *db, int64_t owner, int64_t cursor, int limit,
                              PlaceChangeRow *rows, size_t *count) {
    static const char sql[] =
        "SELECT seq,place_id,version,op,payload_json,created_at"
        " FROM change_log WHERE owner_id=?1 AND seq>?2 ORDER BY seq ASC LIMIT ?3;";
    *count = 0;
    if (limit < 1 || limit > PLACE_MAX_LIMIT) {
        return DB_ERROR;
    }
    const size_t capacity = (size_t)limit + 1;
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 1, owner)) == SQLITE_OK &&
        (rc = sqlite3_bind_int64(stmt, 2, cursor)) == SQLITE_OK &&
        (rc = sqlite3_bind_int(stmt, 3, limit + 1)) == SQLITE_OK) {
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            if (*count >= capacity || !read_change(stmt, &rows[*count])) {
                place_changes_free(rows, *count);
                *count = 0;
                sqlite3_finalize(stmt);
                return DB_ERROR;
            }
            ++*count;
        }
        const DbStatus status = db_map_error(rc);
        if (status != DB_OK) {
            place_changes_free(rows, *count);
            *count = 0;
        }
        sqlite3_finalize(stmt);
        return status;
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}
