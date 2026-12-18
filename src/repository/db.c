#include "repository/db.h"

#include <stdio.h>
#include <stdlib.h>

DbStatus db_map_error(int sqlite_code) {
    const int base = sqlite_code & 0xff;
    if (base == SQLITE_OK || base == SQLITE_ROW || base == SQLITE_DONE) {
        return DB_OK;
    }
    if (base == SQLITE_BUSY || base == SQLITE_LOCKED) {
        return DB_BUSY;
    }
    if (base == SQLITE_CONSTRAINT) {
        return DB_CONSTRAINT;
    }
    return DB_ERROR;
}

DbStatus db_exec(sqlite3 *db, const char *sql) {
    char *error_message = NULL;
    const int rc = sqlite3_exec(db, sql, NULL, NULL, &error_message);
    const DbStatus status = db_map_error(rc);
    if (status != DB_OK && status != DB_BUSY && error_message != NULL) {
        fprintf(stderr, "sqlite: %s\n", error_message);
    }
    sqlite3_free(error_message);
    return status;
}

int db_open(const char *path, sqlite3 **out_db) {
    if (path == NULL || path[0] == '\0' || out_db == NULL) {
        return -1;
    }
    *out_db = NULL;

    sqlite3 *db = NULL;
    const int rc = sqlite3_open_v2(path, &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite_open: %s\n", db != NULL ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return -1;
    }
    sqlite3_busy_timeout(db, DB_BUSY_TIMEOUT_MS);
    if (db_exec(db, "PRAGMA foreign_keys = ON; PRAGMA journal_mode = WAL; "
                    "PRAGMA synchronous = NORMAL;") != DB_OK) {
        sqlite3_close(db);
        return -1;
    }
    *out_db = db;
    return 0;
}

void db_close(sqlite3 *db) {
    if (db != NULL) {
        sqlite3_close(db);
    }
}

DbStatus db_begin_immediate(sqlite3 *db) {
    return db_exec(db, "BEGIN IMMEDIATE;");
}

DbStatus db_commit(sqlite3 *db) {
    return db_exec(db, "COMMIT;");
}

void db_rollback(sqlite3 *db) {
    if (db != NULL && !sqlite3_get_autocommit(db)) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    }
}

int db_user_version(sqlite3 *db, int *version) {
    sqlite3_stmt *statement = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &statement, NULL) != SQLITE_OK) {
        return -1;
    }
    int result = -1;
    if (sqlite3_step(statement) == SQLITE_ROW) {
        *version = sqlite3_column_int(statement, 0);
        result = 0;
    }
    sqlite3_finalize(statement);
    return result;
}

enum { DB_MAX_MIGRATION_BYTES = 1024 * 1024 };

// Đọc toàn bộ tệp SQL bằng stdio như bài 1-Chap1/lab07_file_stdio.c.
static char *read_sql_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        perror(path);
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    const long length = ftell(file);
    if (length < 0 || length > DB_MAX_MIGRATION_BYTES || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *buffer = malloc((size_t)length + 1);
    if (buffer == NULL ||
        (length > 0 && fread(buffer, 1, (size_t)length, file) != (size_t)length)) {
        free(buffer);
        fclose(file);
        return NULL;
    }
    buffer[length] = '\0';
    fclose(file);
    return buffer;
}

DbStatus db_migrate(sqlite3 *db, const char *migrations_dir) {
    int version = 0;
    if (db_user_version(db, &version) != 0) {
        return DB_ERROR;
    }
    if (version == DB_SCHEMA_VERSION) {
        return DB_OK;
    }
    if (version < 0 || version > DB_SCHEMA_VERSION) {
        fputs("Unsupported schema version\n", stderr);
        return DB_ERROR;
    }

    const char *dir = migrations_dir != NULL ? migrations_dir : PLACES_MIGRATIONS_DIR;
    char path[1024];
    const int written = snprintf(path, sizeof(path), "%s/001_init.sql", dir);
    if (written < 0 || (size_t)written >= sizeof(path)) {
        return DB_ERROR;
    }
    char *sql = read_sql_file(path);
    if (sql == NULL) {
        return DB_ERROR;
    }

    DbStatus status = db_begin_immediate(db);
    if (status == DB_OK) {
        status = db_exec(db, sql);
        if (status == DB_OK) {
            status = db_exec(db, "PRAGMA user_version = 1;");
        }
        if (status == DB_OK) {
            status = db_commit(db);
        }
        if (status != DB_OK) {
            db_rollback(db);
        }
    }
    free(sql);
    return status;
}
