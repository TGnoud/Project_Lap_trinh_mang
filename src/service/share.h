#ifndef PLACES_SERVICE_SHARE_H
#define PLACES_SERVICE_SHARE_H

#include "repository/share.h"
#include "service/account.h"
#include "service/place.h"

typedef bool (*ShareSnapshotEncoder)(const PlaceRow *place, const char **snapshot_json,
                                     int *snapshot_size, void *context);
typedef bool (*ShareSnapshotDecoder)(const char *snapshot_json, int snapshot_size, PlaceRow *row);
typedef AccountStatus (*ShareTagReplyEncoder)(const ShareRow *shares, size_t count,
                                              void *context);

AccountStatus share_tag(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                        const char *place_id, int64_t expected_version,
                        const int64_t *recipient_ids, size_t recipient_count,
                        const char *utc, ShareSnapshotEncoder encode_snapshot,
                        ShareTagReplyEncoder encode_reply, void *encode_context,
                        int64_t *current_version);
/* rows must have space for limit + 1 entries, including one lookahead. */
AccountStatus share_list_inbox(sqlite3 *db, int64_t session_id, int64_t user_id,
                               bool unacked_only, int64_t after_id, int limit,
                               ShareRow *rows, size_t *count);
AccountStatus share_ack(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                        int64_t event_id, const char *utc);
AccountStatus share_save(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                         int64_t share_id, const char *utc,
                         ShareSnapshotDecoder decode_snapshot,
                         PlaceChangeEncoder encode_change, void *encode_context,
                         PlaceRow *saved_out);
AccountStatus share_next_unacked_for_push(sqlite3 *db, int64_t session_id, int64_t user_id,
                                          ShareRow *row, bool *found);

#endif
