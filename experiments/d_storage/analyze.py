#!/usr/bin/env python3
"""Analyze the mechanism D storage experiments (experiments/d_storage/README.md).

Python 3 standard library only. Run in isolated mode:

    python3 -I experiments/d_storage/analyze.py bench  RESULTS_DIR [--interval-s S]
    python3 -I experiments/d_storage/analyze.py --selftest

bench reads RESULTS_DIR/latency.csv (arm,run,i,latency_ns, from dbench --csv)
and RESULTS_DIR/runs.csv (arm,run,lines,wall_ns,sectors_before,sectors_after,
from bench.sh) and prints Markdown tables. Percentiles are nearest-rank (the
ceil(p n)-th smallest value). A p99 with n < 100 or a p95 with n < 20 is
flagged "n too small". Nothing is estimated: a missing value prints "-".
"""

import argparse
import csv
import io
import math
import os
import statistics
import sys
import tempfile

NS_PER_MS = 1_000_000
SECTOR_BYTES = 512
ARM_ORDER = ["nosync", "each", "batch5", "batch30", "atomic", "naive"]


# ---- statistics -------------------------------------------------------------

def percentile(values, p):
    """Nearest-rank percentile of a non-empty list."""
    s = sorted(values)
    k = max(1, math.ceil(p / 100.0 * len(s)))
    return s[k - 1]


def fmt(v, digits=3):
    if v is None:
        return "-"
    if isinstance(v, int):
        return str(v)
    return f"{v:.{digits}f}"


def arm_key(arm):
    return (ARM_ORDER.index(arm) if arm in ARM_ORDER else len(ARM_ORDER), arm)


# ---- bench ------------------------------------------------------------------

def load_latency(path):
    """{arm: [latency_ns, ...]} pooled over runs."""
    out = {}
    with open(path, encoding="ascii") as f:
        for row in csv.DictReader(f):
            out.setdefault(row["arm"], []).append(int(row["latency_ns"]))
    return out


def load_runs(path):
    """{arm: [dict(run, lines, wall_ns, sectors or None)]}."""
    out = {}
    with open(path, encoding="ascii") as f:
        for row in csv.DictReader(f):
            sectors = None
            if row["sectors_before"] not in ("", "NA") and row["sectors_after"] not in ("", "NA"):
                sectors = int(row["sectors_after"]) - int(row["sectors_before"])
            out.setdefault(row["arm"], []).append(dict(
                run=int(row["run"]), lines=int(row["lines"]),
                wall_ns=int(row["wall_ns"]), sectors=sectors))
    return out


def bench_report(lat, runs, interval_s):
    """The Markdown tables as a list of lines."""
    out = ["### Per-line latency (write + fflush + sync policy), all runs pooled", "",
           "| arm | n | median (ms) | p95 (ms) | p99 (ms) | max (ms) |",
           "|---|---|---|---|---|---|"]
    for arm in sorted(lat, key=arm_key):
        v = [x / NS_PER_MS for x in lat[arm]]
        n = len(v)
        p95 = fmt(percentile(v, 95)) + (" (n too small)" if n < 20 else "")
        p99 = fmt(percentile(v, 99)) + (" (n too small)" if n < 100 else "")
        out.append(f"| {arm} | {n} | {fmt(statistics.median(v))} | {p95} | {p99} "
                   f"| {fmt(max(v))} |")

    out += ["", "### Throughput and write amplification (median over runs)", "",
            "| arm | runs | lines/s | sectors per line | bytes written per line |",
            "|---|---|---|---|---|"]
    for arm in sorted(runs, key=arm_key):
        rs = runs[arm]
        rate = [r["lines"] / (r["wall_ns"] / 1e9) for r in rs if r["wall_ns"] > 0]
        spl = [r["sectors"] / r["lines"] for r in rs if r["sectors"] is not None and r["lines"]]
        med_rate = statistics.median(rate) if rate else None
        med_spl = statistics.median(spl) if spl else None
        bpl = med_spl * SECTOR_BYTES if med_spl is not None else None
        out.append(f"| {arm} | {len(rs)} | {fmt(med_rate, 1)} | {fmt(med_spl, 2)} "
                   f"| {fmt(bpl, 0)} |")

    ivl_ms = interval_s * 1000.0
    out += ["", f"### Sync cost as a share of the capture interval ({interval_s} s)", "",
            "| arm | median latency / interval (%) | p99 latency / interval (%) |",
            "|---|---|---|"]
    for arm in sorted(lat, key=arm_key):
        v = [x / NS_PER_MS for x in lat[arm]]
        out.append(f"| {arm} | {fmt(statistics.median(v) / ivl_ms * 100, 5)} "
                   f"| {fmt(percentile(v, 99) / ivl_ms * 100, 5)} |")
    return out


