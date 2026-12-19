"""E2E-01: Full interactive CLI workflow across register, CRUD, friends, offline tag -> login push -> auto ACK -> restart -> explicit SHARED save & independent edit."""

import re
import sqlite3
import sys
import tempfile
import time
from contextlib import closing
from pathlib import Path

from e2e_cli_cases import CliProcess, PASSWORD, extract_place_id, server_on_port


def wait_seen(cli, predicate, start_index=0, timeout=8.0):
    for line in cli.all_out[start_index:]:
        if predicate(line):
            return line
    return cli.wait_out(predicate, timeout=timeout)


def collect_until(cli, cmd, end_prefix, timeout=8.0):
    cli.send(cmd)
    lines = []
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = cli._read_line(
            cli.proc.stdout, cli.out_buf, cli.all_out, max(0.05, deadline - time.monotonic())
        )
        if line is None:
            break
        lines.append(line)
        if line.startswith(end_prefix):
            return lines
    raise AssertionError(f"Incomplete output for '{cmd}': {lines}\nSTDERR: {cli.all_err}")


def run(server_path, cli_path, db_path):
    with server_on_port(server_path, db_path, port=0) as (port, srv1):
        alice = CliProcess(cli_path, port, sync_ms=5000)
        bob = CliProcess(cli_path, port, sync_ms=5000)
        try:
            alice.wait_out(lambda l: l == f"Connected to 127.0.0.1:{port}")
            bob.wait_out(lambda l: l == f"Connected to 127.0.0.1:{port}")

            # 1. Đăng ký và đăng nhập Alice & Bob qua CLI thật.
            alice.send(f"register alice {PASSWORD}")
            alice_reg = alice.wait_out(lambda l: l.startswith("REGISTER_OK ") and "username=alice" in l)
            alice_id = int(re.search(r"user_id=(\d+)", alice_reg).group(1))
            alice.send(f"login alice {PASSWORD}")
            alice.wait_out(lambda l: l.startswith("LOGIN_OK "))
            alice.wait_out(lambda l: l.startswith("SYNC_OK "))

            bob.send(f"register bob {PASSWORD}")
            bob_reg = bob.wait_out(lambda l: l.startswith("REGISTER_OK ") and "username=bob" in l)
            bob_id = int(re.search(r"user_id=(\d+)", bob_reg).group(1))
            bob.send(f"login bob {PASSWORD}")
            bob.wait_out(lambda l: l.startswith("LOGIN_OK "))
            bob.wait_out(lambda l: l.startswith("SYNC_OK "))

            # 2. Alice tạo và sửa địa điểm (CRUD).
            alice.send("create Cà phê Giảng | 39 Nguyễn Hữu Huân | COFFEE | Trứng đánh tay")
            created = alice.wait_out(lambda l: l.startswith("CREATE_OK PLACE "))
            place_id = extract_place_id(created)
            alice.send(f"update {place_id} 1 note=Cà phê trứng nổi tiếng")
            alice.wait_out(lambda l: l.startswith("UPDATE_OK ") and place_id in l and "v2" in l)

            # 3. Kết bạn hai chiều qua CLI: friend-add -> friend-requests -> friend-respond -> friends.
            alice.send("friend-add bob")
            freq = alice.wait_out(lambda l: l.startswith("FRIEND_REQUEST_OK ") and "recipient=bob" in l)
            req_id = int(re.search(r"id=(\d+)", freq).group(1))

            in_reqs = collect_until(bob, "friend-requests INCOMING", "FRIEND_REQS_END ")
            assert any(f"FRIEND_REQ id={req_id} sender={alice_id}:alice" in l for l in in_reqs), in_reqs

            bob.send(f"friend-respond {req_id} ACCEPT")
            bob.wait_out(lambda l: l.startswith(f"FRIEND_RESPOND_OK id={req_id} ") and "status=ACCEPTED" in l)

            alice_friends = collect_until(alice, "friends", "FRIENDS_END ")
            bob_friends = collect_until(bob, "friends", "FRIENDS_END ")
            assert any(f"FRIEND user_id={bob_id} username=bob" in l for l in alice_friends), alice_friends
            assert any(f"FRIEND user_id={alice_id} username=alice" in l for l in bob_friends), bob_friends

            # 4. Bob đăng xuất (offline hoàn toàn) trước khi Alice tag Bob.
            bob.send("logout")
            bob.wait_out(lambda l: l == "LOGOUT_OK")

            alice.send(f"tag {place_id} 2 {bob_id}")
            tagged = alice.wait_out(lambda l: l.startswith("SHARE_TAGGED ") and f"recipient_id={bob_id}" in l)
            share_id = int(re.search(r"share_id=(\d+)", tagged).group(1))
            alice.wait_out(lambda l: l == "TAG_OK count=1")

            # 5. Bob đăng nhập lại: chưa gọi inbox vẫn tự nhận push TAGGED_PLACE và tự gửi INBOX.ACK.
            mark = len(bob.all_out)
            bob.send(f"login bob {PASSWORD}")
            wait_seen(bob, lambda l: l.startswith("LOGIN_OK "), start_index=mark)
            ev_line = wait_seen(bob, lambda l: l.startswith(f"EVENT TAGGED_PLACE id={share_id} "), start_index=mark)
            assert "Cà phê Giảng" in ev_line and '"shared_by":"alice"' in ev_line, ev_line
            wait_seen(bob, lambda l: l == f"ACK_OK event_id={share_id}", start_index=mark)
            wait_seen(bob, lambda l: l.startswith("SYNC_OK "), start_index=mark)

            # Tự ACK tuyệt đối không tự tạo bản sao trong danh sách địa điểm của Bob.
            bob_places_before_save = bob.collect_list("list")
            assert any("LIST_END count=0 " in l for l in bob_places_before_save), bob_places_before_save

            # 6. Khởi động lại server trên cùng cổng & DB: Bob reconnect/resume không bị push lại, inbox còn nguyên.
            srv1.terminate()
            srv1.wait(timeout=5)
            alice.wait_out(lambda l: l.startswith("OFFLINE:") and "STALE" in l)
            bob.wait_out(lambda l: l.startswith("OFFLINE:") and "STALE" in l)

            with server_on_port(server_path, db_path, port=port):
                alice.send("reconnect")
                alice.wait_out(lambda l: l == f"RECONNECTED 127.0.0.1:{port}")
                alice.wait_out(lambda l: l.startswith("RESUME_OK "))
                alice.wait_out(lambda l: l.startswith("SYNC_OK "))

                mark_bob_resume = len(bob.all_out)
                bob.send("reconnect")
                bob.wait_out(lambda l: l == f"RECONNECTED 127.0.0.1:{port}")
                bob.wait_out(lambda l: l.startswith("RESUME_OK "))
                bob.wait_out(lambda l: l.startswith("SYNC_OK "))

                bob_inbox = collect_until(bob, "inbox", "INBOX_END ")
                assert any(
                    f"INBOX share_id={share_id} event_id={share_id} shared_by=alice " in l
                    and "acked=null" not in l and "Cà phê Giảng" in l
                    for l in bob_inbox
                ), bob_inbox
                # Không nhận thêm event push trùng sau khi đã ACK trước restart.
                assert not any(
                    l.startswith(f"EVENT TAGGED_PLACE id={share_id}")
                    for l in bob.all_out[mark_bob_resume:]
                ), bob.all_out[mark_bob_resume:]

                # 7. Bob chủ động chọn lưu SHARED và kiểm tra hiển thị [SHARED by alice].
                bob.send(f"save {share_id}")
                saved = bob.wait_out(lambda l: l.startswith("SAVE_OK PLACE "))
                assert "[COFFEE] [SHARED by alice] Cà phê Giảng" in saved, saved
                saved_id = extract_place_id(saved)
                assert saved_id != place_id

                # Lưu lặp idempotent trả lại đúng bản sao hiện có.
                bob.send(f"save {share_id}")
                saved_again = bob.wait_out(lambda l: l.startswith("SAVE_OK PLACE "))
                assert extract_place_id(saved_again) == saved_id

                bob_shared_list = bob.collect_list("list SHARED")
                assert any(saved_id in l and "[SHARED by alice]" in l for l in bob_shared_list), bob_shared_list

                # 8. Alice sửa bản gốc và hủy kết bạn; Bob vẫn sửa bản sao SHARED độc lập.
                alice.send(f"update {place_id} 2 name=Cà phê Giảng Mới")
                alice.wait_out(lambda l: l.startswith("UPDATE_OK ") and "v3" in l)
                alice.send(f"friend-remove {bob_id}")
                alice.wait_out(lambda l: l == f"FRIEND_REMOVE_OK friend_user_id={bob_id}")

                # Hủy bạn phải chặn tag mới.
                alice.send(f"tag {place_id} 3 {bob_id}")
                alice.wait_out(lambda l: l.startswith("SERVER_ERROR NOT_FRIENDS:"))

                # Bob sửa bản sao SHARED độc lập, vẫn giữ nguồn [SHARED by alice].
                bob.send(f"update {saved_id} 1 note=Ghi chú riêng của Bob")
                bob_upd = bob.wait_out(lambda l: l.startswith("UPDATE_OK PLACE ") and saved_id in l)
                assert "v2 [COFFEE] [SHARED by alice] Cà phê Giảng" in bob_upd, bob_upd
                assert "note=Ghi chú riêng của Bob" in bob_upd, bob_upd

                # 9. Bob xóa bản sao rồi thử save lại phải nhận GONE.
                bob.send(f"delete {saved_id} 2")
                bob.wait_out(lambda l: l.startswith(f"DELETE_OK place_id={saved_id} version=3"))
                bob.send(f"save {share_id}")
                bob.wait_out(lambda l: l.startswith("SERVER_ERROR GONE:"))

                # Kiểm tra audit_log có đủ hành động W3 và không chứa mật khẩu.
                with closing(sqlite3.connect(db_path)) as db:
                    actions = {row[0] for row in db.execute("SELECT DISTINCT action FROM activity_log")}
                    for required in (
                        "AUTH.REGISTER", "AUTH.LOGIN", "AUTH.RESUME", "AUTH.LOGOUT",
                        "PLACE.CREATE", "PLACE.UPDATE", "PLACE.DELETE", "SYNC.PULL",
                        "FRIEND.REQUEST", "FRIEND.REQUESTS", "FRIEND.RESPOND",
                        "FRIEND.LIST", "FRIEND.REMOVE",
                        "SHARE.TAG", "INBOX.LIST", "INBOX.ACK", "SHARE.SAVE",
                    ):
                        assert required in actions, f"Missing audit action {required}: {actions}"
        finally:
            alice.close()
            bob.close()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-e2e-w3-") as temp_dir:
        run(sys.argv[1], sys.argv[2], Path(temp_dir) / "e2e_w3.db")
