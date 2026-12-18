#ifndef PLACES_CLIENT_CACHE_H
#define PLACES_CLIENT_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
    CLIENT_UUID_SIZE = 36,
    CLIENT_NAME_MAX = 200,
    CLIENT_ADDRESS_MAX = 500,
    CLIENT_NOTE_MAX = 2000,
};

typedef struct {
    char id[CLIENT_UUID_SIZE + 1];
    char name[CLIENT_NAME_MAX + 1];
    char address[CLIENT_ADDRESS_MAX + 1];
    char category[16];
    char note[CLIENT_NOTE_MAX + 1];
    char source_type[16];
    char shared_by[40];
    char created_at[40];
    char updated_at[40];
    int64_t version;
    int64_t source_share_id;
} ClientPlace;

typedef struct {
    int64_t event_id;
    int64_t share_id;
    char shared_by[40];
    char place_name[CLIENT_NAME_MAX + 1];
    bool ack_pending;
    bool acked;
} ClientInboxEvent;

typedef struct {
    int64_t user_id;
    char username[40];
    int64_t sync_cursor;
    bool stale;
    ClientPlace *items;
    size_t count;
    size_t capacity;
    int64_t *seen_events;
    size_t seen_count;
    size_t seen_capacity;
    ClientInboxEvent *events;
    size_t event_count;
    size_t event_capacity;
} ClientCache;

void client_cache_init(ClientCache *cache);
void client_cache_clear(ClientCache *cache);
void client_cache_bind_user(ClientCache *cache, int64_t user_id, const char *username);

bool client_cache_upsert(ClientCache *cache, const ClientPlace *place);
bool client_cache_remove(ClientCache *cache, const char *place_id);
const ClientPlace *client_cache_find(const ClientCache *cache, const char *place_id);

typedef enum {
    CLIENT_EVENT_NEW = 0,
    CLIENT_EVENT_DUPLICATE,
    CLIENT_EVENT_OOM,
} ClientEventSeenStatus;

/* Records event_id if unseen; distinguishes duplicate from allocation failure. */
ClientEventSeenStatus client_cache_mark_event_seen(ClientCache *cache, int64_t event_id);
/* Stores inbox event metadata in RAM per account before ACK; deduplicates display on reconnect. */
ClientEventSeenStatus client_cache_record_event(ClientCache *cache, int64_t event_id,
                                                int64_t share_id, const char *shared_by,
                                                const char *place_name, bool queue_ack);
bool client_cache_next_pending_ack(const ClientCache *cache, int64_t *event_id);
void client_cache_mark_event_acked(ClientCache *cache, int64_t event_id);

void client_cache_print_place(const ClientPlace *place, bool stale, FILE *out);
size_t client_cache_print_list(const ClientCache *cache, const char *category,
                               const char *source_type, FILE *out);

#endif
