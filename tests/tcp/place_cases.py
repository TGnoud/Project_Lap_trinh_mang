"""PLACE-01 and the place-read portion of ACL-01 over loopback TCP."""

import json
import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from account_cases import check_error, check_profile, registration, reply
from session_cases import check_login, connect, login, resume, token_hash, wire
from socket_demo import receive, running_server


UTC = "2026-12-03T09:00:00Z"
PAGE_CAP = 60 * 1024


def uuid(number):
    return f"a0000000-0000-4000-8000-{number:012x}"


def user(sock, name):
    sock.sendall(registration(f"register-{name}", name))
    profile = check_profile(reply(sock, f"register-{name}"), name)
    return check_login(login(sock, f"login-{name}", name), profile["user_id"])


def fixtures(db, alice, bob):
    db.execute("PRAGMA foreign_keys = ON")
    insert = """INSERT INTO places
                (id,owner_id,name,address,category,note,version,created_at,updated_at,deleted_at)
                VALUES(?,?,?,?,?,?,?, ?,?,?)"""
    rows = [
        (1, alice, "Cà phê A", "12 Hà Nội", "FOOD", "ghi\0chú", 2, None),
        (2, alice, "Địa điểm đã xóa", "12", "COFFEE", "", 2, UTC),
        (3, alice, "Cà phê B", "14", "COFFEE", "", 1, None),
        (4, alice, "Áo khoác", "15", "FASHION", "", 1, None),
        (6, bob, "Bản gốc của Bob", "16", "COFFEE", "", 1, None),
    ]
    rows += [(i, alice, "Phim", "17", "CINEMA", "", 1, None) for i in range(20, 45)]
    rows += [(i, bob, "Rạp của Bob", "18", "CINEMA", "", 1, None) for i in range(60, 112)]
    note = "\x01" * 1800 + "á" * 100
    rows += [(i, alice, "Mục dài", "19", "OTHER", note, 1, None) for i in range(120, 134)]
    db.executemany(insert, (
        (uuid(i), owner, name, address, cat, note, version, UTC, UTC, deleted)
        for i, owner, name, address, cat, note, version, deleted in rows
    ))
    share = db.execute("""INSERT INTO shares(sender_id,recipient_id,source_place_id,source_version,
                         snapshot_json,created_at,acked_at) VALUES(?,?,?,?,?,?,?)""",
                       (bob, alice, uuid(6), 1, "{}", UTC, UTC)).lastrowid
    db.execute("""INSERT INTO places(id,owner_id,name,address,category,created_at,updated_at,
                  source_type,source_share_id,shared_by) VALUES(?,?,?,?,?,?,?,?,?,?)""",
               (uuid(7), alice, "Bản sao nhận từ Bob", "16", "COFFEE", UTC, UTC, "SHARED", share, "bob"))
    db.commit()
    return share


def request(sock, request_id, command, payload):
    sock.sendall(wire(request_id, command, payload))
    raw = receive(sock)
    response = json.loads(raw)
    assert response["v"] == 1 and response["type"] == "response"
    assert response["request_id"] == request_id
    if command in ("PLACE.LIST", "SYNC.PULL", "FRIEND.REQUESTS", "FRIEND.LIST") and response["ok"]:
        assert len(raw) <= PAGE_CAP
    return response


def get(sock, key, place_id):
    return request(sock, key, "PLACE.GET", {"place_id": place_id})


def listing(sock, key, **filters):
    response = request(sock, key, "PLACE.LIST", filters)
    assert response["ok"] is True and "error" not in response
    page = response["data"]
    assert page.keys() == {"items", "next_cursor"}
    return page


def ids(page):
    return [item["id"] for item in page["items"]]


