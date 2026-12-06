#!/bin/bash
# Mechanism D, experiment D1: the cost of fsync and of write batching.
# Runs ON THE PI. See experiments/d_storage/README.md.
#
#   make experiments
#   experiments/d_storage/bench.sh [WORKDIR]
#
# WORKDIR (default experiments/d_storage/work) must be on the SD card; dbench
# refuses tmpfs and overlayfs. Environment knobs (defaults in brackets):
#   N [2000] lines per run, RUNS [3] per arm, SIZE [200] bytes per line,
#   PAUSE [5] seconds after sync before each run,
#   ARMS ["nosync each batch5 batch30 atomic naive"], NOTE [""] for meta.txt.
#
# Controls: arms interleaved ABAB (every arm once per block, RUNS blocks), the
# same directory and line size for every run, sync + PAUSE before each run,
# the plantsense service stopped (and restarted on exit if it was running).
# Sectors written come from the block device's /sys stat file, read before
# the run and after a sync that follows it, so delayed writeback is counted.
# The per-run latency CSV and stdout go to tmpfs while sectors are counted.
set -eu

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)
BIN=$REPO/build/dbench
N=${N:-2000}
RUNS=${RUNS:-3}
SIZE=${SIZE:-200}
PAUSE=${PAUSE:-5}
ARMS=${ARMS:-"nosync each batch5 batch30 atomic naive"}
WORK=${1:-$REPO/experiments/d_storage/work}
OUT=$REPO/experiments/d_storage/results/bench/$(date +%Y%m%d_%H%M%S)
SCRATCH=$(mktemp -d /dev/shm/dbench.XXXXXX)

die() { echo "bench.sh: $*" >&2; exit 1; }
say() { echo "[$(date +%H:%M:%S)] $*"; }

[ -x "$BIN" ] || die "$BIN not found: run 'make experiments' first"

WAS_ACTIVE=0
cleanup() {
    rm -rf "$SCRATCH"
    if [ "$WAS_ACTIVE" = 1 ]; then
        say "starting the plantsense service again"
        systemctl --user start plantsense || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

if systemctl --user is-active --quiet plantsense 2>/dev/null; then
    WAS_ACTIVE=1
    say "stopping the plantsense service for the benchmark (restarted at the end)"
    systemctl --user stop plantsense
fi

mkdir -p "$OUT" "$WORK"
INTERVAL=60
if [ -r "$REPO/plantsense.conf" ]; then
    v=$(sed -n 's/^[[:space:]]*interval_seconds[[:space:]]*=[[:space:]]*\([0-9]*\).*/\1/p' \
        "$REPO/plantsense.conf" | tail -1)
    [ -n "$v" ] && INTERVAL=$v
fi

{
    echo "note=${NOTE:-}"
    echo "date=$(date -Is)"
    echo "git=$(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo NA)"
    echo "board=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo NA)"
    echo "n=$N runs=$RUNS size=$SIZE pause=$PAUSE arms=$ARMS"
    echo "interval=$INTERVAL"
} > "$OUT/meta.txt"
rc=0
"$BIN" env --dir "$WORK" >> "$OUT/meta.txt" || rc=$?
[ "$rc" = 0 ] || die "dbench env refused $WORK (exit $rc); see $OUT/meta.txt"
STAT=$(sed -n 's/^# stat_file=//p' "$OUT/meta.txt")
[ "$STAT" != NA ] && [ -r "$STAT" ] || { say "WARNING: no block stat file; sectors will be NA"; STAT=; }

sectors() { if [ -n "$STAT" ]; then awk '{print $7}' "$STAT"; else echo NA; fi; }

echo "arm,run,lines,wall_ns,sectors_before,sectors_after" > "$OUT/runs.csv"
for run in $(seq 1 "$RUNS"); do
    for arm in $ARMS; do
        case $arm in
            atomic|naive) args=(state --mode "$arm") ;;
            *)            args=(log --policy "$arm" --size "$SIZE") ;;
        esac
        rm -rf "$WORK/cur"
        sync
        sleep "$PAUSE"
        before=$(sectors)
        say "run $run/$RUNS arm $arm"
        "$BIN" "${args[@]}" --dir "$WORK/cur" --lines "$N" --interval-ms 0 \
            --csv "$SCRATCH/latency.csv" --run "$run" > "$SCRATCH/stdout.txt" \
            || die "dbench failed on arm $arm run $run (see $SCRATCH/stdout.txt)"
        sync
        after=$(sectors)
        summary=$(grep '^# summary' "$SCRATCH/stdout.txt")
        lines=$(sed -n 's/.* lines=\([0-9]*\).*/\1/p' <<< "$summary")
        wall=$(sed -n 's/.* wall_ns=\([0-9]*\).*/\1/p' <<< "$summary")
        echo "$arm,$run,$lines,$wall,$before,$after" >> "$OUT/runs.csv"
        # Off the clock now: move the tmpfs files to the results directory.
        cat "$SCRATCH/stdout.txt" >> "$OUT/dbench_stdout.txt"
        if [ -e "$OUT/latency.csv" ]; then
            tail -n +2 "$SCRATCH/latency.csv" >> "$OUT/latency.csv"
        else
            cat "$SCRATCH/latency.csv" > "$OUT/latency.csv"
        fi
        rm -f "$SCRATCH/latency.csv"
    done
done
rm -rf "$WORK/cur"

python3 -I "$REPO/experiments/d_storage/analyze.py" bench "$OUT" --interval-s "$INTERVAL" \
    | tee "$OUT/summary.md"
say "results in $OUT"
