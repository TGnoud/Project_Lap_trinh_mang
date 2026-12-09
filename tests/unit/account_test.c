#include "server/account_dispatch.h"
#include "service/account.h"
#include "repository/session.h"
#include "transport/frame_io.h"
#include "transport/tcp.h"

#include <json-c/json.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#undef NDEBUG
#include <assert.h>

static bool fail_rng;

int __wrap_RAND_bytes(unsigned char *buffer, int size) {
    if (fail_rng) {
        return 0;
    }
    memset(buffer, 7, (size_t)size);
    return 1;
}

static void test_hash(void) {
    const unsigned char salt[ACCOUNT_SALT_SIZE] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    };
    const unsigned char expected[ACCOUNT_HASH_SIZE] = {
        0x10, 0x07, 0xcd, 0xbf, 0x7a, 0x4f, 0xf6, 0x24,
        0x8b, 0x7c, 0x53, 0x15, 0x72, 0xda, 0x9a, 0x6a,
        0x2c, 0xd7, 0xfb, 0x40, 0x9a, 0x9e, 0x9d, 0x6b,
        0x0b, 0x73, 0x35, 0x49, 0xcc, 0x93, 0xd9, 0xfa,
    };
    unsigned char hash[ACCOUNT_HASH_SIZE];
    assert(!account_hash_password("short", 5, salt, hash));
    assert(account_hash_password("dummy\0test", 10, salt, hash));
    assert(memcmp(hash, expected, sizeof(hash)) == 0);
}

static void test_rng_failure(sqlite3 *db) {
    const AccountRequest request = {
        .connection_id = 1, .request_id = "rng", .request_id_size = 3, .action = "AUTH.REGISTER",
    };
    AccountProfile profile;
    fail_rng = true;
    assert(account_register(db, &request, "alice", 5, "demo-pass", 9, &profile) ==
           ACCOUNT_INTERNAL_ERROR);
    fail_rng = false;
    bool found;
    assert(account_find(db, 1, &profile, &found) == DB_OK && !found);
}

typedef struct {
    sqlite3 *db;
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    bool started;
    bool released;
} AuthGate;

static bool held_auth_job(const WorkerMessage *job, WorkerMessage *result, void *context) {
    AuthGate *gate = context;
    pthread_mutex_lock(&gate->mutex);
    gate->started = true;
    pthread_cond_signal(&gate->ready);
    while (!gate->released) {
        pthread_cond_wait(&gate->ready, &gate->mutex);
    }
    pthread_mutex_unlock(&gate->mutex);
    AccountWorkerContext worker = {.db = gate->db};
    return handle_account_job(job, result, &worker);
}

static const char *field(struct json_object *object, const char *name) {
    struct json_object *value = json_object_object_get(object, name);
    assert(json_object_is_type(value, json_type_string));
    return json_object_get_string(value);
}

static void send_request(int fd, const char *id, const char *command, const char *payload) {
    char body[256];
    const int size = snprintf(body, sizeof(body),
                              "{\"v\":1,\"type\":\"request\",\"request_id\":\"%s\","
                              "\"command\":\"%s\",\"payload\":%s}", id, command, payload);
    assert(size > 0 && (size_t)size < sizeof(body));
    assert(send_frame(fd, body, (size_t)size) == 0);
}

static struct json_object *read_reply(PollServer *server, int fd, const char *id, const char *error) {
    struct pollfd peer = {.fd = fd, .events = POLLIN};
    const int64_t deadline = monotonic_ms() + 3000;
    while (poll(&peer, 1, 0) == 0) {
        assert(monotonic_ms() < deadline);
        assert(poll_server_step(server, monotonic_ms(), 10) == 0);
    }
    FrameInput frame = {0};
    assert(receive_frame_until(fd, &frame, deadline) == 1);
    struct json_object *reply = json_tokener_parse(frame.reader.body);
    assert(reply != NULL && strcmp(field(reply, "request_id"), id) == 0);
    struct json_object *ok = json_object_object_get(reply, "ok");
    assert(json_object_is_type(ok, json_type_boolean));
    assert(json_object_get_boolean(ok) == (error == NULL));
    if (error != NULL) {
        assert(strcmp(field(json_object_object_get(reply, "error"), "code"), error) == 0);
    }
    frame_reset(&frame.reader);
    return reply;
}

static int64_t assert_profile(struct json_object *reply, const char *name) {
    struct json_object *data = json_object_object_get(reply, "data");
    assert(json_object_object_length(data) == 3);
    assert(strcmp(field(data, "username"), name) == 0);
    assert(strlen(field(data, "created_at")) == 20);
    const int64_t id = json_object_get_int64(json_object_object_get(data, "user_id"));
    assert(id > 0);
    json_object_put(reply);
    return id;
}

static int64_t fixture_session(sqlite3 *db, int64_t user_id, unsigned char seed) {
    SessionRecord session = {.user_id = user_id, .expires_at = "2099-01-01T00:00:00Z"};
    const unsigned char digest[SESSION_SECRET_SIZE] = {seed};
    assert(session_insert(db, &session, digest, "2024-01-01T00:00:00Z") == DB_OK);
    return session.id;
}