def check_access(alice, bob, share):
    own = get(alice, "own", uuid(1).upper())
    assert own["ok"] is True and own["data"] == {"place": {
        "id": uuid(1), "name": "Cà phê A", "address": "12 Hà Nội", "category": "FOOD",
        "note": "ghi\0chú", "version": 2, "source_type": "OWN", "created_at": UTC, "updated_at": UTC,
    }}
    copy = get(alice, "copy", uuid(7))["data"]["place"]
    assert copy["source_type"] == "SHARED" and copy["source_share_id"] == share
    assert copy["shared_by"] == "bob"
    for sock, key, place_id in (
        (alice, "foreign-original", uuid(6)), (bob, "foreign-copy", uuid(7)),
        (alice, "deleted", uuid(2)), (alice, "missing", uuid(1000)),
    ):
        check_error(get(sock, key, place_id), "NOT_FOUND")

    assert ids(listing(alice, "food", category="FOOD")) == [uuid(1)]
    shared = listing(alice, "shared", source_type="SHARED")
    assert shared == listing(alice, "combined", category="COFFEE", source_type="SHARED")
    assert shared == {"items": [copy], "next_cursor": None}
    assert listing(bob, "no-shares", source_type="SHARED") == {"items": [], "next_cursor": None}
    assert ids(listing(alice, "own-coffee", category="COFFEE", source_type="OWN")) == [uuid(3)]
    assert ids(listing(alice, "after-deleted", after_id=uuid(2).upper(), limit=1)) == [uuid(3)]
    assert ids(listing(alice, "after-foreign", after_id=uuid(6), limit=1)) == [uuid(7)]


def check_pages(alice, bob):
    first = listing(alice, "default", category="CINEMA")
    assert ids(first) == [uuid(i) for i in range(20, 40)] and first["next_cursor"] == uuid(39)
    tail = listing(alice, "tail", category="CINEMA", after_id=first["next_cursor"])
    assert ids(tail) == [uuid(i) for i in range(40, 45)] and tail["next_cursor"] is None
    full = listing(bob, "limit-50", category="CINEMA", limit=50)
    assert ids(full) == [uuid(i) for i in range(60, 110)] and full["next_cursor"] == uuid(109)
    assert ids(listing(bob, "last-two", category="CINEMA", after_id=full["next_cursor"])) == [
        uuid(110), uuid(111),
    ]

    page = listing(alice, "long-0", category="OTHER", limit=50)
    received = ids(page)
    assert 0 < len(received) < 14 and page["next_cursor"] == received[-1]
    for index in range(1, 14):
        if page["next_cursor"] is None:
            break
        page = listing(alice, f"long-{index}", category="OTHER", limit=50,
                       after_id=page["next_cursor"])
        received += ids(page)
    assert page["next_cursor"] is None
    assert received == [uuid(i) for i in range(120, 134)]
    check_error(request(alice, "q" * 60600, "PLACE.LIST", {"category": "OTHER"}),
                "VALIDATION_ERROR")


def create(sock, key, payload):
    return request(sock, key, "PLACE.CREATE", payload)


def update(sock, key, place_id, expected_version, patch):
    return request(sock, key, "PLACE.UPDATE", {
        "place_id": place_id, "expected_version": expected_version, "patch": patch,
    })


def delete(sock, key, place_id, expected_version):
    return request(sock, key, "PLACE.DELETE", {
        "place_id": place_id, "expected_version": expected_version,
    })


