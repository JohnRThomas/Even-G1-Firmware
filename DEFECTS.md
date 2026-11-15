# Firmware defects

Firmware defects found by the regression suites (`tests/reg`, branch `testing`) that are not
fixed yet, or fixed on one line only. Each entry says which lines have the code: the 1.6.x line
(`main`, the G1 protocol, tested by the G1 suite) and this 2.0.0 line.

Rule for this list: a test has to pass on every simulator seed. The seed sets the radio
schedule, which varies on real glasses in the same way, so a test that fails on some seeds
points at a firmware defect, not at a test that orders things "wrongly". A failing seed is
enough of a repro, but only for the image it was found with: any code change shifts the
Bluetooth controller's random draws, and the same seed then gives a different schedule. To
verify a fix, use a probe that forces the ordering, or compare a batch of seeds before and
after.

Found with the G1 seed study of 2026-11-15 (`dfu_application_1.6.6.zip`, simulator with the
corrected TIMER model; 70 tests on random seeds plus 84 runs at formerly marked seeds).

The "Fix commits" column lists commits on any branch that fix the defect, to cherry-pick onto a
line that still has it. "none" means no branch had a fix when the column was last checked
(2026-11-15, all local branches).

| # | Defect | 1.6.x | 2.0.0 | Status | Fix commits |
|---|---|---|---|---|---|
| 1 | The slave drops a display sync that arrives before the phone data; nothing resends it | yes | yes | fix in progress on 1.6.x | none yet (branch `fix/esb-slave-sync`, not committed) |
| 2 | "Worn" is reported without evidence when wear detection is off | yes | yes | expected behaviour open | none |
| 3 | The countdown bell races its clear (stays up, or never shows on the slave) | yes | no countdown | open | none |
| 4 | A controller ping at boot that never completes reboots the master | `main` only | fixed | open on `main` | `5f6ddda5`, `e8a8c735`; see section 4 |
| 5 | `component_init()` stops at a PMIC that does not answer; touch and panel stay uninitialised | yes | yes | open | none |

## 1. The slave drops a display sync that arrives before the phone data

**Symptom.** The phone sends a page (here the translated text, `0x0D`) to both lenses. The
master shows it; the slave keeps the old page (in translate, the waiting animation) until the
next screen change. Nothing reports an error to the phone or between the lenses.

**Mechanism.**
- The master sends one content sync (`sync_to_slave(state, 0, ...)`) per screen change:
  `src/ui/screen_dispatch.c:264` here, `src/threads/threads.c:2126` on 1.6.x.
- The master counts the sync as delivered when the network core reports `IPC_MSG_ESB_STATUS`
  2 (`src/comm/ipc/netcore_link.c:152`). That is the ESB radio ack (`net_core/src/app_esb.c`,
  `ipc_send_esb_status(2)`), not the slave's verdict.
- The slave refuses a content sync whose phone data it does not hold yet: `src/comm/esb/esb_rx.c:73-75`
  logs `slave recv wrong down package`. It counts the package as consumed and returns.
  1.6.x also refuses while the chunks are still arriving (`slave recv up/down recving`).
- The master's heartbeat (`sync_to_slave(..., 0xc, ...)`, about every 1.25 s) carries the same
  state but does not make the slave redraw. So the page is lost until the next screen change.

**When it happens.** Whenever the master holds the phone's packet before the slave does. The
two lenses are separate BLE links, so their order depends on the radio. One app log
(`reference_material/logs/even_logs/2025_11_12.txt:1496-1527`, next to this repo) shows the app sending translate
packets left lens first and waiting for its reply, but that is one session; the app's code
(Dart in `libapp.so`) has not been checked.

**Repro.**
- G1 suite: `translate` at seed 1927899972 on `dfu_application_1.6.6.zip`. The master shows
  the text at 21.02 s, the slave logs `wrong down package` at 21.02 s, receives the text at
  21.06 s and never shows it.
- Deterministic probe (scratch, `ai_helpers/scratch/esb_sync/probe`, test
  `translate_master_first`): sends `0D` to the master, then 0.3 s later to the slave. It fails
  on every seed.

**Fix in progress (1.6.x).** Branch `fix/esb-slave-sync`, not committed yet (no commit to
cherry-pick until it is):
- The slave keeps the refused content sync (256 B from the kernel heap; a sync is 251 B).
- It replays the sync when the phone data finishes arriving (hooks in `set_esb_recv_state` /
  `set_esb_up_recv_state`) or before the next packet from the master.
- A newer content sync supersedes the kept one. If the data has not arrived after 3 s, the
  slave drops it with an error log.
- With the fix, the probe gets past the display step. The fixed image is not verified end to
  end, because it trips defect 4 at boot. The same change is needed in `esb_rx.c` here.

## 2. "Worn" is reported without evidence when wear detection is off

**Symptom.** Each lens reports `EVENT_ENTER_WARED` (G1 `F5 06`) about one main-loop cycle
(about 1.2 s) after its bind report, whether or not anyone has put the glasses on.

**Mechanism.**
- Wear is decided from `esb_signal` (above 50 worn, below 40 taken off).
- With wear detection off (`check_mode` 0), `esb_signal` is forced to 70, so the lens always
  counts as worn: `src/comm/ipc/netcore_link.c:143` here, `src/main.c:591` on 1.6.x.
