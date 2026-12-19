"""LOG-01 (R15): full C01-C21 audit log, redaction and DB audit failure rollback over TCP."""

import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from account_cases import PASSWORD, assert_server_time, check_error, check_profile, registration, reply, wire
from friend_cases import list_friends, list_requests, remove_friend, respond_request, send_request
from inbox_push_cases import inbox_ack, inbox_list, recv_json, share_save, sync_pull
from place_cases import create, delete, get, request, update, user, uuid
from session_cases import ABSENT_TOKEN, check_login, connect, login, resume, token_hash
from share_cases import make_friends, share_tag
from socket_demo import assert_ping, running_server


WRONG_PASS = "WrongPass!Audit#2026"
ALLOWED_ACTIONS = {
    "AUTH.REGISTER", "ACCOUNT.ME", "AUTH.LOGIN", "AUTH.RESUME", "AUTH.LOGOUT",
    "PLACE.LIST", "PLACE.GET", "PLACE.CREATE", "PLACE.UPDATE", "PLACE.DELETE", "SYNC.PULL",
    "FRIEND.REQUEST", "FRIEND.REQUESTS", "FRIEND.RESPOND", "FRIEND.REMOVE", "FRIEND.LIST",
    "SHARE.TAG", "INBOX.LIST", "INBOX.ACK", "SHARE.SAVE",
}


def find_audit_by_request_id(db, request_id):
    return db.execute(
        "SELECT created_at,user_id,request_id,connection_id,action,result_code"
        " FROM activity_log WHERE request_id = ?",
        (request_id,),
    ).fetchall()


