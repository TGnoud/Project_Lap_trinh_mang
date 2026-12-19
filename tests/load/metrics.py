"""Pure metrics, workload distribution and PASS/FAIL/INVALID evaluation for TCP load tests."""

from collections import Counter
import math


CATEGORIES = ("FOOD", "COFFEE", "CINEMA", "FASHION", "OTHER")

# Cumulative workload weights from PLAN.md section 7:
# 45% list, 20% get, 10% create, 10% update, 5% delete, 10% sync.
WORKLOAD_CDF = (
    (0.45, "PLACE.LIST"),
    (0.65, "PLACE.GET"),
    (0.75, "PLACE.CREATE"),
    (0.85, "PLACE.UPDATE"),
    (0.90, "PLACE.DELETE"),
    (1.00, "SYNC.PULL"),
)


def choose_command(rng, has_places):
    u = rng.random()
    cmd = "SYNC.PULL"
    for threshold, name in WORKLOAD_CDF:
        if u < threshold:
            cmd = name
            break
    if not has_places and cmd in ("PLACE.GET", "PLACE.UPDATE", "PLACE.DELETE"):
        return "PLACE.CREATE"
    return cmd


def percentile(sorted_values, pct):
    if not sorted_values:
        return 0.0
    if pct <= 0.0:
        return float(sorted_values[0])
    if pct >= 100.0:
        return float(sorted_values[-1])
    pos = (len(sorted_values) - 1) * (pct / 100.0)
    lo = int(math.floor(pos))
    hi = int(math.ceil(pos))
    if lo == hi:
        return float(sorted_values[lo])
    frac = pos - lo
    return float(sorted_values[lo] * (1.0 - frac) + sorted_values[hi] * frac)


def detect_generator_saturation(resource_samples, cpu_threshold=95.0, lag_threshold_ms=250.0,
                                consecutive_required=3):
    streak = 0
    for sample in resource_samples:
        if (
            sample.get("gen_cpu_pct", 0.0) >= cpu_threshold
            and sample.get("loop_lag_ms", 0.0) >= lag_threshold_ms
        ):
            streak += 1
            if streak >= consecutive_required:
                return True
        else:
            streak = 0
    return False


def compute_stage_metrics(records, duration_sec, resource_samples):
    total = len(records)
    ok_count = sum(1 for r in records if r["status"] == "ok")
    timeout_count = sum(1 for r in records if r["status"] == "timeout")
    error_count = total - ok_count - timeout_count

    latencies = sorted(float(r["latency_ms"]) for r in records)
    ok_latencies = sorted(float(r["latency_ms"]) for r in records if r["status"] == "ok")

    by_command = {}
    cmd_groups = {}
    for r in records:
        cmd_groups.setdefault(r["command"], []).append(r)
    for cmd, items in sorted(cmd_groups.items()):
        c_lat = sorted(float(x["latency_ms"]) for x in items)
        c_ok = sum(1 for x in items if x["status"] == "ok")
        by_command[cmd] = {
            "total": len(items),
            "ok": c_ok,
            "errors": sum(1 for x in items if x["status"] == "error"),
            "timeouts": sum(1 for x in items if x["status"] == "timeout"),
            "p50_ms": round(percentile(c_lat, 50.0), 3),
            "p95_ms": round(percentile(c_lat, 95.0), 3),
            "p99_ms": round(percentile(c_lat, 99.0), 3),
        }

    error_codes = dict(Counter(
        r["error_code"] for r in records if r["status"] != "ok" and r.get("error_code")
    ))

    srv_cpus = [float(s["server_cpu_pct"]) for s in resource_samples] if resource_samples else [0.0]
    srv_rss = [int(s["server_rss_kb"]) for s in resource_samples] if resource_samples else [0]
    srv_fds = [int(s["server_fds"]) for s in resource_samples] if resource_samples else [0]
    gen_cpus = [float(s["gen_cpu_pct"]) for s in resource_samples] if resource_samples else [0.0]
    loop_lags = [float(s["loop_lag_ms"]) for s in resource_samples] if resource_samples else [0.0]

    dur = max(float(duration_sec), 1e-6)
    return {
        "duration_sec": round(dur, 3),
        "total_requests": total,
        "ok_requests": ok_count,
        "error_requests": error_count,
        "timeout_requests": timeout_count,
        "success_rate_pct": round((ok_count / total * 100.0) if total else 0.0, 3),
        "error_rate_pct": round((error_count / total * 100.0) if total else 0.0, 3),
        "timeout_rate_pct": round((timeout_count / total * 100.0) if total else 0.0, 3),
        "throughput_ok_rps": round(ok_count / dur, 3),
        "p50_ms": round(percentile(latencies, 50.0), 3),
        "p95_ms": round(percentile(latencies, 95.0), 3),
        "p99_ms": round(percentile(latencies, 99.0), 3),
        "ok_p95_ms": round(percentile(ok_latencies, 95.0), 3),
        "max_ms": round(latencies[-1], 3) if latencies else 0.0,
        "by_command": by_command,
        "error_codes": error_codes,
        "server_cpu_avg_pct": round(sum(srv_cpus) / len(srv_cpus), 2),
        "server_cpu_max_pct": round(max(srv_cpus), 2),
        "server_rss_max_kb": max(srv_rss),
        "server_fds_max": max(srv_fds),
        "gen_cpu_max_pct": round(max(gen_cpus), 2),
        "loop_lag_max_ms": round(max(loop_lags), 2),
        "generator_saturated": detect_generator_saturation(resource_samples),
    }


