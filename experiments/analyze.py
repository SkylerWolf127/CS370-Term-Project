#!/usr/bin/env python3
"""Analyze plantsense mechanism E experiments (experiments/README.md).

Python 3 standard library only. Run in isolated mode:

    python3 -I experiments/analyze.py e1 experiments/results/e1
    python3 -I experiments/analyze.py e2 experiments/results/e2
    python3 -I experiments/analyze.py e3 experiments/results/e3
    python3 -I experiments/analyze.py e4 experiments/results/e4
    python3 -I experiments/analyze.py sample --root PID --seconds 300 --out F --model M
    python3 -I experiments/analyze.py --selftest

Prints Markdown tables: n, min, median, p95, max per condition. p95 is the
nearest-rank percentile (the ceil(0.95 n)-th smallest value); with n < 20 it
is shown but flagged "n too small", because then it is just the maximum or
close to it. Nothing here estimates or fills in a missing value: an empty
condition prints n = 0 and dashes.

Metrics CSV rows (include/metrics.h), all times CLOCK_MONOTONIC ns:
    read,model,sensor,incarnation,seq,t_sched,t_start,t_done,ok,err
    recv,sensor,incarnation,seq,t_done,t_recv
    tick,tick_no,t_tick,cam_used,soil_used,cam_inc,soil_inc
    # start,role,pid,mono
"""

import argparse
import glob
import math
import os
import re
import statistics
import sys
import tempfile
import time

NS_PER_MS = 1_000_000
P95_MIN_N = 20


# ---- statistics -------------------------------------------------------------

def percentile(values, p):
    """Nearest-rank percentile of a non-empty list."""
    s = sorted(values)
    k = max(1, math.ceil(p / 100.0 * len(s)))
    return s[k - 1]


def summary(values):
    """(n, min, median, p95, max); None entries when there are no values."""
    if not values:
        return (0, None, None, None, None)
    return (len(values), min(values), statistics.median(values),
            percentile(values, 95), max(values))


def fmt(v, digits=1):
    if v is None:
        return "-"
    if isinstance(v, int):
        return str(v)
    return f"{v:.{digits}f}"


def table_header(first, unit):
    return [f"| {first} | n | min ({unit}) | median ({unit}) | p95 ({unit}) | max ({unit}) |",
            "|---|---|---|---|---|---|"]


def table_row(label, values, digits=1):
    n, lo, med, p95, hi = summary(values)
    p95s = fmt(p95, digits)
    if n and n < P95_MIN_N:
        p95s += " (n too small)"
    return f"| {label} | {n} | {fmt(lo, digits)} | {fmt(med, digits)} | {p95s} | {fmt(hi, digits)} |"


# ---- loading ----------------------------------------------------------------

class Metrics:
    def __init__(self):
        self.reads = []   # dicts
        self.recvs = []
        self.ticks = []
        self.starts = []  # (role, pid, mono)


def load_metrics(paths):
    m = Metrics()
    for path in paths:
        with open(path, encoding="ascii", errors="replace") as f:
            for line in f:
                line = line.strip()
                if line.startswith("# start,"):
                    _, role, pid, mono = line[2:].split(",")
                    m.starts.append((role, int(pid), int(mono), path))
                    continue
                if not line or line.startswith("#"):
                    continue
                c = line.split(",")
                try:
                    if c[0] == "read" and len(c) == 10:
                        m.reads.append(dict(model=c[1], sensor=c[2], inc=int(c[3]),
                                            seq=int(c[4]), t_sched=int(c[5]),
                                            t_start=int(c[6]), t_done=int(c[7]),
                                            ok=c[8] == "1", err=int(c[9]), file=path))
                    elif c[0] == "recv" and len(c) == 6:
                        m.recvs.append(dict(sensor=c[1], inc=int(c[2]), seq=int(c[3]),
                                            t_done=int(c[4]), t_recv=int(c[5]), file=path))
                    elif c[0] == "tick" and len(c) == 7:
                        m.ticks.append(dict(no=int(c[1]), t=int(c[2]), cam=int(c[3]),
                                            soil=int(c[4]), cam_inc=int(c[5]),
                                            soil_inc=int(c[6]), file=path))
                except ValueError:
                    print(f"warning: {path}: bad row: {line}", file=sys.stderr)
    return m


def read_meta(directory):
    meta = {}
    path = os.path.join(directory, "meta.txt")
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                if "=" in line:
                    k, v = line.strip().split("=", 1)
                    meta[k] = v
    return meta


