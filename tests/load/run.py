#!/usr/bin/env python3
"""Reproducible asyncio TCP load generator for IT4062 place_server (PLAN.md section 7)."""

import argparse
import asyncio
from concurrent.futures import ThreadPoolExecutor
import csv
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import select
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from metrics import CATEGORIES, choose_command, compute_stage_metrics, evaluate_verdict


PASSWORD = "load-pass-4062!"
PBKDF2_ITERATIONS = 600000
REQUEST_TIMEOUT_SEC = 2.0
AUTH_TIMEOUT_SEC = 45.0
FD_RECLAIM_TIMEOUT_SEC = 30.0
UTC_SEED = "2026-12-01T00:00:00Z"

PROFILES = {
    "baseline": {
        "users": 250,
        "places_per_user": 30,
        "levels": [
            {"name": "baseline-20", "clients": 20, "warmup_sec": 30.0, "measure_sec": 60.0},
            {"name": "baseline-50", "clients": 50, "warmup_sec": 30.0, "measure_sec": 60.0},
        ],
    },
    "gate": {
        "users": 250,
        "places_per_user": 30,
        "levels": [
            {"name": "gate-100", "clients": 100, "warmup_sec": 30.0, "measure_sec": 180.0},
        ],
    },
    "stress": {
        "users": 250,
        "places_per_user": 30,
        "levels": [
            {
                "name": "stress-200",
                "clients": 200,
                "warmup_sec": 30.0,
                "measure_sec": 180.0,
                "recovery_clients": 20,
                "recovery_sec": 30.0,
            },
        ],
    },
    "smoke": {
        "users": 10,
        "places_per_user": 10,
        "levels": [
            {"name": "smoke-5", "clients": 5, "warmup_sec": 1.5, "measure_sec": 2.5},
        ],
    },
}


def det_uuid_v4(rng):
    raw = bytearray(rng.randbytes(16))
    raw[6] = (raw[6] & 0x0F) | 0x40
    raw[8] = (raw[8] & 0x3F) | 0x80
    h = raw.hex()
    return f"{h[0:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:32]}"


def _derive_user_hash(args):
    idx, salt = args
    digest = hashlib.pbkdf2_hmac("sha256", PASSWORD.encode("utf-8"), salt, PBKDF2_ITERATIONS)
    return idx, salt, digest


def build_seed_db(db_path, migrations_sql, seed, num_users=250, places_per_user=30):
    rng = random.Random(seed)
    salts = [(i, rng.randbytes(16)) for i in range(num_users)]
    workers = min(max(os.cpu_count() or 1, 1), 16)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        derived = list(pool.map(_derive_user_hash, salts))

    if Path(db_path).exists():
        Path(db_path).unlink()
    conn = sqlite3.connect(db_path)
    try:
        conn.execute("PRAGMA foreign_keys = ON")
        conn.execute("PRAGMA journal_mode = WAL")
        conn.execute("PRAGMA synchronous = NORMAL")
        conn.executescript(migrations_sql)
        conn.execute("PRAGMA user_version = 1")

        manifest_users = []
        for idx, salt, digest in derived:
            username = f"load_u{idx:03d}"
            cur = conn.execute(
                "INSERT INTO users(username,password_salt,password_hash,kdf_algo,kdf_iterations,created_at)"
                " VALUES(?,?,?,'PBKDF2-HMAC-SHA256',?,?)",
                (username, salt, digest, PBKDF2_ITERATIONS, UTC_SEED),
            )
            uid = cur.lastrowid
            places = {}
            max_seq = 0
            for p_idx in range(places_per_user):
                pid = det_uuid_v4(rng)
                cat = CATEGORIES[p_idx % len(CATEGORIES)]
                name = f"Place {idx}-{p_idx} ({cat})"
                addr = f"{10 + p_idx} Đường {idx}, Hà Nội"
                note = f"Seed {seed} item {p_idx}"
                conn.execute(
                    "INSERT INTO places(id,owner_id,name,address,category,note,version,source_type,"
                    "created_at,updated_at) VALUES(?,?,?,?,?,?,1,'OWN',?,?)",
                    (pid, uid, name, addr, cat, note, UTC_SEED, UTC_SEED),
                )
                payload = json.dumps({
                    "id": pid, "name": name, "address": addr, "category": cat, "note": note,
                    "version": 1, "source_type": "OWN",
                    "created_at": UTC_SEED, "updated_at": UTC_SEED,
                }, separators=(",", ":"), ensure_ascii=False)
                c_cur = conn.execute(
                    "INSERT INTO change_log(owner_id,place_id,version,op,payload_json,created_at)"
                    " VALUES(?,?,1,'CREATE',?,?)",
                    (uid, pid, payload, UTC_SEED),
                )
                max_seq = c_cur.lastrowid
                places[pid] = 1
            manifest_users.append({
                "user_id": uid,
                "username": username,
                "password": PASSWORD,
                "places": places,
                "sync_cursor": max_seq,
            })
        conn.commit()
        conn.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        conn.execute("PRAGMA journal_mode = DELETE")
    finally:
        conn.close()
    return manifest_users


