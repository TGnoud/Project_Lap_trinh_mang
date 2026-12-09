"""AUTH-02 over loopback TCP with temporary SQLite databases."""

import hashlib
import re
import socket
import sqlite3
import sys
import tempfile
import time
from contextlib import ExitStack, closing
from datetime import datetime, timedelta
from pathlib import Path

from account_cases import PASSWORD, check_error, check_profile, registration, reply, wire
from socket_demo import assert_ping, running_server


ABSENT_TOKEN = "ad" * 32
UTC = "%Y-%m-%dT%H:%M:%SZ"


def connect(port, *, ip="127.0.0.1", timeout=8):
    return socket.create_connection(("127.0.0.1", port), timeout, (ip, 0))


def call(sock, request_id, command, payload):
    sock.sendall(wire(request_id, command, payload))
    return reply(sock, request_id)


def login_wire(request_id, username="alice", password=PASSWORD):
    return wire(request_id, "AUTH.LOGIN", {"username": username, "password": password})


def login(sock, request_id, username="alice", password=PASSWORD):
    sock.sendall(login_wire(request_id, username, password))
    return reply(sock, request_id)


def data(response):
    assert response["ok"] is True and "error" not in response
    return response["data"]


def create_user(port):
    with connect(port) as sock:
        sock.sendall(registration("register", "alice"))
        return check_profile(reply(sock, "register"), "alice")["user_id"]


def check_login(response, user_id):
    session = data(response)
    assert session.keys() == {"user_id", "token", "expires_at"}
    assert session["user_id"] == user_id
    assert re.fullmatch("[0-9a-f]{64}", session["token"])
    return session


def resume(sock, request_id, token):
    return call(sock, request_id, "AUTH.RESUME", {"token": token})


def token_hash(token):
    return hashlib.sha256(bytes.fromhex(token)).digest()


def lifecycle(server_path, db_path):
    secrets = [PASSWORD]
    with running_server(server_path, db_path=db_path, forbidden_output=secrets) as (port, _):
        user_id = create_user(port)
        with connect(port) as first, connect(port) as independent, connect(port) as sibling:
            check_error(call(sibling, "anon-logout", "AUTH.LOGOUT", {}), "AUTH_REQUIRED")
            first.sendall(login_wire("first") + wire("pipelined-me", "ACCOUNT.ME", {}))
            old = check_login(reply(first, "first"), user_id)
            assert check_profile(reply(first, "pipelined-me"), "alice")["user_id"] == user_id
            current = check_login(login(independent, "second"), user_id)
            assert old["token"] != current["token"]
            secrets.extend([old["token"], current["token"]])

            attached = data(resume(sibling, "shared", old["token"].upper()))
            assert attached == {"user_id": user_id, "expires_at": old["expires_at"]}
            check_error(login(first, "already-logged-in"), "INVALID_STATE")
            check_error(resume(sibling, "already-attached", current["token"]), "INVALID_STATE")
            check_error(call(first, "logout-extra", "AUTH.LOGOUT", {"user_id": user_id}), "VALIDATION_ERROR")

            # RESUME và LOGOUT cùng vào một worker. Cả hai thứ tự đều có kết quả xác định.
            with connect(port) as racing:
                racing.sendall(wire("racing", "AUTH.RESUME", {"token": old["token"]}))
                assert data(call(first, "logout-first", "AUTH.LOGOUT", {})) == {}
                assert first.recv(1) == b"" and sibling.recv(1) == b""
                try:
                    waiting = racing.recv(1, socket.MSG_PEEK)
                except ConnectionResetError:
                    waiting = b""
                if waiting:
                    response = reply(racing, "racing")
                    if response["ok"]:
                        assert data(response)["user_id"] == user_id
                        assert racing.recv(1) == b""
                    else:
                        check_error(response, "SESSION_REVOKED")

            with connect(port) as peer:
                check_error(resume(peer, "revoked", old["token"]), "SESSION_REVOKED")
                check_error(resume(peer, "unknown", ABSENT_TOKEN), "INVALID_CREDENTIALS")
            assert check_profile(call(independent, "independent", "ACCOUNT.ME", {}), "alice")["user_id"] == user_id

        with closing(sqlite3.connect(db_path)) as db:
            sessions = db.execute("SELECT token_hash,created_at,expires_at,revoked_at FROM sessions").fetchall()
            assert len(sessions) == 2
            for digest, created, expires, revoked in sessions:
                assert datetime.strptime(expires, UTC) - datetime.strptime(created, UTC) == timedelta(hours=24)
                assert digest in {token_hash(old["token"]), token_hash(current["token"])}
                assert (revoked is not None) == (digest == token_hash(old["token"]))
            audit = db.execute("SELECT request_id,action,result_code,user_id FROM activity_log").fetchall()
            assert ("first", "AUTH.LOGIN", "OK", user_id) in audit
            assert ("shared", "AUTH.RESUME", "OK", user_id) in audit
            assert ("logout-first", "AUTH.LOGOUT", "OK", user_id) in audit
            assert ("revoked", "AUTH.RESUME", "SESSION_REVOKED", user_id) in audit
            assert all(secret not in repr(audit) for secret in secrets)
            assert all(token_hash(token).hex() not in repr(audit) for token in secrets[1:])

    with running_server(server_path, db_path=db_path, forbidden_output=secrets) as (port, _):
        with connect(port) as peer, connect(port) as fresh:
            check_error(resume(fresh, "revoked-after-restart", old["token"]), "SESSION_REVOKED")
            assert data(resume(peer, "restart", current["token"]))["expires_at"] == current["expires_at"]
            assert check_profile(call(peer, "restart-me", "ACCOUNT.ME", {}), "alice")["user_id"] == user_id
            with closing(sqlite3.connect(db_path)) as db:
                db.execute("UPDATE sessions SET expires_at='2000-01-01T00:00:00Z' WHERE token_hash=?",
                           (token_hash(current["token"]),))
                db.commit()
            check_error(call(peer, "expired-me", "ACCOUNT.ME", {}), "SESSION_EXPIRED")
            check_error(call(peer, "expired-logout", "AUTH.LOGOUT", {}), "SESSION_EXPIRED")
            check_error(resume(fresh, "expired", current["token"]), "SESSION_EXPIRED")
            peer.sendall(wire("expired-ping", "PING", {}))
            assert_ping(peer, "expired-ping")


