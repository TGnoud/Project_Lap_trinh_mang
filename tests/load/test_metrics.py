"""Unit & smoke verification for tests/load/metrics.py and tests/load/run.py (D24/W4)."""

from collections import Counter
import json
from pathlib import Path
import random
import shutil
import sqlite3
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from metrics import (
    CATEGORIES,
    choose_command,
    compute_stage_metrics,
    detect_generator_saturation,
    evaluate_verdict,
    percentile,
)
from run import build_seed_db


def test_percentiles_and_metrics():
    assert percentile([], 50) == 0.0
    assert percentile([42.0], 95) == 42.0
    vals = [float(i) for i in range(1, 101)]  # 1..100
    assert abs(percentile(vals, 50) - 50.5) < 1e-6
    assert abs(percentile(vals, 95) - 95.05) < 1e-6
    assert abs(percentile(vals, 99) - 99.01) < 1e-6
    assert percentile(vals, 0) == 1.0
    assert percentile(vals, 100) == 100.0

    records = [
        {"command": "PLACE.LIST", "status": "ok", "error_code": None, "latency_ms": 10.0},
        {"command": "PLACE.LIST", "status": "ok", "error_code": None, "latency_ms": 20.0},
        {"command": "PLACE.GET", "status": "ok", "error_code": None, "latency_ms": 30.0},
        {"command": "PLACE.UPDATE", "status": "error", "error_code": "DB_BUSY", "latency_ms": 40.0},
        {"command": "SYNC.PULL", "status": "timeout", "error_code": "TIMEOUT", "latency_ms": 2000.0},
    ]
    resources = [
        {"server_cpu_pct": 12.5, "server_rss_kb": 4096, "server_fds": 25, "gen_cpu_pct": 10.0, "loop_lag_ms": 1.2},
        {"server_cpu_pct": 27.5, "server_rss_kb": 4200, "server_fds": 26, "gen_cpu_pct": 15.0, "loop_lag_ms": 2.4},
    ]
    m = compute_stage_metrics(records, 2.0, resources)
    assert m["total_requests"] == 5
    assert m["ok_requests"] == 3
    assert m["error_requests"] == 1
    assert m["timeout_requests"] == 1
    assert m["success_rate_pct"] == 60.0
    assert m["error_rate_pct"] == 20.0
    assert m["timeout_rate_pct"] == 20.0
    assert m["throughput_ok_rps"] == 1.5
    assert m["p50_ms"] == 30.0
    assert m["server_cpu_avg_pct"] == 20.0
    assert m["server_cpu_max_pct"] == 27.5
    assert m["server_rss_max_kb"] == 4200
    assert m["server_fds_max"] == 26
    assert m["error_codes"] == {"DB_BUSY": 1, "TIMEOUT": 1}
    assert m["generator_saturated"] is False


def test_workload_distribution():
    rng = random.Random(4062)
    counts = Counter(choose_command(rng, has_places=True) for _ in range(20000))
    expected = {
        "PLACE.LIST": 0.45,
        "PLACE.GET": 0.20,
        "PLACE.CREATE": 0.10,
        "PLACE.UPDATE": 0.10,
        "PLACE.DELETE": 0.05,
        "SYNC.PULL": 0.10,
    }
    for cmd, share in expected.items():
        actual = counts[cmd] / 20000.0
        assert abs(actual - share) < 0.015, (cmd, actual, share)

    # Without places, GET/UPDATE/DELETE fall back to CREATE.
    empty_cmds = {choose_command(rng, has_places=False) for _ in range(500)}
    assert not (empty_cmds & {"PLACE.GET", "PLACE.UPDATE", "PLACE.DELETE"})


def test_verdict_and_saturation():
    assert detect_generator_saturation([
        {"gen_cpu_pct": 96.0, "loop_lag_ms": 300.0},
        {"gen_cpu_pct": 98.0, "loop_lag_ms": 280.0},
        {"gen_cpu_pct": 99.0, "loop_lag_ms": 260.0},
    ]) is True
    assert detect_generator_saturation([
        {"gen_cpu_pct": 96.0, "loop_lag_ms": 300.0},
        {"gen_cpu_pct": 40.0, "loop_lag_ms": 10.0},
        {"gen_cpu_pct": 99.0, "loop_lag_ms": 260.0},
    ]) is False

    good_stage = {
        "name": "gate-100",
        "is_recovery": False,
        "server_crashed": False,
        "db_intact": True,
        "fd_leaked": False,
        "metrics": {
            "total_requests": 20000,
            "success_rate_pct": 99.8,
            "p95_ms": 42.0,
            "throughput_ok_rps": 150.0,
            "generator_saturated": False,
        },
    }
    assert evaluate_verdict("gate", [good_stage]) == ("PASS", [])

    slow_gate = {**good_stage, "metrics": {**good_stage["metrics"], "throughput_ok_rps": 85.0}}
    v, reasons = evaluate_verdict("gate", [slow_gate])
    assert v == "FAIL" and any("throughput" in r for r in reasons)

    sat_stage = {**good_stage, "metrics": {**good_stage["metrics"], "generator_saturated": True}}
    v, _ = evaluate_verdict("gate", [sat_stage])
    assert v == "INVALID"

    bad_rec = {
        **good_stage,
        "name": "stress-200-recovery-20",
        "is_recovery": True,
        "metrics": {**good_stage["metrics"], "p95_ms": 750.0},
    }
    v, reasons = evaluate_verdict("stress", [{**good_stage, "name": "stress-200"}, bad_rec])
    assert v == "FAIL" and any("recovery p95" in r for r in reasons)


