"""CT-02: Full protocol v1 contract verification for all 21 commands (C01-C21)."""

import json
import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from account_cases import PASSWORD, check_error, check_profile, registration, reply, wire
from inbox_push_cases import recv_json
from place_cases import request, uuid
from session_cases import check_login, connect, login, resume
from socket_demo import encode, receive, running_server


AUTH_COMMANDS = [
    ("AUTH.LOGOUT", {}),
    ("ACCOUNT.ME", {}),
    ("PLACE.LIST", {}),
    ("PLACE.GET", {"place_id": uuid(1)}),
    ("PLACE.CREATE", {"place_id": uuid(1), "name": "N", "address": "A", "category": "FOOD"}),
    ("PLACE.UPDATE", {"place_id": uuid(1), "expected_version": 1, "patch": {"note": "x"}}),
    ("PLACE.DELETE", {"place_id": uuid(1), "expected_version": 1}),
    ("SYNC.PULL", {"cursor": 0}),
    ("FRIEND.REQUEST", {"username": "bob"}),
    ("FRIEND.REQUESTS", {"direction": "INCOMING"}),
    ("FRIEND.RESPOND", {"friend_request_id": 1, "decision": "ACCEPT"}),
    ("FRIEND.REMOVE", {"friend_user_id": 1}),
    ("FRIEND.LIST", {}),
    ("SHARE.TAG", {"place_id": uuid(1), "expected_version": 1, "recipient_ids": [1]}),
    ("INBOX.LIST", {}),
    ("INBOX.ACK", {"event_id": 1}),
    ("SHARE.SAVE", {"share_id": 1}),
]


def db_snapshot(db):
    tables = (
        "users", "sessions", "places", "friend_requests",
        "friendships", "shares", "change_log",
    )
    counts = tuple(db.execute(f"SELECT count(*) FROM {t}").fetchone()[0] for t in tables)
    place_state = tuple(
        db.execute("SELECT id,version,deleted_at FROM places ORDER BY id").fetchall()
    )
    return counts, place_state


def raw_call(sock, obj):
    sock.sendall(encode(json.dumps(obj, separators=(",", ":")).encode("utf-8")))
    return json.loads(receive(sock).decode("utf-8"))


def assert_no_side_effect(db, fn):
    before = db_snapshot(db)
    result = fn()
    assert db_snapshot(db) == before, "Error response caused unexpected DB side effect"
    return result


