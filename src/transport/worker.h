#ifndef PLACES_WORKER_H
#define PLACES_WORKER_H

#include "common/types.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    WORKER_BUSINESS_QUEUE_SIZE = 256,
    WORKER_AUTH_QUEUE_SIZE = 128,
    WORKER_AUTH_BUDGET_MS = 45000,
};

typedef struct {
    int64_t user_id;
    int64_t session_id;
    uint32_t peer_ipv4;
} WorkerIdentity;

typedef enum {
    WORKER_JOB_REQUEST = 0,
    WORKER_JOB_PUSH_FETCH,
} WorkerJobKind;

typedef enum {
    WORKER_REPLY = 0,
    WORKER_ATTACH_SESSION,
    WORKER_REVOKE_SESSION,
    WORKER_NOTIFY_SHARE,
    WORKER_ACK_EVENT,
    WORKER_PUSH_EVENT,
} WorkerEffect;

typedef struct {
    WorkerJobKind kind;
    uint64_t connection_id;
    WorkerIdentity identity;
    WorkerEffect effect;
    int64_t event_id;
    int64_t notify_user_ids[SHARE_MAX_RECIPIENTS];
    size_t notify_count;
    char *body;
    size_t body_size;
} WorkerMessage;

/* A true result transfers a malloc response, or a NULL body to close the connection. */
typedef bool (*WorkerHandler)(const WorkerMessage *job, WorkerMessage *result, void *context);

typedef struct {
    WorkerMessage *items;
    size_t capacity;
    size_t head;
    size_t count;
} WorkerRing;

typedef struct {
    int pipe_fd[2];
    size_t capacity;
    size_t pending_total;
    bool stopping;
    bool started;
    WorkerHandler handler;
    void *context;
    WorkerRing jobs;
    WorkerRing results;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t thread;
} Worker;

int worker_init(Worker *worker, size_t capacity, WorkerHandler handler, void *context);
void worker_stop(Worker *worker);
void worker_destroy(Worker *worker);

bool worker_submit(Worker *worker, uint64_t connection_id, WorkerIdentity identity,
                   const char *body, size_t body_size);
bool worker_submit_push_fetch(Worker *worker, uint64_t connection_id, WorkerIdentity identity);
int worker_notify_fd(const Worker *worker);
void worker_drain_notify(Worker *worker);
bool worker_take_result(Worker *worker, WorkerMessage *result);

/* Default D05 handler that echoes the frame body on the worker thread. */
bool worker_echo_handler(const WorkerMessage *job, WorkerMessage *result, void *context);

#endif
