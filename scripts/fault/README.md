# plantsense fault-injection procedures (M4)

Run these on the Pi after `deploy/install.sh` (as your normal user), with
monitoring started by opening `./build/plantsense`. Leave it running with
menu item 6, or keep the menu open on item 5 ("Watch live readings") to see
each step happen. All paths are relative to the repo root.
Timestamps below are examples. `<ts>` means the ISO time of that tick.

> **Never unplug the camera's CSI ribbon cable while the Pi is powered.**
> Hot-plugging CSI can permanently damage the camera or the Pi. To simulate
> a camera fault, use the PATH wrapper in procedure 1, never the cable.

Handy commands for every procedure:

```sh
journalctl --user -u plantsense -f          # terminal output + systemd events
tail -f "$(ls -1 logs/session_*.txt | tail -1)"   # the newest session log
cat state/state.txt                         # durable run state
systemctl --user show plantsense -p MainPID -p NRestarts -p ExecMainStatus
```

`SENSOR_LOST_AFTER` is 3, so a sensor goes LOST on its 3rd failed tick in a
row. With the default 60 s interval that is about 2-3 minutes.

---

## 0. One-time: route rpicam-still through the fault wrapper

```sh
systemctl --user edit plantsense
```

Put this between the comment markers, using your real repo path:

```ini
[Service]
Environment=PATH=/home/<user>/CS370-Term-Project/scripts/fault/fake-bin:/usr/local/bin:/usr/bin:/bin
```

Then run `systemctl --user restart plantsense`. While
`/tmp/plantsense_fault_camera` does not exist, the wrapper just runs the
real `/usr/bin/rpicam-still`, so normal readings continue. To remove it
afterwards, run `systemctl --user revert plantsense`, then
`systemctl --user restart plantsense`.

---

## 1. Simulated camera fault

```sh
touch /tmp/plantsense_fault_camera     # start the fault
# wait for at least 4 ticks
rm /tmp/plantsense_fault_camera        # end the fault
```

Expected in the session log:

```
<ts> ERROR capture failed: rpicam-still exited with status 1 soil=...    (ticks 1-3)
<ts> EVENT sensor=camera state=LOST ticks=3 reason=rpicam-still exited with status 1
<ts> ERROR capture failed: rpicam-still exited with status 1 soil=...    (every tick, no more EVENT lines)
<ts> level=...                                                           (first good tick)
<ts> EVENT sensor=camera state=RECOVERED down_for=<seconds>s
```

Soil readings continue normally throughout. The service never restarts:
`NRestarts` stays the same.

## 2. Soil sensor unplug

Pull the **whole JST connector** at the sensor end, not a single wire. A
single loose wire (SDA without SCL, or no ground) can hang or corrupt the
I2C bus, which is a different and messier fault.

```sh
# unplug the JST connector, wait for at least 4 ticks, plug it back in
```

Expected:

```
<ts> level=... soil=ERROR(no device at 0x36)                    (ticks 1-3)
<ts> EVENT sensor=soil state=LOST ticks=3 reason=no device at 0x36
<ts> level=... soil=ERROR(no device at 0x36)                    (every tick)
<ts> level=... soil=57.1234 raw=1234 temp=21.5 SOIL OK          (after replugging)
<ts> EVENT sensor=soil state=RECOVERED down_for=<seconds>s
```

The exact error text depends on what the bus reports. `no device at 0x36`
(NACK) is the likely one, but `i2c I/O error` or `short read` are possible.
Each failed read closes `/dev/i2c-1`, and the next tick reopens it and
re-checks the seesaw hardware ID. Retries happen once per tick, never in a
busy loop.

## 3. Both at once

Do steps 1 and 2 together. You should see two separate LOST events and,
later, two separate RECOVERED events. The loop keeps writing one line per
tick the whole time (`ERROR capture failed: ... soil=ERROR(...)`) and
never exits.

## 4. kill -9 via systemctl

```sh
systemctl --user kill -s SIGKILL plantsense
sleep 7
systemctl --user show plantsense -p NRestarts     # went up by 1
```

Expected:

- systemd restarts it after `RestartSec=5`. `state/state.txt` still had
  `running=1`, so the new session log's first line is:
  ```
  <ts> RECOVERY previous run ended uncleanly last_tick=<ts> session=session_<...>.txt gap=<n>s light_today=<restored(..h)|reset(...)>
  ```
- If the kill landed mid-capture, there is also a line
  `<ts> CLEANUP removed 1 stale temp image(s) from /tmp`.
- `pgrep rpicam-still` shows nothing left over from the killed run:
  PDEATHSIG plus the unit's final cgroup SIGKILL clean it up. With
  `process_model=multi` (the default) the kill hits the supervisor and
  PDEATHSIG takes the hub and both workers with it; the CLEANUP note then
  appears in the journal (from ps-camera), not in the session log. See
  `scripts/mechanism-e.md` for killing single children.

Compare with a clean stop: open `./build/plantsense` and choose 0 (or
press Ctrl-C at the menu). That exits 0, is not restarted, leaves
`running=0` in `state/state.txt`, and disables the unit so it stays off
after a reboot. The next time you open `./build/plantsense`, monitoring
starts again with no RECOVERY line.

## 5. sysrq-trigger reboot (crash without a clean shutdown)

This reboots immediately: no unmount and no sync. Close everything else first.

```sh
echo 1 | sudo tee /proc/sys/kernel/sysrq
echo b | sudo tee /proc/sysrq-trigger
```

After it boots, the monitor starts by itself (no login needed: install.sh
turned on lingering). Opening `./build/plantsense` reattaches to it. Expect:

- A RECOVERY line as the first line of the new session.
- If the last write was cut off: `partial_last_line=yes` on that line.
  The old session file is never modified.
- Possibly `EVENT clock=BEHIND delta=<s>` if NTP had not synced within
  120 s of start. In that case light_today is `reset(clock behind)`.
- Possibly one `EVENT clock=STEPPED delta=<s>` when NTP later corrects
  the clock mid-run.
- `plantsense.conf` and `state/state.txt` are either the old or the new
  complete version, never half-written (temp file + fsync + rename +
  directory fsync).

## 6. Real power pull

Pull the USB-C power cable while it is monitoring. Wait 10 s, then plug
it back in. Expect the same as procedure 5. Session log lines are fsynced
one at a time, so at most the line in flight is lost or partial.

---

### What a clean stop vs. a crash looks like

| Event                     | Exit          | Restarted? | `running=` after |
|---------------------------|---------------|------------|------------------|
| menu 0 or Ctrl-C at menu  | 0 (SIGTERM)   | no; off at boot too | 0       |
| menu 6, Ctrl-D, tab closed | monitor keeps running | n/a | 1 (unchanged) |
| SIGKILL / crash           | signal        | yes, 5 s   | 1 (RECOVERY next)|
| bad `plantsense.conf`     | 2             | no         | unchanged        |
| bad arguments             | 7             | no         | unchanged        |
| already running           | 8             | no         | unchanged        |
