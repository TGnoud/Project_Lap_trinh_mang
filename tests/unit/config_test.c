#include "config.h"

// Keep assertions active in both Debug and Release builds.
#undef NDEBUG
#include <assert.h>
#include <string.h>

#define ARG_COUNT(args) ((int)(sizeof(args) / sizeof((args)[0])))

static void test_defaults(void) {
    char *args[] = {"places"};
    Config config;
    assert(parse_config(APP_SERVER, ARG_COUNT(args), args, &config) == 0);
    assert(strcmp(config.host, "127.0.0.1") == 0);
    assert(config.port == 9000);
    assert(strcmp(config.db_path, "places.db") == 0);
    assert(!config.help && !config.check_config);

    assert(parse_config(APP_CLIENT, ARG_COUNT(args), args, &config) == 0);
    assert(strcmp(config.host, "127.0.0.1") == 0);
    assert(config.port == 9000);
    assert(config.db_path[0] == '\0');
    assert(!config.interactive && config.sync_interval_ms == CONFIG_DEFAULT_SYNC_MS);
}

static void test_overrides(void) {
    char *server_args[] = {"place_server", "--host", "192.0.2.10", "--port", "0",
                           "--db", "test data/places.db", "--check-config"};
    Config config;
    assert(parse_config(APP_SERVER, ARG_COUNT(server_args), server_args, &config) == 0);
    assert(strcmp(config.host, "192.0.2.10") == 0);
    assert(config.port == 0);
    assert(strcmp(config.db_path, "test data/places.db") == 0);
    assert(config.check_config);

    char *client_args[] = {"place_cli", "--port", "65535", "--interactive", "--sync-ms", "250", "--help"};
    assert(parse_config(APP_CLIENT, ARG_COUNT(client_args), client_args, &config) == 0);
    assert(config.port == 65535);
    assert(config.interactive && config.sync_interval_ms == 250 && config.help);
}

static void test_invalid_ports(void) {
    char *invalid[] = {"65536", "99999999999999", "1844674407370955161600", "-1", "+1", "1.5", " 80", "80x"};
    Config config;
    for (int i = 0; i < ARG_COUNT(invalid); ++i) {
        char *args[] = {"places", "--port", invalid[i]};
        assert(parse_config(APP_SERVER, ARG_COUNT(args), args, &config) == 2);
        assert(parse_config(APP_CLIENT, ARG_COUNT(args), args, &config) == 2);
    }
    char *zero[] = {"place_cli", "--port", "0"};
    assert(parse_config(APP_CLIENT, ARG_COUNT(zero), zero, &config) == 2);
}

static void test_invalid_options(void) {
    char *missing[] = {"places", "--host"};
    char *empty[] = {"places", "--host", ""};
    char *next_option[] = {"places", "--db", "--check-config"};
    char *unknown[] = {"places", "--unknown"};
    char *client_db[] = {"place_cli", "--db", "other.db"};
    char *server_interactive[] = {"place_server", "--interactive"};
    char *server_sync[] = {"place_server", "--sync-ms", "500"};
    char *low_sync[] = {"place_cli", "--sync-ms", "50"};
    char *high_sync[] = {"place_cli", "--sync-ms", "90000"};
    char *bad_sync[] = {"place_cli", "--sync-ms", "abc"};
    Config config;
    assert(parse_config(APP_SERVER, ARG_COUNT(missing), missing, &config) == 2);
    assert(parse_config(APP_SERVER, ARG_COUNT(empty), empty, &config) == 2);
    assert(parse_config(APP_SERVER, ARG_COUNT(next_option), next_option, &config) == 2);
    assert(parse_config(APP_SERVER, ARG_COUNT(unknown), unknown, &config) == 2);
    assert(parse_config(APP_CLIENT, ARG_COUNT(client_db), client_db, &config) == 2);
    assert(parse_config(APP_SERVER, ARG_COUNT(server_interactive), server_interactive, &config) == 2);
    assert(parse_config(APP_SERVER, ARG_COUNT(server_sync), server_sync, &config) == 2);
    assert(parse_config(APP_CLIENT, ARG_COUNT(low_sync), low_sync, &config) == 2);
    assert(parse_config(APP_CLIENT, ARG_COUNT(high_sync), high_sync, &config) == 2);
    assert(parse_config(APP_CLIENT, ARG_COUNT(bad_sync), bad_sync, &config) == 2);
}

int main(void) {
    test_defaults();
    test_overrides();
    test_invalid_ports();
    test_invalid_options();
    return 0;
}
