#define _GNU_SOURCE

#include "client/cache.h"
#include "client/protocol.h"
#include "client/session.h"
#include "transport/frame_io.h"
#include "transport/tcp.h"

#include <fcntl.h>
#include <json-c/json.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#undef NDEBUG
#include <assert.h>

int __real_RAND_bytes(unsigned char *buf, int num);
static bool fail_rand = false;

int __wrap_RAND_bytes(unsigned char *buf, int num) {
    if (fail_rand) {
        return 0;
    }
    return __real_RAND_bytes(buf, num);
}

static void write_all(int fd, const char *text) {
    const size_t len = strlen(text);
    assert(write(fd, text, len) == (ssize_t)len);
}

static void expect_client_frame(ClientSession *session, int peer_fd, FrameInput *in,
                                struct json_object **out_obj) {
    struct pollfd pfd = {.fd = peer_fd, .events = POLLIN};
    for (int i = 0; i < 100; ++i) {
        assert(client_session_step(session, monotonic_ms(), 10) == 0);
        if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN)) {
            assert(receive_frame(peer_fd, in) == 1);
            *out_obj = json_tokener_parse(in->reader.body);
            assert(*out_obj != NULL);
            return;
        }
    }
    assert(!"Timed out waiting for client frame");
}

static void pump_steps(ClientSession *session, int steps, int64_t now) {
    for (int i = 0; i < steps; ++i) {
        assert(client_session_step(session, now, 10) == 0);
    }
}

static void test_cache_user_isolation_shared_and_dedup(void) {
    ClientCache cache;
    client_cache_init(&cache);
    client_cache_bind_user(&cache, 1, "alice");
    assert(cache.user_id == 1 && strcmp(cache.username, "alice") == 0);

    // Chèn 18 địa điểm theo thứ tự đảo để ép realloc và kiểm tra thứ tự UUID tăng dần.
    for (int i = 18; i >= 1; --i) {
        ClientPlace p = {
            .name = "Quán A", .address = "Hà Nội", .category = "FOOD", .note = "ok",
            .source_type = "OWN", .version = 1,
            .created_at = "2026-12-07T00:00:00Z", .updated_at = "2026-12-07T00:00:00Z",
        };
        assert(snprintf(p.id, sizeof(p.id), "a0000000-0000-4000-8000-%012d", i) == CLIENT_UUID_SIZE);
        if (i == 5) {
            strcpy(p.category, "COFFEE");
            strcpy(p.source_type, "SHARED");
            strcpy(p.shared_by, "bob");
            p.source_share_id = 77;
        }
        assert(client_cache_upsert(&cache, &p));
    }
    assert(cache.count == 18);
    assert(strcmp(cache.items[0].id, "a0000000-0000-4000-8000-000000000001") == 0);
    assert(strcmp(cache.items[17].id, "a0000000-0000-4000-8000-000000000018") == 0);

    // Ghi đè cùng ID phải giữ nguyên số lượng.
    ClientPlace upd = cache.items[4];
    upd.version = 2;
    strcpy(upd.note, "updated");
    assert(client_cache_upsert(&cache, &upd) && cache.count == 18);
    assert(client_cache_find(&cache, upd.id)->version == 2);
    assert(client_cache_find(&cache, "a0000000-0000-4000-8000-999999999999") == NULL);

    // Xóa đầu, cuối và ID không tồn tại.
    assert(client_cache_remove(&cache, "a0000000-0000-4000-8000-000000000001"));
    assert(client_cache_remove(&cache, "a0000000-0000-4000-8000-000000000018"));
    assert(!client_cache_remove(&cache, "a0000000-0000-4000-8000-000000000099"));
    assert(cache.count == 16);

    char *buf = NULL;
    size_t buf_len = 0;
    FILE *mem = open_memstream(&buf, &buf_len);
    assert(mem != NULL);
    cache.stale = true;
    cache.sync_cursor = 12;
    assert(client_cache_print_list(&cache, "COFFEE", "SHARED", mem) == 1);
    assert(client_cache_print_list(&cache, "FOOD", "OWN", mem) == 15);
    assert(fclose(mem) == 0);
    assert(strstr(buf, "[OFFLINE/STALE]") != NULL);
    assert(strstr(buf, "[STALE] PLACE a0000000-0000-4000-8000-000000000005 v2 [COFFEE] [SHARED by bob]") != NULL);
    free(buf);

    // Dedup event_id (ép realloc mảng seen_events).
    for (int64_t id = 1; id <= 20; ++id) {
        assert(client_cache_mark_event_seen(&cache, id) == CLIENT_EVENT_NEW);
        assert(client_cache_mark_event_seen(&cache, id) == CLIENT_EVENT_DUPLICATE);
    }

    // Bind sang user khác phải xóa sạch cache và event dedup của user cũ.
    client_cache_bind_user(&cache, 2, "bob");
    assert(cache.user_id == 2 && cache.count == 0 && cache.seen_count == 0 && cache.sync_cursor == 0);
    assert(client_cache_mark_event_seen(&cache, 1) == CLIENT_EVENT_NEW);
    client_cache_clear(&cache);
}

