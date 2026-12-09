#ifndef PLACES_REPOSITORY_SESSION_H
#define PLACES_REPOSITORY_SESSION_H

#include "repository/account.h"

enum {
    SESSION_SECRET_SIZE = 32,
    SESSION_TOKEN_SIZE = 2 * SESSION_SECRET_SIZE,
    SESSION_TTL_SECONDS = 24 * 60 * 60,
};

typedef struct {
    int64_t id;
    int64_t user_id;
    char expires_at[ACCOUNT_UTC_SIZE];
    bool revoked;
} SessionRecord;

DbStatus session_insert(sqlite3 *db, SessionRecord *session, const unsigned char *digest,
                        const char *utc);
/* A NULL digest selects by ID. An absent record has id == 0. */
DbStatus session_find(sqlite3 *db, int64_t id, const unsigned char *digest, SessionRecord *session);
DbStatus session_set_revoked(sqlite3 *db, int64_t id, const char *utc);

#endif
