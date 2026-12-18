#ifndef PLACES_DISPATCHER_H
#define PLACES_DISPATCHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct json_object;

typedef enum {
    COMMAND_LOCAL,
    COMMAND_REGISTER,
    COMMAND_ME,
    COMMAND_LOGIN,
    COMMAND_RESUME,
    COMMAND_LOGOUT,
    COMMAND_PLACE_LIST,
    COMMAND_PLACE_GET,
    COMMAND_PLACE_CREATE,
    COMMAND_PLACE_UPDATE,
    COMMAND_PLACE_DELETE,
    COMMAND_SYNC_PULL,
    COMMAND_FRIEND_REQUEST,
    COMMAND_FRIEND_REQUESTS,
    COMMAND_FRIEND_RESPOND,
    COMMAND_FRIEND_REMOVE,
    COMMAND_FRIEND_LIST,
    COMMAND_SHARE_TAG,
    COMMAND_INBOX_LIST,
    COMMAND_INBOX_ACK,
    COMMAND_SHARE_SAVE,
} RequestCommand;

typedef struct {
    RequestCommand command;
    struct json_object *root;
    struct json_object *id;
    struct json_object *payload;
    struct json_object *response;
} DispatchRequest;

/* Accepts a body validated by FrameReader. id and payload are borrowed from root.
 * A local command with a NULL response asks the reactor to close. */
DispatchRequest dispatch_request(const char *body, size_t body_size);
void dispatch_release(DispatchRequest *request);

/* Adds a non-NULL value and consumes its reference even on failure. */
bool dispatch_add_field(struct json_object *object, const char *key, struct json_object *value);

/* The success response takes ownership of data even on failure. */
struct json_object *dispatch_success(struct json_object *id, struct json_object *data);
struct json_object *dispatch_error(struct json_object *id, const char *code, const char *message);
/* The event envelope takes ownership of data even on failure. */
struct json_object *dispatch_event(const char *event_name, int64_t event_id,
                                   struct json_object *data);

#endif
