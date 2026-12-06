# Mechanism E: one process per sensor, a hub, and a supervisor

Spec 3.2 mechanism E. `plantsense --monitor` no longer runs everything in one
process (unless you ask it to, see "Process model" below):

```
systemd user unit (plantsense.service)     restarts the supervisor
└─ plantsense --monitor                    ps-super   spawns and restarts children only
    ├─ plantsense --hub                    ps-hub     session log, state, fusion, verdicts,
    │                                                 config reload (the old monitor loop)
    ├─ plantsense --worker camera          ps-camera  rpicam-still -> light level
    └─ plantsense --worker soil            ps-soil    I2C/GPIO read -> raw count + temp
workers --datagrams--> state/hub.sock --> hub
```

`ps -e -o pid,ppid,comm,args | grep ps-` shows the tree; the `comm` names
come from `prctl(PR_SET_NAME)`.

## Command line (internal flags are not in `--help`/usage on purpose)

| Command | Who runs it |
|---|---|
| `plantsense --monitor [--process-model=multi\|inproc] [--metrics]` | systemd (or you) |
| `plantsense --hub --incarnation N [--process-model=multi] [--metrics=PATH]` | the supervisor only |
| `plantsense --worker camera\|soil --incarnation N [...] [--metrics=PATH]` | the supervisor only |

`--metrics` (experiments only, never a config key): the supervisor creates
`logs/metrics_<YYYYMMDD_HHMMSS>.csv` and passes `--metrics=<that file>` to every
child. Workers write `read` rows, the hub writes `recv` and `tick` rows. With
`inproc` the one process writes `read` and `tick` rows. Row formats are in
`include/metrics.h`, and `experiments/README.md` explains their use.

`--hub` refuses to start unless something holds `state/plantsense.lock` (exit 7):
it must never unlink a socket another hub owns. `--incarnation` is required for
the internal roles; it is 1 at first start and +1 per restart of that child.

## Process model

`process_model=multi|inproc` in `plantsense.conf` (file only, no menu item;
default `multi`). `--process-model=` on the command line overrides it.
`inproc` is the original single-process loop, byte for byte: it is the
baseline for the experiments in `experiments/`.

## Files

| Path | Writer | Contents |
|---|---|---|
| `state/hub.sock` | hub | AF_UNIX datagram socket, mode 0600 |
| `state/hw.lock` | workers, menu | per-device OFD locks: byte 0 camera, byte 1 soil |
| `state/supervisor.txt` | supervisor (only) | per child: pid, state, started_at, incarnation, restarts, last_exit |
| `logs/supervisor.log` | supervisor | append-only, fsynced per line |

Supervisor log lines (each ends in `mono=<CLOCK_MONOTONIC ns>` so experiments
can line them up with the metrics CSV):

```
2026-12-05T20:52:18 child=hub pid=84263 event=DIED status=killed(9) uptime=14s mono=...
2026-12-05T20:52:19 child=hub event=RESTART n=1 backoff=1s incarnation=2 pid=84324 mono=...
```

Hub-only session log lines:

```
<ts> EVENT worker=soil state=RESTARTED incarnation=3     a worker's first reading after a restart
<ts> EVENT ipc=MALFORMED count=N                         bad datagrams dropped; at most one line a minute
```

## Behavior you should know about

- **Restart policy** (`src/supervisor.c`): per child, backoff 1, 2, 4, 8, 16,
  30, 30... s, back to 1 s after a run of 60 s or more. Never gives up, except
  on exit codes a restart cannot fix (2 config, 7 usage, 8 already running,
  9 socket path too long): then it stops everything and exits with that code,
  and systemd's `RestartPreventExitStatus` does not restart it either.
- **Stop order**: SIGTERM to the workers, up to 6 s, SIGKILL; then the hub, up
  to 8 s. The unit uses `KillMode=mixed` so systemd's SIGTERM reaches only the
  supervisor and this order actually happens; anything left at
  `TimeoutStopSec=20` is SIGKILLed with the whole cgroup.
- **SIGHUP** (`systemctl --user reload plantsense`) is forwarded to all three.
- **Supervisor SIGKILLed**: `PDEATHSIG` kills every child; systemd restarts the
  supervisor; the new hub logs `RECOVERY` exactly as before.
- **Ticks**: the hub ticks when the camera reading of a slot arrives (after
  waiting up to 10 s past the slot for that slot's soil reading), or 10 s after
  an interval with no camera reading. Each reading feeds at most one tick; a
  reading older than 2 x interval + 10 s is never used.
- **First reading after start** comes at the next slot boundary, so up to one
  interval after start (in-process: immediately).
- **A hung worker is not restarted** (known gap): it shows as LOST, but only a
  death makes the supervisor act.
- **Error reasons are cut to 63 characters** in multi mode (the datagram's
  reason field). The long I2C permission hint is the one that gets cut.
- **GPIO backend**: a missing soil reading logs `soil=ERROR(read failed)`; the
  GPIO line format has no room for a reason. The detail goes to the journal.
- **Stale temp images** are removed by the camera worker at start, under the
  camera lock, and reported in the journal (`journalctl --user -u plantsense`),
  not in the session log as in-process mode does.

## Verify on the Pi (E1)

Everything below has only been run on a Fedora desktop with fake hardware so
far. Run it on the Pi before trusting any of it.

```sh
cd ~/CS370-Term-Project && git pull && make && make test
deploy/install.sh                       # re-installs the unit: KillMode=mixed, exit 9
systemctl --user daemon-reload
./build/plantsense                      # starts monitoring; choose 6 to leave it running
ps -e -o pid,ppid,comm,args | grep -E 'ps-(super|hub|camera|soil)'
```

1. **Tree and readings**: four processes as above. `tail -f logs/session_*.txt`
   shows one line per interval with real `level=` and `soil=` values. The menu
   header shows a `[workers: hub up | camera up | soil up]` line.
2. **Worker restart**: `pkill -9 -x ps-soil`. `logs/supervisor.log` gets `DIED
   status=killed(9)` then `RESTART n=1 backoff=1s incarnation=2`; the session
   log gets `EVENT worker=soil state=RESTARTED incarnation=2`, and camera lines
   continue with no gap.
3. **Hub restart**: `pkill -9 -x ps-hub`. A new session log starts with a
   `RECOVERY` line; the workers keep their pids.
4. **Supervisor kill**: `kill -9 $(pgrep -x ps-super)`. All children vanish
   (`pgrep -x ps-hub` prints nothing), systemd restarts the unit after 5 s
   (`systemctl --user show plantsense -p NRestarts` goes up), new log starts
   with `RECOVERY`.
5. **Clean stop**: menu item 0. `logs/supervisor.log` shows STOP for camera and
   soil before the hub, `state/state.txt` has `running=0`, nothing is left in
   `pgrep -a 'ps-|rpicam|gpioget'`.
6. **Panel calibration while monitoring**: menu 2 -> c, and 7. They should no
   longer produce a failed reading in the log; the panel may print "Waiting for
   the background monitor to finish its reading..." first.
7. **Reload**: change the interval in the menu. The next line in the log is
   `CONFIG reloaded interval=...` and the spacing changes.
8. **In-process baseline**: add `process_model=inproc` to `plantsense.conf`,
   `systemctl --user restart plantsense`: one `plantsense` process, no `ps-`
   names, log lines as before. Remove the line and restart to go back.
