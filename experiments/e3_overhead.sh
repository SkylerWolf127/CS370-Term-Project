#!/bin/bash
# E3 overhead: steady state, MINUTES per model (two blocks, ABAB), sampling
# /proc every 5 s over the whole process tree under the unit's main process:
# CPU (utime + stime, reaped children included) and summed RSS. IPC latency
# comes from the metrics recv rows.
#   MINUTES=10 INTERVAL=20 NOTE="..." experiments/e3_overhead.sh
. "$(dirname "$0")/common.sh"
MINUTES=${MINUTES:-10}
BLOCK_S=$(( MINUTES * 60 / 2 ))
setup e3
echo "minutes=$MINUTES" >> "$OUT/meta.txt"
echo "clk_tck=$(getconf CLK_TCK)" >> "$OUT/meta.txt"
say "about $(( 4 * (BLOCK_S + 2 * INTERVAL + 10) / 60 )) minutes"
for b in 1 2; do
    for model in multi inproc; do
        say "block $b: $model"
        start_unit "$model"
        sleep $((2 * INTERVAL))   # past start-up: steady state only
        python3 -I "$REPO/experiments/analyze.py" sample --root "$(main_pid)" \
            --seconds "$BLOCK_S" --period 5 --out "$OUT/${model}_b${b}_samples.csv"
        stop_unit
        collect "${model}_b${b}"
    done
done
python3 -I "$REPO/experiments/analyze.py" e3 "$OUT" | tee "$OUT/summary.md"