def evaluate_verdict(profile, stages):
    reasons = []
    if not stages:
        return "FAIL", ["no stages executed"]
    if any(s["metrics"].get("generator_saturated") for s in stages):
        return "INVALID", ["load generator saturated (CPU >= 95% and event loop lag >= 250 ms)"]

    for stage in stages:
        name = stage["name"]
        m = stage["metrics"]
        if stage.get("server_crashed"):
            reasons.append(f"{name}: server crashed or exited non-zero")
        if not stage.get("db_intact", False):
            reasons.append(f"{name}: DB integrity or committed-mutation verification failed")
        if stage.get("fd_leaked", False):
            reasons.append(
                f"{name}: server FD count did not return within baseline+2 "
                f"(baseline={stage.get('fd_baseline')}, final={stage.get('fd_final')})"
            )
        if m["total_requests"] == 0:
            reasons.append(f"{name}: zero measured requests")
            continue

        if profile in ("baseline", "smoke"):
            if m["success_rate_pct"] < 99.0:
                reasons.append(f"{name}: success_rate {m['success_rate_pct']}% < 99.0%")
            if m["p95_ms"] > 500.0:
                reasons.append(f"{name}: p95 {m['p95_ms']} ms > 500.0 ms")
        elif profile == "gate":
            if m["success_rate_pct"] < 99.0:
                reasons.append(f"{name}: success_rate {m['success_rate_pct']}% < 99.0%")
            if m["p95_ms"] > 500.0:
                reasons.append(f"{name}: p95 {m['p95_ms']} ms > 500.0 ms")
            if m["throughput_ok_rps"] < 100.0:
                reasons.append(f"{name}: throughput {m['throughput_ok_rps']} req/s < 100.0 req/s")
        elif profile == "stress":
            if stage.get("is_recovery"):
                if m["success_rate_pct"] < 99.0:
                    reasons.append(f"{name}: recovery success_rate {m['success_rate_pct']}% < 99.0%")
                if m["p95_ms"] > 500.0:
                    reasons.append(f"{name}: recovery p95 {m['p95_ms']} ms > 500.0 ms")
        else:
            reasons.append(f"unknown profile: {profile}")

    return ("PASS", []) if not reasons else ("FAIL", reasons)
