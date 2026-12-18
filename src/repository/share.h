#ifndef PLACES_REPOSITORY_SHARE_H
#define PLACES_REPOSITORY_SHARE_H

#include "common/types.h"
#include "repository/db.h"

void share_rows_free(ShareRow *rows, size_t count);
DbStatus share_insert(sqlite3 *db, int64_t sender_id, int64_t recipient_id,
                      const char *source_place_id, int64_t source_version,
                      const char *snapshot_json, int snapshot_size,
                      const char *utc, int64_t *share_id);
DbStatus share_find_by_source_recipient(sqlite3 *db, const char *source_place_id,
                                        int64_t recipient_id, ShareRow *row, bool *found);

#endif
