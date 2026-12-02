#include "config.h"
#include "protocol/dispatcher.h"
#include "repository/db.h"
#include "transport/poll_server.h"
#include "transport/tcp.h"
#include "transport/worker.h"

#include <json-c/json.h>
#include <unistd.h>

static bool handle_request(Connection *client, const char *body, size_t body_size,
                           int64_t now, void *context) {
    (void)context;
    struct json_object *response = dispatch_request(body, body_size);
    if (response == NULL) {
        return false;
    }
    size_t size;
    const char *json = json_object_to_json_string_length(response, JSON_C_TO_STRING_PLAIN,
                                                        &size);
    const bool queued = json != NULL && connection_queue_frame(client, json, size, now);
    json_object_put(response);
    return queued;
}

int main(int argc, char *argv[]) {
    Config config;
    const int status = read_config(APP_SERVER, argc, argv, &config);
    if (status != 0 || config.help || config.check_config) {
        return status;
    }

    // Chạy migration trước listen và mở riêng một kết nối SQLite cho mỗi worker.
    sqlite3 *business_db = NULL;
    sqlite3 *auth_db = NULL;
    if (db_open(config.db_path, &business_db) == -1 ||
        db_migrate(business_db, NULL) != DB_OK ||
        db_open(config.db_path, &auth_db) == -1) {
        db_close(auth_db);
        db_close(business_db);
        return 1;
    }

    const int listener = open_listener(config.host, config.port);
    if (listener == -1) {
        db_close(auth_db);
        db_close(business_db);
        return 1;
    }
    const int port = local_port(listener);
    Worker business_worker = {0};
    Worker auth_worker = {0};
    if (port == -1 ||
        worker_init(&business_worker, WORKER_BUSINESS_QUEUE_SIZE,
                    worker_echo_handler, business_db) == -1 ||
        worker_init(&auth_worker, WORKER_AUTH_QUEUE_SIZE,
                    worker_echo_handler, auth_db) == -1) {
        worker_destroy(&auth_worker);
        worker_destroy(&business_worker);
        close(listener);
        db_close(auth_db);
        db_close(business_db);
        return 1;
    }

    const int result = run_poll_server_with_workers(
        listener, config.host, port, &business_worker, &auth_worker, handle_request);
    worker_destroy(&auth_worker);
    worker_destroy(&business_worker);
    close(listener);
    db_close(auth_db);
    db_close(business_db);
    return result;
}