def read_proc_cpu_ticks(pid):
    try:
        stat = Path(f"/proc/{pid}/stat").read_text()
        end_comm = stat.rfind(")")
        fields = stat[end_comm + 2:].split()
        return int(fields[11]) + int(fields[12])
    except OSError:
        return None


def read_proc_rss_kb(pid):
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def read_proc_fds(pid):
    try:
        return len(list(Path(f"/proc/{pid}/fd").iterdir()))
    except OSError:
        return 0


def collect_environment(server_path, output_dir, work_dir, seed):
    def run_cmd(cmd):
        try:
            out = subprocess.check_output(cmd, stderr=subprocess.STDOUT, text=True, timeout=3)
            return out.strip().splitlines()[0] if out.strip() else ""
        except Exception:
            return ""

    cpu_model = ""
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                cpu_model = line.split(":", 1)[1].strip()
                break
    except OSError:
        pass

    ram_kb = 0
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemTotal:"):
                ram_kb = int(line.split()[1])
                break
    except OSError:
        pass

    build_config = "unknown"
    cache = Path(server_path).resolve().parent / "CMakeCache.txt"
    if cache.exists():
        for line in cache.read_text(errors="ignore").splitlines():
            if line.startswith("CMAKE_BUILD_TYPE:"):
                build_config = line.split("=", 1)[1].strip() or "unspecified"
                break

    git_rev = run_cmd(["git", "rev-parse", "--short", "HEAD"])
    dirty = bool(run_cmd(["git", "status", "--porcelain"]))
    return {
        "command": sys.argv,
        "seed": seed,
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "os_kernel": f"{platform.system()} {platform.release()} ({platform.platform()})",
        "cpu_model": cpu_model,
        "cpu_cores": os.cpu_count() or 1,
        "ram_kb": ram_kb,
        "work_fs": run_cmd(["df", "-T", str(work_dir)]),
        "output_fs": run_cmd(["df", "-T", str(output_dir)]),
        "python_version": platform.python_version(),
        "gcc_version": run_cmd(["gcc", "--version"]),
        "build_config": build_config,
        "server_binary": str(Path(server_path).resolve()),
        "git_revision": f"{git_rev}{'-dirty' if dirty else ''}" if git_rev else "unknown",
    }


