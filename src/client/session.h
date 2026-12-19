#ifndef PLACES_CLIENT_SESSION_H
#define PLACES_CLIENT_SESSION_H

#include "client/cache.h"
#include "protocol/frame.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
    CLIENT_REQUEST_TIMEOUT_MS = 5000,
    CLIENT_AUTH_TIMEOUT_MS = 45000,
    CLIENT_TOKEN_SIZE = 64,
    CLIENT_STDIN_BUFFER_SIZE = 8192,
};

typedef int (*ClientConnectFn)(const char *host, uint16_t port, void *context);

typedef enum {
    PENDING_NONE = 0,
    PENDING_PING,
    PENDING_REGISTER,
    PENDING_LOGIN,
    PENDING_RESUME,
    PENDING_LOGOUT,
    PENDING_ME,
    PENDING_GET,
    PENDING_CREATE,
    PENDING_UPDATE,
    PENDING_DELETE,
    PENDING_SYNC,
    PENDING_CONFLICT_RELOAD,
    PENDING_INBOX_ACK,
    PENDING_FRIEND_REQUEST,
    PENDING_FRIEND_REQUESTS,
    PENDING_FRIEND_RESPOND,
    PENDING_FRIEND_REMOVE,
    PENDING_FRIEND_LIST,
    PENDING_SHARE_TAG,
    PENDING_INBOX_LIST,
    PENDING_SHARE_SAVE,
} ClientPendingOp;

typedef struct {
    const char *host;
    uint16_t port;
    int sock_fd;
    int stdin_fd;
    FILE *out;
    FILE *err;
    ClientConnectFn connect_fn;
    void *connect_ctx;
    int sync_interval_ms;
    int request_timeout_ms;
    int auth_timeout_ms;

    int stdin_orig_flags;
    bool stdin_flags_saved;
    bool stdin_discarding;

    bool running;
    bool stdin_eof;
    bool online;
    bool authenticated;
    bool sync_needed;
    bool sync_announce;

    char token[CLIENT_TOKEN_SIZE + 1];
    char expires_at[40];
    char pending_username[40];

    ClientCache cache;
    FrameReader rx;
    unsigned char *tx_buf;
    size_t tx_size;
    size_t tx_offset;

    char stdin_buf[CLIENT_STDIN_BUFFER_SIZE];
    size_t stdin_len;

    uint64_t next_request_num;
    ClientPendingOp pending_op;
    char pending_request_id[32];
    char pending_place_id[CLIENT_UUID_SIZE + 1];
    int64_t pending_event_id;
    int64_t pending_deadline_ms;
    int64_t next_sync_at_ms;
} ClientSession;

void client_session_init(ClientSession *session, const char *host, uint16_t port,
                         int stdin_fd, FILE *out, FILE *err, int sync_interval_ms);
void client_session_destroy(ClientSession *session);

bool client_session_attach_fd(ClientSession *session, int fd);
bool client_session_connect(ClientSession *session);

/* Runs one poll() iteration. Returns 0 on success, -1 on fatal clock/poll error. */
int client_session_step(ClientSession *session, int64_t now, int max_wait_ms);
int client_session_run(ClientSession *session);

#endif
