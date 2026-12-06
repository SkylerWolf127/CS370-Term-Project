#!/bin/bash
# E1 isolation: does a slow camera delay the soil reading?
# Camera delay in {0, 2, 5, 15, 45} s (via the PATH wrapper
# scripts/fault/fake-bin/rpicam-still) x {multi, inproc}, N ticks each,
# split into two blocks in ABAB order. See experiments/README.md.
#   N=20 INTERVAL=20 DELAYS="0 2 5 15 45" NOTE="..." experiments/e1_isolation.sh
. "$(dirname "$0")/common.sh"
N=${N:-20}
DELAYS=${DELAYS:-"0 2 5 15 45"}
HALF=$(( (N + 1) / 2 ))
setup e1
echo "n=$N delays=$DELAYS" >> "$OUT/meta.txt"
say "about $(( $(echo $DELAYS | wc -w) * 4 * (HALF + 2) * (INTERVAL + 8) / 60 )) minutes or more"
for d in $DELAYS; do
    for b in 1 2; do
        for model in multi inproc; do          # A B A B
            if [ "$d" -gt 0 ]; then echo "$d" > "$DELAY_FILE"; else rm -f "$DELAY_FILE"; fi
            say "delay ${d}s block $b: $model"
            start_unit "$model"
            # +1: multi's first reading waits for the next slot boundary
            wait_ticks $((HALF + 1)) $(( (HALF + 3) * (INTERVAL + d + 20) ))
            stop_unit
            collect "${model}_d${d}_b${b}"
        done
    done
done
rm -f "$DELAY_FILE"
python3 -I "$REPO/experiments/analyze.py" e1 "$OUT" | tee "$OUT/summary.md"
