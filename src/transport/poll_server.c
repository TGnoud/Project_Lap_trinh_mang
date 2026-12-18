#include "transport/poll_server.h"

#include "transport/tcp.h"

#include <errno.h>
#include <netinet/in.h>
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

static void accept_clients(PollServer *server, int64_t now) {
    size_t slot = 0;
    for (int i = 0; i < POLL_ACCEPT_QUOTA && !stopping && !server->stopping; ++i) {
        struct sockaddr_in peer = {0};
        socklen_t peer_size = sizeof(peer);
        const int fd = accept(server->listener, (struct sockaddr *)&peer, &peer_size);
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
            .peer_ipv4 = peer.sin_addr.s_addr,
            .auth_deadline = server->dispatch_request != NULL ? now + AUTH_IDLE_TIMEOUT_MS : 0,
        };
    }
}

static int poll_timeout(const PollServer *server, int64_t now, int max_wait_ms) {
    // Giới hạn chờ để xử lý cả SIGTERM ngay trước khi vào poll().
    int64_t wait = max_wait_ms >= 0 ? max_wait_ms : POLL_STOP_CHECK_MS;
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        if (server->clients[i].fd < 0 || server->clients[i].session_suspended) {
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
    const WorkerIdentity identity = {
        .user_id = client->user_id, .session_id = client->session_id, .peer_ipv4 = client->peer_ipv4,
    };
    if (target != NULL && worker_submit(target, client->connection_id, identity, body, body_size)) {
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

static void finish_revocation(PollServer *server, int64_t session_id) {
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        Connection *client = &server->clients[i];
        if (client->fd >= 0 && client->session_id == session_id) {
            connection_close(client);
        }
    }
}

static void close_client(PollServer *server, Connection *client) {
    if (client->close_after_tx) {
        finish_revocation(server, client->session_id);
    } else {
        connection_close(client);
    }
}

static Connection *find_client(PollServer *server, uint64_t id) {
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        Connection *client = &server->clients[i];
        if (client->fd >= 0 && client->connection_id == id && !client->session_suspended) {
            return client;
        }
    }
    return NULL;
}

static void apply_revocation(PollServer *server, Connection *requester, const WorkerMessage *result,
                             int64_t now) {
    const int64_t session_id = result->identity.session_id;
    if (requester == NULL || requester->session_id != session_id || result->body == NULL ||
        connection_expired(requester, now) ||
        !connection_queue_frame(requester, result->body, result->body_size, now)) {
        finish_revocation(server, session_id);
        return;
    }
    requester->request_active = false;
    requester->auth_job_active = false;
    requester->auth_deadline = 0;
    requester->close_after_tx = true;
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        Connection *client = &server->clients[i];
        if (client != requester && client->fd >= 0 && client->session_id == session_id) {
            client->session_suspended = true;
        }
    }
}

static void mark_user_push_dirty(PollServer *server, int64_t user_id) {
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        Connection *client = &server->clients[i];
        if (client->fd >= 0 && client->user_id == user_id &&
            !client->session_suspended && !client->close_after_tx) {
            client->push_dirty = true;
        }
    }
}

static void release_acked_event(PollServer *server, int64_t user_id, int64_t event_id) {
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        Connection *client = &server->clients[i];
        if (client->fd >= 0 && client->user_id == user_id &&
            !client->session_suspended && !client->close_after_tx &&
            client->pending_event_id == event_id) {
            client->pending_event_id = 0;
            client->event_ack_deadline = 0;
            client->push_dirty = true;
        }
    }
}

// Đẩy tối đa 1 event chưa ACK mỗi socket (mô hình server push như 4-Chap4/chat_server.c).
static void pump_pushes(PollServer *server) {
    if (server->business_worker == NULL || server->dispatch_request == NULL) {
        return;
    }
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        Connection *client = &server->clients[i];
        if (client->fd < 0 || client->user_id <= 0 || !client->push_dirty ||
            client->push_query_active || client->pending_event_id > 0 ||
            client->session_suspended || client->close_after_tx ||
            client->tx_bytes >= TX_PAUSE_BYTES) {
            continue;
        }
        const WorkerIdentity identity = {
            .user_id = client->user_id,
            .session_id = client->session_id,
            .peer_ipv4 = client->peer_ipv4,
        };
        if (!worker_submit_push_fetch(server->business_worker, client->connection_id, identity)) {
            // Queue đầy: giữ push_dirty = true để tự thử lại khi có slot trống.
            return;
        }
        client->push_query_active = true;
        client->push_dirty = false;
    }
}

