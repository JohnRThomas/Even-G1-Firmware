# Firmware defects

Firmware defects found by the regression suites (`tests/reg`, branch `testing`) that are not
fixed yet, or fixed on one line only. Each entry says which lines have the code: the G1 line,
fixed on branch `1.6.7`, and this 2.0.0 line. 1.6.6 (`main`) is released and gets no fixes;
defects found in it are fixed on `1.6.7`.

Rule for this list: a test has to pass on every simulator seed. The seed sets the radio
schedule, which varies on real glasses in the same way, so a test that fails on some seeds
points at a firmware defect, not at a test that orders things "wrongly". A failing seed is
enough of a repro, but only for the image it was found with: any code change shifts the
Bluetooth controller's random draws, and the same seed then gives a different schedule. To
verify a fix, use a probe that forces the ordering, or compare a batch of seeds before and
after.

Found with the G1 seed study of 2026-11-15 (`dfu_application_1.6.6.zip`, simulator with the
corrected TIMER model; 70 tests on random seeds plus 84 runs at formerly marked seeds). Defect
1 has been reproduced on a 1.6.7 build too; the others have not been rechecked on 1.6.7 yet, and
their 1.6.7 locations below are from its source.

The "Fix commits" column lists commits on any branch that fix the defect, to cherry-pick onto a
line that still has it. "none" means no branch had a fix when the column was last checked
(2026-11-15, all local branches). Commits of 2.0.0 are named by their subject: its history is
being rebased and the hashes change.

| # | Defect | 1.6.7 | 2.0.0 | Status | Fix commits |
|---|---|---|---|---|---|
| 1 | The slave drops a display sync that arrives before the phone data; nothing resends it | yes | fixed | fixed for 1.6.7 on `fix/esb-slave-sync`; on 2.0.0 the refusal is removed (its own form of the defect, below) | `345601f7` (1.6.7 source layout); 2.0.0: "The slave takes every content sync" |
| 2 | "Worn" is reported without evidence when wear detection is off | yes | fixed | 1.6.7: expected behaviour open; 2.0.0 follows the G2 | 2.0.0: "The wear sense is not forged with wear detection off" |
| 3 | The countdown bell races its clear (stays up, or never shows on the slave) | yes | no countdown | open | none |
| 4 | A controller ping at boot that never completes reboots the master | fixed | fixed | found on the released 1.6.6 only | `e8a8c735` (both lines), `5f6ddda5` (2.0.0) |
| 5 | `component_init()` stops at a PMIC that does not answer; touch and panel stay uninitialised | yes | fixed | open on 1.6.7 | 2.0.0: "component_init() goes on past a PMIC that does not answer" (`src/main.c` only: ports to 1.6.7 by hand) |
| 6 | The production-test picture reader does not check the BMP's width: a picture wider than 640 px overflows two heap buffers | yes | fixed | open on 1.6.7 | 2.0.0: "The demo picture reader refuses a BMP wider than the panel" |
| 7 | The lens link goes quiet for 2 s and the left lens gives a touch event up: the press is lost | no lens bus | yes | open: root cause not found | none |

## 1. The slave drops a display sync that arrives before the phone data

**Symptom.** The phone sends a page (here the translated text, `0x0D`) to both lenses. The
master shows it; the slave keeps the old page (in translate, the waiting animation) until the
next screen change. Nothing reports an error to the phone or between the lenses.

**Mechanism.**
- The master sends one content sync (`sync_to_slave(state, 0, ...)`) per screen change:
  `src/ui/screen_dispatch.c:264` here, `src/threads/threads.c:2117` on 1.6.7.
- The master counts the sync as delivered when the network core reports `IPC_MSG_ESB_STATUS`
  2 (`src/comm/ipc/netcore_link.c:152`). That is the ESB radio ack (`net_core/src/app_esb.c:115`,
  `ipc_send_esb_status(2)`), not the slave's verdict.
- The slave refuses a content sync whose phone data it does not hold yet, logs
  `slave recv wrong down package`, counts the package as consumed and returns:
  `src/main.c:219` on 1.6.7. It also refuses while the chunks are still arriving
  (`slave recv up/down recving`, `src/main.c:196`). On 2.0.0 the check was in
  `src/comm/esb/esb_rx.c` and is removed (below).
