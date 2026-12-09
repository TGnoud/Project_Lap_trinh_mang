#include "transport/frame_io.h"
#include "transport/tcp.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <sys/socket.h>

// Chờ socket có hạn như bài 3-Chap3/udp_client.c, dùng cùng deadline cho cả frame.
static bool wait_for_io(int fd, short events, int64_t deadline_ms) {
    if (deadline_ms == 0) {
        return true;
    }
    struct pollfd event = {.fd = fd, .events = events};
    for (;;) {
        const int64_t now = monotonic_ms();
        if (now < 0) {
            return false;
        }
        if (now >= deadline_ms) {
            errno = ETIMEDOUT;
            return false;
        }
        const int64_t remaining = deadline_ms - now;
        const int ready = poll(&event, 1, remaining > INT_MAX ? INT_MAX : (int)remaining);
        if (ready > 0) {
            return true;
        }
        if (ready < 0 && errno != EINTR) {
            return false;
        }
    }
}

static bool retry_io(int64_t deadline_ms) {
    return errno == EINTR ||
           (deadline_ms != 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

static int send_all(int fd, const void *data, size_t size, int64_t deadline_ms) {
    const unsigned char *bytes = data;
    const int flags = MSG_NOSIGNAL | (deadline_ms != 0 ? MSG_DONTWAIT : 0);
    while (size > 0) {
        if (!wait_for_io(fd, POLLOUT, deadline_ms)) {
            return -1;
        }
        const ssize_t sent = send(fd, bytes, size, flags);
        if (sent < 0) {
            if (retry_io(deadline_ms)) {
                continue;
            }
            return -1;
        }
        if (sent == 0) {
            errno = EIO;
            return -1;
        }
        bytes += sent;
        size -= (size_t)sent;
    }
    return 0;
}

int send_frame_until(int fd, const char *body, size_t body_size, int64_t deadline_ms) {
    unsigned char header[FRAME_HEADER_SIZE];
    if (!frame_encode_header(body_size, header)) {
        errno = EINVAL;
        return -1;
    }
    if (send_all(fd, header, sizeof(header), deadline_ms) < 0) {
        return -1;
    }
    return send_all(fd, body, body_size, deadline_ms);
}

int send_frame(int fd, const char *body, size_t body_size) {
    return send_frame_until(fd, body, body_size, 0);
}

int receive_frame_until(int fd, FrameInput *input, int64_t deadline_ms) {
    frame_reset(&input->reader);
    const int flags = deadline_ms != 0 ? MSG_DONTWAIT : 0;
    for (;;) {
        if (input->offset == input->size) {
            if (!wait_for_io(fd, POLLIN, deadline_ms)) {
                return -1;
            }
            const ssize_t received = recv(fd, input->bytes, sizeof(input->bytes), flags);
            if (received < 0) {
                if (retry_io(deadline_ms)) {
                    continue;
                }
                return -1;
            }
            if (received == 0) {
                if (frame_at_boundary(&input->reader)) {
                    return 0;
                }
                errno = EPROTO;
                return -1;
            }
            input->size = (size_t)received;
            input->offset = 0;
        }

        size_t used;
        const FrameStatus status = frame_feed(&input->reader, input->bytes + input->offset,
                                              input->size - input->offset, &used);
        input->offset += used;
        if (status == FRAME_READY) {
            return 1;
        }
        if (status == FRAME_ERROR) {
            errno = EPROTO;
            return -1;
        }
    }
}

int receive_frame(int fd, FrameInput *input) {
    return receive_frame_until(fd, input, 0);
}
