# Test plan for even_g1_fw

Status: implemented (2026-11-09), uncommitted. 28 unit suites and 64 regression scenarios
with vendor references exist; [README.md](README.md) says how to run them. Sections 1 to 10
are the plan as written on 2026-11-08 and are kept as the design record; where the
implementation found the plan wrong, section 11 says what is true instead, and section 11
wins. Supersedes the separate `tests/unit/PLAN.md` and `tests/reg/PLAN.md`.

## 1. Goal

Keep the open-source build compatible with the official Even G1 app (1.6.5 APK, 1.6.x app
logs) as the stock 1.6.6 firmware is, and keep the hardware bring-up and fault handling
working, with two test layers that complement each other:

| | `tests/unit` | `tests/reg` |
|---|---|---|
| Runs on | host, Zephyr ztest on `native_sim` (32-bit), one process per suite | Renode, the full 1.6.6 image on two lenses with the virtual phone (`tools/simulator`) |
| Time | seconds for everything | about a minute per scenario; P0 set a few minutes at `-j 6` |
| Oracle | expected values written into the test by hand from the protocol notes, the app logs and the source; one behaviour per test | the vendor v1.66 image (`reference_material/firmware/even_g1_1.66.zip`): every scenario is recorded against it once and the build must match, apart from fields that legitimately differ |
| Answers | is this function or handler correct, including inputs the app never sends? | does the whole system behave like the vendor firmware for what the app does send, and does the hardware come up and fail the way it should? |
| Covers | app protocol: parsers, encoders, protocol state machines, bounds and error paths, time-based expiry with a controlled clock, persistence encoding, event encoding, link policy. Services and drivers: sensor fusion and gestures, touch controller, light sensor, fuel gauge and case state, NFC tag and NDEF, panel register sequences, GUI rendering against golden images, screen state machine, storage over a simulated flash, each driver against an emulated bus or a recorded fake | boot, pairing, display output, ESB sync between lenses, threads and timing, the app's real command order, PMIC, battery, IMU, light, mic, touch, NFC and their fault paths |
| Fails with | a named behaviour and the exact bytes that differed | a frame, a packet or a log line that differs from the recording |
| Gate | every PR, locally and in CI | nightly and before release; the P0 set on PRs once it is stable |

Rules that keep the layers complementary:

- A unit test never asserts "what 1.6.6 did". It asserts what the handler must do, with the
  expected bytes in the test. Where the notes are TODO the author derives the expectation from
  the source and the logs, and the test comment cites the evidence.
- A unit test never needs real hardware, ESB, Bluetooth or a second lens. Drivers run against
  Zephyr's emulated buses or a recorded fake, never a device. If a behaviour needs two lenses,
  a real frame on the panel or the interplay of threads over time, it is a regression scenario.
- A regression scenario does not test malformed input, buffer limits or error returns. Those
  are unit tests, where they are cheap and deterministic.
- Protocol knowledge both layers need lives once, in `tests/cases/` (section 4), so the
  packet layouts cannot drift apart.
- The 1.6.6 app logs (`reference_material/logs/even_logs/`, app 1.6.2/1.6.3 against fw 1.6.6)
  are evidence for writing tests and for the command audit, never an oracle: their hex is cut
  at about 20 bytes.

## 2. Facts the design rests on (verified 2026-11-08)

### 2.1 Host builds
- The unit tests build against the same NCS the firmware pins (`REQIURED_NCS_VERSION` in
  `CMakeLists.txt`: 2.5.1 on this tree, stock `~/ncs/v2.5.1`, toolchain bundle
  `~/ncs/toolchains/7795df4459`). `env.sh` reads the version from `CMakeLists.txt` and picks
  the bundle from `~/ncs/toolchains/toolchains.json`, so the 1.6.7 branch (NCS 2.6.0) works
  unchanged.
- Verified: both the 2.5.1 and the 2.6.0 bundles build and run ztest on 32-bit `native_sim`
  (2.6.0 also on `native_sim_64` and the `unit_testing` board). `gcc -m32` works
  (lib32-glibc installed). cJSON is available (`CONFIG_CJSON_LIB`), FFF ships with the
  testsuite (`zephyr/fff.h`), `ZTEST_RULE` exists, twister and gcov coverage work.