- The master's heartbeat (`sync_to_slave(..., 0xc, ...)`, about every 1.25 s) carries the same
  state but does not make the slave redraw. So the page is lost until the next screen change.

**When it happens.** Whenever the master holds the phone's packet before the slave does. The
two lenses are separate BLE links, so their order depends on the radio. One app log
(`reference_material/logs/even_logs/2025_11_12.txt:1496-1527`, next to this repo) shows the app
sending translate packets left lens first and waiting for its reply, but that is one session;
the app's code (Dart in `libapp.so`) has not been checked.

**Repro.**
- G1 suite: `translate` at seed 1927899972 on `dfu_application_1.6.6.zip`. The master shows
  the text at 21.02 s, the slave logs `wrong down package` at 21.02 s, receives the text at
  21.06 s and never shows it.
- Deterministic probe, any seed: a copy of `tests/reg/ref/translate.ref` whose 21 s step
  (`dst_text`) is replaced by `action(M, send('0D 01 01 00 02 00 00 20 0D 20 0D 48 65 6C 6C 6F 2E'),
  recv(M, "0D C9 01 01"), display(M, shows("4ce18d76e5e1")), within=1)`, `wait(0.3)`, and the
  same send to `S` with `display(S, shows("4ce18d76e5e1"))` within 2 s. On an unfixed 1.6.7
  build the slave never shows the text (3 of 3 seeds).

**Fix (1.6.7).** Commit `345601f7` on branch `fix/esb-slave-sync`, based on `1.6.7` (not merged
into it yet):
- The slave keeps the refused content sync (256 B from the kernel heap; a sync is 251 B).
- It replays the sync when the phone data finishes arriving (hooks in `set_esb_recv_state` /
  `set_esb_up_recv_state`) or before the next packet from the master.
- A newer content sync supersedes the kept one. If the data has not arrived after 3 s, the
  slave drops it with an error log.
- Verified on 1.6.7: both images boot, and with the fix the whole probe test passes on 3 of 3
  seeds. 1,020 B of app flash. The vendor line numbers in the logs are unchanged.
**2.0.0.** The defect has another form here, and is fixed by removing the refusal.
- The slave refused a content sync whose down id (byte 4 of the sync header) differed from its
  own `esb_down_id`. On 2.0.0 that id is no longer set from phone data. Only the binding tip
  (the page unbound glasses show when put on; its sub-step is the id) and the silent-mode page
  set it, and both tell the slave by a command of their own (sync command 6).
