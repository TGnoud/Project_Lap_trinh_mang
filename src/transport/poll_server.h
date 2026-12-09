#ifndef PLACES_POLL_SERVER_H
#define PLACES_POLL_SERVER_H

#include "transport/connection.h"
#include "transport/worker.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    POLL_MAX_CLIENTS = 256,
    POLL_ACCEPT_QUOTA = 16,
    POLL_STOP_CHECK_MS = 1000,
};

typedef enum {
    POLL_ROUTE_BUSINESS,
    POLL_ROUTE_AUTH,
} PollRoute;

typedef PollRoute (*PollRouteFn)(const char *body, size_t body_size);

typedef struct {
    int listener;
    uint64_t next_connection_id;
    bool stopping;
    Worker *business_worker;
    Worker *auth_worker;
    ConnectionDispatchFn dispatch_request;
    PollRouteFn route_request;
    Connection clients[POLL_MAX_CLIENTS];
} PollServer;

int poll_server_init(PollServer *server, int listener);
void poll_server_stop(PollServer *server);
void poll_server_destroy(PollServer *server);
int poll_server_step(PollServer *server, int64_t now, int max_wait_ms);
bool poll_submit_request(PollServer *server, Connection *client, PollRoute route,
                         const char *body, size_t body_size, int64_t now);

// Caller owns listener. The loop closes every accepted socket before returning.
int run_poll_server(int listener, const char *host, int port);
int run_poll_server_with_workers(int listener, const char *host, int port,
                                 Worker *business_worker, Worker *auth_worker,
                                 ConnectionDispatchFn dispatch);

#endif
