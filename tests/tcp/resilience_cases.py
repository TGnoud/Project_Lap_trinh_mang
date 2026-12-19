"""D23/W4: Production TCP resilience tests — slow/split/coalesced clients, timeouts, RST/FD bounds, and full multi-domain restart recovery."""

import json
import socket
import struct
import sys
import tempfile
import time
from pathlib import Path

from account_cases import PASSWORD, check_error, wire
from friend_cases import list_friends, respond_request, send_request
from inbox_push_cases import assert_no_frame, inbox_ack, inbox_list, recv_json, share_save, sync_pull
from place_cases import create, delete, get, listing, request, update, user, uuid
from poll_cases import fd_count, wait_for_fds
from session_cases import check_login, connect, login, resume
from share_cases import share_tag
from socket_demo import assert_ping, receive, running_server


def recv_response(sock, expected_req_id):
    raw = receive(sock)
    msg = json.loads(raw.decode("utf-8"))
    assert msg["v"] == 1 and msg["type"] == "response"
    assert msg["request_id"] == expected_req_id, (expected_req_id, msg)
    return msg


def slow_timeout_and_fd_limits(server_path, db_path):
    with running_server(server_path, error="Auth timeout", db_path=db_path,
                        forbidden_output=(PASSWORD,)) as (port, server):
        baseline = fd_count(server)

        with connect(port) as alice, connect(port) as trickler, connect(port) as coalesced:
            a = user(alice, "alice")
            assert resume(trickler, "tr-res", a["token"])["ok"] is True
            assert resume(coalesced, "co-res", a["token"])["ok"] is True

            # 1. Start an unauthenticated idle socket (AUTH_IDLE_TIMEOUT_MS = 15s)
            #    and an authenticated partial-frame socket (RX_TIMEOUT_MS = 10s) concurrently.
            idle_anon = connect(port, timeout=20)
            partial_auth = connect(port, timeout=16)
            assert resume(partial_auth, "pa-res", a["token"])["ok"] is True

            started = time.monotonic()
            half_frame = wire("pa-half", "PLACE.LIST", {})
            partial_auth.sendall(half_frame[:-3])

            # 2. Slow trickling client sends a full PLACE.CREATE frame split into tiny chunks.
            p_split = uuid(1)
            split_wire = wire("tr-create", "PLACE.CREATE", {
                "place_id": p_split, "name": "Quán Tách Byte", "address": "12 Lý Thường Kiệt",
                "category": "COFFEE", "note": "Gửi từng mảnh nhỏ",
            })
            for i in range(0, len(split_wire), 3):
                trickler.sendall(split_wire[i : i + 3])
                time.sleep(0.002)
            assert recv_response(trickler, "tr-create")["ok"] is True

            # 3. Coalesced client sends 3 distinct business frames in one TCP write.
            batch = (
                wire("co-list", "PLACE.LIST", {})
                + wire("co-get", "PLACE.GET", {"place_id": p_split})
                + wire("co-ping", "PING", {})
            )
            coalesced.sendall(batch)
            assert recv_response(coalesced, "co-list")["ok"] is True
            assert recv_response(coalesced, "co-get")["data"]["place"]["name"] == "Quán Tách Byte"
            assert_ping(coalesced, "co-ping")

            # 4. Seed 25 large places, then have a slow-reading socket (4 KiB RCVBUF) request
            #    a large PLACE.LIST without reading immediately while fast client keeps working.
            big_note = "N" * 1800
            for idx in range(2, 27):
                assert create(alice, f"seed-{idx}", {
                    "place_id": uuid(idx), "name": f"Quán {idx}", "address": "Hà Nội",
                    "category": "FOOD", "note": big_note,
                })["ok"] is True

            slow_reader = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            slow_reader.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            slow_reader.settimeout(8)
            slow_reader.connect(("127.0.0.1", port))
            assert resume(slow_reader, "sr-res", a["token"])["ok"] is True
            slow_reader.sendall(wire("sr-list", "PLACE.LIST", {"limit": 50}))
            slow_reader.sendall(wire("sr-sync", "SYNC.PULL", {"cursor": 0, "limit": 50}))

            # Fast client executes multiple operations rapidly while slow_reader is paused.
            t_fast = time.monotonic()
            for k in range(5):
                assert get(alice, f"fast-get-{k}", p_split)["ok"] is True
            assert time.monotonic() - t_fast < 2.0

            # Slow reader drains both large responses completely intact in order.
            sr_list = recv_response(slow_reader, "sr-list")
            sr_sync = recv_response(slow_reader, "sr-sync")
            assert sr_list["ok"] is True and len(sr_list["data"]["items"]) > 0
            assert sr_sync["ok"] is True and len(sr_sync["data"]["changes"]) > 0
            slow_reader.close()

            # 5. Abrupt client reset (SO_LINGER 1,0 -> TCP RST) mid-stream must not crash or leak FDs.
            rst_sock = connect(port)
            rst_sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            rst_sock.sendall(wire("rst-ping", "PING", {})[:6])
            rst_sock.close()
            assert get(alice, "post-rst-get", p_split)["ok"] is True

            # 6. Wait for RX timeout (~10s) on partial_auth, then Auth idle timeout (~15s) on idle_anon.
            assert partial_auth.recv(1) == b""
            rx_elapsed = time.monotonic() - started
            assert rx_elapsed >= 9.5, rx_elapsed
            partial_auth.close()

            # Authenticated fast client stays completely alive past 15s (not evicted by auth_deadline).
            assert idle_anon.recv(1) == b""
            auth_elapsed = time.monotonic() - started
            assert auth_elapsed >= 14.5, auth_elapsed
            idle_anon.close()

            assert get(alice, "alive-after-timeouts", p_split)["ok"] is True

        # After closing all client sockets, server FD count must return strictly to baseline.
        wait_for_fds(server, baseline, 5)


