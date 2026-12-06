"""SYNC-01 and ACL-01 sync assertions for SYNC.PULL over loopback TCP."""

import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from account_cases import check_error
from place_cases import (
    UTC,
    create,
    delete,
    listing,
    request,
    update,
    user,
    uuid,
)
from session_cases import check_login, connect, login, token_hash
from socket_demo import running_server


def sync_pull(sock, key, cursor, limit=None):
    payload = {"cursor": cursor}
    if limit is not None:
        payload["limit"] = limit
    return request(sock, key, "SYNC.PULL", payload)


def apply_changes(cache, changes):
    for item in changes:
        assert item.keys() == {"seq", "place_id", "version", "op", "place", "created_at"}
        if item["op"] == "DELETE":
            assert item["place"] is None
            cache.pop(item["place_id"], None)
        else:
            assert item["place"]["id"] == item["place_id"]
            assert item["place"]["version"] == item["version"]
            cache[item["place_id"]] = item["place"]


def collect_list_map(sock, prefix):
    items = {}
    after_id = None
    step = 0
    while True:
        kwargs = {"limit": 50}
        if after_id is not None:
            kwargs["after_id"] = after_id
        page = listing(sock, f"{prefix}-{step}", **kwargs)
        for place in page["items"]:
            items[place["id"]] = place
        if page["next_cursor"] is None:
            return items
        after_id = page["next_cursor"]
        step += 1


def check_sync_flow(alice, alice2, bob, anon, db):
    check_error(sync_pull(anon, "sync-anon", 0), "AUTH_REQUIRED")
    for idx, payload in enumerate((
        {},
        {"cursor": -1},
        {"cursor": "0"},
        {"cursor": 0, "limit": 0},
        {"cursor": 0, "limit": 51},
        {"cursor": 0, "owner_id": 2},
    )):
        check_error(request(alice, f"sync-bad-{idx}", "SYNC.PULL", payload), "VALIDATION_ERROR")

    empty_zero = sync_pull(alice, "sync-empty-0", 0)
    assert empty_zero["ok"] is True and empty_zero["data"] == {
        "changes": [], "next_cursor": 0, "has_more": False,
    }
    empty_cur = sync_pull(alice, "sync-empty-42", 42)
    assert empty_cur["ok"] is True and empty_cur["data"] == {
        "changes": [], "next_cursor": 42, "has_more": False,
    }

    # Tạo lịch sử xen kẽ giữa Alice và Bob rồi kéo nhiều trang khi Alice vẫn sửa giữa chừng.
    for num, cat in ((1, "FOOD"), (2, "COFFEE"), (3, "CINEMA"), (4, "FASHION")):
        assert create(alice, f"a-create-{num}", {
            "place_id": uuid(num), "name": f"Alice {num}", "address": "Hà Nội", "category": cat,
        })["ok"] is True
        assert create(bob, f"b-create-{num}", {
            "place_id": uuid(50 + num), "name": f"Bob {num}", "address": "HCM", "category": cat,
        })["ok"] is True
    assert update(alice, "a-upd-1", uuid(1), 1, {"note": "Đã sửa v2"})["ok"] is True
    assert delete(alice, "a-del-2", uuid(2), 1)["ok"] is True

    cache = {}
    page1 = sync_pull(alice2, "sync-p1", 0, limit=2)
    assert page1["ok"] is True
    d1 = page1["data"]
    assert len(d1["changes"]) == 2 and d1["has_more"] is True
    assert [c["op"] for c in d1["changes"]] == ["CREATE", "CREATE"]
    cursor = d1["next_cursor"]
    assert cursor == d1["changes"][-1]["seq"]
    apply_changes(cache, d1["changes"])

    # Thay đổi phát sinh giữa các trang kéo sync ở phiên thứ hai.
    assert create(alice, "a-mid-5", {
        "place_id": uuid(5), "name": "Quán giữa chừng", "address": "Đà Nẵng", "category": "OTHER",
    })["ok"] is True
    assert update(alice, "a-mid-upd-3", uuid(3), 1, {"name": "Rạp mới"})["ok"] is True
    assert delete(alice, "a-mid-del-4", uuid(4), 1)["ok"] is True

    step = 2
    while True:
        page = sync_pull(alice2, f"sync-p{step}", cursor, limit=2)
        assert page["ok"] is True
        data = page["data"]
        seqs = [c["seq"] for c in data["changes"]]
        assert seqs == sorted(seqs) and all(s > cursor for s in seqs)
        assert all(c["place_id"] not in {uuid(51), uuid(52), uuid(53), uuid(54)} for c in data["changes"])
        apply_changes(cache, data["changes"])
        if seqs:
            assert data["next_cursor"] == seqs[-1]
            cursor = data["next_cursor"]
        else:
            assert data["next_cursor"] == cursor
        if not data["has_more"]:
            break
        step += 1

    assert cache == collect_list_map(alice, "alice-expected")
    assert set(cache.keys()) == {uuid(1), uuid(3), uuid(5)}
    assert cache[uuid(1)]["note"] == "Đã sửa v2" and cache[uuid(3)]["name"] == "Rạp mới"

    # Kéo lại từ cursor cuối khi không còn thay đổi mới phải giữ nguyên cursor.
    tail = sync_pull(alice2, "sync-tail", cursor)
    assert tail["ok"] is True and tail["data"] == {
        "changes": [], "next_cursor": cursor, "has_more": False,
    }

    # Kiểm tra trần byte 60 KiB với các mục dài.
    long_note = "\x01" * 1800 + "á" * 100
    for idx in range(100, 108):
        assert create(alice, f"long-{idx}", {
            "place_id": uuid(idx), "name": f"Dài {idx}", "address": "HN",
            "category": "OTHER", "note": long_note,
        })["ok"] is True

    big_page = sync_pull(alice2, "sync-byte-budget", cursor, limit=50)
    assert big_page["ok"] is True
    big_data = big_page["data"]
    assert 0 < len(big_data["changes"]) < 8 and big_data["has_more"] is True
    apply_changes(cache, big_data["changes"])
    cursor = big_data["next_cursor"]
    round_idx = 1
    while True:
        nxt = sync_pull(alice2, f"sync-byte-{round_idx}", cursor, limit=50)["data"]
        apply_changes(cache, nxt["changes"])
        if nxt["changes"]:
            cursor = nxt["next_cursor"]
        if not nxt["has_more"]:
            break
        round_idx += 1
    assert set(cache.keys()) == {uuid(1), uuid(3), uuid(5)} | {uuid(i) for i in range(100, 108)}

    check_error(request(alice, "q" * 61300, "SYNC.PULL", {"cursor": 0, "limit": 50}),
                "VALIDATION_ERROR")

    db.execute("BEGIN IMMEDIATE")
    check_error(sync_pull(alice, "sync-busy", 0), "DB_BUSY")
    db.rollback()
    return cursor


