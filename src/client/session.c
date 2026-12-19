#include "client/session.h"

#include "client/protocol.h"
#include "transport/tcp.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int default_connect(const char *host, uint16_t port, void *context) {
    (void)context;
    return connect_to_server(host, port);
}

static bool add_field(struct json_object *object, const char *key, struct json_object *value) {
    if (value != NULL && json_object_object_add(object, key, value) == 0) {
        return true;
    }
    json_object_put(value);
    return false;
}

static const char *json_str(struct json_object *object, const char *key) {
    struct json_object *value = json_object_object_get(object, key);
    if (!json_object_is_type(value, json_type_string)) {
        return NULL;
    }
    return json_object_get_string(value);
}

static bool json_int64(struct json_object *object, const char *key, int64_t *out) {
    struct json_object *value = json_object_object_get(object, key);
    if (!json_object_is_type(value, json_type_int)) {
        return false;
    }
    *out = json_object_get_int64(value);
    return true;
}

static char *trim_whitespace(char *text) {
    while (*text != '\0' && isspace((unsigned char)*text)) {
        ++text;
    }
    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[--len] = '\0';
    }
    return text;
}

static void clear_tx(ClientSession *session) {
    if (session->tx_buf != NULL && session->tx_size > 0) {
        OPENSSL_cleanse(session->tx_buf, session->tx_size);
    }
    free(session->tx_buf);
    session->tx_buf = NULL;
    session->tx_size = 0;
    session->tx_offset = 0;
}

static void clear_auth_state(ClientSession *session) {
    OPENSSL_cleanse(session->token, sizeof(session->token));
    session->expires_at[0] = '\0';
    session->pending_username[0] = '\0';
    session->authenticated = false;
    session->sync_needed = false;
    session->sync_announce = false;
    session->next_sync_at_ms = 0;
    client_cache_clear(&session->cache);
}

static void close_socket(ClientSession *session) {
    if (session->sock_fd >= 0) {
        close(session->sock_fd);
        session->sock_fd = -1;
    }
    session->online = false;
    frame_reset(&session->rx);
    clear_tx(session);
}

static bool is_mutation_op(ClientPendingOp op) {
    return op == PENDING_CREATE || op == PENDING_UPDATE || op == PENDING_DELETE;
}

static bool is_auth_op(ClientPendingOp op) {
    return op == PENDING_REGISTER || op == PENDING_LOGIN || op == PENDING_RESUME;
}

static void go_offline(ClientSession *session, const char *reason, bool is_timeout) {
    const ClientPendingOp failed_op = session->pending_op;
    char lost_place[CLIENT_UUID_SIZE + 1];
    memcpy(lost_place, session->pending_place_id, sizeof(lost_place));
    session->pending_op = PENDING_NONE;
    session->pending_request_id[0] = '\0';
    session->pending_place_id[0] = '\0';
    session->pending_deadline_ms = 0;
    session->sync_needed = false;
    session->sync_announce = false;

    if (failed_op != PENDING_NONE) {
        if (is_timeout) {
            fprintf(session->err, "LOCAL_TIMEOUT (%s)\n", reason);
        } else {
            fprintf(session->err, "LOCAL_IO_ERROR (%s)\n", reason);
        }
        if (is_mutation_op(failed_op)) {
            fprintf(session->err,
                    "UNKNOWN_OUTCOME place_id=%s: verify with 'get %s' or 'sync' after reconnect\n",
                    lost_place, lost_place);
        }
        fflush(session->err);
    }

    close_socket(session);
    if (session->authenticated) {
        session->cache.stale = true;
        fprintf(session->out, "OFFLINE: connection lost (%s); cache marked STALE (read-only)\n",
                reason);
        fflush(session->out);
    }
}

void client_session_init(ClientSession *session, const char *host, uint16_t port,
                         int stdin_fd, FILE *out, FILE *err, int sync_interval_ms) {
    memset(session, 0, sizeof(*session));
    session->host = host;
    session->port = port;
    session->sock_fd = -1;
    session->stdin_fd = stdin_fd;
    session->out = out;
    session->err = err;
    session->connect_fn = default_connect;
    session->sync_interval_ms = sync_interval_ms > 0 ? sync_interval_ms : 5000;
    session->request_timeout_ms = CLIENT_REQUEST_TIMEOUT_MS;
    session->auth_timeout_ms = CLIENT_AUTH_TIMEOUT_MS;
    session->running = true;
    client_cache_init(&session->cache);
    if (stdin_fd >= 0) {
        const int orig = fcntl(stdin_fd, F_GETFL, 0);
        if (orig >= 0) {
            session->stdin_orig_flags = orig;
            session->stdin_flags_saved = true;
        }
        if (set_nonblocking(stdin_fd, 1) < 0) {
            perror("fcntl");
        }
    }
}

void client_session_destroy(ClientSession *session) {
    if (session->stdin_flags_saved && session->stdin_fd >= 0) {
        (void)fcntl(session->stdin_fd, F_SETFL, session->stdin_orig_flags);
        session->stdin_flags_saved = false;
    }
    OPENSSL_cleanse(session->stdin_buf, sizeof(session->stdin_buf));
    close_socket(session);
    clear_auth_state(session);
}

bool client_session_attach_fd(ClientSession *session, int fd) {
    if (fd < 0 || set_nonblocking(fd, 1) < 0) {
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }
    close_socket(session);
    session->sock_fd = fd;
    session->online = true;
    return true;
}

bool client_session_connect(ClientSession *session) {
    const int fd = session->connect_fn(session->host, session->port, session->connect_ctx);
    return client_session_attach_fd(session, fd);
}

static bool queue_request(ClientSession *session, ClientPendingOp op, const char *command,
                          struct json_object *payload, const char *place_id, int64_t now) {
    char req_id[32];
    snprintf(req_id, sizeof(req_id), "c%llu", (unsigned long long)(++session->next_request_num));

    char *json = NULL;
    size_t json_size = 0;
    if (!client_build_request(req_id, command, payload, &json, &json_size)) {
        fprintf(session->err, "LOCAL_ERROR failed to encode %s request\n", command);
        fflush(session->err);
        return false;
    }

    unsigned char *wire = malloc(FRAME_HEADER_SIZE + json_size);
    if (wire == NULL || !frame_encode_header(json_size, wire)) {
        OPENSSL_cleanse(json, json_size);
        free(wire);
        free(json);
        fprintf(session->err, "LOCAL_ERROR failed to buffer %s request\n", command);
        fflush(session->err);
        return false;
    }
    memcpy(wire + FRAME_HEADER_SIZE, json, json_size);
    OPENSSL_cleanse(json, json_size);
    free(json);

    clear_tx(session);
    session->tx_buf = wire;
    session->tx_size = FRAME_HEADER_SIZE + json_size;
    session->tx_offset = 0;
    session->pending_op = op;
    snprintf(session->pending_request_id, sizeof(session->pending_request_id), "%s", req_id);
    if (place_id != NULL) {
        snprintf(session->pending_place_id, sizeof(session->pending_place_id), "%s", place_id);
    } else {
        session->pending_place_id[0] = '\0';
    }
    const int timeout_ms = is_auth_op(op) ? session->auth_timeout_ms : session->request_timeout_ms;
    session->pending_deadline_ms = now + timeout_ms;
    return true;
}

