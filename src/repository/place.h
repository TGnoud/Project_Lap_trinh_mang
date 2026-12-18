#ifndef PLACES_REPOSITORY_PLACE_H
#define PLACES_REPOSITORY_PLACE_H

#include "common/types.h"
#include "repository/db.h"

/* rows must have space for filter->limit + 1 entries, including one lookahead. */
DbStatus place_select_page(sqlite3 *db, int64_t owner, const PlaceFilter *filter,
                           PlaceRow *rows, size_t *count);
DbStatus place_select_one(sqlite3 *db, int64_t owner, const char *id, PlaceRow *row, size_t *count);
/* Includes soft-deleted rows so SHARE.SAVE can distinguish active copy vs GONE. */
DbStatus place_find_by_share(sqlite3 *db, int64_t owner, int64_t source_share_id,
                             PlaceRow *row, bool *found, bool *deleted);
DbStatus place_insert_own(sqlite3 *db, int64_t owner, const PlaceRow *row);
DbStatus place_insert_shared(sqlite3 *db, int64_t owner, const PlaceRow *row);
DbStatus place_update_cas(sqlite3 *db, int64_t owner, const PlaceRow *row,
                          int64_t expected_version);
DbStatus place_mark_deleted(sqlite3 *db, int64_t owner, const char *id, int64_t expected_version,
                            int64_t new_version, const char *utc);
DbStatus place_insert_change(sqlite3 *db, int64_t owner, const char *place_id, int64_t version,
                             const char *op, const char *payload_json, int payload_size,
                             const char *utc);
/* rows must have space for limit + 1 entries, including one lookahead. */
DbStatus place_select_changes(sqlite3 *db, int64_t owner, int64_t cursor, int limit,
                              PlaceChangeRow *rows, size_t *count);
void place_changes_free(PlaceChangeRow *rows, size_t count);

#endif
