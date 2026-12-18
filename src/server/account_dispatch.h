#ifndef PLACES_ACCOUNT_DISPATCH_H
#define PLACES_ACCOUNT_DISPATCH_H

#include "repository/db.h"
#include "service/auth_rate.h"
#include "transport/poll_server.h"

typedef struct {
    sqlite3 *db;
    AuthRate *rate;
} AccountWorkerContext;

bool handle_server_request(Connection *client, const char *body, size_t body_size,
                            int64_t now, void *context);
bool handle_account_job(const WorkerMessage *job, WorkerMessage *result, void *context);

#endif
