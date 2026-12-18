#include "service/auth_rate.h"
#include "service/session.h"
#include "transport/poll_server.h"
#include "transport/tcp.h"

#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#undef NDEBUG
#include <assert.h>

int __wrap_RAND_bytes(unsigned char *buffer, int size) {
    (void)buffer;
    (void)size;
    return 0;
}

static void test_lifetime_and_token(void) {
    SessionRecord session = {.expires_at = "2026-12-04T00:00:00Z"};
    assert(session_state(&session, "2026-12-03T23:59:59Z") == ACCOUNT_OK);
    assert(session_state(&session, "2026-12-04T00:00:00Z") == ACCOUNT_SESSION_EXPIRED);
    session.revoked = true;
    assert(session_state(&session, "2026-12-04T00:00:00Z") == ACCOUNT_SESSION_REVOKED);

    char token[SESSION_TOKEN_SIZE];
    unsigned char digest[SESSION_SECRET_SIZE], lower[SESSION_SECRET_SIZE];
    memset(token, 'a', sizeof(token));
    assert(session_token_digest(token, sizeof(token), lower));
    memset(token, 'A', sizeof(token));
    assert(session_token_digest(token, sizeof(token), digest));
    assert(memcmp(digest, lower, sizeof(digest)) == 0);
    token[0] = 'g';
    assert(!session_token_digest(token, sizeof(token), digest));
    assert(!session_token_digest(token, sizeof(token) - 1, digest));
}

static void test_limits(void) {
    AuthRate rate = {0};
    for (int i = 0; i < AUTH_RATE_USER_FAILURES; ++i) {
        assert(auth_rate_allowed(&rate, "alice", 1, i));
        auth_rate_record(&rate, "alice", 1, i);
    }
    assert(!auth_rate_allowed(&rate, "alice", 2, AUTH_RATE_WINDOW_MS - 1));
    assert(auth_rate_allowed(&rate, "alice", 2, AUTH_RATE_WINDOW_MS));
    assert(auth_rate_allowed(&rate, "other", 1, AUTH_RATE_WINDOW_MS));

    const int64_t start = AUTH_RATE_WINDOW_MS + 100;
    for (int i = 0; i < AUTH_RATE_IP_FAILURES; ++i) {
        assert(auth_rate_allowed(&rate, NULL, 3, start + i));
        auth_rate_record(&rate, NULL, 3, start + i);
    }
    assert(!auth_rate_allowed(&rate, "other", 3, start + AUTH_RATE_WINDOW_MS - 1));
    assert(auth_rate_allowed(&rate, "other", 3, start + AUTH_RATE_WINDOW_MS));

    AuthRate saturated = {0};
    for (uint32_t ip = 1; ip <= AUTH_RATE_SLOTS; ++ip) {
        auth_rate_record(&saturated, NULL, ip, ip);
    }
    assert(!auth_rate_allowed(&saturated, NULL, AUTH_RATE_SLOTS + 1, AUTH_RATE_SLOTS));
    assert(auth_rate_allowed(&saturated, NULL, AUTH_RATE_SLOTS + 1, AUTH_RATE_WINDOW_MS + 1));

    // Username vượt quá ACCOUNT_USERNAME_MAX phải bị bỏ qua an toàn, không tràn bộ đệm.
    AuthRate guarded = {0};
    auth_rate_record(&guarded, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 9, 10);
    assert(guarded.users[0].count == 0);
}