def check_create(alice, bob, anon, db):
    check_error(create(anon, "create-anon", {
        "place_id": uuid(200), "name": "Ẩn danh", "address": "HN", "category": "FOOD",
    }), "AUTH_REQUIRED")

    bad_payloads = [
        {"place_id": uuid(201), "name": "", "address": "HN", "category": "FOOD"},
        {"place_id": uuid(201), "name": "A", "category": "FOOD"},
        {"place_id": uuid(201), "name": "A", "address": "HN", "category": "BAD"},
        {"place_id": uuid(201), "name": "A", "address": "HN", "category": "FOOD", "owner_id": 2},
    ]
    for index, payload in enumerate(bad_payloads):
        check_error(create(alice, f"create-bad-{index}", payload), "VALIDATION_ERROR")

    created_plain = create(alice, "create-plain", {
        "place_id": uuid(200).upper(), "name": "Phở Bò", "address": "88 Cầu Giấy", "category": "FOOD",
    })
    assert created_plain["ok"] is True
    plain_place = created_plain["data"]["place"]
    assert plain_place["id"] == uuid(200) and plain_place["version"] == 1
    assert plain_place["source_type"] == "OWN" and plain_place["note"] == ""
    assert plain_place["created_at"] == plain_place["updated_at"]
    assert get(alice, "get-plain", uuid(200))["data"]["place"] == plain_place

    created_note = create(alice, "create-note", {
        "place_id": uuid(201), "name": "Trà Sữa", "address": "15 Xuân Thủy",
        "category": "COFFEE", "note": "Tầng 2 ☕",
    })
    assert created_note["ok"] is True
    note_place = created_note["data"]["place"]
    assert note_place["note"] == "Tầng 2 ☕" and note_place["version"] == 1
    assert uuid(200) in ids(listing(alice, "list-created-food", category="FOOD", after_id=uuid(199)))

    # Thử lại cùng ID, trùng ID tombstone và trùng ID người khác đều trả ID_CONFLICT.
    check_error(create(alice, "create-retry", {
        "place_id": uuid(200), "name": "Phở Bò", "address": "88 Cầu Giấy", "category": "FOOD",
    }), "ID_CONFLICT")
    check_error(create(alice, "create-tombstone", {
        "place_id": uuid(2), "name": "Trùng tombstone", "address": "12", "category": "COFFEE",
    }), "ID_CONFLICT")
    check_error(create(bob, "create-other-user", {
        "place_id": uuid(200), "name": "Chiếm ID", "address": "HN", "category": "FOOD",
    }), "ID_CONFLICT")
    check_error(get(bob, "bob-cannot-read-created", uuid(200)), "NOT_FOUND")

    db.execute("BEGIN IMMEDIATE")
    check_error(create(alice, "create-busy", {
        "place_id": uuid(202), "name": "Khi DB bận", "address": "HN", "category": "OTHER",
    }), "DB_BUSY")
    db.rollback()
    check_error(get(alice, "busy-not-committed", uuid(202)), "NOT_FOUND")

    changes = db.execute(
        "SELECT owner_id,place_id,version,op,payload_json FROM change_log ORDER BY seq"
    ).fetchall()
    assert len(changes) == 2
    assert changes[0][:4] == (plain_place_owner(db, uuid(200)), uuid(200), 1, "CREATE")
    assert json.loads(changes[0][4]) == plain_place
    assert changes[1][1:4] == (uuid(201), 1, "CREATE")
    assert json.loads(changes[1][4]) == note_place


