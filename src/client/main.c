#include "client/session.h"
#include "config.h"
#include "transport/frame_io.h"
#include "transport/tcp.h"

#include <errno.h>
#include <json-c/json.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { PING_TIMEOUT_MS = 5000 };

static const char PING_REQUEST[] =
    "{\"v\":1,\"type\":\"request\",\"request_id\":\"r1\",\"command\":\"PING\",\"payload\":{}}";

static const char *get_string(struct json_object *object, const char *key) {
    struct json_object *value = json_object_object_get(object, key);
    if (!json_object_is_type(value, json_type_string)) {
        return NULL;
    }
    const char *text = json_object_get_string(value);
    return strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static bool is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static bool valid_server_time(const char *text) {
    if (text == NULL || strlen(text) != 20) {
        return false;
    }
    if (text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text[19] != 'Z') {
        return false;
    }
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    char extra = '\0';
    if (sscanf(text, "%4d-%2d-%2dT%2d:%2d:%2dZ%c",
               &year, &month, &day, &hour, &minute, &second, &extra) != 6) {
        return false;
    }
    if (year < 1970 || month < 1 || month > 12 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 59) {
        return false;
    }
    static const int days_in_month[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = days_in_month[month - 1];
    if (month == 2 && is_leap_year(year)) {
        max_day = 29;
    }
    return day >= 1 && day <= max_day;
}

static int show_ping_response(struct json_object *response) {
    struct json_object *version = json_object_object_get(response, "v");
    struct json_object *ok = json_object_object_get(response, "ok");
    const char *type = get_string(response, "type");
    const char *id = get_string(response, "request_id");
    if (!json_object_is_type(version, json_type_int) || json_object_get_int64(version) != 1 ||
        type == NULL || strcmp(type, "response") != 0 || id == NULL || strcmp(id, "r1") != 0 ||
        !json_object_is_type(ok, json_type_boolean)) {
        fputs("Invalid PING response\n", stderr);
        return 1;
    }

    if (json_object_get_boolean(ok)) {
        struct json_object *data = json_object_object_get(response, "data");
        const char *server_time = get_string(data, "server_time");
        if (valid_server_time(server_time) &&
            !json_object_object_get_ex(response, "error", NULL)) {
            printf("PING OK %s\n", server_time);
            return 0;
        }
    } else {
        struct json_object *error = json_object_object_get(response, "error");
        const char *code = get_string(error, "code");
        if (code != NULL && code[0] != '\0' && code[strspn(code, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_")] == '\0' &&
            get_string(error, "message") != NULL &&
            !json_object_object_get_ex(response, "data", NULL)) {
            fprintf(stderr, "PING failed (%s)\n", code);
            return 1;
        }
    }
    fputs("Invalid PING response\n", stderr);
    return 1;
}

static int ping_io_error(void) {
    if (errno == ETIMEDOUT) {
        fputs("PING timeout\n", stderr);
    } else if (errno == EPROTO) {
        fputs("Invalid PING response\n", stderr);
    } else {
        perror("PING I/O");
    }
    return 1;
}

static int ping_server(int client) {
    const int64_t start = monotonic_ms();
    if (start < 0) {
        perror("clock_gettime");
        return 1;
    }
    const int64_t deadline = start + PING_TIMEOUT_MS;
    // Gửi rồi nhận phản hồi như bài 2-Chap2/tcp_client.c.
    if (send_frame_until(client, PING_REQUEST, sizeof(PING_REQUEST) - 1, deadline) < 0) {
        return ping_io_error();
    }

    FrameInput input = {0};
    const int received = receive_frame_until(client, &input, deadline);
    int status;
    if (received == 1) {
        struct json_object *response = json_tokener_parse(input.reader.body);
        if (response == NULL) {
            fputs("Invalid PING response\n", stderr);
            status = 1;
        } else {
            status = show_ping_response(response);
            json_object_put(response);
        }
    } else if (received == 0) {
        fputs("Missing PING response\n", stderr);
        status = 1;
    } else {
        status = ping_io_error();
    }
    frame_reset(&input.reader);
    return status;
}

int main(int argc, char *argv[]) {
    Config config;
    const int status = read_config(APP_CLIENT, argc, argv, &config);
    if (status != 0 || config.help || config.check_config) {
        return status;
    }

    const int client = connect_to_server(config.host, config.port);
    if (client == -1) {
        return 1;
    }
    printf("Connected to %s:%u\n", config.host, (unsigned)config.port);
    fflush(stdout);
    if (config.interactive) {
        ClientSession session;
        client_session_init(&session, config.host, config.port, STDIN_FILENO,
                            stdout, stderr, config.sync_interval_ms);
        int result = 1;
        if (client_session_attach_fd(&session, client)) {
            result = client_session_run(&session);
        }
        client_session_destroy(&session);
        return result;
    }
    const int result = ping_server(client);
    close(client);
    return result;
}