def full_restart_recovery(server_path, db_path):
    p1, p2, p3 = uuid(101), uuid(102), uuid(103)

    # Phase 1: Populate full multi-domain state across auth, places, sync, friends, shares, inbox, ACK.
    with running_server(server_path, db_path=db_path, forbidden_output=(PASSWORD,)) as (port, server):
        baseline = fd_count(server)
        with connect(port) as alice, connect(port) as alice_revoked, connect(port) as bob:
            a = user(alice, "alice")
            a2 = check_login(login(alice_revoked, "a2-login", "alice", PASSWORD), a["user_id"])
            b = user(bob, "bob")

            assert create(alice, "r-c1", {
                "place_id": p1, "name": "Bún Đậu", "address": "Phố Cổ", "category": "FOOD", "note": "v1",
            })["ok"] is True
            assert update(alice, "r-u1", p1, 1, {"note": "v2-persisted"})["ok"] is True
            assert create(alice, "r-c2", {
                "place_id": p2, "name": "Sẽ Xóa", "address": "HN", "category": "OTHER", "note": "",
            })["ok"] is True
            assert delete(alice, "r-d2", p2, 1)["ok"] is True
            assert create(alice, "r-c3", {
                "place_id": p3, "name": "Rạp Quốc Gia", "address": "Láng Hạ", "category": "CINEMA", "note": "",
            })["ok"] is True

            sync_before = sync_pull(alice, "r-sync-before", 0, 50)["data"]
            last_cursor = sync_before["next_cursor"]
            assert sync_before["has_more"] is False and last_cursor >= 4

            req_id = send_request(alice, "r-fr", "bob")["data"]["request"]["id"]
            assert respond_request(bob, "r-fresp", req_id, "ACCEPT")["ok"] is True

            # Tag p1 -> Bob ACKs & saves SHARED copy.
            s1 = share_tag(alice, "r-tag-1", p1, 2, [b["user_id"]])["data"]["shares"][0]["share_id"]
            assert recv_json(bob)["event_id"] == s1
            assert inbox_ack(bob, "r-ack-1", s1)["ok"] is True
            saved = share_save(bob, "r-save-1", s1)["data"]["place"]
            saved_id = saved["id"]
            assert saved["source_type"] == "SHARED" and saved["shared_by"] == "alice"

            # Tag p3 -> Leave s2 UNACKED before server restart (close Bob cleanly without ACK).
            bob.close()
            s2 = share_tag(alice, "r-tag-2", p3, 1, [b["user_id"]])["data"]["shares"][0]["share_id"]

            # Revoke alice's second session while keeping primary session active.
            assert request(alice_revoked, "r-logout-a2", "AUTH.LOGOUT", {})["ok"] is True
            assert alice_revoked.recv(1) == b""
        wait_for_fds(server, baseline, 5)

    # Phase 2: Fresh server process on the exact same DB — verify complete state & push recovery.
    with running_server(server_path, db_path=db_path, forbidden_output=(PASSWORD,)) as (port, server):
        baseline = fd_count(server)
        with connect(port) as alice, connect(port) as revoked, connect(port) as bob:
            assert resume(alice, "post-a1", a["token"])["ok"] is True
            check_error(resume(revoked, "post-a2", a2["token"]), "SESSION_REVOKED")

            # Places, version, tombstone, sync cursor and friendship survive restart intact.
            g1 = get(alice, "post-g1", p1)["data"]["place"]
            assert g1["version"] == 2 and g1["note"] == "v2-persisted"
            check_error(get(alice, "post-g2", p2), "NOT_FOUND")
            assert listing(alice, "post-list")["items"]
            sync_after = sync_pull(alice, "post-sync", last_cursor, 50)["data"]
            assert sync_after == {"changes": [], "next_cursor": last_cursor, "has_more": False}
            friends_after = list_friends(alice, "post-friends")["data"]["items"]
            assert [f["user_id"] for f in friends_after] == [b["user_id"]]

            # Bob resumes -> automatically receives push ONLY for unacked s2 (never re-pushes acked s1).
            assert resume(bob, "post-bob", b["token"])["ok"] is True
            pushed = recv_json(bob)
            assert pushed["type"] == "event" and pushed["event"] == "TAGGED_PLACE"
            assert pushed["event_id"] == s2
            assert inbox_ack(bob, "post-ack-s2", s2)["ok"] is True
            assert_no_frame(bob)

            inbox = inbox_list(bob, "post-inbox")["data"]["items"]
            assert [item["share_id"] for item in inbox] == [s1, s2]
            assert all(item["acked_at"] is not None for item in inbox)

            bob_saved = get(bob, "post-bob-saved", saved_id)["data"]["place"]
            assert bob_saved["source_type"] == "SHARED" and bob_saved["shared_by"] == "alice"
            assert share_save(bob, "post-save-dup", s1)["data"]["place"]["id"] == saved_id

        wait_for_fds(server, baseline, 5)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-d23-") as temp_dir:
        root = Path(temp_dir)
        slow_timeout_and_fd_limits(sys.argv[1], root / "limits.db")
        full_restart_recovery(sys.argv[1], root / "restart.db")
