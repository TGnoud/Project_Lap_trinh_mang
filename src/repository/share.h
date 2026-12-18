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
DbStatus share_find_for_recipient(sqlite3 *db, int64_t share_id, int64_t recipient_id,
                                  ShareRow *row, bool *found);
/* rows must have space for limit + 1 entries, including one lookahead. */
DbStatus share_select_inbox(sqlite3 *db, int64_t recipient_id, bool unacked_only,
                            int64_t after_id, int limit, ShareRow *rows, size_t *count);
/* Idempotent: keeps existing acked_at if already set. *found is false if not recipient's share. */
DbStatus share_mark_acked(sqlite3 *db, int64_t share_id, int64_t recipient_id,
                          const char *utc, bool *found);
DbStatus share_select_next_unacked(sqlite3 *db, int64_t recipient_id, ShareRow *row, bool *found);

#endif
