# CS370-Term-Project
## An embedded Raspberry Pi Application to do the thing!

Brought to you by: The C<sup>(-1)</sup>-Team
*Bringing you "functional" software since 2024*

## AI Disclosure
As part of the assignment description and requirements, Claude Code was required in the workflow.

---

# What plantsense does

`plantsense` watches a house plant. It measures how much light the plant gets with
the Raspberry Pi camera and how wet its soil is with a capacitive soil sensor. Every
reading is logged with a verdict such as `NEEDS MORE LIGHT` or `NEEDS WATER`. It runs
unattended in the background, survives unplugged sensors, crashes and power cuts, and
you control it from a text menu. What has been verified on the Pi is listed in
[Verification status](#verification-status).

## Features so far

| Milestone | Feature |
|---|---|
| M2 | Light level from a camera frame: fixed-point math only (no floats), locked exposure so brightness tracks real light, running average, verdict `LIGHT OK` / `NEEDS MORE LIGHT` / `NEEDS LESS LIGHT` |
| M2 | Interactive menu; settings saved to `plantsense.conf`; one log file per session in `logs/` |
| M2 | Camera capture through `rpicam-still` with a timeout; the temp image is always deleted; child processes are always reaped |
| M3 | Soil moisture: Adafruit STEMMA I2C sensor (default; percent moisture plus temperature) or a 1-bit GPIO comparator sensor (legacy) |
| M3 | Soil calibration from the menu (dry point / wet point); median of 3 samples with retries |
| M3 | Optional day/night light goal: sunrise/sunset window, hours-of-light target per day, a `DAY SUMMARY` line after sunset |
| M3 | "Capture now" shortcuts: use the current camera frame as the optimal light level, or the current soil reading as the optimal moisture |
| M4 | Background monitor (a systemd user service) controlled by the menu; starts at boot again after a power cut |
| M4 | Sensor health: each sensor is marked `LOST` after 3 failed readings in a row and `RECOVERED` on the first success. One failing sensor never stops the other |
| M4 | Crash and power-loss recovery: durable state file, a `RECOVERY` line after an unclean shutdown, today's light total restored when safe |
| M4 | Every log line is `fsync`ed; config and state files are replaced atomically, so a power cut never leaves half a file |
| M4 | Clock sanity: waits for a stale clock at start, logs `EVENT clock=BEHIND` / `EVENT clock=STEPPED` |
| M4 | Live log view, live settings reload, single-instance lock, fault-injection tooling (`scripts/fault/`) |
| M4 | Sensor fusion (spec 3.1): a `plant=` status decided from soil **and** light together (`STRESSED`, `ROT RISK`, ...) |
| M4 | Drying model: learns how fast the pot dries in bright vs other light, predicts time until it needs water (`eta=`), detects watering |
| M4 | `EVENT drying=FAST` when an hour dries much faster than that light normally explains |
| M4 | Mechanism E (spec 3.2): each sensor runs in its own process. A hub writes the log, and a team-written supervisor restarts any process that dies, with backoff (`process_model=multi`, the default) |
| M4 | The original single-process loop is kept as `process_model=inproc`, the baseline. It writes byte-identical log lines for the same readings |
| M4 | Per-sensor hardware locks (`state/hw.lock`): menu calibration and the background monitor take turns instead of colliding |
| M4 | Menu header shows each worker's state and restart count (`[workers: hub up \| camera up \| soil up]`) |
| M4 | `--metrics` timing instrumentation and four scripted experiments (isolation, recovery, overhead, crash loop) with a stdlib-only analyzer (`experiments/`) |
| M5 | Mechanism D storage experiments: `build/dbench` cost benchmark (D1) and power-cut trials (D2) (`experiments/d_storage/`) |

## Verification status

This table is the single source of truth for what has run on real hardware (Raspberry
Pi 4B, Pi OS Trixie). Everything else in this README describes behaviour and should
agree with it. Every row passes `make test` on a desktop with fake hardware.

| Feature | Status | Evidence |
|---|---|---|
| Camera light sensing (capture, light level, light verdicts) | Working on the Pi | Reported by user 2026-12-05; transcript not yet in repo |
| STEMMA I2C soil sensor (moisture, temperature) | Working on the Pi | Reported by user 2026-12-05; transcript not yet in repo |
| Day/night cycle and calibration (sunrise/sunset, `DAY SUMMARY`, soil dry/wet points, capture-now) | Working on the Pi | Reported by user 2026-12-05; transcript not yet in repo |
| Fault recovery: camera fault, sensor unplug `LOST`/`RECOVERED`, `kill -9` restart with `RECOVERY` line (`scripts/fault/README.md` procedures 1-4) | Working on the Pi | Reported by user 2026-12-05; transcript not yet in repo |
| Per-user service and menu panel (`deploy/install.sh`, start/stop/reload from the menu) | Working on the Pi | Reported by user 2026-12-05; transcript not yet in repo |
| Power-cut recovery: boot-time resume, `RECOVERY` line, intact `plantsense.conf` and `state/state.txt` after a sysrq reboot and a real power pull (`scripts/fault/README.md` procedures 5-6) | Working on the Pi | Reported by user 2026-12-05; transcript not yet in repo |
| Clock checks `EVENT clock=BEHIND` / `STEPPED` | Implemented; Pi verification pending | Unit tests only (`test_fault`) |
| Sensor fusion, drying model, `EVENT drying=FAST` | Implemented; Pi verification pending | Unit tests only; thresholds untuned |
| Mechanism E multi-process mode (supervisor, hub, workers, `hw.lock`) | Working: multi-process path verified under the service on the Pi; experiments E1-E4 pending | Reported by user 2026-12-05; transcript not yet in repo |
| `--metrics` and experiments E1-E4 | Implemented; Pi verification pending | Desktop with fake sensors only; no results yet |
| Soak heartbeat and `soak/verify_soak.py` | Implemented; Pi verification pending | Unit tests and `--selftest` only |
| Mechanism D experiment (D1 cost, D2 power cuts) | Implemented; Pi verification pending | `test_dbench`, `test_dbench_power` (kill -9 control) only; no results yet |
| Legacy GPIO soil backend | Implemented; Pi verification pending | Unit tests with a fake `gpioget` only |

---

# Supported hardware and operating system

## Tested
| | |
|---|---|
| Board | **Raspberry Pi 4 Model B, 4 GB** |
| OS | **Raspberry Pi OS (64-bit), Trixie / Debian 13 based** |
| Camera | Raspberry Pi Camera module on the CSI connector (any module `rpicam-still` supports) |
| Soil sensor | Adafruit STEMMA Soil Sensor, product 4026 (I2C, address `0x36`) |

Development and the unit tests also run on an x86-64 Linux desktop (Fedora, GCC 16).
No hardware is needed for `make test`.

## Theoretical support (untested; expect to adjust)
| Platform | Notes |
|---|---|
| Raspberry Pi 5 | Should work. The camera connector is the smaller 22-pin type, so you need a Pi 5 camera cable. On some kernels the header GPIOs are not on `gpiochip0`; if you use the GPIO soil backend, check `gpiodetect` and change `SOIL_GPIO_CHIP` in `include/soil.h`. |
| Raspberry Pi 3B+, Zero 2 W | Should work on 64-bit Pi OS; camera captures will be slower. |
| Raspberry Pi OS Bookworm (Debian 12) | Not expected to build as-is: it ships GCC 12, and the code needs GCC 13 or newer (it uses C23 keywords such as `static_assert`). The GPIO soil backend also expects libgpiod **v2**, while Bookworm ships v1.6. The I2C backend and camera would work with a newer compiler. |
| Raspberry Pi OS Bullseye or older | Unsupported: the camera tool was `libcamera-still`, not `rpicam-still`. |
| Other Linux machines | Builds, tests and runs. Without the camera and sensor every reading is an error line, which is handy for development. Linux-only: it uses `prctl`, `flock`, `/proc/self/exe` and `/dev/i2c-*`. |

---

# Required hardware

| Part | Purpose | Notes |
|---|---|---|
| Raspberry Pi 4B (4 GB tested) | Runs everything | Use the official 5 V / 3 A USB-C supply. An under-powered Pi causes camera and I2C errors |
| microSD card, 16 GB or more | OS, logs | A good-quality card. Logs are fsynced once per reading |
| Raspberry Pi Camera module + CSI ribbon cable | Light level | Point it at where the plant sits |
| Adafruit STEMMA Soil Sensor (product 4026) | Soil moisture + temperature | Default backend, I2C |
| JST PH 4-pin to female jumper cable (Adafruit 3955 or similar) | Connects the soil sensor to the Pi header | |
| *(Optional, legacy)* analog soil probe with a digital comparator output (DO pin) | 1-bit wet/dry | Only for `soil_backend=gpio` |

## Wiring

**STEMMA soil sensor (I2C, default):**

| Sensor wire | Pi header pin |
|---|---|
| VIN (red) | Pin 1 (3.3 V). Use 3.3 V, **not** 5 V |
| GND (black) | Pin 6 (GND) |
| SDA (blue) | Pin 3 (GPIO2 / SDA1) |
| SCL (yellow) | Pin 5 (GPIO3 / SCL1) |

It appears at address `0x36` on `/dev/i2c-1`.

**Legacy GPIO comparator sensor (only with `soil_backend=gpio`):**
VCC → 3.3 V (pin 1), GND → GND (pin 9), DO → GPIO17 (pin 11). A raw `1` means DRY. If
your module is the other way round, flip `SOIL_RAW_DRY` in `include/soil.h`.

**Camera:** connect the ribbon cable with the Pi **powered off**.

> ⚠️ **Never plug or unplug the camera's CSI ribbon cable while the Pi is powered.** It
> can permanently damage the camera or the Pi. The soil sensor's JST connector *can*
> be unplugged while running; plantsense marks it `LOST` and recovers when it is
> plugged back in.

---

# Packages a new user needs

On a fresh Raspberry Pi OS (64-bit, Trixie):

```sh
sudo apt update
sudo apt install -y build-essential git rpicam-apps i2c-tools gpiod
```

| Package | Why |
|---|---|
| `build-essential` | `gcc` (13 or newer) and `make` |
| `git` | Clone the repository |
| `rpicam-apps` | Provides `rpicam-still`, which takes the pictures. Usually preinstalled on the Desktop image. On **Lite** images use `rpicam-apps-lite` if `rpicam-apps` pulls in too much |
| `i2c-tools` | `i2cdetect`, to check the soil sensor is wired correctly (setup only) |
| `gpiod` | `gpioget`, only needed for the legacy GPIO soil backend. Must be libgpiod **v2** (`gpioget --version`) |

systemd, `loginctl` and `sudo` are already part of Raspberry Pi OS. plantsense itself
needs no Python, no network services and no other libraries, and it makes no network
calls. The **experiment scripts** in `experiments/` need `python3` (standard library only,
preinstalled on Raspberry Pi OS) and `systemd-run` (part of systemd).

---

# Detailed setup instructions

These steps take a blank SD card to a plant that is being monitored.

### 1. Flash the OS
1. In **Raspberry Pi Imager**, choose *Raspberry Pi 4* → *Raspberry Pi OS (64-bit)*.
2. Under the customisation settings (gear icon), set a username and password, Wi-Fi if
   needed, the **time zone** (day/night mode uses local time), and enable **SSH**.
3. Write the card, insert it, **connect the camera ribbon now** (powered off), then
   power on.

### 2. Update and install packages
```sh
sudo apt update && sudo apt full-upgrade -y
sudo apt install -y build-essential git rpicam-apps i2c-tools gpiod
gcc --version          # must say 13 or newer
```

### 3. Enable I2C and check permissions
```sh
sudo raspi-config      # Interface Options -> I2C -> Yes
sudo usermod -aG video,i2c,gpio "$USER"
sudo reboot
```
After logging back in, `groups` should list `video`, `i2c` and `gpio`. (The default user
on Pi OS usually has them already.)

### 4. Check the hardware before plantsense touches it
```sh
rpicam-hello --list-cameras          # should list one camera
rpicam-still -o ~/test.jpg           # should save a photo
i2cdetect -y 1                       # with the soil sensor wired: "36" in the grid
```
If the camera isn't listed, power off and reseat the ribbon cable (contacts facing the
right way). If `36` doesn't show, recheck the four soil-sensor wires.

