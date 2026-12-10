#ifndef PLACES_SERVICE_SHARE_H
#define PLACES_SERVICE_SHARE_H

#include "repository/share.h"
#include "service/account.h"

typedef bool (*ShareSnapshotEncoder)(const PlaceRow *place, const char **snapshot_json,
                                     int *snapshot_size, void *context);
typedef AccountStatus (*ShareTagReplyEncoder)(const ShareRow *shares, size_t count,
                                              void *context);

AccountStatus share_tag(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                        const char *place_id, int64_t expected_version,
                        const int64_t *recipient_ids, size_t recipient_count,
                        const char *utc, ShareSnapshotEncoder encode_snapshot,
                        ShareTagReplyEncoder encode_reply, void *encode_context,
                        int64_t *current_version);

#endif
