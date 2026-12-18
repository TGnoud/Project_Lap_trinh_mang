#include "service/session.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <string.h>

static int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

bool session_token_digest(const char *token, size_t size, unsigned char digest[SESSION_SECRET_SIZE]) {
    if (size != SESSION_TOKEN_SIZE) {
        return false;
    }
    unsigned char random[SESSION_SECRET_SIZE];
    for (size_t i = 0; i < sizeof(random); ++i) {
        const int high = hex_value(token[2 * i]);
        const int low = hex_value(token[2 * i + 1]);
        if (high < 0 || low < 0) {
            OPENSSL_cleanse(random, sizeof(random));
            return false;
        }
        random[i] = (unsigned char)(high * 16 + low);
    }
    const bool ok = SHA256(random, sizeof(random), digest) != NULL;
    OPENSSL_cleanse(random, sizeof(random));
    return ok;
}

static bool create_token(char token[SESSION_TOKEN_SIZE + 1], unsigned char digest[SESSION_SECRET_SIZE]) {
    static const char hex[] = "0123456789abcdef";
    unsigned char random[SESSION_SECRET_SIZE];
    const bool ok = RAND_bytes(random, sizeof(random)) == 1 &&
                    SHA256(random, sizeof(random), digest) != NULL;
    if (ok) {
        for (size_t i = 0; i < sizeof(random); ++i) {
            token[2 * i] = hex[random[i] >> 4];
            token[2 * i + 1] = hex[random[i] & 15];
        }
        token[SESSION_TOKEN_SIZE] = '\0';
    }
    OPENSSL_cleanse(random, sizeof(random));
    return ok;
}

AccountStatus session_state(const SessionRecord *session, const char *utc) {
    if (session->revoked) {
        return ACCOUNT_SESSION_REVOKED;
    }
    // SQLite giữ timestamp UTC RFC3339 cùng độ dài nên so sánh chuỗi theo thứ tự thời gian.
    return strcmp(session->expires_at, utc) <= 0 ? ACCOUNT_SESSION_EXPIRED : ACCOUNT_OK;
}

static AccountStatus bound_session(sqlite3 *db, int64_t session_id, int64_t user_id, const char *utc) {
    if (session_id <= 0 || user_id <= 0) {
        return ACCOUNT_AUTH_REQUIRED;
    }
    SessionRecord session;
    const DbStatus db_status = session_find(db, session_id, NULL, &session);
    if (db_status != DB_OK) {
        return account_storage_error(db_status);
    }
    if (session.id == 0 || session.user_id != user_id) {
        return ACCOUNT_SESSION_REVOKED;
    }
    return session_state(&session, utc);
}

AccountStatus session_check(sqlite3 *db, int64_t session_id, int64_t user_id) {
    char utc[ACCOUNT_UTC_SIZE];
    return account_format_utc(time(NULL), utc) ? bound_session(db, session_id, user_id, utc)
                                              : ACCOUNT_INTERNAL_ERROR;
}

/* Called with a write transaction. Account audit and the mutation commit together. */
static AccountStatus finish_mutation(sqlite3 *db, const AccountRequest *request, const char *utc,
                                     DbStatus written) {
    AccountStatus status = written == DB_OK ? account_audit_success(db, request, utc)
                                            : account_storage_error(written);
    if (status == ACCOUNT_OK) {
        const DbStatus committed = db_commit(db);
        if (committed == DB_OK) {
            return ACCOUNT_OK;
        }
        status = account_storage_error(committed);
    }
    db_rollback(db);
    return status;
}

static AccountStatus verify_password(sqlite3 *db, const char *username, const char *password,
                                     size_t size, int64_t *user_id) {
    AccountVerifier verifier;
    const DbStatus db_status = account_find_verifier(db, username, &verifier);
    if (db_status != DB_OK) {
        return account_storage_error(db_status);
    }
    unsigned char candidate[ACCOUNT_HASH_SIZE];
    const bool derived = account_derive_hash(password, size, verifier.salt, verifier.iterations, candidate);
    const bool equal = derived && CRYPTO_memcmp(candidate, verifier.hash, sizeof(candidate)) == 0;
    *user_id = verifier.user_id;
    OPENSSL_cleanse(candidate, sizeof(candidate));
    OPENSSL_cleanse(&verifier, sizeof(verifier));
    if (!derived) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    return equal && *user_id > 0 ? ACCOUNT_OK : ACCOUNT_INVALID_CREDENTIALS;
}

AccountStatus session_login(sqlite3 *db, const AccountRequest *request, const char *username,
                            const char *password, size_t password_size, SessionRecord *session,
                            char token[SESSION_TOKEN_SIZE + 1]) {
    *session = (SessionRecord){0};
    const AccountStatus verified = verify_password(db, username, password, password_size, &session->user_id);
    if (verified != ACCOUNT_OK) {
        return verified;
    }
    const time_t now = time(NULL);
    char utc[ACCOUNT_UTC_SIZE];
    unsigned char digest[SESSION_SECRET_SIZE];
    if (!account_format_utc(now, utc) ||
        !account_format_utc(now + SESSION_TTL_SECONDS, session->expires_at) ||
        !create_token(token, digest)) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    const DbStatus begin = db_begin_immediate(db);
    if (begin != DB_OK) {
        OPENSSL_cleanse(digest, sizeof(digest));
        OPENSSL_cleanse(token, SESSION_TOKEN_SIZE + 1);
        return account_storage_error(begin);
    }
    AccountRequest audit = *request;
    audit.user_id = session->user_id;
    const AccountStatus result = finish_mutation(db, &audit, utc, session_insert(db, session, digest, utc));
    OPENSSL_cleanse(digest, sizeof(digest));
    if (result != ACCOUNT_OK) {
        OPENSSL_cleanse(token, SESSION_TOKEN_SIZE + 1);
    }
    return result;
}

AccountStatus session_resume(sqlite3 *db, const AccountRequest *request, const unsigned char *digest,
                             SessionRecord *session) {
    const DbStatus found = session_find(db, 0, digest, session);
    if (found != DB_OK) {
        return account_storage_error(found);
    }
    if (session->id == 0) {
        return ACCOUNT_INVALID_CREDENTIALS;
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        return ACCOUNT_INTERNAL_ERROR;
    }
    const AccountStatus state = session_state(session, utc);
    if (state != ACCOUNT_OK) {
        return state;
    }
    AccountRequest audit = *request;
    audit.user_id = session->user_id;
    return account_audit_success(db, &audit, utc);
}

AccountStatus session_logout(sqlite3 *db, const AccountRequest *request, int64_t session_id) {
    if (session_id <= 0 || request->user_id <= 0) {
        return ACCOUNT_AUTH_REQUIRED;
    }
    const DbStatus begin = db_begin_immediate(db);
    if (begin != DB_OK) {
        return account_storage_error(begin);
    }
    char utc[ACCOUNT_UTC_SIZE];
    const AccountStatus state = account_format_utc(time(NULL), utc)
        ? bound_session(db, session_id, request->user_id, utc) : ACCOUNT_INTERNAL_ERROR;
    if (state != ACCOUNT_OK) {
        db_rollback(db);
        return state;
    }
    return finish_mutation(db, request, utc, session_set_revoked(db, session_id, utc));
}
