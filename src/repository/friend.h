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

DbStatus friend_exists(sqlite3 *db, int64_t user_low, int64_t user_high, bool *exists);
DbStatus friend_insert_request(sqlite3 *db, int64_t sender_id, int64_t recipient_id,
                               int64_t user_low, int64_t user_high, const char *utc,
                               int64_t *request_id);
/* rows must have space for limit + 1 entries, including one lookahead. */
DbStatus friend_select_requests(sqlite3 *db, int64_t user_id, FriendDirection direction,
                                int64_t after_id, int limit, FriendRequestRow *rows,
                                size_t *count);

#endif
