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
- **Status:** fixed on branch `fix/esb-slave-sync` (based on 1.6.7, not merged yet). The slave keeps the refused
  content sync and replays it once its own copy of the data has arrived; a newer sync supersedes it, and after
  3 s it is dropped with an error log. With the fix both images boot and the probe passes, 3 of 3 seeds.
- **Fix commits:** `345601f7` (branch `fix/esb-slave-sync`).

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
