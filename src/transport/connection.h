#ifndef PLACES_CONNECTION_H
#define PLACES_CONNECTION_H

#include "protocol/frame.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    RX_TIMEOUT_MS = 10000,
    TX_TIMEOUT_MS = 15000,
    AUTH_IDLE_TIMEOUT_MS = 15000,
    TX_PAUSE_BYTES = 128 * 1024,
    TX_MAX_BYTES = 256 * 1024,
    IO_QUOTA = 64 * 1024,
};

typedef struct EchoFrame EchoFrame;

typedef struct {
    int fd;
    uint64_t connection_id;
    int64_t user_id; /* Positive only when the server has attached a session. */
    int64_t session_id;
    uint32_t peer_ipv4;
    FrameReader rx;
    EchoFrame *tx_first;
    EchoFrame *tx_last;
    size_t tx_bytes;
    size_t tx_offset;
    int64_t rx_deadline;
    int64_t tx_deadline;
    int64_t auth_deadline;
    bool read_eof;
    bool request_active;
    bool auth_job_active;
    bool session_suspended;
    bool close_after_tx;
} Connection;

typedef bool (*ConnectionDispatchFn)(Connection *client, const char *body,
                                     size_t body_size, int64_t now, void *context);

// Khởi tạo bằng {.fd = fd}, với fd là socket non-blocking.
short connection_events(const Connection *client);
int64_t connection_deadline(const Connection *client);
bool connection_expired(const Connection *client, int64_t now);
bool connection_queue_frame(Connection *client, const char *body, size_t body_size, int64_t now);
bool connection_service_with_dispatch(Connection *client, short events, int64_t now,
                                      ConnectionDispatchFn dispatch, void *context);
bool connection_service(Connection *client, short events, int64_t now);
void connection_close(Connection *client);

#endif