def full_command_audit_and_redaction(server_path, db_path):
    secrets = [PASSWORD, WRONG_PASS, ABSENT_TOKEN]
    with running_server(server_path, db_path=db_path, forbidden_output=secrets) as (port, _):
        with connect(port) as alice, connect(port) as alice2, connect(port) as bob, \
                connect(port) as anon:
            # C01 PING (before auth) must never create audit rows.
            anon.sendall(wire("c01-ping-anon", "PING", {}))
            assert_ping(anon, "c01-ping-anon")

            # C02 AUTH.REGISTER (OK + duplicate USER_EXISTS)
            alice.sendall(registration("c02-reg-alice", "alice"))
            alice_id = check_profile(reply(alice, "c02-reg-alice"), "alice")["user_id"]
            bob.sendall(registration("c02-reg-bob", "bob"))
            bob_id = check_profile(reply(bob, "c02-reg-bob"), "bob")["user_id"]
            anon.sendall(registration("c02-reg-dup", "alice"))
            check_error(reply(anon, "c02-reg-dup"), "USER_EXISTS")

            # C03 AUTH.LOGIN (wrong password for known user, unknown user, then valid logins)
            check_error(login(anon, "c03-login-bad-pass", "alice", WRONG_PASS), "INVALID_CREDENTIALS")
            check_error(login(anon, "c03-login-unknown", "ghost_user", WRONG_PASS), "INVALID_CREDENTIALS")
            a_sess = check_login(login(alice, "c03-login-alice", "alice", PASSWORD), alice_id)
            b_sess = check_login(login(bob, "c03-login-bob", "bob", PASSWORD), bob_id)
            secrets.extend([
                a_sess["token"], b_sess["token"],
                token_hash(a_sess["token"]).hex(), token_hash(b_sess["token"]).hex(),
            ])

            # C01 PING (after auth) must still create 0 audit rows.
            alice.sendall(wire("c01-ping-auth", "PING", {}))
            assert_ping(alice, "c01-ping-auth")

            # C04 AUTH.RESUME (invalid token + valid token)
            check_error(resume(anon, "c04-resume-bad", ABSENT_TOKEN), "INVALID_CREDENTIALS")
            resumed = resume(alice2, "c04-resume-alice", a_sess["token"])
            assert resumed["ok"] is True and resumed["data"]["user_id"] == alice_id

            # C06 ACCOUNT.ME (unauthenticated + authenticated)
            check_error(request(anon, "c06-me-anon", "ACCOUNT.ME", {}), "AUTH_REQUIRED")
            assert check_profile(request(alice, "c06-me-alice", "ACCOUNT.ME", {}), "alice")["user_id"] == alice_id

            # Adversarial request_id redaction over wire: JSON with password & oversized ID
            json_req_id = f'{{"password":"{PASSWORD}"}}'
            check_error(request(anon, json_req_id, "ACCOUNT.ME", {}), "AUTH_REQUIRED")
            check_error(request(anon, "x" * 200, "ACCOUNT.ME", {}), "AUTH_REQUIRED")

            # C09 PLACE.CREATE, C07 PLACE.LIST, C08 PLACE.GET, C10 PLACE.UPDATE, C12 SYNC.PULL
            p1 = uuid(1)
            assert create(alice, "c09-create-1", {
                "place_id": p1, "name": "Quán Bún Chả", "address": "Hà Nội",
                "category": "FOOD", "note": "Audit test",
            })["ok"] is True
            assert request(alice, "c07-list-1", "PLACE.LIST", {})["ok"] is True
            assert get(alice, "c08-get-1", p1)["ok"] is True
            check_error(get(alice, "c08-get-miss", uuid(99)), "NOT_FOUND")
            assert update(alice, "c10-upd-1", p1, 1, {"note": "Updated"})["ok"] is True
            check_error(update(alice, "c10-upd-conflict", p1, 1, {"note": "Stale"}), "CONFLICT")
            assert sync_pull(alice, "c12-sync-1", 0, 50)["ok"] is True

            # C13 FRIEND.REQUEST, C14 FRIEND.REQUESTS, C15 FRIEND.RESPOND, C17 FRIEND.LIST
            req_resp = send_request(alice, "c13-f-req", "bob")
            assert req_resp["ok"] is True
            req_id = req_resp["data"]["request"]["id"]
            assert list_requests(bob, "c14-f-reqs", "INCOMING")["ok"] is True
            assert respond_request(bob, "c15-f-resp", req_id, "ACCEPT")["ok"] is True
            assert list_friends(alice, "c17-f-list")["ok"] is True

            # C18 SHARE.TAG -> drain push event -> C19 INBOX.LIST, C20 INBOX.ACK, C21 SHARE.SAVE
            tag_resp = share_tag(alice, "c18-tag-1", p1, 2, [bob_id])
            assert tag_resp["ok"] is True
            share_id = tag_resp["data"]["shares"][0]["share_id"]
            pushed = recv_json(bob)
            assert pushed["type"] == "event" and pushed["event"] == "TAGGED_PLACE"
            assert pushed["event_id"] == share_id
            assert inbox_list(bob, "c19-inbox-1")["ok"] is True
            assert inbox_ack(bob, "c20-ack-1", share_id)["ok"] is True
            assert share_save(bob, "c21-save-1", share_id)["ok"] is True

            # C16 FRIEND.REMOVE, C11 PLACE.DELETE, C05 AUTH.LOGOUT
            assert remove_friend(alice, "c16-f-rem", bob_id)["ok"] is True
            assert delete(alice, "c11-del-1", p1, 2)["ok"] is True
            assert request(bob, "c05-logout-bob", "AUTH.LOGOUT", {})["ok"] is True
            assert bob.recv(1) == b""
            assert request(alice, "c05-logout-alice", "AUTH.LOGOUT", {})["ok"] is True
            assert alice.recv(1) == b"" and alice2.recv(1) == b""

        with closing(sqlite3.connect(db_path)) as db:
            # Verify PING produced zero rows.
            assert db.execute(
                "SELECT count(*) FROM activity_log WHERE action='PING' OR request_id LIKE 'c01-ping%'"
            ).fetchone() == (0,)

            expected = [
                ("c02-reg-alice", alice_id, "AUTH.REGISTER", "OK"),
                ("c02-reg-bob", bob_id, "AUTH.REGISTER", "OK"),
                ("c02-reg-dup", None, "AUTH.REGISTER", "USER_EXISTS"),
                ("c03-login-bad-pass", alice_id, "AUTH.LOGIN", "INVALID_CREDENTIALS"),
                ("c03-login-unknown", None, "AUTH.LOGIN", "INVALID_CREDENTIALS"),
                ("c03-login-alice", alice_id, "AUTH.LOGIN", "OK"),
                ("c03-login-bob", bob_id, "AUTH.LOGIN", "OK"),
                ("c04-resume-bad", None, "AUTH.RESUME", "INVALID_CREDENTIALS"),
                ("c04-resume-alice", alice_id, "AUTH.RESUME", "OK"),
                ("c05-logout-bob", bob_id, "AUTH.LOGOUT", "OK"),
                ("c05-logout-alice", alice_id, "AUTH.LOGOUT", "OK"),
                ("c06-me-anon", None, "ACCOUNT.ME", "AUTH_REQUIRED"),
                ("c06-me-alice", alice_id, "ACCOUNT.ME", "OK"),
                ("c07-list-1", alice_id, "PLACE.LIST", "OK"),
                ("c08-get-1", alice_id, "PLACE.GET", "OK"),
                ("c08-get-miss", alice_id, "PLACE.GET", "NOT_FOUND"),
                ("c09-create-1", alice_id, "PLACE.CREATE", "OK"),
                ("c10-upd-1", alice_id, "PLACE.UPDATE", "OK"),
                ("c10-upd-conflict", alice_id, "PLACE.UPDATE", "CONFLICT"),
                ("c11-del-1", alice_id, "PLACE.DELETE", "OK"),
                ("c12-sync-1", alice_id, "SYNC.PULL", "OK"),
                ("c13-f-req", alice_id, "FRIEND.REQUEST", "OK"),
                ("c14-f-reqs", bob_id, "FRIEND.REQUESTS", "OK"),
                ("c15-f-resp", bob_id, "FRIEND.RESPOND", "OK"),
                ("c16-f-rem", alice_id, "FRIEND.REMOVE", "OK"),
                ("c17-f-list", alice_id, "FRIEND.LIST", "OK"),
                ("c18-tag-1", alice_id, "SHARE.TAG", "OK"),
                ("c19-inbox-1", bob_id, "INBOX.LIST", "OK"),
                ("c20-ack-1", bob_id, "INBOX.ACK", "OK"),
                ("c21-save-1", bob_id, "SHARE.SAVE", "OK"),
            ]
            # Confirm all 20 business/account actions are explicitly covered.
            assert {action for _, _, action, _ in expected} == ALLOWED_ACTIONS

            for req_id, exp_uid, exp_action, exp_result in expected:
                rows = find_audit_by_request_id(db, req_id)
                assert len(rows) == 1, f"Expected 1 audit row for {req_id}, got {rows}"
                utc, uid, rid, conn_id, action, res = rows[0]
                assert_server_time(utc)
                assert uid == exp_uid, f"{req_id}: expected user_id={exp_uid}, got {uid}"
                assert rid == req_id
                assert conn_id > 0
                assert action == exp_action
                assert res == exp_result

            # Redacted adversarial request_ids must appear as "[REDACTED]".
            redacted = find_audit_by_request_id(db, "[REDACTED]")
            assert len(redacted) == 2
            assert all(row[4] == "ACCOUNT.ME" and row[5] == "AUTH_REQUIRED" for row in redacted)
            assert find_audit_by_request_id(db, json_req_id) == []
            assert find_audit_by_request_id(db, "x" * 200) == []

            # Collect password salts and hashes from DB to assert complete redaction.
            for salt, digest in db.execute("SELECT password_salt,password_hash FROM users"):
                secrets.extend([salt.hex(), digest.hex()])

            all_rows = db.execute(
                "SELECT created_at,user_id,request_id,connection_id,action,result_code FROM activity_log"
            ).fetchall()
            assert all(row[4] in ALLOWED_ACTIONS and row[3] > 0 for row in all_rows)
            audit_dump = repr(all_rows)
            for secret in secrets:
                assert secret not in audit_dump
            assert '"password"' not in audit_dump and '"token"' not in audit_dump