def check_update_delete(alice, alice2, bob, anon, share, db):
    check_error(update(anon, "upd-anon", uuid(200), 1, {"name": "Ẩn danh"}), "AUTH_REQUIRED")
    check_error(delete(anon, "del-anon", uuid(200), 1), "AUTH_REQUIRED")
    check_error(update(alice, "upd-empty", uuid(200), 1, {}), "VALIDATION_ERROR")
    check_error(update(alice, "upd-zero-ver", uuid(200), 0, {"name": "A"}), "VALIDATION_ERROR")
    check_error(delete(alice, "del-zero-ver", uuid(200), 0), "VALIDATION_ERROR")
    check_error(request(alice, "del-extra", "PLACE.DELETE", {
        "place_id": uuid(200), "expected_version": 1, "force": True,
    }), "VALIDATION_ERROR")

    check_error(update(bob, "upd-foreign", uuid(200), 1, {"name": "Của Bob"}), "NOT_FOUND")
    check_error(delete(bob, "del-foreign", uuid(200), 1), "NOT_FOUND")
    check_error(update(alice, "upd-tombstone", uuid(2), 2, {"name": "Hồi sinh"}), "NOT_FOUND")
    check_error(delete(alice, "del-tombstone", uuid(2), 2), "NOT_FOUND")

    # PLACE-03: Hai phiên của Alice cùng giữ version 1; phiên thứ hai sửa gặp CONFLICT.
    assert get(alice2, "alice2-before", uuid(200))["data"]["place"]["version"] == 1
    first = update(alice, "upd-win", uuid(200).upper(), 1, {
        "name": "Phở Bò Đặc Biệt", "note": "Thêm quẩy",
    })
    assert first["ok"] is True
    v2 = first["data"]["place"]
    assert v2["version"] == 2 and v2["name"] == "Phở Bò Đặc Biệt" and v2["note"] == "Thêm quẩy"
    assert v2["address"] == "88 Cầu Giấy" and v2["category"] == "FOOD" and v2["source_type"] == "OWN"

    conflict = update(alice2, "upd-stale", uuid(200), 1, {"name": "Ghi đè mù"})
    assert conflict["ok"] is False
    assert conflict["error"]["code"] == "CONFLICT" and conflict["error"]["current_version"] == 2

    reloaded = get(alice2, "alice2-reload", uuid(200))["data"]["place"]
    assert reloaded == v2
    second = update(alice2, "upd-retry", uuid(200), 2, {"address": "99 Cầu Giấy"})
    assert second["ok"] is True
    v3 = second["data"]["place"]
    assert v3["version"] == 3 and v3["address"] == "99 Cầu Giấy" and v3["name"] == "Phở Bò Đặc Biệt"

    # Sửa bản sao SHARED giữ nguyên source_type, shared_by và source_share_id.
    shared_upd = update(alice, "upd-shared", uuid(7), 1, {
        "name": "Quán Bob (ghi chú Alice)", "note": "Tự ghi chú",
    })
    assert shared_upd["ok"] is True
    shared_v2 = shared_upd["data"]["place"]
    assert shared_v2["version"] == 2 and shared_v2["source_type"] == "SHARED"
    assert shared_v2["shared_by"] == "bob" and shared_v2["source_share_id"] == share

    # PLACE-04: Xóa sai version báo CONFLICT; xóa thành công tạo tombstone và phiên khác không thấy nữa.
    del_conflict = delete(alice2, "del-stale", uuid(200), 2)
    assert del_conflict["ok"] is False
    assert del_conflict["error"]["code"] == "CONFLICT" and del_conflict["error"]["current_version"] == 3

    deleted = delete(alice, "del-ok", uuid(200).upper(), 3)
    assert deleted["ok"] is True
    assert deleted["data"]["place_id"] == uuid(200) and deleted["data"]["version"] == 4
    assert deleted["data"]["deleted_at"]

    check_error(get(alice, "get-deleted-1", uuid(200)), "NOT_FOUND")
    check_error(get(alice2, "get-deleted-2", uuid(200)), "NOT_FOUND")
    assert uuid(200) not in ids(listing(alice2, "list-after-del", category="FOOD", after_id=uuid(199)))
    check_error(update(alice2, "upd-deleted", uuid(200), 4, {"name": "Sau xóa"}), "NOT_FOUND")
    check_error(delete(alice2, "del-deleted", uuid(200), 4), "NOT_FOUND")
    check_error(create(alice, "recreate-deleted", {
        "place_id": uuid(200), "name": "Trùng tombstone", "address": "HN", "category": "FOOD",
    }), "ID_CONFLICT")

    db.execute("BEGIN IMMEDIATE")
    check_error(update(alice, "upd-busy", uuid(201), 1, {"name": "Khi DB bận"}), "DB_BUSY")
    check_error(delete(alice, "del-busy", uuid(201), 1), "DB_BUSY")
    db.rollback()
    assert get(alice, "after-busy", uuid(201))["data"]["place"]["version"] == 1

    log_200 = db.execute(
        "SELECT version,op,payload_json FROM change_log WHERE place_id=? ORDER BY seq", (uuid(200),)
    ).fetchall()
    assert [row[:2] for row in log_200] == [(1, "CREATE"), (2, "UPDATE"), (3, "UPDATE"), (4, "DELETE")]
    assert json.loads(log_200[1][2]) == v2 and json.loads(log_200[2][2]) == v3 and log_200[3][2] is None


def plain_place_owner(db, place_id):
    return db.execute("SELECT owner_id FROM places WHERE id=?", (place_id,)).fetchone()[0]