static void test_dispatch_and_jobs(sqlite3 *auth_db, sqlite3 *business_db) {
    const int listener = open_listener("127.0.0.1", 0);
    assert(listener >= 0);
    static PollServer server;
    assert(poll_server_init(&server, listener) == 0);
    AuthGate gate = {.db = auth_db, .mutex = PTHREAD_MUTEX_INITIALIZER,
                     .ready = PTHREAD_COND_INITIALIZER};
    Worker auth, business;
    assert(worker_init(&auth, 1, held_auth_job, &gate) == 0);
    AccountWorkerContext business_context = {.db = business_db};
    assert(worker_init(&business, 2, handle_account_job, &business_context) == 0);
    server.auth_worker = &auth;
    server.business_worker = &business;
    server.dispatch_request = handle_server_request;

    int peers[2];
    for (size_t i = 0; i < 2; ++i) {
        int pair[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        assert(set_nonblocking(pair[0], 1) == 0);
        server.clients[i] = (Connection){.fd = pair[0], .connection_id = i + 1};
        peers[i] = pair[1];
    }
    const char alice[] = "{\"username\":\"alice\",\"password\":\"demo-pass\"}";
    const char bob[] = "{\"username\":\"bob\",\"password\":\"demo-pass\"}";
    send_request(peers[0], "reg-a", "AUTH.REGISTER", alice);
    assert(poll_server_step(&server, monotonic_ms(), 0) == 0);
    pthread_mutex_lock(&gate.mutex);
    while (!gate.started) {
        pthread_cond_wait(&gate.ready, &gate.mutex);
    }
    pthread_mutex_unlock(&gate.mutex);

    send_request(peers[1], "queue-b", "AUTH.REGISTER", bob);
    json_object_put(read_reply(&server, peers[1], "queue-b", "SERVER_BUSY"));
    send_request(peers[1], "ping-b", "PING", "{}");
    json_object_put(read_reply(&server, peers[1], "ping-b", NULL));
    assert(server.clients[0].request_active && server.clients[0].auth_job_active);

    pthread_mutex_lock(&gate.mutex);
    gate.released = true;
    pthread_cond_signal(&gate.ready);
    pthread_mutex_unlock(&gate.mutex);
    const int64_t alice_id = assert_profile(read_reply(&server, peers[0], "reg-a", NULL), "alice");
    assert(server.clients[0].user_id == 0 && server.clients[0].auth_deadline > monotonic_ms());
    send_request(peers[0], "anonymous", "ACCOUNT.ME", "{}");
    json_object_put(read_reply(&server, peers[0], "anonymous", "AUTH_REQUIRED"));

    send_request(peers[1], "reg-b", "AUTH.REGISTER", bob);
    const int64_t bob_id = assert_profile(read_reply(&server, peers[1], "reg-b", NULL), "bob");
    assert(alice_id != bob_id);
    server.clients[0].user_id = alice_id;
    server.clients[1].user_id = bob_id;
    server.clients[0].session_id = fixture_session(auth_db, alice_id, 1);
    server.clients[1].session_id = fixture_session(auth_db, bob_id, 2);
    send_request(peers[0], "me-a", "ACCOUNT.ME", "{}");
    send_request(peers[1], "me-b", "ACCOUNT.ME", "{}");
    assert(assert_profile(read_reply(&server, peers[0], "me-a", NULL), "alice") == alice_id);
    assert(assert_profile(read_reply(&server, peers[1], "me-b", NULL), "bob") == bob_id);

    send_request(peers[1], "reg-logged-in", "AUTH.REGISTER", alice);
    json_object_put(read_reply(&server, peers[1], "reg-logged-in", "INVALID_STATE"));
    send_request(peers[1], "me-foreign", "ACCOUNT.ME", "{\"user_id\":1}");
    json_object_put(read_reply(&server, peers[1], "me-foreign", "VALIDATION_ERROR"));
    server.clients[1].session_id = 999;
    send_request(peers[1], "me-missing", "ACCOUNT.ME", "{}");
    json_object_put(read_reply(&server, peers[1], "me-missing", "SESSION_REVOKED"));

    poll_server_destroy(&server);
    assert(close(peers[0]) == 0 && close(peers[1]) == 0);
    worker_destroy(&auth);
    worker_destroy(&business);
    pthread_cond_destroy(&gate.ready);
    pthread_mutex_destroy(&gate.mutex);
    assert(close(listener) == 0);
}

int main(void) {
    test_hash();
    char filename[] = "/tmp/places-account-unit-XXXXXX";
    const int fd = mkstemp(filename);
    assert(fd >= 0 && close(fd) == 0);
    sqlite3 *auth_db, *business_db;
    assert(db_open(filename, &auth_db) == 0 && db_migrate(auth_db, NULL) == DB_OK);
    assert(db_open(filename, &business_db) == 0);
    test_rng_failure(auth_db);
    test_dispatch_and_jobs(auth_db, business_db);
    db_close(business_db);
    db_close(auth_db);
    assert(unlink(filename) == 0);
    return 0;
}
