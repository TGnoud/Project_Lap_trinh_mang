"""SH-01 and ACL-01 assertions for SHARE.TAG over loopback TCP."""

import json
import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from account_cases import check_error
from friend_cases import remove_friend, respond_request, send_request
from place_cases import UTC, create, delete, request, update, user, uuid
from session_cases import connect, token_hash
from socket_demo import receive, running_server


def share_tag(sock, key, place_id, expected_version, recipient_ids):
    return request(sock, key, "SHARE.TAG", {
        "place_id": place_id,
        "expected_version": expected_version,
        "recipient_ids": recipient_ids,
    })


def make_friends(inviter, invitee, invitee_name, key):
    res = send_request(inviter, f"fr-{key}", invitee_name)
    assert res["ok"] is True
    rid = res["data"]["request"]["id"]
    assert respond_request(invitee, f"resp-{key}", rid, "ACCEPT")["ok"] is True


def check_share_flow(alice, bob, carol, dave, stranger, extras, anon, a, b, c, d, s, db):
    check_error(share_tag(anon, "sh-anon", uuid(1), 1, [b["user_id"]]), "AUTH_REQUIRED")
    for idx, payload in enumerate((
        {},
        {"place_id": "bad", "expected_version": 1, "recipient_ids": [b["user_id"]]},
        {"place_id": uuid(1), "expected_version": 0, "recipient_ids": [b["user_id"]]},
        {"place_id": uuid(1), "expected_version": 1, "recipient_ids": []},
        {"place_id": uuid(1), "expected_version": 1, "recipient_ids": [b["user_id"], b["user_id"]]},
        {"place_id": uuid(1), "expected_version": 1, "recipient_ids": list(range(1, 22))},
        {"place_id": uuid(1), "expected_version": 1, "recipient_ids": [b["user_id"]], "extra": 1},
    )):
        check_error(request(alice, f"sh-bad-{idx}", "SHARE.TAG", payload), "VALIDATION_ERROR")

    # Alice tạo địa điểm v1 và kết bạn với Bob, Carol (chưa kết bạn Dave và Stranger).
    p1 = create(alice, "sh-place-1", {
        "place_id": uuid(1), "name": "Cà phê Sách", "address": "12 Tràng Tiền",
        "category": "COFFEE", "note": "Tầng 2\0yên tĩnh",
    })["data"]["place"]

    check_error(share_tag(bob, "sh-foreign", uuid(1), 1, [a["user_id"]]), "NOT_FOUND")
    check_error(share_tag(alice, "sh-missing", uuid(999), 1, [b["user_id"]]), "NOT_FOUND")
    conflict = share_tag(alice, "sh-conflict", uuid(1), 2, [b["user_id"]])
    assert conflict["ok"] is False and conflict["error"]["code"] == "CONFLICT"
    assert conflict["error"]["current_version"] == 1

    # Batch có 1 recipient sai (Stranger) phải rollback toàn bộ, không tạo dòng shares nào.
    check_error(share_tag(alice, "sh-self", uuid(1), 1, [a["user_id"]]), "NOT_FRIENDS")
    check_error(share_tag(alice, "sh-mixed-bad", uuid(1), 1, [b["user_id"], s["user_id"]]),
                "NOT_FRIENDS")
    assert db.execute("SELECT COUNT(*) FROM shares").fetchone()[0] == 0

    # Tag nhiều bạn [bob, carol] ở version 1.
    tagged = share_tag(alice, "sh-v1", uuid(1).upper(), 1, [b["user_id"], c["user_id"]])
    assert tagged["ok"] is True
    shares_v1 = tagged["data"]["shares"]
    assert len(shares_v1) == 2
    assert [row["recipient_id"] for row in shares_v1] == [b["user_id"], c["user_id"]]
    # Bob đang online sẽ nhận push tự động TAGGED_PLACE ngay sau khi SHARE.TAG commit.
    bob_event = json.loads(receive(bob).decode("utf-8"))
    assert bob_event["type"] == "event" and bob_event["event"] == "TAGGED_PLACE"
    assert bob_event["event_id"] == shares_v1[0]["event_id"]
    for row in shares_v1:
        assert row["share_id"] == row["event_id"] and row["sender_id"] == a["user_id"]
        assert row["shared_by"] == "alice" and row["source_place_id"] == uuid(1)
        assert row["source_version"] == 1 and row["acked_at"] is None
        assert row["snapshot"] == {
            "name": p1["name"], "address": p1["address"],
            "category": p1["category"], "note": "Tầng 2\0yên tĩnh",
        }

    # Sửa place lên version 2, kết bạn thêm Dave, tag [bob, dave] với version 2:
    # Bob nhận lại đúng share cũ ở version 1, Dave nhận share mới ở version 2.
    p1_v2 = update(alice, "sh-upd-v2", uuid(1), 1, {
        "name": "Cà phê Mới", "note": "Đã đổi tên",
    })["data"]["place"]
    assert p1_v2["version"] == 2
    make_friends(alice, dave, "dave", "ad")

    retagged = share_tag(alice, "sh-v2", uuid(1), 2, [b["user_id"], d["user_id"]])
    assert retagged["ok"] is True
    shares_v2 = retagged["data"]["shares"]
    assert len(shares_v2) == 2
    assert shares_v2[0] == shares_v1[0]
    assert shares_v2[1]["recipient_id"] == d["user_id"] and shares_v2[1]["source_version"] == 2
    assert shares_v2[1]["snapshot"]["name"] == "Cà phê Mới"
    assert shares_v2[1]["snapshot"]["note"] == "Đã đổi tên"

    # Hủy bạn với Bob -> tag lại Bob (hoặc batch lẫn Bob) bị NOT_FRIENDS, nhưng snapshot cũ vẫn giữ.
    assert remove_friend(alice, "sh-unfriend-bob", b["user_id"])["ok"] is True
    check_error(share_tag(alice, "sh-after-unfriend", uuid(1), 2, [c["user_id"], b["user_id"]]),
                "NOT_FRIENDS")

    # Xóa nguồn v2 vẫn giữ nguyên snapshot đã cấp cho Bob/Carol/Dave trong DB.
    assert delete(alice, "sh-del-src", uuid(1), 2)["ok"] is True
    check_error(share_tag(alice, "sh-after-del", uuid(1), 3, [c["user_id"]]), "NOT_FOUND")
    stored = db.execute(
        "SELECT id,recipient_id,source_version,snapshot_json FROM shares WHERE source_place_id=? ORDER BY id",
        (uuid(1),),
    ).fetchall()
    assert len(stored) == 3 and json.loads(stored[0][3])["name"] == "Cà phê Sách"

    # Batch vượt khung 64 KiB phải rollback sạch (0 dòng chèn vào shares cho địa điểm mới).
    assert create(alice, "sh-big-place", {
        "place_id": uuid(2), "name": "Dài", "address": "HN",
        "category": "OTHER", "note": "\x01" * 1800,
    })["ok"] is True
    big_ids = [c["user_id"], d["user_id"]] + [u["user_id"] for u in extras]
    check_error(share_tag(alice, "sh-oversized", uuid(2), 1, big_ids), "VALIDATION_ERROR")
    assert db.execute("SELECT COUNT(*) FROM shares WHERE source_place_id=?", (uuid(2),)).fetchone()[0] == 0

    db.execute("BEGIN IMMEDIATE")
    check_error(share_tag(alice, "sh-busy", uuid(2), 1, [c["user_id"]]), "DB_BUSY")
    db.rollback()
    return shares_v1[0]["share_id"], shares_v2[1]["share_id"]