def run(server_path, db_path):
    with running_server(server_path, error="Account audit write failed", db_path=db_path) as (port, _):
        with connect(port) as alice, connect(port) as alice2, connect(port) as bob, \
                connect(port) as anon, closing(sqlite3.connect(db_path)) as db:
            check_error(request(anon, "anonymous", "PLACE.LIST", {}), "AUTH_REQUIRED")
            check_error(get(anon, "anonymous-get", uuid(1)), "AUTH_REQUIRED")
            a = user(alice, "alice")
            check_login(login(alice2, "login-alice-2", "alice"), a["user_id"])
            b = user(bob, "bob")
            share = fixtures(db, a["user_id"], b["user_id"])
            check_access(alice, bob, share)
            check_pages(alice, bob)
            check_create(alice, bob, anon, db)
            check_update_delete(alice, alice2, bob, anon, share, db)
            check_error(request(alice, "spoof-list", "PLACE.LIST", {"owner_id": b["user_id"]}),
                        "VALIDATION_ERROR")
            check_error(request(alice, "spoof-get", "PLACE.GET",
                                {"owner_id": b["user_id"], "place_id": uuid(6)}), "VALIDATION_ERROR")

            db.execute("BEGIN IMMEDIATE")
            check_error(request(alice, "busy-audit", "PLACE.LIST", {}), "DB_BUSY")
            db.rollback()
            db.execute("UPDATE sessions SET expires_at='2000-01-01T00:00:00Z' WHERE token_hash=?",
                       (token_hash(a["token"]),))
            db.execute("UPDATE sessions SET revoked_at=? WHERE token_hash=?", (UTC, token_hash(b["token"])))
            db.commit()
            check_error(get(alice, "expired", uuid(1)), "SESSION_EXPIRED")
            check_error(request(bob, "revoked", "PLACE.LIST", {}), "SESSION_REVOKED")
            audit = db.execute("SELECT request_id,user_id,action,result_code FROM activity_log").fetchall()
            assert ("anonymous", None, "PLACE.LIST", "AUTH_REQUIRED") in audit
            assert ("create-anon", None, "PLACE.CREATE", "AUTH_REQUIRED") in audit
            assert ("create-bad-0", a["user_id"], "PLACE.CREATE", "VALIDATION_ERROR") in audit
            assert ("create-plain", a["user_id"], "PLACE.CREATE", "OK") in audit
            assert ("create-retry", a["user_id"], "PLACE.CREATE", "ID_CONFLICT") in audit
            assert ("upd-win", a["user_id"], "PLACE.UPDATE", "OK") in audit
            assert ("upd-stale", a["user_id"], "PLACE.UPDATE", "CONFLICT") in audit
            assert ("upd-empty", a["user_id"], "PLACE.UPDATE", "VALIDATION_ERROR") in audit
            assert ("upd-foreign", b["user_id"], "PLACE.UPDATE", "NOT_FOUND") in audit
            assert ("del-stale", a["user_id"], "PLACE.DELETE", "CONFLICT") in audit
            assert ("del-ok", a["user_id"], "PLACE.DELETE", "OK") in audit
            assert ("own", a["user_id"], "PLACE.GET", "OK") in audit
            assert ("foreign-original", a["user_id"], "PLACE.GET", "NOT_FOUND") in audit
            assert ("combined", a["user_id"], "PLACE.LIST", "OK") in audit
            assert ("spoof-list", a["user_id"], "PLACE.LIST", "VALIDATION_ERROR") in audit
            assert ("expired", a["user_id"], "PLACE.GET", "SESSION_EXPIRED") in audit
            assert ("revoked", b["user_id"], "PLACE.LIST", "SESSION_REVOKED") in audit

    with running_server(server_path, db_path=db_path) as (port, _):
        with connect(port) as bob, connect(port) as alice, connect(port) as stale:
            check_error(resume(stale, "revoked-restart", b["token"]), "SESSION_REVOKED")
            check_login(login(bob, "fresh", "bob"), b["user_id"])
            assert get(bob, "persisted", uuid(6))["data"]["place"]["name"] == "Bản gốc của Bob"
            check_login(login(alice, "fresh-alice", "alice"), a["user_id"])
            assert get(alice, "persisted-created", uuid(201))["data"]["place"]["name"] == "Trà Sữa"
            shared_persisted = get(alice, "persisted-shared", uuid(7))["data"]["place"]
            assert shared_persisted["version"] == 2 and shared_persisted["name"] == "Quán Bob (ghi chú Alice)"
            assert shared_persisted["source_type"] == "SHARED" and shared_persisted["source_share_id"] == share
            check_error(get(alice, "deleted-after-restart", uuid(200)), "NOT_FOUND")
            check_error(create(alice, "retry-after-restart", {
                "place_id": uuid(200), "name": "Phở Bò", "address": "88 Cầu Giấy", "category": "FOOD",
            }), "ID_CONFLICT")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-read-") as temp_dir:
        run(sys.argv[1], Path(temp_dir) / "places.db")
