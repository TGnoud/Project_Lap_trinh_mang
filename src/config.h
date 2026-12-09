#ifndef PLACES_CONFIG_H
#define PLACES_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

typedef enum { APP_SERVER, APP_CLIENT } App;

enum {
    CONFIG_DEFAULT_SYNC_MS = 5000,
    CONFIG_MIN_SYNC_MS = 100,
    CONFIG_MAX_SYNC_MS = 60000,
};

typedef struct {
    const char *host;
    uint16_t port;
    const char *db_path;
    bool help;
    bool check_config;
    bool interactive;
    int sync_interval_ms;
} Config;

/* host and db_path refer to argv strings or to string literals. */
int parse_config(App app, int argc, char *const argv[], Config *config);
int read_config(App app, int argc, char *const argv[], Config *config);

#endif
