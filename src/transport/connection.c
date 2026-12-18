#include "transport/connection.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct TxFrame {
    TxFrame *next;
    size_t size;
    int64_t event_id;
    unsigned char bytes[];
};

short connection_events(const Connection *client) {
    short events = 0;
    if (!client->read_eof && !client->close_after_tx && !client->request_active &&
        client->tx_bytes < TX_PAUSE_BYTES) {
        events |= POLLIN;
    }
    if (client->tx_first != NULL) {
        events |= POLLOUT;
    }
    return events;
}

int64_t connection_deadline(const Connection *client) {
    int64_t nearest = client->rx_deadline;
    if (client->tx_deadline != 0 && (nearest == 0 || client->tx_deadline < nearest)) {
        nearest = client->tx_deadline;
    }
    if ((client->user_id == 0 || client->auth_job_active) && client->auth_deadline != 0 &&
        (nearest == 0 || client->auth_deadline < nearest)) {
        nearest = client->auth_deadline;
    }
    if (client->pending_event_id > 0 && client->event_ack_deadline != 0 &&
        (nearest == 0 || client->event_ack_deadline < nearest)) {
        nearest = client->event_ack_deadline;
    }
    return nearest;
}

bool connection_expired(const Connection *client, int64_t now) {
    if (client->rx_deadline != 0 && now >= client->rx_deadline) {
        fprintf(stderr, "RX frame timeout on fd %d\n", client->fd);
        return true;
    }
    if (client->tx_deadline != 0 && now >= client->tx_deadline) {
        fprintf(stderr, "TX stalled on fd %d\n", client->fd);
        return true;
    }
    if ((client->user_id == 0 || client->auth_job_active) &&
        client->auth_deadline != 0 && now >= client->auth_deadline) {
        fprintf(stderr, "Auth timeout on fd %d\n", client->fd);
        return true;
    }
    if (client->pending_event_id > 0 && client->event_ack_deadline != 0 &&
        now >= client->event_ack_deadline) {
        fprintf(stderr, "Event ACK timeout on fd %d\n", client->fd);
        return true;
    }
    return false;
}

static void drop_sent_frame(Connection *client) {
    TxFrame *frame = client->tx_first;
    client->tx_first = frame->next;
    client->tx_bytes -= sizeof(*frame) + frame->size;
    client->tx_offset = 0;
    free(frame);
    if (client->tx_first == NULL) {
        client->tx_last = NULL;
        client->tx_deadline = 0;
    }
}

void connection_close(Connection *client) {
    frame_reset(&client->rx);
    while (client->tx_first != NULL) {
        drop_sent_frame(client);
    }
    close(client->fd);
    *client = (Connection){.fd = -1};
}

static bool queue_frame(Connection *client, int64_t event_id, const char *body,
                        size_t body_size, int64_t now) {
    unsigned char header[FRAME_HEADER_SIZE];
    if (!frame_encode_header(body_size, header)) {
        return false;
    }
    const size_t wire_size = FRAME_HEADER_SIZE + body_size;
    const size_t allocation = sizeof(TxFrame) + wire_size;
    if (allocation > TX_MAX_BYTES - client->tx_bytes) {
        fprintf(stderr, "TX limit on fd %d\n", client->fd);
        return false;
    }
    TxFrame *frame = malloc(allocation);
    if (frame == NULL) {
        perror("malloc");
        return false;
    }
    frame->next = NULL;
    frame->size = wire_size;
    frame->event_id = event_id;
    memcpy(frame->bytes, header, FRAME_HEADER_SIZE);
    memcpy(frame->bytes + FRAME_HEADER_SIZE, body, body_size);
    if (client->tx_last == NULL) {
        client->tx_first = frame;
        client->tx_deadline = now + TX_TIMEOUT_MS;
    } else {
        client->tx_last->next = frame;
    }
    client->tx_last = frame;
    client->tx_bytes += allocation;
    return true;
}

bool connection_queue_frame(Connection *client, const char *body, size_t body_size, int64_t now) {
    return queue_frame(client, 0, body, body_size, now);
}

bool connection_queue_event(Connection *client, int64_t event_id, const char *body,
                            size_t body_size, int64_t now) {
    if (event_id < 1 || !queue_frame(client, event_id, body, body_size, now)) {
        return false;
    }
    client->pending_event_id = event_id;
    client->event_ack_deadline = 0;
    return true;
}

