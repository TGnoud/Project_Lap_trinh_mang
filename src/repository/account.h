#ifndef PLACES_REPOSITORY_ACCOUNT_H
#define PLACES_REPOSITORY_ACCOUNT_H

#include "common/types.h"
#include "repository/db.h"

/* DB_CONSTRAINT means username exists. Other constraint failures are DB_ERROR. */
DbStatus account_insert(sqlite3 *db, AccountProfile *profile,
                        const unsigned char salt[ACCOUNT_SALT_SIZE],
                        const unsigned char hash[ACCOUNT_HASH_SIZE]);
DbStatus account_find(sqlite3 *db, int64_t user_id, AccountProfile *profile, bool *found);
DbStatus account_find_by_username(sqlite3 *db, const char *username, AccountProfile *profile,
                                  bool *found);
/* user_id is zero for an unknown username. */
DbStatus account_find_verifier(sqlite3 *db, const char *username, AccountVerifier *verifier);
DbStatus account_insert_audit(sqlite3 *db, const AccountRequest *request, const char *utc,
                              const char *result_code);

#endif
