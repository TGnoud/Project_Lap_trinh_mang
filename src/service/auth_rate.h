#ifndef PLACES_AUTH_RATE_H
#define PLACES_AUTH_RATE_H

#include "repository/account.h"

enum {
    AUTH_RATE_SLOTS = 256,
    AUTH_RATE_USER_FAILURES = 5,
    AUTH_RATE_IP_FAILURES = 20,
    AUTH_RATE_WINDOW_MS = 60000,
};

typedef struct {
    char username[ACCOUNT_USERNAME_MAX + 1];
    uint32_t ip;
    unsigned count;
    int64_t failed_at[AUTH_RATE_IP_FAILURES];
} AuthRateEntry;

typedef struct {
    AuthRateEntry users[AUTH_RATE_SLOTS];
    AuthRateEntry ips[AUTH_RATE_SLOTS];
} AuthRate;

/* Used only by the auth worker. A NULL username checks the IP alone. */
bool auth_rate_allowed(AuthRate *rate, const char *username, uint32_t ip, int64_t now);
void auth_rate_record(AuthRate *rate, const char *username, uint32_t ip, int64_t now);

#endif
