#!/usr/bin/env python3
"""Verify a plantsense soak from its logs (Python 3 standard library only).

    python3 -I soak/verify_soak.py <logs-dir> [--hours 48] [--max-gap-s 3600]
    python3 -I soak/verify_soak.py --selftest

Reads <logs-dir>/session_*.txt and <logs-dir>/supervisor.log and checks the
HEARTBEAT lines (include/heartbeat.h):

  1. span of the session heartbeats, first to last, >= --hours
  2. every gap between consecutive session heartbeats <= --max-gap-s; a
     longer gap is EXPLAINED when a RECOVERY line lies between its two
     heartbeats (the process died and came back), else UNEXPLAINED (fails)
  3. the same two checks for the supervisor heartbeats (a supervisor gap is
     also EXPLAINED by a "supervisor event=START" line, i.e. systemd
     restarted it); SKIP when there are none (an in-process soak)
  4. every HEARTBEAT line has a numeric rss_kb

Then, report only: per process, first/last/max rss_kb and the least-squares
slope in kB/hour (per pid, so never across a restart); the final totals of
every counter; starts; the number of RECOVERY lines.

Exit status: 0 every check passed, 1 a check failed, 2 usage or no data.
Timestamps are the logs' local wall time; a DST change or a clock step
inside the soak shows up as a gap (and is listed, with its class).
"""

import argparse
import datetime
import glob
import os
import re
import sys
import tempfile

TS_FMT = "%Y-%m-%dT%H:%M:%S"
LINE_RE = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d) (.*)$")
PART_RE = re.compile(r"\b(\w+)\(([^)]*)\)")
KV_RE = re.compile(r"(\w+)=(\S+)")


def parse_ts(text):
    return datetime.datetime.strptime(text, TS_FMT)


def parse_heartbeat(ts, body):
    """'HEARTBEAT seq=.. ... camera(pid=..) ...' -> dict, parts in 'parts'."""
    rest = body[len("HEARTBEAT "):]
    parts = {}
    for name, inner in PART_RE.findall(rest):
        parts[name] = dict(KV_RE.findall(inner))
    flat = PART_RE.sub(" ", rest)
    hb = dict(KV_RE.findall(flat))
    hb["ts"] = ts
    hb["parts"] = parts
    return hb


def as_int(value):
    try:
        return int(value.rstrip("s"))
    except (AttributeError, ValueError):
        return None


