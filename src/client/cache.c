#include "client/cache.h"

#include <stdlib.h>
#include <string.h>

void client_cache_init(ClientCache *cache) {
    memset(cache, 0, sizeof(*cache));
}

void client_cache_clear(ClientCache *cache) {
    free(cache->items);
    free(cache->seen_events);
    free(cache->events);
    memset(cache, 0, sizeof(*cache));
}

void client_cache_bind_user(ClientCache *cache, int64_t user_id, const char *username) {
    if (cache->user_id != user_id) {
        client_cache_clear(cache);
        cache->user_id = user_id;
    }
    if (username != NULL && username[0] != '\0') {
        snprintf(cache->username, sizeof(cache->username), "%s", username);
    }
}

bool client_cache_upsert(ClientCache *cache, const ClientPlace *place) {
    size_t index = 0;
    while (index < cache->count) {
        const int cmp = strcmp(cache->items[index].id, place->id);
        if (cmp == 0) {
            cache->items[index] = *place;
            return true;
        }
        if (cmp > 0) {
            break;
        }
        ++index;
    }

    if (cache->count == cache->capacity) {
        const size_t next_cap = cache->capacity == 0 ? 16 : cache->capacity * 2;
        ClientPlace *grown = realloc(cache->items, next_cap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        cache->items = grown;
        cache->capacity = next_cap;
    }
    if (index < cache->count) {
        memmove(&cache->items[index + 1], &cache->items[index],
                (cache->count - index) * sizeof(*cache->items));
    }
    cache->items[index] = *place;
    ++cache->count;
    return true;
}

bool client_cache_remove(ClientCache *cache, const char *place_id) {
    for (size_t i = 0; i < cache->count; ++i) {
        if (strcmp(cache->items[i].id, place_id) == 0) {
            if (i + 1 < cache->count) {
                memmove(&cache->items[i], &cache->items[i + 1],
                        (cache->count - i - 1) * sizeof(*cache->items));
            }
            --cache->count;
            return true;
        }
    }
    return false;
}

const ClientPlace *client_cache_find(const ClientCache *cache, const char *place_id) {
    for (size_t i = 0; i < cache->count; ++i) {
        if (strcmp(cache->items[i].id, place_id) == 0) {
            return &cache->items[i];
        }
    }
    return NULL;
}

ClientEventSeenStatus client_cache_mark_event_seen(ClientCache *cache, int64_t event_id) {
    for (size_t i = 0; i < cache->seen_count; ++i) {
        if (cache->seen_events[i] == event_id) {
            return CLIENT_EVENT_DUPLICATE;
        }
    }
    if (cache->seen_count == cache->seen_capacity) {
        const size_t next_cap = cache->seen_capacity == 0 ? 16 : cache->seen_capacity * 2;
        int64_t *grown = realloc(cache->seen_events, next_cap * sizeof(*grown));
        if (grown == NULL) {
            return CLIENT_EVENT_OOM;
        }
        cache->seen_events = grown;
        cache->seen_capacity = next_cap;
    }
    cache->seen_events[cache->seen_count++] = event_id;
    return CLIENT_EVENT_NEW;
}

ClientEventSeenStatus client_cache_record_event(ClientCache *cache, int64_t event_id,
                                                int64_t share_id, const char *shared_by,
                                                const char *place_name, bool queue_ack) {
    const ClientEventSeenStatus seen = client_cache_mark_event_seen(cache, event_id);
    if (seen == CLIENT_EVENT_OOM) {
        return CLIENT_EVENT_OOM;
    }
    if (seen == CLIENT_EVENT_DUPLICATE) {
        if (queue_ack) {
            for (size_t i = 0; i < cache->event_count; ++i) {
                if (cache->events[i].event_id == event_id && !cache->events[i].acked) {
                    cache->events[i].ack_pending = true;
                    break;
                }
            }
        }
        return CLIENT_EVENT_DUPLICATE;
    }
    if (cache->event_count == cache->event_capacity) {
        const size_t next_cap = cache->event_capacity == 0 ? 16 : cache->event_capacity * 2;
        ClientInboxEvent *grown = realloc(cache->events, next_cap * sizeof(*grown));
        if (grown == NULL) {
            return CLIENT_EVENT_OOM;
        }
        cache->events = grown;
        cache->event_capacity = next_cap;
    }
    ClientInboxEvent *slot = &cache->events[cache->event_count++];
    *slot = (ClientInboxEvent){
        .event_id = event_id,
        .share_id = share_id > 0 ? share_id : event_id,
        .ack_pending = queue_ack,
        .acked = false,
    };
    if (shared_by != NULL) {
        snprintf(slot->shared_by, sizeof(slot->shared_by), "%s", shared_by);
    }
    if (place_name != NULL) {
        snprintf(slot->place_name, sizeof(slot->place_name), "%s", place_name);
    }
    return CLIENT_EVENT_NEW;
}

bool client_cache_next_pending_ack(const ClientCache *cache, int64_t *event_id) {
    for (size_t i = 0; i < cache->event_count; ++i) {
        if (cache->events[i].ack_pending && !cache->events[i].acked) {
            *event_id = cache->events[i].event_id;
            return true;
        }
    }
    return false;
}

void client_cache_mark_event_acked(ClientCache *cache, int64_t event_id) {
    for (size_t i = 0; i < cache->event_count; ++i) {
        if (cache->events[i].event_id == event_id) {
            cache->events[i].acked = true;
            cache->events[i].ack_pending = false;
            return;
        }
    }
}

void client_cache_print_place(const ClientPlace *place, bool stale, FILE *out) {
    const char *prefix = stale ? "[STALE] " : "";
    if (strcmp(place->source_type, "SHARED") == 0) {
        fprintf(out, "%sPLACE %s v%lld [%s] [SHARED by %s] %s | %s | note=%s\n",
                prefix, place->id, (long long)place->version, place->category,
                place->shared_by, place->name, place->address, place->note);
    } else {
        fprintf(out, "%sPLACE %s v%lld [%s] [OWN] %s | %s | note=%s\n",
                prefix, place->id, (long long)place->version, place->category,
                place->name, place->address, place->note);
    }
}

size_t client_cache_print_list(const ClientCache *cache, const char *category,
                               const char *source_type, FILE *out) {
    if (cache->stale) {
        fprintf(out, "[OFFLINE/STALE] Reading cached places (cursor=%lld)\n",
                (long long)cache->sync_cursor);
    }
    size_t matched = 0;
    for (size_t i = 0; i < cache->count; ++i) {
        const ClientPlace *place = &cache->items[i];
        if (category != NULL && strcmp(place->category, category) != 0) {
            continue;
        }
        if (source_type != NULL && strcmp(place->source_type, source_type) != 0) {
            continue;
        }
        client_cache_print_place(place, cache->stale, out);
        ++matched;
    }
    fprintf(out, "LIST_END count=%zu cursor=%lld\n", matched, (long long)cache->sync_cursor);
    return matched;
}