def run(server_path, db_path):
    with running_server(server_path, error="Account audit write failed", db_path=db_path) as (port, _):
        with connect(port) as alice, connect(port) as bob, connect(port) as carol, \
                connect(port) as dave, connect(port) as stranger, connect(port) as anon, \
                connect(port) as e1, connect(port) as e2, connect(port) as e3, \
                connect(port) as e4, closing(sqlite3.connect(db_path)) as db:
            a = user(alice, "alice")
            b = user(bob, "bob")
            c = user(carol, "carol")
            d = user(dave, "dave")
            s = user(stranger, "stranger")
            extras = []
            for idx, (sock, name) in enumerate(((e1, "ext1"), (e2, "ext2"), (e3, "ext3"), (e4, "ext4"))):
                profile = user(sock, name)
                make_friends(alice, sock, name, f"ext-{idx}")
                extras.append(profile)
            make_friends(alice, bob, "bob", "ab")
            make_friends(alice, carol, "carol", "ac")

            bob_sid, dave_sid = check_share_flow(
                alice, bob, carol, dave, s, extras, anon, a, b, c, d, s, db,
            )

            db.execute("UPDATE sessions SET expires_at='2000-01-01T00:00:00Z' WHERE token_hash=?",
                       (token_hash(a["token"]),))
            db.execute("UPDATE sessions SET revoked_at=? WHERE token_hash=?",
                       (UTC, token_hash(b["token"])))
            db.commit()
            check_error(share_tag(alice, "sh-expired", uuid(2), 1, [c["user_id"]]), "SESSION_EXPIRED")
            check_error(share_tag(bob, "sh-revoked", uuid(2), 1, [d["user_id"]]), "SESSION_REVOKED")

            audit = db.execute("SELECT request_id,user_id,action,result_code FROM activity_log").fetchall()
            assert ("sh-anon", None, "SHARE.TAG", "AUTH_REQUIRED") in audit
            assert ("sh-conflict", a["user_id"], "SHARE.TAG", "CONFLICT") in audit
            assert ("sh-mixed-bad", a["user_id"], "SHARE.TAG", "NOT_FRIENDS") in audit
            assert ("sh-v1", a["user_id"], "SHARE.TAG", "OK") in audit
            assert ("sh-v2", a["user_id"], "SHARE.TAG", "OK") in audit
            assert ("sh-oversized", a["user_id"], "SHARE.TAG", "VALIDATION_ERROR") in audit
            assert ("sh-expired", a["user_id"], "SHARE.TAG", "SESSION_EXPIRED") in audit
            assert ("sh-revoked", b["user_id"], "SHARE.TAG", "SESSION_REVOKED") in audit

    with closing(sqlite3.connect(db_path)) as db:
        rows = db.execute("SELECT id,source_version FROM shares ORDER BY id").fetchall()
        assert (bob_sid, 1) in rows and (dave_sid, 2) in rows


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-share-") as temp_dir:
        run(sys.argv[1], Path(temp_dir) / "places.db")