def read_logs(logs_dir):
    """-> (session heartbeats, supervisor heartbeats, RECOVERY times, supervisor START times)."""
    sess, sup, recov, sup_starts = [], [], [], []
    for path in sorted(glob.glob(os.path.join(logs_dir, "session_*.txt"))):
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = LINE_RE.match(line.rstrip("\n"))
                if not m:
                    continue  # e.g. a partial last line after a power cut
                try:
                    ts = parse_ts(m.group(1))
                except ValueError:
                    continue
                body = m.group(2)
                if body.startswith("HEARTBEAT "):
                    hb = parse_heartbeat(ts, body)
                    hb["file"] = os.path.basename(path)
                    sess.append(hb)
                elif body.startswith("RECOVERY "):
                    recov.append(ts)
    sup_path = os.path.join(logs_dir, "supervisor.log")
    if os.path.exists(sup_path):
        with open(sup_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = LINE_RE.match(line.rstrip("\n"))
                if not m:
                    continue
                try:
                    ts = parse_ts(m.group(1))
                except ValueError:
                    continue
                body = m.group(2)
                if body.startswith("HEARTBEAT "):
                    sup.append(parse_heartbeat(ts, body))
                elif body.startswith("supervisor event=START"):
                    sup_starts.append(ts)
    # Stable sort by time: lines within one file keep their order.
    sess.sort(key=lambda h: h["ts"])
    sup.sort(key=lambda h: h["ts"])
    return sess, sup, sorted(recov), sorted(sup_starts)


def gaps_over(hbs, max_gap_s, explainers):
    """[(t0, t1, seconds, 'EXPLAINED'|'UNEXPLAINED')] for every gap > max_gap_s."""
    out = []
    for a, b in zip(hbs, hbs[1:]):
        gap = (b["ts"] - a["ts"]).total_seconds()
        if gap > max_gap_s:
            explained = any(a["ts"] <= t <= b["ts"] for t in explainers)
            out.append((a["ts"], b["ts"], gap, "EXPLAINED" if explained else "UNEXPLAINED"))
    return out


def slope_per_hour(points):
    """Least squares kB per hour over [(datetime, kB)], None with < 2 distinct times."""
    if len(points) < 2:
        return None
    t0 = points[0][0]
    xs = [(t - t0).total_seconds() / 3600.0 for t, _ in points]
    ys = [float(v) for _, v in points]
    n = float(len(xs))
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    if sxx == 0:
        return None
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx


class Report:
    def __init__(self, out):
        self.out = out
        self.failed = False
        self.results = {}  # check name -> PASS / FAIL / SKIP

    def line(self, text=""):
        print(text, file=self.out)

    def check(self, name, ok, detail, skip=False):
        verdict = "SKIP" if skip else ("PASS" if ok else "FAIL")
        self.results[name] = verdict
        if verdict == "FAIL":
            self.failed = True
        self.line("%-4s %s: %s" % (verdict, name, detail))


def span_and_gaps(rep, label, hbs, hours, max_gap_s, explainers):
    if not hbs:
        rep.check(label + " span", False, "no heartbeats")
        rep.check(label + " gaps", False, "no heartbeats")
        return
    span_h = (hbs[-1]["ts"] - hbs[0]["ts"]).total_seconds() / 3600.0
    rep.check(label + " span", span_h >= hours,
              "%.2f h from %s to %s (need >= %g h, %d heartbeats)"
              % (span_h, hbs[0]["ts"].strftime(TS_FMT), hbs[-1]["ts"].strftime(TS_FMT),
                 hours, len(hbs)))
    over = gaps_over(hbs, max_gap_s, explainers)
    longest = max([(b["ts"] - a["ts"]).total_seconds() for a, b in zip(hbs, hbs[1:])] or [0])
    unexplained = sum(1 for g in over if g[3] == "UNEXPLAINED")
    rep.check(label + " gaps", unexplained == 0,
              "longest %ds, %d over %ds (%d UNEXPLAINED, %d EXPLAINED)"
              % (longest, len(over), max_gap_s, unexplained, len(over) - unexplained))
    for t0, t1, gap, cls in over:
        rep.line("       gap %s -> %s %ds %s"
                 % (t0.strftime(TS_FMT), t1.strftime(TS_FMT), gap, cls))


def rss_report(rep, sess, sup):
    """Per process: first, last, max rss_kb and slope, keyed by role and pid."""
    series = {}  # (role, pid) -> [(ts, kB)]

    def add(role, pid, ts, kb):
        if pid is None or kb is None:
            return
        series.setdefault((role, pid), []).append((ts, kb))

    for h in sess:
        add("hub/inproc", as_int(h.get("pid")), h["ts"], as_int(h.get("rss_kb")))
        for name, part in h["parts"].items():
            add(name + "-worker", as_int(part.get("pid")), h["ts"], as_int(part.get("rss_kb")))
    for h in sup:
        add("supervisor", as_int(h.get("pid")), h["ts"], as_int(h.get("rss_kb")))
    rep.line("RSS per process (report only; slope per pid, never across a restart):")
    rep.line("  %-16s %8s %8s %8s %8s %6s %12s" % ("role", "pid", "first", "last", "max",
                                                  "n", "kB/hour"))
    slopes = {}
    for (role, pid), pts in sorted(series.items(), key=lambda kv: (kv[1][0][0], kv[0])):
        s = slope_per_hour(pts)
        slopes[(role, pid)] = s
        rep.line("  %-16s %8d %8d %8d %8d %6d %12s"
                 % (role, pid, pts[0][1], pts[-1][1], max(v for _, v in pts), len(pts),
                    "n/a" if s is None else "%+.3f" % s))
    return slopes


COUNTERS = ["ticks", "light_err", "soil_err", "lost", "recovered", "recovery", "watering",
            "plant_changes", "drying_fast", "config_reloaded", "config_rejected",
            "clock_events", "worker_restarts", "ipc_malformed", "fsync_err", "day_summaries",
            "events", "log_write_err", "rss_read_err"]


def verify(logs_dir, hours, max_gap_s, out=sys.stdout):
    """Run every check and the report. Returns the Report (rep.failed, rep.results)."""
    rep = Report(out)
    sess, sup, recov, sup_starts = read_logs(logs_dir)
    files = sorted({h["file"] for h in sess})
    rep.line("verify_soak: %s (%d session file(s) with heartbeats, %d session heartbeats,"
             " %d supervisor heartbeats)" % (logs_dir, len(files), len(sess), len(sup)))
    rep.line()

    span_and_gaps(rep, "1-2 session", sess, hours, max_gap_s, recov)
    if sup:
        span_and_gaps(rep, "3 supervisor", sup, hours, max_gap_s, recov + sup_starts)
    else:
        rep.check("3 supervisor", True, "no supervisor heartbeats (in-process soak?)",
                  skip=True)
    every = sess + sup
    na = sum(1 for h in every if as_int(h.get("rss_kb")) is None)
    rep.check("4 rss_kb numeric", bool(every) and na == 0,
              "%d of %d HEARTBEAT lines have rss_kb=NA" % (na, len(every)))

    rep.line()
    rep.slopes = rss_report(rep, sess, sup)
    rep.line()
    last = sess[-1] if sess else {}
    rep.line("Final counter totals (from the last session heartbeat, report only):")
    rep.totals = {k: as_int(last.get(k)) for k in COUNTERS}
    rep.line("  " + " ".join("%s=%s" % (k, "NA" if v is None else v)
                             for k, v in rep.totals.items()))
    rep.line("  starts=%s RECOVERY lines=%d" % (last.get("starts", "NA"), len(recov)))
    rep.line()
    rep.line("RESULT: %s" % ("FAIL" if rep.failed else "PASS"))
    return rep


# ---- --selftest: synthetic logs ------------------------------------------------

T_BASE = datetime.datetime(2026, 12, 6, 0, 0, 0)


def hb_line(t, seq, reason, pid, rss="2480", ticks=0, multi=True, starts=1):
    w = (" camera(pid=%d rss_kb=3120 age=12s) soil(pid=%d rss_kb=1480 age=12s)"
         % (pid + 1, pid + 2)) if multi else ""
    cnt = " ".join("%s=%d" % (k, ticks if k == "ticks" else 0) for k in COUNTERS)
    return ("%s HEARTBEAT seq=%d reason=%s pid=%d uptime=%ds starts=%d rss_kb=%s hwm_kb=%s%s %s"
            % (t.strftime(TS_FMT), seq, reason, pid, seq * 1800, starts, rss, rss, w, cnt))


def sup_line(t, seq, reason, pid=4230, rss="910"):
    return ("%s HEARTBEAT seq=%d reason=%s role=supervisor pid=%d uptime=%ds rss_kb=%s"
            " hwm_kb=%s hub(pid=4242 restarts=0) camera(pid=4243 restarts=0)"
            " soil(pid=4244 restarts=0)" % (t.strftime(TS_FMT), seq, reason, pid, seq * 1800,
                                            rss, rss))


def write_run(d, sessions, sup_lines):
    """sessions: {file name: [lines]}"""
    os.makedirs(d, exist_ok=True)
    for name, lines in sessions.items():
        with open(os.path.join(d, name), "w") as f:
            f.write("\n".join(lines) + "\n")
    if sup_lines is not None:
        with open(os.path.join(d, "supervisor.log"), "w") as f:
            f.write("\n".join(sup_lines) + "\n")


def steady(start, hours, pid, every_s=1800, rss_fn=lambda i: 2480, seq0=0, ticks0=0):
    """Heartbeats start, periodic..., stop over `hours`."""
    lines, n = [], int(hours * 3600 // every_s)
    for i in range(n + 1):
        reason = "start" if i == 0 else ("stop" if i == n else "periodic")
        lines.append(hb_line(start + datetime.timedelta(seconds=i * every_s), seq0 + i, reason,
                             pid, rss=str(rss_fn(i)), ticks=ticks0 + i * 30))
    return lines


def sup_steady(start, hours, every_s=1800):
    n = int(hours * 3600 // every_s)
    return [sup_line(start + datetime.timedelta(seconds=i * every_s), i,
                     "start" if i == 0 else ("stop" if i == n else "periodic"))
            for i in range(n + 1)]


def selftest():
    import io
    fails = []

    def expect(name, cond):
        print("%-4s selftest: %s" % ("ok" if cond else "FAIL", name))
        if not cond:
            fails.append(name)

    def run(d, **kw):
        buf = io.StringIO()
        rep = verify(d, kw.get("hours", 48), kw.get("max_gap_s", 3600), out=buf)
        rep.text = buf.getvalue()
        return rep

    with tempfile.TemporaryDirectory(prefix="verify_soak_") as root:
        # 1. A passing 48 h multi run.
        d = os.path.join(root, "pass")
        write_run(d, {"session_20261206_000000.txt": steady(T_BASE, 48, 4242)},
                  sup_steady(T_BASE, 48))
        r = run(d)
        expect("passing run passes", not r.failed)
        expect("passing run: every check PASS",
               all(v == "PASS" for v in r.results.values()) and len(r.results) == 5)
        expect("passing run: final ticks total", r.totals["ticks"] == 96 * 30)

        # 2. An UNEXPLAINED gap: 2 h of silence, no RECOVERY.
        d = os.path.join(root, "unexplained")
        lines = steady(T_BASE, 48, 4242)
        del lines[10:13]  # heartbeats at 5:00, 5:30, 6:00 missing: 4:30 -> 6:30
        write_run(d, {"session_20261206_000000.txt": lines}, sup_steady(T_BASE, 48))
        r = run(d)
        expect("unexplained gap fails", r.failed and r.results["1-2 session gaps"] == "FAIL")
        expect("unexplained gap listed with timestamps",
               "gap 2026-12-06T04:30:00 -> 2026-12-06T06:30:00 7200s UNEXPLAINED" in r.text)

        # 3. A gap EXPLAINED by RECOVERY: the process died at 10:10, came back 12:00,
        #    in a second session file (also covers multiple session files).
        d = os.path.join(root, "explained")
        first = steady(T_BASE, 10, 4242)[:-1]  # died: no stop heartbeat
        t2 = T_BASE + datetime.timedelta(hours=12)
        second = (["%s RECOVERY previous run ended uncleanly last_tick=2026-12-06T10:00:00"
                   " session=session_20261206_000000.txt gap=7200s light_today=reset(date"
                   " changed)" % t2.strftime(TS_FMT)]
                  + steady(t2, 36, 5555, ticks0=600))
        write_run(d, {"session_20261206_000000.txt": first,
                      "session_20261206_120000.txt": second}, sup_steady(T_BASE, 48))
        r = run(d)
        expect("explained gap passes", not r.failed)
        expect("explained gap listed as EXPLAINED",
               "gap 2026-12-06T09:30:00 -> 2026-12-06T12:00:00 9000s EXPLAINED" in r.text)
        expect("multiple session files read", "2 session file(s)" in r.text)
        expect("RECOVERY counted", "RECOVERY lines=1" in r.text)
        expect("slope is per pid, never across the restart",
               ("hub/inproc", 4242) in r.slopes and ("hub/inproc", 5555) in r.slopes)

        # 4. A span shorter than 48 h.
        d = os.path.join(root, "short")
        write_run(d, {"session_20261206_000000.txt": steady(T_BASE, 47.5, 4242)},
                  sup_steady(T_BASE, 47.5))
        r = run(d)
        expect("short span fails", r.failed and r.results["1-2 session span"] == "FAIL")
        expect("short span reports the hours", "47.50 h" in r.text)
        expect("short span with --hours 47 passes", not run(d, hours=47).failed)

        # 5. NA RSS values.
        d = os.path.join(root, "na")
        lines = steady(T_BASE, 48, 4242)
        lines[5] = lines[5].replace("rss_kb=2480 hwm_kb=2480", "rss_kb=NA hwm_kb=NA")
        lines[6] = lines[6].replace("rss_kb=2480 hwm_kb=2480", "rss_kb=NA hwm_kb=NA")
        write_run(d, {"session_20261206_000000.txt": lines}, sup_steady(T_BASE, 48))
        r = run(d)
        expect("NA rss fails check 4", r.results["4 rss_kb numeric"] == "FAIL")
        expect("NA rss counted", "2 of 194 HEARTBEAT lines have rss_kb=NA" in r.text)

        # 6. A known RSS slope: +10 kB every 30 min = +20 kB/hour.
        d = os.path.join(root, "slope")
        write_run(d, {"session_20261206_000000.txt":
                      steady(T_BASE, 48, 4242, rss_fn=lambda i: 2000 + 10 * i)},
                  sup_steady(T_BASE, 48))
        r = run(d)
        s = r.slopes.get(("hub/inproc", 4242))
        expect("known slope +20 kB/h", s is not None and abs(s - 20.0) < 1e-9)
        expect("slope row printed", "+20.000" in r.text)
        expect("flat worker slope 0", abs(r.slopes[("camera-worker", 4243)]) < 1e-9)

        # 7. Supervisor: gaps checked too; missing supervisor log is a SKIP.
        d = os.path.join(root, "supgap")
        sl = sup_steady(T_BASE, 48)
        del sl[20:24]
        write_run(d, {"session_20261206_000000.txt": steady(T_BASE, 48, 4242)}, sl)
        r = run(d)
        expect("supervisor unexplained gap fails", r.results["3 supervisor gaps"] == "FAIL")
        d = os.path.join(root, "inproc")
        write_run(d, {"session_20261206_000000.txt":
                      [l.split(" camera(")[0] + " ticks" + l.split(" ticks", 1)[1]
                       for l in steady(T_BASE, 48, 4242)]}, None)
        r = run(d)
        expect("in-process soak: supervisor SKIP, run passes",
               r.results["3 supervisor"] == "SKIP" and not r.failed)

        # 8. No data at all is a failure, not a pass.
        d = os.path.join(root, "empty")
        os.makedirs(d)
        r = run(d)
        expect("empty logs dir fails", r.failed)

    print("selftest: %d failure(s)" % len(fails))
    return 1 if fails else 0


def main(argv):
    ap = argparse.ArgumentParser(description="Verify a plantsense soak from its logs.")
    ap.add_argument("logs_dir", nargs="?", help="the logs/ directory")
    ap.add_argument("--hours", type=float, default=48.0, help="required span (default 48)")
    ap.add_argument("--max-gap-s", type=int, default=3600,
                    help="longest allowed gap between heartbeats (default 3600)")
    ap.add_argument("--selftest", action="store_true", help="run on synthetic logs")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    if not a.logs_dir:
        ap.print_usage(sys.stderr)
        return 2
    if not os.path.isdir(a.logs_dir):
        print("verify_soak: %s is not a directory" % a.logs_dir, file=sys.stderr)
        return 2
    return 1 if verify(a.logs_dir, a.hours, a.max_gap_s).failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