def audit_db_failure_rollback_cases(server_path, db_path):
    with running_server(
        server_path,
        error="Account audit write failed",
        db_path=db_path,
        forbidden_output=(PASSWORD, "secret-audit-trigger-leak"),
    ) as (port, _):
        with connect(port) as alice, connect(port) as bob, connect(port) as carol, \
                closing(sqlite3.connect(db_path)) as db:
            a = user(alice, "alice")
            b = user(bob, "bob")
            user(carol, "carol")
            make_friends(alice, bob, "bob", "setup-ab")

            p1, p2, p_fail = uuid(10), uuid(11), uuid(12)
            assert create(alice, "setup-p1", {
                "place_id": p1, "name": "Place 1", "address": "HN", "category": "COFFEE", "note": "",
            })["ok"] is True
            assert create(alice, "setup-p2", {
                "place_id": p2, "name": "Place 2", "address": "HN", "category": "FOOD", "note": "",
            })["ok"] is True
            share1 = share_tag(alice, "setup-s1", p1, 1, [b["user_id"]])["data"]["shares"][0]["share_id"]
            assert recv_json(bob)["event_id"] == share1

            db.execute("""
                CREATE TRIGGER block_ok_audit BEFORE INSERT ON activity_log
                WHEN NEW.result_code = 'OK'
                BEGIN
                    SELECT RAISE(ABORT, 'secret-audit-trigger-leak');
                END;
            """)
            db.commit()

            # Every mutation and read must fail with INTERNAL_ERROR and roll back cleanly.
            check_error(create(alice, "fail-create", {
                "place_id": p_fail, "name": "Rollback", "address": "HN", "category": "OTHER", "note": "",
            }), "INTERNAL_ERROR")
            assert db.execute("SELECT count(*) FROM places WHERE id=?", (p_fail,)).fetchone() == (0,)

            check_error(update(alice, "fail-update", p1, 1, {"note": "Should rollback"}), "INTERNAL_ERROR")
            assert db.execute("SELECT version,note FROM places WHERE id=?", (p1,)).fetchone() == (1, "")

            check_error(delete(alice, "fail-delete", p1, 1), "INTERNAL_ERROR")
            assert db.execute("SELECT deleted_at FROM places WHERE id=?", (p1,)).fetchone() == (None,)

            check_error(send_request(alice, "fail-freq", "carol"), "INTERNAL_ERROR")
            assert db.execute("SELECT count(*) FROM friend_requests WHERE sender_id=? AND recipient_id!=?",
                              (a["user_id"], b["user_id"])).fetchone() == (0,)

            check_error(share_tag(alice, "fail-tag", p2, 1, [b["user_id"]]), "INTERNAL_ERROR")
            assert db.execute("SELECT count(*) FROM shares WHERE source_place_id=?", (p2,)).fetchone() == (0,)

            check_error(inbox_ack(bob, "fail-ack", share1), "INTERNAL_ERROR")
            assert db.execute("SELECT acked_at FROM shares WHERE id=?", (share1,)).fetchone() == (None,)

            check_error(share_save(bob, "fail-save", share1), "INTERNAL_ERROR")
            assert db.execute("SELECT count(*) FROM places WHERE owner_id=?", (b["user_id"],)).fetchone() == (0,)

            check_error(request(alice, "fail-list", "PLACE.LIST", {}), "INTERNAL_ERROR")

            db.execute("DROP TRIGGER block_ok_audit")
            db.commit()

            # DB_BUSY while audit/mutation writes must return DB_BUSY without partial commit.
            db.execute("BEGIN IMMEDIATE")
            check_error(create(alice, "busy-create", {
                "place_id": p_fail, "name": "Busy", "address": "HN", "category": "OTHER", "note": "",
            }), "DB_BUSY")
            db.rollback()
            assert db.execute("SELECT count(*) FROM places WHERE id=?", (p_fail,)).fetchone() == (0,)

            # Recovery after lock release works cleanly.
            assert create(alice, "retry-create", {
                "place_id": p_fail, "name": "Recovered", "address": "HN", "category": "OTHER", "note": "",
            })["ok"] is True


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-audit-") as temp_dir:
        root = Path(temp_dir)
        full_command_audit_and_redaction(sys.argv[1], root / "log01.db")
        audit_db_failure_rollback_cases(sys.argv[1], root / "rollback.db")
