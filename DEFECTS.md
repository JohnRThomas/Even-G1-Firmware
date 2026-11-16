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
- **Status:** open.
- **Fix commits:** none on any branch (checked 2026-11-15).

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
  or clears its panel after a reset are test issues, not part of this defect. Fix commits: none on any branch
  (checked 2026-11-15).
- **`hw_fault_touch_nak_master`:** the master resets itself when its touch controller NAKs at boot (HCI poll
  timeout, then `system_reboot_delayed`). Fix commits: `e8a8c735`, already in this branch's history: the
  ping waits for `bt_is_ready()`, uses `bt_hci_cmd_send_sync()` and reboots after three failures
  (`src/threads/threads.c:2880`). The reproduction was on the 1.6.6 image (built from `main`), which lacks
  it; 1.6.6 is released and gets no fixes. Recheck on a 1.6.7 build.

## Fixed on 2.0.0 only: found by reading its commits, not reproduced

Branch 2.0.0 fixed these in code this branch still has. Each was confirmed by reading the code here on
2026-11-15; none was reproduced in a test, and none is fixed on this branch. The 2.0.0 commits are named by
their subject (`git log 2.0.0 --grep=...`): their hashes change when 2.0.0 is rebased.

- **The notification list is indexed with "none shown".** `g_curShowMsgIdx` is 0xff while the list is empty,
  and `src/notify/notification.c` uses it as an index into the 20-slot `g_arrMsgContent` (`set_cur_message_state`,
  `mark_cur_message_read`, `set_msg_show_state`, `cur_message_show_state`, `pull_message`); slot 255 lies about
  108 KB past the array, and `set_msg_show_state(0)` writes there at every boot. `get_message_by_index()`,
  `set_msg_sync_state()`, `get_msg_sync_state()` and `parse_message_type()` take any index:
  `src/dashboard/dashboard.c:70` passes `unread_msg_num - 1` (255 for an empty list), and `src/main.c:1160`
  passes a byte of the other lens's ESB packet and copies 218 bytes to the slot. Fix on 2.0.0: "Notifications:
  no access past the message array while none is shown"; it applies here almost as it is.
- **A picture taller than the panel is copied past the row table.** `get_demo_image_source_from_flash()`
  (`src/notify/demo_image.c:134`, reached from the phone: file upload, then dashboard command 0x16) and
  `get_demo_image_source()` (line 244, production test) copy a row for every line of the BMP's height into
  `panel_buffer[y]`, a table of 200 rows. The width is not checked either: a BMP wider than 640 px overflows
  the 0x50-byte read buffer and the line buffer. The app's 576 x 136 pictures stay inside. Fix on 2.0.0: the
  row bound in "Name the frame buffer geometry and share the fade loops", for the production-test function only
  (2.0.0 deleted the other); the width check exists on no branch.
- **Audio packets are read from freed memory after a microphone stop.** `clean_dmic_msgq()`
  (`src/sensors_audio/dmic_audio.c:75`) calls `k_msgq_cleanup()`, which frees the buffer and keeps the count of
  queued messages; `send_dmic_msg()` then dequeues up to 10 stale packets from the freed block and sends them.
  Fix on 2.0.0: `k_msgq_purge()` before the cleanup, in "Speech apps as a G2 serves them".
- **A microphone start asked for while a stream winds down is dropped.** `main()` clears the request bit only
  after `dmic_stream_start()` returns (`src/main.c:1513`), and `request_dmic_stream_start()` does nothing while
  the bit is set; the phone still gets its 0xC9 answer. Fix on 2.0.0: "Microphone: an owner for the stream"
  clears the bit before the call; here that also needs a guard against a start while the stream runs
  (`src/ble/ble_proto.c:2955` asks without looking at the stop state).
- **`enqueue_bt_data()` reads 256 bytes whatever the length.** `src/ble/ble_nus.c:61` copies
  `sizeof(msg.data)`; two callers pass 3-byte stack arrays (`src/sensors_audio/dmic_audio.c:340`,
  `src/threads/threads.c:1055`). Only `len` bytes are used later. 2.0.0 lost the defect with the queue's
  rewrite ("Delete the G1 command dispatcher, its bridge and the debug console"); here it is `MIN(len, ...)`.
- **A calendar page keeps an event that was removed.** `DashBoard_Reflash()` (`src/dashboard/dashboard.c:1193`)
  returns when a page has no second event without clearing its area, so the old one stays until the page or
  the display mode changes. Fix on 2.0.0: the `gui_area_clear()` in "Dashboard screen: five news articles,
  clear a page's missing second event".
- **A whitelist entry whose id or name is not a string.** `src/notify/whitelist.c:273` and `:420` pass
  `valuestring` to `strncpy()` after checking only that the item exists; for a number it is NULL. 2.0.0
  replaced cJSON there; here it is a `cJSON_IsString()` check, as `ncs_notification.c` already has.
