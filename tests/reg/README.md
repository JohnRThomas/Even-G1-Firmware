# Regression scenarios (`tests/reg`)

Each scenario runs the whole firmware image on both lenses in the Renode simulator
(`tools/simulator`), follows a fixed timeline (gestures, touches, phone packets, sensor
values) and then checks the captured log, phone packets and display frames. The vendor
v1.66 image is the oracle: every scenario's reference data in `ref/<scenario>/` is recorded
from it, and our build has to match it apart from what legitimately differs. The test plan
is `tests/PLAN.md` (sections 2.3, 3 and 7).

Python 3 standard library only. Needs Renode 1.16+ and the simulator's models.

## Running

```
cd even_g1_fw
python3 tests/reg/run.py                          # all scenarios, our build, default Renode
python3 tests/reg/run.py -k boot -j 1 --keep      # one scenario, keep its scratch directory
python3 tests/reg/run.py -k hw_init --repeat 3    # is it stable? (seeds 1, 2, 3)
python3 tests/reg/run.py --list                   # what is there
python3 tests/reg/run.py --record-ref --firmware ../reference_material/firmware/even_g1_1.66.zip
```

| Option | |
|---|---|
| `-k PATTERN` | only scenarios whose name contains `PATTERN` or matches it as a glob; comma-separated or repeated |
| `-j N` | simulators at once (default 2). Each takes about one core; keep it at 4 or less while others build |
| `--firmware ZIP` | firmware update zip. Default: `dfu_application_<MAJOR>.<MINOR>.<PATCH>.zip` from `VERSION` in the repository root, then `build/zephyr/dfu_application.zip` |
| `--renode PATH` | Renode. Default: `tools/simulator/.renode/renode` (made by `tools/simulator/setup.sh`), then `$RENODE`, then `PATH` |
| `--record-ref` | write `ref/<scenario>/` from this run; refuses to replace an existing reference |
| `--update-ref` | the same, replacing existing references, and prints what changed |
| `--keep` | keep every scratch directory (by default only failed runs keep theirs) |
| `--repeat N` | run every selected scenario N times, iteration i under random seed i, and print `passed/total` per scenario (see "Random seed") |
| `--junit OUT.xml` | also write a JUnit report |
| `-v` | also print the notes of passed runs (for example markers found split by other output) |

Exit status 1 if any run failed. `G1REG_SIMULATOR=DIR` makes the harness copy another
simulator folder than `tools/simulator` (to try simulator changes before installing them).
`G1REG_TIMEOUT_SCALE=N` multiplies each run's wall-clock limit (on a host loaded by other
simulators the emulation ran 25x slower than real time; 20 was enough there).

### Random seed

`g1sim.py` fixes Renode's random seed, so one image, seed and timeline give the same run
every time, whatever the host load. The seed decides the radio schedule. Under some schedules the ESB link between the lenses
stalls once the phone connects (`sync to slave failed` from then on, no dashboard), with the
vendor image too: the master's ESB timeslot then always opens before the slave's, and the
firmware's ESB settings do not retransmit within a timeslot. `link.check_esb` reports this.
Which seeds stall depends on the image and on the timeline: adding or moving any timeline
action, queries included, changes the random numbers after it, and every change to our
firmware shifts its timing. Over seeds 1 to 16 with the same timeline the vendor
image stalled once (seed 6) and our build once (seed 1): the same mechanism at the same
rate, and the ESB and timeslot set-up of the two images is identical at run time. Before the
phone connects both images also lose the link for a second or so at a time and recover
(advertising has a random delay, connection events do not).

A stall can also begin, and end, in the middle of a connection, and it shows in the log only
when the master's wait for the slave runs out, up to 5.9 s after it began. A scenario
therefore runs about 4 s longer than its last check that needs the link (`esb_sync` does).
While the link is down and the dashboard is shown, the master's 1 s monitor loop starves:
it waits in `sync_to_slave` for the `esb_sending` flag without a timeout
(`threads.c:792`), the higher-priority display thread sets the flag again before it can
run, the PMIC watchdog is not fed, and the master is power-cycled about 30 s later. The
vendor image does exactly the same (reset at 50.3 s against 56.3 s in the stalled runs).

So a scenario never sets a seed. The runner does:

- A run whose `link.check_esb` failed is run again under the next seed (1, then 2, then 3).
  The result line names the seed (`seed 2 (ESB link stalled under seed 1)`), and the summary
  lists the scenarios this happened to. A scenario that stalls under all three fails: that
  is no longer bad luck.
- `--repeat N` runs iteration i under seed i alone, so the repeats are N different radio
  schedules: the stability check of a scenario. A stall counts as a failure there and the
  summary counts the stalls.
- `G1REG_SEED=N` runs under seed N alone (with `--repeat`, seeds N, N+1, ...).

