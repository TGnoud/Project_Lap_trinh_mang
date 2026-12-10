#ifndef PLACES_REPOSITORY_SHARE_H
#define PLACES_REPOSITORY_SHARE_H

#include "repository/account.h"
#include "repository/place.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SHARE_MAX_RECIPIENTS = 20 };

typedef struct {
    int64_t id;
    int64_t sender_id;
    int64_t recipient_id;
    int64_t source_version;
    char shared_by[ACCOUNT_USERNAME_MAX + 1];
    char source_place_id[PLACE_UUID_SIZE + 1];
    char created_at[40];
    char acked_at[40];
    char *snapshot_json;
    int snapshot_size;
} ShareRow;

void share_rows_free(ShareRow *rows, size_t count);
DbStatus share_insert(sqlite3 *db, int64_t sender_id, int64_t recipient_id,
                      const char *source_place_id, int64_t source_version,
                      const char *snapshot_json, int snapshot_size,
                      const char *utc, int64_t *share_id);
DbStatus share_find_by_source_recipient(sqlite3 *db, const char *source_place_id,
                                        int64_t recipient_id, ShareRow *row, bool *found);

#endif
