#!/usr/bin/env python3
"""BBT-2 same-library calibration; deliberately not the repository performance gate."""

import argparse
import json
import math
import os
import signal
import statistics
import subprocess
from pathlib import Path

MODES = (
    "create", "short", "yield", "immediate", "notify", "payload", "sync_callback", "cross_thread", "timeout",
    "mutex_fast", "mutex_contended", "signal_fast", "signal_many", "chan0", "chan1", "chan64",
    "select_ready", "select_park", "select_revoke",
)
PARKED = {"notify", "payload", "cross_thread", "mutex_contended", "signal_many", "select_park", "select_revoke"}


def terminate(_sig, _frame):
    raise KeyboardInterrupt("A/A wall budget expired")


def p99(hist, n):
    rank = math.ceil(n * 0.99)
    count = 0
    assert hist == sorted(hist) and len({b for b, _ in hist}) == len(hist)
    for bucket, occurrences in hist:
        assert 0 <= bucket < 2048 and occurrences > 0
        count += occurrences
        if count >= rank:
            exp, mantissa = divmod(bucket, 32)
            return (1 << exp) * (33 + mantissa) / 32  # upper edge
    raise ValueError("missing histogram rank")


def sample(binary, mode, workers, warm, duration, env):
    argv = [str(binary), mode, str(workers), str(warm), str(duration)]
    proc = subprocess.Popen(argv, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            start_new_session=True, env=env)
    try:
        stdout, stderr = proc.communicate(timeout=4 + (warm + duration) / 1000)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        stdout, stderr = proc.communicate(timeout=3)
        return {"argv": argv, "exit": proc.returncode, "timeout": True, "stdout": stdout, "stderr": stderr}
    except KeyboardInterrupt:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        stdout, stderr = proc.communicate(timeout=3)
        return {"argv": argv, "exit": proc.returncode, "timeout": True, "interrupted": True,
                "stdout": stdout, "stderr": stderr}
    rec = {"argv": argv, "exit": proc.returncode, "stdout": stdout, "stderr": stderr}
    if proc.returncode or stderr:
        return rec
    try:
        s = json.loads(stdout)
        n = s["completed"]
        assert s["mode"] == mode and s["workers"] == workers
        assert n > 0 and s["checksum"] > 0
        assert 0 < s["submitted"] == s["accepted"] == s["exited"]
        assert s["park_witness"] > 0 if mode in PARKED else s["park_witness"] == 0
        assert duration * 1_000_000 <= s["wall_ns"] and s["cpu_ns"] > 0
        assert sum(count for _, count in s["hist"]) == n
        rec["metrics"] = {"n": n, "throughput": n * 1e9 / s["wall_ns"], "cpu_ns_per_op": s["cpu_ns"] / n,
                          "p99_ns": p99(s["hist"], n)}
    except (AssertionError, KeyError, TypeError, ValueError) as e:
        rec["invalid"] = repr(e)
    return rec


def judge(pairs, mode):
    if any("metrics" not in r for pair in pairs for r in pair.values()):
        return {"status": "NO_CLAIM", "reason": "failed/invalid process"}
    if len(pairs) != 3:
        return {"status": "CORRECTNESS_ONLY"}
    if any(r["metrics"]["n"] < 1000 for pair in pairs for r in pair.values()):
        return {"status": "INCONCLUSIVE", "reason": "fewer than 1000 effective completions"}
    metrics = (("throughput", .05), ("p99_ns", .10), ("cpu_ns_per_op", .10))
    verdict = {"status": "CALIBRATED", "metrics": {}}
    for metric, threshold in metrics:
        if mode == "timeout" and metric == "throughput":
            continue
        a = [p["A"]["metrics"][metric] for p in pairs]
        b = [p["B"]["metrics"][metric] for p in pairs]
        absolute = mode == "timeout" and metric == "p99_ns" and statistics.median(a) < 100_000
        if absolute:
            # Near zero compare absolute P99 overshoot instead of unstable ratios.
            deltas = [y - x for x, y in zip(a, b)]
            threshold = 100_000
        else:
            deltas = [1 - y / x if metric == "throughput" else y / x - 1 for x, y in zip(a, b)]
        within = max(map(abs, deltas)) <= threshold and (max(deltas) - min(deltas)) / 2 <= threshold / 2
        if not within:
            verdict["status"] = "INCONCLUSIVE"
        verdict["metrics"][metric] = {"values": deltas, "median": statistics.median(deltas),
                                      "threshold": threshold, "unit": "ns" if absolute else "ratio",
                                      "within_noise_budget": within}
    return verdict


def main():
    signal.signal(signal.SIGTERM, terminate)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("binary", type=Path)
    ap.add_argument("library_dir", type=Path)
    ap.add_argument("output", type=Path, help="new JSONL, never replaces a run")
    ap.add_argument("--smoke", action="store_true")
    ap.add_argument("--workers", type=int, choices=(1, 2), nargs="+", default=(1, 2))
    ap.add_argument("--modes", choices=MODES, nargs="+", default=MODES)
    args = ap.parse_args()
    env = os.environ.copy()
    env.pop("LD_PRELOAD", None)
    env["LD_LIBRARY_PATH"] = str(args.library_dir.resolve(strict=True))
    binary = args.binary.resolve(strict=True)
    failed = False
    with args.output.open("x", buffering=1) as out:
        def save(obj):
            print(json.dumps(obj), file=out)
        save({"record": "plan", "smoke": args.smoke, "modes": args.modes, "workers": args.workers,
              "affinity": sorted(os.sched_getaffinity(0)), "library_dir": env["LD_LIBRARY_PATH"]})
        for workers in args.workers:
            for mode in args.modes:
                pairs = []
                for round_id in range(1 if args.smoke else 3):
                    pair = {}
                    for label in ("AB" if round_id % 2 == 0 else "BA"):
                        rec = sample(binary, mode, workers, *( (10, 35) if args.smoke else (1000, 8000) ), env)
                        pair[label] = rec
                        save({"record": "sample", "mode": mode, "workers": workers, "pair": round_id + 1,
                              "label": label, **rec})
                        if rec.get("interrupted"):
                            return 2
                    pairs.append(pair)
                    if any("metrics" not in r for r in pair.values()):
                        break
                result = judge(pairs, mode)
                save({"record": "verdict", "workers": workers, "mode": mode, **result})
                print(workers, mode, result["status"], flush=True)
                failed |= result["status"] not in {"CALIBRATED", "CORRECTNESS_ONLY"}
                if result["status"] == "NO_CLAIM" and not args.smoke:
                    return 2  # Preserve the failure; remaining cells are missing, never passed.
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