static void test_protocol_uuid_and_demux(void) {
    char uuid[CLIENT_UUID_SIZE + 1];
    assert(client_generate_uuid(uuid));
    assert(strlen(uuid) == CLIENT_UUID_SIZE && uuid[14] == '4');
    char norm[CLIENT_UUID_SIZE + 1];
    assert(client_normalize_uuid("A0000000-0000-4000-8000-00000000000A", norm));
    assert(strcmp(norm, "a0000000-0000-4000-8000-00000000000a") == 0);
    assert(!client_normalize_uuid(NULL, norm));
    assert(!client_normalize_uuid("short", norm));
    assert(!client_normalize_uuid("a0000000_0000-4000-8000-00000000000a", norm));
    assert(!client_normalize_uuid("z0000000-0000-4000-8000-00000000000a", norm));

    fail_rand = true;
    assert(!client_generate_uuid(uuid));
    fail_rand = false;

    char *wire = NULL;
    size_t wire_len = 0;
    assert(client_build_request("c1", "PING", json_object_new_object(), &wire, &wire_len));
    assert(strstr(wire, "\"command\":\"PING\"") != NULL && wire_len > 0);
    free(wire);
    assert(!client_build_request("c1", "PING", NULL, &wire, &wire_len));

    // Kiểm tra reader/demux theo type.
    ClientFrame frame;
    const char *ok_resp = "{\"v\":1,\"type\":\"response\",\"request_id\":\"c1\",\"ok\":true,\"data\":{\"server_time\":\"2026-12-07T00:00:00Z\"}}";
    assert(client_parse_frame(ok_resp, strlen(ok_resp), &frame));
    assert(frame.kind == CLIENT_FRAME_RESPONSE && frame.ok && strcmp(frame.request_id, "c1") == 0);
    client_frame_release(&frame);

    const char *conflict_resp = "{\"v\":1,\"type\":\"response\",\"request_id\":\"c2\",\"ok\":false,\"error\":{\"code\":\"CONFLICT\",\"message\":\"stale\",\"current_version\":4}}";
    assert(client_parse_frame(conflict_resp, strlen(conflict_resp), &frame));
    assert(frame.kind == CLIENT_FRAME_RESPONSE && !frame.ok &&
           strcmp(frame.error_code, "CONFLICT") == 0 && frame.current_version == 4);
    client_frame_release(&frame);

    const char *evt = "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":42,\"data\":{\"share_id\":42}}";
    assert(client_parse_frame(evt, strlen(evt), &frame));
    assert(frame.kind == CLIENT_FRAME_EVENT && frame.event_id == 42 &&
           strcmp(frame.event_name, "TAGGED_PLACE") == 0);
    client_frame_release(&frame);

    const char *bad_frames[] = {
        "", "{bad", "[]", "{\"v\":2,\"type\":\"response\"}",
        "{\"v\":1,\"type\":\"unknown\"}",
        "{\"v\":1,\"type\":\"response\",\"request_id\":\"\",\"ok\":true,\"data\":{}}",
        "{\"v\":1,\"type\":\"response\",\"request_id\":\"c1\",\"ok\":true,\"data\":[]}",
        "{\"v\":1,\"type\":\"response\",\"request_id\":\"c1\",\"ok\":false,\"error\":{}}",
        "{\"v\":1,\"type\":\"event\",\"event\":\"X\",\"event_id\":0,\"data\":{}}",
    };
    for (size_t i = 0; i < sizeof(bad_frames) / sizeof(bad_frames[0]); ++i) {
        assert(!client_parse_frame(bad_frames[i], strlen(bad_frames[i]), &frame));
    }

    // Parse place JSON (OWN, SHARED và lỗi).
    ClientPlace place;
    struct json_object *pobj = json_tokener_parse(
        "{\"id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"Cafe\",\"address\":\"HN\","
        "\"category\":\"COFFEE\",\"note\":\"\",\"version\":1,\"source_type\":\"SHARED\","
        "\"shared_by\":\"bob\",\"source_share_id\":9,\"created_at\":\"t\",\"updated_at\":\"t\"}");
    assert(client_parse_place_json(pobj, &place));
    assert(strcmp(place.shared_by, "bob") == 0 && place.source_share_id == 9);
    json_object_put(pobj);

    pobj = json_tokener_parse("{\"id\":\"bad\"}");
    assert(!client_parse_place_json(pobj, &place));
    json_object_put(pobj);
    pobj = json_tokener_parse(
        "{\"id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"Cafe\",\"address\":\"HN\","
        "\"category\":\"COFFEE\",\"note\":\"\",\"version\":1,\"source_type\":\"SHARED\","
        "\"created_at\":\"t\",\"updated_at\":\"t\"}");
    assert(!client_parse_place_json(pobj, &place));
    json_object_put(pobj);
}

typedef struct {
    int next_fd;
} FakeConnectCtx;

static int fake_connect(const char *host, uint16_t port, void *context) {
    (void)host;
    (void)port;
    FakeConnectCtx *ctx = context;
    const int fd = ctx->next_fd;
    ctx->next_fd = -1;
    return fd;
}

static void send_json(int fd, const char *body) {
    assert(send_frame(fd, body, strlen(body)) == 0);
}