def interval_ns(meta):
    if "interval" not in meta:
        sys.exit("meta.txt has no interval=: was this directory made by an experiment script?")
    return int(meta["interval"]) * 1_000_000_000


# ---- per-run computations ------------------------------------------------------

def soil_lateness_ms(m):
    return [(r["t_start"] - r["t_sched"]) / NS_PER_MS for r in m.reads if r["sensor"] == "soil"]


def tick_deviation_ms(m, ivl_ns):
    out = []
    by_file = {}
    for t in m.ticks:
        by_file.setdefault(t["file"], []).append(t)
    for ticks in by_file.values():
        ticks.sort(key=lambda t: t["t"])
        for a, b in zip(ticks, ticks[1:]):
            out.append(abs((b["t"] - a["t"]) - ivl_ns) / NS_PER_MS)
    return out


def readings_lost(m, sensor):
    """(lost, total): reads of `sensor` no tick consumed, among reads that
    finished before the last tick of their file (the shutdown tail is not a loss)."""
    used = set()
    last_tick = {}
    for t in m.ticks:
        key = "cam" if sensor == "camera" else "soil"
        if t[key] >= 0:
            used.add((t["file"], t[key + "_inc"] if key == "cam" else t["soil_inc"], t[key]))
        last_tick[t["file"]] = max(last_tick.get(t["file"], 0), t["t"])
    lost = total = 0
    for r in m.reads:
        if r["sensor"] != sensor or r["t_done"] > last_tick.get(r["file"], 0):
            continue
        total += 1
        if (r["file"], r["inc"], r["seq"]) not in used:
            lost += 1
    return lost, total


def gap_lost(before, after, ivl_ns):
    """Arrival times of one sensor at the hub just before and after an outage:
    (gap in ms, readings lost) with lost = round(gap / interval) - 1, >= 0."""
    gap = after - before
    return gap / NS_PER_MS, max(0, round(gap / ivl_ns) - 1)


# ---- experiments -----------------------------------------------------------------

def cmd_e1(directory):
    meta = read_meta(directory)
    ivl = interval_ns(meta)
    groups = {}
    for path in sorted(glob.glob(os.path.join(directory, "*_d*_b*.csv"))):
        mo = re.match(r"(multi|inproc)_d(\d+)_b\d+\.csv$", os.path.basename(path))
        if mo:
            groups.setdefault((mo.group(1), int(mo.group(2))), []).append(path)
    if not groups:
        sys.exit(f"no <model>_d<delay>_b<block>.csv files in {directory}")
    print(f"# E1 isolation (interval {ivl // 1_000_000_000} s)\n")
    print("## Soil lateness: t_start - t_sched\n")
    print("\n".join(table_header("model, camera delay", "ms")))
    data = {k: load_metrics(v) for k, v in sorted(groups.items())}
    for (model, delay), m in data.items():
        print(table_row(f"{model}, {delay} s", soil_lateness_ms(m)))
    print("\n## Tick interval deviation: |tick gap - interval|\n")
    print("\n".join(table_header("model, camera delay", "ms")))
    for (model, delay), m in data.items():
        print(table_row(f"{model}, {delay} s", tick_deviation_ms(m, ivl)))
    print("\n## Readings lost (read but never used by a tick)\n")
    print("| model, camera delay | soil lost / read | camera lost / read |")
    print("|---|---|---|")
    for (model, delay), m in data.items():
        sl, st = readings_lost(m, "soil")
        cl, ct = readings_lost(m, "camera")
        print(f"| {model}, {delay} s | {sl} / {st} | {cl} / {ct} |")


def load_kills(directory):
    kills = []
    with open(os.path.join(directory, "kills.csv"), encoding="ascii") as f:
        for line in f:
            if line.startswith("model,") or not line.strip():
                continue
            model, target, t_kill, pid = line.strip().split(",")
            kills.append(dict(model=model, target=target, t=int(t_kill), pid=int(pid)))
    return kills


def supervisor_restarts(directory):
    """[(child, mono)] of RESTART lines in supervisor.log."""
    out = []
    path = os.path.join(directory, "supervisor.log")
    if os.path.exists(path):
        with open(path, encoding="ascii", errors="replace") as f:
            for line in f:
                mo = re.search(r"child=(\w+) event=RESTART .* mono=(\d+)", line)
                if mo:
                    out.append((mo.group(1), int(mo.group(2))))
    return out


def first_after(times, t):
    later = [x for x in times if x > t]
    return min(later) if later else None


