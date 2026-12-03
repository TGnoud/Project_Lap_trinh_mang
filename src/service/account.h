#ifndef PLACES_SERVICE_ACCOUNT_H
#define PLACES_SERVICE_ACCOUNT_H

#include "repository/account.h"

#include <stddef.h>

typedef enum {
    ACCOUNT_OK,
    ACCOUNT_INVALID_PAYLOAD,
    ACCOUNT_AUTH_REQUIRED,
    ACCOUNT_INVALID_STATE,
    ACCOUNT_USER_EXISTS,
    ACCOUNT_NOT_FOUND,
    ACCOUNT_DB_BUSY,
    ACCOUNT_INTERNAL_ERROR,
} AccountStatus;

const char *account_status_code(AccountStatus status);
bool account_hash_password(const char *password, size_t size,
                           const unsigned char salt[ACCOUNT_SALT_SIZE],
                           unsigned char hash[ACCOUNT_HASH_SIZE]);

AccountStatus account_reject(sqlite3 *db, const AccountRequest *request, AccountStatus status);
AccountStatus account_register(sqlite3 *db, const AccountRequest *request,
                               const char *username, size_t username_size,
                               const char *password, size_t password_size,
                               AccountProfile *profile);
AccountStatus account_me(sqlite3 *db, const AccountRequest *request, AccountProfile *profile);

#endif
