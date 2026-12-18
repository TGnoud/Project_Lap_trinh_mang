#ifndef PLACES_SERVICE_PLACE_H
#define PLACES_SERVICE_PLACE_H

#include "repository/place.h"
#include "service/account.h"

typedef bool (*PlaceChangeEncoder)(const PlaceRow *row, const char **payload_json,
                                   int *payload_size, void *context);

/* A NULL id requests a page using filter. */
AccountStatus place_read(sqlite3 *db, int64_t session_id, int64_t owner, const char *id,
                         const PlaceFilter *filter, PlaceRow *rows, size_t *count);
AccountStatus place_create(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const PlaceRow *row, const char *change_payload, int change_size);
AccountStatus place_update(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const char *id, int64_t expected_version, const PlacePatch *patch,
                           const char *utc, PlaceChangeEncoder encode_change, void *encode_context,
                           PlaceRow *updated_out, int64_t *current_version);
AccountStatus place_delete(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const char *id, int64_t expected_version, const char *utc,
                           int64_t *new_version, int64_t *current_version);
/* rows must have space for limit + 1 entries, including one lookahead. */
AccountStatus place_sync(sqlite3 *db, int64_t session_id, int64_t owner, int64_t cursor,
                         int limit, PlaceChangeRow *rows, size_t *count);

#endif