### 5. Get and build plantsense
```sh
cd ~
git clone https://github.com/SkylerWolf127/CS370-Term-Project.git
cd CS370-Term-Project
make            # builds build/plantsense
make test       # hardware-free unit tests; every line should say "0 failures"
```
Clone onto a real disk, not tmpfs. `test_dbench` runs `build/dbench`, which refuses
tmpfs (see `experiments/d_storage/README.md`), so `make test` fails in a clone under
a tmpfs `/tmp`. That includes Fedora's default `/tmp`. Your home folder on the Pi is fine.

### 6. Install the background monitor (once)
Run this as your **normal user**, without `sudo` in front:
```sh
deploy/install.sh
```
It asks for your password once. Behind the scenes it:
- installs a *per-user* systemd unit at `~/.config/systemd/user/plantsense.service`;
- turns on **lingering** for your user (`loginctl enable-linger`), so the monitor can
  start at boot after a power cut with nobody logged in;
- removes the system-wide unit an earlier version installed, if there is one.

It does **not** start monitoring. The menu does that.

### 7. First run
```sh
./build/plantsense
```
(It works from any directory: it always switches to the repo folder, where
`plantsense.conf`, `logs/` and `state/` live.)

Opening the menu **starts monitoring in the background**:
```
Monitoring started in the background. It keeps running if this window
closes; choose 0 (or press Ctrl-C here) to stop it.

=== plantsense ===  [MONITORING since 12-02 17:23 | camera OK | soil OK | last update 17:23:54]
  [workers: hub up | camera up | soil up]
1. Set capture interval (seconds)      [60]
2. Set optimal light level (0-100)     [50.0000]
3. Set optimal soil moisture (0-100)   [50.0000]
4. Show most recent log
5. Watch live readings
6. Exit (monitoring keeps running)
7. Calibrate soil sensor
8. Set sunrise and sunset              [off]
9. Set optimal light hours per day     [6.0 h]
0. Exit and stop monitoring
>
```
The `[workers: ...]` line appears only in the default `multi` process model. A worker
that crashed shows as `restarting`, or as e.g. `camera up, 2 restarts (last killed(9))`.

