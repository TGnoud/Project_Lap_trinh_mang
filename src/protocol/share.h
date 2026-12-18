#ifndef PLACES_PROTOCOL_SHARE_H
#define PLACES_PROTOCOL_SHARE_H

#include "common/types.h"
#include "protocol/dispatcher.h"

enum { INBOX_PAGE_BODY_MAX = 60 * 1024 };

bool share_tag_parse(struct json_object *payload, char place_id[PLACE_UUID_SIZE + 1],
                     int64_t *expected_version, int64_t recipient_ids[SHARE_MAX_RECIPIENTS],
                     size_t *recipient_count);
bool inbox_list_parse(struct json_object *payload, bool *unacked_only, int64_t *after_id,
                      int *limit);
bool inbox_ack_parse(struct json_object *payload, int64_t *event_id);
bool share_save_parse(struct json_object *payload, int64_t *share_id);

bool share_snapshot_decode(const char *snapshot_json, int snapshot_size, PlaceRow *row);
struct json_object *share_snapshot_json(const PlaceRow *row);
struct json_object *share_item_json(const ShareRow *row);
struct json_object *share_tag_response(struct json_object *id, const ShareRow *rows, size_t count);
/* count includes a lookahead row when present. Caller owns *response on success. */
AccountStatus inbox_list_response(struct json_object *id, const ShareRow *rows, size_t count,
                                  size_t limit, struct json_object **response);
struct json_object *inbox_ack_response(struct json_object *id, int64_t event_id);
struct json_object *share_tagged_event(const ShareRow *row);

#endif
