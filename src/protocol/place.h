#ifndef PLACES_PROTOCOL_PLACE_H
#define PLACES_PROTOCOL_PLACE_H

#include "protocol/dispatcher.h"
#include "service/place.h"

enum { PLACE_PAGE_BODY_MAX = 60 * 1024 };

/* Filter text is borrowed from payload until the query finishes. */
bool place_list_request(struct json_object *payload, PlaceFilter *filter);
bool place_get_request(struct json_object *payload, char id[PLACE_UUID_SIZE + 1]);
bool place_create_request(struct json_object *payload, PlaceRow *row);
bool place_update_request(struct json_object *payload, char id[PLACE_UUID_SIZE + 1],
                          int64_t *expected_version, PlacePatch *patch);
bool place_delete_request(struct json_object *payload, char id[PLACE_UUID_SIZE + 1],
                          int64_t *expected_version);
bool place_sync_request(struct json_object *payload, int64_t *cursor, int *limit);

struct json_object *place_get_response(struct json_object *id, const PlaceRow *row);
struct json_object *place_delete_response(struct json_object *id, const char *place_id,
                                          int64_t version, const char *deleted_at);
struct json_object *place_conflict_response(struct json_object *id, int64_t current_version);
/* count includes a lookahead row when present. Caller owns *response on success. */
AccountStatus place_list_response(struct json_object *id, const PlaceRow *rows, size_t count,
                                  size_t limit, struct json_object **response);
/* count includes a lookahead row when present. Caller owns *response on success. */
AccountStatus place_sync_response(struct json_object *id, int64_t cursor,
                                  const PlaceChangeRow *rows, size_t count, size_t limit,
                                  struct json_object **response);

#endif
