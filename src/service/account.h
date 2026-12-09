#ifndef PLACES_SERVICE_ACCOUNT_H
#define PLACES_SERVICE_ACCOUNT_H

#include "repository/account.h"

#include <stddef.h>
#include <time.h>

typedef enum {
    ACCOUNT_OK,
    ACCOUNT_INVALID_PAYLOAD,
    ACCOUNT_AUTH_REQUIRED,
    ACCOUNT_INVALID_STATE,
    ACCOUNT_USER_EXISTS,
    ACCOUNT_NOT_FOUND,
    ACCOUNT_ID_CONFLICT,
    ACCOUNT_CONFLICT,
    ACCOUNT_REQUEST_PENDING,
    ACCOUNT_ALREADY_FRIENDS,
    ACCOUNT_INVALID_TRANSITION,
    ACCOUNT_NOT_FRIENDS,
    ACCOUNT_DB_BUSY,
    ACCOUNT_INTERNAL_ERROR,
    ACCOUNT_INVALID_CREDENTIALS,
    ACCOUNT_SESSION_EXPIRED,
    ACCOUNT_SESSION_REVOKED,
    ACCOUNT_RATE_LIMITED,
} AccountStatus;

const char *account_status_code(AccountStatus status);
bool account_format_utc(time_t now, char timestamp[ACCOUNT_UTC_SIZE]);
bool account_valid_username(const char *username, size_t size);
bool account_valid_credentials(const char *username, size_t username_size, size_t password_size);
bool account_derive_hash(const char *password, size_t size, const unsigned char salt[ACCOUNT_SALT_SIZE],
                         int iterations, unsigned char hash[ACCOUNT_HASH_SIZE]);
bool account_hash_password(const char *password, size_t size,
                           const unsigned char salt[ACCOUNT_SALT_SIZE],
                           unsigned char hash[ACCOUNT_HASH_SIZE]);

AccountStatus account_reject(sqlite3 *db, const AccountRequest *request, AccountStatus status);
AccountStatus account_storage_error(DbStatus status);
AccountStatus account_audit_success(sqlite3 *db, const AccountRequest *request, const char *utc);
AccountStatus account_register(sqlite3 *db, const AccountRequest *request,
                               const char *username, size_t username_size,
                               const char *password, size_t password_size,
                               AccountProfile *profile);
AccountStatus account_me(sqlite3 *db, const AccountRequest *request, AccountProfile *profile);

#endif