def cmd_bench(directory, interval_s):
    lat_path = os.path.join(directory, "latency.csv")
    runs_path = os.path.join(directory, "runs.csv")
    for p in (lat_path, runs_path):
        if not os.path.exists(p):
            sys.exit(f"{p} not found: was this directory made by bench.sh?")
    print("\n".join(bench_report(load_latency(lat_path), load_runs(runs_path), interval_s)))
    return 0


# ---- selftest ---------------------------------------------------------------

def selftest_bench(check):
    # Latencies 1..100 ms for "each": median 50.5, p95 95, p99 99, max 100.
    # batch5: 200 values, 0.5 ms each. 2 runs each.
    lat = io.StringIO()
    lat.write("arm,run,i,latency_ns\n")
    for i in range(1, 101):
        lat.write(f"each,{1 + (i > 50)},{i},{i * NS_PER_MS}\n")
    for i in range(1, 201):
        lat.write(f"batch5,{1 + (i > 100)},{i},{NS_PER_MS // 2}\n")
    runs = ("arm,run,lines,wall_ns,sectors_before,sectors_after\n"
            "each,1,50,1000000000,1000,1400\n"       # 50 lines/s, 8 sectors/line
            "each,2,50,500000000,2000,2600\n"        # 100 lines/s, 12 sectors/line
            "batch5,1,100,100000000,0,200\n"         # 1000 lines/s, 2 sectors/line
            "batch5,2,100,100000000,NA,NA\n")        # no stat file: not counted
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "latency.csv"), "w", encoding="ascii") as f:
            f.write(lat.getvalue())
        with open(os.path.join(d, "runs.csv"), "w", encoding="ascii") as f:
            f.write(runs)
        rep = bench_report(load_latency(os.path.join(d, "latency.csv")),
                           load_runs(os.path.join(d, "runs.csv")), 60)
    text = "\n".join(rep)
    check(percentile(list(range(1, 101)), 95) == 95, "p95 of 1..100")
    check(percentile(list(range(1, 101)), 99) == 99, "p99 of 1..100")
    check(percentile([7], 99) == 7, "p99 of one value")
    check("| each | 100 | 50.500 | 95.000 | 99.000 | 100.000 |" in text, "each latency row")
    check("| batch5 | 200 | 0.500 | 0.500 | 0.500 | 0.500 |" in text, "batch5 latency row")
    check("| each | 2 | 75.0 | 10.00 | 5120 |" in text, "each throughput/sectors row")
    check("| batch5 | 2 | 1000.0 | 2.00 | 1024 |" in text, "batch5 row ignores NA sectors")
    # 50.5 ms of 60 s = 0.08417 %, 99 ms = 0.16500 %
    check("| each | 0.08417 | 0.16500 |" in text, "each share of interval")
    check(text.index("| each |") < text.index("| batch5 |"), "arm order")
    small = bench_report({"nosync": [NS_PER_MS] * 5}, {}, 60)
    check(any("(n too small)" in line for line in small), "small n flagged")


def selftest():
    failures = []

    def check(cond, what):
        if not cond:
            failures.append(what)

    selftest_bench(check)
    for f in failures:
        print(f"selftest FAILED: {f}", file=sys.stderr)
    print(f"d_storage analyze.py selftest: {'FAILED' if failures else 'ok'} "
          f"({len(failures)} failures)")
    return 1 if failures else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--selftest", action="store_true", help="run on synthetic data and exit")
    ap.add_argument("cmd", nargs="?", choices=["bench"])
    ap.add_argument("dir", nargs="?")
    ap.add_argument("--interval-s", type=float, default=60.0,
                    help="capture interval for the share-of-interval table (default 60)")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.cmd or not a.dir:
        ap.error("need a command and a results directory")
    return cmd_bench(a.dir, a.interval_s)


if __name__ == "__main__":
    sys.exit(main())
