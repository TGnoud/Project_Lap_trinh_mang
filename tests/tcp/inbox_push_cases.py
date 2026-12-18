"""PLACE-02 (SHARED), ACL-01, SH-02 and CT-03 assertions for inbox, save and server push over TCP."""

import json
import select
import sqlite3
import sys
import tempfile
import time
from contextlib import closing
from pathlib import Path

from account_cases import check_error
from friend_cases import remove_friend
from place_cases import PAGE_CAP, UTC, create, delete, get, request, update, user, uuid
from session_cases import check_login, connect, login, resume, token_hash, wire
from share_cases import make_friends, share_tag
from socket_demo import receive, running_server


def recv_json(sock, timeout=5.0):
    sock.settimeout(timeout)
    return json.loads(receive(sock).decode("utf-8"))


def recv_expect_eof(sock, timeout=18.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rem = max(0.05, deadline - time.monotonic())
        ready, _, _ = select.select([sock], [], [], rem)
        if ready:
            chunk = sock.recv(1)
            assert chunk == b"", f"Expected EOF after ACK timeout, got {chunk!r}"
            return
    raise AssertionError("Timed out waiting for server to close unacked socket")


def assert_no_frame(sock, wait_sec=0.35):
    ready, _, _ = select.select([sock], [], [], wait_sec)
    assert not ready, "Unexpected unsolicited frame received on socket"


def inbox_list(sock, key, payload=None):
    return request(sock, key, "INBOX.LIST", payload or {})


def inbox_ack(sock, key, event_id):
    return request(sock, key, "INBOX.ACK", {"event_id": event_id})


def share_save(sock, key, share_id):
    return request(sock, key, "SHARE.SAVE", {"share_id": share_id})


def sync_pull(sock, key, cursor=0, limit=50):
    return request(sock, key, "SYNC.PULL", {"cursor": cursor, "limit": limit})


def check_d18_inbox_and_save(alice, bob, carol, anon, a, b, c, db):
    # Validation & auth guard cho INBOX.LIST, INBOX.ACK, SHARE.SAVE.
    check_error(inbox_list(anon, "inb-anon"), "AUTH_REQUIRED")
    check_error(inbox_ack(anon, "ack-anon", 1), "AUTH_REQUIRED")
    check_error(share_save(anon, "save-anon", 1), "AUTH_REQUIRED")
    anon.close()
    for idx, payload in enumerate(({"limit": 0}, {"limit": 51}, {"unacked_only": "yes"},
                                   {"after_id": 0}, {"extra": 1})):
        check_error(inbox_list(bob, f"inb-bad-{idx}", payload), "VALIDATION_ERROR")
    check_error(request(bob, "ack-bad", "INBOX.ACK", {"event_id": 0}), "VALIDATION_ERROR")
    check_error(request(bob, "save-bad", "SHARE.SAVE", {"share_id": 0}), "VALIDATION_ERROR")

    # Alice tạo 2 địa điểm (p1 có NUL trong note) và tag [bob, carol].
    p1 = create(alice, "d18-p1", {
        "place_id": uuid(1), "name": "Cà phê Phố Cổ", "address": "10 Hàng Đào",
        "category": "COFFEE", "note": "Tầng 3\0view hồ",
    })["data"]["place"]
    create(alice, "d18-p2", {
        "place_id": uuid(2), "name": "Rạp Quốc Gia", "address": "87 Láng Hạ",
        "category": "CINEMA", "note": "Phòng 1",
    })

    tag1 = share_tag(alice, "d18-tag1", uuid(1), 1, [b["user_id"], c["user_id"]])
    assert tag1["ok"] is True
    bob_share1 = tag1["data"]["shares"][0]["share_id"]
    carol_share1 = tag1["data"]["shares"][1]["share_id"]

    # Bob đang online nhận ngay push event cho bob_share1 -> đọc và ACK để dọn socket Bob.
    ev_bob = recv_json(bob)
    assert ev_bob["type"] == "event" and ev_bob["event"] == "TAGGED_PLACE"
    assert ev_bob["event_id"] == bob_share1 and ev_bob["data"]["place_name"] == p1["name"]
    assert ev_bob["data"]["shared_by"] == "alice" and ev_bob["data"]["share_id"] == bob_share1
    assert inbox_ack(bob, "d18-bob-ack1", bob_share1)["ok"] is True

    # Carol đang online nhận event cho carol_share1 -> đọc nhưng CHƯA ACK.
    ev_carol = recv_json(carol)
    assert ev_carol["type"] == "event" and ev_carol["event_id"] == carol_share1

    # Tag thêm p2 cho Bob -> nhận push #2 và chưa ACK để kiểm tra lọc unacked_only.
    tag2 = share_tag(alice, "d18-tag2", uuid(2), 1, [b["user_id"]])
    bob_share2 = tag2["data"]["shares"][0]["share_id"]
    ev_bob2 = recv_json(bob)
    assert ev_bob2["type"] == "event" and ev_bob2["event_id"] == bob_share2

    # INBOX.LIST: tất cả (2 mục), unacked_only (chỉ bob_share2), phân trang after_id/limit.
    all_inb = inbox_list(bob, "d18-inb-all", {"limit": 1})
    assert all_inb["ok"] is True and len(all_inb["data"]["items"]) == 1
    assert all_inb["data"]["items"][0]["share_id"] == bob_share1
    assert all_inb["data"]["items"][0]["acked_at"] is not None
    assert all_inb["data"]["next_cursor"] == bob_share1

    page2 = inbox_list(bob, "d18-inb-p2", {"after_id": bob_share1, "limit": 10})
    assert page2["ok"] is True and len(page2["data"]["items"]) == 1
    assert page2["data"]["items"][0]["share_id"] == bob_share2
    assert page2["data"]["items"][0]["acked_at"] is None
    assert page2["data"]["next_cursor"] is None

    unacked = inbox_list(bob, "d18-inb-unacked", {"unacked_only": True})
    assert [it["share_id"] for it in unacked["data"]["items"]] == [bob_share2]

    # ACL-01: Carol không được save hoặc ACK share của Bob.
    check_error(share_save(carol, "d18-save-foreign", bob_share1), "NOT_FOUND")
    check_error(inbox_ack(carol, "d18-ack-foreign", bob_share1), "NOT_FOUND")

    # SHARE.SAVE: Bob lưu bob_share1 -> bản sao SHARED, SYNC.PULL thấy ngay, save lặp idempotent.
    saved = share_save(bob, "d18-save1", bob_share1)
    assert saved["ok"] is True
    copy = saved["data"]["place"]
    assert copy["id"] != uuid(1) and copy["version"] == 1
    assert copy["source_type"] == "SHARED" and copy["shared_by"] == "alice"
    assert copy["source_share_id"] == bob_share1
    assert copy["name"] == p1["name"] and copy["note"] == "Tầng 3\0view hồ"

    pulled = sync_pull(bob, "d18-sync-bob", 0)
    assert any(ch["place_id"] == copy["id"] and ch["op"] == "CREATE"
               and ch["place"]["source_type"] == "SHARED"
               for ch in pulled["data"]["changes"])

    saved_again = share_save(bob, "d18-save1-dup", bob_share1)
    assert saved_again["ok"] is True and saved_again["data"]["place"] == copy

    # Bob sửa bản sao độc lập với nguồn của Alice.
    updated_copy = update(bob, "d18-upd-copy", copy["id"], 1, {"note": "Ghi chú riêng của Bob"})["data"]["place"]
    assert updated_copy["version"] == 2 and updated_copy["source_type"] == "SHARED"
    assert get(alice, "d18-check-src", uuid(1))["data"]["place"]["note"] == "Tầng 3\0view hồ"

    # Bob lưu bob_share2 rồi xóa bản sao -> gọi lại SHARE.SAVE trả GONE.
    copy2 = share_save(bob, "d18-save2", bob_share2)["data"]["place"]
    assert delete(bob, "d18-del-copy2", copy2["id"], 1)["ok"] is True
    check_error(share_save(bob, "d18-save2-gone", bob_share2), "GONE")
    assert inbox_ack(bob, "d18-bob-ack2", bob_share2)["ok"] is True

    # Alice hủy bạn với Carol và xóa nguồn uuid(1) -> Carol vẫn xem inbox và SHARE.SAVE thành công.
    assert remove_friend(alice, "d18-unfriend-carol", c["user_id"])["ok"] is True
    assert delete(alice, "d18-del-src1", uuid(1), 1)["ok"] is True
    carol_inb = inbox_list(carol, "d18-carol-inb")
    assert [it["share_id"] for it in carol_inb["data"]["items"]] == [carol_share1]
    carol_copy = share_save(carol, "d18-carol-save", carol_share1)["data"]["place"]
    assert carol_copy["source_type"] == "SHARED" and carol_copy["shared_by"] == "alice"
    assert carol_copy["name"] == "Cà phê Phố Cổ"
    assert inbox_ack(carol, "d18-carol-ack1", carol_share1)["ok"] is True

    # Giới hạn trang 60 KiB của INBOX.LIST (CT-03): chèn 35 share dài vào DB rồi kéo trang.
    big_snap = json.dumps({
        "name": "Quán dài", "address": "Hà Nội", "category": "OTHER", "note": "n" * 1900,
    })
    for idx in range(100, 135):
        pid = uuid(idx)
        db.execute(
            "INSERT INTO places(id,owner_id,name,address,category,note,version,created_at,updated_at,source_type)"
            " VALUES(?,?,?,?,?,?,1,?,?,?)",
            (pid, a["user_id"], "Quán dài", "Hà Nội", "OTHER", "n" * 1900, UTC, UTC, "OWN"),
        )
        db.execute(
            "INSERT INTO shares(sender_id,recipient_id,source_place_id,source_version,snapshot_json,created_at,acked_at)"
            " VALUES(?,?,?,?,?,?,?)",
            (a["user_id"], c["user_id"], pid, 1, big_snap, UTC, UTC),
        )
    db.commit()

    carol.sendall(wire("ct03-page", "INBOX.LIST", {"limit": 50}))
    raw_page = receive(carol)
    assert len(raw_page) <= PAGE_CAP
    parsed_page = json.loads(raw_page.decode("utf-8"))
    assert parsed_page["ok"] is True
    assert 1 <= len(parsed_page["data"]["items"]) < 36
    assert parsed_page["data"]["next_cursor"] is not None

    return copy["id"], bob_share1, carol_copy["id"]


def check_d19_push_and_ack(port, alice, a, dave_info, db):
    # Dave đang OFFLINE -> Alice tạo 3 địa điểm và tag 2 địa điểm đầu khi Dave offline.
    for idx in (301, 302, 303):
        create(alice, f"d19-p-{idx}", {
            "place_id": uuid(idx), "name": f"Điểm {idx}", "address": "Hà Nội",
            "category": "FOOD", "note": f"Ghi chú {idx}",
        })
    s1 = share_tag(alice, "d19-tag-301", uuid(301), 1, [dave_info["user_id"]])["data"]["shares"][0]["share_id"]
    s2 = share_tag(alice, "d19-tag-302", uuid(302), 1, [dave_info["user_id"]])["data"]["shares"][0]["share_id"]

    # 1. Login push trước lệnh list: Dave chỉ login và đọc socket (không gửi INBOX.LIST).
    with connect(port) as dave1:
        resumed = check_login(login(dave1, "d19-dave-login", "dave"), dave_info["user_id"])
        ev1 = recv_json(dave1)
        assert ev1["v"] == 1 and ev1["type"] == "event" and ev1["event"] == "TAGGED_PLACE"
        assert ev1["event_id"] == s1 and ev1["data"]["share_id"] == s1
        assert ev1["data"]["shared_by"] == "alice" and ev1["data"]["place_name"] == "Điểm 301"
        # Mỗi socket chỉ giữ tối đa 1 event chưa ACK -> không đẩy s2 trước khi ACK s1.
        assert_no_frame(dave1)

    # 2. Mất ACK rồi reconnect/resume -> gửi lại đúng cùng event_id = s1.
    with connect(port) as dave2:
        r = resume(dave2, "d19-dave-resume", resumed["token"])
        assert r["ok"] is True
        ev1_retry = recv_json(dave2)
        assert ev1_retry["type"] == "event" and ev1_retry["event_id"] == s1

        # 3. ACK s1 giải phóng slot -> server tự đẩy s2; ACK s1 lần 2 vẫn idempotent OK.
        ack1 = inbox_ack(dave2, "d19-ack-s1", s1)
        assert ack1["ok"] is True and ack1["data"]["event_id"] == s1
        ev2 = recv_json(dave2)
        assert ev2["type"] == "event" and ev2["event_id"] == s2
        ack1_dup = inbox_ack(dave2, "d19-ack-s1-dup", s1)
        assert ack1_dup["ok"] is True and ack1_dup["data"]["event_id"] == s1

        # ACK s2 xong không còn event nào chưa ACK.
        assert inbox_ack(dave2, "d19-ack-s2", s2)["ok"] is True
        assert_no_frame(dave2)

        # 4. Tag lúc Dave đang online + response xen kẽ event.
        s3 = share_tag(alice, "d19-tag-303", uuid(303), 1, [dave_info["user_id"]])["data"]["shares"][0]["share_id"]
        dave2.sendall(wire("d19-interleaved-list", "PLACE.LIST", {}))
        frames = [recv_json(dave2), recv_json(dave2)]
        types = {f["type"]: f for f in frames}
        assert "event" in types and "response" in types
        assert types["event"]["event_id"] == s3 and types["event"]["data"]["place_name"] == "Điểm 303"
        assert types["response"]["request_id"] == "d19-interleaved-list" and types["response"]["ok"] is True

        # 5. Quá 15 giây từ khi gửi hết frame event s3 mà chưa ACK -> server tự đóng socket.
        recv_expect_eof(dave2, timeout=18.0)

    # 6. Reconnect sau timeout 15 giây -> nhận lại đúng s3 và ACK thành công.
    with connect(port) as dave3:
        assert resume(dave3, "d19-resume-after-timeout", resumed["token"])["ok"] is True
        ev3_retry = recv_json(dave3)
        assert ev3_retry["type"] == "event" and ev3_retry["event_id"] == s3
        assert inbox_ack(dave3, "d19-ack-s3", s3)["ok"] is True
        assert_no_frame(dave3)

    return resumed["token"], s1, s2, s3


def run(server_path, db_path):
    with running_server(server_path, error="Event ACK timeout on fd", db_path=db_path) as (port, _):
        with connect(port) as alice, connect(port) as bob, connect(port) as carol, \
                connect(port) as dave_reg, connect(port) as anon, closing(sqlite3.connect(db_path)) as db:
            a = user(alice, "alice")
            b = user(bob, "bob")
            c = user(carol, "carol")
            d = user(dave_reg, "dave")
            make_friends(alice, bob, "bob", "ab")
            make_friends(alice, carol, "carol", "ac")
            make_friends(alice, dave_reg, "dave", "ad")
            # Đóng kết nối dave_reg để Dave offline trước khi kiểm push sau login.
            dave_reg.close()

            bob_copy_id, bob_share1, carol_copy_id = check_d18_inbox_and_save(
                alice, bob, carol, anon, a, b, c, db,
            )
            dave_token, s1, s2, s3 = check_d19_push_and_ack(port, alice, a, d, db)

            # Kiểm tra audit log ghi đủ D18 & D19.
            audit = db.execute("SELECT request_id,user_id,action,result_code FROM activity_log").fetchall()
            assert ("inb-anon", None, "INBOX.LIST", "AUTH_REQUIRED") in audit
            assert ("ack-anon", None, "INBOX.ACK", "AUTH_REQUIRED") in audit
            assert ("save-anon", None, "SHARE.SAVE", "AUTH_REQUIRED") in audit
            assert ("d18-inb-all", b["user_id"], "INBOX.LIST", "OK") in audit
            assert ("d18-save1", b["user_id"], "SHARE.SAVE", "OK") in audit
            assert ("d18-save2-gone", b["user_id"], "SHARE.SAVE", "GONE") in audit
            assert ("d18-save-foreign", c["user_id"], "SHARE.SAVE", "NOT_FOUND") in audit
            assert ("d18-ack-foreign", c["user_id"], "INBOX.ACK", "NOT_FOUND") in audit
            assert ("d19-ack-s1", d["user_id"], "INBOX.ACK", "OK") in audit
            assert ("d19-ack-s1-dup", d["user_id"], "INBOX.ACK", "OK") in audit

    # Sau restart server:
    # - Bản sao SHARED của Bob và Carol vẫn còn nguyên provenance.
    # - Dave login lại KHÔNG nhận push lại s1/s2/s3 đã ACK, nhưng INBOX.LIST vẫn truy vấn được.
    with running_server(server_path, db_path=db_path) as (port, _):
        with connect(port) as bob, connect(port) as dave:
            check_login(login(bob, "restart-bob", "bob"), b["user_id"])
            assert_no_frame(bob)
            persisted = get(bob, "restart-bob-get", bob_copy_id)["data"]["place"]
            assert persisted["source_type"] == "SHARED" and persisted["shared_by"] == "alice"
            assert persisted["source_share_id"] == bob_share1 and persisted["version"] == 2

            assert resume(dave, "restart-dave-resume", dave_token)["ok"] is True
            assert_no_frame(dave)
            inb_all = inbox_list(dave, "restart-dave-inb")
            assert [it["share_id"] for it in inb_all["data"]["items"]] == [s1, s2, s3]
            assert all(it["acked_at"] is not None for it in inb_all["data"]["items"])
            inb_unacked = inbox_list(dave, "restart-dave-unacked", {"unacked_only": True})
            assert inb_unacked["data"]["items"] == []
            assert carol_copy_id != bob_copy_id


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-inbox-push-") as temp_dir:
        run(sys.argv[1], Path(temp_dir) / "places.db")
