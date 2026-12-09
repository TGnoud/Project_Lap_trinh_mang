"""TCP-01 and CT-01 exercise the C programs on loopback TCP."""

import socket
import struct
import sys

from socket_demo import assert_ping, encode, ping_request, read_exact, running_server


def tcp_cases(server_path):
    body = ping_request("café")
    wire = encode(body)
    with running_server(server_path) as (port, _):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
            utf8_split = wire.index("é".encode()) + 1
            for chunk in (wire[:1], wire[1:3], wire[3:utf8_split], wire[utf8_split:]):
                sock.sendall(chunk)
            assert_ping(sock, "café")

            second = ping_request("coalesced")
            largest = ping_request("max-frame").ljust(65536)
            sock.sendall(encode(second) + encode(largest))
            assert_ping(sock, "coalesced")
            assert_ping(sock, "max-frame")
            sock.shutdown(socket.SHUT_WR)
            assert sock.recv(1) == b""

    bad_cases = [
        (b"\0\0", "Incomplete frame at EOF"),
        (wire[:-1], "Incomplete frame at EOF"),
        (struct.pack("!I", 0), "Invalid frame"),
        (struct.pack("!I", 65537), "Invalid frame"),
        (encode(b'{"x":}'), "Invalid frame"),
        (encode(b'{"x":"\xc3("}'), "Invalid frame"),
    ]
    for invalid, error in bad_cases:
        with running_server(server_path, error) as (port, _):
            with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
                sock.sendall(invalid)
                sock.shutdown(socket.SHUT_WR)
                assert sock.recv(1) == b"", invalid


def contract_cases(server_path):
    golden = b'\x00\x00\x00\x07{"x":1}'
    assert encode(b'{"x":1}') == golden
    with running_server(server_path) as (port, _):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
            sock.sendall(golden)
            assert read_exact(sock, len(golden)) == golden


if __name__ == "__main__":
    if sys.argv[1] == "tcp":
        tcp_cases(*sys.argv[2:])
    elif sys.argv[1] == "contract":
        contract_cases(*sys.argv[2:])
    else:
        raise SystemExit(f"Unknown case {sys.argv[1]}")
