#ifndef PLACES_SERVICE_FRIEND_H
#define PLACES_SERVICE_FRIEND_H

#include "repository/friend.h"
#include "service/account.h"

AccountStatus friend_send_request(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                                  const char *recipient_username, const char *utc,
                                  FriendRequestRow *created);
AccountStatus friend_respond_request(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                                     int64_t friend_request_id, FriendDecision decision,
                                     const char *utc, FriendRequestRow *updated);
AccountStatus friend_remove(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                            int64_t friend_user_id, const char *utc);
/* rows must have space for limit + 1 entries, including one lookahead. */
AccountStatus friend_list_requests(sqlite3 *db, int64_t session_id, int64_t user_id,
                                   FriendDirection direction, int64_t after_id, int limit,
                                   FriendRequestRow *rows, size_t *count);
/* rows must have space for limit + 1 entries, including one lookahead. */
AccountStatus friend_list(sqlite3 *db, int64_t session_id, int64_t user_id,
                          int64_t after_id, int limit, FriendRow *rows, size_t *count);

#endif
