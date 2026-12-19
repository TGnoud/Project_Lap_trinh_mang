#include "repository/account.h"

#include <limits.h>
#include <string.h>

DbStatus account_insert(sqlite3 *db, AccountProfile *profile,
                        const unsigned char salt[ACCOUNT_SALT_SIZE],
                        const unsigned char hash[ACCOUNT_HASH_SIZE]) {
    static const char sql[] =
        "INSERT INTO users(username,password_salt,password_hash,kdf_algo,kdf_iterations,created_at)"
        " VALUES(?1,?2,?3,'PBKDF2-HMAC-SHA256',?4,?5) ON CONFLICT(username) DO NOTHING;";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    DbStatus status = DB_ERROR;
    if (sqlite3_bind_text(stmt, 1, profile->username, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_blob(stmt, 2, salt, ACCOUNT_SALT_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_blob(stmt, 3, hash, ACCOUNT_HASH_SIZE, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int(stmt, 4, ACCOUNT_KDF_ITERATIONS) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 5, profile->created_at, -1, SQLITE_STATIC) == SQLITE_OK) {
        const int step = sqlite3_step(stmt);
        if (step == SQLITE_DONE) {
            status = sqlite3_changes(db) == 0 ? DB_CONSTRAINT : DB_OK;
            if (status == DB_OK) {
                profile->user_id = sqlite3_last_insert_rowid(db);
            }
        } else if (db_map_error(step) == DB_BUSY) {
            status = DB_BUSY;
        }
    }
    sqlite3_finalize(stmt);
    return status;
}

static DbStatus read_profile(sqlite3_stmt *stmt, int id_col, int64_t known_id, int username_col,
                             int created_col, AccountProfile *profile, bool *found) {
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        return db_map_error(rc);
    }
    const int64_t user_id = id_col >= 0 ? sqlite3_column_int64(stmt, id_col) : known_id;
    const unsigned char *username = sqlite3_column_text(stmt, username_col);
    const unsigned char *created_at = sqlite3_column_text(stmt, created_col);
    const int username_size = sqlite3_column_bytes(stmt, username_col);
    const int created_at_size = sqlite3_column_bytes(stmt, created_col);
    if (user_id <= 0 || username == NULL || username_size <= 0 ||
        username_size > ACCOUNT_USERNAME_MAX || created_at == NULL ||
        created_at_size != ACCOUNT_UTC_SIZE - 1) {
        return DB_ERROR;
    }
    *profile = (AccountProfile){.user_id = user_id};
    memcpy(profile->username, username, (size_t)username_size);
    memcpy(profile->created_at, created_at, (size_t)created_at_size);
    *found = true;
    return DB_OK;
}

DbStatus account_find(sqlite3 *db, int64_t user_id, AccountProfile *profile, bool *found) {
    static const char sql[] = "SELECT username,created_at FROM users WHERE id=?1;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    const int bind = sqlite3_bind_int64(stmt, 1, user_id);
    const DbStatus status = bind == SQLITE_OK
        ? read_profile(stmt, -1, user_id, 0, 1, profile, found)
        : db_map_error(bind);
    sqlite3_finalize(stmt);
    return status;
}

DbStatus account_find_by_username(sqlite3 *db, const char *username, AccountProfile *profile,
                                  bool *found) {
    static const char sql[] = "SELECT id,username,created_at FROM users WHERE username=?1;";
    sqlite3_stmt *stmt = NULL;
    *found = false;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    const int bind = sqlite3_bind_text(stmt, 1, username, -1, SQLITE_STATIC);
    const DbStatus status = bind == SQLITE_OK
        ? read_profile(stmt, 0, 0, 1, 2, profile, found)
        : db_map_error(bind);
    sqlite3_finalize(stmt);
    return status;
}

DbStatus account_find_verifier(sqlite3 *db, const char *username, AccountVerifier *verifier) {
    static const char sql[] =
        "SELECT id,password_salt,password_hash,kdf_algo,kdf_iterations FROM users WHERE username=?1;";
    sqlite3_stmt *stmt = NULL;
    *verifier = (AccountVerifier){.iterations = ACCOUNT_KDF_ITERATIONS};
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && (rc = sqlite3_bind_text(stmt, 1, username, -1, SQLITE_STATIC)) == SQLITE_OK &&
        (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const void *salt = sqlite3_column_blob(stmt, 1);
        const void *hash = sqlite3_column_blob(stmt, 2);
        const unsigned char *algo = sqlite3_column_text(stmt, 3);
        const int64_t iterations = sqlite3_column_int64(stmt, 4);
        if (salt == NULL || sqlite3_column_bytes(stmt, 1) != ACCOUNT_SALT_SIZE ||
            hash == NULL || sqlite3_column_bytes(stmt, 2) != ACCOUNT_HASH_SIZE ||
            algo == NULL || strcmp((const char *)algo, "PBKDF2-HMAC-SHA256") != 0 ||
            iterations <= 0 || iterations > INT_MAX) {
            rc = SQLITE_ERROR;
        } else {
            verifier->user_id = sqlite3_column_int64(stmt, 0);
            verifier->iterations = (int)iterations;
            memcpy(verifier->salt, salt, ACCOUNT_SALT_SIZE);
            memcpy(verifier->hash, hash, ACCOUNT_HASH_SIZE);
        }
    }
    sqlite3_finalize(stmt);
    return db_map_error(rc);
}

DbStatus account_insert_audit(sqlite3 *db, const AccountRequest *request, const char *utc,
                              const char *result_code) {
    static const char sql[] =
        "INSERT INTO activity_log(created_at,user_id,request_id,connection_id,action,result_code)"
        " VALUES(?1,?2,?3,?4,?5,?6);";
    sqlite3_stmt *stmt = NULL;
    const int prepare = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (prepare != SQLITE_OK) {
        return db_map_error(prepare);
    }
    const int identity = request->user_id > 0 ? sqlite3_bind_int64(stmt, 2, request->user_id)
                                              : sqlite3_bind_null(stmt, 2);
    const int req_id = request->request_id != NULL && request->request_id_size > 0
        ? sqlite3_bind_text(stmt, 3, request->request_id, request->request_id_size, SQLITE_STATIC)
        : sqlite3_bind_null(stmt, 3);
    DbStatus status = DB_ERROR;
    if (identity == SQLITE_OK && req_id == SQLITE_OK &&
        sqlite3_bind_text(stmt, 1, utc, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)request->connection_id) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 5, request->action, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 6, result_code, -1, SQLITE_STATIC) == SQLITE_OK) {
        status = db_map_error(sqlite3_step(stmt));
    }
    sqlite3_finalize(stmt);
    return status;
}
