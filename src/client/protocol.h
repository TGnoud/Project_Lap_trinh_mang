#ifndef PLACES_CLIENT_PROTOCOL_H
#define PLACES_CLIENT_PROTOCOL_H

#include "client/cache.h"

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CLIENT_FRAME_INVALID,
    CLIENT_FRAME_RESPONSE,
    CLIENT_FRAME_EVENT,
} ClientFrameKind;

typedef struct {
    ClientFrameKind kind;
    struct json_object *root;
    const char *request_id;
    bool ok;
    struct json_object *data;
    const char *error_code;
    const char *error_message;
    int64_t current_version;
    const char *event_name;
    int64_t event_id;
} ClientFrame;

bool client_generate_uuid(char out[CLIENT_UUID_SIZE + 1]);
bool client_normalize_uuid(const char *text, char out[CLIENT_UUID_SIZE + 1]);

/* Takes ownership of payload in all cases. Caller frees *out_json on true. */
bool client_build_request(const char *request_id, const char *command,
                          struct json_object *payload, char **out_json, size_t *out_size);

/* Single demux reader classifying server frames by type (response vs event).
 * Expects body already validated as strict UTF-8 JSON object by FrameReader. */
bool client_parse_frame(const char *body, size_t body_size, ClientFrame *out);
void client_frame_release(ClientFrame *frame);

bool client_parse_place_json(struct json_object *object, ClientPlace *place);

#endif