- The host compiler breaks under the bundles' full `LD_LIBRARY_PATH` (as in
  `ai_helpers/ncs26_env.sh`: `cc1: undefined symbol: mpfr_asinpi`, the bundle's old libmpfr).
  Host builds need `LD_LIBRARY_PATH` limited to `$TC/usr/local/lib` (the bundle's libpython)
  and `ZEPHYR_TOOLCHAIN_VARIANT=host`.
- 32-bit only: `src/include/glasses_state.h` hard-codes offsets with 43 `BUILD_ASSERT`s that
  assume 4-byte pointers (`sizeof(struct ble_context) == 0x378`), and `ble_nus.c` points rx
  buffers at `ctx + 0x394` / `ctx + 0x8d4`. `native_sim_64` fails those asserts.
- `native_sim` rather than `unit_testing`: the handlers use `k_sem`, `k_mutex`, `k_timer`,
  `k_msgq`, `k_uptime_get`, `CONTAINER_OF` on kernel objects and cJSON; a real kernel is simpler
  than stubbing it.

### 2.2 Firmware under test
- Tree is `main` at a4c16a1b, the 1.6.6 source. `build/` still holds objects from the 1.6.7
  compile; the external-symbol counts in section 5 were measured on those and are re-measured
  at the first milestone.
- Phone-facing entry: `ble_handle_rx_data(data, len, dump)` (what `ble_work_thread` calls per
  packet) -> `spec_ble_command_hook` (`#` strings) -> `ble_dispatch_raw_packet` ->
  `ble_process_req_dispatch` (PUT 0x01..0x27, GET 0x29..0x45, POST 0x47..0x56, report
  0xF1..0xF6) -> handlers, which reply through the function pointer `ctx->write` and do the
  lens-local work through `spim_transfer` = `master_process_put_req` in `threads/ble_req.c`.
- Limits worth testing: `MSG_TOTAL_NUM 20` notifications (`g_arrMsgContent[10..19]` is the
  push queue), `struct app_whitelist` 0x15e2 bytes, `MULTI_PACKET_BUF_SIZE 0x204`, text packet
  buffer 0x158, `struct notif_msg` 0x1b4 with 31/255-byte string fields, overview map 0x1210,
  panoramic map 0x40d0, debug queue 20 x 200 bytes, `BLE_TX_BUF_SIZE 0x2b8`, `0x3E` reply
  286 bytes (needs MTU >= 289).
- `0x3E` returns `3E C9` followed by the raw `struct bp` usage counters; the notes' "JSON
  payload" is wrong. Event `0xF5 0x12` carries the panel brightness level
  (`deal_event_to_phone`), not a long press as the notes say.
- `G1_LOG` expands inline to `printk()`/`ble_printk()` gated on `LOG_LEVEL` and `BLE_DEBUG`,
  both in linked code, so logging needs no fake.

### 2.3 Simulator
- Python standard library only (pytest is not installed; the simulator has the same rule).
  Python 3.14 on the dev machine.
- `g1sim.py` has no feedback loop: everything is pre-scheduled with `--execute` (before
  start) and `--at 'T CMD'` (at emulated time T). A test is a *timeline*, run to completion;
  assertions run afterwards over the captured Renode log and frame streams.
- Renode log lines on stdout carry the firmware UART of both cores of both lenses (`g1/uart0`,
  `g1/uart_net`, `g1_slave/uart0`, `g1_slave/uart_net`), the virtual phone's `rx <hex>` /
  `tx <hex>` lines with the emulated time, and model warnings.
- `g1sim.py` hard-codes the flash files `data/g1_extstore_{left,right}.bin` and `flock`s
  them: one simulator per directory, and state persists between runs. The harness therefore
  copies `tools/simulator` (without `.renode/` and `data/*.bin`) into a scratch directory per
  test and passes `--renode` to the installed Renode. That gives each test factory-fresh
  seeded flash and allows parallel runs.
- The phone must come up late. `--phone` from boot makes the master reboot at ~8 s ("sync to
  slave failed"). The harness instead passes `--execute 'emulation SetGlobalQuantum
  "0.00005"'` (g1sim's `PHONE_QUANTUM`, which g1sim only sets itself with `--phone`) and
  `--at '12 vcentral Enabled true'` plus the `slave:` twin. Packets given with `SendPacket`
  before the phone is paired are queued and sent once it is, so a timeline can queue the whole
  bring-up at t = 12 s.
- Touch is ignored until the firmware believes the glasses are worn: play the IMU gesture
  `don` first. A battery below 100 % that does not change for 120 s reboots the lens
  (stuck-gauge check). Lenses are labelled master/slave, never left/right.
- Traps: `g1sim.py` exits 0 when a C# model fails to compile (grep the log for `error CS`);
  a monitor error drops Renode to its prompt and hangs (`stdin=/dev/null` and a hard timeout);
  kill only our own child process, never `pkill renode` (other sessions run the simulator).
- Model knobs available today: `npm1300 BatteryVoltageMilliVolts / BatteryCurrentMilliAmps /
  BatteryTemperatureCelsius / VbusConnected / FaultNak / InjectChargerError`,
  `lsm6dso AccelerationX/Y/Z, AngularRateX/Y/Z, PlayGesture, StopGesture, FaultNak,
  FaultWrongId`, `opt3001 Lux, FaultNak, FaultWrongId, FaultConversionDelay`, touch
  `Press/Release/Tap, FaultNak, ConfigWriteCount, CommitWritten, MagicWritten, EventsArmed`,
  `st25dv RfField, RfPutMailboxMessage, ProgramNdefMessage, FaultNak, FaultWrongId`,
  `pdm ConfigureSilence / ConfigureConstant / ConfigureSine / SetWavFile`,
  `saadc SetAnalogInput`, display `FaultWrongId, FrameCounter, GetJournal`.

### 2.4 Firmware change made for testability (done 2026-11-08, uncommitted)
The 30 s phone-silence drop was inline in the monitor loop of `threads.c`. It is now
`ble_drop_silent_phone(state, conn, now_ms)` in `src/ble/phone_silence.c` (header
`phone_silence.h`, `PHONE_SILENCE_MS 30000`), called once a second from the same place with
`k_uptime_get()`. Behaviour is unchanged: Android only, not in DFU mode (`work_mode 1`),
wrapping 32-bit subtraction on `last_rx_time`, `last_rx_time` refreshed on a drop,
`bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN)`. The 1.6.7 branch disables this
check (`&& false`); with the extraction that becomes a one-line policy change covered by the
`link` unit suite instead of a comment in a thread loop. This is the only firmware change the
plan requires; one more is allowed if needed (section 5, static state reset hook).

## 3. Layout

```
tests/
  PLAN.md                     this file
  README.md                   how to run both layers; replaces the TODO in the top-level README
  cases/                      protocol packets shared by both layers (section 4)
    README.md
    <cmd>_<case>.hex          one packet per file, `#` comment lines naming the source
  unit/
    env.sh                    toolchain env for host builds (the LD_LIBRARY_PATH fix)
    run.sh                    west twister -T tests/unit -p native_sim --inline-logs [-s suite]
                              [--coverage]
    common/
      CMakeLists.txt          g1_unit_common interface library: include dirs, harness, fakes
      harness.c/.h            fake GlassesState allocated like main.c init_context(), fake
                              ble_context whose write() captures frames, frame queue and asserts
                              (expect_frame(hex), expect_no_frame()), vector loader, controlled
                              clock (set_date / wall clock / uptime), reset
      fakes_display.c         exit_running_task, display_DelayClose, update_persist_task_status,
                              screen helpers (record calls)
      fakes_esb.c             Send*ToSlave, sync_to_slave, esb_* counters (record calls)
      fakes_storage.c         RAM-backed flash_settings_read / flash_settings_write_and_verify,
                              storage_commit_request, flash_ops_sem, QSPI read for file upload
      fakes_bt.c              bt_start, bt_unpair, bt_conn_disconnect, stop_ble_advertising,
                              get_current_conn, ancs_main, set_ancs_enable
      fakes_audio.c           dmic_*, requestAudioInfoToApp, sendAudioStreamFileToApp,
                              mic_transm_sem
      fakes_misc.c            get_pt_*, system_reboot_delayed, setEraseDFU, change_work_mode,
                              opt3007_get_max_lux, imu_pitch_x100, LOG_LEVEL, CURRENT_LANGUAGE,
                              JDB_PANEL_ID, net_build_time, gui_*, panel set_brightness_cb
      fakes_nrfx.c            nrfx_spim_* (records SPI transactions for the panel suite),
                              nrfx_pdm_* / nrf_pdm_gain_set, nrf_fuel_gauge_init/process (scripted SoC)
      fakes_ipc.c             ipc_service_* and ESB send (record packets); bt_* as in fakes_bt.c
      boards/native_sim.overlay
                              devicetree for the driver suites: i2c1 = zephyr,i2c-emul-controller
                              with the chip emulators below, gpio0/gpio1 = zephyr,gpio-emul,
                              mx25r64 = zephyr,sim-flash, adc = zephyr,adc-emul, pmic_wdt =
                              zephyr,counter-watchdog, lsm6dso / pmic_charger = fake sensor nodes
      emul/
        aw9320x_emul.c        register map + ISP/flash protocol of the touch controller
        st25dv_emul.c         user/system areas, dynamic registers, mailbox, GPO, password session
        opt3007_emul.c        OPT3001 register file, result encoding, conversion delay
        fake_imu.c            sensor driver labelled lsm6dso: scripted accel/gyro samples, records
                              attr_set (ODR per mode)
        fake_charger.c        sensor driver for the nPM1300 charger node: voltage/current/temp/status
    tools/
      audit_commands.py       reads the 1.6.6 app logs, lists every command id and response
                              shape seen, cross-checks tests/cases and tests/unit for a vector
                              and a test per id
    <suite>/                  one twister test app per area (sections 5 and 6)
      CMakeLists.txt  prj.conf  testcase.yaml  src/*.c
      golden/                 (gui only) reference PBM renders, reviewed by eye once, then pinned
  reg/
    README.md                 how to run
    run.py                    CLI: discover scenarios, run them (-j N), --firmware, --renode,
                              --record-ref, --update-ref, --keep (keep scratch dirs),
                              --repeat N (flakiness check), --junit out.xml, -k pattern;
                              exit 1 on any failure
    app_sequence.md           the app's connect / bring-up sequence as extracted from the APK
    g1reg/
      sim.py                  copy the simulator into a scratch dir, turn a Timeline into g1sim
                              argv, run with timeout, capture stdout, collect frames
      timeline.py             Timeline: at(t, lens, action) -> --execute/--at lines. Actions:
                              phone.enable(), phone.send(pkt), phone.monitor("Disconnect"),
                              touch.tap()/press()/release(), imu.gesture("don"),
                              imu.set(ax, ay, az), pmic.set(prop, value), light.lux(v),
                              nfc.field(on)/mailbox(hex), pdm.sine()/silence(), monitor(cmd)
      log.py                  parse the Renode log: UART lines per lens (regex from
                              ai_helpers/sim_ab_compare.py), phone packets (time, lens, dir,
                              bytes), model lines, reboots ("watch dog reset", asserts),
                              "error CS"
      proto.py                G1 packet builders and response decoders (section 7.2); builders
                              are checked against tests/cases
      frames.py               frame-stream reader and predicates (section 7.1)
      ppm.py                  PPM/PNG read/write, lit-pixel count, region crop, compare
      check.py                assertion helpers that collect failures with context (lens, time
                              window, packet, frame) instead of raising
    scenarios/
      test_<area>.py          one module per area; each defines one or more Scenario objects
    ref/<scenario>/           recorded reference data: packets.json, *.ppm frames, log markers;
                              written by --record-ref against the vendor image
```

Regression defaults: firmware `dfu_application_<MAJOR>.<MINOR>.<PATCH>.zip` from `VERSION`,
then `build/zephyr/dfu_application.zip`; Renode `tools/simulator/.renode/renode`, then
`$RENODE`, then `PATH`. A Scenario is: name, `seconds`, `build(tl: Timeline)` that schedules
the actions, and `check(run)` that asserts over `run.log`, `run.packets`, `run.frames[lens]`,
`run.ref`. Scenarios never sleep or poll; they describe a timeline and then read the result.

## 4. Shared vectors (`tests/cases/`)

One hand-written packet per file (`<cmd>_<case>.hex`: hex bytes plus `#` comment lines naming
the source: notes section, log line, or source file). Examples: `0x06_time_weather.hex`,
`0x4b_gadgetbridge_chunk1.hex`, `0x1e_quicknote_add.hex`, `0x0a_trip_status.hex`,
`0x15_bitmap_first_packet.hex`.

- `tests/unit` loads them through the harness and feeds them to the handlers.
- `tests/reg/g1reg/proto.py` builders are checked against the same files (a stdlib `unittest`
  that builds each packet and compares), and scenarios may send them verbatim.
- `tests/reg/app_sequence.md` (extracted from the APK, section 8 step 1) decides which vectors
  exist and in what order the scenarios send them; `tests/unit/tools/audit_commands.py` checks
  that every command seen in the 1.6.6 logs has at least one vector and one unit test.

Vectors are specifications, not recordings: when a byte is in doubt the file says where it came
from, and the vendor-image recordings in `tests/reg/ref` settle it.

## 5. Unit layer: app protocol (`tests/unit`)

Firmware linked into the suites (real code under test): `ble/ble_proto.c`,
`ble/phone_silence.c`, `threads/ble_req.c`, `notify/notification.c`,
`notify/ncs_notification.c`, `notify/whitelist.c`, `utils/common_utils.c`, `utils/md5.c`,
`utils/burial_point.c`, `storage/settings_records.c`, `storage/setting_store.c`,
`storage/quicknote_store.c`, `storage/file_storage.c` (crc32 and queue only). Everything else
is a fake. Measured external symbols: `ble_proto.c` ~117 (display / task control, ESB,
storage, BT, audio, production test, sensors, ~15 globals), `ble_req.c` ~20,
`notification.c` ~15, `whitelist.c` 5; all covered by the fake files in section 3.

Static state inside `ble_proto.c` (chunk counters, `pack_offset`, `msg_pack_id`,
`multi_packet_*`, `dmic_seq`, `last_ble_cmd`) must be reset between tests. First through the
protocol itself (chunk index 0 resets reassembly); if that is not enough, one
`#ifdef CONFIG_ZTEST void ble_proto_test_reset(void)` in `ble_proto.c` is the one further
firmware change this plan allows.

Where a function is reachable without the dispatcher (`master_process_put_req`,
`deal_event_to_phone`, `ble_drop_silent_phone`, `parse_receiver_*_pkcs7`,
`parse_ncs_notification`, `parse_app_white_list_json`, `convert_app_whitelist_to_json`, the
queues, the stores), tests call it directly with the smallest state that makes it run. The
dispatcher path is used only for tests about dispatch, headers and reply framing.

Test names state the behaviour: `ZTEST(proto_session, test_0x39_running_app_echoes_request_plus_zero)`.
Every suite has a `ZTEST_RULE` that resets the harness, the fakes and the static state.

### util (no state)
- `crc16_usb` / `crc16_generic` with published check values; `crc32` as used by Bitmap Show
  (0x16) over address + data; `rle_decode` incl. zero-length and truncated input;
  `init_burial_point_date` for leap days, year boundaries, 2038 wrap; `get_weekday_name`;
  `format_float_2dp` rounding and negatives; `uint32_to_little_endian`;
  `accumulate_elapsed_seconds` restart semantics; `mbedtls_md5` RFC 1321 vectors.

### pkcs7 (reassembly and framing)
- `parse_receiver_pack_pkcs7` / `parse_receiver_msg_pack_pkcs7`: in-order chunks -> `CB` then
  `C9`; index 0 resets the offset and command; command change mid-sequence -> `CA`;
  `req_len < 3` -> `CA`; NULL arguments; a chunk that would overrun the destination; a
  duplicated chunk index.
- `subcontracing_send_data_pkcs7`: lengths 0, 1, 16, 17, 18, 34, 180 -> number of 20-byte
  frames, header bytes, 17-byte blocks, PKCS#7 pad values, full pad block when the length is a
  multiple of 17.

### json (parsers and encoders)
- `parse_ncs_notification`: the official app payload and the Gadgetbridge payload from the
  notes; truncation at 31/255; missing keys leave zeros; `msg_id` and `action` types;
  `com.android.phone_incall` sets `start_show_time`; UTF-8 titles (from the 2025_11_22 unicode
  log); invalid JSON and a missing `ncs_notification` node leave the message untouched.
- `parse_app_white_list_json` -> `convert_app_whitelist_to_json` round trip; missing
  `call_enable` / `msg_enable` -> 0 and nothing stored; more apps than the struct holds;
  `is_on_whitelist_by_identifier` exact match and the id/name heuristics;
  `is_the_same_whitelist_app`; `is_app_name_same`.

### burial (usage counters)
- `utils/burial_point.c` with the controlled clock: enter/exit wear, dashboard and
  notification accumulate the right milliseconds; exit without enter; day index rollover;
  `burial_point_record_info_init` zeroes everything; `0x3E` copies the struct verbatim.

### proto_dispatch
- Range routing to PUT/GET/POST/report; 0x00, 0x28, 0x46, 0x57..0xF0, 0xF7..0xFF -> `"NN"`;
  header fields (`source` = 1, `len`); reply framing (20-byte zero-padded frames);
  `#c` -> unpair request; `#1@title@msg` -> synthetic notification through the real 0x4B
  path; `#2@1`/`#2@0` -> head up/down; `#t` reply starts with `net build time`; an
  unterminated `#` string of 255 bytes does not overrun.

### proto_session (per-connection commands, each as master and as slave where it matters)
- 0x4D MTU: accepted values, reply `C9`, session flag set.
- 0x2C device info: sub 1 -> `phone_is_ios` 0, sub 2 -> 1, other -> unchanged; reply layout
  `2c 66 battL battR ... version bytes` taken from `VERSION` through the same macros.
- 0x37 uptime: little-endian seconds from the controlled clock, flag byte.
- 0x39 running app: echo plus one zero byte; 0x22 status request.
- 0x2B silent mode get: `69`, `0C`/`0A`, state code for each wear/case state.
- 0x29 brightness get (`65`, level, auto) after 0x01 set; 0x01 out-of-range level.
- 0x32 / 0x0B head-up angle set and read back; angle > 60 rejected.
- 0x3A / 0x27 wear detection; 0x3B raster config; 0x3F / 0x26 hardware sub-commands 1..8
  incl. the height/depth preview-then-commit rule and an unknown sub-command.
- 0x3D language: echo, `upgradeAppLanguageInfoToFlash` called,
  `SendSystemLanguageInfoToSlave` on master only; unknown language id.
- 0x2D MACs, 0x33 / 0x34 serial numbers from the settings store, 0x35 / 0x36 ESB channel and
  count, 0x38 ANCS enable, 0x3C / 0x4F notification auto display (timeout 0 and 255).
- 0x03 silent mode: `0C`/`0A`, invalid value -> `CA`, no change -> no slave notify.
- 0x05 debug control, 0x08 head-up action (local 3 / global 4, unknown action), 0x0E mic (fake
  dmic start/stop called), 0x10 calibration sub 1 clear / sub 2 set / sub 3 reject (notes
  transcript `10 05 00 04 01` -> `10 06 00 04 01 c9`), 0x50 dashboard lock echo and timer,
  0x17 erase DFU (fake `setEraseDFU`), 0x47 unpair (fake `bt_unpair`), 0x14 ANCS enable.
- Length errors: every PUT that checks `hdr->len` against the embedded length gets a mismatched
  packet -> error reply, state unchanged.

### dashboard (0x06 payload handling, not rendering)
- sub 1 time + weather: `set_wall_clock_ms`, `dashboard_ts` fields (icon, temperature, 32- and
  64-bit stamps), date split, sequence echo, length mismatch -> `PUT_RSP(5, 1)`.
- sub 6 pane mode: stored, `upgradeDashboardStartupModeInfoToFlash`,
  `SendDashBoardStartupModeInfoToSlave` on master only; invalid mode/pane ids.
- sub 3 calendar: 1-based chunks -> `schedule_items[8]`, empty strings, a 9th event, strings at
  and over the field sizes (0x41/0x21/0x41), per-chunk ack bytes, out-of-order chunk.
- sub 4 stock / sub 5 news: 16-bit count/index, `stock_items[4]` / `news_items[4]` fields,
  image length bound (0x75e), 5th item.
- sub 7 canvas: full 5032 / dual 6392 background sizes, the 32x32 icon with x/y, one byte too
  many, chunk count mismatch.

### notifications (queue semantics)
- 0x4B: two and three chunks -> `C9` per chunk and the message in the queue (`push_message`,
  `count_unread_messages`, `find_push_message_by_uid`); chunk count mismatch; duplicate
  `msg_id`; whitelist filtering (`call_enable`, `msg_enable`, app list); 21st message when the
  queue is full; `0x36` count.
- 0x4C clear by id (big-endian as the app sends it); unknown id.
- `clear_timeout_message` and `get_msg_stay_time` with the controlled clock, per message type;
  `confirm_message`, `mark_cur_message_read`, `parse_message_type`.
- 0x04 whitelist set (180-byte chunks) -> RAM flash fake -> `0x2E` reads it back ->
  `load_app_white_list_from_flash` after a simulated reboot.
- ANCS entry: `post_notification_cmd_process` with `source` 2/4 forwards the struct locally
  and sends nothing to the phone.

### features (payload assembly for the screens)
- 0x4E text: chunk assembly into `dash_buf` (header nibbles, char position, scroll %, page
  count), `0x60`/`0x70` type codes, deferred ack via `deal_event_to_phone(0xf2)`, a chunk that
  would exceed the text buffer (0x158) or `dash_buf`.
- 0x0D / 0x0F translate text and 0x1C control (languages, start/pause/unknown).
- 0x09 / 0x24 / 0x25 teleprompter: set text, position, update, exit, suspend; position echo;
  `struct teleprompter_info` fields.
- 0x1E quick note (notes transcript `1e 10 00 29 03 01 00 01 00 03 00 01 00 01 00 00` ->
  `1e 10 00 29 03 01 00 01 00 00`), 0x51 update task, `quicknote_store` queue and flash round
  trip, title at 0x28 chars, more notes than slots.
- 0x0A navigation: init, trip status (icon, x/y, five NUL-terminated strings, a missing
  terminator), overview map chunks into `nav_overview_map_buf` (0x1210) and panoramic chunks
  into `panoramic_map_buf` (0x40d0) with one-over bounds, sync sequence +2 and wrap, exit,
  arrived, `nav_app_sync_count` when the phone stops syncing.
- 0x15 / 0x20 / 0x16 / 0x18 bitmap: 194-byte packets, address `00 1c 00 00` in the first
  packet only, `20 0d 0e`, CRC32 over address + data against the RAM QSPI fake, wrong CRC ->
  `CA`, out-of-order sequence byte.
- 0x1F onboarding sub-command order (fake `onboarding_ble_process` call order).

### events (glasses -> phone encoding)
- `deal_event_to_phone`: the whole 0xF5 table; battery mapping 0x5d..0x60 -> 0x5e..0x63 with
  `battery_soc_flag`, > 0x60 -> 0x64; `0x12` carries the brightness level; case events
  0x0E/0x0F via `get_pt_level*`; 0xf0/0xf1/0xf2 deferred acks reset their counters.
- `send_message_count_to_app` / `sync_dashboard_key_event_to_app`: the two 0x22 frames
  (`22 0A ...` head up, `22 08 ...` tap) for each dashboard mode / pane / page.
- Debug channel: `ble_printk` -> queue (20 deep, 200 bytes, overflow drops) ->
  `send_debug_msg` emits `F4` + NUL-terminated text.
- `send_dmic_msg`: `F1` sequence increments and restarts.

### persistence (encoding of the stores, over the RAM flash fake)
- `save_sys_settings` / `load_sys_setting` and user settings round trip; `valid` flag handling;
  a corrupt record; `reset_all_usr_data` clears the right records and calls `bt_unpair` /
  quick note delete; `clear_hardware_settings`; `update_burial_point_to_flash` /
  `load_burial_point`.
- `setting_store` / `quicknote_store` queues: handlers drain in order, `flash_ops_sem` taken,
  `storage_commit_request` arguments.

### link (phone-silence policy, `ble_drop_silent_phone`)
- No connection -> false, nothing called. iOS -> never drops. DFU mode (`work_mode 1`) -> never
  drops. Android, 30 000 ms since `last_rx_time` -> false; 30 001 ms -> true,
  `bt_conn_disconnect` called once with `BT_HCI_ERR_REMOTE_USER_TERM_CONN`, `last_rx_time`
  set to now so the next call within 30 s is false again. `last_rx_time` near the 32-bit wrap.
  Any rx refreshing `last_rx_time` (via the NUS callback in `tests/reg`; here by setting the
  field) resets the window.

## 6. Unit layer: services and drivers (`tests/unit`)

Internal code that never sees the phone but can run entirely inside ztest. The same harness
and `run.sh`; the difference is how the hardware is replaced. Three tiers, chosen per module
from the API survey (`i2c_*`, `gpio_*`, `spi_*`, `nrfx_*`, `sensor_*`, flash, kernel):

| Tier | Replacement | Modules |
|---|---|---|
| T0 pure | none, call the function | `ahrs/ahrs.c` (Mahony), `fonts/font_bitmap.c`, `gui/gui.c` + `gui_fonts.c` into a RAM framebuffer, `gui/resource_manager.c`, `panel_display/panel_fb.c`, `threads/task_status.c`, `sensors_audio/charger_box.c` state, `nfc/nfc_wlc.c` NDEF codec, `opt3007.c` `als_lux_to_level`, `sensors_audio/battery_model.inc`, `production_test/serial_port.c`, `pt_data.c`, `pt_comm.c` framing |
| T1 Zephyr emulated devices | `boards/native_sim.overlay` gives the firmware's devicetree labels emulator backends: `i2c1` -> `i2c_emul` with chip emulators (`EMUL_DT_DEFINE`) in `common/emul/`, `gpio0`/`gpio1` -> `gpio_emul`, `mx25r64` -> `flash_simulator`, ADC -> `adc_emul`, `pmic_wdt` -> `wdt_counter`, `lsm6dso` and `pmic_charger` -> fake sensor drivers | `aw9320x/`, `nfc/st25dv.c`, `nfc/eeprom_st25dv.c`, `nfc/nfc_wlc.c` field/charge logic, `sensors_audio/opt3007.c`, `button/button.c`, `sensors_audio/ext_flash.c`, `storage/flash_settings.c`, `storage/file_storage.c`, `imu/imu_fusion.c`, `sensors_audio/fuel_gauge.c`, `threads/watchdog.c` |
| T2 FFF fakes | nRF-only code with no host build: `nrfx_spim` (`spim_spis/spim.c`), `nrfx_pdm` / `dmic` (`dmic_audio.c`), `nrf_fuel_gauge` (nrfxlib, Arm binaries only), `ipc_service`, ESB, `bt_*`, MPSL | `panel_display/*` through the recorded SPI transactions, `sensors_audio/dmic_audio.c`, `ipc/ipc_host.c`, `display/proxy_thread.c` |

Verified in NCS 2.5.1: `drivers/i2c/i2c_emul.c`, `drivers/spi/spi_emul.c`,
`drivers/gpio/gpio_emul.c`, `drivers/adc/adc_emul.c`, `drivers/flash/flash_simulator.c`,
`drivers/eeprom/eeprom_simulator.c`, `drivers/watchdog/wdt_counter.c`, `subsys/emul/emul.c`,
sensor emulator examples (`bmi160`, `icm42688`, `akm09918c`) to copy the pattern from. Flash
access in the firmware already goes through `state->flash_read/write/erase` function pointers
set by `ext_flash_api_init()`, so storage code runs on a RAM image without any change and
`ext_flash.c` itself is tested on `flash_simulator`.

Static functions (`imu_head_gesture`, `imu_motion_detect`, `als_lux_to_level`,
`read_sensors`, `process_for_*` in `message_task.c`): the test translation unit `#include`s the
`.c` file, which is the usual ztest way to reach file-local code and needs no firmware change.

### ahrs (T0)
- `Mahony_updateIMU` with gravity only and zero rates converges to the known roll/pitch for a
  set of orientations (flat, 30° nose-up, 90° roll) within N iterations; yaw does not drift
  without a magnetometer; `Mahony_invSqrt` accuracy; `Mahony_deltatUpdate` and the
  Kp/Ki effect on convergence speed; quaternion stays normalised over 10 000 steps.

### imu (T1: fake `lsm6dso` sensor driver + `imu_fusion.c` included)
- `update_head_up_thresholds` for angles 0x00..0x3C and the level byte from `0x0B`.
- `imu_head_gesture`: pitch rising through the threshold -> head-up (dashboard command, sem,
  `last_ble_cmd` for `F5 02`), falling back -> head-down `F5 03`, hysteresis band, no repeat
  while held, `imu.base` calibration offset from `0x10` applied.
- `imu_motion_detect`: still vs moving thresholds, `dof3_enable` (anti-shake) effect, worn /
  not-worn transitions (`F5 06/07`) from orientation and the wear-detection flag.
- `update_imu_mode` / `imu_fusion_set`: the fake records `sensor_attr_set` ODR per mode;
  `imu_fusion_init` on a not-ready device -> error path (the 1.6.6 "unpowered at boot" case).
- One pass of the thread body with scripted samples (fetch -> channel_get -> Mahony ->
  gesture) produces the same events as the direct calls.

### touch (T1: `aw9320x_emul`)
- Init sequence against the emulator: chip id read, soft reset, parameter load,
  `aw9320x_check_sum`, mode set/get; wrong chip id and I2C NAK -> error paths and retries.
- Protocol framing (pure): `get_pack_checksum`, `dri_to_soc_pack_send` /
  `soc_to_dri_pack_parse` round trip, `aw9320x_fw_version_cmp` ordering.
- Firmware update state machine (`aw9320x_fw_update`) against the emulator answering ack and
  init-complete interrupts: erase sector, cyclic write, checksum, online command; a NAK in the
  middle -> `aw9320x_update_err_handle` path; version equal -> no update.
- `aw9320x_get_irq_stat` -> `key_event_type` mapping for the gesture codes the chip reports
  (single / double / triple tap, long press hold and release), feeding the key-event thread
  the same way `threads.c` does.

### buttons_gpio (T1: `gpio_emul`)
- `gpio_init` configures each pin with the expected direction, pull and interrupt flags
  (read back through the emul API); `button1_pressed` / `button2_pressed` callbacks on edges;
  `get_device_hw_id` from the strap pins for each id; power helpers (`panel_gpio_enable`,
  `touch_power_on/off`, `nfc_lpd_on/off`, `reset_pmic_on/off`) toggle exactly their line;
  `button_reinit` idempotence; `get_sw0_irq_level`.

### light (T1: `opt3007_emul`)
- `opt3007_chip_init`: manufacturer/device id check (bad id -> the `[opt3007 init] fail`
  path the reg **hw_fault** scenario looks for), configuration register value written.
- `opt3001_reg_read/write/update` encoding; `opt3007_read` converts exponent/mantissa results
  to lux for the datasheet examples and the conversion-not-ready case;
  `als_lux_to_level` at every boundary; `opt3007_get_max_lux` with the lux bases from the
  settings; `enable/disable_power_for_panel` through the regulator fake.

### power (T1 fake charger sensor + T2 `nrf_fuel_gauge` fake; T0 for the rest)
- `fuel_gauge_update`: charger channels -> `nrf_fuel_gauge_process(voltage, current, temp,
  dt)` arguments and delta-time computation, `is_old_board`, SoC -> `battery_left` and the
  `F5 0A` event hook, init failure path.
- `battery_model.inc`: 201-point tables, OCV monotonic in SoC, parameter array lengths.
- `charger_box.c`: `set_box_status` transitions for lid open / closed / charging / out,
  `is_in_box`, `is_box_lid_closed`, `is_box_charging`, `get_box_status_by_type`,
  `change_termination_voltage` register value, `enable_charger` sequencing.

### nfc (T1: `st25dv_emul` + `adc_emul`; T0 NDEF)
- `eeprom_st25dv_*`: 16-bit address encoding, user vs system I2C device addresses, mailbox
  RAM read/write, `eeprom_st25dv_lock_timeout`, lock/unlock, password presentation sequence,
  GPO configuration, UID / IC revision / memory size parsing; NAK -> error.
- NDEF codec (pure): record header encode/decode (TNF, SR, IL, MB/ME), payload length
  encodings, `ndefRtdWlcCapability` and `ndefRtdWlcStatusInfo` records byte-exact against the
  NFC Forum WLC examples, message append/encode/decode round trip, Type 5 CC file and TLV
  write, `nfc_is_tag_type_ok`.
- Field and charge logic: `nfc_field_detected` / `nfc_read_field_mv` through `adc_emul`
  voltages, `wlc_update_field_state` transitions, `nfc_charge_update_state`,
  `nfc_tick_elapsed` with the controlled clock, case pt command 0x13 (format in `pt_comm.c`)
  from the mailbox -> `isInbox` / `isInCharge` and the `EVENT_STATE_CHARGING` hook.

### panel (T2 `nrfx_spim` fake recording transactions; T0 `panel_fb.c`)
- `panel_init` emits the opcode sequence byte-exact (0x06, 0x01, 0x31, 0x36, 0x46, ...);
  this is the expectation the reg **hw_init** journal check uses.
- `wr_lum_reg` / `wr_cur_reg` / `wr_offset_reg` / `wr_status_reg` encodings;
  `panel_set_brightness_level` and `set_brightness_to_panel_reg_in_running` level 0..0x2A ->
  LUM/CUR register pair; `display_image` window parameters; `panel_suspend/off/resume/on`
  sequences; `jbd_clear_cache_sync` waits on the semaphore.
- `panel_fb.c`: `copy_to_frame_buffer`, `or_to_frame_buffer`, `copy_frame_buffer_rows`,
  `_clean_fb_data` row/column maths at the edges, `update_brightness_level_for_jdb_panel`.

### gui (T0, RAM framebuffer, golden images)
- `gui_utf_draw`, `gui_utf_Wordwrap_draw`, `gui_utf_draw_truncate`, `_middle`,
  `_align_right`, `_dark_light_split`, `_darkword_by_lines`, `_scroll_line` with the real
  fonts into the 640x200 buffer, compared with PBM goldens in `gui/golden/` (generated once,
  reviewed, pinned); ASCII, Chinese, mixed, empty string, string wider than the box.
- `gui_clock_draw` 12 h / 24 h, `gui_verticalLine_process_bar`,
  `gui_horizontal_percentage_bar`, `gui_bitmap_draw` / `gui_1bit_bitmap_override` /
  `gui_bitmps_merge_draw` at the buffer edges, `gui_screen_fade_out` mask, `gui_font_kerning`
  pairs, `gui_screen_x_offset` / `y_offset` from the raster config.
- `font_bitmap.c`: `utf8_decode_char` for 1..4-byte sequences and invalid bytes,
  `utf8_to_unicode_buf` truncation, `expand_1bpp_to_4bpp`, glyph lookup for ASCII, Chinese
  and a missing glyph; `resource_manager.c` lookups and `weather_icon_to_bitmap` for ids
  0..0x11 (the notes' icon table).

### canvas_position (T0 + the panel's SPI bus replaced by a 640x480 panel image)
- Where the 576x136 canvas lands on the panel for the 0x26 sub 2 settings, through
  `cal_panel_canvas_coord`, `gui_screen_x_offset` / `y_offset` and the real frame flush:
  up / down, the 200-row frame from panel row 0 (height 8) to rows 280..479 (height 0) in
  35-row steps; in / out, each depth gear's shift, equal and opposite on master and slave,
  none at gear 3; the canvas whole on the panel for every height x depth x calibration
  extreme on both lenses; the preview page (`ui_raster_height_task`) moving it there.

### screen_state (T0/T1: `message_task.c` included, `task_status.c`, `system_state.c`)
- `screen_task_dispatch`: for each `process_for_*` state the transitions on head up/down,
  taps, notification arrival, timeouts (controlled clock) and BLE flags, with the reason
  string; dashboard lock bits; `reset_dash_buf`.
- `is_persist_task_active`, `update_persist_task_status*`, `update_temp_task_status`,
  `task_uses_mic`, `is_idle`, `task_status_lock`.
- `system_state.c`: `trigger_screen_state_change` / `trigger_imu_state_change` reference
  counting and the order of calls into the fakes on `global_system_suspend` / `resume`.

### display_threads (T1 real kernel objects)
- `display_thread`: queued events -> `ui_task_handler` dispatch, `display_DelayClose` timer
  expiry closes the screen, `set_display_wait_ms`, priority boost/restore, `display_reflash`
  coalescing.
- `proxy_thread`: `send_response_data_to_msgqueue` / `_to_ble` framing, every
  `Send*ToSlave` packet byte-exact against `struct esb_pkt` (0x16 bytes), queue full.

### storage_drivers (T1 `flash_simulator`)
- `ext_flash.c`: read/write/erase through the Zephyr flash API with alignment and semaphore,
  init on a missing device.
- `flash_settings.c`: `flash_settings_write_and_verify` sector read-modify-write (erase 4096,
  write, read back, retry), `flash_settings_read`, `calc_flash_crc`, `write_whitelist_to_flash`,
  `write_font`, `sett_handler` / `local_store_*` over the settings subsystem on NVS.
- `file_storage.c`: queue, `try_to_save_file`, `storage_commit_request` ordering.

### audio (T2 `nrfx_pdm` fake; T0 `audio_stream.c`)
- `audio_stream.c`: block allocation and in-use flags, cache queue, start/stop/delete record
  lifecycle, `request_dmic_stream_start`.
- `dmic_audio.c`: configure parameters (clock, gain 0x40 after configure, channels), buffer
  rotation, start/stop/pause state, LC3 encode call sequence (liblc3 is portable, so the real
  encoder can run on the host and the `F1` payload size is checked).

### ipc_watchdog (T2 `ipc_service` fake; T1 `wdt_counter`)
- `ipc_host.c`: bound / receive callbacks route to the registered callback,
  `global_ipc_service_send` framing and the error when the endpoint is not bound.
- `watchdog.c`: `init_watchdog` options, `watchdog_feed`, `watchdog_disable`,
  `config_watchdog_wait_reset`.

### production_test (T0)
- `read_serial_data` framing and `serial_args_invalid`; `process_pt_data` parsing for the
  commands the factory tool sends; `comm_write` / `comm_read` mailbox encoding shared with
  the NFC case command.

## 7. Regression layer (`tests/reg`)

### 7.1 Frame stream
Timed captures (`--frame` at one instant) are replaced by a recording of every frame.

Simulator change (model `JBD_Display.cs`, where `FrameCounter++` happens after a completed
pixel-window flush, plus one g1sim flag):
- `RecordFrames "path"` / `StopRecording` on the display peripheral. After every completed
  pixel-window flush one line is appended:
  `<virtual_time_s> <frame#> <x> <y> <w> <h> <sha1> <deflate+base64 framebuffer>`. The
  framebuffer is the full 640x480 4-bit buffer (153 600 bytes); deflate
  (`System.IO.Compression`) keeps mostly-black frames at a few KB. If the sha1 equals the
  previous line's, the line is `<time> <frame#> same`. `DumpFrame` stays.
- `g1sim.py --frames DIR` starts recording on both lenses into `DIR/master.frames` and
  `DIR/slave.frames` (works with or without `--seconds`). The harness can also issue the
  monitor command itself via `--execute`.

Developed in a private copy, installed with atomic renames, verified with a 30 s boot run of
the vendor image (dashboard appears in the stream where `--frame` used to catch it). Lands in
the simulator repository (submodule), then the submodule pointer is bumped here.

`g1reg/frames.py` loads a `.frames` file into `[(t, n, window, framebuffer)]` (`zlib` and
`base64` from the stdlib; `same` lines reuse the previous buffer) and offers
`first(pred, after=None, before=None)`, `holds(pred, t1, t2)`, `last_before(t)`, `nearest(t)`
and the predicates `lit_between(lo, hi)`, `region_blank(x, y, w, h)`, `region_nonblank(...)`,
`matches_ref(name, max_diff_pixels=0)`, `region_matches_ref(name, region)`. Assertions read
"the dashboard with 12:34 appears between 10 s and 14 s and stays until head-down", which also
removes the timing sensitivity of a single capture. On failure the offending frame and the
reference are written side by side as PNG into the kept scratch directory.

### 7.2 Protocol (`g1reg/proto.py`)
Builders and decoders per `reference_material/Even Realities G1 Notes and RE.md` and
`src/ble/ble_cmd.h`; `app_sequence.md` fixes the order and constants the app really uses;
every builder is checked against `tests/cases`. Generic responses are `<cmd> C9` (ok), `CA`
(error), `CB` (more).
- session: `mtu_set(251)` (0x4D), heartbeat (0x25, the phone model sends it itself)
- GET: 0x29 brightness, 0x2A anti-shake, 0x2B silent mode, 0x2C device info, 0x2D MACs, 0x2E
  whitelist, 0x32 head-up angle, 0x33/0x34 serial numbers, 0x35 ESB channel, 0x36 notification
  count, 0x37 uptime, 0x38 ANCS enable, 0x39 running app, 0x3A wear detection, 0x3B raster
  config, 0x3C notification auto display, 0x3E burial point (raw struct), 0x3F hardware (sub 5..8)
- SET: 0x01 brightness, 0x03 silent mode, 0x04 whitelist, 0x06 dashboard (sub 1..7), 0x07
  countdown, 0x08 head-up action, 0x0B head-up angle, 0x0E microphone, 0x14 ANCS enable, 0x1E
  quick note, 0x26 hardware (sub 1..8), 0x27 wear detection, 0x3D language, 0x4F notification
  auto display, 0x50 dashboard lock, 0x58 calendar next-up
- content: 0x4E text (chunking, style/canvas nibbles, position, page/page count), 0x4B
  notification (180-byte JSON chunks, wait for C9 between chunks), 0x4C clear, 0x15 file
  upload + 0x16 CRC check + 0x18 hide, 0x09/0x24/0x25 teleprompter, 0x0A navigation (sub
  0..6), 0x0D/0x0F/0x1C translate, 0x52..0x56 transcribe/Even AI, 0x47 unpair
- from the glasses: 0x22 status (unread, low power, dashboard mode, pane, page), 0xF1 audio
  (sequence + LC3), 0xF4 debug text, 0xF5 events (table in the notes; 0x12 = brightness level)
- debug strings: `#i` (lux base / brightness), `#` battery line `B:.., V:.., A:.., T:..`

Response comparison against `ref/<scenario>/packets.json` normalises, per decoder, the fields
that may differ between vendor and our build (version strings, build time, uptime, battery
numbers, MAC-derived names when `--mac-*` differ).

### 7.3 Scenarios

#### Boot, link, session (P0)
1. **boot**: both lenses boot; `Master!------` / `Slave!------` on the right lens; advertising
   names `Even G1_34_R_2970D9` / `Even G1_34_L_5BEB85`; no assert, watchdog reset or `bt hci
   cmd send sync failed` in 30 s; `don` at 8 s brings up the dashboard on both lenses
   (lit-pixel count within 5 % of ref, dashboard frame matches ref).
2. **pair**: phone enabled at 12 s on both lenses: `Connected`, `Encrypted`, `Bonded`, ATT MTU
   251; event `F5 11` from each lens; `4D FB` -> `4D C9`. Timing of the bond (first packet
   answered within N s of enable) recorded in ref.
3. **app_bringup**: the GETs the app issues after connect, in the app's order (from
   `app_sequence.md`): each answered with the right command echo and length; `2C` carries
   firmware string `1.6.6` (normalised) and the battery; compared field by field with ref.
4. **link**: heartbeats keep the link for 60 s; `HeartbeatSeconds 0` -> the firmware drops an
   Android phone at ~30 s (`ble_drop_silent_phone`; log line, `Connected` false) and it
   reconnects encrypted with the stored bond; an iOS phone (`2C 02`) is not dropped;
   `Disconnect` -> reconnect; `0x47` unpair -> bond gone, re-pair works; lens reboot
   mid-session -> reconnect and dashboard again.

#### Display content (P0)
5. **text**: `0x4E` style 7 to both lenses -> `C9`; the text frame appears on both within 2 s
   and matches ref; `0x18` clears it. Even AI styles 3/4 with two pages (page 2 after 15 s),
   style 6 network error, style 5 manual scroll with taps.
6. **dashboard**: every `0x06` variant the app uses, each with a ref frame and a `0x22` status
   check on head-up (mode / pane / page fields echo the setting): sub 1 time + weather (fixed
   time, every weather icon id, °C and °F, day/night); sub 2 weather only after a time set; sub
   6 every Dashboard Mode id x Secondary Pane id; sub 3 calendar (one event, several with taps
   paging and `0x22` page increments, empty; `0x58` next-up); sub 4 stocks and sub 5 news
   (content shown, paging); sub 7 canvas (background and 32x32 foreground land where expected,
   region ref); `0x50` lock, unread badge after a notification, low-battery icon (battery <=
   20 %, see hw_battery).
7. **notification**: `0x4B` two chunks -> `C9` each; head-up shows it (ref frame), unread count
   in `0x22`; `0x4C` clear; `0x04`/`0x2E` whitelist round-trip; `0x4F`/`0x3C` auto display
   on/off changes whether it pops up.

#### App features (P1/P2)
8. **events**: tap `F5 01`, double tap `F5 00` and dashboard open/close `1E/1F`, head up/down
   `F5 02/03`, long press `F5 12/17/18` (expect `F5 12` to carry a brightness level per the
   `events` unit suite; record what the vendor image sends), worn `F5 06/07`, triple tap
   silent mode `F5 04/05` with `0x2B` reading back.
9. **even_ai / mic**: long press -> mic on; `F1` packets from the slave lens with sequence +1
   each, rate recorded in ref; `0x0E 00` stops them within 1 s; sequence restarts at 0 on the
   next enable; `0x56` exit returns to the dashboard.
10. **settings_persist**: `0x01`, `0x0B`, `0x03`, `0x27`, `0x26` sub 5/7/8 set; reboot the
    lens (5 taps -> PMIC watchdog, `WatchdogResetCount` 1); read back with
    `0x29/0x32/0x2B/0x3A/0x3F`. Exercises the external-flash settings store end to end (the
    encoding itself is the `persistence` unit suite).
11. **image**: `0x15` upload of a 576x136 1-bpp bitmap in chunks + `0x16` CRC -> `C9`; the
    frame equals the bitmap; `0x18` hides it; a wrong CRC -> `CA`.
12. **teleprompter** `0x09/0x24/0x25`, **navigation** `0x0A` sub 0..6, **quick note**
    `0x1E/0x51`, **translate** `0x0D/0x0F/0x1C`, **countdown** `0x07`: content frames and acks
    per ref.
13. **esb_sync**: content sent to the master only appears on the slave too (text, dashboard),
    `0x4A` sync display, master reboot -> slave re-syncs.

#### Hardware (P0 for hw_init, P1 for the rest)
Each scenario here has a unit counterpart in section 6 (`hw_init` -> `panel`, `light`,
`buttons_gpio`, `nfc`; `hw_fault` -> the error paths in each driver suite; `hw_battery` ->
`power`; `hw_imu` -> `imu` and `ahrs`; `hw_light` -> `light`; `hw_mic` -> `audio`;
`hw_touch` -> `touch`). The unit suite proves the driver's logic against an emulated chip; the
scenario proves the driver, the Renode model, the threads and the firmware's reaction agree on
the real image. A failure in both points at the driver; in the scenario alone, at integration,
timing or the model.
14. **hw_init**: one run, assertions grouped per device, both lenses: PMIC rails in order
    (`enable ldsw1 1.8v for panel`, `enable buck2.`, `turn on -2v for panel.`, `enable ldsw2
    for imu and mic`; no `Could not ...`); light sensor (`opt3007 init start`, `mfg_id=`,
    `dev_id=`, `opt3007 init done!`); IMU (`imu_fusion: sensor device is ready`,
    `sensor_fusion_init`, `imu sensor update to mode N`; model `AccelerometerEnabled` /
    `GyroscopeEnabled`); touch (model `CommitWritten`, `MagicWritten`, `EventsArmed`,
    `ConfigWriteCount` in the ref range); NFC (`UUID = ...`, `REV_IC = 11`, `REF_IC = ...`; no
    `init_nfc_comm is failed`); display (panel init opcode sequence in the journal 0x06, 0x01,
    0x31, 0x36, 0x46, ...; `FrameCounter > 0` by the ref time); flash / settings (`DASHBOARD
    INIT`, role line with ESB channel 0x34); net core (`bt_ready`, advertising, no HCI failure).
15. **hw_fault**: one sub-scenario per device: `FaultWrongId` / `FaultNak` on opt3007,
    lsm6dso, touch, st25dv, display, npm1300 -> the expected error line (`opt3007 Bad
    manufacturer id`, `[opt3007 init] fail`, ...) and whether the lens keeps running, degrades
    (no gestures) or reboots. The ref recording from the vendor image is the spec.
16. **hw_battery**: voltage sweep 4200 -> 3400 mV in steps (fuel-gauge lines `V: ...`,
    `Original soc ... New Soc ...` track it; `0x2C` battery byte follows; event `F5 0A <level>`
    on each change; low-battery icon at <= 20 %); stuck gauge (constant voltage below 100 % for
    120 s -> reboot, pinned so a later fix is a deliberate ref change; constant 100 % -> no
    reboot in 150 s); temperature (`BatteryTemperatureCelsius 65` -> `Abnormal temperature`,
    event 4, display cleared on both lenses; back to 25 -> recovery per ref); charging and case
    (`VbusConnected true` -> charger status; NFC case via `RfField` and the mailbox, case pt
    command 0x13 from `src/production_test/pt_comm.c` -> `isInbox is 1`, `isInCharge is 1`,
    `EVENT_STATE_CHARGING`, events `F5 09/0B/0E/0F`, `0x2C` charging flag); current
    (`BatteryCurrentMilliAmps` +/- -> `0x2C` and the `#` debug battery line).
17. **hw_imu**: static orientation via `AccelerationX/Y/Z` (flat -> `F5 07`, taps ignored;
    upright -> `F5 06`); `don` / `head_up` / `head_down` -> `look up####...` log with pitch
    values, dashboard appears / blanks in the frame stream, events `F5 02/03`; head-up angle
    `0x0B` 30° vs 60° changes which pitch triggers, `0x32` reads back; wear detection off
    (`0x27 00`) -> gestures produce no events, `0x3A` reads back; `FaultNak` mid-run -> error
    path per ref.
18. **hw_light**: in 1.6.6 ambient light does not drive panel brightness:
    `opt3007_get_brightness_level()` is polled on the master (`threads.c`) but its level is
    discarded; it only gates whether a brightness change is reported to the phone as event
    `0x12`, and lux appears in the `#i` debug reply. `Lux 0` -> `#i` replies `base: 80000`
    (not-available fallback), an app `0x01` brightness set produces no event `0x12`; `Lux 300`
    -> `base:` = 300 x luminance_curve / 1e6, `opt3007_get_max_lux` log line matches, the event
    is sent; `0x01` brightness N -> display journal shows LUM (0x36) and CUR (0x46) register
    writes with the values recorded in ref, `0x29` reads N back, survives a reboot;
    `FaultConversionDelay` -> the gate stays closed until the first conversion.
19. **hw_mic**: long press or `0x0E 01` with `pdm ConfigureSine` -> `F1` packets from the
    slave lens, sequence +1, rate per ref; `ConfigureSilence` -> still flowing; `0x0E 00`
    stops within 1 s; sequence restarts at 0.
20. **hw_touch**: single/double/triple tap, long press hold/release -> `F5` events and UI
    effect; 5 taps -> reboot through the PMIC watchdog (`WatchdogResetCount` 1, both images
    reloaded, flash state intact).

## 8. Implementation order

Each regression step is verified against both the 1.6.6 build and the vendor image; each
unit step is verified with `tests/unit/run.sh`. Steps marked U and R are independent and can
run in parallel; the vectors (V) are the join point.

1. R `app_sequence.md`: extract the app's connect / bring-up order and constants from
   `reference_material/Even+G1_1.6.5_APKPure.xapk` with `ai_helpers/apk_tools` (Flutter
   snapshot strings). The notes supply layouts; the APK supplies order and values.
2. U Harness: `env.sh`, `run.sh`, `common/`, one suite with one test that dispatches `0x37`
   and checks the frame; re-measure the external-symbol list on a 1.6.6 build.
3. U `util`, `pkcs7`, `json`, `burial`, `link` (no further firmware change).
3b. U Driver substrate: `boards/native_sim.overlay`, `flash_simulator` as `mx25r64`,
    `i2c_emul` + the first chip emulator (`opt3007_emul`), `gpio_emul`; suites
    `storage_drivers`, `light`, `buttons_gpio`, and the T0 suites `ahrs`, `gui` (with the
    first golden renders), `screen_state`, `production_test`.
4. V `tests/cases/` first set, driven by step 1: session GETs, `0x06` sub 1/6, `0x4E`
   style 7, `0x4B` two chunks, `0x1E`, `0x0A` init/trip status; `audit_commands.py`.
5. R Display recorder (`RecordFrames`) in `JBD_Display.cs` and `--frames` in `g1sim.py`, in
   the simulator repository; bump the submodule.
6. R Harness skeleton (`sim.py`, `log.py`, `frames.py`, `ppm.py`, `check.py`, `run.py`) with
   **boot** and **hw_init**: no phone needed, fastest feedback on the harness.
7. U `proto_dispatch`, `proto_session` against the vectors; every command id the audit lists
   for the session has a test.
8. R Phone: **pair**, `proto.py` validated against `tests/cases`, **app_bringup**, **link**,
   `--record-ref` / diff mode.
9. U `dashboard`, `notifications`, `events`. V: remaining `0x06` sub-commands, whitelist,
   bitmap, teleprompter, translate, navigation vectors.
9b. U `touch` (`aw9320x_emul`), `nfc` (`st25dv_emul`, `adc_emul`), `imu` (fake sensor),
    `power`, `panel` (the opcode sequence feeds the reg **hw_init** journal check).
10. R **text**, **dashboard** (all variants), **notification**.
11. U `features`, `persistence`; coverage report; every id in `ble_cmd.h` has at least one test.
11b. U `display_threads`, `audio`, `ipc_watchdog`; coverage report over `src/` as a whole,
    listing modules with no unit suite.
12. R **hw_battery**, **hw_imu**, **hw_light**, **hw_touch**, **hw_mic**, **hw_fault**.
13. R Remaining app scenarios: **events**, **even_ai**, **settings_persist**, **image**,
    **teleprompter/navigation/quick note/translate/countdown**, **esb_sync**.
14. `tests/README.md` replacing the top-level TODO, `--junit`, CI: unit job on every PR
    (NCS bundle cached), regression P0 job nightly (Renode via `setup.sh` cached; firmware zip
    from the build job).

## 9. Running

```
cd even_g1_fw
. tests/unit/env.sh                 # NCS 2.6.0 bundle, host toolchain, safe LD_LIBRARY_PATH
tests/unit/run.sh                   # all unit suites on native_sim
tests/unit/run.sh -s notifications  # one suite
tests/unit/run.sh --coverage        # gcov; list handlers in ble_proto.c with no test

python3 tests/reg/run.py                       # all scenarios, default firmware and Renode
python3 tests/reg/run.py -k boot -j 1 --keep   # one scenario, keep the scratch dir
python3 tests/reg/run.py --record-ref --firmware reference_material/firmware/even_g1_1.66.zip
```

## 10. Risks and open items

- Hidden static state in `ble_proto.c` may need the one test-only reset hook.
- Emulator API drift: `EMUL_DT_DEFINE`, the `emul` bus hooks and the fake-sensor pattern
  changed between Zephyr 3.4 (NCS 2.5.1) and 3.5 (NCS 2.6.0). Write the chip emulators
  against the NCS the tree pins and keep them small; the three in-tree sensor emulators are
  the reference for each version.
- Devicetree overlay: the firmware reads some nRF-specific properties and labels
  (`pmic_*` nPM1300 regulators and charger, `pdm0`, `ipc0`, `uart0`); the overlay must give
  each a host-buildable compatible (regulator fake, fake sensor, or a node the suite does
  not touch) or the suite excludes that source file. Settle this in step 3b before writing
  driver tests.
- `nrf_fuel_gauge` ships Arm binaries only and `nrfx_spim` / `nrfx_pdm` have no host
  build, so those stay FFF fakes; the battery model table is tested as data.
- Golden GUI renders pin the fonts and layout byte for byte; a deliberate visual change
  regenerates them with a flag and the diff is reviewed as an image, never auto-accepted.
- Pointer-size assumptions rule out 64-bit host builds until the hard-coded offsets go.
- Non-determinism in the simulator: boot-to-dashboard is reproducible but a gesture at 30 s
  re-opened the dashboard in two of three runs of one image. Assert on events inside windows,
  never on exact times; use `--repeat` to measure a scenario before calling it stable.
- Wall time: ~0.8x real time plus ~10 s Renode start-up, so a 40 s scenario is about a minute;
  hardware scenarios with 120-150 s timelines run in the P1 set.
- If timelines turn out too rigid (for example waiting for `C9` before the next notification
  chunk), a reactive driver through Renode's telnet monitor can replace `--at` later; not
  needed to start.
- Case pt command 0x13 (case battery / charging over NFC): mailbox format to be lifted from
  `pt_comm.c` when **hw_battery** is written.
- Event `0x12`: the notes list `F5 12` as "Long Press"; `deal_event_to_phone` sends the
  brightness level under 0x12. The `events` unit suite pins the encoding; the **events** and
  **hw_light** recordings show what the vendor image emits on a long press.
- Ambient light: the tests pin the current "lux only gates the event" behaviour. If
  auto-brightness is to be added, write **hw_light** against the intended behaviour instead
  and let it start red.
- Frame line encoding: deflate + base64 chosen for size; switch to raw hex if lines should be
  greppable. Optional simulator conveniences, only if wanted: `--data-dir` to avoid copying
  the simulator folder per test; `LumRegister` / `CurRegister` properties on the display model
  instead of parsing the journal.
- Baseline is 1.6.6. When the 1.6.7 work merges (burial point removed, the 30 s drop
  disabled, `G1_LOG` through a function, fade mask packing, ESB/MPSL fixes), tests whose
  meaning changes (`0x3E` reply, `link`) are updated in the same commit with a comment naming
  old and new behaviour, and the affected `ref/` recordings are re-recorded deliberately with
  `--update-ref`.
- Vendor SDK patches (`ancs_attr_max.h` force-include, `--wrap` of `bt_conn_*`) are not
  exercised by unit tests; the **pair** and **link** scenarios cover them.

## 11. What the implementation found (2026-11-09)

Corrections to sections 1 to 10, from writing the tests and recording the vendor image. The
tests and references pin what is listed here.

### 11.1 Layout and tooling

- Unit suites as built: `ahrs audio burial buttons_gpio dashboard display_threads events
  features gui harness imu ipc_watchdog json light link nfc notifications panel persistence
  pkcs7 power production_test proto_dispatch proto_session screen_state storage_drivers
  touch util`. Every id in `ble_cmd.h` has a unit test.
- All firmware sources are compiled with `-funsigned-char` (plain `char` is unsigned on the
  lens and signed on the x86 host).
- Twister strips every `test_` from a test name, so `test_` is used only as the prefix.
- `ZTEST_EXPECT_FAIL` and `ztest_test_skip()` pin firmware defects; nothing in the firmware
  was fixed. The list is `grep -rn -B8 "^ZTEST_EXPECT_FAIL\|ztest_test_skip()" tests/unit`.
- Coverage: twister's own gcovr step fails in this tree, so `run.sh --coverage` builds with
  coverage and `tests/unit/tools/coverage.py` merges gcov's JSON per source file.
- `mx25r64` is a RAM NOR device (`common/emul/nor_flash.c`), not `flash_simulator`; the PMIC
  watchdog test uses the real nPM1300 watchdog driver over an emulated nPM1300, not
  `wdt_counter`.
- The simulator gained a frame recorder (`RecordFrames` / `StopRecording` in
  `models/JBD_Display.cs`, `g1sim.py --frames DIR`) and a fixed random seed (11.4). Both are
  uncommitted in the `tools/simulator` submodule.
- Scenarios as recorded differ from the names in 7.3: `link` is five scenarios
  (`link_keepalive`, `link_silence`, `link_disconnect`, `link_unbond`, `link_reboot`),
  `hw_fault` is eighteen, and so on; `python3 tests/reg/run.py --list` is the list.

### 11.2 Firmware facts the plan had wrong

- Panel init is the 34-command sequence in `reg/ref/hw_init/ref.json`; the order
  `06 01 31 36 46 ...` in the plan is not what either image sends.
- `trigger_*_state_change` keeps no reference count. `display_timer` is never started.
  Reflash requests are not coalesced. Brightness is computed, not read from a table, and
  0x01 writes no panel register: LUM and CUR change at the next panel power-up.
- `jbd_clear_cache_sync` takes the panel mutex. The 0x158-byte buffer belongs to 0x0D/0x0F,
  not to 0x4E. The first bitmap packet does not reset an upload in progress.
- `Send*ToSlave` build their own packets, not a `struct esb_pkt`.
- Touch gestures are timed in `threads.c`, not in the touch driver. `dof3_enable` has no
  effect.
- The MTU 498 switch to DFU mode is in `ble_ancs.c` (`mtu_updated`).
- 0x06 sub 6 writes no flash and does not notify the slave; that is 0x08 sub 3. 0x08 byte 4
  is the sub-command (3 set, 4 get).
- 0x2C: the version is three binary bytes; there is no charging flag; the other-lens battery
  byte reads 100 whenever the lens's own battery is above 96 (vendor image too).
- 0x3E replies `3E C9` plus the raw struct, 286 bytes, which does not fit MTU 251: the app
  gets no reply.
- Master and slave log lines are `Master!` / `Slave!`.
- The LSM6DSO line `lsm6dso_init_chip chip id 0x6c` is a `printk` early in boot in the
  vendor image and a Zephyr log line later in ours. `hw_init` and the two IMU wrong-id fault
  scenarios fail on our build for this reason alone.

### 11.3 What the app and the vendor image do

- Keep-alive is `2C 01` every 10 s. `0x25` is the teleprompter heartbeat (the simulator
  phone's built-in heartbeat `25 06 00 SEQ 04 SEQ` is not what the app sends).
- The app never sends 0x4E; it uses 0x54 sub 3, 0x55 and 0x56. `4D FB` is sent only when
  `F5 11` is late. Chunked 0x4B / 0x04 carry 176 or 177 JSON bytes, intermediate chunks are
  answered `CB`, the last `C9`.
- Single tap on the dashboard sends `22 08 ...`, not `F5 01`. A double tap with default
  settings closes the dashboard and never opens it. Triple tap sends `F5 04` / `F5 05` from
  the tapped lens only.
- Long press: the slave's is Even AI (`F5 17` / `F5 18`), the master's is a quick note.
  There is no `F5 12` on a long press; `F5 12` is the brightness level, master only.
- Worn / not worn (`F5 06` / `F5 07`) come from the ESB signal strength between the lenses
  with wear detection on, not from the IMU; head-ups still send `F5 02` then.
- Abnormal temperature (60 degrees C and above) is silent mode (`F5 04`); the app's
  `03 0A` ends it, cooling down does not. `F5 09` carries 0 / 1 for charging in the case.
- Head-up: sending 0x0B with the head above the new angle closes the dashboard at once; a
  head-up triggers only while the pitch is rising.
- Audio (`F1`) comes from whichever lens receives `0E 01`; the app sends it to the master.
  The sequence byte is not reset by `0E 00` / `0E 01`.
- Even AI: `54` sub 1 mode 2 ends it (both panels dark, dashboard about 5.7 s later); with
  no answer it leaves by itself after 20.5 s; `56` sub 8 leaves the answer on screen. A
  style 5 page only stays inside a running answer.
- Notifications: with auto display off a message icon appears and the notification opens
  on head-up; with the dashboard up nothing pops up, the badge counts. An app outside the
  whitelist is answered with `F6` chunks, neither shown nor counted.
- Dashboard: the weather stays after `FF FF`; the calendar shows two events per page;
  Fahrenheit is converted by the lens; 12 h mode has no AM/PM; 0x58 is answered `NN`; 0x50
  gives one `50 06 00 00 01 02` while the dashboard is up; the canvas map is drawn once its
  icon arrives.
- Content sent to the master only (plan item 13): the slave gets the master's date and time,
  not the dashboard mode, the weather or a 0x4E text ("slave recv wrong up package").
  Scenarios send to the slave first and to the master 0.25 s later, as the app does.
- Feature screens sent while the dashboard is up are dropped without a reply. Translate
  draws only the translation (0x0D), never the original (0x0F). The countdown shows an
  hourglass, no digits. The 0x51 prompt stays about 4 s. The master loses a deferred
  acknowledgement if a second packet follows within about 0.3 s.
- `4A 02`: the slave clears and redraws its dashboard, the master's panel does not change.
  `4A 01` calls a function pointer that is never assigned and is not sent.
- Image upload: a length that is not a multiple of 4 loses its tail in flash (the
  `write_font` defect of the unit tests); the scenario pads the BMP to 9856 bytes.
- After a slave reboot the slave's panel stays dark although its firmware returns to the
  dashboard. After a master reboot the link comes back or not, depending on the radio
  schedule (11.4); the scenario checks either outcome in full.
- `#i` prints `base: 3840` at 300 lux; `base: 80000` appears only with the panel off.
- The stuck-battery reboot needs a state of charge that is bit for bit constant for 120 s;
  `hw_battery_stuck` holds the slave at 3400 mV for that.

### 11.4 Determinism (replaces the non-determinism item in section 10)

The simulator was not deterministic because Renode drew a new random seed in every process,
and the seed decides the radio schedule. `g1sim.py` now fixes it: one image, seed and
timeline give the same run, whatever the host load.

Under some schedules the ESB link between the lenses stalls for good when the phone connects:
the master's connection event then leads the slave's by 2 to 4 ms on the fixed 30 ms grid,
the master's ESB packet goes out before the slave listens, and the firmware's ESB settings
(retransmit delay 300 us) do not resend within a timeslot. Vendor image and our build do this
alike: one stall each in seeds 1 to 16 (vendor seed 6, ours seed 1), with identical ESB,
timeslot, radio and timer set-up at run time. The write-up is
`ai_helpers/esb_stall/FINDINGS.md` in the workspace.

A stall can also begin, and end, in the middle of a connection, and it shows in the log only
when the master's wait for the slave runs out, up to 5.9 s after it began. A scenario
therefore runs about 4 s longer than its last check that needs the link (`esb_sync` does).
While the link is down and the dashboard is shown, the master's 1 s monitor loop starves:
it waits in `sync_to_slave` for the `esb_sending` flag without a timeout
(`threads.c:792`), the higher-priority display thread sets the flag again before it can
run, the PMIC watchdog is not fed, and the master is power-cycled about 30 s later. The
vendor image does exactly the same (reset at 50.3 s against 56.3 s in the stalled runs).

The runner therefore runs a scenario again under the next seed (1, 2, 3) when
`link.check_esb` failed, and says so in the result; `--repeat N` runs seeds 1 to N as the
stability check. Scenarios never set a seed.

### 11.5 Open

- The LSM6DSO log line (11.2): make our driver print the vendor's line, or let the three
  scenarios accept both.
- Scenarios left out, with the reason, are listed per group in `reg/progress/`.
- The CI workflow (`.github/workflows/tests.yml`) has not run on GitHub yet.
- Timer model faults seen while tracing the stall, not fixed (`models/NRF5340_Timer.cs`):
  the compare-stop shortcut bits are at the nRF52 positions, BITMODE is ignored, SHUTDOWN
  does not clear the counter.
