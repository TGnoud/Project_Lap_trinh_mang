#ifndef PLACES_REPOSITORY_PLACE_H
#define PLACES_REPOSITORY_PLACE_H

#include "repository/db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    PLACE_UUID_SIZE = 36,
    PLACE_DEFAULT_LIMIT = 20,
    PLACE_MAX_LIMIT = 50,
    PLACE_NAME_MAX = 200,
    PLACE_ADDRESS_MAX = 500,
    PLACE_NOTE_MAX = 2000,
};

typedef struct {
    const char *category;
    const char *source_type;
    char after_id[PLACE_UUID_SIZE + 1];
    int limit;
} PlaceFilter;

typedef struct {
    char id[PLACE_UUID_SIZE + 1];
    char name[PLACE_NAME_MAX + 1];
    char address[PLACE_ADDRESS_MAX + 1];
    char category[8];
    char note[PLACE_NOTE_MAX + 1];
    char source_type[7];
    char created_at[40];
    char updated_at[40];
    char shared_by[33];
    int name_size;
    int address_size;
    int note_size;
    int shared_by_size;
    int64_t version;
    int64_t source_share_id;
} PlaceRow;

typedef struct {
    bool has_name;
    bool has_address;
    bool has_category;
    bool has_note;
    char name[PLACE_NAME_MAX + 1];
    char address[PLACE_ADDRESS_MAX + 1];
    char category[8];
    char note[PLACE_NOTE_MAX + 1];
    int name_size;
    int address_size;
    int note_size;
} PlacePatch;

typedef struct {
    int64_t seq;
    int64_t version;
    char place_id[PLACE_UUID_SIZE + 1];
    char op[8];
    char created_at[40];
    char *payload_json;
    int payload_size;
} PlaceChangeRow;

/* rows must have space for filter->limit + 1 entries, including one lookahead. */
DbStatus place_select_page(sqlite3 *db, int64_t owner, const PlaceFilter *filter,
                           PlaceRow *rows, size_t *count);
DbStatus place_select_one(sqlite3 *db, int64_t owner, const char *id, PlaceRow *row, size_t *count);
DbStatus place_insert_own(sqlite3 *db, int64_t owner, const PlaceRow *row);
DbStatus place_update_cas(sqlite3 *db, int64_t owner, const PlaceRow *row,
                          int64_t expected_version);
DbStatus place_mark_deleted(sqlite3 *db, int64_t owner, const char *id, int64_t expected_version,
                            int64_t new_version, const char *utc);
DbStatus place_insert_change(sqlite3 *db, int64_t owner, const char *place_id, int64_t version,
                             const char *op, const char *payload_json, int payload_size,
                             const char *utc);
/* rows must have space for limit + 1 entries, including one lookahead. */
DbStatus place_select_changes(sqlite3 *db, int64_t owner, int64_t cursor, int limit,
                              PlaceChangeRow *rows, size_t *count);
void place_changes_free(PlaceChangeRow *rows, size_t count);

#endif