def last_before(times, t):
    earlier = [x for x in times if x <= t]
    return max(earlier) if earlier else None


def cmd_e2(directory):
    meta = read_meta(directory)
    ivl = interval_ns(meta)
    kills = load_kills(directory)
    multi = load_metrics(sorted(glob.glob(os.path.join(directory, "multi_*.csv"))))
    inproc = load_metrics(sorted(glob.glob(os.path.join(directory, "inproc_*.csv"))))
    restarts = supervisor_restarts(directory)
    rows = {}
    for k in kills:
        key = (k["model"], k["target"])
        r = rows.setdefault(key, dict(respawn=[], fresh=[], gap_cam=[], gap_soil=[],
                                      lost_cam=[], lost_soil=[]))
        t = k["t"]
        if k["model"] == "multi":
            m = multi
            hub_times = {s: [x["t_recv"] for x in m.recvs if x["sensor"] == s]
                         for s in ("camera", "soil")}
            rs = first_after([mono for child, mono in restarts if child == k["target"]], t)
            if k["target"] == "hub":
                fresh = first_after([x["t_recv"] for x in m.recvs], t)
            else:
                prev = [x for x in m.recvs if x["sensor"] == k["target"] and x["t_recv"] <= t]
                inc = max((x["inc"] for x in prev), default=0)
                fresh = first_after([x["t_recv"] for x in m.recvs
                                     if x["sensor"] == k["target"] and x["inc"] > inc], t)
        else:
            m = inproc
            hub_times = {s: [x["t_done"] for x in m.reads if x["sensor"] == s]
                         for s in ("camera", "soil")}
            rs = first_after([mono for role, _, mono, _ in m.starts if role == "inproc"], t)
            fresh = first_after([x["t_done"] for x in m.reads], t)
        if rs is not None:
            r["respawn"].append((rs - t) / NS_PER_MS)
        if fresh is not None:
            r["fresh"].append((fresh - t) / NS_PER_MS)
        for s, short in (("camera", "cam"), ("soil", "soil")):
            if s == k["target"]:
                continue  # the killed sensor itself is not "the other sensor"
            b, a = last_before(hub_times[s], t), first_after(hub_times[s], t)
            if b is not None and a is not None:
                g, lost = gap_lost(b, a, ivl)
                r["gap_" + short].append(g)
                r["lost_" + short].append(lost)
    print(f"# E2 recovery (interval {ivl // 1_000_000_000} s)\n")
    for title, field, unit in (("Kill -> respawn", "respawn", "ms"),
                               ("Kill -> first fresh reading at the hub", "fresh", "ms"),
                               ("Other sensor: camera gap at the hub", "gap_cam", "ms"),
                               ("Other sensor: soil gap at the hub", "gap_soil", "ms"),
                               ("Other sensor: camera readings lost", "lost_cam", "count"),
                               ("Other sensor: soil readings lost", "lost_soil", "count")):
        print(f"## {title}\n")
        print("\n".join(table_header("model, killed", unit)))
        for (model, target), r in sorted(rows.items()):
            if (field.endswith("_cam") and target == "camera") or \
               (field.endswith("_soil") and target == "soil"):
                continue  # not "the other sensor" for this kill
            print(table_row(f"{model}, {target}", r[field], 0 if unit == "count" else 1))
        print()


def load_samples(path):
    rows = []
    with open(path, encoding="ascii") as f:
        for line in f:
            if line.startswith("t_mono") or not line.strip():
                continue
            c = line.strip().split(",")
            rows.append(dict(t=int(c[0]), self_ticks=int(c[1]), child_ticks=int(c[2]),
                             rss_kb=int(c[3]), rss_all_kb=int(c[4]), nproc=int(c[5])))
    return rows


def cpu_percent(samples, clk_tck):
    """Per sampling interval: (tree CPU %, of which reaped children %)."""
    tree, kids = [], []
    for a, b in zip(samples, samples[1:]):
        dt = (b["t"] - a["t"]) / 1e9
        if dt <= 0:
            continue
        d_all = (b["self_ticks"] + b["child_ticks"]) - (a["self_ticks"] + a["child_ticks"])
        d_kid = b["child_ticks"] - a["child_ticks"]
        tree.append(100.0 * d_all / clk_tck / dt)
        kids.append(100.0 * d_kid / clk_tck / dt)
    return tree, kids


