#include "protocol/dispatcher.h"
#include "protocol/frame.h"

#include <assert.h>
#include <json-c/json.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

static bool clock_fails;

time_t __wrap_time(time_t *out) {
    const time_t value = clock_fails ? (time_t)-1 : (time_t)1709164800;
    if (out != NULL) {
        *out = value;
    }
    return value;
}

static const char PING_REQUEST[] =
    "{\"v\":1,\"type\":\"request\",\"request_id\":\"café ☕\",\"command\":\"PING\",\"payload\":{}} ";

static const char *get_string(struct json_object *object, const char *key) {
    struct json_object *value = json_object_object_get(object, key);
    assert(json_object_is_type(value, json_type_string));
    return json_object_get_string(value);
}

static struct json_object *local_response(const char *body, size_t size) {
    DispatchRequest request = dispatch_request(body, size);
    assert(request.command == COMMAND_LOCAL);
    struct json_object *response = json_object_get(request.response);
    dispatch_release(&request);
    return response;
}

static struct json_object *check_envelope(const char *request, const char *id, bool success) {
    struct json_object *response = local_response(request, strlen(request));
    assert(response != NULL);
    struct json_object *version = json_object_object_get(response, "v");
    assert(json_object_is_type(version, json_type_int) && json_object_get_int(version) == 1);
    assert(strcmp(get_string(response, "type"), "response") == 0);
    assert(strcmp(get_string(response, "request_id"), id) == 0);
    struct json_object *ok = json_object_object_get(response, "ok");
    assert(json_object_is_type(ok, json_type_boolean) && json_object_get_boolean(ok) == success);
    assert(!json_object_object_get_ex(response, success ? "error" : "data", NULL));
    return response;
}

static void check_error(const char *request, const char *id, const char *code) {
    struct json_object *response = check_envelope(request, id, false);
    struct json_object *error = json_object_object_get(response, "error");
    assert(strcmp(get_string(error, "code"), code) == 0);
    assert(get_string(error, "message")[0] != '\0');
    json_object_put(response);
}

int main(void) {
    struct json_object *response = check_envelope(PING_REQUEST, "café ☕", true);
    struct json_object *data = json_object_object_get(response, "data");
    assert(strcmp(get_string(data, "server_time"), "2024-02-29T00:00:00Z") == 0);
    json_object_put(response);

    clock_fails = true;
    check_error(PING_REQUEST, "café ☕", "INTERNAL_ERROR");
    clock_fails = false;

    const struct {
        const char *request;
        const char *error;
    } cases[] = {
        {"{\"request_id\":\"r2\"}", "INVALID_REQUEST"},
        {"{\"v\":1.0,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"PING\",\"payload\":{}}",
         "INVALID_REQUEST"},
        {"{\"v\":1,\"type\":\"event\",\"request_id\":\"r2\",\"command\":\"PING\",\"payload\":{}}",
         "INVALID_REQUEST"},
        {"{\"v\":1,\"type\":\"request\",\"request_id\":\"r2\",\"command\":7,\"payload\":{}}",
         "INVALID_REQUEST"},
        {"{\"v\":1,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"\",\"payload\":{}}",
         "INVALID_REQUEST"},
        {"{\"v\":1,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"PING\",\"payload\":[]}",
         "INVALID_REQUEST"},
        {"{\"v\":4294967297,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"PING\",\"payload\":{}}",
         "UNSUPPORTED_VERSION"},
        {"{\"v\":1,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"UNKNOWN\",\"payload\":{}}",
         "UNKNOWN_COMMAND"},
        {"{\"v\":1,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"PING\\u0000X\",\"payload\":{}}",
         "UNKNOWN_COMMAND"},
        {"{\"v\":1,\"type\":\"request\",\"request_id\":\"r2\",\"command\":\"PING\",\"payload\":{\"x\":1}}",
         "VALIDATION_ERROR"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        check_error(cases[i].request, "r2", cases[i].error);
    }

    const char *no_response[] = {"{}", "{\"request_id\":5}", "{\"request_id\":\"\"}", "{\"v\":"};
    for (size_t i = 0; i < sizeof(no_response) / sizeof(no_response[0]); ++i) {
        assert(local_response(no_response[i], strlen(no_response[i])) == NULL);
    }
    assert(local_response("", 0) == NULL);
    assert(local_response("", FRAME_MAX_SIZE + 1) == NULL);
    return 0;
}