static bool send_sync_pull(ClientSession *session, int64_t now) {
    struct json_object *payload = json_object_new_object();
    if (payload == NULL ||
        !add_field(payload, "cursor", json_object_new_int64(session->cache.sync_cursor))) {
        json_object_put(payload);
        return false;
    }
    session->sync_needed = false;
    return queue_request(session, PENDING_SYNC, "SYNC.PULL", payload, NULL, now);
}

static bool send_resume(ClientSession *session, int64_t now) {
    struct json_object *payload = json_object_new_object();
    if (payload == NULL || !add_field(payload, "token", json_object_new_string(session->token))) {
        json_object_put(payload);
        return false;
    }
    return queue_request(session, PENDING_RESUME, "AUTH.RESUME", payload, NULL, now);
}

static bool send_conflict_reload(ClientSession *session, const char *place_id, int64_t now) {
    struct json_object *payload = json_object_new_object();
    if (payload == NULL || !add_field(payload, "place_id", json_object_new_string(place_id))) {
        json_object_put(payload);
        return false;
    }
    return queue_request(session, PENDING_CONFLICT_RELOAD, "PLACE.GET", payload, place_id, now);
}

static bool send_inbox_ack(ClientSession *session, int64_t event_id, int64_t now) {
    struct json_object *payload = json_object_new_object();
    if (payload == NULL || !add_field(payload, "event_id", json_object_new_int64(event_id))) {
        json_object_put(payload);
        return false;
    }
    session->pending_event_id = event_id;
    return queue_request(session, PENDING_INBOX_ACK, "INBOX.ACK", payload, NULL, now);
}

static bool parse_int64(const char *text, int64_t min_val, int64_t *out) {
    if (text == NULL || text[0] < '0' || text[0] > '9') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    const long long val = strtoll(text, &end, 10);
    if (errno == ERANGE || end == NULL || *end != '\0' || val < min_val) {
        return false;
    }
    *out = (int64_t)val;
    return true;
}

static bool split_pipes(char *line, char *parts[], size_t max_parts, size_t *out_count) {
    size_t count = 0;
    char *cursor = line;
    for (;;) {
        if (count >= max_parts) {
            return false;
        }
        char *bar = strchr(cursor, '|');
        if (bar != NULL) {
            *bar = '\0';
        }
        parts[count++] = trim_whitespace(cursor);
        if (bar == NULL) {
            break;
        }
        cursor = bar + 1;
    }
    *out_count = count;
    return true;
}

static bool ensure_online_for_command(ClientSession *session, bool is_write, const char *cmd) {
    if (session->online) {
        return true;
    }
    if (!session->authenticated && !is_write) {
        if (client_session_connect(session)) {
            return true;
        }
        fprintf(session->err, "LOCAL_IO_ERROR cannot connect to %s:%u\n",
                session->host, (unsigned)session->port);
        fflush(session->err);
        return false;
    }
    fprintf(session->err, "OFFLINE: %s command blocked (%s)\n",
            is_write ? "write" : "network", cmd);
    fflush(session->err);
    return false;
}

static void handle_create_cmd(ClientSession *session, char *args, int64_t now) {
    if (!ensure_online_for_command(session, true, "create")) {
        return;
    }
    char uuid[CLIENT_UUID_SIZE + 1];
    args = trim_whitespace(args);
    if (strncmp(args, "--id ", 5) == 0) {
        char *id_start = trim_whitespace(args + 5);
        char *space = id_start;
        while (*space != '\0' && !isspace((unsigned char)*space)) {
            ++space;
        }
        if (*space == '\0') {
            fputs("USAGE: create [--id UUID] <name> | <address> | <category> [| <note>]\n",
                  session->err);
            fflush(session->err);
            return;
        }
        *space = '\0';
        if (!client_normalize_uuid(id_start, uuid)) {
            fputs("LOCAL_ERROR invalid UUID\n", session->err);
            fflush(session->err);
            return;
        }
        args = trim_whitespace(space + 1);
    } else if (!client_generate_uuid(uuid)) {
        fputs("LOCAL_ERROR UUID generation failed\n", session->err);
        fflush(session->err);
        return;
    }

    char *parts[4];
    size_t count = 0;
    if (!split_pipes(args, parts, 4, &count) || count < 3) {
        fputs("USAGE: create [--id UUID] <name> | <address> | <category> [| <note>]\n",
              session->err);
        fflush(session->err);
        return;
    }

    struct json_object *payload = json_object_new_object();
    if (payload == NULL ||
        !add_field(payload, "place_id", json_object_new_string(uuid)) ||
        !add_field(payload, "name", json_object_new_string(parts[0])) ||
        !add_field(payload, "address", json_object_new_string(parts[1])) ||
        !add_field(payload, "category", json_object_new_string(parts[2])) ||
        (count == 4 && !add_field(payload, "note", json_object_new_string(parts[3])))) {
        json_object_put(payload);
        return;
    }
    (void)queue_request(session, PENDING_CREATE, "PLACE.CREATE", payload, uuid, now);
}

static void handle_update_cmd(ClientSession *session, char *args, int64_t now) {
    if (!ensure_online_for_command(session, true, "update")) {
        return;
    }
    char *saveptr = NULL;
    char *id_tok = strtok_r(args, " \t", &saveptr);
    char *ver_tok = strtok_r(NULL, " \t", &saveptr);
    char *rest = strtok_r(NULL, "", &saveptr);
    char uuid[CLIENT_UUID_SIZE + 1];
    int64_t expected_version = 0;
    if (id_tok == NULL || ver_tok == NULL || rest == NULL ||
        !client_normalize_uuid(id_tok, uuid) || !parse_int64(ver_tok, 1, &expected_version)) {
        fputs("USAGE: update <place_id> <expected_version> <field>=<value> [| ...]\n",
              session->err);
        fflush(session->err);
        return;
    }

    char *parts[4];
    size_t count = 0;
    if (!split_pipes(trim_whitespace(rest), parts, 4, &count) || count == 0) {
        fputs("USAGE: update <place_id> <expected_version> <field>=<value> [| ...]\n",
              session->err);
        fflush(session->err);
        return;
    }

    struct json_object *patch = json_object_new_object();
    if (patch == NULL) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        char *eq = strchr(parts[i], '=');
        if (eq == NULL || eq == parts[i]) {
            json_object_put(patch);
            fputs("LOCAL_ERROR invalid patch field (expected key=value)\n", session->err);
            fflush(session->err);
            return;
        }
        *eq = '\0';
        const char *key = trim_whitespace(parts[i]);
        const char *val = trim_whitespace(eq + 1);
        if (!add_field(patch, key, json_object_new_string(val))) {
            json_object_put(patch);
            return;
        }
    }

    struct json_object *payload = json_object_new_object();
    if (payload == NULL ||
        !add_field(payload, "place_id", json_object_new_string(uuid)) ||
        !add_field(payload, "expected_version", json_object_new_int64(expected_version)) ||
        !add_field(payload, "patch", patch)) {
        if (payload == NULL) {
            json_object_put(patch);
        }
        json_object_put(payload);
        return;
    }
    (void)queue_request(session, PENDING_UPDATE, "PLACE.UPDATE", payload, uuid, now);
}

