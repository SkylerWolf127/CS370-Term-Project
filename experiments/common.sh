#!/bin/bash
# Shared by experiments/e*.sh: source it, do not run it.
#
# Every experiment runs plantsense as a transient user unit, plantsense-exp,
# with the same restart, kill and timeout settings as deploy/plantsense.service.in,
# so a kill -9 of the in-process model is restarted by systemd exactly as in
# production. The real service is stopped first and restarted afterwards if
# it was running; plantsense.conf is copied, given the experiment interval,
# and restored on exit (also on Ctrl-C).

set -eu

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
BIN=$REPO/build/plantsense
UNIT=plantsense-exp
INTERVAL=${INTERVAL:-20}
FAKEBIN=$REPO/scripts/fault/fake-bin
CONF=$REPO/plantsense.conf
DELAY_FILE=/tmp/plantsense_camera_delay

die() { echo "$(basename "$0"): $*" >&2; exit 1; }
say() { echo "[$(date +%H:%M:%S)] $*"; }

# CLOCK_MONOTONIC ns, the clock every metrics row uses.
mono_ns() { python3 -I -c 'import time; print(time.monotonic_ns())'; }

# kill -9 a pid and print the CLOCK_MONOTONIC ns taken just before the kill.
kill9_at() {
    python3 -I -c 'import os, sys, time
t = time.monotonic_ns(); os.kill(int(sys.argv[1]), 9); print(t)' "$1"
}

# Uniform random seconds in [0, $1), for random kill phases.
rand_s() { python3 -I -c 'import random, sys; print(f"{random.uniform(0, float(sys.argv[1])):.2f}")' "$1"; }

setup() {
    EXP=$1
    [ -x "$BIN" ] || die "$BIN not found: run make first"
    command -v systemd-run >/dev/null || die "systemd-run not found"
    command -v python3 >/dev/null || die "python3 not found"
    OUT=$REPO/experiments/results/$EXP/$(date +%Y%m%d_%H%M%S)
    mkdir -p "$OUT" "$REPO/logs"
    WAS_ACTIVE=0
    if systemctl --user is-active --quiet plantsense; then
        WAS_ACTIVE=1
        say "stopping the plantsense service for the experiment (restarted at the end)"
        systemctl --user stop plantsense
    fi
    systemctl --user stop "$UNIT" 2>/dev/null || true
    systemctl --user reset-failed "$UNIT" 2>/dev/null || true
    HAD_CONF=0
    if [ -e "$CONF" ]; then
        HAD_CONF=1
        cp -p "$CONF" "$OUT/plantsense.conf.orig"
        grep -v -e '^[[:space:]]*interval_seconds[[:space:]]*=' \
                -e '^[[:space:]]*process_model[[:space:]]*=' "$OUT/plantsense.conf.orig" > "$CONF" || true
    else
        : > "$CONF"
    fi
    echo "interval_seconds=$INTERVAL" >> "$CONF"
    rm -f "$DELAY_FILE"
    trap cleanup EXIT
    trap 'exit 130' INT TERM
    {
        echo "experiment=$EXP"
        echo "interval=$INTERVAL"
        echo "started=$(date --iso-8601=seconds)"
        echo "host=$(hostname)"
        echo "kernel=$(uname -r)"
        echo "board=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
        echo "git=$(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo unknown)"
        echo "note=${NOTE:-}"   # room light, time of day: NOTE="lamp on, 14:00" ./e1_isolation.sh
    } > "$OUT/meta.txt"
    cp "$CONF" "$OUT/plantsense.conf.used"
    say "results in $OUT"
}

cleanup() {
    set +e
    systemctl --user stop "$UNIT" 2>/dev/null
    systemctl --user reset-failed "$UNIT" 2>/dev/null
    rm -f "$DELAY_FILE"
    if [ "${HAD_CONF:-0}" = 1 ]; then
        cp -p "$OUT/plantsense.conf.orig" "$CONF"
    elif [ -n "${OUT:-}" ]; then
        rm -f "$CONF"
    fi
    [ -n "${OUT:-}" ] && echo "finished=$(date --iso-8601=seconds)" >> "$OUT/meta.txt"
    if [ "${WAS_ACTIVE:-0}" = 1 ]; then
        say "restarting the plantsense service"
        systemctl --user start plantsense
    fi
}

# start_unit multi|inproc: plantsense --monitor --metrics as plantsense-exp.
start_unit() {
    touch "$OUT/.marker"
    sleep 1  # metrics file names have 1 s resolution; never reuse the last one
    systemd-run --user --unit="$UNIT" --collect --quiet \
        -p WorkingDirectory="$REPO" -p Restart=on-failure -p RestartSec=5 \
        -p KillMode=mixed -p TimeoutStopSec=20 -p StartLimitIntervalSec=0 \
        -p "RestartPreventExitStatus=2 7 8 9" \
        --setenv=PATH="$FAKEBIN:/usr/local/bin:/usr/bin:/bin" \
        "$BIN" --monitor --process-model="$1" --metrics
    sleep 1
    systemctl --user is-active --quiet "$UNIT" || die "$UNIT did not start: journalctl --user -u $UNIT"
}

stop_unit() { systemctl --user stop "$UNIT"; }

main_pid() { systemctl --user show -p MainPID --value "$UNIT"; }

# Metrics files written since start_unit, oldest first.
new_metrics() { find "$REPO/logs" -maxdepth 1 -name 'metrics_*.csv' -newer "$OUT/.marker" | sort; }

# collect NAME: move the new metrics file(s) to $OUT/NAME.csv (NAME_2.csv, ... if
# the process restarted and started new files).
collect() {
    local i=0 f
    for f in $(new_metrics); do
        i=$((i + 1))
        if [ $i = 1 ]; then mv "$f" "$OUT/$1.csv"; else mv "$f" "$OUT/$1_$i.csv"; fi
    done
    [ $i -gt 0 ] || echo "warning: no metrics file for $1" >&2
}

# wait_ticks N MAX_S: until the new metrics files hold N tick rows (or MAX_S passes).
wait_ticks() {
    local want=$1 deadline=$((SECONDS + $2)) n
    while [ $SECONDS -lt $deadline ]; do
        n=$(cat $(new_metrics) /dev/null 2>/dev/null | grep -c '^tick,' || true)
        [ "$n" -ge "$want" ] && return 0
        sleep 2
    done
    echo "warning: only $n of $want ticks after $2 s" >&2
}
