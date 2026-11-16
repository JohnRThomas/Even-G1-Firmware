# Known firmware defects

Defects found by the G1 regression suite on branch `testing` (`tests/reg/ref/NAME.ref`, run on the Renode
simulator in `tools/simulator`; this branch still has the older recorded-reference suite). Each entry says what
fails, how to reproduce it, what goes wrong, and where it stands. A defect is fixed in the firmware; the test
that shows it stays as it is. Every test must pass on every seed: the seed stands for the radio orderings real
glasses meet, so a failure under some seeds is a defect, and the failing seed is its repro.

**Reproducing.** Found on 2026-11-15 with `dfu_application_1.6.6.zip`, on the simulator with the corrected
nRF5340 TIMER model (shared `tools/simulator` from 2026-11-15 13:14; before that, ESB never retransmitted in the
simulator). A seed reproduces a failure for that image only: another build changes the radio timing, so the same
defect turns up under other seeds. Not yet checked on a 1.6.7 build. Run from the root of a `testing` checkout:

    python3 tests/reg/run.py --firmware dfu_application_1.6.6.zip -k =TEST --seed SEED

## 1. The slave misses a page when the master's content sync arrives first

- **Test:** `translate`, seed 1927899972.
- **Fails at:** the translate page update (0x0D) at 21 s, `display(both, shows(4ce18d76e5e1))`: the master shows
  the new page, the slave stays on the old one.
- **What goes wrong:** the master gets the phone's 0x0D text before the slave does. Its one content sync over ESB
  reaches the slave before the slave has its own copy of the text, so the slave's down-package id check rejects
  it and drops it ("slave recv wrong down package", `src/main.c`, the `esb_down_id` check). Nothing resends the
  sync, and the slave keeps the old page.
- **Also on 1.6.7:** reproduced on a 1.6.7 build with a probe that sends the 0x0D text to the master first and
  to the slave 0.3 s later (a copy of `translate.ref` with that 21 s step): the slave never shows it, 3 of 3
  seeds.
- **Status:** fixed on this branch (`345601f7`, merged 2026-11-15). The slave keeps the refused content sync and
  replays it once its own copy of the data has arrived; a newer sync supersedes it, and after 3 s it is dropped
  with an error log. With the fix both images boot and the probe passes, 3 of 3 seeds.
- **Fix commits:** `345601f7`, in this branch's history.

## 2. The lenses report "worn" without any evidence

- **Tests:** `notification`, seed 1529127210; `notification_display`, seed 274365013.
- **Fails at:** `after('don', within=6): recv(both, F5 06)`: no F5 06 from the master after the glasses are put on.
- **What goes wrong:** each lens reports F5 06 (`EVENT_ENTER_WARED`, the wear-state report in
  `src/threads/threads.c`) about 1.2 s after its ESB bind, although wear detection is off in the simulator and
  nothing says the glasses are worn. When the slave binds one cycle late, that report goes out before the glasses
  are put on, and none follows the don.
- **Expected:** "worn" is reported on evidence (the wear sensor, the don). Exactly what the app expects here is not
  established yet: it needs the app's Dart code, which could not be read at the time.