- `check_work_mode()` then reports the change on its next pass (`src/system/monitor.c:264`).
- The IMU plays no part: `imu_wear` only shapes the head-up angle window. So the firmware has
  no evidence either way when wear detection is off.

**Repro.** G1 suite, `notification` seed 1529127210 and `notification_display` seed 274365013.
The slave binds one loop cycle late, the "don" happens after the master has already reported
"worn", and the test's "worn after the don" claim fails. The simulator seeds `check_mode` 0
(`tools/simulator/g1_seed.py:82`).

**Open.** What the firmware should send instead (no wear event, or something else) depends on
how the app handles the wear events. That needs the app's Dart code checked. How 2.0.0 maps
this to the G2 wear status has not been checked.

## 3. The countdown bell races its clear

**Symptom.** The bell that shows when a countdown runs out and the clear that removes it race.
The test (`countdown`) runs a 5 s timer to the end, then starts a 90 s timer and cancels it.
When a timer runs out, the slave should keep the bell (`a1d54ca83354`) for 3.6 s; the master
flashes it and blanks. After the cancel, both lenses should blank. Two outcomes have been seen:

- **The bell stays up after the cancel**, to the end of the run: on the master alone (seed
  31337) or on both lenses (seed 271828, where a 0 s timer runs out at once). Earlier images.
- **The slave never shows the bell when the 5 s timer runs out** (seed 955390103,
  `dfu_application_1.6.6.zip`): between 22.1 and 25.1 s it goes from the hourglass
  (`ec2c62092c9f`) straight to blank (`63a497994321`). This is at the run-out, not the cancel.

Both look like the show and the clear landing in the wrong order. That they share one cause
is a guess; the firmware has not been traced. The ESB link is healthy in the failing run.

**Repro.** G1 suite `countdown`: seed 955390103 on `dfu_application_1.6.6.zip`. Earlier
images also failed at seeds 1, 31337 and 271828. The test carries no known-failure mark any
more, so it fails at those seeds until the race is fixed.

**Lines.** 1.6.x only; 2.0.0 has no countdown.

## 4. A controller ping at boot that never completes reboots the master

**Symptom.** At about 3.6 s after boot, the master logs
`hci_cmd_send_timeout(): command opcode 0x1001 timeout after 2000 ms` and then
`watch dog reset becase bt hci cmd send sync failed`. The PMIC watchdog power-cycles it, and
the second boot comes up normally.

**Mechanism (1.6.x).** `low_speed_peripheral_dispatch_thread()` pings the controller
(`READ_LOCAL_VERSION_INFO`) every fifth loop pass and reboots on the first ping that is not
answered within 2 s (`src/threads/threads.c:2897`). Whether the first ping gets an answer
depends on boot timing.

**On 2.0.0.** The ping now waits for `bt_is_ready()`, uses `bt_hci_cmd_send_sync()` and
reboots only after three failures (`src/system/monitor.c:461-471`). That comes from these
commits:
- `5f6ddda5` ("Fix a race condition that crashes the lens if the hci device is pinged before
  the bt adaptor is enabled"): adds `&& bt_is_ready()` to the ping condition. This is the fix
  for this defect.
- `cec24463` (old source layout) and `e8a8c735` (restructured layout), both "Stop android
  devices from disconnecting after 30 seconds…": switch the ping to `bt_hci_cmd_send_sync()`
  with three failures before the reboot, and start the network core after the app core. These
  are larger commits with other changes.

Not verified: whether `5f6ddda5` also covers the case seen on 1.6.x with the
`fix/esb-slave-sync` image, where the ping went out about 20 ms after advertising had started.

**Other branches.** `1.6.7` and `port/1.6.7-fixes` already have all of it, through `e8a8c735`
in their history (`src/threads/threads.c:2880` on `1.6.7`). Only `main`, which the 1.6.6 image
of the seed study was built from, still has the defect.

**Cherry-picking to `main`.** `5f6ddda5` does not apply cleanly: `main` put the vendor's ping
back afterwards (`9f662d29`, the `hci_cmd_send_timeout(..., 2000)` call). Port it by hand: add
`&& bt_is_ready()` to the condition before the ping (`src/threads/threads.c:2896` on `main`).
For the rest of the 2.0.0 behaviour, take the ping part of `cec24463` (same source layout as
`main`).

**Repro (1.6.x).**
- `hw_fault_touch_nak_master`, every seed: the touch controller NAKs shift the boot timing.
- Any build that shifts boot timing in the same way, e.g. the `fix/esb-slave-sync` image,
  which reboots on every seed. A baseline with 544 B more static RAM boots fine, so this is
  timing, not RAM layout.

## 5. `component_init()` stops at a PMIC that does not answer

**Symptom.** On the lens whose PMIC does not answer at boot, the touch controller is never
configured and its taps are lost. After a PMIC-watchdog reset, the master's panel is not set
up again either (it does not clear its panel as at any boot).

**Mechanism.** `component_init()` returns as soon as `fuel_gauge_init()` fails ("Could not
initialise fuel gauge."). That is before `power_for_panel()`, the SPI and panel init and
`aw93203_init()`: `src/main.c:278` here, the same code in `src/main.c` on 1.6.x.

**Repro.** G1 suite, every seed: `hw_fault_pmic_nak_master`, `hw_fault_pmic_nak_slave` and
`hw_fault_pmic_nak_master_mid` (marked known failures).
