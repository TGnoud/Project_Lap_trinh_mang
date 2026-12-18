#include "service/account.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <string.h>
#include <time.h>

static bool utc_now(char timestamp[ACCOUNT_UTC_SIZE]) {
    return account_format_utc(time(NULL), timestamp);
}

bool account_derive_hash(const char *password, size_t size, const unsigned char salt[ACCOUNT_SALT_SIZE],
                         int iterations, unsigned char hash[ACCOUNT_HASH_SIZE]) {
    return size >= ACCOUNT_PASSWORD_MIN && size <= ACCOUNT_PASSWORD_MAX &&
           PKCS5_PBKDF2_HMAC(password, (int)size, salt, ACCOUNT_SALT_SIZE, iterations,
                             EVP_sha256(), ACCOUNT_HASH_SIZE, hash) == 1;
}

bool account_hash_password(const char *password, size_t size,
                           const unsigned char salt[ACCOUNT_SALT_SIZE],
                           unsigned char hash[ACCOUNT_HASH_SIZE]) {
    return account_derive_hash(password, size, salt, ACCOUNT_KDF_ITERATIONS, hash);
}

static AccountStatus store_registration(sqlite3 *db, const AccountRequest *request,
                                        AccountProfile *profile, const unsigned char *salt,
                                        const unsigned char *hash) {
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    status = account_insert(db, profile, salt, hash);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, status == DB_CONSTRAINT ? ACCOUNT_USER_EXISTS
                                                                    : account_storage_error(status));
    }
    AccountRequest created = *request;
    created.user_id = profile->user_id;
    const AccountStatus audit = account_audit_success(db, &created, profile->created_at);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    status = db_commit(db);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(status));
    }
    return ACCOUNT_OK;
}

AccountStatus account_register(sqlite3 *db, const AccountRequest *request,
                               const char *username, size_t username_size,
                               const char *password, size_t password_size, AccountProfile *profile) {
    if (request->user_id > 0) {
        return account_reject(db, request, ACCOUNT_INVALID_STATE);
    }
    if (!account_valid_credentials(username, username_size, password_size)) {
        return account_reject(db, request, ACCOUNT_INVALID_PAYLOAD);
    }
    *profile = (AccountProfile){0};
    memcpy(profile->username, username, username_size);
    unsigned char salt[ACCOUNT_SALT_SIZE];
    unsigned char hash[ACCOUNT_HASH_SIZE];
    AccountStatus status;
    if (!utc_now(profile->created_at) || RAND_bytes(salt, sizeof(salt)) != 1 ||
        !account_hash_password(password, password_size, salt, hash)) {
        status = account_reject(db, request, ACCOUNT_INTERNAL_ERROR);
    } else {
        status = store_registration(db, request, profile, salt, hash);
    }
    OPENSSL_cleanse(hash, sizeof(hash));
    return status;
}

AccountStatus account_me(sqlite3 *db, const AccountRequest *request, AccountProfile *profile) {
    if (request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    bool found;
    const DbStatus status = account_find(db, request->user_id, profile, &found);
    if (status != DB_OK || !found) {
        AccountRequest unknown = *request;
        unknown.user_id = 0;
        return account_reject(db, &unknown,
                              status == DB_OK ? ACCOUNT_NOT_FOUND : account_storage_error(status));
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!utc_now(utc)) {
        return account_reject(db, request, ACCOUNT_INTERNAL_ERROR);
    }
    return account_audit_success(db, request, utc);
}