static void handle_delete_cmd(ClientSession *session, char *args, int64_t now) {
    if (!ensure_online_for_command(session, true, "delete")) {
        return;
    }
    char *saveptr = NULL;
    char *id_tok = strtok_r(args, " \t", &saveptr);
    char *ver_tok = strtok_r(NULL, " \t", &saveptr);
    char *extra = strtok_r(NULL, " \t", &saveptr);
    char uuid[CLIENT_UUID_SIZE + 1];
    int64_t expected_version = 0;
    if (id_tok == NULL || ver_tok == NULL || extra != NULL ||
        !client_normalize_uuid(id_tok, uuid) || !parse_int64(ver_tok, 1, &expected_version)) {
        fputs("USAGE: delete <place_id> <expected_version>\n", session->err);
        fflush(session->err);
        return;
    }
    struct json_object *payload = json_object_new_object();
    if (payload == NULL ||
        !add_field(payload, "place_id", json_object_new_string(uuid)) ||
        !add_field(payload, "expected_version", json_object_new_int64(expected_version))) {
        json_object_put(payload);
        return;
    }
    (void)queue_request(session, PENDING_DELETE, "PLACE.DELETE", payload, uuid, now);
}

static bool add_optional_page_args(struct json_object *payload, const char *after_tok,
                                   const char *limit_tok) {
    int64_t val = 0;
    if (after_tok != NULL) {
        if (!parse_int64(after_tok, 1, &val) ||
            !add_field(payload, "after_id", json_object_new_int64(val))) {
            return false;
        }
    }
    if (limit_tok != NULL) {
        if (!parse_int64(limit_tok, 1, &val) ||
            !add_field(payload, "limit", json_object_new_int64(val))) {
            return false;
        }
    }
    return true;
}

