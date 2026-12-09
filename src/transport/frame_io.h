#ifndef PLACES_FRAME_IO_H
#define PLACES_FRAME_IO_H

#include "protocol/frame.h"

#include <stdint.h>

typedef struct {
    unsigned char bytes[1024];
    size_t size;
    size_t offset;
    FrameReader reader;
} FrameInput;

int send_frame(int fd, const char *body, size_t body_size);

/* Start input with {0}; reset its reader before closing. */
/* Returns 1 for a frame, 0 for clean EOF, or -1 for an error. */
int receive_frame(int fd, FrameInput *input);

/* Absolute monotonic deadline shared by send and receive. Timeout sets ETIMEDOUT. */
int send_frame_until(int fd, const char *body, size_t body_size, int64_t deadline_ms);
int receive_frame_until(int fd, FrameInput *input, int64_t deadline_ms);

#endif
