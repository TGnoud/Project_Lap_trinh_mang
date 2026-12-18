#ifndef PLACES_SERVICE_ACCOUNT_H
#define PLACES_SERVICE_ACCOUNT_H

#include "service/audit.h"

#include <stddef.h>

bool account_derive_hash(const char *password, size_t size, const unsigned char salt[ACCOUNT_SALT_SIZE],
                         int iterations, unsigned char hash[ACCOUNT_HASH_SIZE]);
bool account_hash_password(const char *password, size_t size,
                           const unsigned char salt[ACCOUNT_SALT_SIZE],
                           unsigned char hash[ACCOUNT_HASH_SIZE]);

AccountStatus account_register(sqlite3 *db, const AccountRequest *request,
                               const char *username, size_t username_size,
                               const char *password, size_t password_size,
                               AccountProfile *profile);
AccountStatus account_me(sqlite3 *db, const AccountRequest *request, AccountProfile *profile);

#endif
