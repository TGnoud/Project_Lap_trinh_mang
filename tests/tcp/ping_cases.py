"""C01 and the D07/W1 entry-point checks over loopback TCP."""

import json
import socket
import sqlite3
import subprocess
import sys
import tempfile
from contextlib import ExitStack, closing
from pathlib import Path

from socket_demo import assert_ping, encode, ping_request, receive, running_server


def check_db(db_path):
    with closing(sqlite3.connect(db_path)) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (1,)
        assert db.execute("SELECT count(*) FROM activity_log").fetchone() == (0,)


def contract_cases(server_path, db_path):
    with running_server(server_path, db_path=db_path) as (port, _):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
            cases = [
                ({"type": "response"}, "INVALID_REQUEST"),
                ({"v": 2}, "UNSUPPORTED_VERSION"),
                ({"command": "UNKNOWN"}, "UNKNOWN_COMMAND"),
                ({"payload": {"unexpected": True}}, "VALIDATION_ERROR"),
            ]
            for index, (overrides, code) in enumerate(cases):
                request_id = f"lỗi-{index}"
                sock.sendall(encode(ping_request(request_id, **overrides)))
                reply = json.loads(receive(sock))
                assert reply["v"] == 1 and reply["type"] == "response", reply
                assert reply["request_id"] == request_id and reply["ok"] is False, reply
                assert reply["error"]["code"] == code and "data" not in reply, reply
            sock.sendall(encode(ping_request("after-errors")))
            assert_ping(sock, "after-errors")

        # Kích thước request vẫn hợp lệ, nhưng lỗi kèm ID không còn vừa frame.
        largest_id = "x" * (65536 - len(ping_request("", command="X")))
        too_large_to_reply = ping_request(largest_id, command="X")
        assert len(too_large_to_reply) == 65536
        for body in (b"{}", ping_request(""), ping_request(2), too_large_to_reply):
            with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
                sock.sendall(encode(body))
                sock.shutdown(socket.SHUT_WR)
                assert sock.recv(1) == b""

        # Giữ tất cả socket mở và gửi hết request trước khi đọc phản hồi.
        with ExitStack() as stack:
            sockets = [
                stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=5))
                for _ in range(20)
            ]
            for index, sock in enumerate(sockets):
                sock.sendall(encode(ping_request(f"client-{index}")))
            for index, sock in enumerate(sockets):
                assert_ping(sock, f"client-{index}")
        check_db(db_path)

    with running_server(server_path, db_path=db_path) as (port, _):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
            sock.sendall(encode(ping_request("after-restart")))
            assert_ping(sock, "after-restart")
        check_db(db_path)


def check_cli_error(cli_path, wire, expected, *, keep_open=False):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5)
        port = listener.getsockname()[1]
        with subprocess.Popen(
            [cli_path, "--port", str(port)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True,
        ) as client:
            try:
                sock, _ = listener.accept()
                with sock:
                    sock.settimeout(5)
                    assert json.loads(receive(sock)) == json.loads(ping_request("r1"))
                    if wire:
                        sock.sendall(wire)
                    if not keep_open:
                        sock.shutdown(socket.SHUT_WR)
                    output, errors = client.communicate(timeout=8)
                assert client.returncode == 1, (output, errors)
                assert "PING OK" not in output, output
                assert errors.strip() == expected, errors
            finally:
                if client.poll() is None:
                    client.kill()


def cli_cases(cli_path):
    response = {"v": 1, "type": "response", "request_id": "r1", "ok": True,
                "data": {"server_time": "2024-02-29T00:00:00Z"}}
    cases = [
        {"request_id": "other"},
        {"request_id": "r1\0extra"},
        {"v": "1"},
        {"v": 2},
        {"type": "event"},
        {"ok": 1},
        {"data": {}},
        {"data": {"server_time": "2024-02-30T00:00:00Z"}},
        {"data": {"server_time": "2024-02-29T00:00:00X"}},
        {"error": None},
    ]
    for overrides in cases:
        wire = encode(json.dumps(response | overrides).encode())
        check_cli_error(cli_path, wire, "Invalid PING response")

    error = {key: response[key] for key in ("v", "type", "request_id")}
    error.update(ok=False, error={"code": "INTERNAL_ERROR", "message": "clock unavailable"})
    check_cli_error(cli_path, encode(json.dumps(error).encode()), "PING failed (INTERNAL_ERROR)")
    error["error"]["code"] = "invalid\ncode"
    check_cli_error(cli_path, encode(json.dumps(error).encode()), "Invalid PING response")

    check_cli_error(cli_path, encode(b'{"v":}'), "Invalid PING response")
    check_cli_error(cli_path, b"", "Missing PING response")
    partial = encode(json.dumps(response).encode())[:7]
    check_cli_error(cli_path, partial, "Invalid PING response")
    check_cli_error(cli_path, partial, "PING timeout", keep_open=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places_ping_") as temp_dir:
        contract_cases(sys.argv[1], Path(temp_dir) / "places.db")
    cli_cases(sys.argv[2])