The cause is written up in `ai_helpers/esb_stall/FINDINGS.md` (workspace root) and in the
simulator README ("Random Numbers").

Each run gets a scratch directory under `$TMPDIR` (`g1reg-<scenario>-XXXX/`) with its own copy
of the simulator, so every run starts from factory-fresh seeded flash (g1sim keeps the flash
in `data/g1_extstore_*.bin` next to itself and locks it) and runs can go in parallel:

```
sim/            copy of tools/simulator without .renode/ and the flash files (removed after the run unless --keep)
log.txt         Renode's output: UART of both cores of both lenses, phone packets, model lines
frames/         master.frames, slave.frames (every frame, see tools/simulator/README.md)
command.txt     the g1sim command line, to rerun the run by hand
timeline.txt    the scenario's timeline
failures/       PNGs written by failed frame checks
```

A passed run's directory is removed unless `--keep`; a failed run keeps it (without `sim/`)
and prints its path. A run is killed (its own process group only) after
`120 s + 6 x emulated seconds` (x 1.5 with the phone); a 30 s scenario takes about 45 s.

Output: one line per run, then its failures, each with its lens and time window:

```
FAIL  boot                       46.3 s   scratch: /tmp/g1reg-boot-k2j3h1
      [master, 8.00..18.00 s] no frame with lit_between(1, 307200) between 8.00 and 18.00 s
          21011 frame lines, 1 distinct contents in the window
          on the panel at the end of the window: frame #3 at 0.360 s (0 lit pixels)
          written to /tmp/g1reg-boot-k2j3h1/failures/master_frame3_0.360s.png
```

## Writing a scenario

A scenario is a `Scenario` object in `scenarios/test_<area>.py` (module-level instances and
the entries of a module-level `SCENARIOS` list are found). It has a `name` (unique; also the
reference directory), `seconds` (emulated length), `build(tl)` that schedules what happens,
and `check(run)` that asserts over the result. Scenarios never sleep or poll: the simulator
has no feedback loop, the timeline is fixed before the run and the checks read what came out.

```python
from g1reg import Scenario, imu, touch, lit_between

class DashboardTap(Scenario):
    name = "dashboard_tap_example"
    seconds = 25

    def build(self, tl):
        tl.at(8, "both", imu.gesture("don"))       # the firmware ignores touch until worn
        tl.at(16, "master", touch.tap())

    def check(self, run):
        c = run.check
        c.no_fatal()
        c.log_has("IMU:wakeup:dashboard", "master", after=8, before=18)
        dash = c.frame_appears("master", lit_between(2000, 4000), after=8, before=16)
        if dash:
            c.ref_frame("dashboard_master", run.frames["master"].last_before(15.9))
        c.log_has("single click", "master", after=16, before=20)
        c.ref_close("lit_after_tap", run.frames["master"].last_before(24).lit, rel=0.05)

dashboard_tap_example = DashboardTap()
```

Lenses are `"master"` and `"slave"` everywhere (machines `g1` and `g1_slave`), never left/right.

### Timeline (`g1reg/timeline.py`)

`tl.at(t, lens, action)` runs an action at emulated time `t` (0 <= t < seconds) on `"master"`,
`"slave"` or `"both"` (master first); `tl.execute(lens, action)` runs it before the firmware
starts. Actions:

| Action | Monitor command |
|---|---|
| `imu.gesture("don" / "head_up" / "head_down")`, `imu.stop()`, `imu.set(ax, ay, az)` | `sysbus.twim2.lsm6dso PlayGesture`, `StopGesture`, `AccelerationX/Y/Z` |
| `touch.tap(ms=None)`, `touch.press()`, `touch.release()` | `sysbus.twim2.touch Tap / Press / Release` |
| `pmic.set(prop, value)` | `sysbus.twim1.npm1300 <prop> <value>` (BatteryVoltageMilliVolts, VbusConnected, FaultNak, ...) |
| `light.lux(v)` | `sysbus.twim1.opt3001 Lux v` |
| `nfc.field(on)`, `nfc.enable_mailbox()`, `nfc.mailbox(hex)` | `sysbus.twim1.st25dv RfField`, `RfEnableMailbox` (the case does it first; without it `mailbox` is ignored), `RfPutMailboxMessage` |
| `pdm.sine(amplitude, hz)`, `pdm.silence()` | `sysbus.pdm0 ConfigureSine / ConfigureSilence` |
| `display.journal(name="journal")`, `display.frame_counter(name)`, `display.fault_wrong_id(on)` | `spim_a.jbd GetJournal / FrameCounter / FaultWrongId` |
| `phone.enable()`, `phone.disable()`, `phone.send(pkt)`, `phone.monitor(cmd)`, `phone.query(prop, name)` | `sysbus.vcentral Enabled / SendPacket / <cmd> / <prop>` |
| `monitor(cmd)` | any monitor command on the lens's machine |
| `query(cmd, name)` | any command whose printed output is wanted |
| `emulation(cmd)` | a global `emulation ...` command (no lens) |

