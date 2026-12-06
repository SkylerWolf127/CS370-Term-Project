#!/bin/bash
# Mechanism D, experiment D2: what survives a power cut mid-write.
# Runs on a SECOND machine, never on the Pi: the witness (the ACK lines the
# Pi sent before it died) has to outlive the Pi. See README.md here, and
# BACK UP THE SD CARD FIRST: repeated hard resets can corrupt a filesystem.
#
#   PI=user@plantpi experiments/d_storage/power_trials.sh [log] [state] [product]
#
# With no group named, runs log and state. Environment (defaults in brackets):
#   PI              ssh target (required)
#   MODE [reset]    reset: sudo sh -c 'echo b > /proc/sysrq-trigger' (reboot,
#                   no sync, no unmount); kill: kill -9 the writer, no reboot
#                   (the control); pull: you pull the power when told
#   REMOTE_REPO [CS370-Term-Project]  the repo on the Pi (relative to ~ or absolute)
#   LOG_ARMS ["nosync each batch5 batch30"]   STATE_ARMS ["atomic naive"]
#   TRIALS_LOG [10]  TRIALS_STATE [15]  TRIALS_PRODUCT [5]
#                   (MODE=pull: 3 each unless set)
#   INTERVAL_MS [100]  ms between writes on the Pi; SIZE [200] bytes per line
#   DELAY_MIN [3] DELAY_MAX [20]  seconds before the cut (uniform random)
#   BOOT_TIMEOUT [180]  seconds to wait for ssh after a reset
#   NOTE [""]       recorded in meta.txt
#
# Needs on the Pi: `make experiments` done, passwordless `sudo -n` for the
# sysrq command (Raspberry Pi OS's first user has it), and for the product
# group the plantsense service enabled and running (open ./build/plantsense
# once and leave with menu 6). Needs here: bash, ssh with a key, python3.
#
# Writes experiments/d_storage/results/power/<stamp>_<mode>/:
#   meta.txt, trials.log, witness/<arm>_<n>.txt, results.csv (log arms),
#   state_results.csv, product_results.csv, summary.md (analyze.py trials).
set -eu

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)
: "${PI:?set PI=user@host of the Raspberry Pi}"
MODE=${MODE:-reset}
case $MODE in reset|kill|pull) ;; *) echo "MODE must be reset, kill or pull" >&2; exit 2 ;; esac
DEF_TRIALS_LOG=10; DEF_TRIALS_STATE=15; DEF_TRIALS_PRODUCT=5
[ "$MODE" = pull ] && { DEF_TRIALS_LOG=3; DEF_TRIALS_STATE=3; DEF_TRIALS_PRODUCT=3; }
REMOTE_REPO=${REMOTE_REPO:-CS370-Term-Project}
LOG_ARMS=${LOG_ARMS:-"nosync each batch5 batch30"}
STATE_ARMS=${STATE_ARMS:-"atomic naive"}
TRIALS_LOG=${TRIALS_LOG:-$DEF_TRIALS_LOG}
TRIALS_STATE=${TRIALS_STATE:-$DEF_TRIALS_STATE}
TRIALS_PRODUCT=${TRIALS_PRODUCT:-$DEF_TRIALS_PRODUCT}
INTERVAL_MS=${INTERVAL_MS:-100}
SIZE=${SIZE:-200}
DELAY_MIN=${DELAY_MIN:-3}
DELAY_MAX=${DELAY_MAX:-20}
BOOT_TIMEOUT=${BOOT_TIMEOUT:-180}
GROUPS_TO_RUN=${*:-log state}

case "$REMOTE_REPO" in
    *[!A-Za-z0-9_./~-]*) echo "REMOTE_REPO has characters this script won't quote" >&2; exit 2 ;;
esac
BIN=$REMOTE_REPO/build/dbench
RWORK=$REMOTE_REPO/experiments/d_storage/work
STAMP=$(date +%Y%m%d_%H%M%S)
OUT=$REPO/experiments/d_storage/results/power/${STAMP}_$MODE
mkdir -p "$OUT/witness"

# BatchMode: never prompt. ServerAlive: notice a dead Pi within ~6 s.
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=5 -o ServerAliveInterval=2
     -o ServerAliveCountMax=3)
rsh() { "${SSH[@]}" "$PI" "$@"; }

say() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/trials.log"; }
die() { say "ABORT: $*"; exit 1; }
rand_delay() {
    python3 -I -c 'import random, sys; print(f"{random.uniform(float(sys.argv[1]), float(sys.argv[2])):.2f}")' \
        "$DELAY_MIN" "$DELAY_MAX"
}
# key=value from a "k1=v1 k2=v2" line
kv() { tr ' ' '\n' <<< "$2" | sed -n "s/^$1=//p" | head -1; }
# Last complete "ACK n" line of a witness file, 0 if none.
last_ack() {
    local a
    a=$({ grep -E '^ACK [0-9]+$' "$1" || true; } | tail -1 | awk '{print $2}')
    echo "${a:-0}"
}
boot_id() { rsh cat /proc/sys/kernel/random/boot_id; }

