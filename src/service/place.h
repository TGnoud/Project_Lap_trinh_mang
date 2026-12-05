#ifndef PLACES_SERVICE_PLACE_H
#define PLACES_SERVICE_PLACE_H

#include "repository/place.h"
#include "service/account.h"

bool place_normalize_uuid(const char *text, size_t size, char output[PLACE_UUID_SIZE + 1]);
bool place_valid_category(const char *category);
bool place_valid_source(const char *source_type);

/* A NULL id requests a page using filter. */
AccountStatus place_read(sqlite3 *db, int64_t session_id, int64_t owner, const char *id,
                         const PlaceFilter *filter, PlaceRow *rows, size_t *count);
AccountStatus place_create(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const PlaceRow *row, const char *change_payload, int change_size);

#endif