def test_deterministic_seed():
    migrations = (Path(__file__).resolve().parents[2] / "migrations" / "001_init.sql").read_text("utf-8")
    with tempfile.TemporaryDirectory(prefix="places-seed-test-") as tmp:
        db1 = Path(tmp) / "s1.db"
        db2 = Path(tmp) / "s2.db"
        m1 = build_seed_db(db1, migrations, seed=4062, num_users=5, places_per_user=15)
        m2 = build_seed_db(db2, migrations, seed=4062, num_users=5, places_per_user=15)
        assert m1 == m2
        assert len(m1) == 5 and all(len(u["places"]) == 15 for u in m1)

        conn = sqlite3.connect(db1)
        try:
            cats = dict(conn.execute("SELECT category, count(*) FROM places GROUP BY category").fetchall())
            assert set(cats.keys()) == set(CATEGORIES)
            assert all(v == 15 for v in cats.values())
            assert conn.execute("SELECT count(*) FROM change_log").fetchone() == (75,)
        finally:
            conn.close()


def test_seed_db_checkpointed_single_file():
    migrations = (Path(__file__).resolve().parents[2] / "migrations" / "001_init.sql").read_text("utf-8")
    with tempfile.TemporaryDirectory(prefix="places-seed-ckpt-") as tmp:
        seed_db = Path(tmp) / "seed.db"
        copy_db = Path(tmp) / "copy.db"
        build_seed_db(seed_db, migrations, seed=4062, num_users=3, places_per_user=10)

        assert not Path(f"{seed_db}-wal").exists()
        conn = sqlite3.connect(seed_db)
        try:
            journal_mode = conn.execute("PRAGMA journal_mode").fetchone()[0]
            assert journal_mode.lower() == "delete", journal_mode
        finally:
            conn.close()

        shutil.copy2(seed_db, copy_db)
        conn = sqlite3.connect(copy_db)
        try:
            assert conn.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
            assert conn.execute("SELECT count(*) FROM users").fetchone() == (3,)
            assert conn.execute("SELECT count(*) FROM places").fetchone() == (30,)
            assert conn.execute("SELECT count(*) FROM change_log").fetchone() == (30,)
        finally:
            conn.close()


def test_smoke_runner(server_path):
    runner = Path(__file__).resolve().parent / "run.py"
    with tempfile.TemporaryDirectory(prefix="places-load-smoke-") as tmp:
        out_dir = Path(tmp) / "out"
        proc = subprocess.run(
            [
                sys.executable, str(runner),
                "--server", server_path,
                "--seed", "4062",
                "--profile", "smoke",
                "--output", str(out_dir),
            ],
            capture_output=True,
            text=True,
            timeout=30,
        )
        assert proc.returncode == 0, proc.stdout + proc.stderr
        run_dirs = list(out_dir.iterdir())
        assert len(run_dirs) == 1
        run_dir = run_dirs[0]
        for fname in ("requests.jsonl", "resources.csv", "summary.json", "report.md"):
            assert (run_dir / fname).is_file(), fname

        summary = json.loads((run_dir / "summary.json").read_text("utf-8"))
        assert summary["verdict"] == "PASS"
        assert summary["seed"] == 4062
        assert summary["stages"][0]["db_intact"] is True
        assert summary["stages"][0]["fd_leaked"] is False
        assert summary["stages"][0]["metrics"]["total_requests"] > 0
        assert summary["stages"][0]["metrics"]["success_rate_pct"] >= 99.0

        req_lines = (run_dir / "requests.jsonl").read_text("utf-8").strip().splitlines()
        assert len(req_lines) == summary["stages"][0]["metrics"]["total_requests"]


if __name__ == "__main__":
    test_percentiles_and_metrics()
    test_workload_distribution()
    test_verdict_and_saturation()
    test_deterministic_seed()
    test_seed_db_checkpointed_single_file()
    if len(sys.argv) > 1:
        test_smoke_runner(sys.argv[1])