Faults (`scenarios/test_hw_fault.py`): `pmic.set("FaultNak", True)` and `display.fault_wrong_id()`
have helpers; the others are `monitor("<peripheral> FaultNak true")` / `FaultWrongId` on
`sysbus.twim1.opt3001`, `sysbus.twim2.lsm6dso`, `sysbus.twim2.touch` (NAK only) and
`sysbus.twim1.st25dv`. Given with `tl.execute` the driver meets the fault at init. A fault
survives a reboot of the lens, except the panel's `FaultWrongId` (the display model's reset
clears it).

Queries: the output of a query action comes back as `run.query(name, lens)` (text) or
`run.value(name, lens)` / `run.check.value(name, lens)` (parsed: `True`/`False`, ints from
`0x...`, else text). A name can be used once per lens.

The phone (plan 2.3): never from boot (the master reboots at about 8 s with a phone from boot).
`phone.enable()` at 12 s switches it on and makes the run use the phone's time quantum
(`emulation SetGlobalQuantum "0.00005"` before start, about a third slower). Packets given
with `phone.send()` at or after the enable are queued by the phone model and sent once the link
is paired, so the whole bring-up can be queued at the enable time. `phone.send` before
`phone.enable` makes the monitor command fail ("the phone is switched off") and the run stops.

### What `check(run)` gets (`g1reg/sim.py` `Run`)