wait_for_pi() {  # $1: boot id before the cut
    local t0=$SECONDS id
    sleep 5
    while :; do
        if id=$(rsh cat /proc/sys/kernel/random/boot_id 2>/dev/null); then
            [ "$id" != "$1" ] || die "the Pi did not reboot (same boot_id); is sudo -n allowed?"
            return 0
        fi
        [ $((SECONDS - t0)) -lt "$BOOT_TIMEOUT" ] || die "the Pi did not come back in ${BOOT_TIMEOUT}s"
        sleep 3
    done
}

# Cut the writer whose --dir is $1 (kill mode) or the whole Pi.
cut() {
    case $MODE in
        kill)  rsh "pkill -9 -f -- '--dir $1( |\$)'" || die "pkill found no writer for $1" ;;
        reset) timeout 15 "${SSH[@]}" "$PI" "sudo -n sh -c 'echo b > /proc/sysrq-trigger'" \
                   >/dev/null 2>&1 || true ;;
        pull)  printf '\a>>> PULL THE PI POWER NOW, then press Enter (plug it back in after). '
               read -r _ < /dev/tty ;;
    esac
}

# One trial of a writer: $1 log|state, $2 arm, $3 trial number.
# Sets TRIAL_DIR (on the Pi) and TRIAL_ACK.
writer_trial() {
    local kind=$1 arm=$2 n=$3 dir args pid delay id ack
    dir=$RWORK/${STAMP}_${MODE}_${arm}_$n
    case $kind in
        log)   args="log --policy $arm --size $SIZE --lines 0" ;;
        state) args="state --mode $arm" ;;
    esac
    rsh "systemctl --user stop plantsense 2>/dev/null; mkdir -p $RWORK" || die "ssh to $PI failed"
    id=$(boot_id)
    local w=$OUT/witness/${arm}_$n.txt
    "${SSH[@]}" "$PI" "exec $BIN $args --dir $dir --interval-ms $INTERVAL_MS --ack" > "$w" 2>>"$OUT/trials.log" &
    pid=$!
    delay=$(rand_delay)
    sleep "$delay"
    # The writer must have started; no ACK yet is fine (batch30 acks every 30 lines).
    grep -q '^# arm=' "$w" || die "$arm did not start within ${delay}s; see $w and trials.log"
    cut "$dir"
    # The witness ssh ends when the writer dies (kill) or the link times out (reset, pull).
    wait "$pid" 2>/dev/null || true
    ack=$(last_ack "$w")
    [ "$MODE" = kill ] || wait_for_pi "$id"
    say "$kind $arm trial $n: cut after ${delay}s, last_ack=$ack"
    TRIAL_DIR=$dir
    TRIAL_ACK=$ack
}

run_log() {
    [ -e "$OUT/results.csv" ] || echo "arm,trial,last_ack,present_max,lost_acked,holes,torn_tail,bad_checksums,file_missing" > "$OUT/results.csv"
    for n in $(seq 1 "$TRIALS_LOG"); do
        for arm in $LOG_ARMS; do
            writer_trial log "$arm" "$n"
            local v
            v=$(rsh "$BIN verify-log --dir $TRIAL_DIR --last-ack $TRIAL_ACK") \
                || die "verify-log failed on $TRIAL_DIR"
            say "  $v"
            echo "$arm,$n,$TRIAL_ACK,$(kv present_max "$v"),$(kv lost_acked "$v"),$(kv holes "$v"),$(kv torn_tail "$v"),$(kv bad_checksums "$v"),$(kv file_missing "$v")" >> "$OUT/results.csv"
        done
    done
}

run_state() {
    [ -e "$OUT/state_results.csv" ] || echo "arm,trial,last_ack,class,seq,leftover_tmp" > "$OUT/state_results.csv"
    for n in $(seq 1 "$TRIALS_STATE"); do
        for arm in $STATE_ARMS; do
            writer_trial state "$arm" "$n"
            local v
            v=$(rsh "$BIN verify-state --dir $TRIAL_DIR --last-ack $TRIAL_ACK") \
                || die "verify-state failed on $TRIAL_DIR"
            say "  $v"
            echo "$arm,$n,$TRIAL_ACK,$(kv class "$v"),$(kv seq "$v"),$(kv leftover_tmp "$v")" >> "$OUT/state_results.csv"
        done
    done
}