def run(server_path, db_path):
    with running_server(server_path, db_path=db_path, forbidden_output=(PASSWORD,)) as (port, _):
        with connect(port) as alice, connect(port) as alice2, connect(port) as bob, \
                connect(port) as carol, connect(port) as anon, closing(sqlite3.connect(db_path)) as db:
            # Envelope-level contract errors (zero side effects)
            r = assert_no_side_effect(db, lambda: raw_call(anon, {
                "v": 2, "type": "request", "request_id": "ct-ver", "command": "PING", "payload": {},
            }))
            assert r["request_id"] == "ct-ver"
            check_error(r, "UNSUPPORTED_VERSION")

            r = assert_no_side_effect(db, lambda: raw_call(anon, {
                "v": 1, "type": "request", "request_id": "ct-unk", "command": "NO.SUCH", "payload": {},
            }))
            assert r["request_id"] == "ct-unk"
            check_error(r, "UNKNOWN_COMMAND")

            r = assert_no_side_effect(db, lambda: raw_call(anon, {
                "v": 1, "type": "request", "request_id": "ct-env", "command": "PING", "payload": [],
            }))
            assert r["request_id"] == "ct-env"
            check_error(r, "INVALID_REQUEST")

            # C01 PING: bad payload vs valid payload
            check_error(assert_no_side_effect(
                db, lambda: request(anon, "c01-bad", "PING", {"extra": 1})
            ), "VALIDATION_ERROR")
            ping_ok = request(anon, "c01-ok", "PING", {})
            assert ping_ok["ok"] is True and set(ping_ok["data"].keys()) == {"server_time"}

            # Auth guard across ALL 17 authenticated commands (C05-C21)
            for idx, (cmd, payload) in enumerate(AUTH_COMMANDS):
                resp = assert_no_side_effect(
                    db, lambda c=cmd, p=payload, i=idx: request(anon, f"auth-guard-{i}", c, p)
                )
                check_error(resp, "AUTH_REQUIRED")

            # C02 AUTH.REGISTER
            check_error(assert_no_side_effect(
                db, lambda: request(anon, "c02-bad", "AUTH.REGISTER", {"username": "ab"})
            ), "VALIDATION_ERROR")
            alice.sendall(registration("c02-a", "alice"))
            a_id = check_profile(reply(alice, "c02-a"), "alice")["user_id"]
            bob.sendall(registration("c02-b", "bob"))
            b_id = check_profile(reply(bob, "c02-b"), "bob")["user_id"]
            carol.sendall(registration("c02-c", "carol"))
            c_id = check_profile(reply(carol, "c02-c"), "carol")["user_id"]
            check_error(assert_no_side_effect(
                db, lambda: request(anon, "c02-dup", "AUTH.REGISTER",
                                    {"username": "alice", "password": PASSWORD})
            ), "USER_EXISTS")

            # C03 AUTH.LOGIN
            check_error(assert_no_side_effect(
                db, lambda: request(anon, "c03-bad", "AUTH.LOGIN", {})
            ), "VALIDATION_ERROR")
            a_sess = check_login(login(alice, "c03-a", "alice", PASSWORD), a_id)
            check_login(login(bob, "c03-b", "bob", PASSWORD), b_id)
            check_login(login(carol, "c03-c", "carol", PASSWORD), c_id)
            # Logged-in socket cannot call REGISTER / LOGIN / RESUME
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c02-state", "AUTH.REGISTER",
                                    {"username": "dave", "password": PASSWORD})
            ), "INVALID_STATE")
            check_error(assert_no_side_effect(
                db, lambda: login(alice, "c03-state", "alice", PASSWORD)
            ), "INVALID_STATE")
            check_error(assert_no_side_effect(
                db, lambda: resume(alice, "c04-state", a_sess["token"])
            ), "INVALID_STATE")

            # C04 AUTH.RESUME
            check_error(assert_no_side_effect(
                db, lambda: resume(anon, "c04-bad", "not-hex")
            ), "VALIDATION_ERROR")
            res_ok = resume(alice2, "c04-ok", a_sess["token"])
            assert res_ok["ok"] is True and set(res_ok["data"].keys()) == {"user_id", "expires_at"}

            # C06 ACCOUNT.ME
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c06-bad", "ACCOUNT.ME", {"extra": 1})
            ), "VALIDATION_ERROR")
            me_ok = request(alice, "c06-ok", "ACCOUNT.ME", {})
            assert me_ok["ok"] is True and set(me_ok["data"].keys()) == {"user_id", "username", "created_at"}

            # C09 PLACE.CREATE
            p1 = uuid(1)
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c09-bad", "PLACE.CREATE", {"place_id": "bad"})
            ), "VALIDATION_ERROR")
            cr_ok = request(alice, "c09-ok", "PLACE.CREATE", {
                "place_id": p1, "name": "Quán Hợp Đồng", "address": "HN",
                "category": "COFFEE", "note": "v1",
            })
            assert cr_ok["ok"] is True and set(cr_ok["data"].keys()) == {"place"}
            assert cr_ok["data"]["place"]["version"] == 1
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c09-dup", "PLACE.CREATE", {
                    "place_id": p1, "name": "Dup", "address": "HN", "category": "FOOD",
                })
            ), "ID_CONFLICT")

            # C07 PLACE.LIST
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c07-bad", "PLACE.LIST", {"limit": 0})
            ), "VALIDATION_ERROR")
            ls_ok = request(alice, "c07-ok", "PLACE.LIST", {})
            assert ls_ok["ok"] is True and set(ls_ok["data"].keys()) == {"items", "next_cursor"}

            # C08 PLACE.GET
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c08-bad", "PLACE.GET", {"place_id": "bad"})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c08-acl", "PLACE.GET", {"place_id": p1})
            ), "NOT_FOUND")
            gt_ok = request(alice, "c08-ok", "PLACE.GET", {"place_id": p1})
            assert gt_ok["ok"] is True and set(gt_ok["data"].keys()) == {"place"}

            # C10 PLACE.UPDATE
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c10-bad", "PLACE.UPDATE", {"place_id": p1})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c10-acl", "PLACE.UPDATE", {
                    "place_id": p1, "expected_version": 1, "patch": {"note": "hack"},
                })
            ), "NOT_FOUND")
            upd_ok = request(alice, "c10-ok", "PLACE.UPDATE", {
                "place_id": p1, "expected_version": 1, "patch": {"note": "v2"},
            })
            assert upd_ok["ok"] is True and upd_ok["data"]["place"]["version"] == 2
            conflict = assert_no_side_effect(
                db, lambda: request(alice, "c10-conf", "PLACE.UPDATE", {
                    "place_id": p1, "expected_version": 1, "patch": {"note": "stale"},
                })
            )
            check_error(conflict, "CONFLICT")
            assert conflict["error"]["current_version"] == 2

            # C12 SYNC.PULL
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c12-bad", "SYNC.PULL", {"cursor": -1})
            ), "VALIDATION_ERROR")
            sy_ok = request(alice, "c12-ok", "SYNC.PULL", {"cursor": 0})
            assert sy_ok["ok"] is True and set(sy_ok["data"].keys()) == {"changes", "next_cursor", "has_more"}

            # C13 FRIEND.REQUEST
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c13-bad", "FRIEND.REQUEST", {})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c13-self", "FRIEND.REQUEST", {"username": "alice"})
            ), "VALIDATION_ERROR")
            fr_ok = request(alice, "c13-ok", "FRIEND.REQUEST", {"username": "bob"})
            assert fr_ok["ok"] is True and set(fr_ok["data"].keys()) == {"request"}
            req_id = fr_ok["data"]["request"]["id"]
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c13-dup", "FRIEND.REQUEST", {"username": "bob"})
            ), "REQUEST_PENDING")

            # C14 FRIEND.REQUESTS
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c14-bad", "FRIEND.REQUESTS", {"direction": "ALL"})
            ), "VALIDATION_ERROR")
            frs_ok = request(bob, "c14-ok", "FRIEND.REQUESTS", {"direction": "INCOMING"})
            assert frs_ok["ok"] is True and set(frs_ok["data"].keys()) == {"items", "next_cursor"}

            # C15 FRIEND.RESPOND
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c15-bad", "FRIEND.RESPOND", {"friend_request_id": 0})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c15-acl", "FRIEND.RESPOND",
                                    {"friend_request_id": req_id, "decision": "ACCEPT"})
            ), "NOT_FOUND")
            resp_ok = request(bob, "c15-ok", "FRIEND.RESPOND",
                              {"friend_request_id": req_id, "decision": "ACCEPT"})
            assert resp_ok["ok"] is True and resp_ok["data"]["request"]["status"] == "ACCEPTED"
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c15-again", "FRIEND.RESPOND",
                                    {"friend_request_id": req_id, "decision": "REJECT"})
            ), "INVALID_TRANSITION")
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c13-already", "FRIEND.REQUEST", {"username": "bob"})
            ), "ALREADY_FRIENDS")

            # C17 FRIEND.LIST
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c17-bad", "FRIEND.LIST", {"limit": 51})
            ), "VALIDATION_ERROR")
            fl_ok = request(alice, "c17-ok", "FRIEND.LIST", {})
            assert fl_ok["ok"] is True and set(fl_ok["data"].keys()) == {"items", "next_cursor"}

            # C18 SHARE.TAG
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c18-bad", "SHARE.TAG",
                                    {"place_id": p1, "expected_version": 2, "recipient_ids": []})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c18-acl", "SHARE.TAG",
                                    {"place_id": p1, "expected_version": 2, "recipient_ids": [a_id]})
            ), "NOT_FOUND")
            tag_conf = assert_no_side_effect(
                db, lambda: request(alice, "c18-conf", "SHARE.TAG",
                                    {"place_id": p1, "expected_version": 1, "recipient_ids": [b_id]})
            )
            check_error(tag_conf, "CONFLICT")
            assert tag_conf["error"]["current_version"] == 2
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c18-batch-bad", "SHARE.TAG",
                                    {"place_id": p1, "expected_version": 2, "recipient_ids": [b_id, c_id]})
            ), "NOT_FRIENDS")
            tag_ok = request(alice, "c18-ok", "SHARE.TAG",
                             {"place_id": p1, "expected_version": 2, "recipient_ids": [b_id]})
            assert tag_ok["ok"] is True and set(tag_ok["data"].keys()) == {"shares"}
            share_id = tag_ok["data"]["shares"][0]["share_id"]
            ev = recv_json(bob)
            assert ev["type"] == "event" and ev["event"] == "TAGGED_PLACE" and ev["event_id"] == share_id

            # C19 INBOX.LIST
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c19-bad", "INBOX.LIST", {"unacked_only": "yes"})
            ), "VALIDATION_ERROR")
            inb_ok = request(bob, "c19-ok", "INBOX.LIST", {})
            assert inb_ok["ok"] is True and set(inb_ok["data"].keys()) == {"items", "next_cursor"}

            # C20 INBOX.ACK
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c20-bad", "INBOX.ACK", {"event_id": 0})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(carol, "c20-acl", "INBOX.ACK", {"event_id": share_id})
            ), "NOT_FOUND")
            ack_ok = request(bob, "c20-ok", "INBOX.ACK", {"event_id": share_id})
            assert ack_ok["ok"] is True and ack_ok["data"] == {"event_id": share_id}

            # C21 SHARE.SAVE (valid, idempotent, ACL, GONE after delete)
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c21-bad", "SHARE.SAVE", {"share_id": 0})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(carol, "c21-acl", "SHARE.SAVE", {"share_id": share_id})
            ), "NOT_FOUND")
            sv_ok = request(bob, "c21-ok", "SHARE.SAVE", {"share_id": share_id})
            assert sv_ok["ok"] is True and set(sv_ok["data"].keys()) == {"place"}
            saved_place = sv_ok["data"]["place"]
            assert saved_place["source_type"] == "SHARED" and saved_place["shared_by"] == "alice"
            sv_dup = request(bob, "c21-dup", "SHARE.SAVE", {"share_id": share_id})
            assert sv_dup["ok"] is True and sv_dup["data"]["place"]["id"] == saved_place["id"]
            assert request(bob, "c11-bob-del", "PLACE.DELETE",
                           {"place_id": saved_place["id"], "expected_version": 1})["ok"] is True
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c21-gone", "SHARE.SAVE", {"share_id": share_id})
            ), "GONE")

            # C16 FRIEND.REMOVE
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c16-bad", "FRIEND.REMOVE", {"friend_user_id": 0})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c16-notf", "FRIEND.REMOVE", {"friend_user_id": c_id})
            ), "NOT_FRIENDS")
            rm_ok = request(alice, "c16-ok", "FRIEND.REMOVE", {"friend_user_id": b_id})
            assert rm_ok["ok"] is True and rm_ok["data"] == {"friend_user_id": b_id, "removed": True}

            # C11 PLACE.DELETE
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c11-bad", "PLACE.DELETE", {"place_id": "bad"})
            ), "VALIDATION_ERROR")
            check_error(assert_no_side_effect(
                db, lambda: request(bob, "c11-acl", "PLACE.DELETE",
                                    {"place_id": p1, "expected_version": 2})
            ), "NOT_FOUND")
            del_conf = assert_no_side_effect(
                db, lambda: request(alice, "c11-conf", "PLACE.DELETE",
                                    {"place_id": p1, "expected_version": 1})
            )
            check_error(del_conf, "CONFLICT")
            assert del_conf["error"]["current_version"] == 2
            del_ok = request(alice, "c11-ok", "PLACE.DELETE",
                             {"place_id": p1, "expected_version": 2})
            assert del_ok["ok"] is True and set(del_ok["data"].keys()) == {"place_id", "version", "deleted_at"}

            # C05 AUTH.LOGOUT
            check_error(assert_no_side_effect(
                db, lambda: request(alice, "c05-bad", "AUTH.LOGOUT", {"extra": 1})
            ), "VALIDATION_ERROR")
            lo_ok = request(alice, "c05-ok", "AUTH.LOGOUT", {})
            assert lo_ok["ok"] is True and lo_ok["data"] == {}
            assert alice.recv(1) == b"" and alice2.recv(1) == b""


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-ct02-") as temp_dir:
        run(sys.argv[1], Path(temp_dir) / "ct02.db")
