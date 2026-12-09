#ifndef PLACES_PROTOCOL_FRIEND_H
#define PLACES_PROTOCOL_FRIEND_H

#include "protocol/dispatcher.h"
#include "service/friend.h"

enum { FRIEND_PAGE_BODY_MAX = 60 * 1024 };

bool friend_request_parse(struct json_object *payload, char username[ACCOUNT_USERNAME_MAX + 1]);
bool friend_requests_parse(struct json_object *payload, FriendDirection *direction,
                           int64_t *after_id, int *limit);

struct json_object *friend_request_response(struct json_object *id, const FriendRequestRow *row);
/* count includes a lookahead row when present. Caller owns *response on success. */
AccountStatus friend_requests_response(struct json_object *id, const FriendRequestRow *rows,
                                       size_t count, size_t limit,
                                       struct json_object **response);

#endif