class LoadClient:
    def __init__(self, client_id, port, user_spec, seed):
        self.client_id = client_id
        self.port = port
        self.username = user_spec["username"]
        self.password = user_spec["password"]
        self.user_id = user_spec["user_id"]
        self.places = dict(user_spec["places"])
        self.deleted_places = {}
        self.sync_cursor = user_spec["sync_cursor"]
        self.rng = random.Random(seed * 10007 + client_id)
        self.reader = None
        self.writer = None
        self.token = None
        self.req_seq = 0
        self.had_timeout_mutation = False

    async def connect(self):
        self.reader, self.writer = await asyncio.open_connection("127.0.0.1", self.port)

    async def close(self):
        if self.writer is not None:
            try:
                self.writer.close()
                await self.writer.wait_closed()
            except OSError:
                pass
            self.writer = None
            self.reader = None

    async def call(self, command, payload, timeout=REQUEST_TIMEOUT_SEC):
        self.req_seq += 1
        req_id = f"l{self.client_id}-{self.req_seq}"
        body = json.dumps({
            "v": 1, "type": "request", "request_id": req_id,
            "command": command, "payload": payload,
        }, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        frame = struct.pack("!I", len(body)) + body

        t0 = time.perf_counter()
        self.writer.write(frame)
        await self.writer.drain()

        deadline = t0 + timeout
        while True:
            rem = deadline - time.perf_counter()
            if rem <= 0:
                raise asyncio.TimeoutError()
            header = await asyncio.wait_for(self.reader.readexactly(4), timeout=rem)
            (size,) = struct.unpack("!I", header)
            rem = deadline - time.perf_counter()
            if rem <= 0:
                raise asyncio.TimeoutError()
            raw = await asyncio.wait_for(self.reader.readexactly(size), timeout=rem)
            msg = json.loads(raw.decode("utf-8"))
            if msg.get("type") == "event":
                continue
            if msg.get("request_id") != req_id:
                raise RuntimeError(f"Mismatched request_id: expected {req_id}, got {msg.get('request_id')}")
            latency_ms = (time.perf_counter() - t0) * 1000.0
            return req_id, msg, latency_ms

    async def authenticate(self, login_sem):
        for attempt in range(8):
            try:
                async with login_sem:
                    if self.writer is None:
                        await self.connect()
                    _, resp, _ = await self.call(
                        "AUTH.LOGIN",
                        {"username": self.username, "password": self.password},
                        timeout=AUTH_TIMEOUT_SEC,
                    )
            except (asyncio.IncompleteReadError, ConnectionError, OSError, asyncio.TimeoutError) as exc:
                await self.close()
                if attempt < 7:
                    await asyncio.sleep(0.05 * (attempt + 1))
                    continue
                raise RuntimeError(
                    f"Login failed for {self.username}: {type(exc).__name__}: {exc}"
                ) from exc
            if resp.get("ok"):
                self.token = resp["data"]["token"]
                return
            code = resp.get("error", {}).get("code")
            if code in ("SERVER_BUSY", "DB_BUSY") and attempt < 7:
                await self.close()
                await asyncio.sleep(0.05 * (attempt + 1))
                continue
            raise RuntimeError(f"Login failed for {self.username}: {resp}")

    async def reconnect_and_resume(self):
        for attempt in range(5):
            await self.close()
            try:
                await self.connect()
                _, resp, _ = await self.call(
                    "AUTH.RESUME", {"token": self.token}, timeout=AUTH_TIMEOUT_SEC
                )
            except (asyncio.IncompleteReadError, ConnectionError, OSError, asyncio.TimeoutError) as exc:
                await self.close()
                if attempt < 4:
                    await asyncio.sleep(0.05 * (attempt + 1))
                    continue
                raise RuntimeError(
                    f"Resume failed for {self.username}: {type(exc).__name__}: {exc}"
                ) from exc
            if resp.get("ok"):
                return
            code = resp.get("error", {}).get("code")
            if code in ("SERVER_BUSY", "DB_BUSY") and attempt < 4:
                await self.close()
                await asyncio.sleep(0.05 * (attempt + 1))
                continue
            raise RuntimeError(f"Resume failed for {self.username}: {resp}")

    def next_operation(self):
        cmd = choose_command(self.rng, bool(self.places))
        if cmd == "PLACE.LIST":
            cat = self.rng.choice(CATEGORIES) if self.rng.random() < 0.5 else None
            payload = {"limit": 20}
            if cat is not None:
                payload["category"] = cat
            return cmd, payload, None
        if cmd == "PLACE.GET":
            pid = self.rng.choice(tuple(self.places.keys()))
            return cmd, {"place_id": pid}, pid
        if cmd == "PLACE.CREATE":
            pid = det_uuid_v4(self.rng)
            cat = self.rng.choice(CATEGORIES)
            payload = {
                "place_id": pid,
                "name": f"Load Place {self.client_id}-{self.req_seq}",
                "address": "123 Cầu Giấy, Hà Nội",
                "category": cat,
                "note": "Created during load run",
            }
            return cmd, payload, pid
        if cmd == "PLACE.UPDATE":
            pid = self.rng.choice(tuple(self.places.keys()))
            ver = self.places[pid]
            payload = {
                "place_id": pid,
                "expected_version": ver,
                "patch": {"note": f"Updated v{ver + 1} by c{self.client_id}"},
            }
            return cmd, payload, pid
        if cmd == "PLACE.DELETE":
            pid = self.rng.choice(tuple(self.places.keys()))
            ver = self.places[pid]
            return cmd, {"place_id": pid, "expected_version": ver}, pid
        return "SYNC.PULL", {"cursor": self.sync_cursor, "limit": 50}, None

    def apply_success(self, cmd, target_id, data):
        if cmd == "PLACE.CREATE":
            self.places[target_id] = int(data["place"]["version"])
        elif cmd == "PLACE.UPDATE":
            self.places[target_id] = int(data["place"]["version"])
        elif cmd == "PLACE.DELETE":
            self.places.pop(target_id, None)
            self.deleted_places[target_id] = int(data["version"])
        elif cmd == "SYNC.PULL":
            self.sync_cursor = int(data["next_cursor"])

    async def run_loop(self, stop_event, state_ref, records, stage_name_fn):
        while not stop_event.is_set():
            cmd, payload, target_id = self.next_operation()
            t0 = time.perf_counter()
            record_stage = stage_name_fn()
            try:
                req_id, resp, latency_ms = await self.call(cmd, payload, timeout=REQUEST_TIMEOUT_SEC)
                if resp.get("ok"):
                    self.apply_success(cmd, target_id, resp["data"])
                    status = "ok"
                    error_code = None
                else:
                    status = "error"
                    error_code = resp.get("error", {}).get("code", "UNKNOWN")
            except asyncio.TimeoutError:
                latency_ms = (time.perf_counter() - t0) * 1000.0
                req_id = f"l{self.client_id}-{self.req_seq}"
                status = "timeout"
                error_code = "TIMEOUT"
                if cmd in ("PLACE.CREATE", "PLACE.UPDATE", "PLACE.DELETE"):
                    self.had_timeout_mutation = True
                try:
                    await self.reconnect_and_resume()
                except Exception:
                    return
            except (asyncio.IncompleteReadError, ConnectionError, OSError, RuntimeError) as exc:
                latency_ms = (time.perf_counter() - t0) * 1000.0
                req_id = f"l{self.client_id}-{self.req_seq}"
                status = "error"
                error_code = type(exc).__name__
                if cmd in ("PLACE.CREATE", "PLACE.UPDATE", "PLACE.DELETE"):
                    self.had_timeout_mutation = True
                try:
                    await self.reconnect_and_resume()
                except Exception:
                    return

            if record_stage is not None:
                records.append({
                    "ts_rel_s": round(time.monotonic() - state_ref["window_start"], 4),
                    "stage": record_stage,
                    "client_id": self.client_id,
                    "command": cmd,
                    "request_id": req_id,
                    "ok": status == "ok",
                    "status": status,
                    "error_code": error_code,
                    "latency_ms": round(latency_ms, 3),
                })


async def sample_resources_task(stop_event, server_pid, stage_name_fn, start_mono, out_samples):
    clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
    gen_pid = os.getpid()
    prev_srv = read_proc_cpu_ticks(server_pid)
    prev_gen = read_proc_cpu_ticks(gen_pid)
    prev_t = time.monotonic()

    while not stop_event.is_set():
        target = prev_t + 1.0
        await asyncio.sleep(max(0.0, target - time.monotonic()))
        now = time.monotonic()
        lag_ms = max(0.0, (now - target) * 1000.0)
        dt = max(now - prev_t, 1e-6)

        cur_srv = read_proc_cpu_ticks(server_pid)
        cur_gen = read_proc_cpu_ticks(gen_pid)
        srv_cpu = ((cur_srv - prev_srv) / clk_tck / dt * 100.0) if (cur_srv is not None and prev_srv is not None) else 0.0
        gen_cpu = ((cur_gen - prev_gen) / clk_tck / dt * 100.0) if (cur_gen is not None and prev_gen is not None) else 0.0
        prev_srv, prev_gen, prev_t = cur_srv, cur_gen, now

        stage = stage_name_fn()
        if stage is not None:
            out_samples.append({
                "ts_rel_s": round(now - start_mono, 3),
                "stage": stage,
                "server_cpu_pct": round(srv_cpu, 2),
                "server_rss_kb": read_proc_rss_kb(server_pid),
                "server_fds": read_proc_fds(server_pid),
                "gen_cpu_pct": round(gen_cpu, 2),
                "loop_lag_ms": round(lag_ms, 2),
            })


def verify_db_integrity(db_path, clients):
    conn = sqlite3.connect(db_path)
    try:
        integrity = conn.execute("PRAGMA integrity_check").fetchall()
        if integrity != [("ok",)]:
            return False, f"integrity_check failed: {integrity}"
        fk = conn.execute("PRAGMA foreign_key_check").fetchall()
        if fk:
            return False, f"foreign_key_check failed: {fk[:5]}"

        for client in clients:
            if client.had_timeout_mutation:
                continue
            rows = dict(
                conn.execute(
                    "SELECT id, version FROM places WHERE owner_id=? AND deleted_at IS NULL",
                    (client.user_id,),
                ).fetchall()
            )
            if rows != client.places:
                return False, f"place mismatch for user {client.username}: db={len(rows)} client={len(client.places)}"
            for pid, del_ver in client.deleted_places.items():
                got = conn.execute(
                    "SELECT version, deleted_at FROM places WHERE id=? AND owner_id=?",
                    (pid, client.user_id),
                ).fetchone()
                if got is None or got[0] != del_ver or got[1] is None:
                    return False, f"missing tombstone {pid} for {client.username}: {got}"
        return True, "ok"
    finally:
        conn.close()


async def run_level(server_path, seed_db_path, manifest_users, level_cfg, seed,
                    all_records, all_resources):
    with tempfile.TemporaryDirectory(prefix="places-load-stage-") as stage_dir:
        db_path = Path(stage_dir) / "stage.db"
        shutil.copy2(seed_db_path, db_path)

        stderr_path = Path(stage_dir) / "server_stderr.log"
        stderr_fp = stderr_path.open("w", encoding="utf-8")
        server = None
        try:
            server = subprocess.Popen(
                [str(server_path), "--host", "127.0.0.1", "--port", "0", "--db", str(db_path)],
                stdout=subprocess.PIPE,
                stderr=stderr_fp,
                text=True,
            )
            ready, _, _ = select.select([server.stdout], [], [], 10)
            if not ready:
                raise RuntimeError("place_server did not announce listening port")
            banner = server.stdout.readline().strip()
            prefix = "Listening on 127.0.0.1:"
            if not banner.startswith(prefix):
                raise RuntimeError(f"Unexpected server banner: {banner!r}")
            port = int(banner[len(prefix):])
            fd_baseline = read_proc_fds(server.pid)

            n_clients = level_cfg["clients"]
            clients = [
                LoadClient(i, port, manifest_users[i], seed)
                for i in range(n_clients)
            ]

            login_sem = asyncio.Semaphore(32)
            await asyncio.gather(*(c.authenticate(login_sem) for c in clients))

            current_stage = [None]
            state_ref = {"window_start": time.monotonic()}
            stage_records = []
            stage_resources = []
            recovery_records = []
            recovery_resources = []

            stop_all = asyncio.Event()
            stop_extra = asyncio.Event()
            stop_sampler = asyncio.Event()

            recovery_clients = level_cfg.get("recovery_clients", 0)
            tasks = []
            for idx, client in enumerate(clients):
                ev = stop_all if (recovery_clients == 0 or idx < recovery_clients) else stop_extra
                bucket = stage_records
                tasks.append(asyncio.create_task(
                    client.run_loop(
                        ev,
                        state_ref,
                        bucket,
                        lambda: current_stage[0],
                    )
                ))

            sampler = asyncio.create_task(
                sample_resources_task(
                    stop_sampler, server.pid, lambda: current_stage[0],
                    time.monotonic(), stage_resources,
                )
            )

            # Warm-up window (not recorded)
            await asyncio.sleep(level_cfg["warmup_sec"])

            # Main measurement window
            main_name = level_cfg["name"]
            state_ref["window_start"] = time.monotonic()
            current_stage[0] = main_name
            t_meas0 = time.monotonic()
            await asyncio.sleep(level_cfg["measure_sec"])
            meas_dur = time.monotonic() - t_meas0
            current_stage[0] = None

            results = []
            rec_name = None
            rec_dur = 0.0
            if recovery_clients > 0:
                stop_extra.set()
                await asyncio.gather(*tasks[recovery_clients:])
                await asyncio.gather(*(c.close() for c in clients[recovery_clients:]))

                rec_name = f"{main_name}-recovery-{recovery_clients}"
                state_ref["window_start"] = time.monotonic()
                current_stage[0] = rec_name
                t_rec0 = time.monotonic()
                await asyncio.sleep(level_cfg["recovery_sec"])
                rec_dur = time.monotonic() - t_rec0
                current_stage[0] = None

            stop_all.set()
            stop_sampler.set()
            await asyncio.gather(*tasks)
            await sampler
            await asyncio.gather(*(c.close() for c in clients))

            main_records = [r for r in stage_records if r["stage"] == main_name]
            main_resources = [s for s in stage_resources if s["stage"] == main_name]
            if recovery_clients > 0:
                recovery_records = [r for r in stage_records if r["stage"] == rec_name]
                recovery_resources = [s for s in stage_resources if s["stage"] == rec_name]
            stage_records = main_records
            stage_resources = main_resources

            # Wait up to 30 seconds for FDs to drop back to baseline + 2.
            fd_deadline = time.monotonic() + FD_RECLAIM_TIMEOUT_SEC
            fd_final = read_proc_fds(server.pid)
            while fd_final > fd_baseline + 2 and time.monotonic() < fd_deadline:
                await asyncio.sleep(0.1)
                fd_final = read_proc_fds(server.pid)
            fd_leaked = fd_final > fd_baseline + 2

            server_crashed = server.poll() is not None
            if not server_crashed:
                server.terminate()
            server.wait(timeout=10)
            if server.returncode != 0:
                server_crashed = True
            stderr_fp.close()
            stderr_fp = None
            stderr_text = stderr_path.read_text(encoding="utf-8", errors="replace")

            db_ok, db_msg = verify_db_integrity(db_path, clients)
            all_records.extend(stage_records)
            all_resources.extend(stage_resources)
            main_metrics = compute_stage_metrics(stage_records, meas_dur, stage_resources)
            results.append({
                "name": level_cfg["name"],
                "clients": n_clients,
                "is_recovery": False,
                "fd_baseline": fd_baseline,
                "fd_final": fd_final,
                "fd_leaked": fd_leaked,
                "server_crashed": server_crashed,
                "server_stderr_lines": len(stderr_text.splitlines()),
                "db_intact": db_ok,
                "db_check": db_msg,
                "metrics": main_metrics,
            })

            if recovery_clients > 0:
                all_records.extend(recovery_records)
                all_resources.extend(recovery_resources)
                rec_metrics = compute_stage_metrics(recovery_records, rec_dur, recovery_resources)
                results.append({
                    "name": f"{level_cfg['name']}-recovery-{recovery_clients}",
                    "clients": recovery_clients,
                    "is_recovery": True,
                    "fd_baseline": fd_baseline,
                    "fd_final": fd_final,
                    "fd_leaked": fd_leaked,
                    "server_crashed": server_crashed,
                    "server_stderr_lines": len(stderr_text.splitlines()),
                    "db_intact": db_ok,
                    "db_check": db_msg,
                    "metrics": rec_metrics,
                })
            return results
        finally:
            if server is not None:
                if server.poll() is None:
                    server.kill()
                    server.wait()
                if server.stdout is not None:
                    server.stdout.close()
            if stderr_fp is not None:
                stderr_fp.close()


def write_report(run_dir, summary, records, resources):
    run_dir.mkdir(parents=True, exist_ok=True)
    with (run_dir / "requests.jsonl").open("w", encoding="utf-8") as fp:
        for rec in records:
            fp.write(json.dumps(rec, separators=(",", ":")) + "\n")

    with (run_dir / "resources.csv").open("w", encoding="utf-8", newline="") as fp:
        writer = csv.DictWriter(
            fp,
            fieldnames=["ts_rel_s", "stage", "server_cpu_pct", "server_rss_kb",
                        "server_fds", "gen_cpu_pct", "loop_lag_ms"],
        )
        writer.writeheader()
        writer.writerows(resources)

    (run_dir / "summary.json").write_text(
        json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )

    lines = [
        f"# TCP Load Report — `{summary['profile']}` ({summary['verdict']})",
        "",
        f"- **Run ID**: `{summary['run_id']}`",
        f"- **Seed**: `{summary['seed']}`",
        f"- **Git revision**: `{summary['environment']['git_revision']}` (`{summary['environment']['build_config']}`)",
        f"- **OS/Kernel**: `{summary['environment']['os_kernel']}`",
        f"- **CPU/RAM**: `{summary['environment']['cpu_model']}` ({summary['environment']['cpu_cores']} cores), `{summary['environment']['ram_kb']}` KiB",
        "",
        "| Stage | Clients | Total | Success % | Timeout % | OK req/s | p50 (ms) | p95 (ms) | p99 (ms) | CPU max % | RSS max KiB | FD base→final | DB |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|",
    ]
    for st in summary["stages"]:
        m = st["metrics"]
        lines.append(
            f"| `{st['name']}` | {st['clients']} | {m['total_requests']} | "
            f"{m['success_rate_pct']:.2f}% | {m['timeout_rate_pct']:.2f}% | "
            f"{m['throughput_ok_rps']:.1f} | {m['p50_ms']:.2f} | {m['p95_ms']:.2f} | "
            f"{m['p99_ms']:.2f} | {m['server_cpu_max_pct']:.1f}% | {m['server_rss_max_kb']} | "
            f"{st['fd_baseline']}→{st['fd_final']} | {'OK' if st['db_intact'] else 'FAIL'} |"
        )
    if summary["reasons"]:
        lines.extend(["", "## Failure / Invalid Reasons"] + [f"- {r}" for r in summary["reasons"]])
    (run_dir / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


async def async_main(args):
    profile_cfg = PROFILES[args.profile]
    migrations_path = Path(__file__).resolve().parents[2] / "migrations" / "001_init.sql"
    migrations_sql = migrations_path.read_text(encoding="utf-8")

    run_id = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + f"-{args.profile}"
    out_root = Path(args.output)
    out_root.mkdir(parents=True, exist_ok=True)
    run_dir = out_root / run_id

    with tempfile.TemporaryDirectory(prefix="places-load-seed-") as seed_dir:
        seed_db = Path(seed_dir) / f"seed-{args.seed}.db"
        t_seed = time.monotonic()
        manifest_users = build_seed_db(
            seed_db, migrations_sql, args.seed,
            num_users=profile_cfg["users"],
            places_per_user=profile_cfg["places_per_user"],
        )
        seed_sec = round(time.monotonic() - t_seed, 2)

        all_records = []
        all_resources = []
        stages = []
        for level in profile_cfg["levels"]:
            cfg = dict(level)
            if args.warmup_sec is not None:
                cfg["warmup_sec"] = args.warmup_sec
            if args.measure_sec is not None:
                cfg["measure_sec"] = args.measure_sec
            stage_res = await run_level(
                args.server, seed_db, manifest_users, cfg, args.seed, all_records, all_resources
            )
            stages.extend(stage_res)

        verdict, reasons = evaluate_verdict(args.profile, stages)
        summary = {
            "run_id": run_id,
            "profile": args.profile,
            "seed": args.seed,
            "seed_build_sec": seed_sec,
            "verdict": verdict,
            "reasons": reasons,
            "environment": collect_environment(args.server, out_root, seed_dir, args.seed),
            "stages": stages,
        }
        write_report(run_dir, summary, all_records, all_resources)

    print(f"[{verdict}] run_dir={run_dir}")
    for st in stages:
        m = st["metrics"]
        print(
            f"  {st['name']}: clients={st['clients']} ok={m['ok_requests']}/{m['total_requests']} "
            f"({m['success_rate_pct']:.2f}%) rps={m['throughput_ok_rps']:.1f} "
            f"p50={m['p50_ms']:.2f}ms p95={m['p95_ms']:.2f}ms p99={m['p99_ms']:.2f}ms "
            f"fds={st['fd_baseline']}->{st['fd_final']} db={st['db_check']}"
        )
    if reasons:
        for reason in reasons:
            print(f"  REASON: {reason}", file=sys.stderr)
    return 0 if verdict == "PASS" else 1


def main():
    parser = argparse.ArgumentParser(description="IT4062 asyncio TCP load benchmark runner")
    parser.add_argument("--server", required=True, help="Path to place_server executable")
    parser.add_argument("--seed", type=int, default=4062, help="Deterministic RNG seed (default: 4062)")
    parser.add_argument("--profile", required=True, choices=sorted(PROFILES.keys()))
    parser.add_argument("--output", required=True, help="Base directory for run output folders")
    parser.add_argument("--warmup-sec", type=float, default=None, help="Override warm-up duration (s)")
    parser.add_argument("--measure-sec", type=float, default=None, help="Override measurement duration (s)")
    args = parser.parse_args()
    raise SystemExit(asyncio.run(async_main(args)))


if __name__ == "__main__":
    main()