static void test_session_events_sync_conflict_offline_and_reconnect(void) {
    int sv[2];
    int stdin_pipe[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(pipe(stdin_pipe) == 0);

    char *out_buf = NULL;
    size_t out_len = 0;
    char *err_buf = NULL;
    size_t err_len = 0;
    FILE *out_fp = open_memstream(&out_buf, &out_len);
    FILE *err_fp = open_memstream(&err_buf, &err_len);
    assert(out_fp != NULL && err_fp != NULL);

    FakeConnectCtx conn_ctx = {.next_fd = -1};
    ClientSession session;
    client_session_init(&session, "127.0.0.1", 9000, stdin_pipe[0], out_fp, err_fp, 5000);
    session.connect_fn = fake_connect;
    session.connect_ctx = &conn_ctx;
    assert(!client_session_attach_fd(&session, -1));
    assert(client_session_attach_fd(&session, sv[0]));

    // 1. Khi đang chờ stdin vẫn nhận event ngay lập tức và dedup theo event_id.
    send_json(sv[1], "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":42,\"data\":{\"share_id\":42}}");
    send_json(sv[1], "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":42,\"data\":{\"share_id\":42}}");
    send_json(sv[1], "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":43,\"data\":{\"share_id\":43}}");
    pump_steps(&session, 4, monotonic_ms());
    fflush(out_fp);
    assert(strstr(out_buf, "EVENT TAGGED_PLACE id=42") != NULL);
    assert(strstr(strstr(out_buf, "id=42") + 5, "id=42") == NULL);
    assert(strstr(out_buf, "EVENT TAGGED_PLACE id=43") != NULL);

    // 2. Các lệnh cục bộ, cú pháp sai, và login -> SYNC.PULL 2 trang xen kẽ event.
    write_all(stdin_pipe[1],
              "# comment\nhelp\nstatus\nunknowncmd\nresume\nlist\nget bad\n"
              "create onlyone\nupdate bad 1 a=b\ndelete bad 1\nregister onlyone\n"
              "login alice secret123\n");

    FrameInput in = {0};
    struct json_object *req = NULL;
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "AUTH.LOGIN") == 0);
    char reply[1024];
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,"
             "\"data\":{\"user_id\":1,\"token\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
             "\"expires_at\":\"2099-01-01T00:00:00Z\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);

    // Sau login, CLI tự gửi SYNC.PULL trang 1 (has_more=true).
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "SYNC.PULL") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{"
             "\"changes\":[{\"seq\":1,\"place_id\":\"a0000000-0000-4000-8000-000000000001\","
             "\"version\":1,\"op\":\"CREATE\",\"created_at\":\"t1\",\"place\":{"
             "\"id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"Cafe 1\",\"address\":\"HN\","
             "\"category\":\"COFFEE\",\"note\":\"\",\"version\":1,\"source_type\":\"OWN\","
             "\"created_at\":\"t1\",\"updated_at\":\"t1\"}}],\"next_cursor\":1,\"has_more\":true}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    // Gửi xen event giữa trang 1 và trang 2.
    send_json(sv[1], "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":99,\"data\":{\"share_id\":99}}");

    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "SYNC.PULL") == 0);
    assert(json_object_get_int64(json_object_object_get(json_object_object_get(req, "payload"), "cursor")) == 1);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{"
             "\"changes\":[{\"seq\":2,\"place_id\":\"a0000000-0000-4000-8000-000000000002\","
             "\"version\":1,\"op\":\"DELETE\",\"created_at\":\"t2\",\"place\":null}],"
             "\"next_cursor\":2,\"has_more\":false}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    // Sau khi hoàn tất SYNC.PULL, CLI tự động gửi INBOX.ACK cho event_id=99 đã lưu trong RAM.
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "INBOX.ACK") == 0);
    assert(json_object_get_int64(json_object_object_get(json_object_object_get(req, "payload"), "event_id")) == 99);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{\"event_id\":99}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    pump_steps(&session, 4, monotonic_ms());
    fflush(out_fp);
    assert(strstr(out_buf, "EVENT TAGGED_PLACE id=99") != NULL);
    assert(strstr(out_buf, "ACK_OK event_id=99") != NULL);
    // ACK không tự tạo bản sao trong cache địa điểm.
    assert(session.cache.count == 1 && session.cache.sync_cursor == 2);
    assert(session.cache.event_count == 1 && session.cache.events[0].acked);
    int64_t next_ack = 0;
    assert(!client_cache_next_pending_ack(&session.cache, &next_ack));

    // Reconnect nhận lại event chưa ACK (id=100) chỉ hiển thị 1 lần nhưng vẫn tự ACK.
    send_json(sv[1], "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":100,"
                     "\"data\":{\"share_id\":100,\"shared_by\":\"bob\",\"place_name\":\"Quán X\"}}");
    send_json(sv[1], "{\"v\":1,\"type\":\"event\",\"event\":\"TAGGED_PLACE\",\"event_id\":100,"
                     "\"data\":{\"share_id\":100,\"shared_by\":\"bob\",\"place_name\":\"Quán X\"}}");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "INBOX.ACK") == 0);
    assert(json_object_get_int64(json_object_object_get(json_object_object_get(req, "payload"), "event_id")) == 100);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"NOT_FOUND\",\"message\":\"gone\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    pump_steps(&session, 3, monotonic_ms());
    assert(!client_cache_next_pending_ack(&session.cache, &next_ack));

    // 3. CONFLICT khi update -> CLI tự gửi PLACE.GET tải bản mới và không tự ghi đè.
    write_all(stdin_pipe[1],
              "update a0000000-0000-4000-8000-000000000001 1 name=Stale | note=X\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PLACE.UPDATE") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"CONFLICT\",\"message\":\"Place version conflict\",\"current_version\":2}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);

    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PLACE.GET") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{\"place\":{"
             "\"id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"Cafe v2\",\"address\":\"HN\","
             "\"category\":\"COFFEE\",\"note\":\"latest\",\"version\":2,\"source_type\":\"OWN\","
             "\"created_at\":\"t1\",\"updated_at\":\"t2\"}}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    pump_steps(&session, 3, monotonic_ms());
    assert(session.cache.items[0].version == 2);
    assert(strcmp(session.cache.items[0].name, "Cafe v2") == 0);

    // 4. CONFLICT khi delete rồi PLACE.GET trả NOT_FOUND -> xóa khỏi cache.
    write_all(stdin_pipe[1], "delete a0000000-0000-4000-8000-000000000001 1\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PLACE.DELETE") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"CONFLICT\",\"message\":\"conflict\",\"current_version\":3}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PLACE.GET") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"NOT_FOUND\",\"message\":\"gone\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    pump_steps(&session, 3, monotonic_ms());
    assert(session.cache.count == 0);

    // 5. Timeout cục bộ ở lệnh create -> báo LOCAL_TIMEOUT + UNKNOWN_OUTCOME + OFFLINE/STALE.
    write_all(stdin_pipe[1],
              "create --id a0000000-0000-4000-8000-000000000055 Quan Moi | 12 HN | FOOD | ngon\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PLACE.CREATE") == 0);
    json_object_put(req);
    assert(client_session_step(&session, session.pending_deadline_ms + 1, 0) == 0);
    assert(!session.online && session.cache.stale);
    fflush(err_fp);
    assert(strstr(err_buf, "LOCAL_TIMEOUT") != NULL);
    assert(strstr(err_buf, "UNKNOWN_OUTCOME") != NULL);

    // 6. Khi offline: đọc cache STALE được, ghi bị chặn, reconnect lỗi rồi reconnect thành công -> SESSION_EXPIRED.
    ClientPlace cached_sample = {
        .id = "a0000000-0000-4000-8000-000000000010", .name = "Cached", .address = "HN",
        .category = "FOOD", .note = "", .source_type = "OWN", .version = 1,
    };
    assert(client_cache_upsert(&session.cache, &cached_sample));
    write_all(stdin_pipe[1],
              "list OWN\n"
              "get a0000000-0000-4000-8000-000000000010\n"
              "get a0000000-0000-4000-8000-000000000099\n"
              "create X | Y | FOOD\n"
              "update a0000000-0000-4000-8000-000000000010 1 name=Z\n"
              "delete a0000000-0000-4000-8000-000000000010 1\n"
              "reconnect\n");
    pump_steps(&session, 10, monotonic_ms());
    fflush(out_fp);
    fflush(err_fp);
    assert(strstr(out_buf, "[STALE] PLACE a0000000-0000-4000-8000-000000000010") != NULL);
    assert(strstr(out_buf, "[OFFLINE/STALE] NOT_FOUND a0000000-0000-4000-8000-000000000099") != NULL);
    assert(strstr(err_buf, "OFFLINE: write command blocked (create)") != NULL);
    assert(strstr(err_buf, "LOCAL_IO_ERROR reconnect failed") != NULL);

    int sv2[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
    conn_ctx.next_fd = sv2[0];
    write_all(stdin_pipe[1], "reconnect\n");
    expect_client_frame(&session, sv2[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "AUTH.RESUME") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"SESSION_EXPIRED\",\"message\":\"expired\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv2[1], reply);
    pump_steps(&session, 3, monotonic_ms());
    assert(!session.authenticated && session.token[0] == '\0' && session.cache.count == 0);

    // 7. Các lệnh khác: ping, register, me, logout, quit và EOF stdin.
    write_all(stdin_pipe[1], "ping\n");
    expect_client_frame(&session, sv2[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PING") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,"
             "\"data\":{\"server_time\":\"2026-12-07T00:00:00Z\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv2[1], reply);
    pump_steps(&session, 2, monotonic_ms());

    write_all(stdin_pipe[1], "quit\n");
    pump_steps(&session, 3, monotonic_ms());
    assert(!session.running);

    // Không bao giờ rò token hoặc password ra stdout/stderr.
    fflush(out_fp);
    fflush(err_fp);
    assert(strstr(out_buf, "0123456789abcdef0123456789abcdef") == NULL);
    assert(strstr(err_buf, "0123456789abcdef0123456789abcdef") == NULL);
    assert(strstr(out_buf, "secret123") == NULL);
    assert(strstr(err_buf, "secret123") == NULL);

    frame_reset(&in.reader);
    client_session_destroy(&session);
    assert(close(sv[1]) == 0 && close(sv2[1]) == 0);
    assert(close(stdin_pipe[0]) == 0 && close(stdin_pipe[1]) == 0);
    assert(fclose(out_fp) == 0 && fclose(err_fp) == 0);
    free(out_buf);
    free(err_buf);
}

static void test_session_error_paths_and_edge_cases(void) {
    int sv[2];
    int stdin_pipe[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(pipe(stdin_pipe) == 0);

    char *out_buf = NULL;
    size_t out_len = 0;
    char *err_buf = NULL;
    size_t err_len = 0;
    FILE *out_fp = open_memstream(&out_buf, &out_len);
    FILE *err_fp = open_memstream(&err_buf, &err_len);
    assert(out_fp != NULL && err_fp != NULL);

    FakeConnectCtx conn_ctx = {.next_fd = -1};
    ClientSession session;
    client_session_init(&session, "127.0.0.1", 9000, stdin_pipe[0], out_fp, err_fp, 200);
    session.connect_fn = fake_connect;
    session.connect_ctx = &conn_ctx;

    // 1. Offline chưa đăng nhập: get báo lỗi, ping thử tự nối lại thất bại rồi thành công.
    write_all(stdin_pipe[1],
              "get a0000000-0000-4000-8000-000000000001\n"
              "ping\n");
    pump_steps(&session, 6, monotonic_ms());
    fflush(err_fp);
    assert(strstr(err_buf, "OFFLINE: not authenticated") != NULL);
    assert(strstr(err_buf, "LOCAL_IO_ERROR cannot connect") != NULL);

    conn_ctx.next_fd = sv[0];
    write_all(stdin_pipe[1],
              "create --id onlyid\n"
              "create --id bad-uuid A | B | FOOD\n"
              "update a0000000-0000-4000-8000-000000000001 1 noequals\n"
              "update a0000000-0000-4000-8000-000000000001 1 a=1 | b=2 | c=3 | d=4 | e=5\n"
              "register alice secret123\n");
    FrameInput in = {0};
    struct json_object *req = NULL;
    // Các lệnh create/update lỗi cú pháp khi offline bị chặn; đến register thì tự connect bằng sv[0].
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "AUTH.REGISTER") == 0);
    char reply[512];
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"USER_EXISTS\",\"message\":\"duplicate\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    // Gửi trước một response request_id lạ (phải bị bỏ qua) rồi mới gửi response khớp.
    send_json(sv[1], "{\"v\":1,\"type\":\"response\",\"request_id\":\"stale-id\",\"ok\":true,\"data\":{}}");
    send_json(sv[1], reply);
    pump_steps(&session, 4, monotonic_ms());
    fflush(out_fp);
    assert(strstr(out_buf, "SERVER_ERROR USER_EXISTS: duplicate") != NULL);

    // 2. Khi online: kiểm tra nhánh create lỗi cú pháp, UUID RNG lỗi, và update lỗi cú pháp.
    fail_rand = true;
    write_all(stdin_pipe[1],
              "create A | B | FOOD\n"
              "create --id onlyid\n"
              "create --id not-a-uuid A | B | FOOD\n"
              "update a0000000-0000-4000-8000-000000000001 1 missingequals\n"
              "update a0000000-0000-4000-8000-000000000001 1 a=1 | b=2 | c=3 | d=4 | e=5\n");
    pump_steps(&session, 8, monotonic_ms());
    fail_rand = false;
    fflush(err_fp);
    assert(strstr(err_buf, "LOCAL_ERROR UUID generation failed") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid UUID") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid patch field") != NULL);

    // 3. Kiểm tra resume trực tiếp, SYNC.PULL response hỏng, và framing error đóng kết nối.
    memcpy(session.token, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 65);
    write_all(stdin_pipe[1], "resume\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "AUTH.RESUME") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,"
             "\"data\":{\"user_id\":1,\"expires_at\":\"2099-01-01T00:00:00Z\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);

    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "SYNC.PULL") == 0);
    snprintf(reply, sizeof(reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{\"bad\":1}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], reply);
    pump_steps(&session, 4, monotonic_ms());
    fflush(err_fp);
    assert(strstr(err_buf, "LOCAL_ERROR invalid SYNC.PULL response") != NULL);

    // Gửi frame hợp lệ nhưng sai schema protocol (v=2) -> chuyển offline.
    send_json(sv[1], "{\"v\":2,\"type\":\"response\"}");
    pump_steps(&session, 3, monotonic_ms());
    assert(!session.online && session.cache.stale);

    // Kết nối lại rồi gửi 4 byte length = 0 để ép framing error.
    int sv2[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
    assert(client_session_attach_fd(&session, sv2[0]));
    const unsigned char zero_hdr[4] = {0, 0, 0, 0};
    assert(write(sv2[1], zero_hdr, sizeof(zero_hdr)) == 4);
    pump_steps(&session, 3, monotonic_ms());
    assert(!session.online);

    // Dòng cuối không có '\n' trước khi đóng stdin_pipe -> vẫn được xử lý và thoát sạch.
    write_all(stdin_pipe[1], "status");
    assert(close(stdin_pipe[1]) == 0);
    assert(client_session_run(&session) == 0);
    assert(!session.running && session.stdin_eof);

    frame_reset(&in.reader);
    client_session_destroy(&session);
    // Đảm bảo client_session_destroy() khôi phục cờ non-blocking ban đầu của stdin_fd.
    assert((fcntl(stdin_pipe[0], F_GETFL, 0) & O_NONBLOCK) == 0);
    assert(close(sv[1]) == 0 && close(sv2[1]) == 0);
    assert(close(stdin_pipe[0]) == 0);
    assert(fclose(out_fp) == 0 && fclose(err_fp) == 0);
    free(out_buf);
    free(err_buf);
}

static void test_overlong_stdin_and_auth_timeout(void) {
    int stdin_pipe[2];
    int sv[2];
    assert(pipe(stdin_pipe) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    char *out_buf = NULL, *err_buf = NULL;
    size_t out_len = 0, err_len = 0;
    FILE *out_fp = open_memstream(&out_buf, &out_len);
    FILE *err_fp = open_memstream(&err_buf, &err_len);
    assert(out_fp != NULL && err_fp != NULL);

    ClientSession session;
    client_session_init(&session, "127.0.0.1", 9000, stdin_pipe[0], out_fp, err_fp, 5000);
    assert(session.request_timeout_ms == CLIENT_REQUEST_TIMEOUT_MS);
    assert(session.auth_timeout_ms == CLIENT_AUTH_TIMEOUT_MS);
    assert(client_session_attach_fd(&session, sv[0]));

    // Ghi một dòng > 8191 byte không có '\n' rồi kết thúc bằng '\n' + lệnh status hợp lệ.
    char overlong[CLIENT_STDIN_BUFFER_SIZE + 128];
    memset(overlong, 'x', sizeof(overlong));
    overlong[sizeof(overlong) - 1] = '\n';
    assert(write(stdin_pipe[1], overlong, sizeof(overlong)) == (ssize_t)sizeof(overlong));
    write_all(stdin_pipe[1], "status\nlogin alice secret123\n");
    const int64_t t0 = monotonic_ms();
    pump_steps(&session, 6, t0);
    fflush(out_fp);
    fflush(err_fp);
    assert(strstr(err_buf, "LOCAL_ERROR input line too long") != NULL);
    assert(strstr(out_buf, "STATUS online=1") != NULL);
    // Lệnh login dùng ngân sách auth_timeout_ms (45000 ms), không phải request_timeout_ms (5000 ms).
    assert(session.pending_op == PENDING_LOGIN);
    assert(session.pending_deadline_ms >= t0 + CLIENT_AUTH_TIMEOUT_MS);

    // Response login thiếu trường bắt buộc phải báo lỗi LOCAL_ERROR thay vì im lặng.
    FrameInput in = {0};
    struct json_object *req = NULL;
    expect_client_frame(&session, sv[1], &in, &req);
    char bad_reply[256];
    snprintf(bad_reply, sizeof(bad_reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{\"user_id\":\"bad\"}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], bad_reply);
    pump_steps(&session, 4, monotonic_ms());
    fflush(err_fp);
    assert(strstr(err_buf, "LOCAL_ERROR invalid LOGIN response") != NULL);
    assert(!session.authenticated);

    // Kiểm tra thêm các nhánh response sai kiểu cho REGISTER, RESUME, ME, DELETE.
    write_all(stdin_pipe[1], "register bob secret123\n");
    expect_client_frame(&session, sv[1], &in, &req);
    snprintf(bad_reply, sizeof(bad_reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], bad_reply);
    pump_steps(&session, 3, monotonic_ms());

    memcpy(session.token, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 65);
    write_all(stdin_pipe[1], "resume\n");
    expect_client_frame(&session, sv[1], &in, &req);
    snprintf(bad_reply, sizeof(bad_reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], bad_reply);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "me\n");
    expect_client_frame(&session, sv[1], &in, &req);
    snprintf(bad_reply, sizeof(bad_reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], bad_reply);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "delete a0000000-0000-4000-8000-000000000001 1\n");
    expect_client_frame(&session, sv[1], &in, &req);
    snprintf(bad_reply, sizeof(bad_reply),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":{}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], bad_reply);
    pump_steps(&session, 3, monotonic_ms());
    fflush(err_fp);
    assert(strstr(err_buf, "LOCAL_ERROR invalid REGISTER response") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid RESUME response") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid ME response") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid DELETE response") != NULL);

    // Ghi thêm dòng quá dài kèm phần dư sau '\n' trong cùng 1 lần đọc khi đang stdin_discarding.
    char overlong2[CLIENT_STDIN_BUFFER_SIZE + 64];
    memset(overlong2, 'y', CLIENT_STDIN_BUFFER_SIZE + 40);
    overlong2[CLIENT_STDIN_BUFFER_SIZE + 40] = '\n';
    memcpy(overlong2 + CLIENT_STDIN_BUFFER_SIZE + 41, "status\n", 7);
    assert(write(stdin_pipe[1], overlong2, CLIENT_STDIN_BUFFER_SIZE + 48) ==
           (ssize_t)(CLIENT_STDIN_BUFFER_SIZE + 48));
    pump_steps(&session, 6, monotonic_ms());
    fflush(out_fp);
    assert(strstr(out_buf, "STATUS online=1") != NULL);

    frame_reset(&in.reader);
    client_session_destroy(&session);
    assert((fcntl(stdin_pipe[0], F_GETFL, 0) & O_NONBLOCK) == 0);
    assert(close(sv[1]) == 0 && close(stdin_pipe[0]) == 0 && close(stdin_pipe[1]) == 0);
    assert(fclose(out_fp) == 0 && fclose(err_fp) == 0);
    free(out_buf);
    free(err_buf);
}

static void send_ok_reply(int fd, struct json_object *req, const char *data_json) {
    char buf[2048];
    const int n = snprintf(buf, sizeof(buf),
                           "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":true,\"data\":%s}",
                           json_object_get_string(json_object_object_get(req, "request_id")),
                           data_json);
    assert(n > 0 && (size_t)n < sizeof(buf));
    send_json(fd, buf);
}

static void test_session_w3_commands(void) {
    int sv[2];
    int stdin_pipe[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(pipe(stdin_pipe) == 0);

    char *out_buf = NULL;
    size_t out_len = 0;
    char *err_buf = NULL;
    size_t err_len = 0;
    FILE *out_fp = open_memstream(&out_buf, &out_len);
    FILE *err_fp = open_memstream(&err_buf, &err_len);
    assert(out_fp != NULL && err_fp != NULL);

    ClientSession session;
    client_session_init(&session, "127.0.0.1", 9000, stdin_pipe[0], out_fp, err_fp, 5000);
    assert(client_session_attach_fd(&session, sv[0]));
    session.authenticated = true;
    client_cache_bind_user(&session.cache, 1, "alice");

    // 1. Các lỗi cú pháp cho đủ 9 lệnh W3.
    write_all(stdin_pipe[1],
              "friend-add\nfriend-add a b\n"
              "friend-requests\nfriend-requests BAD\nfriend-requests INCOMING 0\nfriend-requests INCOMING 1 0\n"
              "friend-respond 1\nfriend-respond 0 ACCEPT\nfriend-respond 1 MAYBE\n"
              "friend-remove\nfriend-remove 0\n"
              "friends 1 2 extra\nfriends 0\n"
              "tag bad 1 2\ntag a0000000-0000-4000-8000-000000000001 1\n"
              "tag a0000000-0000-4000-8000-000000000001 1 bad\n"
              "inbox unacked 1 2 extra\ninbox 0\n"
              "ack\nack 0\n"
              "save\nsave 0\n");
    pump_steps(&session, 30, monotonic_ms());
    fflush(err_fp);
    assert(strstr(err_buf, "USAGE: friend-add") != NULL);
    assert(strstr(err_buf, "USAGE: friend-requests") != NULL);
    assert(strstr(err_buf, "USAGE: friend-respond") != NULL);
    assert(strstr(err_buf, "USAGE: friend-remove") != NULL);
    assert(strstr(err_buf, "USAGE: friends") != NULL);
    assert(strstr(err_buf, "USAGE: tag") != NULL);
    assert(strstr(err_buf, "USAGE: inbox") != NULL);
    assert(strstr(err_buf, "USAGE: ack") != NULL);
    assert(strstr(err_buf, "USAGE: save") != NULL);

    FrameInput in = {0};
    struct json_object *req = NULL;

    // 2. friend-add (OK + invalid response)
    write_all(stdin_pipe[1], "friend-add bob\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "FRIEND.REQUEST") == 0);
    send_ok_reply(sv[1], req,
                  "{\"request\":{\"id\":5,\"sender_username\":\"alice\",\"recipient_username\":\"bob\","
                  "\"status\":\"PENDING\"}}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "friend-add carol\n");
    expect_client_frame(&session, sv[1], &in, &req);
    send_ok_reply(sv[1], req, "{}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 3. friend-requests (with after_id/limit + next_cursor numeric + invalid list response)
    write_all(stdin_pipe[1], "friend-requests INCOMING 1 10\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "FRIEND.REQUESTS") == 0);
    send_ok_reply(sv[1], req,
                  "{\"items\":[{\"id\":5,\"sender_id\":2,\"sender_username\":\"bob\","
                  "\"recipient_id\":1,\"recipient_username\":\"alice\",\"status\":\"PENDING\"},123],"
                  "\"next_cursor\":5}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 4. friend-respond
    write_all(stdin_pipe[1], "friend-respond 5 ACCEPT\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "FRIEND.RESPOND") == 0);
    send_ok_reply(sv[1], req,
                  "{\"request\":{\"id\":5,\"sender_username\":\"bob\",\"recipient_username\":\"alice\","
                  "\"status\":\"ACCEPTED\"}}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 5. friends (null cursor + bad response)
    write_all(stdin_pipe[1], "friends 1 5\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "FRIEND.LIST") == 0);
    send_ok_reply(sv[1], req,
                  "{\"items\":[{\"user_id\":2,\"username\":\"bob\",\"created_at\":\"2026-12-19T00:00:00Z\"}],"
                  "\"next_cursor\":null}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "friends\n");
    expect_client_frame(&session, sv[1], &in, &req);
    send_ok_reply(sv[1], req, "{}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 6. friend-remove (OK + bad response)
    write_all(stdin_pipe[1], "friend-remove 2\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "FRIEND.REMOVE") == 0);
    send_ok_reply(sv[1], req, "{\"friend_user_id\":2,\"removed\":true}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "friend-remove 3\n");
    expect_client_frame(&session, sv[1], &in, &req);
    send_ok_reply(sv[1], req, "{}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 7. tag (OK, bad response, and CONFLICT reload)
    write_all(stdin_pipe[1], "tag a0000000-0000-4000-8000-000000000001 1 2 3\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "SHARE.TAG") == 0);
    send_ok_reply(sv[1], req,
                  "{\"shares\":[{\"share_id\":11,\"event_id\":11,\"recipient_id\":2,\"source_version\":1}]}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "tag a0000000-0000-4000-8000-000000000001 1 2\n");
    expect_client_frame(&session, sv[1], &in, &req);
    send_ok_reply(sv[1], req, "{}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "tag a0000000-0000-4000-8000-000000000001 1 2\n");
    expect_client_frame(&session, sv[1], &in, &req);
    char conflict[512];
    snprintf(conflict, sizeof(conflict),
             "{\"v\":1,\"type\":\"response\",\"request_id\":\"%s\",\"ok\":false,"
             "\"error\":{\"code\":\"CONFLICT\",\"message\":\"stale\",\"current_version\":2}}",
             json_object_get_string(json_object_object_get(req, "request_id")));
    json_object_put(req);
    send_json(sv[1], conflict);
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "PLACE.GET") == 0);
    send_ok_reply(sv[1], req,
                  "{\"place\":{\"id\":\"a0000000-0000-4000-8000-000000000001\",\"name\":\"V2\","
                  "\"address\":\"HN\",\"category\":\"FOOD\",\"note\":\"\",\"version\":2,"
                  "\"source_type\":\"OWN\",\"created_at\":\"t1\",\"updated_at\":\"t2\"}}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 8. inbox (unacked + all), ack, save
    write_all(stdin_pipe[1], "inbox unacked 1 10\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "INBOX.LIST") == 0);
    send_ok_reply(sv[1], req,
                  "{\"items\":[{\"share_id\":11,\"event_id\":11,\"shared_by\":\"bob\",\"acked_at\":null,"
                  "\"snapshot\":{\"category\":\"COFFEE\",\"name\":\"Cafe\",\"address\":\"HN\",\"note\":\"hi\"}},"
                  "{\"share_id\":12,\"event_id\":12,\"shared_by\":\"bob\",\"acked_at\":\"2026-12-19T00:00:00Z\","
                  "\"snapshot\":{\"category\":\"FOOD\",\"name\":\"Pho\",\"address\":\"HN\",\"note\":\"\"}}],"
                  "\"next_cursor\":null}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "ack 11\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "INBOX.ACK") == 0);
    send_ok_reply(sv[1], req, "{\"event_id\":11}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    write_all(stdin_pipe[1], "save 11\n");
    expect_client_frame(&session, sv[1], &in, &req);
    assert(strcmp(json_object_get_string(json_object_object_get(req, "command")), "SHARE.SAVE") == 0);
    send_ok_reply(sv[1], req,
                  "{\"place\":{\"id\":\"b0000000-0000-4000-8000-000000000011\",\"name\":\"Cafe\","
                  "\"address\":\"HN\",\"category\":\"COFFEE\",\"note\":\"hi\",\"version\":1,"
                  "\"source_type\":\"SHARED\",\"shared_by\":\"bob\",\"source_share_id\":11,"
                  "\"created_at\":\"t1\",\"updated_at\":\"t1\"}}");
    json_object_put(req);
    pump_steps(&session, 3, monotonic_ms());

    // 9. Offline block cho toàn bộ lệnh W3.
    session.online = false;
    write_all(stdin_pipe[1],
              "friend-add bob\nfriend-requests INCOMING\nfriend-respond 1 ACCEPT\n"
              "friend-remove 2\nfriends\ntag a0000000-0000-4000-8000-000000000001 1 2\n"
              "inbox\nack 11\nsave 11\n");
    pump_steps(&session, 15, monotonic_ms());

    fflush(out_fp);
    fflush(err_fp);
    assert(strstr(out_buf, "FRIEND_REQUEST_OK id=5") != NULL);
    assert(strstr(out_buf, "FRIEND_REQ id=5 sender=2:bob") != NULL);
    assert(strstr(out_buf, "FRIEND_REQS_END count=2 next_cursor=5") != NULL);
    assert(strstr(out_buf, "FRIEND_RESPOND_OK id=5") != NULL);
    assert(strstr(out_buf, "FRIEND user_id=2 username=bob") != NULL);
    assert(strstr(out_buf, "FRIENDS_END count=1 next_cursor=null") != NULL);
    assert(strstr(out_buf, "FRIEND_REMOVE_OK friend_user_id=2") != NULL);
    assert(strstr(out_buf, "SHARE_TAGGED share_id=11 event_id=11 recipient_id=2") != NULL);
    assert(strstr(out_buf, "TAG_OK count=1") != NULL);
    assert(strstr(out_buf, "INBOX share_id=11 event_id=11 shared_by=bob acked=null") != NULL);
    assert(strstr(out_buf, "INBOX_END count=2 next_cursor=null") != NULL);
    assert(strstr(out_buf, "ACK_OK event_id=11") != NULL);
    assert(strstr(out_buf, "SAVE_OK PLACE b0000000-0000-4000-8000-000000000011 v1 [COFFEE] [SHARED by bob]") != NULL);
    assert(client_cache_find(&session.cache, "b0000000-0000-4000-8000-000000000011") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid FRIEND response") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid FRIEND.REMOVE response") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid list response") != NULL);
    assert(strstr(err_buf, "LOCAL_ERROR invalid SHARE.TAG response") != NULL);
    assert(strstr(err_buf, "OFFLINE: write command blocked (save)") != NULL);

    frame_reset(&in.reader);
    client_session_destroy(&session);
    assert(close(sv[1]) == 0 && close(stdin_pipe[0]) == 0 && close(stdin_pipe[1]) == 0);
    assert(fclose(out_fp) == 0 && fclose(err_fp) == 0);
    free(out_buf);
    free(err_buf);
}

int main(void) {
    test_cache_user_isolation_shared_and_dedup();
    test_protocol_uuid_and_demux();
    test_session_events_sync_conflict_offline_and_reconnect();
    test_session_error_paths_and_edge_cases();
    test_overlong_stdin_and_auth_timeout();
    test_session_w3_commands();
    return 0;
}
