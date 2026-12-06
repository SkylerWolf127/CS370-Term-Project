# Mechanism D experiments: custom storage (evaluation, M5)

Spec 3.2 mechanism D is plantsense's storage policy:

- **Session log** (`src/log.c`): `log_write_line` writes a line, calls `fflush`, then
  `fsync` after **every** line.
- **State file** (`src/state.c` → `src/durable.c`): `state_save` replaces the file
  atomically (temp file, `fsync`, `rename`, `fsync` of the directory).

Two experiments measure that policy: **D1**, what it costs, and **D2**, what it buys
when the power goes out mid-write.

**Every number in a report comes from running these scripts on the Pi.** Nothing in
this directory has a result yet, and the result tables below stay blank until you fill
them in from `summary.md`. Status: implemented; Pi verification pending (see the main
README's [Verification status](../../README.md#verification-status)). The shipped policy does not change. Batching and the naive
state writer are experimental ablations that exist only in this harness.

> **Warnings: read these before D2**
>
> - **Back up the SD card first** (e.g. `sudo dd if=/dev/mmcblk0 of=pi.img bs=4M
>   status=progress` from another machine, or Raspberry Pi Imager's backup).
> - **Repeated hard resets can corrupt a filesystem.** ext4's journal usually copes,
>   but an SD card's controller is not obliged to. If the Pi fails to boot, restore the
>   image.
> - **Run D2 before the 48-hour soak (M4), never during it.** A reset in the middle of
>   the soak ruins the soak.

## What is measured, and with what

`build/dbench` (`make experiments`; not part of plain `make`) drives the **shipping**
code. It does not re-implement any of it:

| Arm | Code path | What differs |
|---|---|---|
| `nosync` | `log_open` / `log_write_line` / `log_close` | sync hook (`log_set_sync`) is a no-op: `fflush` only |
| `each` | same | real `fsync` every line: **the shipped policy** |
| `batch5`, `batch30` | same | hook calls `fsync` every Nth line, and once at close (ablation) |
| `atomic` | `state_save` → `durable_replace` | none: **the shipped save** |
| `naive` | harness only (`dbench_core.c`, marked ABLATION) | `fopen(path,"w")`, write, `fclose`, no `fsync`; writes the same bytes as `state_save` (a test checks this byte for byte) |

`src/` is unchanged. The harness attaches only through the hook that
`include/log.h` already exports.

### dbench

```
dbench log   --policy nosync|each|batchN --dir D --lines L --interval-ms M --size B [--ack]
             [--csv FILE --run R]
dbench state --mode atomic|naive --dir D --interval-ms M [--lines L] [--ack] [--csv FILE --run R]
dbench verify-log   --dir D [--last-ack S]
dbench verify-state --dir D --last-ack S
dbench env --dir D
```

- **Log lines** are `seq=0000000042 <pad> crc=1a2b3c4d`: sequence-numbered, padded to
  `B` bytes including the newline (default 200, about one real session line), with a
  CRC-32 over everything before ` crc=`. Torn or garbled lines therefore fail their
  check. The pad depends on `seq`, so a line copied from elsewhere also fails.
- **The state arms** write `last_tick=<seq>` in a normal `state.txt`. `verify-state`
  parses it with the production `state_load`.
- **`--ack`**: after each point the *policy* treats as durable, dbench prints
  `ACK <seq>` and flushes stdout:
  - `nosync`: after every `fflush` (that is the policy's own idea of "done")
  - `each`: after every `fsync`
  - `batchN`: every Nth line and at close
  - state arms: after every successful save

  A second machine records the ACKs. The Pi cannot witness its own loss.
- **Refusal**: it refuses (exit 3) when `D` is on tmpfs or overlayfs, because the
  experiment is about the SD card. Every run prints the filesystem type and mount
  options, then an environment block: kernel, card name and manfid from `/sys`, root
  fs mount options, `vm.dirty_expire_centisecs`, `vm.dirty_writeback_centisecs`, and
  `stat_file=`, the `/sys` stat file of the partition holding `D`.
- **`--lines 0`** runs until SIGTERM, SIGINT or the reset. A signal stops it cleanly
  with exit 0.
- **Exit codes**: 1 I/O or memory error, 2 usage, 3 refused, 4 the witness went away.
- **`verify-log` prints**: `present_max`, `lost_acked = max(0, last_ack - present_max)`,
  `holes` (missing seqs below `present_max`), `torn_tail` (the last line has no
  newline or fails its CRC), `bad_checksums` (bad lines before the last one),
  `file_missing` and `lines`.
- **`verify-state` prints** `class` and `seq`, plus `leftover_tmp` (`*.tmp` files in
  `D`). The classes are:
  - `OK_LATEST`: parses, seq ≥ last_ack
  - `OK_OLD`: parses, seq < last_ack
  - `TORN`: does not parse
  - `EMPTY`: zero bytes
  - `MISSING`: no file

### Build and test (any Linux machine, no hardware)

Run these from a clone on a real disk. `make test` runs `build/dbench`, which refuses
tmpfs, so a clone under a tmpfs `/tmp` fails `test_dbench`.

```sh
make && make test                 # make test also builds build/dbench
make experiments                  # just the harness
python3 -I experiments/d_storage/analyze.py --selftest
```

`tests/test_dbench.c` covers the following:

- **the batch hook**, with a counting stub:
  - `batch5` syncs on lines 5, 10, … and once at close
  - `each` syncs on every line
  - `nosync` never syncs
- **`verify-log`** on synthetic files: clean, missing tail, hole, torn tail, zero-filled
  tail, bad last line, bad checksum mid-file, file missing, empty file
- **`verify-state`**: latest, old, torn, empty, missing, leftover temp file
- **the naive arm**: it writes the same bytes as `state_save`
- **`--ack`**: the output format
- **refusal**: tmpfs is refused
- **`analyze.py --selftest`**

`tests/test_dbench_power.c` is the no-reboot control in miniature. It runs every log
arm and the atomic state arm, kills each one with `kill -9` mid-run, and requires
`lost_acked = 0`, no holes and no bad checksums.

---

## D1: the cost of fsync and of batching

**Hypothesis H1.** `fsync` after every line costs milliseconds-class latency per line on
the SD card, far below the capture interval. Batching every N lines divides the mean
per-line cost (1 / lines-per-second) and the sectors written per line by about N.

The batching part can hold only while the sync dominates. Neither number can fall below
the `nosync` arm's own cost.

**Falsified if** any of these holds:

- `each`'s median latency is under 0.1 ms or over 50 ms (not milliseconds-class).
- `each`'s p99 exceeds 1 % of the capture interval.
- For `batch5` or `batch30`, lines/s is not within a factor of 2 of `min(N × each,
  nosync)`.
- For `batch5` or `batch30`, sectors per line is not within a factor of 2 of
  `max(each / N, nosync)`.

**Procedure (on the Pi):**

```sh
cd ~/CS370-Term-Project && git pull && make && make experiments && make test
NOTE="room 21C, card: <brand/size>" experiments/d_storage/bench.sh
```

- The optional argument is the work directory. It defaults to
  `experiments/d_storage/work` on the SD card.
- Knobs: `N` (2000 lines per run), `RUNS` (3 per arm), `SIZE` (200), `PAUSE` (5 s),
  `ARMS` (`nosync each batch5 batch30 atomic naive`).

**Output:** `experiments/d_storage/results/bench/<stamp>/`, not committed. It contains:

- `meta.txt`: environment block, git commit, board, the settings
- `runs.csv`: `arm,run,lines,wall_ns,sectors_before,sectors_after`
- `latency.csv`: `arm,run,i,latency_ns`
- `dbench_stdout.txt`
- `summary.md`, from `analyze.py bench`, with three tables:
  - n, median, p95, p99 and max latency per arm
  - lines/s and sectors per line (×512 B = bytes per line)
  - median and p99 latency as a percentage of the capture interval, taken from
    `interval_seconds` in `plantsense.conf` (default 60)

**Controls**

| Control | How |
|---|---|
| Order effects | ABAB: each block runs every arm once, in order; `RUNS` blocks |
| Replication | 3 runs per arm; latency is pooled over runs, throughput and sectors are medians over runs |
| Cold start per run | `sync` then a `PAUSE`-second sleep before each run, so earlier dirty pages are written before counting |
| Nothing else writing | `systemctl --user stop plantsense` (restarted at the end if it was running) |
| Same directory, same size | `WORK/cur` is removed and recreated each run, and every run uses `SIZE` |
| Delayed writeback counted | Sectors are read before the run and after a `sync` that follows it, so `nosync`'s later writeback is included |
| Harness I/O not counted | The latency CSV and stdout go to `/dev/shm` during a run and are copied off afterwards |
| Clock | Latency is CLOCK_MONOTONIC around `log_write_line` (write + fflush + hook) or `state_save` |

The sector count is device-wide: anything else writing to the card in that window
(journald, for example) is included. Three runs per arm show how large that noise is.

**Results (fill in from `summary.md`)**

| arm | n | median (ms) | p95 (ms) | p99 (ms) | max (ms) | lines/s | sectors/line | p99 / interval (%) |
|---|---|---|---|---|---|---|---|---|
| nosync | | | | | | | | |
| each | | | | | | | | |
| batch5 | | | | | | | | |
| batch30 | | | | | | | | |
| atomic | | | | | | | | |
| naive | | | | | | | | |

H1 held / falsified because: ___

---

## D2: what survives a power cut mid-write

**Hypothesis H2 (log).** After a hard reset:

- **`nosync`** loses roughly the last 5-30 s of lines: ext4's 5 s journal commit plus
  the writeback timers (`dirty_writeback_centisecs`, `dirty_expire_centisecs`, 30 s by
  default).
- **`each`** loses 0 acknowledged lines.
- **`batchN`** loses at most N−1.
- **No arm** shows holes or garbage mid-file. A torn last line (the one in flight) is
  allowed.

**Falsified if** any of these holds:

- `each` has `lost_acked > 0` in any trial.
- `batchN` has `lost_acked > N−1` in any trial.
- Any arm has `holes > 0` or `bad_checksums > 0`.
- `nosync` loses nothing in every trial.
- `nosync` loses more than 35 s of lines (35 × 1000 / `INTERVAL_MS`) in any trial.

**Hypothesis H3 (state).** `atomic` never shows TORN, EMPTY or MISSING. `naive` may.
ext4's `auto_da_alloc` heuristic flushes a file that is truncated and rewritten in
place, so it can mask naive's weakness. This part is exploratory: **report whatever
occurs.**

**Falsified if** `atomic` is ever TORN, EMPTY or MISSING. `atomic` showing OK_OLD
would also contradict durability, because its ACK comes after `state_save` returns.
Report it if it happens.

### Setup (once)

- **Second machine:**
  - Linux, with `bash`, `ssh`, `timeout` and `python3`
  - a clone of this repo
  - an ssh key for the Pi: `ssh-copy-id user@plantpi`
  - `ssh -o BatchMode=yes user@plantpi true` must succeed with no prompt
- **Pi:**
  - `make && make experiments`
  - `sudo -n true` must succeed. Raspberry Pi OS's first user has passwordless sudo;
    otherwise add a sudoers rule.
  - Back up the card.

### Procedure

Each command below runs on the **second machine**, from the repo root.

```sh
# 1. Control: kill -9, no reboot. Expect lost_acked = 0 for every arm.
PI=user@plantpi MODE=kill experiments/d_storage/power_trials.sh log state

# 2. Hard reset (sysrq b: reboot with no sync and no unmount).
PI=user@plantpi experiments/d_storage/power_trials.sh log state

# 3. Product: the real service and RECOVERY code (service enabled and running).
PI=user@plantpi experiments/d_storage/power_trials.sh product
```

The Pi's repo defaults to `~/CS370-Term-Project`; set `REMOTE_REPO` otherwise.

**Each log or state trial:**

1. ssh to the Pi. Stop the plantsense service, then start the arm with `--ack` in a
   fresh directory. The second machine tees stdout to `witness/<arm>_<n>.txt`.
2. After a uniform random 3-20 s, cut:
   - `MODE=reset`: `sudo sh -c 'echo b > /proc/sysrq-trigger'`
   - `MODE=kill`: `kill -9` the writer
3. Wait up to `BOOT_TIMEOUT` (180 s) for ssh. The script checks that the boot id
   changed, so a reset that did not happen aborts the run. Then it runs
   `verify-log` or `verify-state` over ssh and appends a row:
   - `results.csv`:
     `arm,trial,last_ack,present_max,lost_acked,holes,torn_tail,bad_checksums,file_missing`
   - `state_results.csv`: `arm,trial,last_ack,class,seq,leftover_tmp`

The defaults are 10 trials per log arm and 15 per state arm. Arms interleave within
each trial number. The writers write every `INTERVAL_MS` (100) ms.

**Each product trial** (default 5):

1. Check that the service is enabled and running, then wait a random 3-20 s.
2. Record the newest session file's name and size, and the SHA-256 of those bytes.
3. Hard-reset the Pi.
4. Wait for it to come back, and for the service to be running with a new session
   file. That wait is up to 300 s, because plantsense may wait 120 s for the clock.
5. Check:
   - **`recovery_first`**: the first line of the new file is `RECOVERY previous run
     ended uncleanly …`
   - **`gap_plausible`**: 0 ≤ `gap` ≤ (time from the cut until the service was seen
     back) + `interval_seconds` + 10 s
   - **`partial_ok`**: `partial_last_line=yes` appears exactly when the old file's
     last byte is not a newline
   - **`old_prefix_ok`**: the old file still starts with the recorded bytes. Its
     size may only have grown, if a tick landed between the record and the cut, and
     recovery never rewrites it.
   - **`state_parses`**: `state/state.txt` loads with `state_load`
   - **`service_running`**: the service is active

   Each check gives a row in `product_results.csv`.

**Output:** `experiments/d_storage/results/power/<stamp>_<mode>/`, not committed. It
contains `meta.txt` (environment block, settings, git commits on both machines),
`trials.log`, `witness/`, the CSVs, and `summary.md` from `analyze.py trials`:

- **log arms**, per arm: n, the fraction of trials with any loss, lost_acked min,
  median and max, and the trials with holes, a torn tail, bad checksums or a missing
  file
- **state arms**: counts per class, and the trials that left a temp file
- **product**: the pass counts per check, and the gap's min, median and max

### Manual real power pull (3 trials)

`sysrq b` resets the CPU but never removes power from the SD card. The card's
controller keeps power and can finish whatever its own cache holds. A real pull is
the stronger test. Run it after the reset trials:

```sh
PI=user@plantpi MODE=pull experiments/d_storage/power_trials.sh log state product
```

`MODE=pull` defaults to 3 trials per arm. At the cut, the script beeps and prints
`PULL THE PI POWER NOW`. Then:

1. Pull the USB-C power cable (not the wall switch of a powered hub).
2. Press Enter.
3. Wait about 5 s and plug it back in.

The witness, the boot-id check and the verification are the same as for `reset`.
Keep the second machine on a different power source from the Pi.

### Controls

| Control | How |
|---|---|
| fflush vs fsync | `MODE=kill`. The page cache survives a process death, so every arm should show `lost_acked = 0`. Loss under reset but not under kill is loss of the page cache, which is exactly what fsync addresses |
| Did it really reset? | boot_id before and after; the run aborts if it did not change |
| Random cut point | uniform 3-20 s per trial (`DELAY_MIN`, `DELAY_MAX`) |
| Same conditions | same line size, write interval and card; arms interleaved within each trial number |
| Independent witness | ACKs are recorded on the second machine, never on the Pi |
| Real recovery code | the product group uses the installed service, not the harness |

### Limits (state these in the report)

- **`sysrq b` is not a power cut.** The SD card keeps power, so its controller can
  still flush its internal cache. Only the 3 manual pulls test that, and 3 is a small
  sample.
- **A witness line lost in transit makes the loss look smaller than it was.** The ACK
  is printed after the data is durable, but the Pi can die before the TCP segment
  carrying it leaves. Then `last_ack` is too low and `lost_acked` undercounts. The
  ACK can never be too high, so `each` showing 0 loss is not weakened by this.
- **Trial counts are small** (10, 15, 5, 3). Report counts, not rates with false
  precision.
- **`bench.sh`'s sector counts are device-wide**: other writers in the window are
  included.

### Results (fill in from `summary.md`)

Log arms, `MODE=reset`:

| arm | n | trials with loss | lost_acked min / median / max | holes | torn tail | bad checksums | missing |
|---|---|---|---|---|---|---|---|
| nosync | | | | | | | |
| each | | | | | | | |
| batch5 | | | | | | | |
| batch30 | | | | | | | |

Log arms, `MODE=kill` (control):

| arm | n | trials with loss | lost_acked min / median / max | holes | torn tail | bad checksums | missing |
|---|---|---|---|---|---|---|---|
| nosync | | | | | | | |
| each | | | | | | | |
| batch5 | | | | | | | |
| batch30 | | | | | | | |

State arms, by mode:

| mode | arm | n | OK_LATEST | OK_OLD | TORN | EMPTY | MISSING | leftover .tmp |
|---|---|---|---|---|---|---|---|---|
| reset | atomic | | | | | | | |
| reset | naive | | | | | | | |
| kill | atomic | | | | | | | |
| kill | naive | | | | | | | |
| pull | atomic | | | | | | | |
| pull | naive | | | | | | | |

Product:

| mode | n | recovery_first | gap_plausible | partial_ok | old_prefix_ok | state_parses | service_running | gap min / median / max (s) |
|---|---|---|---|---|---|---|---|---|
| reset | | | | | | | | |
| pull | | | | | | | | |

Manual pulls (log arms):

| arm | n | trials with loss | lost_acked min / median / max | holes | torn tail |
|---|---|---|---|---|---|
| nosync | | | | | |
| each | | | | | |
| batch5 | | | | | |
| batch30 | | | | | |

H2 held / falsified because: ___

H3 held / falsified because: ___

Afterwards, remove the trial directories on the Pi: `rm -rf ~/CS370-Term-Project/experiments/d_storage/work`.