- For the binding tip the slave stored the sub-step it had *before* the command, the master the
  new one (the vendor's order, `src/threads/threads.c:1394` on 1.6.7). From the second sub-step
  on the two ids differed. Nothing reset them once the phone was bound, so every later screen
  change (any app's page) was refused on the slave: `slave recv wrong down package`, the left
  lens keeps its old picture. On the G1 protocol the next phone packet set both ids again; on
  2.0.0 nothing did.
- Fix: the slave takes every content sync whatever its down id (`src/comm/esb/esb_rx.c`), and
  stores the new sub-step (`src/comm/esb/esb_slave.c`, command 6 sub-command 4). No page's
  content rides on the id: hub pages are replicated by `src/ui/hub/hub_sync.c`, which has its
  own sequence numbers and resync.
- Not reproduced in the simulator: its seed leaves `bonded_addr` at a value that counts as
  bound, so the binding tip never shows there (a probe that unpairs and pairs again passes
  with and without the fix). On glasses it needs a stored all-zero bound address, as a G1
  firmware leaves it after an unpair. The fix is by reading the code; the regression slice run
  for it shows no change elsewhere.

## 2. "Worn" is reported without evidence when wear detection is off

**Symptom.** Each lens reports `EVENT_ENTER_WARED` (G1 `F5 06`) about one main-loop cycle
(about 1.2 s) after its bind report, whether or not anyone has put the glasses on.

**Mechanism.**
- Wear is decided from `esb_signal` (above 50 worn, below 40 taken off).
- With wear detection off (`check_mode` 0), `esb_signal` is forced to 70, so the lens always
  counts as worn: `src/main.c:603` on 1.6.7 (`src/comm/ipc/netcore_link.c` here, before the
  fix).
- `check_work_mode()` then reports the change on its next pass: `src/threads/threads.c:423`
  on 1.6.7, `src/system/monitor.c` here.
- The IMU plays no part: `imu_wear` only shapes the head-up angle window. So the firmware has
  no evidence either way when wear detection is off.

**Repro.** G1 suite, `notification` seed 1529127210 and `notification_display` seed 274365013,
on `dfu_application_1.6.6.zip`. The slave binds one loop cycle late, the "don" happens after
the master has already reported "worn", and the test's "worn after the don" claim fails. The
simulator seeds `check_mode` 0 (`tools/simulator/g1_seed.py:82`).

**Open (1.6.7).** What the firmware should send instead (no wear event, or something else)
depends on how the G1 app handles the wear events. That needs the app's Dart code checked.

**Fixed on 2.0.0**, the way a G2 does it (firmware 2.3.0.24, `WearDetect_DataHandler`
0x4adf60, `WearDetect_HandleStatusChange` 0x4ade02, `WearDetect_SetEnable` 0x4add6a):
- The wear sense runs whatever the switch says: `esb_signal` is no longer forced to 70
  (`src/comm/ipc/netcore_link.c`). "Worn" is reported only when it is sensed.
- The switch decides what not being worn does. Off, the glasses count as worn for the display
  and the input (`get_wearing_state()`, `src/system/monitor.c`), as before.
- The app's wear request (onboarding service, event 1) is answered with what is sensed, also
  with the switch off. Before, it always said "worn" then.
- The wear push of a running onboarding is sent only with the switch on
  (`src/comm/g2/svc_onboarding.c`). Switching it on tells the app the current state.
- Verified in the simulator with a probe (switch off: taken off and put on, no push, the
  request answers "not worn" / "worn"; switch on during the onboarding: one push "worn") and
  the suite's wear tests.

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

**Lines.** 1.6.7 has the same countdown code as 1.6.6; 2.0.0 has no countdown.

## 4. A controller ping at boot that never completes reboots the master

**Symptom (1.6.6).** At about 3.6 s after boot, the master logs
`hci_cmd_send_timeout(): command opcode 0x1001 timeout after 2000 ms` and then
`watch dog reset becase bt hci cmd send sync failed`. The PMIC watchdog power-cycles it, and
the second boot comes up normally.

**Mechanism (1.6.6).** `low_speed_peripheral_dispatch_thread()` pings the controller
(`READ_LOCAL_VERSION_INFO`) every fifth loop pass and reboots on the first ping that is not
answered within 2 s. Whether the first ping gets an answer depends on boot timing.

**Fixed on both lines.** The ping waits for `bt_is_ready()`, uses `bt_hci_cmd_send_sync()` and
reboots only after three failures: `src/system/monitor.c:461-471` here,
`src/threads/threads.c:2880` on 1.6.7. The commits:
- `5f6ddda5` ("Fix a race condition that crashes the lens if the hci device is pinged before
  the bt adaptor is enabled"): adds `&& bt_is_ready()` to the ping condition. On 2.0.0.
- `cec24463` (old source layout) and `e8a8c735` (restructured layout), both "Stop android
  devices from disconnecting after 30 seconds…": switch the ping to `bt_hci_cmd_send_sync()`
  with three failures before the reboot, and start the network core after the app core.
  `e8a8c735` is in the history of both `1.6.7` and 2.0.0. These are larger commits with other
  changes.

**Repro (1.6.6 only).** `hw_fault_touch_nak_master`, every seed: the touch controller NAKs
shift the boot timing. Also any 1.6.6 build that shifts boot timing in the same way: the first
build of the defect 1 fix, on the 1.6.6 source, rebooted on every seed. A 1.6.6 baseline with
544 B more static RAM booted fine, so this is timing, not RAM layout. To be rechecked on a
1.6.7 build.

## 5. `component_init()` stops at a PMIC that does not answer

**Symptom.** On the lens whose PMIC does not answer at boot, the touch controller is never
configured, so its touch bar is dead, and the app list is never set up. The panel stays dark
too, but no firmware change can help that: the panel's supplies (BUCK2, LDSW1) are the PMIC's
own outputs.

**Mechanism.** `component_init()` returns as soon as `fuel_gauge_init()` fails ("Could not
initialise fuel gauge."). That skips `power_for_panel()`, the SPI and panel init,
`aw93203_init()`, `app_list_init()`, the `aw_diff` read and `set_pt_level()`: `src/main.c:278`
here (with the other early returns at lines 268-284; the skipped calls follow up to line 306),
`src/main.c:1337` on 1.6.7. The user-visible defects are the dead touch bar and the missing
app list.

**Repro.** G1 suite, every seed: `hw_fault_pmic_nak_master`, `hw_fault_pmic_nak_slave` and
`hw_fault_pmic_nak_master_mid` (marked known failures), on `dfu_application_1.6.6.zip`.

**Fixed on 2.0.0.** `component_init()` goes on after a PMIC failure: the charger set-up is
skipped, the panel's bus, the touch controller, the app list, the `aw_diff` read and
`set_pt_level()` run (`src/main.c`, `pmic_init()`). The battery read is tried three times,
20 ms apart, for a PMIC that answers late. Verified in the simulator: with the master's PMIC
NAKing from power-on its touch controller is configured and armed, and a double tap on its
bar starts the dashboard. The change is in `src/main.c` only and ports to 1.6.7 by hand
(`src/main.c:1337` there).

## 6. The production-test picture reader does not check the BMP's width

**Symptom.** None seen: found by reading the code (2026-11-15). A stored demo picture whose BMP
header gives a width above 640 px would overflow two heap buffers.

**Mechanism.** `get_demo_image_source()` (`src/ui/screens/demo_image.c`) checks the picture's
rows against the frame buffer (`top + y < PANEL_FB_ROWS`) but not its width:
- it reads `(width + 7) / 8` bytes of each row into a buffer of `BMP_READ_BUF_LEN` (0x50)
  bytes, enough for 640 px;
- `pixelto4bithex()` expands the row into the 320-byte line buffer, one byte for two pixels,
  up to `width`.

The pictures come from the QSPI flash (five slots from 0x180000). On the G1 line the
phone-reachable `get_demo_image_source_from_flash()` has the same code; on 2.0.0 that
function is deleted and only the production-test one is left, so the defect is hard to reach
here.

**Fixed on 2.0.0.** A width outside 1..640 is refused with a log line, like an unsupported bit
depth. Not run: no test puts a picture into the flash; the change is a bounds check in front
of the loop.

## 7. The lens link goes quiet for 2 s and a left-pad press is lost

**Symptom.** A press on the left lens's pad does nothing: the right lens never hears of it.
Seen once, in `teleprompt_file_list` (the long press that should start the teleprompter's
file list, `push(M, 0x06, {1: 162})` at 14..16.5 s: nothing came).

**Mechanism, as far as known.** The left lens queued the press as a lens bus message (type 6,
5 bytes, one frame) at about 14.0 s and logged at 16.04 s `lens bus: type 6, 5 bytes given up
after 2009 ms (1 of 1 frames sent)` (`give_up_head()`, `src/comm/esb/lens_bus.c`: a message
without progress for `LB_STALL_MS` 2000 ms is dropped). The right lens logged no receipt.
Neither lens logged anything else in between. The left lens is the ESB PRX: its frames go out
only as acknowledgement payloads to the right lens's packets in a shared timeslot
(`net_core/src/app_esb.c`, `timeslot.c`; slots about every 50 ms). A frame that waits 2 s
therefore means the two lenses' timeslots did not meet, or the right lens's packets were not
received, for 2 s. Why is not known: the run's log has no radio-level trace. In the 11,058
lens bus deliveries of the kept runs of 2026-11-16/17 the slowest took 891 ms; this is the only
give-up.

**Repro.** `teleprompt_file_list`, seed 1072930673, on the image of
`ai_helpers/fw2/work/coord/scratch/defect7/r2.zip` (2.0.0 with the "Connection lost" commits; the
seed holds for that image only). Log: `ai_helpers/fw2/work/coord/scratch/defect7/g2reg-teleprompt_file_list-go3oshe4/`.
Reruns of the test on other seeds pass.

**Open.** Find what kept the slots apart (timeslot requests refused while Bluetooth was busy,
the left lens losing the right lens's timing and taking 2 s to find it again, or the
simulator's radio or MPSL model), then fix it in the network core. Separately, decide what a
press that cannot be delivered within the stall time should do (today it is lost silently).