static bool queue_echo(Connection *client, int64_t now) {
    if (!connection_queue_frame(client, client->rx.body, client->rx.body_size, now)) {
        return false;
    }
    frame_reset(&client->rx);
    client->rx_deadline = 0;
    return true;
}

static bool read_frames(Connection *client, int64_t now, ConnectionDispatchFn dispatch,
                        void *context) {
    unsigned char buffer[4096];
    size_t quota = IO_QUOTA;
    while (quota != 0 && !client->request_active && client->tx_bytes < TX_PAUSE_BYTES) {
        // Chỉ lấy phần còn thiếu, giữ frame tiếp theo trong bộ đệm TCP.
        const FrameReader *rx = &client->rx;
        size_t want = rx->header_used < FRAME_HEADER_SIZE
                          ? FRAME_HEADER_SIZE - rx->header_used
                          : rx->body_size - rx->body_used;
        if (want > sizeof(buffer)) {
            want = sizeof(buffer);
        }
        if (want > quota) {
            want = quota;
        }
        const ssize_t received = recv(client->fd, buffer, want, 0);
        if (received < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                // Quay lại poll để thử tiếp, đồng thời kiểm deadline và các client khác.
                return true;
            }
            perror("recv");
            return false;
        }
        if (received == 0) {
            if (!frame_at_boundary(rx)) {
                fputs("Incomplete frame at EOF\n", stderr);
                return false;
            }
            client->read_eof = true;
            return true;
        }
        if (client->rx_deadline == 0) {
            client->rx_deadline = now + RX_TIMEOUT_MS;
        }
        quota -= (size_t)received;
        size_t used;
        const FrameStatus status = frame_feed(&client->rx, buffer, (size_t)received, &used);
        if (status == FRAME_ERROR) {
            fputs("Invalid frame\n", stderr);
            return false;
        }
        if (status == FRAME_READY) {
            if (dispatch != NULL) {
                const bool ok = dispatch(client, client->rx.body, client->rx.body_size, now,
                                         context);
                frame_reset(&client->rx);
                client->rx_deadline = 0;
                if (!ok) {
                    return false;
                }
            } else if (!queue_echo(client, now)) {
                return false;
            }
        }
    }
    return true;
}

static bool write_frames(Connection *client, int64_t now, bool hung_up) {
    size_t quota = IO_QUOTA;
    while (quota != 0 && client->tx_first != NULL) {
        const TxFrame *frame = client->tx_first;
        const size_t remaining = frame->size - client->tx_offset;
        const size_t size = remaining < quota ? remaining : quota;
        // Giữ offset như bài 3-Chap3/bt2_tuan3.c, kể cả qua nhiều lượt poll.
        const ssize_t sent = send(client->fd, frame->bytes + client->tx_offset,
                                  size, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                return true;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return !hung_up;
            }
            perror("send");
            return false;
        }
        if (sent == 0) {
            return false;
        }
        client->tx_offset += (size_t)sent;
        quota -= (size_t)sent;
        client->tx_deadline = now + TX_TIMEOUT_MS;
        if (client->tx_offset == frame->size) {
            const int64_t sent_event_id = frame->event_id;
            drop_sent_frame(client);
            // Bắt đầu đếm 15 giây chờ ACK ngay sau khi gửi hết toàn bộ frame event.
            if (sent_event_id > 0 && client->pending_event_id == sent_event_id) {
                client->event_ack_deadline = now + EVENT_ACK_TIMEOUT_MS;
            }
        }
    }
    return true;
}

bool connection_service_with_dispatch(Connection *client, short events, int64_t now,
                                      ConnectionDispatchFn dispatch, void *context) {
    if ((events & (POLLERR | POLLNVAL)) || (client->request_active && (events & POLLHUP))) {
        return false;
    }
    if ((events & (POLLIN | POLLHUP)) && (connection_events(client) & POLLIN) &&
        !read_frames(client, now, dispatch, context)) {
        return false;
    }
    if ((events & (POLLOUT | POLLHUP)) && !write_frames(client, now, events & POLLHUP)) {
        return false;
    }
    return client->tx_first != NULL || (!client->close_after_tx &&
                                        (!client->read_eof || client->request_active));
}

bool connection_service(Connection *client, short events, int64_t now) {
    return connection_service_with_dispatch(client, events, now, NULL, NULL);
}
