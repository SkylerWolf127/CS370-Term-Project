#!/bin/bash
# E2 recovery: kill -9 the camera worker, the soil worker and the hub
# (multi), and the single process (inproc, restarted by systemd after
# RestartSec=5), N times each at random phases. Blocks in ABAB order.
#   N=10 INTERVAL=20 NOTE="..." experiments/e2_recovery.sh
. "$(dirname "$0")/common.sh"
N=${N:-10}
HALF=$(( (N + 1) / 2 ))
HEALTHY=60   # SUP_HEALTHY_S: wait this long after a restart so backoff is back at 1 s
setup e2
echo "n=$N" >> "$OUT/meta.txt"
echo "model,target,t_kill,pid" > "$OUT/kills.csv"
SUPLOG=$REPO/logs/supervisor.log
SUPLOG_START=$( [ -e "$SUPLOG" ] && stat -c %s "$SUPLOG" || echo 0 )
say "about $(( 2 * (3 * HALF * (HEALTHY + 3 * INTERVAL / 2) + HALF * (3 * INTERVAL + 10)) / 60 )) minutes"

kill_one() {  # model target pid
    local t
    t=$(kill9_at "$3")
    echo "$1,$2,$t,$3" >> "$OUT/kills.csv"
    say "$1: killed $2 (pid $3)"
}

for b in 1 2; do
    say "block $b: multi"
    start_unit multi
    wait_ticks 3 $((6 * INTERVAL))
    for target in camera soil hub; do
        for i in $(seq "$HALF"); do
            sleep "$(rand_s "$INTERVAL")"
            sup=$(main_pid)
            pid=$(pgrep -x -P "$sup" "ps-$target" | head -1)
            [ -n "$pid" ] || { echo "warning: no ps-$target under $sup" >&2; sleep "$INTERVAL"; continue; }
            kill_one multi "$target" "$pid"
            sleep $((HEALTHY + INTERVAL))
        done
    done
    stop_unit
    collect "multi_b$b"

    say "block $b: inproc"
    start_unit inproc
    wait_ticks 3 $((6 * INTERVAL))
    for i in $(seq "$HALF"); do
        sleep "$(rand_s "$INTERVAL")"
        kill_one inproc process "$(main_pid)"
        sleep $((5 + 3 * INTERVAL))   # RestartSec=5, start-up, a few readings
    done
    stop_unit
    collect "inproc_b$b"
done
[ -e "$SUPLOG" ] && tail -c +$((SUPLOG_START + 1)) "$SUPLOG" > "$OUT/supervisor.log"
python3 -I "$REPO/experiments/analyze.py" e2 "$OUT" | tee "$OUT/summary.md"
