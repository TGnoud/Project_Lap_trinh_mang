#ifndef PLACES_PROTOCOL_FRIEND_H
#define PLACES_PROTOCOL_FRIEND_H

#include "protocol/dispatcher.h"
#include "service/friend.h"

enum { FRIEND_PAGE_BODY_MAX = 60 * 1024 };

bool friend_request_parse(struct json_object *payload, char username[ACCOUNT_USERNAME_MAX + 1]);
bool friend_requests_parse(struct json_object *payload, FriendDirection *direction,
                           int64_t *after_id, int *limit);
bool friend_respond_parse(struct json_object *payload, int64_t *friend_request_id,
                          FriendDecision *decision);
bool friend_remove_parse(struct json_object *payload, int64_t *friend_user_id);
bool friend_list_parse(struct json_object *payload, int64_t *after_id, int *limit);

struct json_object *friend_request_response(struct json_object *id, const FriendRequestRow *row);
struct json_object *friend_remove_response(struct json_object *id, int64_t friend_user_id);
/* count includes a lookahead row when present. Caller owns *response on success. */
AccountStatus friend_requests_response(struct json_object *id, const FriendRequestRow *rows,
                                       size_t count, size_t limit,
                                       struct json_object **response);
/* count includes a lookahead row when present. Caller owns *response on success. */
AccountStatus friend_list_response(struct json_object *id, const FriendRow *rows,
                                   size_t count, size_t limit,
                                   struct json_object **response);

#endif
