#ifndef PLACES_PROTOCOL_SHARE_H
#define PLACES_PROTOCOL_SHARE_H

#include "protocol/dispatcher.h"
#include "service/share.h"

bool share_tag_parse(struct json_object *payload, char place_id[PLACE_UUID_SIZE + 1],
                     int64_t *expected_version, int64_t recipient_ids[SHARE_MAX_RECIPIENTS],
                     size_t *recipient_count);
struct json_object *share_snapshot_json(const PlaceRow *row);
struct json_object *share_item_json(const ShareRow *row);
struct json_object *share_tag_response(struct json_object *id, const ShareRow *rows, size_t count);

#endif