- **Status:** open on this branch. 2.0.0 fixed it for the G2 app ("The wear sense is not forged with wear
  detection off"): the sense runs whatever the switch says, as on a G2. That was **not backported**: half of it
  is in G2-only services, every reader of the wear state in `src/threads/threads.c` would have to treat
  "detection off" as worn, or a lens with detection off goes dark when the lens-link signal is low, and what the
  G1 app expects (F5 06 / F5 07 with detection off) is still not established.
- **Fix commits:** none for the G1 line (checked 2026-11-15).

## 3. The countdown bell and its clear race

- **Test:** `countdown`, seed 955390103 (on this image; earlier runs of other builds showed it at 31337 and 271828).
- **Fails at:** at seed 955390103, the first run-out (22.1 to 25.1 s,
  `expect(display(S, settles_to("a1d54ca83354")), display(M, shows(...)), within=3)`): the slave goes from the
  hourglass (ec2c62092c9f) straight to blank (63a497994321: a black frame at 22.6 s, its panel switched off at
  23.55 s) and never shows the bell (a1d54ca83354) it should keep for 3.6 s.
- **What goes wrong:** the bell and the clear race. The same race goes the other way at seeds 31337 and 271828 of
  earlier builds: there the bell stays up to the end of the run after the cancel, on the master alone or on both
  lenses. ESB is healthy throughout: the race is in the bell's display and removal, not the radio.
- **Status:** open. The test used to mark these seeds as a known failure; since every test must pass on every
  seed, the mark is gone and the test fails on them until this is fixed.
- **Fix commits:** none on any branch (checked 2026-11-15).

## Already marked in the tests

These fail on every seed, as their `known_failure` marks in `tests/reg/ref` on branch `testing` say, and were
reproduced as marked on 2026-11-15:

- **`hw_fault_pmic_nak_master`, `hw_fault_pmic_nak_slave`, `hw_fault_pmic_nak_master_mid`:** `component_init()`
  returns as soon as `fuel_gauge_init()` (or the charger init) fails ("Could not initialise fuel gauge.",
  `src/main.c:1337`), before `power_for_panel()`, the SPI and panel init, `aw93203_init()` and `app_list_init()`.
  On the lens whose PMIC does not answer, the touch controller is never configured (its taps are lost) and the
  app list is never set up. That lens cannot switch its panel on in any case (BUCK2 and LDSW1 are the PMIC's), so
  the skipped panel init is not something a user sees, and the tests' claims that this lens shows the dashboard
  or clears its panel after a reset are test issues, not part of this defect. Fix commits: `6bf4a47c` here,
  backported from 2.0.0 ("component_init() goes on past a PMIC that does not answer") on 2026-11-15 and **not
  tested**: the three tests have not been run on it.
- **`hw_fault_touch_nak_master`:** the master resets itself when its touch controller NAKs at boot (HCI poll
  timeout, then `system_reboot_delayed`). Fix commits: `e8a8c735`, already in this branch's history: the
  ping waits for `bt_is_ready()`, uses `bt_hci_cmd_send_sync()` and reboots after three failures
  (`src/threads/threads.c:2880`). The reproduction was on the 1.6.6 image (built from `main`), which lacks
  it; 1.6.6 is released and gets no fixes. Recheck on a 1.6.7 build.

## Backported from 2.0.0: not reproduced, not tested

Branch 2.0.0 fixed these in code this branch also has. Each was confirmed by reading the code here on
2026-11-15 and none was reproduced in a test. They were backported the same day on John's decision, **without
any test run**: each commit says so. Before a release the backports need the regression suite, and the ones
marked "adapted" need a closer look than the others. The 2.0.0 commits are named by their subject
(`git log 2.0.0 --grep=...`): their hashes change when 2.0.0 is rebased.

- **The notification list is indexed with "none shown".** `g_curShowMsgIdx` is 0xff while the list is empty,
  and `src/notify/notification.c` used it as an index into the 20-slot `g_arrMsgContent`; slot 255 lies about
  108 KB past the array, and `set_msg_show_state(0)` wrote there at every boot. `get_message_by_index()`,
  `set_msg_sync_state()`, `get_msg_sync_state()` and `parse_message_type()` took any index (255 from the
  dashboard for an empty list, a byte of the other lens's ESB packet in `src/main.c`). Fix commits: `a087673c`
  here; on 2.0.0 "Notifications: no access past the message array while none is shown".
- **A picture taller than the panel is copied past the row table.** `get_demo_image_source_from_flash()`
  (reached from the phone: file upload, then dashboard command 0x16) and `get_demo_image_source()` (production
  test) copied a row for every line of the BMP's height into `panel_buffer[y]`, a table of 200 rows. Fix
  commits: `2fe44487` here; on 2.0.0 the row bound in "Name the frame buffer geometry and share the fade
  loops". The width is still not checked on any branch: see "To do" below.
- **Audio packets are read from freed memory after a microphone stop.** `clean_dmic_msgq()` freed the queue's
  buffer with messages still counted as queued; `send_dmic_msg()` then sent up to 10 stale packets. Fix
  commits: `7e4811da` here; on 2.0.0 the `k_msgq_purge()` in "Speech apps as a G2 serves them".
- **A microphone start asked for while a stream ends is dropped.** `main()` clears the request bit only after
  `dmic_stream_start()` returns, and `request_dmic_stream_start()` does nothing while it is set. Fix commits:
  `cc04ff68` here, **adapted**: the start is kept only if the running stream was told to stop, and a
  later stop takes it back. 2.0.0 ("Microphone: an owner for the stream") clears the bit before the call and
  guards its one caller, which does not carry over to the four callers here.
- **`enqueue_bt_data()` read 256 bytes whatever the length**, 253 of them past the 3-byte stack arrays of two
  callers. Fix commits: `b05c08e2` here; 2.0.0 lost the defect when it rewrote the queue.
- **A calendar page kept an event that was removed**, until the page or the display mode changed. Fix commits:
  `ac843f93` here; on 2.0.0 the `gui_area_clear()` in "Dashboard screen: five news articles, clear a page's
  missing second event".
- **A whitelist entry whose id or name is not a string** had its NULL `valuestring` passed to `strncpy()`.
  Fix commits: `bbeb36f8` here; 2.0.0 replaced cJSON there.

## To do

Open defects of the G1 line that nobody has fixed here yet. Whoever takes one: fix it here (the G1 line's fixes start on
1.6.7), carry it over to the new layout on 1.7.0, check whether 2.0.0 still has the code, and move the entry up
to the lists above with its fix commits.

- [ ] **A picture wider than the panel overflows two heap buffers.** `get_demo_image_source_from_flash()` and
  `get_demo_image_source()` (`src/notify/demo_image.c`; on 1.7.0 `src/ui/screens/demo_image.c`) take the width
  from the BMP header without a check. `bytes = (width + 7) / 8` bytes of each row are read into the 0x50-byte
  buffer from `malloc(0x50)`, which holds one row of at most 640 px, and `pixelto4bithex_for_flash()` /
  `pixelto4bithex()` write one panel byte for every two pixels into the 320-byte `line_buf`. A BMP wider than
  640 px overruns both. The first function is reached from the phone (a file upload to the picture area, then
  dashboard command 0x16); the app's own 576 x 136 pictures stay inside. The rows are bounded since `2fe44487`;
  the width needs the same. Found 2026-11-15 by reading the code; not reproduced. 2.0.0 has had a fix since that
  evening, for the one function it still has (`get_demo_image_source()`): "The demo picture reader refuses a BMP
  wider than the panel" refuses a width outside 1..640 before the row loop and ties the read buffer to the line
  buffer with a `BUILD_ASSERT`; it was built, not tested. What is left to do is to bring that check to both
  functions here and on 1.7.0.
