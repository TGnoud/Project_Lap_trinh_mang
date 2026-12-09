"""FR-01 and ACL-01 assertions for FRIEND.REQUEST and FRIEND.REQUESTS over loopback TCP."""

import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from account_cases import check_error
from place_cases import UTC, request, user
from session_cases import check_login, connect, login, token_hash
from socket_demo import running_server


def send_request(sock, key, username):
    return request(sock, key, "FRIEND.REQUEST", {"username": username})


def list_requests(sock, key, direction, **filters):
    payload = {"direction": direction, **filters}
    return request(sock, key, "FRIEND.REQUESTS", payload)


def check_requests_flow(alice, bob, carol, dave, extra_users, anon, a, b, c, d, db):
    check_error(send_request(anon, "fr-anon", "alice"), "AUTH_REQUIRED")
    check_error(list_requests(anon, "frs-anon", "INCOMING"), "AUTH_REQUIRED")

    for idx, payload in enumerate((
        {},
        {"username": "ab"},
        {"username": "Bob"},
        {"username": "bob", "extra": 1},
    )):
        check_error(request(alice, f"fr-bad-{idx}", "FRIEND.REQUEST", payload), "VALIDATION_ERROR")

    for idx, payload in enumerate((
        {},
        {"direction": "ALL"},
        {"direction": "INCOMING", "after_id": 0},
        {"direction": "INCOMING", "limit": 0},
        {"direction": "INCOMING", "limit": 51},
        {"direction": "INCOMING", "user_id": 99},
    )):
        check_error(request(alice, f"frs-bad-{idx}", "FRIEND.REQUESTS", payload), "VALIDATION_ERROR")

    # Không tìm thấy người dùng và chặn tự mời bản thân.
    check_error(send_request(alice, "fr-missing", "ghost_user"), "NOT_FOUND")
    check_error(send_request(alice, "fr-self", "alice"), "VALIDATION_ERROR")

    # Gửi lời mời hợp lệ từ Alice tới Bob và kiểm tra cả hai chiều INCOMING/OUTGOING.
    created = send_request(alice, "fr-a-to-b", "bob")
    assert created["ok"] is True
    req_ab = created["data"]["request"]
    assert req_ab.keys() == {
        "id", "sender_id", "sender_username", "recipient_id", "recipient_username",
        "status", "created_at", "responded_at",
    }
    assert req_ab["sender_id"] == a["user_id"] and req_ab["sender_username"] == "alice"
    assert req_ab["recipient_id"] == b["user_id"] and req_ab["recipient_username"] == "bob"
    assert req_ab["status"] == "PENDING" and req_ab["responded_at"] is None

    # Chặn gửi trùng chiều và gửi chéo ngược chiều.
    check_error(send_request(alice, "fr-dup", "bob"), "REQUEST_PENDING")
    check_error(send_request(bob, "fr-cross", "alice"), "REQUEST_PENDING")

    alice_out = list_requests(alice, "frs-a-out", "OUTGOING")
    alice_in = list_requests(alice, "frs-a-in", "INCOMING")
    bob_in = list_requests(bob, "frs-b-in", "INCOMING")
    bob_out = list_requests(bob, "frs-b-out", "OUTGOING")
    assert alice_out["ok"] is True and alice_out["data"] == {"items": [req_ab], "next_cursor": None}
    assert alice_in["ok"] is True and alice_in["data"] == {"items": [], "next_cursor": None}
    assert bob_in["ok"] is True and bob_in["data"] == {"items": [req_ab], "next_cursor": None}
    assert bob_out["ok"] is True and bob_out["data"] == {"items": [], "next_cursor": None}

    # Khi đã là bạn (seed friendships), không được gửi lời mời mới.
    low, high = sorted((a["user_id"], c["user_id"]))
    db.execute("INSERT INTO friendships(user_low,user_high,created_at) VALUES(?,?,?)",
               (low, high, UTC))
    # Một lời mời REJECTED cũ phải bị ẩn khỏi INCOMING/OUTGOING và cho phép gửi lại PENDING mới.
    db.execute("""INSERT INTO friend_requests
                  (sender_id,recipient_id,user_low,user_high,status,created_at,responded_at)
                  VALUES(?,?,?,?,?,?,?)""",
               (c["user_id"], b["user_id"], min(c["user_id"], b["user_id"]),
                max(c["user_id"], b["user_id"]), "REJECTED", UTC, UTC))
    db.commit()

    check_error(send_request(alice, "fr-friends", "carol"), "ALREADY_FRIENDS")
    check_error(send_request(carol, "fr-friends-rev", "alice"), "ALREADY_FRIENDS")

    assert bob_in["data"] == list_requests(bob, "frs-b-skip-rej", "INCOMING")["data"]
    reinvited = send_request(carol, "fr-c-to-b", "bob")
    assert reinvited["ok"] is True
    req_cb = reinvited["data"]["request"]
    bob_in_two = list_requests(bob, "frs-b-two", "INCOMING")["data"]
    assert [item["id"] for item in bob_in_two["items"]] == [req_ab["id"], req_cb["id"]]
    assert bob_in_two["next_cursor"] is None

    # Kiểm phân trang after_id / limit qua 5 lời mời tới Dave.
    expected_ids = []
    for sock, name in [(alice, "alice"), (bob, "bob"), (carol, "carol"), *extra_users]:
        res = send_request(sock, f"fr-to-dave-{name}", "dave")
        assert res["ok"] is True
        expected_ids.append(res["data"]["request"]["id"])

    p1 = list_requests(dave, "dave-p1", "INCOMING", limit=2)["data"]
    assert [x["id"] for x in p1["items"]] == expected_ids[:2]
    assert p1["next_cursor"] == expected_ids[1]
    p2 = list_requests(dave, "dave-p2", "INCOMING", after_id=p1["next_cursor"], limit=2)["data"]
    assert [x["id"] for x in p2["items"]] == expected_ids[2:4]
    assert p2["next_cursor"] == expected_ids[3]
    p3 = list_requests(dave, "dave-p3", "INCOMING", after_id=p2["next_cursor"], limit=2)["data"]
    assert [x["id"] for x in p3["items"]] == expected_ids[4:]
    assert p3["next_cursor"] is None

    # Kiểm giới hạn frame 60 KiB với request_id quá dài.
    check_error(request(dave, "q" * 61350, "FRIEND.REQUESTS", {"direction": "INCOMING"}),
                "VALIDATION_ERROR")

    db.execute("BEGIN IMMEDIATE")
    check_error(send_request(alice, "fr-busy", "eve1"), "DB_BUSY")
    check_error(list_requests(dave, "frs-busy", "INCOMING"), "DB_BUSY")
    db.rollback()
    return req_ab, req_cb, expected_ids


