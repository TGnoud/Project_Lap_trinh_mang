#ifndef PLACES_REPOSITORY_FRIEND_H
#define PLACES_REPOSITORY_FRIEND_H

#include "repository/account.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    FRIEND_DEFAULT_LIMIT = 20,
    FRIEND_MAX_LIMIT = 50,
};

typedef enum {
    FRIEND_DIR_INCOMING,
    FRIEND_DIR_OUTGOING,
} FriendDirection;

typedef enum {
    FRIEND_DECISION_ACCEPT,
    FRIEND_DECISION_REJECT,
} FriendDecision;

typedef struct {
    int64_t id;
    int64_t sender_id;
    int64_t recipient_id;
    char sender_username[ACCOUNT_USERNAME_MAX + 1];
    char recipient_username[ACCOUNT_USERNAME_MAX + 1];
    char status[16];
    char created_at[40];
    char responded_at[40];
} FriendRequestRow;

typedef struct {
    int64_t user_id;
    char username[ACCOUNT_USERNAME_MAX + 1];
    char created_at[40];
} FriendRow;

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
