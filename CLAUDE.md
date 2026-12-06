# CLAUDE.md

This file provides guidance to Claude Code when working with code in this repository

## What this project is
This is a term project for an Operating Systems class. We'll have a few different milestones
- M1 - Github setup and project setup
- M2 - The Design Document
- M3 - Checkpoint Demo
- M4 - The 48 hour soak
- M5 - The Evaluation
- M6 - The demo

## Target Hardware
- Raspberry Pi Model 4B 4GB
- Raspberry Pi Camera
- Soil moisture sensor

## Hard Constraints
- The product must make NO network calls to other LLMs, AIs, and their respective APIs. Network access is explicitly allowed for whitelisted devices for a reach goal. 
- Every daemon must be supervisable: clean exit codes, no orphaned processes.
- Every memory allocation is checked and any errors are immediately reported and logged. 
- NEVER Weaken, skip, or delete a test to make that milestone or test suite pass. 

## Style
- C23, no VLAs. 
- Smallest diff that passes
- Commit only from a green state; message format `"M<n>: <what>"`.

## Working preferences 
- Don't pad responses with fluff, but don't compress file paths/steps down
  to the point where I get lost.
- Humor is appreciated.
- Analogy is helpful for explaining complex topics.

## Ownership map
"The loop" is `monitor_run` (`src/monitor.c`). It runs in the hub (`multi`), in
`--monitor --process-model=inproc`, or in the panel itself when no unit is installed.

### A. Runtime ownership (one writer per resource)
| Resource | Owner (single writer) | Others |
|---|---|---|
| `logs/session_*.txt` | the loop: hub in `multi`, the inproc process, or the panel fallback | panel reads (items 4, 5) |
| `state/state.txt` | the loop (`state_save`, atomic) | panel reads |
| `logs/supervisor.log`, `state/supervisor.txt` | supervisor | panel reads `supervisor.txt` |
| `logs/metrics_*.csv` (`--metrics`) | **shared append**: supervisor creates; hub, workers or inproc append whole rows (`O_APPEND`) | `experiments/analyze.py` reads |
| `plantsense.conf` | panel (`config_save`, atomic) | hub, workers, inproc read; reload on SIGHUP. `experiments/common.sh` rewrites and restores it with the service stopped |
| `state/plantsense.lock` (flock) | supervisor (`multi`); the loop (inproc or panel fallback) | panel and `--hub` only probe it |
| `state/hw.lock` (one byte lock per device) | workers and panel calibration, short holds | hub, supervisor and inproc loop never take it |
| camera (`rpicam-still`) | camera worker; inproc loop | panel baseline capture, under `hw.lock` |
| I2C bus / soil sensor | soil worker; inproc loop | panel calibration, under `hw.lock` |
| `state/hub.sock` | hub binds and unlinks | workers send |
| `/tmp/plantsense_XXXXXX` | each capture creates and deletes its own; stale cleanup: camera worker (under `hw.lock`) or inproc loop at start | panel baseline capture |
| systemd user unit | `deploy/install.sh` installs, `deploy/uninstall.sh` removes | panel (`src/service.c`) enables, disables, reloads; experiment scripts stop/start it |

### B. Code ownership
| Path | Component | Runs in | Mech. | Tests |
|---|---|---|---|---|
| `src/main.c`, `src/sig.c` | CLI dispatch, signal flags | every process | none | indirect |
| `src/menu.c`, `src/service.c` | panel, unit control | panel | none | `test_service` |
| `src/supervisor.c` | restart policy | ps-super | E | `test_supervisor`, `test_heartbeat` |
| `src/hub.c` | hub around the loop | ps-hub | E | `test_hub`, `test_metrics`, `test_heartbeat` |
| `src/worker.c` | sensor workers | ps-camera, ps-soil | E | `test_ipc`, `test_hub`, `test_metrics` |
| `src/ipc.c`, `src/hwlock.c` | datagrams, device locks | hub, workers (+ panel: hwlock) | E | `test_ipc` |
| `src/metrics.c` | `--metrics` rows | every monitor process | E | `test_metrics` |
| `src/monitor.c` | the loop, RECOVERY, heartbeats | hub, inproc, panel fallback | none | `test_monitor`, `test_fusion`, `test_dry_model`, `test_explain`, `test_hub`, `test_heartbeat` |
| `src/log.c` | session log, fsync per line | the loop | D | `test_config_log`, `test_monitor`, `test_dbench` |
| `src/state.c`, `src/durable.c` | state file, atomic replace, instance lock | the loop; supervisor; panel (conf) | D | `test_fault`, `test_monitor`, `test_dbench`, `test_dbench_power` |
| `src/camera.c`, `src/proc.c` | capture, child spawn/reap | camera worker, inproc, panel | none | `test_camera`, `test_fault` |
| `src/soil.c`, `src/soil_i2c.c` | GPIO / STEMMA drivers | soil worker, inproc, panel | none | `test_soil`, `test_soil_i2c`, `test_soil_config_log` |
| `src/clockcheck.c`, `src/heartbeat.c` | clock sanity; heartbeat format + RSS read | the loop (heartbeat also supervisor, workers) | none | `test_fault`; `test_heartbeat` |
| `src/config.c` | parsers pure; load/save do file I/O | every process | none | `test_config_log`, `test_soil_config_log`, `test_process_model` |
| **pure:** `src/light.c`, `src/fusion.c`, `src/dry_model.c`, `src/explain.c`, `src/daylight.c`, `src/health.c` | light math, fusion, dry model, drying=FAST, day/night, LOST/RECOVERED | the loop (light: also camera worker, panel) | none | `test_light`, `test_fusion`, `test_dry_model`, `test_explain`, `test_daylight`, `test_fault` |
| `experiments/d_storage/` | dbench harness | `build/dbench` | D | `test_dbench`, `test_dbench_power` |
| `experiments/*.sh`, `analyze.py`, `crashloop.c` | E1-E4 | scripts on the Pi | E | `test_metrics` (analyze selftest) |
| `soak/verify_soak.py`, `deploy/` | soak check; installer and unit | scripts | none | `--selftest`; none |

### C. Rules
- One writer per resource, as in table A. The one shared file is `logs/metrics_*.csv`
  (whole rows with `O_APPEND`).
- If a change needs a second writer for any resource, STOP and ask before writing code.
- Pure modules stay pure: no I/O, no clock reads. The caller passes the time in. In
  `src/config.c` only the `config_parse_*` functions are pure.
- Any commit that moves ownership updates this map in the same commit.
- The test rules stand: never weaken, skip or delete a test, and tests from earlier
  phases are frozen (extend them by opt-in layering).
