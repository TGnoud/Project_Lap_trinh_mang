#ifndef PLACES_DB_H
#define PLACES_DB_H

#include <sqlite3.h>

enum {
    DB_SCHEMA_VERSION = 1,
    DB_BUSY_TIMEOUT_MS = 100,
};

typedef enum {
    DB_OK = 0,
    DB_BUSY = 1,
    DB_CONSTRAINT = 2,
    DB_ERROR = 3,
} DbStatus;

DbStatus db_map_error(int sqlite_code);

/* Opens a local SQLite database with WAL, foreign keys, and 100 ms busy timeout. */
int db_open(const char *path, sqlite3 **out_db);
void db_close(sqlite3 *db);

DbStatus db_exec(sqlite3 *db, const char *sql);
DbStatus db_begin_immediate(sqlite3 *db);
DbStatus db_commit(sqlite3 *db);
void db_rollback(sqlite3 *db);

int db_user_version(sqlite3 *db, int *version);
DbStatus db_migrate(sqlite3 *db, const char *migrations_dir);

#endif