def cmd_e3(directory):
    meta = read_meta(directory)
    clk = int(meta.get("clk_tck", os.sysconf("SC_CLK_TCK")))
    print("# E3 overhead\n")
    stats = {}
    for model in ("multi", "inproc"):
        samples = []
        for path in sorted(glob.glob(os.path.join(directory, f"{model}_b*_samples.csv"))):
            s = load_samples(path)
            tree, kids = cpu_percent(s, clk)
            st = stats.setdefault(model, dict(cpu=[], kids=[], rss=[]))
            st["cpu"] += tree
            st["kids"] += kids
            st["rss"] += [x["rss_kb"] / 1024.0 for x in s]
            samples += s
    print("## CPU: whole process tree, utime + stime (incl. reaped children)\n")
    print("\n".join(table_header("model", "%")))
    for model, st in stats.items():
        print(table_row(model, st["cpu"], 2))
    print("\n## CPU: reaped children only (rpicam-still, gpioget)\n")
    print("\n".join(table_header("model", "%")))
    for model, st in stats.items():
        print(table_row(model, st["kids"], 2))
    print("\n## Resident memory: plantsense processes summed\n")
    print("\n".join(table_header("model", "MiB")))
    for model, st in stats.items():
        print(table_row(model, st["rss"], 2))
    m = load_metrics(sorted(glob.glob(os.path.join(directory, "multi_b*.csv"))))
    lat = [(r["t_recv"] - r["t_done"]) / 1000.0 for r in m.recvs]
    print("\n## IPC latency: t_recv - t_done (multi)\n")
    print("\n".join(table_header("sensor", "us")))
    for s in ("camera", "soil"):
        print(table_row(s, [(r["t_recv"] - r["t_done"]) / 1000.0
                            for r in m.recvs if r["sensor"] == s]))
    print(table_row("both", lat))


def cmd_e4(directory):
    path = os.path.join(directory, "crashloop.txt")
    kv = {}
    with open(path, encoding="ascii") as f:
        for line in f:
            if "=" in line:
                k, v = line.strip().split("=", 1)
                kv[k] = v
    restarts = [(c, mono) for c, mono in supervisor_restarts(directory) if c == "camera"]
    print("# E4 crash loop\n")
    print("| quantity | value |")
    print("|---|---|")
    for k in ("run_seconds", "camera_restarts", "hub_restarts", "soil_restarts",
              "cpu_user_s", "cpu_sys_s", "children_cpu_user_s", "children_cpu_sys_s"):
        print(f"| {k} | {kv.get(k, '-')} |")
    if restarts:
        start = int(kv.get("start_mono", restarts[0][1]))
        offs = ", ".join(f"{(mono - start) / 1e9:.2f}" for _, mono in restarts)
        print(f"\nCamera restarts at (s after start): {offs}")


# ---- /proc sampler (e3) ---------------------------------------------------------------

def proc_table():
    """{pid: (ppid, comm, utime+stime, cutime+cstime)} for every process we can read."""
    out = {}
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            with open(f"/proc/{d}/stat", encoding="ascii", errors="replace") as f:
                s = f.read()
        except OSError:
            continue
        lp, rp = s.find("("), s.rfind(")")
        comm = s[lp + 1:rp]
        f = s[rp + 2:].split()
        # after the comm: state(0) ppid(1) ... utime(11) stime(12) cutime(13) cstime(14)
        out[int(d)] = (int(f[1]), comm, int(f[11]) + int(f[12]), int(f[13]) + int(f[14]))
    return out


def rss_kb(pid):
    try:
        with open(f"/proc/{pid}/status", encoding="ascii", errors="replace") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def tree_of(table, root):
    kids = {}
    for pid, (ppid, _, _, _) in table.items():
        kids.setdefault(ppid, []).append(pid)
    out, todo = [], [root]
    while todo:
        p = todo.pop()
        if p in table:
            out.append(p)
            todo += kids.get(p, [])
    return out


def cmd_sample(root, seconds, period, out_path):
    deadline = time.monotonic() + seconds
    with open(out_path, "w", encoding="ascii") as out:
        out.write("t_mono_ns,self_ticks,child_ticks,rss_kb_plantsense,rss_kb_all,nproc\n")
        nxt = time.monotonic()
        while time.monotonic() < deadline:
            table = proc_table()
            pids = tree_of(table, root)
            if not pids:
                print(f"sample: process {root} is gone", file=sys.stderr)
                break
            self_t = sum(table[p][2] for p in pids)
            child_t = sum(table[p][3] for p in pids)
            ours = [p for p in pids if table[p][1].startswith(("ps-", "plantsense"))]
            out.write(f"{time.monotonic_ns()},{self_t},{child_t},"
                      f"{sum(rss_kb(p) for p in ours)},{sum(rss_kb(p) for p in pids)},"
                      f"{len(pids)}\n")
            out.flush()
            nxt += period
            time.sleep(max(0.0, nxt - time.monotonic()))


