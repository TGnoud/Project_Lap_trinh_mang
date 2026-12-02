#ifndef PLACES_DISPATCHER_H
#define PLACES_DISPATCHER_H

#include <stddef.h>

struct json_object;

/* Accepts a body validated by FrameReader. Caller owns the response.
 * NULL means there is no response that can be sent for this request. */
struct json_object *dispatch_request(const char *body, size_t body_size);

#endif
