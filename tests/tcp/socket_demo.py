"""Run the executables against each other over loopback TCP."""

import json
import os
import select
import socket
import struct
import subprocess
import sys
import tempfile
from contextlib import contextmanager
from datetime import datetime, timezone


def encode(body):
    return struct.pack("!I", len(body)) + body


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        assert chunk, f"EOF after {len(data)} of {size} bytes"
        data.extend(chunk)
    return bytes(data)


def receive(sock):
    size, = struct.unpack("!I", read_exact(sock, 4))
    assert 0 < size <= 65536, size
    return read_exact(sock, size)


def ping_request(request_id, **overrides):
    request = {"v": 1, "type": "request", "request_id": request_id,
               "command": "PING", "payload": {}}
    request.update(overrides)
    return json.dumps(request, ensure_ascii=False, separators=(",", ":")).encode()


def assert_server_time(value):
    utc_format = "%Y-%m-%dT%H:%M:%SZ"
    utc = datetime.strptime(value, utc_format).replace(tzinfo=timezone.utc)
    assert utc.strftime(utc_format) == value
    assert abs((datetime.now(timezone.utc) - utc).total_seconds()) < 10, value


def assert_ping(sock, request_id):
    reply = json.loads(receive(sock))
    assert reply["v"] == 1 and reply["type"] == "response", reply
    assert reply["request_id"] == request_id and reply["ok"] is True, reply
    assert "error" not in reply, reply
    assert_server_time(reply["data"]["server_time"])


@contextmanager
def running_server(server_path, error=None, *, db_path=None, forbidden_output=()):
    with tempfile.TemporaryDirectory(prefix="places_demo_") as temp_dir:
        if db_path is None:
            db_path = os.path.join(temp_dir, "places.db")
        with subprocess.Popen(
            [server_path, "--port", "0", "--db", db_path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        ) as server:
            try:
                ready, _, _ = select.select([server.stdout], [], [], 5)
                assert ready, "server did not announce its port"
                line = server.stdout.readline().strip()
                prefix = "Listening on 127.0.0.1:"
                assert line.startswith(prefix), line
                port = int(line[len(prefix):])
                assert port > 0, line

                yield port, server
                server.terminate()
                output, errors = server.communicate(timeout=5)
                assert server.returncode == 0, errors
                assert all(secret not in line + output + errors for secret in forbidden_output)
                if error is not None:
                    assert error in errors, errors
                else:
                    assert not errors, errors
            finally:
                if server.poll() is None:
                    server.kill()


def run_demo(server_path, cli_path):
    with running_server(server_path) as (port, _):
        client = subprocess.run(
            [cli_path, "--port", str(port)], capture_output=True, text=True, timeout=8
        )
        assert client.returncode == 0, client.stderr
        assert not client.stderr, client.stderr
        connected, status = client.stdout.splitlines()
        assert connected == f"Connected to 127.0.0.1:{port}", connected
        assert status.startswith("PING OK "), status
        assert_server_time(status.removeprefix("PING OK "))

    with tempfile.TemporaryDirectory(prefix="places_demo_") as temp_dir:
        db_path = os.path.join(temp_dir, "places.db")
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as bound_socket:
            bound_socket.bind(("127.0.0.1", 0))
            port = bound_socket.getsockname()[1]
            for executable, syscall in ((server_path, "bind"), (cli_path, "connect")):
                command = [executable, "--port", str(port)]
                if executable == server_path:
                    command.extend(["--db", db_path])
                failed = subprocess.run(
                    command, capture_output=True, text=True, timeout=5
                )
                assert failed.returncode == 1, failed
                assert failed.stderr.startswith(f"{syscall}:"), failed.stderr


if __name__ == "__main__":
    run_demo(*sys.argv[1:])