### 8. Calibrate (recommended, once per sensor)
Calibrating reads the sensors directly. With the default `process_model=multi` you can
calibrate while monitoring: the panel waits for the background worker to finish
its reading (it may print "Waiting for the background monitor to finish its
reading...") and the two take turns. With `process_model=inproc`, stop monitoring
first (`0`), then reopen `./build/plantsense` when you're done. Otherwise one reading
may fail.

1. **Soil, dry point:** hold the probe in dry air or bone-dry soil → item **7** → `d`.
2. **Soil, wet point:** put the probe in water or freshly watered soil → item **7** → `w`.
3. **Optimal moisture:** with the soil as moist as the plant likes it → item **3** → `c`
   (or type a percentage).
4. **Optimal light:** with the plant in the light it likes → item **2** → `c` (averages 3
   frames; warns if the image is nearly black or saturated). You can also type a number.
5. **Optional day/night goal:** item **8** for sunrise/sunset (e.g. `07:00`, `17:30`), item
   **9** for the hours of good light the plant needs each day.

Every change is saved to `plantsense.conf` and **applied to the running monitor
immediately**. No restart is needed, and the current log file and averages carry on.

### 9. Day to day
| You want to… | Do this |
|---|---|
| See readings as they happen | Item **5**; Ctrl-C returns to the menu (monitoring continues) |
| Read the whole current log | Item **4** |
| Leave it running and close the menu | Item **6**, Ctrl-D, or just close the terminal/SSH session |
| Stop monitoring | Item **0**, or **Ctrl-C at the menu**. It stays off, even across reboots, until you run `./build/plantsense` again |
| Check on it without the menu | `systemctl --user status plantsense` · `journalctl --user -u plantsense -f` |
| Read old logs | `logs/session_YYYYMMDD_HHMMSS.txt`, one file per monitor start |
| See the processes | `ps -e -o pid,ppid,comm,args \| grep ps-`: `ps-super`, `ps-hub`, `ps-camera`, `ps-soil` |
| See restarts | `cat state/supervisor.txt` (now) · `tail logs/supervisor.log` (history) |

### 10. Update to a newer version
Run these as your normal user, in the repo folder:
```sh
cd ~/CS370-Term-Project
systemctl --user stop plantsense        # or: ./build/plantsense, then item 0
git fetch
git checkout <branch>                   # e.g. m4-sensor-fusion; skip to stay on yours
git pull
make clean && make && make test         # every line should say "0 failures"
deploy/install.sh                       # refreshes the unit file; safe to re-run
systemctl --user daemon-reload
./build/plantsense                      # starts monitoring again
```
Coming from a version before mechanism E, `deploy/install.sh` is **required**: the unit
now uses `KillMode=mixed` (so the supervisor stops its children in order) and does not
restart after exit code 9.
`plantsense.conf`, `logs/` and `state/` carry over. A `state/state.txt` from an older
version loads fine; the drying model just starts learning from zero (`eta=learning` for
the first hour of each light type).

**Going back to an older version:** first delete any `fusion=` and `process_model=`
lines from `plantsense.conf`, because older versions reject unknown keys and would
exit with code 2. Also re-run `deploy/install.sh` from the older checkout so the unit
file matches. The newer `dry_` keys in `state/state.txt` are ignored by older
versions, so no change is needed there. Then `git checkout <older commit>`,
`make clean && make`, and `./build/plantsense`.

### 11. Uninstall
Stop and remove the background service, but keep the program and your data:
```sh
deploy/uninstall.sh                     # stops and removes the user unit
sudo loginctl disable-linger "$USER"    # optional
```
Logs, state and settings are left in place. Without the unit installed,
`./build/plantsense` falls back to monitoring inside its own window (item 5).

Remove everything, including all logs and settings (copy `logs/` somewhere first if you
want to keep them):
```sh
cd ~/CS370-Term-Project && deploy/uninstall.sh
sudo loginctl disable-linger "$USER"    # optional
cd ~ && rm -rf ~/CS370-Term-Project
```

---

# Build instructions

```sh
make            # -> build/plantsense
make test       # builds and runs every tests/test_*.c; hardware-free; not from tmpfs
make experiments  # build/dbench, the mechanism D harness (make test builds it too)
make clean
```

- Requirements: GCC **13 or newer**, GNU make, Linux.
- Flags: `-std=c2x -Wall -Wextra -Wpedantic -Wvla -Werror`. Any warning fails the build.
- No VLAs and no heap allocation; images go into a fixed static buffer.
- Tests use fakes on `PATH` (`tests/fake_bin/`: `rpicam-still`, `gpioget`, `systemctl`),
  a fake clock and fake I2C transport. They never touch real hardware or the real systemd.
- Mechanism E tests: `test_ipc` (datagram format and real sockets), `test_hub` (the hub
  writes byte-identical logs to the in-process loop for the same readings), `test_supervisor`
  (backoff, restarts, stop order, no orphans), `test_process_model` (config key and flag),
  `test_metrics` (CSV rows; `--metrics` leaves the session log byte-identical; runs
  `python3 -I experiments/analyze.py --selftest`, so `make test` needs `python3`).

## Command line
| Command | What it does |
|---|---|
| `build/plantsense` | Menu (the control panel described above) |
| `build/plantsense --monitor` | Headless monitor. This is what the service runs; you don't normally run it yourself. SIGTERM/SIGINT → clean exit 0; SIGHUP → reload `plantsense.conf` |
| `build/plantsense --monitor --process-model=inproc` | The same, as one process (the pre-mechanism-E loop). `multi`, the default, runs a supervisor, a hub and one worker per sensor: see `scripts/mechanism-e.md` |
| `build/plantsense --hub`, `--worker camera\|soil` | Internal: started only by the supervisor (`--incarnation N` required). `--hub` exits 7 if no supervisor holds the lock. Not shown in the usage text |
| `build/plantsense --monitor --metrics` | Either model, plus timing rows (CLOCK_MONOTONIC ns) in `logs/metrics_<YYYYMMDD_HHMMSS>.csv` for the experiments in `experiments/README.md`. Command line only; the session log is unchanged |
| `build/plantsense --monitor --heartbeat-s N` | Either model, with the soak heartbeat every N s instead of 1800 (N >= 1), to rehearse a soak in minutes. Command line only, not in the usage text: see "48-hour soak" below |

## Exit codes (`include/exit_codes.h`)
| Code | Meaning |
|---|---|
| 0 | Normal exit or clean stop |
| 2 | `plantsense.conf` unreadable or malformed (the message names the line) |
| 3 | Reserved (the monitor no longer gives up on camera failures) |
| 4 | I/O error: session log, signal setup, or `state/` |
| 5, 6 | Reserved for soil/I2C errors (these are logged per reading, never fatal) |
| 7 | Unknown command-line arguments, or `--hub` / `--worker` started by hand without a supervisor |
| 8 | Another plantsense monitor is already running |
| 9 | `<repo>/state/hub.sock` is too long for a Unix socket (107 bytes): move the repo to a shorter path |

The service is never restarted after 2, 7, 8 or 9, since a restart cannot fix them. It is
restarted after a crash or any other failure.

---

# Files plantsense uses

All relative to the repo folder.

| Path | Contents |
|---|---|
| `plantsense.conf` | Settings, `key=value`. Written by the menu; missing → defaults |
| `logs/session_*.txt` | One log per monitor start, one line per reading plus events |
| `state/state.txt` | Durable run state (running flag, last reading time, today's light, sensor health) |
| `state/plantsense.lock` | Single-instance lock. Safe to leave alone; the lock is released whenever the process exits |
| `state/hub.sock`, `state/hw.lock` | Mechanism E: the hub's datagram socket, and per-sensor locks so the menu and the monitor never read a sensor at the same time |
| `state/supervisor.txt`, `logs/supervisor.log` | Mechanism E: each child's pid, restarts and last exit; the supervisor's own log (`scripts/mechanism-e.md`) |
| `logs/metrics_*.csv` | Only with `--metrics`: per-reading and per-tick timing rows (`include/metrics.h`) |
| `experiments/results/` | Output of the experiment scripts (not committed) |
| `/tmp/plantsense_XXXXXX` | Camera temp image, deleted after every capture (stale ones are removed at start) |

## `plantsense.conf` keys
| Key | Default | Range / values |
|---|---|---|
| `interval_seconds` | 60 | 5 – 86400 |
| `optimal_light` | 50.0000 | 0 – 100, up to 4 decimals |
| `soil_backend` | `i2c` | `i2c` or `gpio` |
| `soil_dry_raw` / `soil_wet_raw` | 200 / 2000 | 0 – 4095, wet must be greater than dry |
| `soil_optimal` | 50.0000 | 0 – 100 |
| `sunrise` / `sunset` | unset (day/night mode off) | `HH:MM` local, both or neither, sunset later than sunrise |
| `light_hours` | 6.0 | 0.1 – 24.0 |
| `fusion` | `on` | `on` or `off`. File only, no menu item. `off`: log lines exactly as before fusion existed |
| `process_model` | `multi` | `multi` or `inproc`. File only. Applies at the next start, not on reload |

If you edit the file by hand while monitoring, apply it with
`systemctl --user reload plantsense`. A bad file is reported in the log
(`CONFIG reload failed: ...`) and the previous settings are kept.

## Reading the log
```
2026-12-02T16:40:00 level=42.1337 avg=41.9020 NEEDS MORE LIGHT soil=57.1234 raw=1234 temp=21.5 SOIL OK
2026-12-02T16:41:00 ERROR capture failed: rpicam-still exited with status 1 soil=ERROR(no device at 0x36)
2026-12-02T16:42:00 EVENT sensor=soil state=LOST ticks=3 reason=no device at 0x36
2026-12-02T16:46:00 EVENT sensor=soil state=RECOVERED down_for=240s
2026-12-02T16:50:12 RECOVERY previous run ended uncleanly last_tick=2026-12-02T16:41:00 session=session_20261202_160000.txt gap=552s light_today=restored(2.5h)
2026-12-02T17:00:00 CONFIG reloaded interval=60 optimal=50.0000 soil_backend=i2c day=07:00-17:30
2026-12-02T17:31:00 DAY SUMMARY light=4.1h/6.0h NEEDS MORE LIGHT
```
With `fusion=on` (the default) every reading line gets fused fields at the end, and
there are three more kinds of event:
```
2026-12-02T13:02:00 level=60.0000 avg=58.1000 LIGHT OK soil=41.2000 raw=890 temp=22.0 NEEDS WATER now=BRIGHT light_today=2.0h/6.0h plant=STRESSED eta=now dry_bright=1.9000%/h dry_other=0.4000%/h
2026-12-02T13:02:00 EVENT plant=STRESSED was=NEEDS WATER
2026-12-02T13:40:00 EVENT watering detected rise=12.3400
2026-12-02T21:00:00 EVENT drying=FAST rate=5.2000%/h expected=1.9000%/h light=OTHER maybe=drainage,heat,loose-sensor
```

In the default `multi` model the hub can also log:
```
2026-12-05T20:52:24 EVENT worker=soil state=RESTARTED incarnation=2     first reading after a worker restart
2026-12-05T20:53:00 EVENT ipc=MALFORMED count=3                          bad datagrams dropped; at most one line a minute
```

## Mechanism E: one process per sensor (spec 3.2)
Full details: `scripts/mechanism-e.md`.
```
systemd user unit (plantsense.service)     restarts the supervisor
└─ plantsense --monitor                    ps-super   spawns and restarts children only
    ├─ plantsense --hub                    ps-hub     session log, state, fusion, verdicts, reload
    ├─ plantsense --worker camera          ps-camera  rpicam-still -> light level
    └─ plantsense --worker soil            ps-soil    I2C/GPIO read -> raw count + temp
workers --datagrams--> state/hub.sock --> hub
```
- **Why:** a slow or crashing camera can no longer delay or take down the soil reading,
  and the other way round.
- **Restart policy** (`src/supervisor.c`): per child, wait 1, 2, 4, 8, 16, 30, 30... s;
  back to 1 s after a run of 60 s. Never gives up, except on exit codes 2, 7, 8 and 9,
  which a restart can't fix. Each event goes to `logs/supervisor.log` with a
  `mono=` timestamp.
- **Stop order:** workers get SIGTERM, then SIGKILL after 6 s; then the hub, up to 8 s.
- **No orphans:** every child is killed if the supervisor dies (`PR_SET_PDEATHSIG`),
  and systemd then restarts the supervisor.
- **SIGHUP** (`systemctl --user reload plantsense`) is forwarded to all three children.
- **Ticks:** readings from both workers are aligned to the same interval slots. The hub
  writes one log line per slot once both have arrived, or 10 s after the slot if one
  hasn't.
- **Choosing the model:** `process_model=inproc` in `plantsense.conf` (or
  `--process-model=inproc`) runs the original single-process loop. It applies at the
  next start.

## Experiments and `--metrics` (evaluation)
Full details, hypotheses and blank result tables: `experiments/README.md`.

`plantsense --monitor --metrics` writes timing rows to
`logs/metrics_<YYYYMMDD_HHMMSS>.csv`. Every timestamp is CLOCK_MONOTONIC in nanoseconds.
It works in both process models and never changes the session log:
```
read,multi,soil,1,2,26870000000000,26870000021406,26870000042457,1,0     a sensor reading
recv,soil,1,2,26870000042457,26870000074267                              the hub received it
tick,2,26870021556625,2,2,1,1                                            a log line used it
```
The four experiments compare `multi` with `inproc` on the Pi. Each script stops the
service, runs plantsense as a temporary unit (`plantsense-exp`), restores
`plantsense.conf` and restarts the service at the end, even after Ctrl-C:
```sh
NOTE="lamp on, 14:00" N=20 INTERVAL=20 experiments/e1_isolation.sh   # slow camera vs soil timing
NOTE="..." N=10 experiments/e2_recovery.sh                           # kill -9 each process
NOTE="..." MINUTES=10 experiments/e3_overhead.sh                     # CPU, memory, IPC latency
NOTE="..." RUN=60 experiments/e4_crashloop.sh                        # a worker that always crashes
python3 -I experiments/analyze.py --selftest                         # analyzer check
```
Results land in `experiments/results/<exp>/<timestamp>/summary.md`, which is not
committed. E1 delays the camera through `scripts/fault/fake-bin/rpicam-still`: while
`/tmp/plantsense_camera_delay` exists, it sleeps that many seconds before running the
real tool.

## 48-hour soak: heartbeat and `soak/verify_soak.py` (M4)
The headless monitor writes a `HEARTBEAT` line at start, every 30 minutes, and at a clean
stop. Both process models do this, and the supervisor writes its own heartbeat to
`logs/supervisor.log`. The menu never writes heartbeats. Each line records the process's
pid, its monotonic uptime, its memory use (`rss_kb`/`hwm_kb` from `/proc/self/status`) and
running event counts. In multi mode it also shows each worker's pid and memory:
```
2026-12-06T10:00:00 HEARTBEAT seq=3 reason=periodic pid=4242 uptime=5400s starts=2 rss_kb=2480 hwm_kb=2610 camera(pid=4250 rss_kb=3120 age=12s) soil(pid=4251 rss_kb=1480 age=12s) ticks=541 light_err=3 ... events=34 log_write_err=0 rss_read_err=0
```
- Heartbeats are driven by a timer, not by readings, so they keep coming when both sensors
  fail.
- A worker that hasn't reported in 3 minutes prints `pid=NA rss_kb=NA age=NA`.
- The counts are saved as `cnt_*` keys in `state/state.txt`, so totals carry across
  restarts and crashes. A crash loses at most the last tick's events. `starts` is the
  number of process starts.

Rehearse on the Pi, then run the real soak:
```sh
systemctl --user stop plantsense
./build/plantsense --monitor --heartbeat-s 5      # ~1 minute, then Ctrl-C
python3 -I soak/verify_soak.py logs --hours 0.01 --max-gap-s 15
mv logs logs.rehearsal                            # rehearsal heartbeats would show as a huge gap
systemctl --user start plantsense                 # wait 48 h
python3 -I soak/verify_soak.py logs               # --hours 48 --max-gap-s 3600 by default
python3 -I soak/verify_soak.py --selftest         # check the verifier itself
```
The verifier prints PASS or FAIL for four checks:
1. The session heartbeats span at least 48 h.
2. No gap between session heartbeats is longer than an hour. A longer gap is EXPLAINED
   if a `RECOVERY` line falls inside it (the process died and came back); otherwise it
   is UNEXPLAINED, and any UNEXPLAINED gap fails the run.
3. The same checks for the supervisor (SKIP for an in-process soak).
4. Every heartbeat has a numeric `rss_kb`.

It also reports, without pass/fail: RSS per process (first, last, max, and the slope in
kB/hour, computed per pid), the final counter totals, `starts`, and the number of
`RECOVERY` lines. The exit status is 0 if every check passed, 1 if any failed, and 2 for
a usage error. The counters include any rehearsal runs. To start the soak from zero,
delete the `cnt_` lines from `state/state.txt` while the service is stopped.

## Day/night light goal (opt-in)
- Menu 8 sets `sunrise`/`sunset`; a blank line turns the mode off. Menu 9 sets `light_hours`.
- A daytime reading at or above `optimal_light - 5.0000` counts as bright and adds one
  capture interval to today's total. Night readings are logged (`NIGHT`) but kept out of
  the average.
- Verdicts: `LIGHT GOAL MET`; `NEEDS MORE LIGHT` (the goal can no longer be met before
  sunset); `LIGHT OK` (still achievable). One `DAY SUMMARY` line at the first reading
  after sunset.
- Today's total is saved after every reading and restored after a restart, but only if
  the saved date is today and the clock looked sane.

## Sensor fusion (spec 3.1)
Code: `src/fusion.c`, `src/dry_model.c`, `src/explain.c` (pure functions; `monitor.c`
only gathers readings and calls them). Light state for all of it: **BRIGHT** = a reading
at or above `optimal_light - 5.0000` (the same test as the day/night goal); **NIGHT** =
outside sunrise–sunset (only when they are set); otherwise **DIM**.

**`plant=` status:** one decision from both sensors.
| Soil verdict | Light | `plant=` |
|---|---|---|
| NEEDS WATER | BRIGHT, 3 readings in a row | `STRESSED`: transpiring hard with no water in reserve |
| NEEDS WATER | DIM or NIGHT | `NEEDS WATER`: just thirsty |
| TOO WET | light verdict NEEDS MORE LIGHT, 3 in a row | `ROT RISK`: a pot that won't dry out (a heuristic, not a diagnosis) |
| TOO WET | anything else | `TOO WET` |
| SOIL OK | any | `OK` |
| either sensor failed | | `UNKNOWN(light)` / `UNKNOWN(soil)` / `UNKNOWN(both)` |

An `EVENT plant=<new> was=<old>` line is written only when the status changes.

**Drying rate and `eta=`** (I2C sensor only): the drop in moisture is learned separately
for BRIGHT intervals and for OTHER (dim + night) intervals, as `dry_bright=` and
`dry_other=` in percentage points per hour (`NA` until an hour of data). Old data is
halved once a bucket passes 7 days. `eta=` is the time until the soil verdict becomes
NEEDS WATER, stepping through day and night with each rate. Day steps are weighted by how
much of today's daylight was bright. It needs sunrise/sunset (`eta=n/a` without them).
Other values: `learning`, `now`, `none` (not drying), `>7d`. This is a first-order
estimate: real drying slows as the pot dries and depends on temperature.

**Watering:** a rise of 8 points or more between two readings logs `EVENT watering
detected` and skips the next 30 minutes of drainage. It does not reset what was learned.

**`EVENT drying=FAST`:** each clock hour is compared with the long-run rate for the
light it had. It fires when the hour dried at least 2× that rate and at least 2.0 %/h.
Hours with under 80 % usable readings, or with a watering, are skipped.

**Trying it on the Pi:** water the plant and look for one `EVENT watering detected`.
Let the soil dry below the optimum under a bright lamp and look for
`plant=NEEDS WATER`, then `STRESSED` on the third reading. Turn the lamp off and it
should drop back to `NEEDS WATER`. Set sunrise/sunset (menu 8); after an hour each of
bright and dim light, `eta=` should change from `learning` to a time.

---

# Known bugs

- **Clock checks (`EVENT clock=BEHIND` / `STEPPED`): implemented; Pi verification
  pending** (see [Verification status](#verification-status)).
- **Sensor fusion, the drying model and `EVENT drying=FAST`: implemented; Pi
  verification pending** (see [Verification status](#verification-status)). The
  thresholds (8-point watering rise, 2× / 2.0 %/h, 3-reading debounce) are untuned
  guesses until real data exists.
- **The ETA ignores daylight-saving changes**: it steps through local clock minutes as
  if every day were 24 hours long.
- **The `drying=FAST` window is not saved across restarts.** The hour in progress
  during a restart is never judged.
- **Menu item 3 with the GPIO backend** prints "soil moisture is not implemented yet".
  A 1-bit sensor has no percentage to set an optimum for.
- **The GPIO backend needs libgpiod v2** (`gpioget --numeric -c ...`). With libgpiod
  1.x (e.g. Bookworm) every soil reading fails with `gpioget failed`.
- **Calibrating while monitoring with `process_model=inproc`** (items 7, `2 → c`,
  `3 → c`) uses the camera or the sensor at the same moment as the monitor. One of the
  monitor's readings may fail with an error line. It recovers on the next reading, and it
  takes 3 failures in a row to log `LOST`. With `multi` (the default) the panel and the
  workers take turns through `state/hw.lock` instead.
- **Mechanism E cuts error reasons to 63 characters**, so the I2C permission hint
  reads `... (add the user to the` in `multi` mode.
- **`--metrics`, experiments E1-E4 and the mechanism D experiment: implemented; Pi
  verification pending** (see [Verification status](#verification-status)). No results
  exist yet.
- **GPIO backend in `multi` mode:** a missing soil reading logs `soil=ERROR(read failed)`
  instead of the specific reason (the GPIO line format has no room for one). The detail
  goes to the journal.
- **In `multi` mode a settings reload takes effect at the next tick**, not the moment
  you save.
- **Stale camera temp images in `multi` mode** are reported in the journal
  (`journalctl --user -u plantsense`), not as a `CLEANUP` line in the session log.
- **`analyze.py` "readings lost" skips readings that finished after a run's last tick**.
  For `inproc` that leaves out the final tick's two readings.
- **A hung sensor worker is not restarted**: it shows as `LOST` but has not died, and
  only a death makes the supervisor restart a child.
- **The exact soil error text varies with the fault.** An unplugged sensor usually
  logs `no device at 0x36`, but a half-connected one can log `i2c I/O error` or
  `short read`.

# Strange / odd behavior (by design, but surprising)

- **Ctrl-C means different things in different places.** At the menu, or at any menu
  prompt, it **stops monitoring and exits**. Inside item 5 (live view) it only returns
  to the menu. Item 6 or Ctrl-D leaves monitoring running.
- **Closing the terminal does not stop monitoring.** This is deliberate, so a dropped
  SSH connection can't end a 48-hour run. Only item 0 or Ctrl-C at the menu stops it.
- **After a power cut, monitoring comes back by itself at boot**, with nobody logged
  in, if it was running when the power went. If you stopped it with 0 or Ctrl-C, it
  stays off.
- **A new log file starts every time the monitor starts**, including after a crash
  restart or a reboot. Settings changes from the menu do *not* start a new file.
- **The first line after a crash or power cut is a `RECOVERY` line**, which may end in
  `partial_last_line=yes` when the previous file's last line was cut off mid-write. The
  old file is never modified.
- **`ERROR capture failed` lines keep coming while the camera is broken.** The monitor
  never gives up or restarts itself over a sensor fault, since a restart can't reconnect
  a cable. You get one `EVENT ... LOST` line, then normal per-reading error lines, then
  one `RECOVERED` line.
- **After a power cut the monitor may pause up to 120 s at start.** The Pi has no
  battery-backed clock, so after a power cut it boots with a stale time. If the clock is
  behind the last saved reading, plantsense waits for NTP; if the clock is still behind
  after that, it logs `EVENT clock=BEHIND` and resets today's light total.
  `EVENT clock=STEPPED` means the clock jumped between readings (usually NTP correcting it).
- **Timestamps are local time and trust the Pi's clock.** Set the time zone in Imager or
  `raspi-config`.
- **The camera exposure is locked** (fixed shutter, gain and white balance). This is
  intentional, so pictures don't auto-brighten. In very bright light the image can
  saturate near 100. Lower `CAM_SHUTTER_US` in `include/camera.h` if the baseline
  capture warns about it.
- **Touching the soil probe can look like watering.** Pulling it out and pushing it back
  in, or bumping it, can raise the reading 8+ points in one interval. That logs `EVENT
  watering detected` and pauses learning for 30 minutes.
- **The GPIO soil backend gets `plant=` but `eta=n/a`.** A 1-bit sensor has no moisture
  number to learn a drying rate from.
- **The soil temperature is informational only** (about ±2 °C); it measures the sensor's
  chip, not the soil.
- **Overnight light windows (sunset before sunrise) aren't supported**, and "too much
  light" is not judged in day/night mode.
- **There are four processes, not one** (default `multi`): `ps-super`, `ps-hub`,
  `ps-camera`, `ps-soil`. `pgrep -af plantsense` lists all four by their command line.
  Killing one worker is fine: it is back within about a second.
- **In `multi` mode the first reading comes up to one interval after start**, because
  the workers wait for the next slot boundary. `inproc` reads immediately.
- **Error reasons are cut to 63 characters in `multi` mode** (see Known bugs).
- **"plantsense is already running"** means another monitor holds the lock. Usually
  that's an old system-wide service from an earlier version; `deploy/install.sh` removes
  it. To find it: `pgrep -af plantsense` and `systemctl status plantsense`.

---

# More documentation
- `scripts/fault/README.md`: step-by-step fault tests (camera fault, sensor unplug,
  `kill -9`, crash reboot, power pull) with the expected log lines.
- `scripts/mechanism-e.md`: the process tree, supervisor log format, and an 8-step
  verification procedure for the Pi.
- `experiments/README.md`: the four experiments (hypothesis, falsification, controls,
  N, blank result tables).
- `experiments/d_storage/README.md`: mechanism D, the storage cost benchmark (D1) and
  the power-cut trials (D2).
- `include/metrics.h`: the `--metrics` CSV row formats.
- `deploy/plantsense.service.in`: the service settings, each with a one-line reason.
- `include/exit_codes.h`, `include/*.h`: interfaces and design notes.