# ---- self-test ---------------------------------------------------------------------

def selftest():
    failures = []

    def check(cond, what):
        if not cond:
            failures.append(what)

    vals = list(range(1, 101))
    check(summary(vals) == (100, 1, 50.5, 95, 100), "summary 1..100")
    check(percentile([5], 95) == 5, "p95 of one value")
    check(percentile(list(range(1, 21)), 95) == 19, "p95 of 1..20 is the 19th")
    check(percentile([3, 1, 2], 50) == 2, "unsorted input")
    check(summary([]) == (0, None, None, None, None), "empty")
    check("n too small" in table_row("x", list(range(10))), "flag n < 20")
    check("n too small" not in table_row("x", list(range(20))), "no flag at n = 20")
    check(table_row("x", []) == "| x | 0 | - | - | - | - |", "empty row")

    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "multi_d0_b1.csv")
        ivl = 20 * 1_000_000_000
        rows = ["# start,hub,1,0"]
        for k in range(1, 6):  # soil late by k ms; reading 3 never used
            base = k * ivl
            rows.append(f"read,multi,soil,1,{k},{base},{base + k * NS_PER_MS},{base + 9 * NS_PER_MS},1,0")
            rows.append(f"read,multi,camera,1,{k},{base},{base},{base + 2000 * NS_PER_MS},1,0")
        for k in (1, 2, 4, 5, 6):  # no tick 3; tick 6 found nothing new
            used = k if k <= 5 else -1
            t = k * ivl + 2000 * NS_PER_MS + (5 * NS_PER_MS if k == 2 else 0)
            rows.append(f"tick,{k},{t},{used},{used},1,1")
        with open(p, "w", encoding="ascii") as f:
            f.write("\n".join(rows) + "\n")
        m = load_metrics([p])
        check(sorted(soil_lateness_ms(m)) == [1.0, 2.0, 3.0, 4.0, 5.0], "soil lateness")
        dev = tick_deviation_ms(m, ivl)
        # gaps: ivl + 5 ms, 2 ivl - 5 ms (tick 3 missing), ivl, ivl
        check(sorted(dev) == [0.0, 0.0, 5.0, 19995.0], f"tick deviation {dev}")
        check(readings_lost(m, "soil") == (1, 5), f"lost soil {readings_lost(m, 'soil')}")
        check(readings_lost(m, "camera") == (1, 5), "lost camera")

        s = os.path.join(d, "s.csv")
        with open(s, "w", encoding="ascii") as f:
            f.write("t_mono_ns,self_ticks,child_ticks,rss_kb_plantsense,rss_kb_all,nproc\n"
                    "0,100,0,2048,4096,4\n5000000000,150,50,2048,4096,4\n")
        tree, kids = cpu_percent(load_samples(s), 100)
        check(tree == [20.0] and kids == [10.0], f"cpu % {tree} {kids}")

    check(gap_lost(0, 20 * 10**9, 20 * 10**9) == (20000.0, 0), "no gap, nothing lost")
    check(gap_lost(0, 60 * 10**9, 20 * 10**9)[1] == 2, "two slots lost")
    check(gap_lost(0, 31 * 10**9, 20 * 10**9)[1] == 1, "1.55 intervals: one lost")

    for f in failures:
        print(f"selftest FAILED: {f}", file=sys.stderr)
    print(f"analyze.py selftest: {'FAILED' if failures else 'ok'} ({len(failures)} failures)")
    return 1 if failures else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--selftest", action="store_true", help="run on synthetic data and exit")
    sub = ap.add_subparsers(dest="cmd")
    for e in ("e1", "e2", "e3", "e4"):
        sub.add_parser(e).add_argument("dir")
    sp = sub.add_parser("sample", help="sample a process tree's CPU and RSS from /proc")
    sp.add_argument("--root", type=int, required=True)
    sp.add_argument("--seconds", type=float, required=True)
    sp.add_argument("--period", type=float, default=5.0)
    sp.add_argument("--out", required=True)
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if a.cmd == "sample":
        cmd_sample(a.root, a.seconds, a.period, a.out)
        return 0
    if a.cmd in ("e1", "e2", "e3", "e4"):
        globals()["cmd_" + a.cmd](a.dir)
        return 0
    ap.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
