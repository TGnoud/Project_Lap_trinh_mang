#ifndef PLACES_REPOSITORY_SESSION_H
#define PLACES_REPOSITORY_SESSION_H

#include "common/types.h"
#include "repository/db.h"

DbStatus session_insert(sqlite3 *db, SessionRecord *session, const unsigned char *digest,
                        const char *utc);
/* A NULL digest selects by ID. An absent record has id == 0. */
DbStatus session_find(sqlite3 *db, int64_t id, const unsigned char *digest, SessionRecord *session);
DbStatus session_set_revoked(sqlite3 *db, int64_t id, const char *utc);

#endif
