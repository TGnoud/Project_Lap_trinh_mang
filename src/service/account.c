#include "service/account.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

const char *account_status_code(AccountStatus status) {
    static const char *const codes[] = {
        [ACCOUNT_OK] = "OK",
        [ACCOUNT_INVALID_PAYLOAD] = "VALIDATION_ERROR",
        [ACCOUNT_AUTH_REQUIRED] = "AUTH_REQUIRED",
        [ACCOUNT_INVALID_STATE] = "INVALID_STATE",
        [ACCOUNT_USER_EXISTS] = "USER_EXISTS",
        [ACCOUNT_NOT_FOUND] = "NOT_FOUND",
        [ACCOUNT_ID_CONFLICT] = "ID_CONFLICT",
        [ACCOUNT_CONFLICT] = "CONFLICT",
        [ACCOUNT_REQUEST_PENDING] = "REQUEST_PENDING",
        [ACCOUNT_ALREADY_FRIENDS] = "ALREADY_FRIENDS",
        [ACCOUNT_INVALID_TRANSITION] = "INVALID_TRANSITION",
        [ACCOUNT_NOT_FRIENDS] = "NOT_FRIENDS",
        [ACCOUNT_DB_BUSY] = "DB_BUSY",
        [ACCOUNT_INTERNAL_ERROR] = "INTERNAL_ERROR",
        [ACCOUNT_INVALID_CREDENTIALS] = "INVALID_CREDENTIALS",
        [ACCOUNT_SESSION_EXPIRED] = "SESSION_EXPIRED",
        [ACCOUNT_SESSION_REVOKED] = "SESSION_REVOKED",
        [ACCOUNT_RATE_LIMITED] = "RATE_LIMITED",
    };
    return codes[status];
}

bool account_format_utc(time_t now, char timestamp[ACCOUNT_UTC_SIZE]) {
    struct tm utc;
    return now != (time_t)-1 && gmtime_r(&now, &utc) != NULL &&
           strftime(timestamp, ACCOUNT_UTC_SIZE, "%Y-%m-%dT%H:%M:%SZ", &utc) == ACCOUNT_UTC_SIZE - 1;
}

static bool utc_now(char timestamp[ACCOUNT_UTC_SIZE]) {
    return account_format_utc(time(NULL), timestamp);
}

static bool valid_username(const char *username, size_t size) {
    if (size < 3 || size > ACCOUNT_USERNAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < size; ++i) {
        const char byte = username[i];
        if (!((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '_')) {
            return false;
        }
    }
    return true;
}

bool account_valid_username(const char *username, size_t size) {
    return valid_username(username, size);
}

bool account_valid_credentials(const char *username, size_t username_size, size_t password_size) {
    return valid_username(username, username_size) && password_size >= 8 && password_size <= 128;
}

bool account_derive_hash(const char *password, size_t size, const unsigned char salt[ACCOUNT_SALT_SIZE],
                         int iterations, unsigned char hash[ACCOUNT_HASH_SIZE]) {
    return size >= 8 && size <= 128 &&
           PKCS5_PBKDF2_HMAC(password, (int)size, salt, ACCOUNT_SALT_SIZE, iterations,
                             EVP_sha256(), ACCOUNT_HASH_SIZE, hash) == 1;
}

bool account_hash_password(const char *password, size_t size,
                           const unsigned char salt[ACCOUNT_SALT_SIZE],
                           unsigned char hash[ACCOUNT_HASH_SIZE]) {
    return account_derive_hash(password, size, salt, ACCOUNT_KDF_ITERATIONS, hash);
}

AccountStatus account_storage_error(DbStatus status) {
    return status == DB_BUSY ? ACCOUNT_DB_BUSY : ACCOUNT_INTERNAL_ERROR;
}

static AccountStatus audit_failure(DbStatus status) {
    fputs("Account audit write failed\n", stderr);
    return account_storage_error(status);
}

AccountStatus account_audit_success(sqlite3 *db, const AccountRequest *request, const char *utc) {
    const DbStatus status = account_insert_audit(db, request, utc, account_status_code(ACCOUNT_OK));
    return status == DB_OK ? ACCOUNT_OK : audit_failure(status);
}

AccountStatus account_reject(sqlite3 *db, const AccountRequest *request, AccountStatus status) {
    char utc[ACCOUNT_UTC_SIZE];
    if (!utc_now(utc)) {
        fputs("Account audit time unavailable\n", stderr);
    } else {
        const DbStatus audit = account_insert_audit(db, request, utc, account_status_code(status));
        if (audit != DB_OK) {
            audit_failure(audit);
        }
    }
    return status;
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