def run(server_path, db_path):
    with running_server(server_path, error="Account audit write failed", db_path=db_path) as (port, _):
        with connect(port) as alice, connect(port) as bob, connect(port) as carol, \
                connect(port) as dave, connect(port) as eve1, connect(port) as eve2, \
                connect(port) as anon, closing(sqlite3.connect(db_path)) as db:
            a = user(alice, "alice")
            b = user(bob, "bob")
            c = user(carol, "carol")
            d = user(dave, "dave")
            user(eve1, "eve1")
            user(eve2, "eve2")

            req_ab, req_cb, dave_ids = check_requests_flow(
                alice, bob, carol, dave, [(eve1, "eve1"), (eve2, "eve2")],
                anon, a, b, c, d, db,
            )

            db.execute("UPDATE sessions SET expires_at='2000-01-01T00:00:00Z' WHERE token_hash=?",
                       (token_hash(a["token"]),))
            db.execute("UPDATE sessions SET revoked_at=? WHERE token_hash=?",
                       (UTC, token_hash(b["token"])))
            db.commit()
            check_error(send_request(alice, "fr-expired", "eve1"), "SESSION_EXPIRED")
            check_error(list_requests(bob, "frs-revoked", "INCOMING"), "SESSION_REVOKED")

            audit = db.execute("SELECT request_id,user_id,action,result_code FROM activity_log").fetchall()
            assert ("fr-anon", None, "FRIEND.REQUEST", "AUTH_REQUIRED") in audit
            assert ("fr-missing", a["user_id"], "FRIEND.REQUEST", "NOT_FOUND") in audit
            assert ("fr-self", a["user_id"], "FRIEND.REQUEST", "VALIDATION_ERROR") in audit
            assert ("fr-a-to-b", a["user_id"], "FRIEND.REQUEST", "OK") in audit
            assert ("fr-cross", b["user_id"], "FRIEND.REQUEST", "REQUEST_PENDING") in audit
            assert ("fr-friends", a["user_id"], "FRIEND.REQUEST", "ALREADY_FRIENDS") in audit
            assert ("frs-b-in", b["user_id"], "FRIEND.REQUESTS", "OK") in audit
            assert ("fr-expired", a["user_id"], "FRIEND.REQUEST", "SESSION_EXPIRED") in audit
            assert ("frs-revoked", b["user_id"], "FRIEND.REQUESTS", "SESSION_REVOKED") in audit

    # Bền vững sau restart server.
    with running_server(server_path, db_path=db_path) as (port, _):
        with connect(port) as bob, connect(port) as dave:
            check_login(login(bob, "bob-restart", "bob"), b["user_id"])
            check_login(login(dave, "dave-restart", "dave"), d["user_id"])

            bob_persisted = list_requests(bob, "bob-after-restart", "INCOMING")["data"]
            assert [item["id"] for item in bob_persisted["items"]] == [req_ab["id"], req_cb["id"]]
            dave_persisted = list_requests(dave, "dave-after-restart", "INCOMING")["data"]
            assert [item["id"] for item in dave_persisted["items"]] == dave_ids


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-friend-") as temp_dir:
        run(sys.argv[1], Path(temp_dir) / "places.db")
