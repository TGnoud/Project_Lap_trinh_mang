#include "config.h"
#include "repository/db.h"
#include "server/account_dispatch.h"
#include "transport/poll_server.h"
#include "transport/tcp.h"
#include "transport/worker.h"

#include <unistd.h>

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
    AuthRate rate = {0};
    AccountWorkerContext business = {.db = business_db};
    AccountWorkerContext auth = {.db = auth_db, .rate = &rate};
    if (port == -1 ||
        worker_init(&business_worker, WORKER_BUSINESS_QUEUE_SIZE,
                    handle_account_job, &business) == -1 ||
        worker_init(&auth_worker, WORKER_AUTH_QUEUE_SIZE,
                    handle_account_job, &auth) == -1) {
        worker_destroy(&auth_worker);
        worker_destroy(&business_worker);
        close(listener);
        db_close(auth_db);
        db_close(business_db);
        return 1;
    }

    const int result = run_poll_server_with_workers(
        listener, config.host, port, &business_worker, &auth_worker, handle_server_request);
    worker_destroy(&auth_worker);
    worker_destroy(&business_worker);
    close(listener);
    db_close(auth_db);
    db_close(business_db);
    return result;
}