| | |
|---|---|
| `run.log` | `log.Log`: `uart` lines (`lens`, `core` "app"/"net", `t`, `text`), `packets`, `model` lines, `queries`; `find(pattern, lens, core="app", after, before, loose=False)`, `findall`, `lines_of`, `boots(lens)`, `fatal()`, `model_lines(pattern, lens, peripheral)`, `packets_of(lens, dir, after, before)`, `phone_lines(pattern, lens, after, before)` (the phone's status lines with their emulated time, see "The phone") |
| `run.packets` | the virtual phone's packets: `t`, `lens`, `dir` ("tx" phone to lens, "rx" lens to phone), `data` (bytes), `hex` |
| `run.frames[lens]` | `frames.FrameStream` of each lens |
| `run.ref` | the scenario's reference store (use it through the `ref_*` checks) |
| `run.check` | the assertion helpers below |
| `run.query(name, lens)`, `run.value(name, lens)` | query output |
| `run.seconds`, `run.workdir` | |

Patterns are a `str` (substring) or a compiled `re` pattern.

### Frames (`g1reg/frames.py`)

A stream is the list of frames of one lens; there is a frame per pixel-window write (mostly
one per row), `same` lines reuse the previous content. Frame times advance once per emulation
time quantum (100 us), so the rows of one screen often share a time stamp. A `Frame` has `t`, `n`, `window`,
`sha1`, `pixels` (640x480, one byte 0..15 per pixel), `lit`, `region(x, y, w, h)`.

- `first(pred, after=None, before=None)`, `last(pred, ...)`: the first/last frame satisfying `pred` in the window, or None
- `holds(pred, t1, t2)`: `(True, None)` if pred holds for what is on the panel at `t1` and every frame up to `t2`, else `(False, frame)`
- `last_before(t)` (= `at(t)`): what is on the panel at `t`; `nearest(t)`; `between(after, before)`; `changes(after, before)`: frames with new content
- `settled(after, before, hold=0.5, pred=None)`: the first new content in the window that then stays `hold` s (a screen drawn row by row or faded in is skipped until complete)
- `dominant(after, before)`: `(frame, seconds)`, the content on the panel longest in the window; robust against the dashboard's redraw about once a second, which briefly shows half-drawn rows
- predicates: `lit_between(lo, hi)`, `region_blank(x, y, w, h)`, `region_nonblank(x, y, w, h)`, `matches_ref(name, max_diff_pixels=0)`, `region_matches_ref(name, (x, y, w, h))`; combine with `&`, `|`, `~`

A frame is mid-draw while a screen is being written row by row; look for the state a little
after it appears (`last_before(t)`) or use `holds` over a window, not a single frame.

### Checks (`g1reg/check.py`, `run.check`)

They collect failures instead of raising, each with lens, window and the line, packet or frame
involved, and return what they found so later checks can use it.

| | |
|---|---|
| `log_has(pattern, lens, core="app", after=None, before=None, loose=True)` | the first matching UART line, or a failure listing similar lines |
| `log_lacks(pattern, lens=None, core=None, after, before)` | no line matches (all lenses / cores when None) |
| `log_order([p1, p2, ...], lens, core, after, before)` | each appears after the previous one |
| `no_fatal(lens=None, after, before)` | no assert, fatal error, `watch dog reset` or `bt hci cmd send sync failed` (`log.FATAL_PATTERNS`) |
| `boots(lens, count=1)` | number of boots (boot banners) of a lens |
| `value(name, lens)` | parsed query output; fails if the query did not run |
| `frame_appears(lens, pred, after, before)` | first frame satisfying pred, else a failure with the frame on the panel written as PNG |
| `frame_holds(lens, pred, t1, t2)` | pred holds over the window, else a failure with the offending frame as PNG |
| `frame_settles(lens, pred=None, after, before, hold=0.5)` | the first new content (satisfying pred) that stays `hold` s (`settled`), else a failure like `frame_appears` |
| `phone_has(pattern, lens, after, before)`, `phone_lacks(pattern, lens=None, after, before)` | a status line of the virtual phone ("pairing: complete", "disconnected: ...") is there / is not |
| `packet(lens, dir, prefix, after, before)` | the first phone packet ("tx" to the lens, "rx" from it) starting with prefix (bytes or hex), else a failure listing the packets in the window |
| `true(cond, msg, lens)`, `equal(actual, expected, msg)`, `fail(msg, lens, window, detail)`, `note(msg)` | |
| `ref_equal(key, value)` | equals the recorded reference value (any JSON value) |
| `ref_close(key, number, rel=0.05, abs_tol=0)` | within tolerance of the reference |
| `ref_frame(name, frame, max_diff_pixels=0, region=None)` | equals the reference frame; on a mismatch `failures/<name>_actual_reference_diff.png` shows actual, reference and difference side by side |

Assert on events inside time windows, never on exact times: the emulation is deterministic
for one image, seed and timeline (see "Random seed" below), but our build and the vendor
image differ in timing, and any edit of a timeline shifts what follows it.

### The phone (`g1reg/proto.py`, `g1reg/link.py`)

Phone actions (`sysbus.vcentral` of each lens, `tools/simulator/models/BLE_VirtualCentral.cs`):

| Action | What happens |
|---|---|
| `phone.enable()` / `phone.disable()` | the phone's Bluetooth. Off closes the link (LL_TERMINATE_IND, reason 0x13) and drops queued packets; on again connects at the lens's next advertisement, encrypted with the bond if it has one |
| `phone.send(proto.xxx(...))` | queued and written once the link is paired; queued packets survive a lost link and go out after the reconnect |
| `phone.monitor("Disconnect")` | close the link; the phone reconnects about 1 s later. Fails the run if the link is not up at that time, so schedule it well after the pairing |
| `phone.monitor("HeartbeatSeconds 0")` | no heartbeat (default 10 s: `25 06 00 SEQ 04 SEQ`, which the firmware echoes; the phone hides both, so they are not in `run.packets`). Set it at the enable |
| `phone.monitor("ForgetBond" / "Pair" / "Mtu 498" / "PairOnConnect false")` | see `tools/simulator/README.md` |
| `phone.query("Connected" / "Encrypted" / "Bonded" / "AttMtu" / "Summary", name)` | `link.query_state(tl, t, tag)` queries the first four; `link.check_state(c, lens, tag)` checks them |
| `tl.execute(lens, monitor("logLevel 0 sysbus.vcentral"))` | the phone's Debug lines as model lines: heartbeats (`heartbeat 25 06 ...`, `heartbeat answered`), LL control, ATT, SMP |

The phone's status lines carry the emulated time and come back as `run.log.phone_lines()`
(`c.phone_has` / `c.phone_lacks`): `connected to <lens MAC>`, `ATT MTU 251`, `Nordic UART
Service: ... notifications on`, `pairing: started`, `pairing: complete, link encrypted,
bonded`, `link encrypted with the bond's key` (bonded reconnect), `the lens has no key for
this phone (0x06): bond forgotten` (the lens unpaired), `disconnected: the lens closed the link
(reason 0x13)` / `the phone closed the link`, `link dropped: the lens was reset`.

`g1reg/link.py` has the bring-up and the checks every phone scenario needs: `bring_up(tl,
at=12, os=ANDROID or {"master": .., "slave": ..}, lenses="both", heartbeat_seconds=None)`
queues `4D FB` and `2C 01/02`; `check_paired`, `check_reconnected(bonded=True/False)`,
`check_session` (F5 11), `check_answered(c, lens, request, reply_prefix, after)`,
`event_names`. Its docstring lists what the phone and the firmware print on the way.

`g1reg/proto.py` builds the packets and decodes the replies (plan 7.2). Layouts come from the
firmware source first (`src/ble/ble_proto.c`, `src/threads/ble_req.c`), then
`app_sequence.md`, then the notes; where the notes are wrong the builder says so.

- Builders return `bytes` (a list for chunked content): session `mtu_set()`,
  `device_info_get(os)`, `heartbeat(seq)`; GET `brightness_get()` ... `burial_point_get()`,
  `hardware_get(sub)`, `status_get(seq)`, `running_app_get(seq)`; SET `brightness_set`,
  `silent_mode_set`, `whitelist_set(json)`, `dashboard_time_weather/pane_mode/calendar/...`,
  `head_up_*`, `mic_set`, `quick_note_set`, `hardware_set` (`display_height_depth`,
  `double_tap_action`, ...), `language_set`, `notification_auto_display_set`,
  `dashboard_lock_set`; content `text_set`, `notification(msg_id, app, title, text)`,
  `notification_clear`, `file_upload` + `file_upload_complete` + `bitmap_show(crc32_xz(...))`,
  `bitmap_hide`, `teleprompter_*`, `nav_*`, `translate_*`, `evenai_*`, `unpair()`; debug
  strings `build_info()` (`#t`), `reboot()` (`#r`), `lux_base()` (`#i`), `battery_line()`
  (`#v`), `debug("#...")`; anything else `raw(cmd, payload)` or `framed(cmd, seq, sub, body)`.
  `seq` is the app's sequence byte; the firmware echoes it and does not check it.
- `decode(data)` gives a `Decoded`: `.name` ("device_info", "event", "status_head_up", ...),
  `.fields` (`d["master_version"]`, `d["event_name"]`, `d["level"]`), `.spans`. Text replies
  to `#` strings (no command byte) are recognised by their text.
- Every decoded field whose value may legitimately differ between the vendor image and our
  build has a category: `VERSION`, `BUILD_TIME`, `UPTIME`, `BATTERY`, `MAC`, `USAGE` (0x3E),
  `AUDIO` (F1). `normalise(data, keep=())` masks them (`2C 66 .. .. ...`,
  `'net build time: <build_time>, ...' (200 B)`); everything else, padding included, must
  match. Compare with the reference through `ref_equal`:

```python
_, reply = link.check_answered(c, "master", proto.device_info_get(), b"\x2C\x66", after=12)
c.ref_equal("device_info_master", proto.normalise(reply.data))
c.ref_equal("bringup_master", proto.transcript(run.log.packets_of("master", after=12)))  # "tx 2C 01", "rx 2C 66 .. .."
names = [name for t, name, arg in proto.events(run.log.packets_of("master"))]          # F5 events
```

`python3 tests/reg/test_proto_vectors.py` (or `python3 -m unittest
tests/reg/test_proto_vectors.py`) builds every vector in `tests/cases/<cmd>_<case>.hex` that
has an entry in its `VECTORS` table and compares; it passes when there are no vectors, and
lists vectors without an entry. Add a line to `VECTORS` for a new vector.

Phone scenarios so far (`scenarios/test_pair.py`, `scenarios/test_link.py`; their docstrings
say what each checks): **pair** (30 s), **link_keepalive** (82 s), **link_silence** (64 s),
**link_disconnect** (36 s), **link_unbond** (38 s, 0x47), **link_reboot** (44 s). `-k link`
selects the link ones; the unpair case is not called `link_unpair` so that `-k pair` selects
**pair** alone.

App scenarios (step 13): **app_bringup** (41 s, `scenarios/test_app_bringup.py`: the app's
bring-up of `app_sequence.md` 3/4, transcript per lens), **events_long_press** (48 s),
**events_wear** (48 s) (`scenarios/test_events.py`), and **settings_persist** (58 s,
`scenarios/test_settings_persist.py`: settings set, both lenses rebooted with five taps, read
back). **events_gestures** (53 s, taps / head up and down / triple tap) is written but not yet
in the discovered set (no reference); see `progress/app_bringup_events_settings.md`.

Sensor scenarios (step 12; each module's docstring says what the firmware does and where the
plan was wrong): **hw_battery_sweep** (55 s), **hw_battery_low** (22 s, no phone),
**hw_battery_stuck** (175 s, no phone), **hw_battery_temp** (48 s), **hw_battery_case** (57 s)
in `scenarios/test_hw_battery.py`; **hw_imu_head** (51 s), **hw_imu_wear** (45 s) in
`scenarios/test_hw_imu.py`; **hw_light_lux** (47 s), **hw_light_delay** (35 s) in
`scenarios/test_hw_light.py`. Learnt there (vendor v1.66):

- Head poses can be set with `imu.set(ax, ay, az)` (pitch = -atan2(ax, az)); the attitude
  filter moves to them in about a second, which the firmware sees as a head movement. A
  head-up needs two samples inside the window that still move by 0.5 degree or more, so a
  pose only a few degrees inside the window does not open the dashboard (-70 degrees with the
  seeded window -96.5..-66.5 did not; -81, where `don` ends, does). Only a rising pitch opens
  it (moving down through the window does nothing), and a 0x0B that moves the window away
  from where the head is closes an open dashboard at once (a bow head).
- The fuel gauge's SoC follows a voltage change at about 1.5 % per second; for a low battery
  set the voltage before start (`tl.execute`): 3900 mV reads 53 %, 3500 mV 2.7 %, 3400 mV 1.6 %,
  4500 mV 105 %. The stuck-gauge reboot needs the float SoC bit for bit unchanged for 120 s
  plus the 30 s PMIC watchdog: 152 s after boot at 3400 mV, 181 s at 3900 mV (the gauge's
  last bits still move for the first 30 s there).
- The light sensor is only read while the panel is powered; `#i` says `base: 80000` while it
  is off, `base: 0` in the dark with the panel on.
- The charging case is `nfc.enable_mailbox()`, `nfc.field(True)` and a mailbox message with
  production-test command 0x13 at least every 3 s (`test_hw_battery.py` `Case.message`);
  `monitor("sysbus.saadc SetAnalogInput 3 <uV>")` sets the NFC field voltage the firmware reads.
- Use `G1REG_TIMEOUT_SCALE` on a loaded host: 55 emulated seconds with the phone took 10 to
  15 minutes of wall time at load 40 to 160.

Touch, microphone and Even AI (steps 12 and 13): **hw_touch** (46 s), **hw_touch_reboot**
(42 s) in `scenarios/test_hw_touch.py`; **hw_mic** (38 s) in `scenarios/test_hw_mic.py`;
**even_ai** (42 s), **even_ai_timeout** (42 s) in `scenarios/test_even_ai.py`. Learnt there
(vendor v1.66):

- Gestures (`touch_key_thread`, ticks of 1/32768 s): a press within 0.305 s of the previous one
  belongs to the same gesture, which is decided 0.305 s after the last release on the thread's
  next wake (every 250 ms at the latest): `touch.tap(80)` 0.2 s apart. `touch.press()` and,
  more than 1.1 s later, `touch.release()` make a long press (key event 4 about 0.5 s after the
  press, key event 5 about 0.5 s after the release; released earlier it is a "Short press end").
- The slave's (left) long press is Even AI (F5 17 / F5 18 from the slave only); the master's is
  a quick note. A single tap on the dashboard sends `22 08 ...`, not F5 01.
- `0E 01` makes the lens that gets it stream `F1 <seq>` + 200 bytes LC3, ten a second; the
  sequence byte goes on across `0E 00` / `0E 01` (per lens, 0 at boot), and `0E 00` stops the
  master's stream only (the slave answers `0E C9 00` and goes on). With `pdm.sine` the LC3
  bytes are deterministic (the PDM model restarts the sine at every start).
- 0x56 sub 8 does not end Even AI (the answer page stays); 0x54 sub 1 mode 2 does (the panels
  go dark at once, the dashboard comes back about 5.5 s later), and so do 20 s without a 0x54 /
  0x55 / 0x56 packet (the dashboard back within a second).
- Frames that animate: the "Silent" / "Activated" pictures draw their icon in four steps over
  about 0.5 s and the Even AI screens have an animated icon at the left; compare the finished
  picture (the last frame before it goes) or a region without the icon.

Display content (step 10; each module's docstring lists what its scenarios check; status in
`progress/text_dashboard_notification.md`): **dashboard_time** (52 s), **dashboard_panes**
(56 s), **dashboard_calendar** (52 s), **dashboard_stocks** (50 s), **dashboard_canvas** (40 s)
in `scenarios/test_dashboard.py`; **text** (40 s), **text_evenai** (60 s), **text_evenai_app**
(48 s) in `scenarios/test_text.py`; **notification** (46 s), **notification_display** (58 s) in
`scenarios/test_notification.py`. Learnt there (vendor v1.66):

- The dashboard is redrawn about 0.1 s after a 0x06 setting, so one boot shows many settings in
  turn; with a time set it is also redrawn about every 1.25 s (half-drawn rows for a few ms):
  compare `FrameStream.dominant()` over the window, not `last_before()`.
- The master redraws both lenses' dashboards (over ESB) when its own copy of a setting arrives;
  send to the slave (the app's L) first and to the master after its reply (`send_both` in the
  modules), else the slave may still show the previous setting until the next redraw. An item
  added to a pane (0x06 sub 3/4/5/7) can wait for the next periodic redraw (up to about 1.4 s).
- Content goes L (slave) then R (master) as the app sends it; 0x04, 0x4B, 0x4C, 0x3C go to L
  only, 0x22 and 0x50 to R only. A notification from an app that is not in the whitelist is
  answered with `F6` whitelist_app_add chunks and is neither shown nor counted.
- With the dashboard up a notification never pops up (only the bell badge counts it); with the
  panel dark it pops up for the 4F stay time if auto display is on, else only a message icon is
  shown and the head-up opens the notification instead of the dashboard.

Feature screens and ESB (step 13): **image** (37 s, `scenarios/test_image.py`),
**teleprompter** (39 s), **navigation** (43 s), **translate** (35 s), **quicknote** (36 s),
**countdown** (36 s) in `scenarios/test_features.py`, **esb_sync** (42 s),
**esb_reboot_master**, **esb_reboot_slave** (50 s each) in `scenarios/test_esb_sync.py`; the
module and class docstrings say what v1.66 does. Learnt there (vendor v1.66):

- A feature screen (teleprompter, navigation, translate, quick note, countdown, prompt) that
  is requested while the dashboard is up is dropped without a reply or a log line:
  `update_persist_task_status()` lets only screens 4, 6, 7, 16 and 20 replace a running
  screen. The feature scenarios put the glasses on (`don`) and look ahead again (`head_down` at
  14 s closes the dashboard) before the first packet, as a wearer using the app does.
- The master answers 0x09, 0x0A sub 0/1/6, 0x24 and the last chunk of 0x0D/0x0F/0x4E only once
  its screen is up or the slave confirmed; a second such packet within ~0.3 s can lose the
  first answer. The timelines send one a second, as the app does by waiting for each reply.
- 0x15: the QSPI flash driver refuses writes longer than 4 bytes that are not a multiple of 4,
  in the simulator too, so the tail of an uploaded file of another length is never stored (the
  576x136 BMP is 9854 bytes: its top 24 rows stay dark and 0x16 is answered CA when it comes
  before the ten retries are over). **image** pads the file to 9856 bytes.
- Content for the master only: the slave shows the master's clock but not the dashboard mode,
  the weather or a 0x4E text (it refuses the text screen's ESB packets, "slave recv wrong up
  package"). `4A 02` makes the slave clear and redraw its screen; `4A 01` would call a NULL
  function pointer (`switch_to_dfu_cb`) and is not sent.
- After a slave reboot the slave's panel stays dark although its firmware goes back to the
  dashboard. After a master reboot it depends on the radio schedule (seed): the ESB link comes
  back (seeds 2, 3: the slave closes its dashboard, both come back after the next `don`) or
  not (seed 1: "sync to slave failed" to the end, the master's panel dark, the slave keeps its
  old dashboard); **esb_reboot_master** accepts both and checks each in full. Those scenarios
  call `link.check_esb` only before the reboot.

Things learnt with the phone (vendor v1.66 and our build alike):

- Timing varies with Renode's random seed and with any timeline edit, because the lenses'
  ESB sync blocks the firmware's 1 s monitor loop for up to seconds depending on the radio
  schedule: F5 11 came 0.5 to 6 s after the pairing. Windows in `link.py` are generous; keep
  them so.
- F5 11 is sent once per connection by that monitor loop; after a reconnect the lens does not
  always send it again (see `link.check_session`). The app sends `4D FB` when F5 11 is late;
  scenarios that reconnect queue `4D FB` for the reconnect.
- When the lens closes the link (0x47, the 30 s silence drop), the phone acknowledges the
  lens's LL_TERMINATE_IND and says so, but in some runs the lens's controller misses that
  acknowledgement: its host then reports the end of the link about 2 s later with reason 0x22
  (LL response timeout) instead of 0x16 at once, and the phone connects again the moment the
  lens advertises. Both happen with the same image; a gap of the phone model. Checks accept
  either reason.
- After a master reboot the vendor image logs `sync to slave failed` for 10 s and more and shows
  nothing even after `don`; **link_reboot** therefore reboots the slave (the master case
  belongs to **esb_sync**). After a slave reboot the slave's firmware goes back to the
  dashboard (screen state, panel power), but its panel got the dashboard from the master in
  only 1 of 3 vendor runs (`slave_display_thread(): Ignore data...`, `loss package`), also
  when the app re-sends the dashboard (0x06 sub 6 + 1); the scenario checks the firmware
  state, not the panel, until **esb_sync** settles this.
- F5 11 after a reboot comes about 10 s after the reconnect (vendor and ours).
- The phone model's heartbeat is the app's teleprompter sync packet (0x25 sub 4); the app
  itself keeps the link with `2C 01` every 10 s (`app_sequence.md` 3.3). **link_keepalive**
  covers both.
- `G1_LOG_INF` lines (e.g. "IOS mobile phone is connected", "received app send sync packet")
  are not printed at the default log level; use the WRN/ERR lines and `printk`s that
  `link.py` lists.
- In some runs (vendor image included) the ESB link between the lenses stops at about the
  time the phone connects: the net core's ESB counters freeze, every `sync_to_slave()` fails
  ("sync to slave failed"), no dashboard, and the master may reset tens of seconds later.
  Scenarios that need the lenses to talk call `link.check_esb(c, after, before)` first; it
  fails the run with one clear message, and the rest is not checked.
- `0x3E` is not answered at the app's ATT MTU of 251: the 286-byte reply does not fit and the
  master logs "Failed to send data over BLE connection: ret -12 len 286".
- Worn / not worn (F5 06 / 07, the wear byte of `0x2B`) is the ESB signal between the lenses,
  not the IMU: with wear detection on (`0x27 01`; the seeded flash has it off, which pins the
  signal at "worn") `monitor("sysbus.radio RssiSample 30")` on both lenses gives F5 07, 60 (the
  model's default) F5 06. With a task running (the dashboard) "not worn" takes 60 s, else 3 s.
- While the dashboard is up and the phone connected, the master streams microphone audio (F1)
  unless the app turned "microphone on head-up" off (`0x26` sub 8 = 01).
- Touch on the dashboard: a single tap sends no F5 01 but `22 08 ...` from the master; a long
  press on the slave is Even AI (F5 17, F5 18 on release), on the master a quick note (the
  master announces the recording with `21 0F ...` on release); F5 12 is never a long press.
- Settings are written about 5 s after the last change ("flash verify success!"). Silent mode
  is stored but switched off again on every boot (`load_usr_setting`).

## Reference data

`ref/<scenario>/ref.json` holds the values (`values`), the frame list (`images`, each a PNG
next to it, 8-bit grey = pixel value x 17) and the firmware it was recorded from.

- Record once from the vendor image: `run.py --record-ref -k <scenario> --firmware
  ../reference_material/firmware/even_g1_1.66.zip`. The `ref_*` checks store what they see;
  every other check still runs, and nothing is written if one fails.
- Every other run compares: `ref_*` checks fail when the value or frame differs, or when the
  scenario has no reference yet.
- A deliberate change (a new simulator model, a firmware change that is meant to change
  behaviour): `run.py --update-ref -k <scenario> --firmware <vendor zip>`. It prints every value
  that changed and how many pixels of each frame; review that (and the PNGs) before committing.
  References are recorded from the vendor image, not from our build.

Text that differs between the vendor image and our build for good reasons (build commit and
time, Zephyr log timestamps) is normalised in one place, `NORMALISE` in `g1reg/log.py`; use
`log.normalise(text)` before `ref_equal` on UART text.

## Things to know

- Emulated time of UART lines comes from Renode's "virt:" stamp (three significant digits:
  10 ms below 100 s, then "0.11ks"); `log.py` refines it with the per-line deltas to a few ms.
  Phone packet times are to 10 ms, frame times to the microsecond.
- The firmware's UART output is not line-atomic: a periodic thread
  (`timeout_handler(): IPC send at ...`) cuts into other lines. `log_has` therefore also accepts a
  marker split in two pieces of at least 4 characters (noted, `-v` shows it). Prefer markers of
  15+ characters; `log_lacks` matches exactly.
- `GetJournal` keeps the last 1024 panel commands and every pixel row counts; a shown dashboard
  floods it within a second. Query it before the screen comes up (hw_init does at 7.5 s).
- Touch is ignored until the firmware believes the glasses are worn: play `imu.gesture("don")`
  first (the dashboard comes up about 5 s later). Taps 0.4 s apart came out as one single click
  on v1.66; five `touch.tap(80)` 0.2 s apart rebooted the master through the PMIC watchdog. A battery below 100 % that does not change
  for 120 s reboots the lens (stuck-gauge check); the default battery is 4500 mV (above full).
- A monitor command that fails (wrong peripheral name, the phone switched off) stops the
  session at the Renode prompt; the run then ends at its timeout and is reported with the last
  log lines. `g1sim.py` exits 0 when a C# model fails to compile; the harness checks for
  `error CS`.
- The first boot of each lens prints `*** Booting nRF Connect SDK`; `boots(lens)` counts them.
  Frame numbers restart after a lens reboot, times do not. After a reboot the stream keeps the
  last frame from before it until the panel is written again (the model clears its framebuffer
  but records a line only on the next flush): query `display.frame_counter()` to see whether
  the rebooted lens drew anything.
- Model limits (found by hw_fault): the ST25DV's `FaultNak` does not cover its system-register
  port 0x57 (UID, IC_REF, IC_REV are still read); the IMU and panel keep working when the
  nPM1300 cannot switch their rails. A single `interrupt line low!!!` can appear around a tap on
  a healthy lens; do not `log_lacks` it.
- The master lens has the light sensor and runs the IMU fusion; the slave does neither (both
  init the IMU chip). Advertising names are `Even G1_34_R_2970D9` (master) and
  `Even G1_34_L_5BEB85` (slave) with g1sim's default MACs.
