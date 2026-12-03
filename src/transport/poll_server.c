#include "transport/poll_server.h"

#include "transport/tcp.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;

static const char SERVER_BUSY_RESPONSE[] =
    "{\"v\":1,\"type\":\"response\",\"ok\":false,"
    "\"error\":{\"code\":\"SERVER_BUSY\",\"message\":\"Server busy\"}}";

static void stop_server(int signal_number) {
    (void)signal_number;
    stopping = 1;
}

int poll_server_init(PollServer *server, int listener) {
    if (set_nonblocking(listener, 1) < 0) {
        perror("fcntl");
        return -1;
    }
    memset(server, 0, sizeof(*server));
    server->listener = listener;
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        server->clients[i].fd = -1;
    }
    return 0;
}

void poll_server_stop(PollServer *server) {
    server->stopping = true;
}

void poll_server_destroy(PollServer *server) {
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        if (server->clients[i].fd >= 0) {
            connection_close(&server->clients[i]);
        }
    }
}

static void accept_clients(PollServer *server) {
    size_t slot = 0;
    for (int i = 0; i < POLL_ACCEPT_QUOTA && !stopping && !server->stopping; ++i) {
        const int fd = accept(server->listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                perror("accept");
            }
            return;
        }
        while (slot < POLL_MAX_CLIENTS && server->clients[slot].fd >= 0) {
            ++slot;
        }
        if (slot == POLL_MAX_CLIENTS || set_nonblocking(fd, 1) < 0) {
            close(fd);
            continue;
        }
        server->clients[slot] = (Connection){
            .fd = fd,
            .connection_id = ++server->next_connection_id,
        };
    }
}

static int poll_timeout(const PollServer *server, int64_t now, int max_wait_ms) {
    // Giới hạn chờ để xử lý cả SIGTERM ngay trước khi vào poll().
    int64_t wait = max_wait_ms >= 0 ? max_wait_ms : POLL_STOP_CHECK_MS;
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        if (server->clients[i].fd < 0) {
            continue;
        }
        const int64_t deadline = connection_deadline(&server->clients[i]);
        if (deadline != 0 && deadline - now < wait) {
            wait = deadline - now;
        }
    }
    return wait > 0 ? (int)wait : 0;
}

bool poll_submit_request(PollServer *server, Connection *client, PollRoute route,
                         const char *body, size_t body_size, int64_t now) {
    Worker *target = route == POLL_ROUTE_AUTH ? server->auth_worker : server->business_worker;
    if (target != NULL && worker_submit(target, client->connection_id, client->user_id, body, body_size)) {
        client->request_active = true;
        if (route == POLL_ROUTE_AUTH) {
            client->auth_job_active = true;
            client->auth_deadline = now + WORKER_AUTH_BUDGET_MS;
        }
        return true;
    }
    return false;
}

static bool dispatch_to_worker(Connection *client, const char *body, size_t body_size,
                               int64_t now, void *context) {
    PollServer *server = context;
    const PollRoute route = server->route_request != NULL
                                ? server->route_request(body, body_size)
                                : POLL_ROUTE_BUSINESS;
    if (poll_submit_request(server, client, route, body, body_size, now)) {
        return true;
    }
    return connection_queue_frame(client, SERVER_BUSY_RESPONSE,
                                  sizeof(SERVER_BUSY_RESPONSE) - 1, now);
}

static void drain_worker_results(PollServer *server, Worker *worker, int64_t now) {
    worker_drain_notify(worker);
    WorkerMessage result;
    while (worker_take_result(worker, &result)) {
        for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
            Connection *client = &server->clients[i];
            if (client->fd < 0 || client->connection_id != result.connection_id) {
                continue;
            }
            client->request_active = false;
            if (client->auth_job_active) {
                client->auth_deadline = 0;
            }
            client->auth_job_active = false;
            if (result.body == NULL ||
                !connection_queue_frame(client, result.body, result.body_size, now)) {
                connection_close(client);
            }
            break;
        }
        free(result.body);
    }
}

// Vòng poll() theo dõi listener, pipe worker và socket client như bài 4-Chap4/chat_room_server.c.
int poll_server_step(PollServer *server, int64_t now, int max_wait_ms) {
    struct pollfd fds[POLL_MAX_CLIENTS + 3];
    fds[0] = (struct pollfd){
        .fd = (stopping || server->stopping) ? -1 : server->listener,
        .events = POLLIN,
    };
    fds[1] = (struct pollfd){
        .fd = server->business_worker != NULL ? worker_notify_fd(server->business_worker) : -1,
        .events = POLLIN,
    };
    fds[2] = (struct pollfd){
        .fd = server->auth_worker != NULL ? worker_notify_fd(server->auth_worker) : -1,
        .events = POLLIN,
    };
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        fds[i + 3] = (struct pollfd){
            .fd = server->clients[i].fd,
            .events = server->clients[i].fd >= 0 ? connection_events(&server->clients[i]) : 0,
        };
    }

    const int wait = poll_timeout(server, now, max_wait_ms);
    if (poll(fds, POLL_MAX_CLIENTS + 3, wait) < 0) {
        if (errno == EINTR) {
            return 0;
        }
        perror("poll");
        return -1;
    }
    if (stopping || server->stopping) {
        return 0;
    }
    if (wait != 0) {
        now = monotonic_ms();
        if (now < 0) {
            perror("clock_gettime");
            return -1;
        }
    }

    ConnectionDispatchFn dispatch = server->dispatch_request;
    if (dispatch == NULL && (server->business_worker != NULL || server->auth_worker != NULL)) {
        dispatch = dispatch_to_worker;
    }
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        const short events = fds[i + 3].revents;
        if (server->clients[i].fd >= 0 &&
            (connection_expired(&server->clients[i], now) ||
             (events != 0 &&
              !connection_service_with_dispatch(&server->clients[i], events, now,
                                                dispatch, server)))) {
            connection_close(&server->clients[i]);
        }
    }

    if (fds[1].revents & POLLIN) {
        drain_worker_results(server, server->business_worker, now);
    }
    if (fds[2].revents & POLLIN) {
        drain_worker_results(server, server->auth_worker, now);
    }
    if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fputs("Listening socket failed\n", stderr);
        return -1;
    }
    if (fds[0].revents & POLLIN) {
        accept_clients(server);
    }
    return 0;
}

int run_poll_server_with_workers(int listener, const char *host, int port,
                                 Worker *business_worker, Worker *auth_worker,
                                 ConnectionDispatchFn dispatch) {
    static PollServer server;
    if (poll_server_init(&server, listener) < 0) {
        return 1;
    }
    server.business_worker = business_worker;
    server.auth_worker = auth_worker;
    server.dispatch_request = dispatch;

    stopping = 0;
    struct sigaction action = {.sa_handler = stop_server};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction");
        return 1;
    }

    printf("Listening on %s:%d\n", host, port);
    fflush(stdout);
    int status = 0;
    while (!stopping) {
        const int64_t now = monotonic_ms();
        if (now < 0) {
            perror("clock_gettime");
            status = 1;
            break;
        }
        if (poll_server_step(&server, now, POLL_STOP_CHECK_MS) < 0) {
            status = 1;
            break;
        }
    }
    poll_server_destroy(&server);
    return status;
}

int run_poll_server(int listener, const char *host, int port) {
    return run_poll_server_with_workers(listener, host, port, NULL, NULL, NULL);
}