def run(server_path, db_path):
    with running_server(server_path, error="Account audit write failed", db_path=db_path) as (port, _):
        with connect(port) as alice, connect(port) as alice2, connect(port) as bob, \
                connect(port) as anon, closing(sqlite3.connect(db_path)) as db:
            a = user(alice, "alice")
            a2 = check_login(login(alice2, "login-alice-2", "alice"), a["user_id"])
            user(bob, "bob")
            last_cursor = check_sync_flow(alice, alice2, bob, anon, db)

            db.execute("UPDATE sessions SET expires_at='2000-01-01T00:00:00Z' WHERE token_hash=?",
                       (token_hash(a["token"]),))
            db.execute("UPDATE sessions SET revoked_at=? WHERE token_hash=?",
                       (UTC, token_hash(a2["token"])))
            db.commit()
            check_error(sync_pull(alice, "sync-expired", 0), "SESSION_EXPIRED")
            check_error(sync_pull(alice2, "sync-revoked", 0), "SESSION_REVOKED")

            audit = db.execute("SELECT request_id,user_id,action,result_code FROM activity_log").fetchall()
            assert ("sync-anon", None, "SYNC.PULL", "AUTH_REQUIRED") in audit
            assert ("sync-bad-0", a["user_id"], "SYNC.PULL", "VALIDATION_ERROR") in audit
            assert ("sync-p1", a["user_id"], "SYNC.PULL", "OK") in audit
            assert ("sync-expired", a["user_id"], "SYNC.PULL", "SESSION_EXPIRED") in audit
            assert ("sync-revoked", a["user_id"], "SYNC.PULL", "SESSION_REVOKED") in audit

    with running_server(server_path, db_path=db_path) as (port, _):
        with connect(port) as alice, connect(port) as alice2:
            check_login(login(alice, "restart-a1", "alice"), a["user_id"])
            check_login(login(alice2, "restart-a2", "alice"), a["user_id"])

            same = sync_pull(alice2, "sync-after-restart-empty", last_cursor)
            assert same["ok"] is True and same["data"] == {
                "changes": [], "next_cursor": last_cursor, "has_more": False,
            }

            full_cache = {}
            full_cur = 0
            idx = 0
            while True:
                part = sync_pull(alice, f"restart-full-{idx}", full_cur, limit=50)["data"]
                apply_changes(full_cache, part["changes"])
                if part["changes"]:
                    full_cur = part["next_cursor"]
                if not part["has_more"]:
                    break
                idx += 1
            assert full_cur == last_cursor
            assert full_cache == collect_list_map(alice, "restart-list")

            assert update(alice, "post-restart-upd", uuid(5), 1, {"note": "Sau restart"})["ok"] is True
            delta = sync_pull(alice2, "sync-post-restart-delta", last_cursor)["data"]
            assert len(delta["changes"]) == 1 and delta["has_more"] is False
            only = delta["changes"][0]
            assert only["op"] == "UPDATE" and only["place_id"] == uuid(5) and only["version"] == 2
            assert only["place"]["note"] == "Sau restart"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-sync-") as temp_dir:
        run(sys.argv[1], Path(temp_dir) / "places.db")