static void test_rng_failure(void) {
    sqlite3 *db;
    assert(db_open(":memory:", &db) == 0 && db_migrate(db, NULL) == DB_OK);
    AccountProfile profile = {.username = "alice", .created_at = "2026-12-03T00:00:00Z"};
    const unsigned char salt[ACCOUNT_SALT_SIZE] = {42};
    unsigned char hash[ACCOUNT_HASH_SIZE];
    assert(account_hash_password("demo-pass", 9, salt, hash));
    assert(account_insert(db, &profile, salt, hash) == DB_OK);
    const AccountRequest request = {.connection_id = 1, .action = "AUTH.LOGIN"};
    SessionRecord session;
    char token[SESSION_TOKEN_SIZE + 1] = {0};
    assert(session_login(db, &request, "alice", "demo-pass", 9, &session, token) ==
           ACCOUNT_INTERNAL_ERROR);
    assert(session.id == 0 && token[0] == '\0');
    assert(session_find(db, 1, NULL, &session) == DB_OK && session.id == 0);
    db_close(db);
}

static bool fake_completion(const WorkerMessage *job, WorkerMessage *result, void *context) {
    (void)context;
    result->effect = job->body[0] == 'a' ? WORKER_ATTACH_SESSION : WORKER_REVOKE_SESSION;
    result->identity = job->identity;
    result->body = strdup("{}");
    assert(result->body != NULL);
    result->body_size = 2;
    return true;
}

static int fixture_peer(PollServer *server, size_t slot, uint64_t id, WorkerIdentity identity) {
    int peers[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, peers) == 0);
    assert(set_nonblocking(peers[0], 1) == 0);
    server->clients[slot] = (Connection){
        .fd = peers[0], .connection_id = id, .user_id = identity.user_id,
        .session_id = identity.session_id,
    };
    return peers[1];
}

static void await_completion(PollServer *server, Worker *worker, uint64_t id,
                             WorkerIdentity identity, const char *command) {
    assert(worker_submit(worker, id, identity, command, strlen(command)));
    struct pollfd notice = {.fd = worker_notify_fd(worker), .events = POLLIN};
    assert(poll(&notice, 1, 2000) == 1);
    assert(poll_server_step(server, monotonic_ms(), 0) == 0);
}

static void test_stale_completion(void) {
    const WorkerIdentity alice = {.user_id = 1, .session_id = 10};
    const WorkerIdentity other_session = {.user_id = 1, .session_id = 11};
    const int listener = open_listener("127.0.0.1", 0);
    Worker worker;
    static PollServer server;
    assert(listener >= 0 && poll_server_init(&server, listener) == 0);
    assert(worker_init(&worker, 2, fake_completion, NULL) == 0);
    server.auth_worker = &worker;
    const int peer = fixture_peer(&server, 0, 2, (WorkerIdentity){0});
    const int sibling = fixture_peer(&server, 1, 3, alice);
    const int independent = fixture_peer(&server, 2, 4, other_session);
    await_completion(&server, &worker, 1, alice, "attach");
    assert(server.clients[0].session_id == 0 && server.clients[0].tx_first == NULL);
    await_completion(&server, &worker, 1, alice, "revoke");
    assert(server.clients[0].fd >= 0 && server.clients[1].fd == -1 && server.clients[2].fd >= 0);
    char byte;
    assert(recv(sibling, &byte, 1, MSG_DONTWAIT) == 0);
    poll_server_destroy(&server);
    worker_destroy(&worker);
    assert(close(peer) == 0 && close(sibling) == 0 && close(independent) == 0 && close(listener) == 0);
}

static void test_logout_job_deadline(void) {
    Connection client = {
        .user_id = 1, .session_id = 2, .auth_job_active = true,
        .auth_deadline = WORKER_AUTH_BUDGET_MS,
    };
    assert(connection_deadline(&client) == WORKER_AUTH_BUDGET_MS);
    assert(!connection_expired(&client, WORKER_AUTH_BUDGET_MS - 1));
    assert(connection_expired(&client, WORKER_AUTH_BUDGET_MS));
    client.auth_job_active = false;
    assert(connection_deadline(&client) == 0);
    assert(!connection_expired(&client, WORKER_AUTH_BUDGET_MS));
}

int main(void) {
    test_lifetime_and_token();
    test_limits();
    test_rng_failure();
    test_stale_completion();
    test_logout_job_deadline();
    return 0;
}
