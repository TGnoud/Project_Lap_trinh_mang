#ifndef PLACES_REPOSITORY_ACCOUNT_H
#define PLACES_REPOSITORY_ACCOUNT_H

#include "repository/db.h"

#include <stdbool.h>
#include <stdint.h>

enum {
    ACCOUNT_USERNAME_MAX = 32,
    ACCOUNT_UTC_SIZE = 21,
    ACCOUNT_SALT_SIZE = 16,
    ACCOUNT_HASH_SIZE = 32,
    ACCOUNT_KDF_ITERATIONS = 600000,
};

typedef struct {
    int64_t user_id;
    char username[ACCOUNT_USERNAME_MAX + 1];
    char created_at[ACCOUNT_UTC_SIZE];
} AccountProfile;

typedef struct {
    uint64_t connection_id;
    int64_t user_id;
    const char *request_id;
    int request_id_size;
    const char *action;
} AccountRequest;

typedef struct {
    int64_t user_id;
    int iterations;
    unsigned char salt[ACCOUNT_SALT_SIZE];
    unsigned char hash[ACCOUNT_HASH_SIZE];
} AccountVerifier;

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
