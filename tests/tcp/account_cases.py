"""AUTH-01 on real loopback TCP and temporary SQLite databases."""

import hashlib
import json
import socket
import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from socket_demo import assert_ping, assert_server_time, encode, ping_request, receive, running_server


PASSWORD = "mật-khẩu-lab"


def connect(port):
    return socket.create_connection(("127.0.0.1", port), timeout=6)


def wire(request_id, command, payload):
    return encode(ping_request(request_id, command=command, payload=payload))


def registration(request_id, username, password=PASSWORD):
    return wire(request_id, "AUTH.REGISTER", {"username": username, "password": password})


def reply(sock, request_id):
    raw = receive(sock)
    assert PASSWORD.encode() not in raw
    response = json.loads(raw)
    assert response["v"] == 1 and response["type"] == "response"
    assert response["request_id"] == request_id
    return response


def check_error(response, code):
    assert response["ok"] is False and "data" not in response
    assert response["error"]["code"] == code


def check_profile(response, username):
    assert response["ok"] is True and "error" not in response
    user = response["data"]
    assert user.keys() == {"user_id", "username", "created_at"}
    assert type(user["user_id"]) is int and user["user_id"] > 0
    assert user["username"] == username
    assert_server_time(user["created_at"])
    return user


def validation(sock):
    for index, payload in enumerate((
        {}, {"username": "alice"}, {"username": 1, "password": PASSWORD},
        {"username": "alice", "password": 1}, {"username": "alice", "password": PASSWORD, "extra": True},
        {"username": "ab", "password": PASSWORD}, {"username": "a" * 33, "password": PASSWORD},
        {"username": "Alice", "password": PASSWORD}, {"username": "álîce", "password": PASSWORD},
        {"username": "ali\0ce", "password": PASSWORD}, {"username": "alice", "password": "1234567"},
        {"username": "alice", "password": "é" * 64 + "a"},
    )):
        key = f"invalid-{index}"
        sock.sendall(wire(key, "AUTH.REGISTER", payload))
        check_error(reply(sock, key), "VALIDATION_ERROR")


def account_cases(server_path, db_path):
    with running_server(server_path, db_path=db_path, forbidden_output=(PASSWORD,)) as (port, _):
        with connect(port) as alice, connect(port) as other:
            alice.sendall(wire("before", "ACCOUNT.ME", {}))
            check_error(reply(alice, "before"), "AUTH_REQUIRED")
            validation(alice)
            alice.sendall(registration("race-1", "alice"))
            other.sendall(registration("race-2", "alice"))
            race = [reply(alice, "race-1"), reply(other, "race-2")]
            winner = next(response for response in race if response["ok"] is True)
            loser = next(response for response in race if response["ok"] is False)
            profile = check_profile(winner, "alice")
            check_error(loser, "USER_EXISTS")

            alice.sendall(registration("new", "bob"))
            bob = check_profile(reply(alice, "new"), "bob")
            assert bob["user_id"] != profile["user_id"]
            alice.sendall(wire("after", "ACCOUNT.ME", {}) + wire("after-ping", "PING", {}))
            check_error(reply(alice, "after"), "AUTH_REQUIRED")
            assert_ping(alice, "after-ping")
            alice.sendall(wire("foreign", "ACCOUNT.ME", {"user_id": profile["user_id"]}))
            check_error(reply(alice, "foreign"), "VALIDATION_ERROR")

            for key, name, password in (
                ("min", "a_1", "é" * 4), ("max", "b" * 32, "é" * 64),
            ):
                other.sendall(registration(key, name, password))
                check_profile(reply(other, key), name)

        # Một request hợp lệ về framing có thể có ID quá dài cho phản hồi đăng ký.
        key = "x" * (65536 + 4 - len(registration("", "oversized", "demo-pass")))
        large = registration(key, "oversized", "demo-pass")
        assert len(large) == 65536 + 4
        with connect(port) as peer:
            peer.sendall(large)
            peer.shutdown(socket.SHUT_WR)
            assert peer.recv(1) == b""

        with closing(sqlite3.connect(db_path)) as db:
            accounts = db.execute(
                "SELECT username,password_salt,password_hash,kdf_algo,kdf_iterations FROM users"
            ).fetchall()
            assert len(accounts) == 4
            selected = [row for row in accounts if row[0] in {"alice", "bob"}]
            for _, salt, digest, algorithm, iterations in selected:
                assert len(salt) == 16 and len(digest) == 32
                assert algorithm == "PBKDF2-HMAC-SHA256" and iterations == 600000
                assert hashlib.pbkdf2_hmac("sha256", PASSWORD.encode(), salt, iterations) == digest
            assert selected[0][1] != selected[1][1] and selected[0][2] != selected[1][2]
            assert db.execute("SELECT count(*) FROM sessions").fetchone() == (0,)

            audits = db.execute(
                "SELECT created_at,user_id,request_id,connection_id,action,result_code FROM activity_log"
            ).fetchall()
            by_id = {row[2]: row for row in audits}
            assert by_id[winner["request_id"]][1] == profile["user_id"]
            assert by_id[winner["request_id"]][-2:] == ("AUTH.REGISTER", "OK")
            assert by_id[loser["request_id"]][1] is None
            assert by_id[loser["request_id"]][-1] == "USER_EXISTS"
            assert by_id["after"][-2:] == ("ACCOUNT.ME", "AUTH_REQUIRED")
            assert "after-ping" not in by_id
            for utc, _, _, connection_id, _, _ in audits:
                assert_server_time(utc)
                assert connection_id > 0
            audit_text = repr(audits)
            assert PASSWORD not in audit_text
            assert all(salt.hex() not in audit_text and digest.hex() not in audit_text
                       for _, salt, digest, _, _ in selected)

    with running_server(server_path, db_path=db_path) as (port, _):
        with connect(port) as sock:
            sock.sendall(registration("restart", "alice"))
            check_error(reply(sock, "restart"), "USER_EXISTS")


def audit_failure_cases(server_path, db_path):
    with running_server(server_path, error="Account audit write failed", db_path=db_path,
                        forbidden_output=(PASSWORD, "private-trigger-data")) as (port, _):
        with closing(sqlite3.connect(db_path)) as db, connect(port) as sock:
            db.execute("""CREATE TRIGGER reject_audit BEFORE INSERT ON activity_log
                          WHEN NEW.result_code='OK' BEGIN
                              SELECT RAISE(ABORT,'private-trigger-data');
                          END;""")
            sock.sendall(registration("rollback", "rollback_user"))
            check_error(reply(sock, "rollback"), "INTERNAL_ERROR")
            assert db.execute("SELECT count(*) FROM users").fetchone() == (0,)
            assert db.execute("SELECT count(*) FROM activity_log").fetchone() == (0,)

            db.execute("DROP TRIGGER reject_audit")
            db.execute("BEGIN IMMEDIATE")
            sock.sendall(registration("busy", "rollback_user"))
            check_error(reply(sock, "busy"), "DB_BUSY")
            db.rollback()
            assert db.execute("SELECT count(*) FROM users").fetchone() == (0,)

            sock.sendall(registration("retry", "rollback_user"))
            check_profile(reply(sock, "retry"), "rollback_user")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-auth-") as temp_dir:
        account_cases(sys.argv[1], Path(temp_dir) / "accounts.db")
        audit_failure_cases(sys.argv[1], Path(temp_dir) / "audit.db")
