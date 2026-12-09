"""E2E-02: Two real interactive place_cli processes for the same owner with conflict, tombstone sync, offline/stale, restart/resume, and session expiry."""

import os
import re
import select
import sqlite3
import subprocess
import sys
import tempfile
import time
from contextlib import closing, contextmanager
from pathlib import Path


PASSWORD = "alice-super-secret-pass"


class CliProcess:
    def __init__(self, cli_path, port, sync_ms=300):
        self.proc = subprocess.Popen(
            [cli_path, "--host", "127.0.0.1", "--port", str(port),
             "--interactive", "--sync-ms", str(sync_ms)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        self.out_buf = bytearray()
        self.err_buf = bytearray()
        self.all_out = []
        self.all_err = []

    def send(self, command):
        assert self.proc.stdin is not None
        self.proc.stdin.write((command + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def _read_line(self, stream, raw_buf, bucket, timeout):
        deadline = time.monotonic() + timeout
        while True:
            nl = raw_buf.find(b"\n")
            if nl != -1:
                line = raw_buf[:nl].decode("utf-8").rstrip("\r")
                del raw_buf[:nl + 1]
                bucket.append(line)
                return line
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            ready, _, _ = select.select([stream.fileno()], [], [], remaining)
            if not ready:
                return None
            chunk = os.read(stream.fileno(), 4096)
            if not chunk:
                if raw_buf:
                    line = raw_buf.decode("utf-8").rstrip("\r")
                    raw_buf.clear()
                    bucket.append(line)
                    return line
                return None
            raw_buf.extend(chunk)

    def wait_out(self, predicate, timeout=8.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.05, deadline - time.monotonic())
            line = self._read_line(self.proc.stdout, self.out_buf, self.all_out, remaining)
            if line is None:
                if self.proc.poll() is not None:
                    break
                continue
            if predicate(line):
                return line
        raise AssertionError(
            f"Timed out waiting for CLI stdout match.\nSTDOUT:\n{self.all_out}\nSTDERR:\n{self.all_err}"
        )

    def wait_err(self, predicate, timeout=8.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.05, deadline - time.monotonic())
            line = self._read_line(self.proc.stderr, self.err_buf, self.all_err, remaining)
            if line is None:
                if self.proc.poll() is not None:
                    break
                continue
            if predicate(line):
                return line
        raise AssertionError(
            f"Timed out waiting for CLI stderr match.\nSTDOUT:\n{self.all_out}\nSTDERR:\n{self.all_err}"
        )

    def collect_list(self, cmd="list"):
        self.send(cmd)
        lines = []
        deadline = time.monotonic() + 8.0
        while time.monotonic() < deadline:
            line = self._read_line(
                self.proc.stdout, self.out_buf, self.all_out, max(0.05, deadline - time.monotonic())
            )
            if line is None:
                break
            lines.append(line)
            if line.startswith("LIST_END "):
                return lines
        raise AssertionError(f"Incomplete list output: {lines}\nSTDERR: {self.all_err}")

    def close(self):
        try:
            if self.proc.poll() is None:
                try:
                    self.send("quit")
                except BrokenPipeError:
                    pass
                out, err = self.proc.communicate(timeout=5)
                if out:
                    self.out_buf.extend(out)
                if err:
                    self.err_buf.extend(err)
                if self.out_buf:
                    self.all_out.extend(self.out_buf.decode("utf-8").splitlines())
                    self.out_buf.clear()
                if self.err_buf:
                    self.all_err.extend(self.err_buf.decode("utf-8").splitlines())
                    self.err_buf.clear()
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
        combined = "\n".join(self.all_out + self.all_err)
        assert PASSWORD not in combined, "Password leaked to CLI output"
        assert not re.search(r"\b[0-9a-f]{64}\b", combined), f"Hex token leaked to CLI output: {combined}"


@contextmanager
def server_on_port(server_path, db_path, port=0):
    proc = subprocess.Popen(
        [server_path, "--host", "127.0.0.1", "--port", str(port), "--db", str(db_path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        ready, _, _ = select.select([proc.stdout], [], [], 5)
        assert ready, "place_server did not announce its listening port"
        banner = proc.stdout.readline().strip()
        prefix = "Listening on 127.0.0.1:"
        assert banner.startswith(prefix), banner
        actual_port = int(banner[len(prefix):])
        assert actual_port > 0
        yield actual_port, proc
    finally:
        if proc.poll() is None:
            proc.terminate()
        out, err = proc.communicate(timeout=5)
        assert proc.returncode == 0, err
        assert PASSWORD not in (out + err), "Password leaked to server output"


def extract_place_id(line):
    match = re.search(r"PLACE ([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}) ", line)
    assert match, f"Could not extract UUID from: {line}"
    return match.group(1)


def run(server_path, cli_path, db_path):
    with server_on_port(server_path, db_path, port=0) as (port, srv1):
        cli1 = CliProcess(cli_path, port, sync_ms=300)
        cli2 = CliProcess(cli_path, port, sync_ms=300)
        try:
            cli1.wait_out(lambda l: l == f"Connected to 127.0.0.1:{port}")
            cli2.wait_out(lambda l: l == f"Connected to 127.0.0.1:{port}")

            # 1. Đăng ký và đăng nhập hai phiên độc lập cùng tài khoản alice.
            cli1.send(f"register alice {PASSWORD}")
            cli1.wait_out(lambda l: l.startswith("REGISTER_OK ") and "username=alice" in l)
            cli1.send(f"login alice {PASSWORD}")
            cli1.wait_out(lambda l: l.startswith("LOGIN_OK "))
            cli1.wait_out(lambda l: l.startswith("SYNC_OK "))

            cli1.send("me")
            cli1.wait_out(lambda l: l.startswith("ME ") and "username=alice" in l)

            cli2.send(f"login alice {PASSWORD}")
            cli2.wait_out(lambda l: l.startswith("LOGIN_OK "))
            cli2.wait_out(lambda l: l.startswith("SYNC_OK "))

            # Chèn thêm một bản sao SHARED trong DB + change_log để xác minh hiển thị SHARED trên CLI.
            shared_id = "b0000000-0000-4000-8000-000000000007"
            with closing(sqlite3.connect(db_path)) as db:
                db.execute("PRAGMA foreign_keys = ON")
                alice_id = db.execute("SELECT id FROM users WHERE username='alice'").fetchone()[0]
                db.execute(
                    "INSERT INTO users(username,password_salt,password_hash,kdf_iterations,created_at)"
                    " VALUES('bob',X'01',X'02',600000,'2026-12-07T00:00:00Z')"
                )
                bob_id = db.execute("SELECT id FROM users WHERE username='bob'").fetchone()[0]
                src_id = "b0000000-0000-4000-8000-000000000006"
                db.execute(
                    "INSERT INTO places(id,owner_id,name,address,category,created_at,updated_at)"
                    " VALUES(?,?,?,?,?,'2026-12-07T00:00:00Z','2026-12-07T00:00:00Z')",
                    (src_id, bob_id, "Cà phê Bob", "10 HCM", "COFFEE"),
                )
                share_id = db.execute(
                    "INSERT INTO shares(sender_id,recipient_id,source_place_id,source_version,snapshot_json,created_at)"
                    " VALUES(?,?,?,1,'{}','2026-12-07T00:00:00Z')",
                    (bob_id, alice_id, src_id),
                ).lastrowid
                db.execute(
                    "INSERT INTO places(id,owner_id,name,address,category,note,version,created_at,updated_at,"
                    "source_type,source_share_id,shared_by) VALUES(?,?,?,?,?,'',1,'2026-12-07T00:00:00Z',"
                    "'2026-12-07T00:00:00Z','SHARED',?,'bob')",
                    (shared_id, alice_id, "Cà phê Bob", "10 HCM", "COFFEE", share_id),
                )
                shared_payload = (
                    f'{{"id":"{shared_id}","name":"Cà phê Bob","address":"10 HCM","category":"COFFEE",'
                    f'"note":"","version":1,"source_type":"SHARED","created_at":"2026-12-07T00:00:00Z",'
                    f'"updated_at":"2026-12-07T00:00:00Z","shared_by":"bob","source_share_id":{share_id}}}'
                )
                db.execute(
                    "INSERT INTO change_log(owner_id,place_id,version,op,payload_json,created_at)"
                    " VALUES(?,?,1,'CREATE',?,'2026-12-07T00:00:00Z')",
                    (alice_id, shared_id, shared_payload),
                )
                db.commit()

            # 2. cli1 tạo 2 địa điểm với UUID do CLI tự sinh; cli2 đồng bộ thấy đủ kể cả bản SHARED.
            cli1.send("create Phở Bò A | 12 Cầu Giấy | FOOD | Tầng 1")
            created1 = cli1.wait_out(lambda l: l.startswith("CREATE_OK PLACE "))
            p1 = extract_place_id(created1)

            cli1.send("create Rạp Phim B | 88 Láng Hạ | CINEMA | Ghế đôi")
            created2 = cli1.wait_out(lambda l: l.startswith("CREATE_OK PLACE "))
            p2 = extract_place_id(created2)

            cli2.wait_out(lambda l: l.startswith("SYNC_OK ") and "cached=3" in l, timeout=5.0)
            list2 = cli2.collect_list("list")
            assert any(p1 in l and "v1" in l for l in list2), list2
            assert any(p2 in l and "v1" in l for l in list2), list2
            assert any(shared_id in l and "[SHARED by bob]" in l for l in list2), list2

            # 3. Conflict: cli1 sửa p1 lên v2; cli2 gửi update với v1 gặp CONFLICT và tự tải v2 (không ghi đè).
            cli1.send(f"update {p1} 1 name=Phở Bò Đặc Biệt | note=Thêm quẩy")
            cli1.wait_out(lambda l: l.startswith("UPDATE_OK ") and p1 in l and "v2" in l)

            cli2.send(f"update {p1} 1 name=Ghi đè mù")
            cli2.wait_out(lambda l: l.startswith("SERVER_ERROR CONFLICT current_version=2"))
            latest = cli2.wait_out(lambda l: l.startswith("CONFLICT_LATEST PLACE ") and p1 in l)
            assert "v2" in latest and "Phở Bò Đặc Biệt" in latest, latest

            # Người dùng trên cli2 chủ động gửi lại update với version 2 sau khi đã xem bản mới.
            cli2.send(f"update {p1} 2 note=Chốt sau khi xem v2")
            cli2.wait_out(lambda l: l.startswith("UPDATE_OK ") and p1 in l and "v3" in l)

            # 4. Tombstone sync: cli1 đồng bộ v3 rồi xóa p1 -> cli2 tự đồng bộ bỏ mục khỏi cache.
            cli1.send("sync")
            cli1.wait_out(lambda l: l.startswith("SYNC_OK "))
            cli1.send(f"delete {p1} 3")
            cli1.wait_out(lambda l: l.startswith(f"DELETE_OK place_id={p1} version=4"))

            cli2.wait_out(lambda l: l.startswith("SYNC_OK ") and "cached=2" in l, timeout=5.0)
            list2_after_del = cli2.collect_list("list")
            assert not any(p1 in l for l in list2_after_del), list2_after_del
            assert any(p2 in l for l in list2_after_del), list2_after_del

            # 5. Dừng server -> cli1 chuyển OFFLINE/STALE, đọc cache được và bị chặn ghi.
            srv1.terminate()
            srv1.wait(timeout=5)

            cli1.wait_out(lambda l: l.startswith("OFFLINE:") and "STALE" in l)
            cli2.wait_out(lambda l: l.startswith("OFFLINE:") and "STALE" in l)

            offline_list = cli1.collect_list("list")
            assert any("[OFFLINE/STALE]" in l for l in offline_list), offline_list
            assert any(p2 in l and l.startswith("[STALE] PLACE ") for l in offline_list), offline_list

            cli1.send(f"get {p2}")
            cli1.wait_out(lambda l: l.startswith(f"[STALE] PLACE {p2}"))

            cli1.send("create Khi Offline | HN | OTHER")
            cli1.wait_err(lambda l: "OFFLINE: write command blocked (create)" in l)
            cli1.send(f"update {p2} 1 name=Khong duoc")
            cli1.wait_err(lambda l: "OFFLINE: write command blocked (update)" in l)
            cli1.send(f"delete {p2} 1")
            cli1.wait_err(lambda l: "OFFLINE: write command blocked (delete)" in l)

            # Làm hết hạn phiên thứ hai (cli2) trong SQLite trước khi bật lại server.
            with closing(sqlite3.connect(db_path)) as db:
                sessions = db.execute("SELECT id FROM sessions ORDER BY id ASC").fetchall()
                assert len(sessions) == 2
                cli2_session_id = sessions[1][0]
                db.execute("UPDATE sessions SET expires_at='2000-01-01T00:00:00Z' WHERE id=?",
                           (cli2_session_id,))
                db.commit()

            # 6. Khởi động lại server trên cùng cổng & DB: cli1 resume thành công, cli2 gặp SESSION_EXPIRED.
            with server_on_port(server_path, db_path, port=port):
                cli1.send("reconnect")
                cli1.wait_out(lambda l: l == f"RECONNECTED 127.0.0.1:{port}")
                cli1.wait_out(lambda l: l.startswith("RESUME_OK "))
                cli1.wait_out(lambda l: l.startswith("SYNC_OK "))

                cli1.send(f"get {p2}")
                got_p2 = cli1.wait_out(lambda l: l.startswith(f"PLACE {p2} "))
                assert "Rạp Phim B" in got_p2, got_p2

                cli1.send("create Sau Restart | 99 Ba Đình | OTHER | Mới")
                created3 = cli1.wait_out(lambda l: l.startswith("CREATE_OK PLACE "))
                p3 = extract_place_id(created3)

                cli2.send("reconnect")
                cli2.wait_out(lambda l: l == f"RECONNECTED 127.0.0.1:{port}")
                cli2.wait_out(lambda l: l.startswith("SERVER_ERROR SESSION_EXPIRED:"))

                cli2.send("status")
                cli2.wait_out(lambda l: "auth=0" in l and "cached=0" in l)

                # Đăng nhập lại phiên mới trên cli2 và đồng bộ lại đầy đủ dữ liệu sau restart.
                cli2.send(f"login alice {PASSWORD}")
                cli2.wait_out(lambda l: l.startswith("LOGIN_OK "))
                cli2.wait_out(lambda l: l.startswith("SYNC_OK ") and "cached=3" in l)
                final_list = cli2.collect_list("list")
                assert any(p2 in l for l in final_list) and any(p3 in l for l in final_list), final_list
                assert not any(p1 in l for l in final_list), final_list

                cli1.send("logout")
                cli1.wait_out(lambda l: l == "LOGOUT_OK")
        finally:
            cli1.close()
            cli2.close()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="places-e2e-cli-") as temp_dir:
        run(sys.argv[1], sys.argv[2], Path(temp_dir) / "places.db")
