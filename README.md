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
you control it from a text menu.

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

systemd, `loginctl` and `sudo` are already part of Raspberry Pi OS. No Python, no
network services and no other libraries are needed; plantsense makes no network calls.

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
git clone https://github.com/SkylerWolf127/CS370-Term-Project/tree/main CS370-Term-Project
cd CS370-Term-Project
make            # builds build/plantsense
make test       # hardware-free unit tests; every line should say "0 failures"
```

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

### 8. Calibrate (recommended, once per sensor)
Calibrating reads the sensors directly while the monitor is also using them. To avoid
one failed reading, stop monitoring first (`0`), then reopen `./build/plantsense`
(which restarts monitoring) when you're done.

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

### 10. Uninstall
```sh
deploy/uninstall.sh                     # stops and removes the user unit
sudo loginctl disable-linger "$USER"    # optional
```
Logs, state and settings are left in place. Without the unit installed,
`./build/plantsense` falls back to monitoring inside its own window (item 5).

---

# Build instructions

```sh
make            # -> build/plantsense
make test       # builds and runs every tests/test_*.c; hardware-free
make clean
```

- Requirements: GCC **13 or newer**, GNU make, Linux.
- Flags: `-std=c2x -Wall -Wextra -Wpedantic -Wvla -Werror`. Any warning fails the build.
- No VLAs and no heap allocation; images go into a fixed static buffer.
- Tests use fakes on `PATH` (`tests/fake_bin/`: `rpicam-still`, `gpioget`, `systemctl`),
  a fake clock and fake I2C transport. They never touch real hardware or the real systemd.

## Command line
| Command | What it does |
|---|---|
| `build/plantsense` | Menu (the control panel described above) |
| `build/plantsense --monitor` | Headless monitor. This is what the service runs; you don't normally run it yourself. SIGTERM/SIGINT → clean exit 0; SIGHUP → reload `plantsense.conf` |

## Exit codes (`include/exit_codes.h`)
| Code | Meaning |
|---|---|
| 0 | Normal exit or clean stop |
| 2 | `plantsense.conf` unreadable or malformed (the message names the line) |
| 3 | Reserved (the monitor no longer gives up on camera failures) |
| 4 | I/O error: session log, signal setup, or `state/` |
| 5, 6 | Reserved for soil/I2C errors (these are logged per reading, never fatal) |
| 7 | Unknown command-line arguments |
| 8 | Another plantsense monitor is already running |

The service is never restarted after 2, 7 or 8, since a restart cannot fix them. It is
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

---

# Known bugs

- **Tested on real hardware: all M4 recovery features.** This covers the background
  service, boot-time resume after a power cut, sensor LOST/RECOVERED with real unplugs,
  `fsync` durability and the clock checks. So far they have only been verified with unit
  tests and fake hardware on a desktop. The real procedures are in
  `scripts/fault/README.md`.
- **Menu item 3 with the GPIO backend** prints "soil moisture is not implemented yet".
  A 1-bit sensor has no percentage to set an optimum for.
- **The GPIO backend needs libgpiod v2** (`gpioget --numeric -c ...`). With libgpiod
  1.x (e.g. Bookworm) every soil reading fails with `gpioget failed`.
- **Calibrating while monitoring** (items 7, `2 → c`, `3 → c`) uses the camera or the
  sensor at the same moment as the monitor. One of the monitor's readings may fail with an
  error line. It recovers on the next reading, and it takes 3 failures in a row to log
  `LOST`.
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
- **The soil temperature is informational only** (about ±2 °C); it measures the sensor's
  chip, not the soil.
- **Overnight light windows (sunset before sunrise) aren't supported**, and "too much
  light" is not judged in day/night mode.
- **"plantsense is already running"** means another monitor holds the lock. Usually
  that's an old system-wide service from an earlier version; `deploy/install.sh` removes
  it. To find it: `pgrep -a plantsense` and `systemctl status plantsense`.

---

# More documentation
- `scripts/fault/README.md`: step-by-step fault tests (camera fault, sensor unplug,
  `kill -9`, crash reboot, power pull) with the expected log lines.
- `deploy/plantsense.service.in`: the service settings, each with a one-line reason.
- `include/exit_codes.h`, `include/*.h`: interfaces and design notes.
