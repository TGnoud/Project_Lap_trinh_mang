#include "service/auth_rate.h"

#include <string.h>

static void expire(AuthRateEntry *entry, int64_t now) {
    unsigned old = 0;
    while (old < entry->count && now - entry->failed_at[old] >= AUTH_RATE_WINDOW_MS) {
        ++old;
    }
    if (old != 0) {
        entry->count -= old;
        memmove(entry->failed_at, entry->failed_at + old, entry->count * sizeof(entry->failed_at[0]));
    }
}

static AuthRateEntry *find_entry(AuthRateEntry *entries, const char *username, uint32_t ip,
                                int64_t now) {
    AuthRateEntry *available = NULL;
    for (size_t i = 0; i < AUTH_RATE_SLOTS; ++i) {
        AuthRateEntry *entry = &entries[i];
        expire(entry, now);
        if (entry->count == 0) {
            if (available == NULL) {
                available = entry;
            }
        } else if (username == NULL ? entry->ip == ip : strcmp(entry->username, username) == 0) {
            return entry;
        }
    }
    return available;
}

bool auth_rate_allowed(AuthRate *rate, const char *username, uint32_t ip, int64_t now) {
    const AuthRateEntry *by_ip = find_entry(rate->ips, NULL, ip, now);
    if (by_ip == NULL || by_ip->count >= AUTH_RATE_IP_FAILURES) {
        return false;
    }
    if (username == NULL) {
        return true;
    }
    const AuthRateEntry *by_user = find_entry(rate->users, username, 0, now);
    return by_user != NULL && by_user->count < AUTH_RATE_USER_FAILURES;
}

static void record(AuthRateEntry *entry, const char *username, uint32_t ip, int64_t now,
                   unsigned limit) {
    if (entry == NULL || entry->count >= limit) {
        return;
    }
    if (entry->count == 0) {
        entry->ip = ip;
        if (username != NULL) {
            const size_t len = strlen(username);
            if (len > ACCOUNT_USERNAME_MAX) {
                return;
            }
            memcpy(entry->username, username, len + 1);
        }
    }
    entry->failed_at[entry->count++] = now;
}

void auth_rate_record(AuthRate *rate, const char *username, uint32_t ip, int64_t now) {
    record(find_entry(rate->ips, NULL, ip, now), NULL, ip, now, AUTH_RATE_IP_FAILURES);
    if (username != NULL) {
        record(find_entry(rate->users, username, 0, now), username, 0, now, AUTH_RATE_USER_FAILURES);
    }
}
