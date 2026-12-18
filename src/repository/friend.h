#ifndef PLACES_REPOSITORY_FRIEND_H
#define PLACES_REPOSITORY_FRIEND_H

#include "common/types.h"
#include "repository/db.h"

DbStatus friend_exists(sqlite3 *db, int64_t user_low, int64_t user_high, bool *exists);
DbStatus friend_insert_request(sqlite3 *db, int64_t sender_id, int64_t recipient_id,
                               int64_t user_low, int64_t user_high, const char *utc,
                               int64_t *request_id);
DbStatus friend_find_request_for_recipient(sqlite3 *db, int64_t request_id, int64_t recipient_id,
                                           FriendRequestRow *row, bool *found);
DbStatus friend_update_request_status(sqlite3 *db, int64_t request_id, int64_t recipient_id,
                                      const char *status, const char *utc);
DbStatus friend_insert_friendship(sqlite3 *db, int64_t user_low, int64_t user_high,
                                  const char *utc);
DbStatus friend_delete_friendship(sqlite3 *db, int64_t user_low, int64_t user_high);
/* rows must have space for limit + 1 entries, including one lookahead. */
DbStatus friend_select_requests(sqlite3 *db, int64_t user_id, FriendDirection direction,
                                int64_t after_id, int limit, FriendRequestRow *rows,
                                size_t *count);
/* rows must have space for limit + 1 entries, including one lookahead. */
DbStatus friend_select_list(sqlite3 *db, int64_t user_id, int64_t after_id, int limit,
                            FriendRow *rows, size_t *count);

#endif