static void apply_result(PollServer *server, const WorkerMessage *result, int64_t now) {
    Connection *client = find_client(server, result->connection_id);
    if (result->effect == WORKER_PUSH_EVENT) {
        if (client == NULL || client->close_after_tx) {
            return;
        }
        client->push_query_active = false;
        if (result->event_id > 0 && result->body != NULL &&
            client->user_id == result->identity.user_id &&
            client->session_id == result->identity.session_id &&
            client->pending_event_id == 0) {
            if (connection_expired(client, now) ||
                !connection_queue_event(client, result->event_id, result->body,
                                        result->body_size, now)) {
                close_client(server, client);
            }
        }
        return;
    }
    if (result->effect == WORKER_REVOKE_SESSION) {
        apply_revocation(server, client, result, now);
        return;
    }
    if (client == NULL || client->close_after_tx) {
        if (result->effect == WORKER_NOTIFY_SHARE) {
            for (size_t i = 0; i < result->notify_count; ++i) {
                mark_user_push_dirty(server, result->notify_user_ids[i]);
            }
        } else if (result->effect == WORKER_ACK_EVENT) {
            release_acked_event(server, result->identity.user_id, result->event_id);
        }
        return;
    }
    if (result->body == NULL || connection_expired(client, now) ||
        !connection_queue_frame(client, result->body, result->body_size, now)) {
        close_client(server, client);
        if (result->effect == WORKER_NOTIFY_SHARE) {
            for (size_t i = 0; i < result->notify_count; ++i) {
                mark_user_push_dirty(server, result->notify_user_ids[i]);
            }
        } else if (result->effect == WORKER_ACK_EVENT) {
            release_acked_event(server, result->identity.user_id, result->event_id);
        }
        return;
    }
    client->request_active = false;
    if (result->effect == WORKER_ATTACH_SESSION) {
        client->session_id = result->identity.session_id;
        client->user_id = result->identity.user_id;
        client->push_dirty = true;
    } else if (result->effect == WORKER_NOTIFY_SHARE) {
        for (size_t i = 0; i < result->notify_count; ++i) {
            mark_user_push_dirty(server, result->notify_user_ids[i]);
        }
    } else if (result->effect == WORKER_ACK_EVENT) {
        release_acked_event(server, result->identity.user_id, result->event_id);
    }
    if (client->auth_job_active) {
        client->auth_deadline = client->user_id == 0 && server->dispatch_request != NULL
                                ? now + AUTH_IDLE_TIMEOUT_MS : 0;
    }
    client->auth_job_active = false;
}

static void drain_worker_results(PollServer *server, Worker *worker, int64_t now) {
    worker_drain_notify(worker);
    WorkerMessage result;
    while (worker_take_result(worker, &result)) {
        apply_result(server, &result, now);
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
        const Connection *client = &server->clients[i];
        fds[i + 3] = (struct pollfd){
            .fd = client->session_suspended ? -1 : client->fd,
            .events = client->fd >= 0 ? connection_events(client) : 0,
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

    // LOGIN, RESUME và LOGOUT hoàn tất FIFO trên cùng worker.
    if (fds[2].revents & POLLIN) {
        drain_worker_results(server, server->auth_worker, now);
    }
    if (fds[1].revents & POLLIN) {
        drain_worker_results(server, server->business_worker, now);
    }

    ConnectionDispatchFn dispatch = server->dispatch_request;
    if (dispatch == NULL && (server->business_worker != NULL || server->auth_worker != NULL)) {
        dispatch = dispatch_to_worker;
    }
    for (size_t i = 0; i < POLL_MAX_CLIENTS; ++i) {
        const short events = fds[i + 3].revents;
        Connection *client = &server->clients[i];
        if (client->fd >= 0 && !client->session_suspended &&
            (connection_expired(client, now) ||
             (events != 0 &&
              !connection_service_with_dispatch(client, events, now, dispatch, server)))) {
            close_client(server, client);
        }
    }

    if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fputs("Listening socket failed\n", stderr);
        return -1;
    }
    if (fds[0].revents & POLLIN) {
        accept_clients(server, now);
    }
    pump_pushes(server);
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

    // Bỏ qua SIGPIPE như bài 4-Chap4/chat_room_server.c và bắt SIGTERM/SIGINT để dừng sạch.
    signal(SIGPIPE, SIG_IGN);
    stopping = 0;
    struct sigaction action = {.sa_handler = stop_server};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) < 0 || sigaction(SIGINT, &action, NULL) < 0) {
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