# The product: the real service, the real RECOVERY code.
run_product() {
    [ "$MODE" != kill ] || { say "product group skipped in MODE=kill (that is experiment E2)"; return 0; }
    [ -e "$OUT/product_results.csv" ] || echo "trial,recovery_first,gap_s,gap_max_s,gap_plausible,partial_flag,old_ends_newline,partial_ok,old_prefix_ok,state_parses,service_running" > "$OUT/product_results.csv"
    local ivl
    ivl=$(rsh "sed -n 's/^[[:space:]]*interval_seconds[[:space:]]*=[[:space:]]*\([0-9]*\).*/\1/p' $REMOTE_REPO/plantsense.conf 2>/dev/null | tail -1")
    ivl=${ivl:-60}
    for n in $(seq 1 "$TRIALS_PRODUCT"); do
        rsh "systemctl --user is-enabled --quiet plantsense && systemctl --user is-active --quiet plantsense" \
            || die "the plantsense service must be enabled and running for the product group"
        local delay id rec old size sum t_cut t_back new v
        delay=$(rand_delay)
        sleep "$delay"
        id=$(boot_id)
        # Record the current session file: name, size, checksum of those bytes.
        rec=$(rsh "cd $REMOTE_REPO && f=\$(ls logs/session_*.txt | sort | tail -1) && s=\$(stat -c %s \$f) && echo \$f \$s \$(head -c \$s \$f | sha256sum | cut -d' ' -f1)")
        read -r old size sum <<< "$rec"
        t_cut=$(date +%s)
        cut ""
        wait_for_pi "$id"
        # Wait for the service and a new session file (plantsense may wait up
        # to 120 s for the clock first).
        local t0=$SECONDS
        while :; do
            new=$(rsh "cd $REMOTE_REPO && systemctl --user is-active --quiet plantsense && ls logs/session_*.txt | sort | tail -1" 2>/dev/null || true)
            [ -n "$new" ] && [ "$new" != "$old" ] && rsh "test -s $REMOTE_REPO/$new" && break
            [ $((SECONDS - t0)) -lt 300 ] || { new=""; break; }
            sleep 5
        done
        t_back=$(date +%s)
        if [ -z "$new" ]; then
            say "product trial $n: no new session file within 300 s"
            echo "$n,0,NA,NA,0,NA,NA,0,0,0,0" >> "$OUT/product_results.csv"
            continue
        fi
        v=$(rsh "cd $REMOTE_REPO && first=\$(head -1 $new) && \
            case \"\$first\" in *' RECOVERY previous run ended uncleanly '*) r=1;; *) r=0;; esac && \
            gap=\$(printf '%s' \"\$first\" | sed -n 's/.* gap=\(-\{0,1\}[0-9]*\)s.*/\1/p') && \
            case \"\$first\" in *' partial_last_line=yes'*) p=1;; *) p=0;; esac && \
            if [ \"\$(tail -c 1 $old | od -An -c | tr -d ' ')\" = '\n' ]; then nl=1; else nl=0; fi && \
            cs=\$(stat -c %s $old) && \
            if [ \"\$cs\" -ge $size ] && [ \"\$(head -c $size $old | sha256sum | cut -d' ' -f1)\" = $sum ]; then pre=1; else pre=0; fi && \
            if $BIN verify-state --dir state --last-ack 0 | grep -q '^class=OK_'; then sp=1; else sp=0; fi && \
            if systemctl --user is-active --quiet plantsense; then sr=1; else sr=0; fi && \
            echo recovery_first=\$r gap=\${gap:-NA} partial_flag=\$p old_ends_newline=\$nl old_prefix_ok=\$pre state_parses=\$sp service_running=\$sr") \
            || die "product checks failed to run"
        local gap max plaus pflag onl pok
        gap=$(kv gap "$v")
        # Upper bound: the cut came at most one interval after the last tick,
        # and the service started before we saw it (+10 s for the capture).
        max=$((t_back - t_cut + ivl + 10))
        plaus=0
        [ "$gap" != NA ] && [ "$gap" -ge 0 ] && [ "$gap" -le "$max" ] && plaus=1
        pflag=$(kv partial_flag "$v"); onl=$(kv old_ends_newline "$v")
        pok=0; [ "$pflag" = $((1 - onl)) ] && pok=1
        say "product trial $n: $old -> $new: $v gap_max=$max"
        echo "$n,$(kv recovery_first "$v"),$gap,$max,$plaus,$pflag,$onl,$pok,$(kv old_prefix_ok "$v"),$(kv state_parses "$v"),$(kv service_running "$v")" >> "$OUT/product_results.csv"
    done
}

{
    echo "mode=$MODE pi=$PI date=$(date -Is) note=${NOTE:-}"
    echo "groups=$GROUPS_TO_RUN log_arms=$LOG_ARMS state_arms=$STATE_ARMS"
    echo "trials_log=$TRIALS_LOG trials_state=$TRIALS_STATE trials_product=$TRIALS_PRODUCT"
    echo "interval_ms=$INTERVAL_MS size=$SIZE delay=${DELAY_MIN}-${DELAY_MAX}s"
    echo "git_here=$(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo NA)"
    echo "git_pi=$(rsh "git -C $REMOTE_REPO rev-parse --short HEAD" 2>/dev/null || echo NA)"
    rsh "mkdir -p $RWORK && $BIN env --dir $RWORK" || die "dbench env failed or refused $RWORK on the Pi"
} > "$OUT/meta.txt"

say "results in $OUT (mode $MODE)"
for g in $GROUPS_TO_RUN; do
    case $g in
        log) run_log ;; state) run_state ;; product) run_product ;;
        *) die "unknown group $g (log, state, product)" ;;
    esac
done
python3 -I "$REPO/experiments/d_storage/analyze.py" trials "$OUT" | tee "$OUT/summary.md"
say "done: $OUT"