static void handle_friend_cmd(ClientSession *session, const char *cmd, char *args, int64_t now) {
    char *saveptr = NULL;
    if (strcmp(cmd, "friend-add") == 0) {
        char *user = strtok_r(args, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        if (user == NULL || extra != NULL) {
            fputs("USAGE: friend-add <username>\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, true, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL || !add_field(payload, "username", json_object_new_string(user))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, PENDING_FRIEND_REQUEST, "FRIEND.REQUEST", payload, NULL, now);
    } else if (strcmp(cmd, "friend-requests") == 0) {
        char *dir = strtok_r(args, " \t", &saveptr);
        char *after_tok = strtok_r(NULL, " \t", &saveptr);
        char *limit_tok = strtok_r(NULL, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        if (dir == NULL || extra != NULL ||
            (strcmp(dir, "INCOMING") != 0 && strcmp(dir, "OUTGOING") != 0)) {
            fputs("USAGE: friend-requests <INCOMING|OUTGOING> [after_id] [limit]\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, false, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL || !add_field(payload, "direction", json_object_new_string(dir)) ||
            !add_optional_page_args(payload, after_tok, limit_tok)) {
            json_object_put(payload);
            fputs("USAGE: friend-requests <INCOMING|OUTGOING> [after_id] [limit]\n", session->err);
            fflush(session->err);
            return;
        }
        (void)queue_request(session, PENDING_FRIEND_REQUESTS, "FRIEND.REQUESTS", payload, NULL, now);
    } else if (strcmp(cmd, "friend-respond") == 0) {
        char *id_tok = strtok_r(args, " \t", &saveptr);
        char *dec = strtok_r(NULL, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        int64_t req_id = 0;
        if (id_tok == NULL || dec == NULL || extra != NULL || !parse_int64(id_tok, 1, &req_id) ||
            (strcmp(dec, "ACCEPT") != 0 && strcmp(dec, "REJECT") != 0)) {
            fputs("USAGE: friend-respond <friend_request_id> <ACCEPT|REJECT>\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, true, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL ||
            !add_field(payload, "friend_request_id", json_object_new_int64(req_id)) ||
            !add_field(payload, "decision", json_object_new_string(dec))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, PENDING_FRIEND_RESPOND, "FRIEND.RESPOND", payload, NULL, now);
    } else if (strcmp(cmd, "friend-remove") == 0) {
        char *id_tok = strtok_r(args, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        int64_t uid = 0;
        if (id_tok == NULL || extra != NULL || !parse_int64(id_tok, 1, &uid)) {
            fputs("USAGE: friend-remove <friend_user_id>\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, true, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL || !add_field(payload, "friend_user_id", json_object_new_int64(uid))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, PENDING_FRIEND_REMOVE, "FRIEND.REMOVE", payload, NULL, now);
    } else {
        char *after_tok = strtok_r(args, " \t", &saveptr);
        char *limit_tok = strtok_r(NULL, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        if (extra != NULL) {
            fputs("USAGE: friends [after_id] [limit]\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, false, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL || !add_optional_page_args(payload, after_tok, limit_tok)) {
            json_object_put(payload);
            fputs("USAGE: friends [after_id] [limit]\n", session->err);
            fflush(session->err);
            return;
        }
        (void)queue_request(session, PENDING_FRIEND_LIST, "FRIEND.LIST", payload, NULL, now);
    }
}

static void handle_share_cmd(ClientSession *session, const char *cmd, char *args, int64_t now) {
    char *saveptr = NULL;
    if (strcmp(cmd, "tag") == 0) {
        char *id_tok = strtok_r(args, " \t", &saveptr);
        char *ver_tok = strtok_r(NULL, " \t", &saveptr);
        char uuid[CLIENT_UUID_SIZE + 1];
        int64_t expected_version = 0;
        if (id_tok == NULL || ver_tok == NULL ||
            !client_normalize_uuid(id_tok, uuid) || !parse_int64(ver_tok, 1, &expected_version)) {
            fputs("USAGE: tag <place_id> <expected_version> <recipient_id> [...]\n", session->err);
            fflush(session->err);
            return;
        }
        int64_t ids[20];
        size_t count = 0;
        for (char *tok = strtok_r(NULL, " \t", &saveptr); tok != NULL;
             tok = strtok_r(NULL, " \t", &saveptr)) {
            if (count >= 20 || !parse_int64(tok, 1, &ids[count])) {
                fputs("USAGE: tag <place_id> <expected_version> <recipient_id> [...]\n",
                      session->err);
                fflush(session->err);
                return;
            }
            ++count;
        }
        if (count == 0) {
            fputs("USAGE: tag <place_id> <expected_version> <recipient_id> [...]\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, true, cmd)) {
            return;
        }
        struct json_object *arr = json_object_new_array();
        struct json_object *payload = json_object_new_object();
        if (arr == NULL || payload == NULL) {
            json_object_put(arr);
            json_object_put(payload);
            return;
        }
        for (size_t i = 0; i < count; ++i) {
            struct json_object *item = json_object_new_int64(ids[i]);
            if (item == NULL || json_object_array_add(arr, item) != 0) {
                json_object_put(item);
                json_object_put(arr);
                json_object_put(payload);
                return;
            }
        }
        if (!add_field(payload, "recipient_ids", arr) ||
            !add_field(payload, "place_id", json_object_new_string(uuid)) ||
            !add_field(payload, "expected_version", json_object_new_int64(expected_version))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, PENDING_SHARE_TAG, "SHARE.TAG", payload, uuid, now);
    } else if (strcmp(cmd, "inbox") == 0) {
        char *first = strtok_r(args, " \t", &saveptr);
        bool unacked_only = false;
        char *after_tok = first;
        if (first != NULL && strcmp(first, "unacked") == 0) {
            unacked_only = true;
            after_tok = strtok_r(NULL, " \t", &saveptr);
        }
        char *limit_tok = after_tok != NULL ? strtok_r(NULL, " \t", &saveptr) : NULL;
        char *extra = limit_tok != NULL ? strtok_r(NULL, " \t", &saveptr) : NULL;
        if (extra != NULL) {
            fputs("USAGE: inbox [unacked] [after_id] [limit]\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, false, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL ||
            (unacked_only && !add_field(payload, "unacked_only", json_object_new_boolean(true))) ||
            !add_optional_page_args(payload, after_tok, limit_tok)) {
            json_object_put(payload);
            fputs("USAGE: inbox [unacked] [after_id] [limit]\n", session->err);
            fflush(session->err);
            return;
        }
        (void)queue_request(session, PENDING_INBOX_LIST, "INBOX.LIST", payload, NULL, now);
    } else if (strcmp(cmd, "ack") == 0) {
        char *id_tok = strtok_r(args, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        int64_t event_id = 0;
        if (id_tok == NULL || extra != NULL || !parse_int64(id_tok, 1, &event_id)) {
            fputs("USAGE: ack <event_id>\n", session->err);
            fflush(session->err);
            return;
        }
        if (ensure_online_for_command(session, true, cmd)) {
            (void)send_inbox_ack(session, event_id, now);
        }
    } else {
        char *id_tok = strtok_r(args, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        int64_t share_id = 0;
        if (id_tok == NULL || extra != NULL || !parse_int64(id_tok, 1, &share_id)) {
            fputs("USAGE: save <share_id>\n", session->err);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, true, cmd)) {
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL || !add_field(payload, "share_id", json_object_new_int64(share_id))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, PENDING_SHARE_SAVE, "SHARE.SAVE", payload, NULL, now);
    }
}

static void handle_command_line(ClientSession *session, char *line, int64_t now) {
    char *trimmed = trim_whitespace(line);
    if (trimmed[0] == '\0' || trimmed[0] == '#') {
        return;
    }

    char *args = trimmed;
    while (*args != '\0' && !isspace((unsigned char)*args)) {
        ++args;
    }
    if (*args != '\0') {
        *args++ = '\0';
        args = trim_whitespace(args);
    }

    if (strcmp(trimmed, "quit") == 0 || strcmp(trimmed, "exit") == 0) {
        session->running = false;
    } else if (strcmp(trimmed, "help") == 0) {
        fputs("Commands: ping, register, login, resume, reconnect, logout, me, sync, "
              "list, get, create, update, delete, friend-add, friend-requests, friend-respond, "
              "friend-remove, friends, tag, inbox, ack, save, status, quit\n", session->out);
        fflush(session->out);
    } else if (strcmp(trimmed, "status") == 0) {
        fprintf(session->out, "STATUS online=%d auth=%d user_id=%lld stale=%d cursor=%lld cached=%zu\n",
                session->online ? 1 : 0, session->authenticated ? 1 : 0,
                (long long)session->cache.user_id, session->cache.stale ? 1 : 0,
                (long long)session->cache.sync_cursor, session->cache.count);
        fflush(session->out);
    } else if (strcmp(trimmed, "ping") == 0) {
        if (ensure_online_for_command(session, false, "ping")) {
            (void)queue_request(session, PENDING_PING, "PING", json_object_new_object(), NULL, now);
        }
    } else if (strcmp(trimmed, "register") == 0 || strcmp(trimmed, "login") == 0) {
        const bool is_login = strcmp(trimmed, "login") == 0;
        char *saveptr = NULL;
        char *user = strtok_r(args, " \t", &saveptr);
        char *pass = strtok_r(NULL, " \t", &saveptr);
        char *extra = strtok_r(NULL, " \t", &saveptr);
        if (user == NULL || pass == NULL || extra != NULL) {
            fprintf(session->err, "USAGE: %s <username> <password>\n", trimmed);
            fflush(session->err);
            return;
        }
        if (!ensure_online_for_command(session, false, trimmed)) {
            return;
        }
        if (is_login) {
            snprintf(session->pending_username, sizeof(session->pending_username), "%s", user);
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL ||
            !add_field(payload, "username", json_object_new_string(user)) ||
            !add_field(payload, "password", json_object_new_string(pass))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, is_login ? PENDING_LOGIN : PENDING_REGISTER,
                            is_login ? "AUTH.LOGIN" : "AUTH.REGISTER", payload, NULL, now);
    } else if (strcmp(trimmed, "resume") == 0) {
        if (session->token[0] == '\0') {
            fputs("LOCAL_ERROR no session token in RAM\n", session->err);
            fflush(session->err);
            return;
        }
        if (ensure_online_for_command(session, false, "resume")) {
            (void)send_resume(session, now);
        }
    } else if (strcmp(trimmed, "reconnect") == 0) {
        if (!client_session_connect(session)) {
            fprintf(session->err, "LOCAL_IO_ERROR reconnect failed (%s:%u)\n",
                    session->host, (unsigned)session->port);
            fflush(session->err);
            return;
        }
        fprintf(session->out, "RECONNECTED %s:%u\n", session->host, (unsigned)session->port);
        fflush(session->out);
        if (session->token[0] != '\0' && !send_resume(session, now)) {
            go_offline(session, "resume request failed", false);
        }
    } else if (strcmp(trimmed, "logout") == 0) {
        if (ensure_online_for_command(session, false, "logout")) {
            (void)queue_request(session, PENDING_LOGOUT, "AUTH.LOGOUT",
                                json_object_new_object(), NULL, now);
        }
    } else if (strcmp(trimmed, "me") == 0) {
        if (ensure_online_for_command(session, false, "me")) {
            (void)queue_request(session, PENDING_ME, "ACCOUNT.ME",
                                json_object_new_object(), NULL, now);
        }
    } else if (strcmp(trimmed, "sync") == 0) {
        if (ensure_online_for_command(session, false, "sync")) {
            session->sync_announce = true;
            (void)send_sync_pull(session, now);
        }
    } else if (strcmp(trimmed, "list") == 0) {
        if (!session->authenticated) {
            fputs("LOCAL_ERROR login required before listing cache\n", session->err);
            fflush(session->err);
            return;
        }
        char *saveptr = NULL;
        char *first = strtok_r(args, " \t", &saveptr);
        char *second = strtok_r(NULL, " \t", &saveptr);
        const char *category = NULL;
        const char *source = NULL;
        if (first != NULL) {
            if (strcmp(first, "OWN") == 0 || strcmp(first, "SHARED") == 0) {
                source = first;
            } else {
                category = first;
                source = second;
            }
        }
        client_cache_print_list(&session->cache, category, source, session->out);
        fflush(session->out);
    } else if (strcmp(trimmed, "get") == 0) {
        char uuid[CLIENT_UUID_SIZE + 1];
        if (!client_normalize_uuid(args, uuid)) {
            fputs("USAGE: get <place_id>\n", session->err);
            fflush(session->err);
            return;
        }
        if (!session->online) {
            if (!session->authenticated) {
                fputs("OFFLINE: not authenticated\n", session->err);
                fflush(session->err);
                return;
            }
            const ClientPlace *cached = client_cache_find(&session->cache, uuid);
            if (cached == NULL) {
                fprintf(session->out, "[OFFLINE/STALE] NOT_FOUND %s\n", uuid);
            } else {
                client_cache_print_place(cached, true, session->out);
            }
            fflush(session->out);
            return;
        }
        struct json_object *payload = json_object_new_object();
        if (payload == NULL || !add_field(payload, "place_id", json_object_new_string(uuid))) {
            json_object_put(payload);
            return;
        }
        (void)queue_request(session, PENDING_GET, "PLACE.GET", payload, uuid, now);
    } else if (strcmp(trimmed, "create") == 0) {
        handle_create_cmd(session, args, now);
    } else if (strcmp(trimmed, "update") == 0) {
        handle_update_cmd(session, args, now);
    } else if (strcmp(trimmed, "delete") == 0) {
        handle_delete_cmd(session, args, now);
    } else if (strcmp(trimmed, "friend-add") == 0 || strcmp(trimmed, "friend-requests") == 0 ||
               strcmp(trimmed, "friend-respond") == 0 || strcmp(trimmed, "friend-remove") == 0 ||
               strcmp(trimmed, "friends") == 0) {
        handle_friend_cmd(session, trimmed, args, now);
    } else if (strcmp(trimmed, "tag") == 0 || strcmp(trimmed, "inbox") == 0 ||
               strcmp(trimmed, "ack") == 0 || strcmp(trimmed, "save") == 0) {
        handle_share_cmd(session, trimmed, args, now);
    } else {
        fprintf(session->err, "LOCAL_ERROR unknown command: %s\n", trimmed);
        fflush(session->err);
    }
}

static void handle_sync_response(ClientSession *session, struct json_object *data, int64_t now) {
    struct json_object *changes = json_object_object_get(data, "changes");
    struct json_object *next_cur = json_object_object_get(data, "next_cursor");
    struct json_object *has_more_obj = json_object_object_get(data, "has_more");
    if (!json_object_is_type(changes, json_type_array) ||
        !json_object_is_type(next_cur, json_type_int) ||
        !json_object_is_type(has_more_obj, json_type_boolean)) {
        fputs("LOCAL_ERROR invalid SYNC.PULL response\n", session->err);
        fflush(session->err);
        return;
    }

    const size_t n = json_object_array_length(changes);
    for (size_t i = 0; i < n; ++i) {
        struct json_object *entry = json_object_array_get_idx(changes, i);
        const char *op = json_str(entry, "op");
        const char *place_id = json_str(entry, "place_id");
        if (op == NULL || place_id == NULL) {
            continue;
        }
        if (strcmp(op, "DELETE") == 0) {
            (void)client_cache_remove(&session->cache, place_id);
        } else {
            ClientPlace place;
            if (client_parse_place_json(json_object_object_get(entry, "place"), &place)) {
                (void)client_cache_upsert(&session->cache, &place);
            }
        }
    }

    session->cache.sync_cursor = json_object_get_int64(next_cur);
    session->cache.stale = false;
    const bool has_more = json_object_get_boolean(has_more_obj);
    if (has_more) {
        // Nhường một lượt poll() để đọc event hoặc stdin trước khi kéo trang tiếp theo.
        session->sync_needed = true;
    } else {
        session->next_sync_at_ms = now + session->sync_interval_ms;
        if (session->sync_announce || n > 0) {
            fprintf(session->out, "SYNC_OK changes=%zu cursor=%lld cached=%zu\n",
                    n, (long long)session->cache.sync_cursor, session->cache.count);
            fflush(session->out);
        }
        session->sync_announce = false;
    }
}

static void handle_response_error(ClientSession *session, ClientPendingOp op,
                                  const char *place_id, const ClientFrame *frame, int64_t now) {
    if (strcmp(frame->error_code, "CONFLICT") == 0 &&
        (op == PENDING_UPDATE || op == PENDING_DELETE || op == PENDING_SHARE_TAG)) {
        fprintf(session->out, "SERVER_ERROR CONFLICT current_version=%lld: %s\n",
                (long long)frame->current_version, frame->error_message);
        fprintf(session->out,
                "CONFLICT_RELOAD fetching latest %s (no automatic overwrite)\n", place_id);
        fflush(session->out);
        (void)send_conflict_reload(session, place_id, now);
        return;
    }

    if (strcmp(frame->error_code, "SESSION_EXPIRED") == 0 ||
        strcmp(frame->error_code, "SESSION_REVOKED") == 0) {
        clear_auth_state(session);
        fprintf(session->out, "SERVER_ERROR %s: %s (session cleared; please login again)\n",
                frame->error_code, frame->error_message);
        fflush(session->out);
        return;
    }

    if (op == PENDING_CONFLICT_RELOAD && strcmp(frame->error_code, "NOT_FOUND") == 0) {
        (void)client_cache_remove(&session->cache, place_id);
        fprintf(session->out, "CONFLICT_LATEST_DELETED %s\n", place_id);
        fflush(session->out);
        return;
    }

    if (op == PENDING_INBOX_ACK && strcmp(frame->error_code, "NOT_FOUND") == 0) {
        client_cache_mark_event_acked(&session->cache, session->pending_event_id);
    }

    fprintf(session->out, "SERVER_ERROR %s: %s\n", frame->error_code, frame->error_message);
    fflush(session->out);
}

static void handle_response_ok(ClientSession *session, ClientPendingOp op,
                               const ClientFrame *frame, int64_t now) {
    struct json_object *data = frame->data;
    if (op == PENDING_PING) {
        const char *server_time = json_str(data, "server_time");
        fprintf(session->out, "PING OK %s\n", server_time != NULL ? server_time : "");
    } else if (op == PENDING_REGISTER) {
        int64_t uid = 0;
        const char *uname = json_str(data, "username");
        if (!json_int64(data, "user_id", &uid) || uname == NULL) {
            fputs("LOCAL_ERROR invalid REGISTER response\n", session->err);
            fflush(session->err);
            return;
        }
        fprintf(session->out, "REGISTER_OK user_id=%lld username=%s\n", (long long)uid, uname);
    } else if (op == PENDING_LOGIN) {
        int64_t uid = 0;
        const char *tok = json_str(data, "token");
        const char *exp = json_str(data, "expires_at");
        if (!json_int64(data, "user_id", &uid) || uid <= 0 ||
            tok == NULL || strlen(tok) != CLIENT_TOKEN_SIZE || exp == NULL) {
            fputs("LOCAL_ERROR invalid LOGIN response\n", session->err);
            fflush(session->err);
            return;
        }
        memcpy(session->token, tok, CLIENT_TOKEN_SIZE + 1);
        snprintf(session->expires_at, sizeof(session->expires_at), "%s", exp);
        session->authenticated = true;
        client_cache_bind_user(&session->cache, uid, session->pending_username);
        session->cache.stale = false;
        session->sync_needed = true;
        session->sync_announce = true;
        fprintf(session->out, "LOGIN_OK user_id=%lld expires_at=%s\n",
                (long long)uid, session->expires_at);
    } else if (op == PENDING_RESUME) {
        int64_t uid = 0;
        const char *exp = json_str(data, "expires_at");
        if (!json_int64(data, "user_id", &uid) || uid <= 0 || exp == NULL) {
            fputs("LOCAL_ERROR invalid RESUME response\n", session->err);
            fflush(session->err);
            return;
        }
        snprintf(session->expires_at, sizeof(session->expires_at), "%s", exp);
        session->authenticated = true;
        client_cache_bind_user(&session->cache, uid, NULL);
        session->cache.stale = false;
        session->sync_needed = true;
        session->sync_announce = true;
        fprintf(session->out, "RESUME_OK user_id=%lld expires_at=%s\n",
                (long long)uid, session->expires_at);
    } else if (op == PENDING_LOGOUT) {
        clear_auth_state(session);
        close_socket(session);
        fputs("LOGOUT_OK\n", session->out);
    } else if (op == PENDING_ME) {
        int64_t uid = 0;
        const char *uname = json_str(data, "username");
        const char *created = json_str(data, "created_at");
        if (!json_int64(data, "user_id", &uid) || uname == NULL || created == NULL) {
            fputs("LOCAL_ERROR invalid ME response\n", session->err);
            fflush(session->err);
            return;
        }
        fprintf(session->out, "ME user_id=%lld username=%s created_at=%s\n",
                (long long)uid, uname, created);
    } else if (op == PENDING_GET || op == PENDING_CREATE || op == PENDING_UPDATE ||
               op == PENDING_CONFLICT_RELOAD || op == PENDING_SHARE_SAVE) {
        ClientPlace place;
        if (client_parse_place_json(json_object_object_get(data, "place"), &place)) {
            (void)client_cache_upsert(&session->cache, &place);
            if (op == PENDING_CREATE) {
                fputs("CREATE_OK ", session->out);
            } else if (op == PENDING_UPDATE) {
                fputs("UPDATE_OK ", session->out);
            } else if (op == PENDING_CONFLICT_RELOAD) {
                fputs("CONFLICT_LATEST ", session->out);
            } else if (op == PENDING_SHARE_SAVE) {
                fputs("SAVE_OK ", session->out);
            }
            client_cache_print_place(&place, false, session->out);
        }
    } else if (op == PENDING_DELETE) {
        const char *pid = json_str(data, "place_id");
        int64_t ver = 0;
        const char *del_at = json_str(data, "deleted_at");
        if (pid == NULL || !json_int64(data, "version", &ver) || del_at == NULL) {
            fputs("LOCAL_ERROR invalid DELETE response\n", session->err);
            fflush(session->err);
            return;
        }
        (void)client_cache_remove(&session->cache, pid);
        fprintf(session->out, "DELETE_OK place_id=%s version=%lld deleted_at=%s\n",
                pid, (long long)ver, del_at);
    } else if (op == PENDING_SYNC) {
        handle_sync_response(session, data, now);
    } else if (op == PENDING_INBOX_ACK) {
        int64_t acked_id = session->pending_event_id;
        (void)json_int64(data, "event_id", &acked_id);
        client_cache_mark_event_acked(&session->cache, acked_id);
        fprintf(session->out, "ACK_OK event_id=%lld\n", (long long)acked_id);
    } else if (op == PENDING_FRIEND_REQUEST || op == PENDING_FRIEND_RESPOND) {
        struct json_object *req = json_object_object_get(data, "request");
        int64_t id = 0;
        const char *sender = json_object_is_type(req, json_type_object)
            ? json_str(req, "sender_username") : NULL;
        const char *recip = json_object_is_type(req, json_type_object)
            ? json_str(req, "recipient_username") : NULL;
        const char *st = json_object_is_type(req, json_type_object) ? json_str(req, "status") : NULL;
        if (!json_object_is_type(req, json_type_object) || !json_int64(req, "id", &id) ||
            sender == NULL || recip == NULL || st == NULL) {
            fputs("LOCAL_ERROR invalid FRIEND response\n", session->err);
            fflush(session->err);
            return;
        }
        fprintf(session->out, "%s id=%lld sender=%s recipient=%s status=%s\n",
                op == PENDING_FRIEND_REQUEST ? "FRIEND_REQUEST_OK" : "FRIEND_RESPOND_OK",
                (long long)id, sender, recip, st);
    } else if (op == PENDING_FRIEND_REMOVE) {
        int64_t uid = 0;
        if (!json_int64(data, "friend_user_id", &uid)) {
            fputs("LOCAL_ERROR invalid FRIEND.REMOVE response\n", session->err);
            fflush(session->err);
            return;
        }
        fprintf(session->out, "FRIEND_REMOVE_OK friend_user_id=%lld\n", (long long)uid);
    } else if (op == PENDING_FRIEND_REQUESTS || op == PENDING_FRIEND_LIST ||
               op == PENDING_INBOX_LIST) {
        struct json_object *items = json_object_object_get(data, "items");
        if (!json_object_is_type(items, json_type_array)) {
            fputs("LOCAL_ERROR invalid list response\n", session->err);
            fflush(session->err);
            return;
        }
        const size_t n = json_object_array_length(items);
        for (size_t i = 0; i < n; ++i) {
            struct json_object *entry = json_object_array_get_idx(items, i);
            if (!json_object_is_type(entry, json_type_object)) {
                continue;
            }
            if (op == PENDING_FRIEND_REQUESTS) {
                int64_t id = 0, sid = 0, rid = 0;
                const char *su = json_str(entry, "sender_username");
                const char *ru = json_str(entry, "recipient_username");
                const char *st = json_str(entry, "status");
                if (json_int64(entry, "id", &id) && json_int64(entry, "sender_id", &sid) &&
                    json_int64(entry, "recipient_id", &rid) && su != NULL && ru != NULL && st != NULL) {
                    fprintf(session->out, "FRIEND_REQ id=%lld sender=%lld:%s recipient=%lld:%s status=%s\n",
                            (long long)id, (long long)sid, su, (long long)rid, ru, st);
                }
            } else if (op == PENDING_FRIEND_LIST) {
                int64_t uid = 0;
                const char *un = json_str(entry, "username");
                const char *since = json_str(entry, "created_at");
                if (json_int64(entry, "user_id", &uid) && un != NULL && since != NULL) {
                    fprintf(session->out, "FRIEND user_id=%lld username=%s since=%s\n",
                            (long long)uid, un, since);
                }
            } else {
                int64_t sh_id = 0, ev_id = 0;
                const char *by = json_str(entry, "shared_by");
                const char *acked = json_str(entry, "acked_at");
                struct json_object *snap = json_object_object_get(entry, "snapshot");
                const char *cat = json_object_is_type(snap, json_type_object) ? json_str(snap, "category") : NULL;
                const char *name = json_object_is_type(snap, json_type_object) ? json_str(snap, "name") : NULL;
                const char *addr = json_object_is_type(snap, json_type_object) ? json_str(snap, "address") : NULL;
                const char *note = json_object_is_type(snap, json_type_object) ? json_str(snap, "note") : NULL;
                if (json_int64(entry, "share_id", &sh_id) && json_int64(entry, "event_id", &ev_id) &&
                    by != NULL && cat != NULL && name != NULL && addr != NULL && note != NULL) {
                    fprintf(session->out,
                            "INBOX share_id=%lld event_id=%lld shared_by=%s acked=%s [%s] %s | %s | note=%s\n",
                            (long long)sh_id, (long long)ev_id, by, acked != NULL ? acked : "null",
                            cat, name, addr, note);
                }
            }
        }
        int64_t cursor = 0;
        const bool has_cursor = json_int64(data, "next_cursor", &cursor);
        const char *tag = op == PENDING_FRIEND_REQUESTS ? "FRIEND_REQS_END"
                        : op == PENDING_FRIEND_LIST ? "FRIENDS_END" : "INBOX_END";
        if (has_cursor) {
            fprintf(session->out, "%s count=%zu next_cursor=%lld\n", tag, n, (long long)cursor);
        } else {
            fprintf(session->out, "%s count=%zu next_cursor=null\n", tag, n);
        }
    } else if (op == PENDING_SHARE_TAG) {
        struct json_object *shares = json_object_object_get(data, "shares");
        if (!json_object_is_type(shares, json_type_array)) {
            fputs("LOCAL_ERROR invalid SHARE.TAG response\n", session->err);
            fflush(session->err);
            return;
        }
        const size_t n = json_object_array_length(shares);
        for (size_t i = 0; i < n; ++i) {
            struct json_object *entry = json_object_array_get_idx(shares, i);
            int64_t sh_id = 0, ev_id = 0, rid = 0, ver = 0;
            if (json_object_is_type(entry, json_type_object) &&
                json_int64(entry, "share_id", &sh_id) && json_int64(entry, "event_id", &ev_id) &&
                json_int64(entry, "recipient_id", &rid) && json_int64(entry, "source_version", &ver)) {
                fprintf(session->out,
                        "SHARE_TAGGED share_id=%lld event_id=%lld recipient_id=%lld source_version=%lld\n",
                        (long long)sh_id, (long long)ev_id, (long long)rid, (long long)ver);
            }
        }
        fprintf(session->out, "TAG_OK count=%zu\n", n);
    }
    fflush(session->out);
}

static void handle_server_frame(ClientSession *session, const char *body, size_t body_size,
                                int64_t now) {
    ClientFrame frame;
    if (!client_parse_frame(body, body_size, &frame)) {
        go_offline(session, "invalid protocol frame", false);
        return;
    }
    if (frame.kind == CLIENT_FRAME_EVENT) {
        int64_t share_id = frame.event_id;
        (void)json_int64(frame.data, "share_id", &share_id);
        const char *shared_by = json_str(frame.data, "shared_by");
        const char *place_name = json_str(frame.data, "place_name");
        const bool should_ack = session->authenticated &&
                                strcmp(frame.event_name, "TAGGED_PLACE") == 0;
        const ClientEventSeenStatus seen = client_cache_record_event(
            &session->cache, frame.event_id, share_id, shared_by, place_name, should_ack);
        if (seen == CLIENT_EVENT_NEW) {
            const char *payload = json_object_to_json_string_ext(frame.data, JSON_C_TO_STRING_PLAIN);
            fprintf(session->out, "EVENT %s id=%lld data=%s\n",
                    frame.event_name, (long long)frame.event_id, payload != NULL ? payload : "{}");
            fflush(session->out);
        } else if (seen == CLIENT_EVENT_OOM) {
            fputs("LOCAL_ERROR out of memory recording event\n", session->err);
            fflush(session->err);
        }
        client_frame_release(&frame);
        return;
    }

    if (session->pending_op == PENDING_NONE ||
        strcmp(frame.request_id, session->pending_request_id) != 0) {
        client_frame_release(&frame);
        return;
    }

    const ClientPendingOp op = session->pending_op;
    char place_id[CLIENT_UUID_SIZE + 1];
    memcpy(place_id, session->pending_place_id, sizeof(place_id));
    session->pending_op = PENDING_NONE;
    session->pending_request_id[0] = '\0';
    session->pending_place_id[0] = '\0';
    session->pending_deadline_ms = 0;

    if (frame.ok) {
        handle_response_ok(session, op, &frame, now);
    } else {
        handle_response_error(session, op, place_id, &frame, now);
    }
    client_frame_release(&frame);
}

static void flush_tx(ClientSession *session) {
    while (session->online && session->tx_offset < session->tx_size) {
        const ssize_t sent = send(session->sock_fd, session->tx_buf + session->tx_offset,
                                  session->tx_size - session->tx_offset, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            go_offline(session, "send error", false);
            return;
        }
        if (sent == 0) {
            go_offline(session, "send returned zero", false);
            return;
        }
        session->tx_offset += (size_t)sent;
    }
    if (session->tx_offset == session->tx_size) {
        clear_tx(session);
    }
}

static void read_socket(ClientSession *session, int64_t now) {
    unsigned char buffer[4096];
    for (int rounds = 0; rounds < 4 && session->online; ++rounds) {
        const ssize_t got = recv(session->sock_fd, buffer, sizeof(buffer), 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            go_offline(session, "recv error", false);
            return;
        }
        if (got == 0) {
            go_offline(session, "server closed connection", false);
            return;
        }
        size_t pos = 0;
        while (pos < (size_t)got && session->online) {
            size_t used = 0;
            const FrameStatus st = frame_feed(&session->rx, buffer + pos, (size_t)got - pos, &used);
            pos += used;
            if (st == FRAME_READY) {
                handle_server_frame(session, session->rx.body, session->rx.body_size, now);
                frame_reset(&session->rx);
            } else if (st == FRAME_ERROR) {
                go_offline(session, "framing error", false);
                return;
            }
        }
    }
}

static void read_stdin(ClientSession *session) {
    if (session->stdin_discarding) {
        char trash[1024];
        for (;;) {
            const ssize_t got = read(session->stdin_fd, trash, sizeof(trash));
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return;
                }
                session->stdin_eof = true;
                session->stdin_discarding = false;
                return;
            }
            if (got == 0) {
                session->stdin_eof = true;
                session->stdin_discarding = false;
                return;
            }
            char *nl = memchr(trash, '\n', (size_t)got);
            if (nl != NULL) {
                const size_t tail = (size_t)got - (size_t)(nl - trash) - 1;
                if (tail > 0) {
                    memcpy(session->stdin_buf, nl + 1, tail);
                    session->stdin_len = tail;
                    session->stdin_buf[tail] = '\0';
                }
                session->stdin_discarding = false;
                OPENSSL_cleanse(trash, sizeof(trash));
                return;
            }
            OPENSSL_cleanse(trash, sizeof(trash));
        }
    }

    const size_t space = sizeof(session->stdin_buf) - 1 - session->stdin_len;
    if (space == 0) {
        return;
    }
    for (;;) {
        const ssize_t got = read(session->stdin_fd, session->stdin_buf + session->stdin_len, space);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            session->stdin_eof = true;
            return;
        }
        if (got == 0) {
            session->stdin_eof = true;
            return;
        }
        session->stdin_len += (size_t)got;
        session->stdin_buf[session->stdin_len] = '\0';
        if (session->stdin_len == sizeof(session->stdin_buf) - 1 &&
            memchr(session->stdin_buf, '\n', session->stdin_len) == NULL) {
            fputs("LOCAL_ERROR input line too long\n", session->err);
            fflush(session->err);
            OPENSSL_cleanse(session->stdin_buf, sizeof(session->stdin_buf));
            session->stdin_len = 0;
            session->stdin_discarding = true;
        }
        return;
    }
}

static bool pop_stdin_line(ClientSession *session, char *out, size_t out_size) {
    char *nl = memchr(session->stdin_buf, '\n', session->stdin_len);
    size_t line_len = 0;
    size_t consume = 0;
    if (nl != NULL) {
        line_len = (size_t)(nl - session->stdin_buf);
        consume = line_len + 1;
    } else if (session->stdin_eof && session->stdin_len > 0) {
        line_len = session->stdin_len;
        consume = line_len;
    } else {
        return false;
    }
    const size_t copy_len = line_len < out_size - 1 ? line_len : out_size - 1;
    memcpy(out, session->stdin_buf, copy_len);
    out[copy_len] = '\0';
    session->stdin_len -= consume;
    if (session->stdin_len > 0) {
        memmove(session->stdin_buf, session->stdin_buf + consume, session->stdin_len);
    }
    OPENSSL_cleanse(session->stdin_buf + session->stdin_len,
                    sizeof(session->stdin_buf) - session->stdin_len);
    return true;
}

static void pump_idle_work(ClientSession *session, int64_t now) {
    if (session->pending_op != PENDING_NONE || !session->running) {
        return;
    }
    if (session->online && session->authenticated) {
        if (session->sync_needed) {
            (void)send_sync_pull(session, now);
            return;
        }
        int64_t ack_event_id = 0;
        if (client_cache_next_pending_ack(&session->cache, &ack_event_id)) {
            (void)send_inbox_ack(session, ack_event_id, now);
            return;
        }
        if (session->next_sync_at_ms > 0 && now >= session->next_sync_at_ms) {
            (void)send_sync_pull(session, now);
            return;
        }
    }
    char line[CLIENT_STDIN_BUFFER_SIZE];
    if (pop_stdin_line(session, line, sizeof(line))) {
        handle_command_line(session, line, now);
        OPENSSL_cleanse(line, sizeof(line));
    }
}

static int compute_wait_ms(const ClientSession *session, int64_t now, int max_wait_ms) {
    if (!session->running) {
        return 0;
    }
    if (session->pending_op == PENDING_NONE) {
        int64_t ack_id = 0;
        if ((session->online && session->authenticated &&
             (session->sync_needed || client_cache_next_pending_ack(&session->cache, &ack_id))) ||
            memchr(session->stdin_buf, '\n', session->stdin_len) != NULL ||
            (session->stdin_eof && session->stdin_len > 0)) {
            return 0;
        }
    }
    int64_t wait = max_wait_ms >= 0 ? max_wait_ms : 250;
    if (session->pending_op != PENDING_NONE && session->pending_deadline_ms > 0) {
        const int64_t rem = session->pending_deadline_ms - now;
        if (rem < wait) {
            wait = rem;
        }
    }
    if (session->online && session->authenticated && session->pending_op == PENDING_NONE &&
        session->next_sync_at_ms > 0) {
        const int64_t rem = session->next_sync_at_ms - now;
        if (rem < wait) {
            wait = rem;
        }
    }
    return wait > 0 ? (int)wait : 0;
}

// Ghép stdin và socket non-blocking bằng poll() (kế thừa ý tưởng 3-Chap3/L5-IOMultiPlexing/select_client.c).
int client_session_step(ClientSession *session, int64_t now, int max_wait_ms) {
    if (session->pending_op != PENDING_NONE && now >= session->pending_deadline_ms) {
        go_offline(session, "request timeout", true);
    }
    pump_idle_work(session, now);
    if (session->online && session->tx_offset < session->tx_size) {
        flush_tx(session);
    }
    int64_t pending_ack = 0;
    const bool has_ack = session->online && session->authenticated &&
                         client_cache_next_pending_ack(&session->cache, &pending_ack);
    if (!session->running ||
        (session->stdin_eof && session->stdin_len == 0 && session->pending_op == PENDING_NONE &&
         !session->sync_needed && !has_ack && session->tx_offset == session->tx_size)) {
        session->running = false;
        return 0;
    }

    struct pollfd fds[2];
    fds[0] = (struct pollfd){
        .fd = session->online ? session->sock_fd : -1,
        .events = POLLIN | (session->tx_offset < session->tx_size ? POLLOUT : 0),
    };
    fds[1] = (struct pollfd){
        .fd = (!session->stdin_eof && session->stdin_fd >= 0 &&
               (session->stdin_discarding || session->stdin_len < sizeof(session->stdin_buf) - 1))
                  ? session->stdin_fd
                  : -1,
        .events = POLLIN,
    };

    const int wait = compute_wait_ms(session, now, max_wait_ms);
    if (poll(fds, 2, wait) < 0) {
        if (errno == EINTR) {
            return 0;
        }
        perror("poll");
        return -1;
    }
    if (wait != 0) {
        now = monotonic_ms();
        if (now < 0) {
            return -1;
        }
    }
    if (fds[0].revents & POLLNVAL) {
        go_offline(session, "socket closed", false);
    }
    if (session->online && (fds[0].revents & POLLOUT)) {
        flush_tx(session);
    }
    if (session->online && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
        read_socket(session, now);
    }
    if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        read_stdin(session);
    }
    return 0;
}

int client_session_run(ClientSession *session) {
    while (session->running) {
        const int64_t now = monotonic_ms();
        if (now < 0 || client_session_step(session, now, 250) < 0) {
            return 1;
        }
    }
    return 0;
}