def rate_cases(server_path, db_path):
    with running_server(server_path, db_path=db_path, forbidden_output=(PASSWORD,)) as (port, _):
        create_user(port)
        with connect(port) as user, connect(port, ip="127.0.0.2") as another_ip:
            check_error(call(user, "login-shape", "AUTH.LOGIN", {}), "VALIDATION_ERROR")
            check_error(login(user, "login-name", "Alice"), "VALIDATION_ERROR")
            for value in ("invalid", "g" * 64, 22):
                check_error(resume(user, "invalid-token", value), "VALIDATION_ERROR")
            for attempt in range(5):
                check_error(login(user, f"wrong-{attempt}", password="wrong-pass"), "INVALID_CREDENTIALS")
            check_error(login(another_ip, "blocked-user"), "RATE_LIMITED")
            check_error(login(user, "blocked-user-same-ip"), "RATE_LIMITED")
            check_error(login(user, "unknown-user", username="nobody"), "INVALID_CREDENTIALS")

        with connect(port, ip="127.0.0.3") as ip, connect(port, ip="127.0.0.4") as unblocked:
            for attempt in range(20):
                check_error(resume(ip, f"unknown-token-{attempt}", ABSENT_TOKEN), "INVALID_CREDENTIALS")
            check_error(resume(ip, "blocked-ip", ABSENT_TOKEN), "RATE_LIMITED")
            check_error(login(ip, "blocked-ip-login", username="nobody"), "RATE_LIMITED")
            check_error(resume(unblocked, "unblocked-ip", ABSENT_TOKEN), "INVALID_CREDENTIALS")


def audit_cases(server_path, db_path):
    with running_server(server_path, error="Account audit write failed", db_path=db_path,
                        forbidden_output=(PASSWORD, "private-audit-error")) as (port, _):
        user_id = create_user(port)
        with closing(sqlite3.connect(db_path)) as db, connect(port) as primary, connect(port) as spare:
            db.execute("""CREATE TRIGGER reject_session_audit BEFORE INSERT ON activity_log
                          WHEN NEW.action IN ('AUTH.LOGIN','AUTH.RESUME','AUTH.LOGOUT')
                           AND NEW.result_code='OK' BEGIN
                              SELECT RAISE(ABORT,'private-audit-error');
                          END""")
            check_error(login(primary, "audit-login"), "INTERNAL_ERROR")
            assert db.execute("SELECT count(*) FROM sessions").fetchone() == (0,)
            db.execute("DROP TRIGGER reject_session_audit")
            db.execute("BEGIN IMMEDIATE")
            check_error(login(primary, "busy-login"), "DB_BUSY")
            db.rollback()
            current = check_login(login(primary, "retry-login"), user_id)
            db.execute("""CREATE TRIGGER reject_revocation_audit BEFORE INSERT ON activity_log
                          WHEN NEW.action IN ('AUTH.RESUME','AUTH.LOGOUT') AND NEW.result_code='OK' BEGIN
                              SELECT RAISE(ABORT,'private-audit-error');
                          END""")
            check_error(call(primary, "audit-logout", "AUTH.LOGOUT", {}), "INTERNAL_ERROR")
            assert db.execute("SELECT revoked_at FROM sessions").fetchone() == (None,)
            check_error(resume(spare, "audit-resume", current["token"]), "INTERNAL_ERROR")
            check_error(call(spare, "resume-failed-me", "ACCOUNT.ME", {}), "AUTH_REQUIRED")
            assert check_profile(call(primary, "logout-failed-me", "ACCOUNT.ME", {}), "alice")["user_id"] == user_id
            db.execute("DROP TRIGGER reject_revocation_audit")
            assert data(call(primary, "retry-logout", "AUTH.LOGOUT", {})) == {}
            assert primary.recv(1) == b""


def burst(server_path, db_path):
    with running_server(server_path, db_path=db_path, forbidden_output=(PASSWORD,)) as (port, _):
        user_id = create_user(port)
        with ExitStack() as stack:
            peers = [stack.enter_context(connect(port, timeout=48)) for _ in range(100)]
            started = time.monotonic()
            for index, sock in enumerate(peers):
                sock.sendall(login_wire(f"valid-{index}"))
            with connect(port) as peer:
                peer.sendall(wire("burst-ping", "PING", {}))
                assert_ping(peer, "burst-ping")
            tokens = {check_login(reply(sock, f"valid-{index}"), user_id)["token"]
                      for index, sock in enumerate(peers)}
            assert len(tokens) == 100
            print(f"100 valid logins on one IPv4 in {time.monotonic() - started:.2f} s")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-session-") as temp_dir:
        root = Path(temp_dir)
        lifecycle(sys.argv[1], root / "lifecycle.db")
        rate_cases(sys.argv[1], root / "rate.db")
        audit_cases(sys.argv[1], root / "audit.db")
        burst(sys.argv[1], root / "burst.db")
