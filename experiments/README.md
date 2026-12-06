# Mechanism E experiments (evaluation, M5)

Four experiments compare `process_model=multi` (supervisor, hub, one worker per
sensor: `scripts/mechanism-e.md`) with `process_model=inproc` (the original
single-process loop, the baseline). **Every number in a report comes from
running these scripts on the Pi.** Nothing here has a result yet, and the
tables at the end of each section are blank until you fill them in from
`summary.md`. Status: implemented; Pi verification pending (see the main README's
[Verification status](../README.md#verification-status)).

## How the scripts work

- `experiments/common.sh` (sourced by every script):
  1. Stops the real service (`systemctl --user stop plantsense`) if it is
     running, and starts it again on exit, including after Ctrl-C.
  2. Copies `plantsense.conf`, keeps your calibration, forces
     `interval_seconds=$INTERVAL` (default 20), and restores the original on
     exit.
  3. Runs `plantsense --monitor --process-model=<m> --metrics` as a transient
     user unit, `plantsense-exp`. It uses the same `Restart=on-failure`,
     `RestartSec=5`, `KillMode=mixed` and `RestartPreventExitStatus` as
     `deploy/plantsense.service.in`, so systemd restarts a killed in-process
     run exactly as it would in production.
  4. Puts `scripts/fault/fake-bin` first on PATH. Its `rpicam-still` runs the
     real camera, unless `/tmp/plantsense_camera_delay` holds N, in which case
     it sleeps N seconds first.
- Each run writes `experiments/results/<exp>/<YYYYMMDD_HHMMSS>/` (not
  committed), containing:
  - `meta.txt`: interval, kernel, board, git commit, your `NOTE`
  - the config that was used
  - the metrics CSVs
  - `summary.md`, which comes from `analyze.py`
- `experiments/analyze.py` uses only the Python standard library and is run
  with `python3 -I`.
  - Each table gives n, min, median, p95 (nearest rank) and max per
    condition.
  - A p95 with n < 20 is flagged "n too small".
  - `--selftest` checks it against synthetic data with known percentiles
    (`make test` runs this).
- Metrics rows (`include/metrics.h`) use CLOCK_MONOTONIC ns everywhere:
  - `read,model,sensor,incarnation,seq,t_sched,t_start,t_done,ok,err` comes
    from the workers (multi) or the one process (inproc).
  - `recv,sensor,incarnation,seq,t_done,t_recv` comes from the hub.
  - `tick,tick_no,t_tick,cam_used,soil_used,cam_inc,soil_inc` is written for
    every log line. `cam_used` and `soil_used` hold the seq the tick consumed,
    or -1 when it consumed nothing.
  - In inproc a tick has one `t_sched`, its scheduled start, so soil lateness
    includes the camera's time. Measuring that is the point of E1.

## Controls (all experiments)

| Control | How |
|---|---|
| Same hardware | Same Pi 4B, camera, soil sensor and SD card for every run. Note the board line in `meta.txt` |
| Nothing else running | The scripts stop `plantsense` and start it again afterwards. Do not open the menu during a run |
| Same settings | Same `interval_seconds` (scripts force it) and the same calibration (your conf is copied unchanged) |
| Order effects | ABAB: two blocks, multi then inproc each time |
| Environment | `NOTE="room light: desk lamp on; 14:10" experiments/eN_....sh` is recorded in `meta.txt`. Light affects capture time slightly, so run both models of one experiment in one sitting |
| Clock | Every timestamp is CLOCK_MONOTONIC. NTP steps cannot affect any interval |

Before any experiment:

```sh
cd ~/CS370-Term-Project && git pull && make && make test
python3 -I experiments/analyze.py --selftest
```

---

## E1: isolation from a slow camera

**Hypothesis.** In inproc, soil lateness (`t_start - t_sched` of the soil read)
grows with camera delay, because soil is read after the camera in the same
loop. In multi it stays flat, near zero, at every delay. Tick interval
deviation grows with the delay in inproc and stays small in multi. At 45 s the
capture is killed at CAM_TIMEOUT_MS (15 s), so that point measures a timeout,
not a slow success.

**Falsified if** multi soil lateness at 15 s or 45 s delay has a median more
than 100 ms above its 0 s median, or inproc soil lateness does *not* rise by
roughly the delay (capped near 15 s).

**Procedure.** `N=20 INTERVAL=20 NOTE="..." experiments/e1_isolation.sh`
- Delays 0, 2, 5, 15, 45 s (`DELAYS="..."` to change).
- For each delay: multi, inproc, multi, inproc, with N/2 ticks per block.
- About 1.5 to 2 hours with the defaults.

**Metrics.** Soil lateness; tick interval deviation (`|tick gap - interval|`);
readings lost (read, but no tick consumed them).

**N.** 20 ticks per (model, delay); 10 conditions; 200 ticks.

| model | delay | n | soil lateness median / p95 (ms) | tick dev median / p95 (ms) | soil lost | camera lost |
|---|---|---|---|---|---|---|
| multi | 0 s | | | | | |
| inproc | 0 s | | | | | |
| multi | 2 s | | | | | |
| inproc | 2 s | | | | | |
| multi | 5 s | | | | | |
| inproc | 5 s | | | | | |
| multi | 15 s | | | | | |
| inproc | 15 s | | | | | |
| multi | 45 s | | | | | |
| inproc | 45 s | | | | | |

Date / time of day: ____  Room light: ____  Result supports / falsifies: ____

---

## E2: recovery from a crash

**Hypothesis.**
- Killing one worker (`kill -9`) leaves the other sensor with zero gap at the
  hub: its arrival spacing stays one interval, and it loses 0 readings.
- The killed sensor costs about backoff (1 s) + start-up + up to one interval
  before its first fresh reading.
- Killing the hub loses both sensors only until the new hub binds the socket,
  about 1 s plus at most one interval.
- Killing inproc loses both sensors for at least RestartSec (5 s) + start-up.

**Falsified if**
- the other sensor loses ≥ 1 reading in more than 1 of N worker kills, or
- the median kill→respawn for a worker is above 2 s, or
- inproc kill→fresh reading has a median *below* 5 s.

**Procedure.** `N=10 INTERVAL=20 NOTE="..." experiments/e2_recovery.sh`
- Each block: multi (N/2 kills each of camera, soil and hub, at random phases
  in the interval), then inproc (N/2 kills of the whole process). Two blocks
  (ABAB).
- Multi waits 60 s + one interval between kills so backoff is reset to 1 s
  (`SUP_HEALTHY_S`). That means every kill measures the first restart, not a
  crash loop; E4 measures crash loops.
- About 1.5 hours with the defaults.

**Metrics** (computed by `analyze.py e2` from `kills.csv`, the supervisor log
and the metrics CSVs):
- kill→respawn: the next `RESTART ... mono=` line for that child (multi), or
  the next `# start,inproc` row (inproc)
- kill→first fresh reading at the hub: the first `recv` with a higher
  incarnation (multi), or the first `read` after the kill (inproc)
- the other sensor's gap at the hub, and the readings it lost:
  `round(gap / interval) - 1`

**N.** 10 kills per target: camera, soil and hub (multi), process (inproc).

| model | killed | n | respawn median / p95 (ms) | fresh reading median / p95 (ms) | other sensor lost (total) |
|---|---|---|---|---|---|
| multi | camera | | | | |
| multi | soil | | | | |
| multi | hub | | | | |
| inproc | process | | | | |

Date / time of day: ____  Room light: ____  Result supports / falsifies: ____

---

## E3: steady-state overhead

**Hypothesis.**
- IPC latency (`t_recv - t_done`) has p95 < 1 ms.
- Summed RSS of plantsense processes is higher in multi by about two process
  images (supervisor + one extra; each is small with no heap).
- The CPU difference is small next to the CPU used by `rpicam-still` itself.

**Falsified if** IPC p95 ≥ 1 ms, or multi's median tree CPU exceeds inproc's
by more than 25 % of rpicam-still's share (the "reaped children" table).

**Procedure.** `MINUTES=10 INTERVAL=20 NOTE="..." experiments/e3_overhead.sh`
- Per block: let the model settle for two intervals, then sample `/proc`
  every 5 s for MINUTES/2.
- The sample covers every process under the unit's main pid: utime + stime
  of the live processes, cutime + cstime of reaped ones (rpicam-still,
  gpioget), and VmRSS.
- ABAB, so MINUTES total per model. About 25 minutes.

**Metrics.** Tree CPU %; reaped-children CPU %; summed RSS (MiB, plantsense
processes only); IPC latency (µs) per sensor.

**N.** About 60 CPU intervals and 60 RSS samples per model; about 30 recv rows
per sensor.

| model | n | CPU % median / p95 | children CPU % median | RSS median (MiB) | IPC p95 (µs) |
|---|---|---|---|---|---|
| multi | | | | | |
| inproc | | | | | — |

Date / time of day: ____  Room light: ____  Result supports / falsifies: ____

---

## E4: crash loop

**Hypothesis.** When a worker exits immediately every time, the supervisor
restarts it with backoff 1, 2, 4, 8, 16, 30 s:
- about 6 restarts in 60 s (1+2+4+8+16 = 31 s, plus 30 s for the next)
- not hundreds
- negligible CPU, so no spin

The other children are not restarted.

**Falsified if** more than 7 camera restarts in 60 s, any hub or soil restart,
or the supervisor's own CPU exceeds 1 % of the run (0.6 s in 60 s).

**Procedure.** `RUN=60 NOTE="..." experiments/e4_crashloop.sh`
- Builds `experiments/crashloop.c`. It links the real `src/supervisor.c` with
  its production policy (`sup_config_defaults`) and swaps the three children
  for stubs:
  - camera: `sh -c 'exit 1'`
  - hub and soil: shells that run until SIGTERM
- Hardware is untouched; the service is stopped only to keep the CPU quiet.
- Repeat it 3 times to see the spread.

**Metrics.** Camera restarts in RUN s; their offsets from start (they should
double); supervisor CPU (user + sys); children's CPU.

**N.** 3 runs of 60 s.

| run | camera restarts | restart offsets (s) | supervisor CPU (s) | children CPU (s) | hub / soil restarts |
|---|---|---|---|---|---|
| 1 | | | | | |
| 2 | | | | | |
| 3 | | | | | |

Date / time of day: ____  Result supports / falsifies: ____

---

## Threats to validity (to discuss in the report)

- In multi, `t_sched` is the slot boundary. In inproc it is the start of the
  tick. Both are "when this reading should have begun", but inproc's ticks
  drift by the loop's own duration. Tick deviation exposes that drift, and
  lateness does not.
- The delay wrapper adds a `sh` exec to every capture (both models alike).
- E2 inproc respawn depends on systemd's RestartSec=5, which is a
  configuration value and not a property of the mechanism. Say so when
  comparing.
- One Pi, one room: the results do not generalise past this hardware.
