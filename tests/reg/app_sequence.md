# What the official Even G1 app sends: connect, bring-up, constants

Status: step 1 of `tests/PLAN.md` section 8, written 2026-11-08. Input for the
regression scenarios **pair**, **app_bringup**, **link** (plan 7.3, 2-4), for
`g1reg/proto.py` (plan 7.2) and for `tests/cases/` (plan 4).

Scope: the Android app "Even G1" 1.6.5 (APK) and 1.6.2 / 1.6.3 (logs) against firmware
1.6.6. iOS is not covered: there is no iOS evidence.

## 0. Evidence and how to read this file

Every claim carries one or more evidence tags. A statement without a tag is a summary of
tagged statements next to it. Anything inferred and not directly seen is marked
**(guess)**.

| Tag | Source | Notes |
|---|---|---|
| `L:<file>:<line>` | `reference_material/logs/even_logs/<file>` | App 1.6.2 (2025-11) / 1.6.3 (2025-11-22, 2026-01) against fw 1.6.3 / 1.6.6. Real sessions on a Pixel 5a (Android 14). Gives order and timing. |
| `S:<file>` | `reference_material/logs/<file>` (btsnoop) | HCI captures from Jan 2025, older app, fw 1.4.5 / 1.5.0, decoded with `ai_helpers/g2_btsnoop_dump.py`. Gives the ATT / SMP layer that the app logs do not show. Not 1.6.x. |
| `D:<class>.<method>` | `classes.dex` of `com.even.g1.apk` in the 1.6.5 xapk | The native Android BLE layer (Kotlin, obfuscated package `w7`; `w7.l` is one instance per lens, `w7.m` holds `bluetoothL`/`bluetoothR`). |
| `A:<Class>.<function>` | `libapp.so` (Dart 3.5.3 AOT) of `config.arm64_v8a.apk` in the 1.6.5 xapk | The Flutter app: `package:even/service/proto.dart` (class `Proto`, all packet builders), `ble_manager.dart`, `ble_beat_heart_pool.dart`, `monitor.dart`, `common/services/ble/ble_service.dart`. Recovered with the tools in section 10. |
| `F:<file>:<symbol>` | firmware source `even_g1_fw/src/` (tree `main`, 1.6.6) | Used to cross-check reply shapes and to explain behaviour. |
| `N:<section>` | `reference_material/Even Realities G1 Notes and RE.md` | Packet layouts. Several corrections in section 9. |

Notation: hex bytes as `4D FB`; `SEQ` is the app's sequence byte (section 5.5); `L`/`R` are
the left/right lens. The right lens is the firmware master, the left the slave (plan 7.3
**boot**); the app does not use those words, only L/R.

Log caveats (checked over all files):
- `BleManager send` (TX) lines print at most the first **50** bytes of the packet; `len:`
  is the full length. `BleManager receive` (RX) lines print the whole packet (up to 286
  bytes seen). The plan's "cut at about 20 bytes" is only true for 20-byte replies.
- `[proto]` lines print some packets in full as decimal lists (`sendNewAppWhiteListJson`,
  `sendNotify`), e.g. `L:2025_11_08.txt:1128`, `L:2025_11_11.txt:1432`.
- Many RX lines are logged twice (two listeners); count packets, not lines.
- A lowercase lens letter (`l23`, `r23`) marks a request whose reply is "the next packet"
  rather than one with the same first byte **(guess: `A:Proto.glassDebugInfo` passes
  `useNext`, and `#t` is the only request logged in lowercase)**.
- Packets sent by the native layer (`4D FB`, `#r`) are not in `BleManager` lines; they show
  as `ble_L-> send 0x4d 251, retry:N` (`D:w7.l.X`).
- `2025_11_22.txt` = `2025_11_22-unicode-notifications-calendar.txt` and
  `2026_01_10.txt` = `2026_01_10-navigation.txt` (byte-identical). `2025_11_10`, `11_19`,
  `11_20`, `11_21` contain no BLE traffic. `2025_11_08.txt` includes an OTA from 1.6.3 to
  1.6.6 (from about line 1690); its first two bring-ups are against 1.6.3.

## 1. Connect: per lens, before any protocol packet

The app connects both lenses in parallel, one `w7.l` object per lens, each with its own
GATT connection and its own request queue. Nothing in the native layer orders L before R.

| Step | What the app does (per lens) | Timing | Evidence |
|---|---|---|---|
| 1 | `connectGatt(ctx, autoConnect=false, cb, transport LE (2), PHY mask 2)`; if a GATT object for that lens still exists it is disconnected and closed first and the connect follows 300 ms later | | `D:w7.l.C`, `D:w7.l.F` |
| 2 | On `STATE_CONNECTED`: `discoverServices()` (a 600 ms watchdog retries discovery a limited number of times) and a thread that sleeps 500 ms, then calls `createBond()` (bond state only logged, the call is unconditional) | bond request 0.5 s after connect | `D:w7.l$a.onConnectionStateChange`, `D:w7.l$a.e`, `D:w7.l.G`, `D:w7.l.H` |
| 3 | Service `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` (Nordic UART). Notify char `6E400003-…`: `setCharacteristicNotification(true)` and CCCD `0x2902` := `01 00` (`writeDescriptor`). Write char `6E400002-…` | right after discovery | `D:w7.l.<init>` (UUID strings), `D:w7.l$a.onServicesDiscovered`; on air: `Write Request handle 0x0013 value 01 00` in `S:btsnoop_even_1.5_bond.log` |
| 4 | 2000 ms after the CCCD write: `requestMtu(251)`, logged `ble_X-> onConnectChangeMtu 251` | CCCD + 2.0 s | `D:w7.l$a.f`, `D:w7.l.W` (`int 251`); `L:2025_11_12.txt:366-368` |
| 5 | 1500 ms after `requestMtu`: if no `F5 11` has been received on this connection, write `4D FB` (`[0x4D, 251]`) and count the attempt; at 10 unanswered attempts write `#r` (ASCII `23 72`, firmware reboot) instead and reset the count. Any `F5 11` resets the count | MTU request + 1.5 s | `D:w7.l.X` (consts 1500, 77, `#r`, field `F` = 10), `D:w7.l.Z` (resets on `F5 11`); `L:2025_11_08.txt:429-430,493-494,599` (retry 0,1,2), `L:2025_11_11.txt:137-142` (`4D C9` 70 ms later) |
| 6 | All writes use write-without-response (`writeCharacteristic(..., writeType 1)` on Android 13+) | | `D:w7.l.a0`, `D:w7.c.a`; `S:*` show `ATT Write Command` |
| 7 | Every notification is passed to Flutter; `F5 11` additionally marks the lens connected (`n.k(true)`) and fires the `Connected` event; an `F1` packet of exactly 202 bytes is counted as audio | | `D:w7.l.Z` (`-11`/`17`, `-15`/`202`) |

What the air shows for the same steps (older app and firmware, `S:btsnoop_even_1.5_bond.log`,
`S:btsnoop_bond_full.log`, `S:btsnoop.log`):
- Phone connects at a 45 ms interval; the glasses ask for 15 ms (L2CAP connection
  parameter request `12 01 08 00 0C 00 0C 00 00 00 F4 01`). 1.6.6 asks for 12/12/0/800
  (`F:ble/ble_ancs.c:conn_param`, 8 s timeout).
- SMP: phone `Pairing Request 04 00 2D 10 0F 0F`, glasses `Pairing Response 03 00 09 10 02 00`
  (LE Secure Connections, Just Works, bonding). On a bonded reconnect the phone starts
  encryption directly; the glasses may send `Security Request 09`.
- ATT MTU: the phone's stack sent **517** (not 251) and the glasses answered **498**. See
  open question Q1: in 1.6.6 an ATT MTU of exactly 498 switches the lens to work mode 1.
- `4D FB` -> `4D C9 00…` (20 bytes) about 80-170 ms later; `F5 11` follows.

When the firmware sends `F5 11` (1.6.6): once per connection, on the first 1 s monitor
tick where the link is up, not security-pending, and the NUS TX semaphore is non-zero;
that semaphore is given by an ATT MTU update with tx MTU >= 100 or by `4D` (and taken
back when `F5 11` is sent after a `4D`). Notifications from the lens are dropped until
then (`F:threads/threads.c:check_work_mode`, `F:ble/ble_ancs.c:mtu_updated`,
`F:threads/ble_req.c` case `BLE_CMD_MTU_SET`, `F:ble/ble_nus.c:ble_write_thread`).
After `F5 11` the firmware reports, one per tick (about 1 s apart): wear state
(`F5 06/07/08/0B`), battery (`F5 0A <pct>`), charging (`F5 09 <0/1>`), case state
(`F5 0E <0/1>`), case battery (`F5 0F <pct>`), and on the master only brightness
(`F5 12 <level>`) (same source; seen in `L:2025_11_08.txt:536-596`).

Observed timing, 1.6.6: `F5 11` arrives 1.0-1.5 s after the app's MTU request
(`L:2025_11_09.txt:299-322`, `L:2025_11_12.txt:366-416`). When it arrives first, no `4D`
is sent at all (`L:2025_11_09.txt`, `L:2025_11_12.txt` 20:59 bring-up). When it is late,
`4D FB` goes out and `4D C9` comes back (`L:2026_01_02.txt:340-343`).

Reconnect loop (app side): `BleManage -> autoConnect` every 10 s while a lens is missing
(`retry step = 10`) (`L:2025_11_08.txt:357-376,437,576,639`).

## 2. Link-up per lens: `F5 11` -> `2C 01`, version check

| What | Bytes | Lens | Reply | Evidence |
|---|---|---|---|---|
| On `F5 11` from a lens the app immediately (5-20 ms) requests device info | `2C 01` | the lens that sent `F5 11` | `2C 66 <batt> <batt> <3 bytes> <M ver 3> <S ver 3> 00…` (20 bytes; R gave `64 64`, L `58 00` while the app showed L 88 % and R 100 %, `L:2025_11_12.txt:412,423`) | `A:BleManager.updateDeviceInfo` -> `A:Proto.deviceInfo`; `L:2025_11_12.txt:403-422` |

- `2C 01` tells the firmware the phone is Android (`2C 02` = iOS) (`F:ble/ble_proto.c:ble_process_get_req`
  case `BLE_CMD_DEVICE_INFO_GET`, `phone_is_ios`). The official Android app always sends
  `01` (every `2C` TX in the logs is `2C 01`). This matters for the 30 s phone-silence drop,
  which only applies to Android (plan 2.4).
- Reply layout per firmware: `[0]=2C [1]=66 [2..18]=rx[0..16]` with rx[5..7] = master SW
  version and rx[8..10] = slave SW version (`F:ble/ble_proto.c` log string
  `M_SW_VER… S_SW_VER…`). Seen: R `2C 66 64 64 EE 84 1A 01 06 06 01 06 06 …`
  (`L:2025_11_09.txt:313`), L `2C 66 64 64 EF 8E 19 00 00 00 01 06 06 …`
  (`L:2025_11_09.txt:331`). The app logs `updateDeviceInfo= R = 1.6.6`. The version is
  three **binary** bytes `01 06 06`, not a string (plan 7.3 **app_bringup** says "string").
- Timeout and retry: 500 ms per attempt, up to 6 attempts (about 3 s)
  (`L:2025_11_11.txt:150-231`: six `request key: R2c`, six `send Timeout R2c of 500`).
  If every attempt fails, the version is `0.0.0`, the app logs
  `deviceVer error disconnect R` and **disconnects that lens** (`A:BleManager.check`,
  string `deviceVer error disconnect `; `L:2025_11_11.txt:224-231`,
  `L:2026_01_02.txt:358,410`). A test can rely on this: a lens that does not answer `2C 01`
  within about 3 s of `F5 11` is dropped by the app.
- "Both connected" (`isBothConnected: true`) is declared when the second lens's `2C`
  reply has been parsed (`L:2025_11_12.txt:427`).

## 3. Bring-up after both lenses are up

Several independent services react to "both connected"; their packets interleave. Within
one lens the app sends one request at a time and waits for the reply or the timeout
(section 6.1); requests to L and R run on separate queues. The order **between** groups
varies between sessions; the order **within** a group did not vary in any session.

### 3.1 Core sequence (present in every 1.6.6 bring-up)

Reference session: `L:2025_11_12.txt:403-646` (app 1.6.2, fw 1.6.6, app freshly started,
no network). `t` is relative to "both connected" (20:59:56.686). Same order in
`L:2025_11_09.txt:306-498` (1.6.6), `L:2026_01_02.txt:666-788` (app 1.6.3) and against
1.6.3 in `L:2025_11_08.txt:678-1253`. In `L:2025_11_22.txt:19447-19969` (app 1.6.3) the
same groups appear but the monitor group (rows 1, 3, 4, 6) comes after the dashboard
(`:19772-19818`); within each group the order is unchanged.

| # | t (s) | Lens | Request bytes | Name (firmware) | Reply seen (and firmware shape) | App function | Evidence |
|---|---|---|---|---|---|---|---|
| 0a | -0.36 | R | `2C 01` | DEVICE_INFO_GET | `2C 66 64 64 EF 84 1B 01 06 06 10 00 …` (20 B) | `Proto.deviceInfo` | `L:…12.txt:410,412` |
| 0b | -0.08 | L | `2C 01` | DEVICE_INFO_GET | `2C 66 58 00 E2 88 1F 00 00 00 01 06 06 …` (20 B) | `Proto.deviceInfo` | `L:…12.txt:422,423` |
| 1 | +0.01 | L | `37` | TIME_SINCE_BOOT_GET | `37 37 39 AA 02 00 01 00…` (20 B: `37 37 <u32 LE s> <u8>`, `F:` memcpy 5 bytes) | `Proto.getUpTime` (from `Monitor._doOnline`) | `L:…12.txt:430` |
| 2 | +0.01 | R | `3E` | BURIAL_POINT_GET | `3E C9` + raw `struct bp` (286 B) | `Proto.getG1Data` (uploaded by `EventSvc`) | `L:…12.txt:431` |
| 3 | +0.14 | R | `37` | TIME_SINCE_BOOT_GET | `37 37 4C BD 00 00 01 …` | `Proto.getUpTime` | `L:…12.txt:448` |
| 4 | +0.22 | L | `23 74` (`#t`) | debug string | 200 B ASCII `net build time: …, ver 1.6.6, JBD DeviceID 4010\n\r` + zeros; first byte `6E` | `Proto.glassDebugInfo` | `L:…12.txt:452`; replies `L:…12.txt:456,460` (see Q11 on which lens answers); `F:ble/ble_proto.c:spec_ble_command_hook` `#t` |
| 5 | +0.23 | L | `39 05 00 SEQ 01` | RUNNING_APP_GET | `39 05 00 SEQ 01 <app>` (6 B; `00` when idle) | `Proto.fetchDeviceRunningStatus` | `L:…12.txt:455` |
| 6 | +0.31 | R | `23 74` | debug string | as 4 | `Proto.glassDebugInfo` | `L:…12.txt:459` |
| 7 | +0.34 | R | `39 05 00 SEQ 01` (same SEQ as 5) | RUNNING_APP_GET | as 5 | `Proto.fetchDeviceRunningStatus` | `L:…12.txt:470` |
| 8-9 | +0.43 | L then R | `39 05 00 SEQ' 01` (second caller, SEQ' = SEQ+2) | RUNNING_APP_GET | as 5 | same function, second caller **(guess)** | `L:…12.txt:476,485` |
| 10 | +0.73 | R | `29` | BRIGHTNESS_GET | `29 65 <level> <auto>` (20 B) | `Proto.getBrightness` | `L:…12.txt:496` |
| 11 | +0.85 | L | `2B` | SILENT_MODE_GET | `2B 69 <0A off / 0C on> <state 06/07/08/0A/0B>` (20 B) | `Proto.getGlassMode` | `L:…12.txt:500` |
| 12 | +1.10 | R | `2B` | SILENT_MODE_GET | as 11 | `Proto.getGlassMode` | `L:…12.txt:511` |
| 13 | +1.12 | L | `2C 01` | DEVICE_INFO_GET | as 0b | `Proto.deviceInfo` | `L:…12.txt:514` |
| 14 | +1.29 | R | `2C 01` | DEVICE_INFO_GET | as 0a | `Proto.deviceInfo` | `L:…12.txt:528` |
| 15 | +1.35 | R | `3B` | RASTER_CONFIG_GET | `3B C9 <height> <depth>` (20 B) | `Proto.getDisplaySetting` | `L:…12.txt:535` |
| 16 | +1.40 | L | `26 08 00 SEQ2 02 00 <h> <d>` | HARDWARE_SET sub 2 (height/depth, preview 0) | `26 06 00 SEQ2 02 C9 …` (20 B) | `Proto.setDisplaySetting` (from `GlDisplayHeightNotify`) | `L:…12.txt:550,553` |
| 17 | +1.42 | R | same bytes | HARDWARE_SET sub 2 | as 16 | | `L:…12.txt:552` |
| 18 | +1.54 | L | `06 07 00 SEQ 06 <mode> <pane>` | DASHBOARD_SET sub 6 | `06 07 00 SEQ 06 00` (6 B) | `Proto.configDashboardMode` | `L:…12.txt:557` (log prints `combine = dual widget = stocks send = 06 07 00 08 06 01 01`) |
| 19 | +1.59 | R | same bytes | DASHBOARD_SET sub 6 | as 18 | | `L:…12.txt:560` |
| 20 | +1.67 | L | `06 16 00 SEQ 01 <17 bytes>` | DASHBOARD_SET sub 1 (time + weather) | `06 16 00 SEQ 01 00` (6 B) | `Proto.dashboardBaseInfo` | `L:…12.txt:567` |
| 21 | +1.71 | R | same bytes | DASHBOARD_SET sub 1 | as 20 | | `L:…12.txt:570` |
| 22 | +1.74 | R | `22 05 00 SEQ 01` | STATUS (get) | `22 05 00 SEQ 01 <unread> <note index+1> <low power>` (8 B) | `Proto.fetchDashboardData` | `L:…12.txt:575`; `F:ble/ble_proto.c` case `BLE_CMD_STATUS` |

Values in the reference session: `SEQ` 02, 02, 04, 04, 08, 08, 09, 09, 0A for rows 5-22;
`SEQ2` 00; `<h> <d>` = `06 09` after `3B C9 06 09`; `<mode> <pane>` = `01 01` (dual,
stocks); the 17 time/weather bytes are
`4E F5 14 69 0D 3A DE 79 9A 01 00 00 FF FF 01 01 00` (section 5.4).

Then, still part of the bring-up:

| t (s) | Lens | Bytes | What | Evidence |
|---|---|---|---|---|
| +3.4 | R, L, L, R, L, R | `29`, `2B`, `2B`, `2C 01`, `2C 01` | second glass-info read (`HPGlassInfoNotify … Init state end`) | `L:…12.txt:609-622` |
| +4.0 | L, R, L, R, R | `06 07 …`, `06 16 …`, `22 05 00 SEQ 01` | dashboard sent a second time | `L:…12.txt:627-646` |
| +5.3 | L, R per slot | `1E 10 00 SEQ 03 01 00 01 00 <slot 01..04> 00 01 00 01 00 00`, then R `1E 06 00 SEQ 01 01` | quick-note slots (empty notes) and record info | `L:…12.txt:651-680`, `A:Proto.setGlassQuickNoteText`, `A:Proto.getGlassRecordInfo` |
| +6.6 | L, R | `39 05 00 SEQ 01` | running app again | `L:…12.txt:684,688` |
| +7.9 | L, R, R, R | `3A`, `32`, `3A`, `2A` | wear detection, head-up angle, anti-shake reads | `L:…12.txt:698-711`; `A:Proto.getConfigWearCheck`, `getEyeGlassAngle`, `getEIS` |
| +10.2 | L, R, L, R | `3D 06 00 SEQ 01 <lang>` twice (SEQ, SEQ+1); English = `02` | LANGUAGE_SET; reply is the echo (6 B) | `L:…12.txt:715-724`; `L:2025_11_09.txt:532-541` (+10.2 s), `L:2025_11_11.txt:652-655` (+10.5 s); `A:Proto.appSetting` |

### 3.2 Settings sync from the cloud (conditional)

Only when the app fetched `GET https://api.evenreal.co/g/user_settings` successfully
(`L:2025_11_08.txt:1051,1103`); skipped when the network is down
(`L:2025_11_12.txt` "connection errored … _GlassApi.userSettings"). On 1.6.6:
`L:2025_11_22.txt:12838-12911`; against 1.6.3 with every step logged:
`L:2025_11_08.txt:1127-1187`.

| Order | Lens | Bytes | What | Reply | App function |
|---|---|---|---|---|---|
| 1 | L | `04 <n> <i> <JSON chunk>` until done (section 5.3) | notification whitelist | `04 CB` per intermediate chunk, `04 C9` on the last (2 B) | `Proto.sendNewAppWhiteListJson` |
| 2 | R | `32` | HEAD_UP_ANGLE_GET | `32 6D <angle> <level>` (20 B) | `Proto.getEyeGlassAngle` (1500 ms timeout, 2 attempts) |
| 3 | R | `0B <angle> 01` | HEAD_UP_ANGLE_SET (value echoed from 2, or from the cloud) | `0B C9` (20 B) | `Proto.setEyeGlassAngle` (clamped 0..60) |
| 4 | L | `3C` (not always sent) | NOTIF_AUTO_DISPLAY_GET | `3C C9 <en> <s>` | `Proto.getDirectSettings` |
| 5 | L then R | `4F <en> <seconds>` | NOTIF_AUTO_DISPLAY_SET | `4F C9 <en> 00…` (20 B) | `Proto.setDirectPush` (3000 ms timeout) |
| 6 | R | `26 06 00 SEQ2 08 <0/1>` | HARDWARE_SET sub 8 (voice wake-up / mic on head-up) | `26 06 00 SEQ2 08 C9` | `Proto.updateVoiceWakeupSwitchStatus` (up to 3 attempts) |
| 7 | R | `08 06 00 SEQ2 04 00` | HEAD_UP_ACTION **get** (sub 4) | echo with byte 5 = startup mode (6 B) | `Proto.getHeadUpType` |
| 8 | R | `3F 05` | HARDWARE_GET double-tap action | `3F 05 C9 <v>` (20 B) | `Proto.getDoubleTapFunction` |
| 9 | R | `3F 07` | HARDWARE_GET long-press | `3F 07 C9 <v>` | `Proto.fetchPressHoldMode` |

### 3.3 Keep-alive (there is no `0x25` heartbeat)

The app has no link heartbeat command. A "beat heart pool" runs one of two tasks while
the link is otherwise idle (`A:BleBeatHeartPool.*`, log tag `BHP`):

| App state | Packets | Period | Evidence |
|---|---|---|---|
| foreground, idle | `2C 01` to L and R | 10 s | `L:2025_11_09.txt:568-697` (17:44:16.97, 26.97, 36.97, 46.97, 56.98); `foreground_alive_task` `L:…09.txt:622,638` |
| background | `2B` to L then R | 5 s | `L:2025_11_09.txt:1930,1940` (`background_alive_task`), `isHide: start send data to keep connect` `L:…09.txt:1922` |

Other periodic traffic while connected: `29, 2B, 2B, 2C 01, 2C 01` about every 60 s in the
foreground (`L:2025_11_09.txt:700-716`); `37` to L and R plus `23 74` to both every 5 min
(`Monitor.online`; `L:2025_11_09.txt:4817-4828` at 18:13:49, also 18:08:49, 18:18:49, …).
`3E` was only sent at bring-up in that session.

`0x25` is the **teleprompter** heartbeat in the app: `25 06 00 SEQ 04 <n>` to R, 2000 ms
timeout (`A:Proto.sendTelepromtHeartBeat`, template `[25 06 00 ?? 04 ??]`). It never
appears in any official-app log or capture (`S:*` writes: no `25` outside
`S:btsnoop_fw_update.log` DFU data). The simulator's virtual phone sends
`25 06 00 SEQ 04 SEQ` every 10 s as a heartbeat
(`tools/simulator/models/BLE_VirtualCentral.cs:SendHeartbeat`) - that is not what the app
does; see Q3.

### 3.4 Reaction to a lens reboot

`Monitor._doOnline` compares the new `37` uptime with the previous one and logs
`Monitor -> left leg has restart ----- uptimeL: 78 pre: 104` (`L:2025_11_08.txt:2532-2533`).
The code can then send `#r` to the other lens (`A:Monitor._doOnline` -> `Proto.restart`,
string `monitor ble restart`), but that path sits behind `HiveCache.isDebug`; in the
release session no `#r` followed (`L:2025_11_08.txt` after 2533). **(guess: debug only.)**

## 4. Bring-up summary for the `app_bringup` scenario

Order the scenario can assert per lens (cross-lens order is not stable):

| Step | L | R |
|---|---|---|
| link-up | `2C 01` | `2C 01` |
| monitor | `37`, `23 74` | `3E`, `37`, `23 74` |
| running app | `39 05 00 S 01`, `39 05 00 S+2 01` | same |
| glass info | `2B`, `2C 01` | `29`, `2B`, `2C 01`, `3B` |
| display | `26 08 00 00 02 00 h d` | `26 08 00 00 02 00 h d` |
| dashboard | `06 07 00 S 06 m p`, `06 16 00 S 01 …` | `06 07 …`, `06 16 …`, `22 05 00 S 01` |
| language (+10 s) | `3D 06 00 S 01 02` ×2 | same |
| cloud sync (optional) | `04 …`, (`3C`), `4F e s` | `32`, `0B a 01`, `4F e s`, `26 06 00 00 08 x`, `08 06 00 00 04 00`, `3F 05`, `3F 07` |

## 5. Constants the app really uses (plan 7.2 commands)

### 5.1 `0x4D` MTU set and the MTU itself
- `requestMtu(251)` and `4D FB` (251), conditional and retried as in section 1 step 5
  (`D:w7.l.W`, `D:w7.l.X`). Reply `4D C9` (20 B) (`L:2025_11_08.txt:2022`;
  `F:ble/ble_proto.c` POST case `BLE_CMD_MTU_SET`: `resp[1] = C9`).
- The app never sends `4D` from Dart (no builder in `libapp.so`).

### 5.2 `0x4E` text set: not used by app 1.6.5
- No function in the app writes `0x4E` as a command byte: the template search over all
  8443 functions of `package:even/*` (section 10, heuristic) finds builders for every
  command the logs show but none starting with `4E`. The only `Proto` function with the
  immediate 0x4E is `setConfigWearCheck`, where it is the boxed form (0x27 << 1) of the
  `27` command byte (template `[27 ??]`); none has 0x9C (boxed 0x4E). No `4E` TX in any
  1.6.x log.
- Even AI uses the "evenai_v2" commands instead (all to L, then R; L timeout 2000 ms,
  R 4000 ms):

| Function | Template | Firmware |
|---|---|---|
| `Proto.sendAIStatus` | `54 <len16> SEQ 01 …` | `BLE_CMD_EVENAI` sub 1 (mode) |
| `Proto.sendAIAsr` | `54 0C 00 SEQ 02 01 00 01 00 01 00 <x>`: 11-byte header (total 1, index 1, action 1, scroll 0) and a single data byte, 12 bytes in all; the recognised text only goes to the log (meaning of `<x>` not decoded) | sub 2, header 11 |
| `Proto.sendAIAnswer` | `54 <len16 LE> SEQ 03 <total16 LE> <index16 LE> <flag> 00 <progress>` + UTF-8 text (12-byte header; len = text + 12) | sub 3, header 12 (`action_status`, `scroll_line`, `scroll_pct`) |
| `Proto.sendAICmd` | `54 … SEQ 04 01 00 01 00 <x>` + text (10-byte header) | sub 4, header 10 |
| `Proto.sendAIHeartBeat` | `55 06 00 SEQ 05 <x>` | `BLE_CMD_EVENAI_STATUS` sub 5 |
| `Proto.exitDashboardWhileBeAwake` | `56 06 00 SEQ 08 00` (to L, 2000 ms, then R, 4000 ms) | `BLE_CMD_EVENAI_EXIT` sub 8 |

  Reply to sub 2/3/4: `54 0A 00 SEQ <sub> <total16> <idx16> C9` (10 B)
  (`F:ble/ble_proto.c` case `BLE_CMD_EVENAI`). The 0x54 total-length field is checked
  against the BLE length; text over 0x200 bytes is refused (`CA`). No 0x54 session is in
  the logs, so these templates are APK-only.
- Consequence for the plan: scenario **text** (`0x4E` style 7) tests a command the
  official app does not send; the app's AI screen is `0x54` sub 3 (see Q4).

### 5.3 `0x04` whitelist and `0x4B` notification chunking
| | `0x04` (`Proto.sendNewAppWhiteListJson`, `_getPackList`) | `0x4B` (`Proto.sendNotify`, `_getNotifyPackList`) |
|---|---|---|
| Lens | L only | L only |
| Packet | `04 <count> <index> <≤177 JSON bytes>` | `4B 00 <count> <index> <≤176 JSON bytes>` |
| Max packet | 180 B | 180 B |
| Index | from 0 | from 0 |
| Flow | next chunk after the reply; `04 CB` = more, `04 C9` = done, `04 CA` = error | next chunk after the reply; `4B CB` = more, `4B C9` = done (20 B) |
| Timeout | (not seen in logs) | 1000 ms (`send Timeout L4b of 1000`) |
| JSON | `{"calendar_enable":bool,"call_enable":bool,"msg_enable":bool,"ios_mail_enable":bool,"app":{"list":[{"id":"…","name":"…"},…],"enable":true}}` | `{"ncs_notification":{"msg_id":N,"action":0,"app_identifier":"…","title":"…","subtitle":"","message":"…","time_s":N,"date":"YYYY-MM-DD hh:mm:ss","display_name":"…"}}` |
| Example | `L:2025_11_08.txt:1128-1140` (2 chunks: 180 + 88 B) | `L:2025_11_11.txt:1432-1440` (180 + 85 B) |

- Package ids are cut to 31 characters in both (`nodomain.freeyourgadget.gadgetb`),
  matching the firmware's 31-byte fields (plan 2.2).
- `time_s` is the real UTC epoch (`1762899959` = 2025-11-11 22:25:59 UTC for a local
  14:25:59 PST `date`).
- `0x4C` clear: `4C <msg_id u32 BE>`, L only, no wait (`A:Proto.removeNotify`;
  `4C 00 00 01 A8` -> `4C C9` `L:2025_11_12.txt:3847-3848`).
- The glasses answer an unknown app with `F6 <total> <index> <JSON chunk>` on L
  (`{"whitelist_app_add": {"app_identifier": …, "display_name": …}}`,
  `L:2025_11_12.txt:3282`, `F:notify/notification.c`). Not in the notes.

### 5.4 `0x06` dashboard set
Header `06 <len16 LE> SEQ <sub>`; sent L then R with `sendBothSide` (each lens waits for
its reply; on failure up to 3 retries, which can show as 4 identical sends to the lens
that answers - `L:2026_01_02.txt:600-609`). Templates `A:Proto.*` `[06 00 00 00 <sub>]`.

| Sub | App function | Bytes seen | Notes |
|---|---|---|---|
| 1 time + weather | `dashboardBaseInfo` (retryCount 3) | `06 16 00 SEQ 01 <u32 LE seconds> <u64 LE milliseconds> <icon> <temp> <b19> <b20> 00` (22 B) | Both time fields are **local wall-clock time encoded as if it were UTC** (`4E F5 14 69` = 2025-11-12 20:59:58 for a local 20:59:58 PST log time, `L:2025_11_12.txt:567`). No weather: icon/temp `FF FF` (`L:…12.txt:567`); with weather `10 14` (icon 0x10 sunny, 20 °C, `L:2025_11_08.txt:1243`), `0A 0B` (`L:2025_11_22.txt` 19:33:00). `<b19> <b20>` were `01 01` in every session; meaning per `N:Time and Weather Set` is C/F and 24h/12h (not varied in the logs). |
| 6 pane mode | `configDashboardMode` (retryCount 3, timeout 2 s) | `06 07 00 SEQ 06 <mode> <pane>` | log text pairs: minimal+stocks = `02 01` (`L:2025_11_08.txt:1074`), dual+stocks = `01 01` (`L:2025_11_12.txt` 20:59:58.218), dual+calendar = `01 03` (`L:2025_11_22.txt:390`). Matches `N:Dashboard Mode IDs`. |
| 3 calendar | `configDashboardCalendar` | `06 0C 00 SEQ 03 01 00 01 00 01 03 02` (no event?), `06 37 00 SEQ 03 01 00 01 00 01 03 03 01 01 15 "Tennis class w/ Garth" 02 0F "Tmr 08:30-09:…" 03 …` | count/index are u16 LE from 1. The `01 03 02` vs `01 03 03` prefix differs from the notes' fixed `01 03 03` (Q6). |
| 4 stocks | `configDashboardStock` | `06 BD 00 SEQ 04 <count16> <idx16> …` (189-B chunks; the 189-B TX example in section 8 is a sub 3) | chunked; RX `06 BD 00 D6 04 0B 00 01 00 00` (10 B, 11 chunks) `L:2025_11_12.txt:10338` |
| 5 news | `configDashboardNews` | `06 90 00 SEQ 05 01 00 01 00 …` (RX `L:2025_11_12.txt:8403`) | chunked |
| 7 canvas / map | `configCityWalkData`, `configCityWalkMapData`, `configCityWalkLoading` | `06 90 00 SEQ 07 01 00 01 00 01 04 03 AC 00 34 00 …` (144 B = 32x32 icon, x=0xAC, y=0x34, `L:2026_01_02.txt:1385`), `06 69 00 SEQ 07 24 00 24 00 …` (`L:2026_01_02.txt:1366`), `06 0C 00 SEQ 07 01 00 01 00 01 04 00` (`L:2026_01_02.txt:784`) | `N:Pane Canvas Set` layout fits the 144-B packet |
| 2 weather only | none | not seen | no builder found |

Replies: 6 B `06 <len16> SEQ <sub> 00` for single packets, 10 B
`06 <len16> SEQ <sub> <count16> <idx16> 00` for chunked ones (examples in section 8).

### 5.5 Sequence numbers
- One app-wide counter, incremented per packet built: `A:Proto._getSyncId` is called by
  the `06` (`dashboardBaseInfo`, `configDashboardMode`, the stock/news/calendar/map
  senders), `0A` (all `navigate*`), `1E` and `26` sub 1/6/7 builders. The `22`, `39` and
  `3D` packets take their values from the same sequence in the logs (they do not call
  `_getSyncId` directly; inlined access **(guess)**). The same value goes to L and R for a
  both-side command. Gaps are normal (other callers take values): `02, 02, 05, 05, 08, 08,
  09, 0A, 0B` in `L:2025_11_08.txt:956-1350`.
- `0x26` sub 2 and sub 8 and `0x08` sub 4 in the bring-up carry `00` on the first
  bring-up after app start and `01` on the next one (`L:2025_11_08.txt:1060,1175,1180`
  vs `2487,2587,2592`) - a separate counter **(guess)**. `0x26` sub 6 uses the global one
  (`26 07 00 11 06 02 64`, `L:2025_11_09.txt:1720`).
- Firmware echoes `SEQ` in replies and does not check it (`F:ble/ble_proto.c`, e.g.
  `BLE_CMD_STATUS` logs `received sync id`).

### 5.6 `0x1E` quick note
| Bytes | Meaning (app function) | Evidence |
|---|---|---|
| `1E 10 00 SEQ 03 01 00 01 00 <slot> 00 01 00 01 00 00` | empty note in slot 1..4 (`setGlassQuickNoteText` / `sendNoteTextSubcontract`) | `L:2025_11_12.txt:651-676`; reply `1E 10 00 SEQ 03 01 00 01 00 00` (`:675`) |
| `1E 20 00 SEQ 03 01 00 01 00 01 01 0C "testing Your" 06 00 "Oh wow"` | note with title and text | `L:2025_11_22.txt:682` |
| `1E 06 00 SEQ 01 01` | record info get (`getGlassRecordInfo`), R | `L:2025_11_12.txt:680`; reply `1E 06 00 00 01 00` (`L:2025_11_11.txt:1232-1233`) |
| `1E … SEQ 02 …`, `1E 06 00 SEQ 04 <id>` | record download / delete (`getGlassRecord`, `deleteQuickNoteRecord`) | glasses send `1E C8 00 00 02 3E 00 <idx16> 01 <audio>` (200 B) `L:2025_11_22.txt:20110` |
| `1E … 07/08/09/0A` | streaming quick note start / text, stop / heartbeat / tips | APK templates only |

The glasses announce a recording with `21 0F 00 01 01 01 01 <u32 LE timestamp> <u32 LE crc>`
on R (`L:2025_11_22.txt:20093`; app log `_tryParserRecords id=1 timestamp=1763842573
crc=2569911024`). Not in the notes or in `ble_cmd.h`.

### 5.7 `0x0A` navigation (`L:2026_01_03-navigation.txt`, app 1.6.3)
| Sub | Bytes | Lens | Evidence |
|---|---|---|---|
| 0 init | `0A 06 00 SEQ 00 01` | L, R | `:2716,2718` (`Proto.navigateStart`) |
| 1 trip status | `0A <len16> SEQ 01 <icon> <x u16 LE> <y u16 LE> "15 min\0" "5km\0" "Eden Bower Court \0" "111m\0" "0.0km/h\0"` (52 B) | L, R | `:2783` (`navigateSendRouteInfo`); `03 D3 00 7B 00` = icon 3, x 211, y 123 per the app log line before it (`sendRouteTextData data={… icon: 3, x: 211, y: 123 …}`) |
| 2 overview map | `0A C2 00 SEQ 02 <total16> <idx16> 01 …` (194 B chunks, 9 chunks) | L, R | `:2829` (`navigateSendDetailsImage`) |
| 3 panoramic map | `0A C3 00 SEQ 03 <total16=0x5A> <idx16> …` (195 B chunks) | L, R | `:2868` (`navigateSendOverviewImage`) |
| 4 sync | `0A 06 00 SEQ 04 <beat>`, beat 1, 3, 5, … (+2), about 1 s apart | **R only** | `:2736-2774` (`navigateHeartBeat`) |
| 5 exit | `0A 06 00 SEQ 05 01` | L, R | `:6266` (`navigateExit`) |
| 6 arrived | `0A 1A 00 SEQ 06 02 "Navigation Complete\0"` (26 B) | L, R | `:6237` (`navigateArrive`) |
Replies: `0A 06 00 SEQ <sub> 00` or 10/11-byte chunk acks (section 8).

### 5.8 `0x15` file upload / bitmap
- The app has **no** image upload in normal use. `0x15` is built only by a hidden font
  update (`A:Dfu.upgradeFont` picks a file, `A:Dfu._updateFont`): it first sends `17`
  to both lenses (`Proto.upgradeMode`), waits 4 s, then packets `15 <seq & FF> <data>`,
  5 ms apart, then `20 0D 0E` (6000 ms timeout), then `16 <CRC32/XZ, 4 bytes BE>`.
- Packet size and the storage address `00 1C 00 00` of `N:File Upload (0x15)` are not
  visible in the app code (the address is probably inside the font file **(guess)**).
  The bitmap layout in the notes comes from Even's public demo app, not from this APK.

### 5.9 Other commands the app sends
| Bytes | App function | Lens | Evidence |
|---|---|---|---|
| `01 <level 0..0x2A> <auto>` | `setBrightness` | R, no wait | APK; `01 2A 00` -> `01 C9` in `reference_material/logs/2025_07_27_2.log:12550-12551` (app 1.6.1) |
| `03 <0A off / 0C on> <01 / 00>` | `setDisplayMode` (silent mode) | both | `L:2025_11_08.txt:1358`, `L:2025_11_12.txt` (user toggles `03 0C 00`). Byte 2 = 1 suppresses the "do not disturb" picture when leaving silent mode (`F:threads/ble_req.c` case `BLE_CMD_SILENT_MODE_SET`) |
| `0B <angle> 01` | `setEyeGlassAngle` | R | section 3.2 |
| `0E 01` / `0E 00` | `micOn` / `micOff` (1000 ms timeout) | R in the only logged session; chosen at run time (Q7) | `L:2025_11_12.txt:1507,3359`; reply `0E C9 01` |
| `0D <sub> 01 00 …`, `0F <sub> 01 00 …`, `1C 00 04 02` | translate source / target / state | L, R | `L:2025_11_12.txt:1496-1522,3238,3263` |
| `10 05 00 SEQ 01 01`, `10 07 00 SEQ 02 00 00` | head-up calibration clear / set | L, R | `L:2025_11_09.txt:1151,1162`; reply `10 06 00 SEQ <sub> C9` |
| `14 <0/1>` | `setAncsStatus` | L | APK only |
| `17` | `upgradeMode` (OTA / font) | both | `L:2025_11_08.txt:1596` (before the OTA) |
| `18` | `exit` (close running feature) | L, R | `L:2025_11_12.txt:3386` |
| `1F <..> <..>` | `setOnboardingOrder` | L then R | APK only |
| `22 05 00 SEQ 01` | `fetchDashboardData` | R | section 3.1 |
| `24 12 00 SEQ 06 …`, `25 06 00 SEQ 04 <n>`, `09 …` | teleprompter pause / heartbeat / screen (`startTeleprompt` `09 … SEQ 01`, `sendTeleprompterRunDot` `09 10 00 SEQ 02`, `stopTelepromt` `09 06 00 SEQ 05 01`) | R / both | APK templates only |
| `26 05 00 SEQ 01`, `26 06 00 SEQ 04 x`, `26 06 00 SEQ 05 x`, `26 07 00 SEQ 06 02 x`, `26 06 00 SEQ 07 x` | `deviceReset`, `setBrightnessLUM`, `setDoubleTapFunction`, `setGlassLum`, `setPressHoldMode` | various | APK templates; `26 07 00 11 06 02 64` `L:2025_11_09.txt:1720` |
| `27 <0/1>` | `setConfigWearCheck` | both, no wait | APK only |
| `34` | `getLegSn` | L, R | reply `34 34 "S110LAAL290026" 00…` `L:2025_11_11.txt:1672` |
| `47` | `sendUnpair` | L, R | `send Timeout L47/R47 of 500` in the logs |
| `50 06 00 00 01 01` | `featureRequestStart` (firmware: dashboard lock) | R | `L:2025_11_11.txt:1313-1314` (echo reply) |
| `51 06 00 SEQ <x> 01` | `_sendEnableIntoFunction` | | APK only |
| `52 06 00 SEQ 01 x`, `52 … SEQ 02 …`, `53 06 00 SEQ 03 x` | transcribe status / text / heartbeat | | APK only |
| `#r` | `restart` (also native, section 1) | one lens | APK |

Not sent by the app at all (no builder in `libapp.so`, none in the logs): `02`, `05`, `07`
countdown, `2D`, `2E`, `33`, `35`, `36`, `49`, `4A`, `4E`, `58` calendar next-up.
Built but not seen in any log: `14`, `1F`, `27`, `38` (`getAncsStatus`, L), `51`-`56`, `09`,
`24`, `25`.

## 6. Request mechanics

### 6.1 Queues, timeouts, retries
- One request queue per lens; a request is sent when the previous one on that lens got
  its reply or timed out (`request key: …` then `send` then `receive`, every bring-up
  above). L and R run concurrently (`L:2025_11_12.txt:430-431`: `37` to L and `3E` to R
  in the same millisecond).
- Default reply timeout 500 ms (`A:BleManager.request` default `timeoutMs` 500; 47 of the
  logged timeouts are `of 500`). Others seen: `2B` 1000, `26` 1000, `4B` 1000, `32` 1500
  (2 attempts), `10` 200 (`requestRetry` default), `54` L 2000 / R 4000, `4F` 3000,
  `20 0D 0E` 6000.
- `sendBothSide` (06, 26, 3D, 1E …): L first, then R, each waiting for its reply, with
  `retryCount` 3 for the dashboard and language commands (`A:Proto.dashboardBaseInfo`,
  `configDashboardMode`, `appSetting`).
- Packets sent with `BleManager.sendData` are fire-and-forget (the reply still arrives and
  is logged, but nothing waits for it): `01` (`setBrightness`), `0B` (`setEyeGlassAngle`),
  `08 … 03` (`setHeadUpType`), `26 … 05` (`setDoubleTapFunction`), `27`, `4C`, `#r`
  (`A:` summaries of those functions call `sendData`, not `request`). `17` and `19` use
  `BleManager.sendBoth` (requestRetry, 500 ms, both lenses).

### 6.2 What a reply must look like for the app to accept it
- Keyed by the first byte and the lens (`request key: R2c`); `useNext` requests (`#t`)
  take the next packet from that lens.
- For `2C 01` the app parses the version (section 2) and disconnects on `0.0.0`.

## 7. Firmware cross-checks done for this file
| Claim | Firmware | Result |
|---|---|---|
| `3E` reply is `3E C9` + raw struct, 286 B | `ble_process_get_req` `BLE_CMD_BURIAL_POINT_GET` | yes; logs 286 B |
| `F5 12` carries the brightness level, master only | `deal_event_to_phone` case `0x12`; `check_work_mode` returns before it on the slave | yes; logs: all 49 `F5 12` from R with values `00`..`0C` |
| `#t` reply 200 B ASCII | `spec_ble_command_hook` `#t` (`char out[200]`) | yes |
| `39` reply 6 B echo + running app | `BLE_CMD_RUNNING_APP_GET` | yes |
| `22 05 … 01` reply 8 B | `BLE_CMD_STATUS` | yes |
| `08` sub 3 = set, sub 4 = get | `BLE_CMD_HEAD_UP_ACTION_SET` | yes (notes say "local/global") |
| `2C 01` / `2C 02` Android / iOS | `BLE_CMD_DEVICE_INFO_GET` | yes |
| `4D` gives the TX semaphore, `F5 11` after it | `ble_req.c` `BLE_CMD_MTU_SET`, `threads.c:check_work_mode` | yes |
| `0x54` sub 2/3/4 header sizes 11/12/10 | `BLE_CMD_EVENAI` | matches the app's templates |

## 8. Command ids in the even_logs 1.6.6 sessions

Over all distinct files (`2025_11_08, 11_09, 11_11, 11_12, 11_22, 2026_01_02, 01_03-navigation,
01_10, 01_14, 01_17`). "Notes" says whether `N:` describes the packet as the app uses it.

| Id | Dir | Lens | Example (truncated) | Where | Notes |
|---|---|---|---|---|---|
| `03` | TX | L,R | `03 0C 01` | `2025_11_08.txt:1358` | yes (3rd byte undocumented) |
| `03` | RX | L,R | `03 C9 00…` | `…08.txt:1360` | yes |
| `04` | TX | L | `04 02 00 7B 22 63 61 6C …` (180) | `…08.txt:1130` | yes |
| `04` | RX | L | `04 CB` / `04 C9` / `04 CA` (2 B) | `…08.txt:1131,1140`, `…12.txt:6308` | partly (CB not described for 04) |
| `06` | TX | L,R | `06 16 00 09 01 98 30 0F 69 …` | `…08.txt:1243` | yes (sub 3/4/5/7 partly TODO) |
| `06` | RX | L,R | `06 07 00 08 06 00`, `06 0C 00 29 03 01 00 01 00 00` | `…08.txt:1076`, `…12.txt:1117` | layout in notes differs (6/10 B) |
| `08` | TX/RX | R | `08 06 00 00 04 00` | `…08.txt:1180-1181` | wrong meaning (get, not set) |
| `0A` | TX | L,R | `0A 06 00 6D 00 01`, `0A 34 00 75 01 03 D3 …` | `2026_01_03-navigation.txt:2716,2783` | yes; sub 6 wrong |
| `0A` | RX | L,R | `0A 06 00 6D 00 00`, `0A C2 00 78 02 09 00 01 00 00` | `…navigation.txt:2717,2833` | no |
| `0B` | TX | R | `0B 14 01` | `…08.txt:1149` | yes |
| `0B` | RX | R | `0B C9 00…` | `…08.txt:1152` | yes |
| `0D` | TX/RX | L,R | `0D 01 01 00 02 00 00 20 0D 20 0D "Hello."` / `0D C9 00 01 …` | `…12.txt:3263,1522` | no (TODO) |
| `0E` | TX/RX | R | `0E 01` / `0E C9 01 …` | `…12.txt:1507-1508` | yes (but says Left) |
| `0F` | TX/RX | L,R | `0F 01 01 00 00 00 00 20 0D 20 0D <UTF-8>` / `0F C9 00 01 …` | `…12.txt:3238,1513` | no (TODO) |
| `10` | TX/RX | L,R | `10 07 00 02 02 00 00` / `10 06 00 01 01 C9 …` | `…09.txt:1162,1153` | partly (scratch section) |
| `17` | TX/RX | L,R | `17` / `17 C9 …` | `…08.txt:1596-1597` | yes |
| `18` | TX/RX | R | `18` / `18 C9 …` | `…12.txt:3386-3387` | TODO |
| `1C` | TX/RX | L,R | `1C 00 04 02` / `1C C9 …` | `…12.txt:1496-1497` | no |
| `1E` | TX | L,R | `1E 10 00 15 03 01 00 01 00 01 00 01 00 01 00 00` | `…11.txt:1194` | TODO |
| `1E` | RX | L,R | `1E 10 00 15 03 01 00 01 00 00`, `1E C8 00 00 02 3E 00 01 00 01 …` (200) | `…11.txt:1195`, `…22.txt:20110` | no |
| `21` | RX | R | `21 0F 00 01 01 01 01 0D 1A 22 69 F0 BA 2D 99` | `…22.txt:20093` | **no** |
| `22` | TX | R | `22 05 00 0A 01` | `…08.txt:1250` | TODO ("Status Get") |
| `22` | RX | R | `22 05 00 0A 01 00 01 00` (reply), `22 0A 00 00 01 00 00 02 01 01` (head up), `22 08 00 00 02 01 03 01` (tap) | `…08.txt:1253`, `…11.txt:1179`, `…22.txt:10396` | unsolicited forms yes; reply no |
| `23` | TX | l,r | `23 74` | `…08.txt:908` | yes |
| `26` | TX | L,R | `26 08 00 00 02 00 05 09`, `26 06 00 00 08 01`, `26 07 00 11 06 02 64` | `…08.txt:1060,1175`, `…09.txt:1720` | partly (sub 6 is 7 B; seq) |
| `26` | RX | L,R | `26 06 00 00 02 C9 …` | `…08.txt:1063` | yes |
| `29` | TX/RX | R | `29` / `29 65 13 01 …` | `…08.txt:996,999` | yes |
| `2A` | TX/RX | R | `2A` / `2A 68 01 …` | `…09.txt:330,340` | **notes say "not used by the stock app": wrong** |
| `2B` | TX/RX | L,R | `2B` / `2B 69 0A 08 …` | `…08.txt:1002-1003` | yes |
| `2C` | TX/RX | L,R | `2C 01` / `2C 66 64 64 EF 88 16 00 00 00 01 06 03 …` | `…08.txt:544-545` | yes (byte meaning partly) |
| `32` | TX/RX | R | `32` / `32 6D 14 01 …` | `…08.txt:1139,1144` | reply byte 1 is `6D`, not `C9` |
| `34` | RX | L,R | `34 34 53 31 31 30 4C 41 41 4C 32 39 30 30 32 36 …` | `…11.txt:1672` | yes |
| `37` | TX/RX | L,R | `37` / `37 37 38 00 00 00 01 …` | `…08.txt:693,695` | yes |
| `39` | TX/RX | L,R | `39 05 00 02 01` / `39 05 00 02 01 00` | `…08.txt:956-957` | TODO (scratch has examples) |
| `3A` | TX/RX | L,R | `3A` / `3A C9 01 …` | `…09.txt:867,876` | yes |
| `3B` | TX/RX | R | `3B` / `3B C9 05 09 …` | `…08.txt:1045-1046` | yes |
| `3C` | TX/RX | L | `3C` / `3C C9 01 06 …` | `…08.txt:1151,1153` | yes |
| `3D` | TX/RX | L,R | `3D 06 00 0E 01 02` (echo) | `…08.txt:1605-1606` | yes |
| `3E` | TX/RX | R | `3E` / `3E C9 61 7D 97 D9 …` (286) | `…08.txt:694,701` | **reply is a raw struct, not JSON** |
| `3F` | TX/RX | L,R | `3F 05` / `3F 05 C9 00 …`, `3F 06` / `3F 06 C9 64 …` | `…08.txt:1183-1184`, `…09.txt:1703-1704` | partly |
| `4B` | TX | L | `4B 00 02 00 7B 22 6E 63 73 5F …` (180) | `…11.txt:1436` | yes (chunk = 176 JSON bytes) |
| `4B` | RX | L | `4B CB …` / `4B C9 …` (20) | `…11.txt:1437,1440` | partly (CB) |
| `4C` | TX/RX | L | `4C 00 00 01 A8` / `4C C9 …` | `…12.txt:3847-3848` | yes |
| `4D` | TX | L,R | (native) `ble_L-> send 0x4d 251, retry:0` | `…08.txt:429` | yes |
| `4D` | RX | L,R | `4D C9 00 …` (20) | `…08.txt:2022` | yes |
| `4F` | TX/RX | L,R | `4F 01 06` / `4F C9 01 00 …` | `…08.txt:1159-1160` | yes |
| `50` | TX/RX | R | `50 06 00 00 01 01` (echo) | `…11.txt:1313-1314` | partly (??) |
| `6E` | RX | L,R | `6E 65 74 20 62 75 69 6C 64 …` (200, = "net build…") | `…08.txt:909` | yes (as raw ASCII) |
| `F5` | RX | L,R | `F5 11 00…` (21 B) and `00 02 03 06 07 08 09 0A 0B 0E 0F 11 12 1E 1F` | `…08.txt:536` etc. | `12` wrong in notes; `01 04 05 17 18 20` not seen |
| `F6` | RX | L | `F6 07 00 7B 22 77 68 69 74 65 6C 69 73 74 5F 61 70 70 5F 61` | `…22.txt:2028` | **no** |

All F5 events are 21 bytes (`F5 <id> <arg> 00…`). Payload bytes seen: `0A <pct>`, `0F <pct>`,
`09 <0/1>`, `0E <0/1>`, `12 <level>`; the rest `00`.

Ids the notes describe but the 1.6.x logs never show: `01` (only in the 2025-07 logs),
`02`, `05`, `07`, `09`, `14`, `15`, `16`, `1F`, `20`, `24`, `25`, `27`, `2D`, `2E`, `33`,
`35`, `36`, `38`, `47` (only as a timeout line), `4E`, `51`-`56`, `58`, `F1`, `F4`. Of these
the app has builders for `01 09 14 15 16 1F 20 24 25 27 38 47 51 52 53 54 55 56`
(section 5); `F1` audio is handled natively (202-byte packets, `D:w7.l.Z`).

## 9. Corrections

To the notes (`N:`):
1. `0x3E` reply: `3E C9` + raw `struct bp`, 286 B (not JSON).
2. Event `F5 12`: brightness level from the master, not a long press.
3. `0x08` head-up action: byte 4 is a sub-command, `03` = set, `04` = get; the notes'
   "Local / Global" reading is wrong (`F:` and `A:Proto.setHeadUpType` / `getHeadUpType`).
4. `0x2A` anti-shake get *is* used by the stock app (`A:Proto.getEIS`, to R).
5. `0x0A` arrived is `0A 1A 00 SEQ 06 02 "Navigation Complete\0"`; sync goes to R only;
   in trip status the X and Y positions are u16 LE (notes: one byte each).
6. `0x0E` microphone was sent to R in the only logged session (notes: Left).
7. `0x4B` / `0x04` chunk sizes: 176 / 177 JSON bytes + 4 / 3 header bytes = 180-B packets
   (notes say "180 byte segments" of JSON); intermediate chunks are answered `CB`.
8. `0x32` reply is `32 6D <angle> <level>`, not `32 C9 <angle>`.
9. `0x26` sub 6 (lum coefficient) has a 7-byte set form `26 07 00 SEQ 06 02 <v>`
   (`A:Proto.setGlassLum`; `L:2025_11_09.txt:1720`) and a 6-byte enter/exit form
   `26 06 00 SEQ 06 <x>` (`A:Proto.glassLumSettingEnterOrExit`); double tap is sub 5
   (`A:Proto.setDoubleTapFunction`, `F:ble_cmd.h` `HW_SUB_DOUBLE_TAP_ACTION`), while the
   notes' heading says 0x06 and its example `04`.

To the plan (`tests/PLAN.md`):
1. 7.2 "heartbeat (0x25…)": the app has no link heartbeat; keep-alive is `2C 01` every 10 s
   (foreground) or `2B` every 5 s (background); `0x25` is the teleprompter heartbeat.
2. 7.2 / 7.3 scenario 5: `0x4E` is never sent by app 1.6.5; its AI text is `0x54` sub 3.
3. 7.3 scenario 2: `4D FB` is conditional (only if `F5 11` is late); with a normal MTU
   exchange `F5 11` comes without it.
4. 7.3 scenario 3: the version in `2C` is binary `01 06 06` at reply bytes 7..9 (R) and
   10..12 (L).
5. Section 1: log TX hex is cut at 50 bytes, RX is complete (not "about 20 bytes").
6. 7.3 scenario 11: the app only uploads `0x15` data in the hidden font-update path.

Commands the app uses that plan 7.2 does not list: `23 74` (`#t`, every bring-up), `22` as a
GET (`22 05 00 SEQ 01`), `08` sub 4 (get), `10` sub 1/2, `17`, `18` (listed under content
only), `1C`, `1F`, `34`, `37` (listed), `3E`, `47`, `50` (app name "feature request start"),
`51`, `52`, `53`, `54` sub 1-4, `55`, `56`, `#r`. Glasses-to-phone ids missing from 7.2:
`6E` (`#t` reply), `21` (quick-note record), `1E` record data, `F6` (`whitelist_app_add`),
`4D C9`.

## 10. How the APK was read (reproducible)

All extraction into a scratch directory; the archive's content was only read, never run.
1. `unzip` the xapk, then `config.arm64_v8a.apk` (-> `lib/arm64-v8a/libapp.so`, Dart
   3.5.3, snapshot hash `80a49c7111088100a233b2ae788e1f48`) and `com.even.g1.apk`
   (-> `classes*.dex`).
2. `python3 -I ai_helpers/apk_tools/dart_snapshot.py libapp.so snap.pickle` (now selects
   the 3.5.3 class-id table by hash; 457 603 objects, 45 409 code objects).
3. `python3 -I ai_helpers/apk_tools/dart_disasm.py snap.pickle libapp.so '.' --lib '^package:even/' --max 100000 > dis.txt`
   (annotated ARM64 via `llvm-mc`), then
   `python3 -I ai_helpers/apk_tools/dart_byte_templates.py dis.txt '^Proto\.'` for the
   packet templates quoted above. Caution: Array elements are Smi-tagged (value*2),
   Uint8List bytes are raw; the template tool handles both, raw `mov` immediates in
   `dart_disasm.py` output must be read with that in mind.
4. Native layer: `ai_helpers/apk_tools/dex_tools.py` (string/const level) on
   `classes.dex`, class `w7.l`, `w7.l$a`; branch structure read with a throwaway
   Dalvik disassembler.

## 11. Open questions

- **Q1 ATT MTU.** The app calls `requestMtu(251)`. The Jan 2025 captures (older app,
  fw 1.4.5/1.5.0) show the phone's stack sending 517 and the glasses answering 498. In
  1.6.6, `mtu_updated` with tx == 498 calls `change_work_mode(1)` (DFU mode; in that mode
  `check_work_mode` reports only `F5 11`), and the 1.6.x logs show the full event series
  after `F5 11`, so those sessions did not end at 498. What the Pixel's stack actually
  negotiated with 1.6.6 is not in any capture. The plan's MTU 251 matches the app's
  request; a 517/498 phone would put 1.6.6 into work mode 1 (`F:ble/ble_ancs.c:mtu_updated`).
- **Q2** Whether the 10-attempt `#r` reboot (section 1 step 5) can trigger in practice:
  the counter is per `w7.l` object and reset only by `F5 11`.
- **Q3** The simulator's virtual phone heartbeat `25 06 00 SEQ 04 SEQ` is a teleprompter
  position packet for the firmware (`BLE_CMD_TELEPROMPTER_POSITION_SET`). Whether 1.6.6
  ignores it outside the teleprompter was not checked; an app-faithful phone would send
  `2C 01` every 10 s instead.
- **Q4** Plan scenario **text** uses `0x4E`; the app uses `0x54`. Keep `0x4E` for
  third-party apps, but the app-faithful AI scenario needs `0x54` sub 1-5 vectors
  (APK templates only, no log).
- **Q5** The second `39` pair in every bring-up (SEQ+2) comes from a second caller that
  was not identified.
- **Q6** `0x06` sub 3 prefix after the chunk fields: `01 03 02` (no event) vs `01 03 03`
  (events); the notes treat `01 03 03` as constant.
- **Q7** Which lens gets `0E 01`: the code picks the side at run time from a setting; the
  only logged case is R.
- **Q8** `0x26` sub 2 values: the app's display setting `(false, 3, 8)` became bytes
  `00 05 09` and `(false, 2, 8)` became `00 06 09` (`L:2025_11_08.txt:1049-1060`,
  `L:2025_11_12.txt` 20:59:58). The mapping (height byte = 8 - h, depth byte = d + 1)
  is a **guess** from two samples; sessions also sent `00 08 01` and `00 06 01`.
- **Q9** Byte 19/20 of `06` sub 1 (`01 01` in every session) were never varied; the
  C/F and 12/24 h meaning is from the notes only.
- **Q10** `0x21` (quick-note record announcement) has no name in `ble_cmd.h`; its firmware
  sender was not located for this file.
- **Q11** Which lens answers `#t`: where the two requests are far enough apart to tell,
  the first 200-byte `6E` is logged from R 34-92 ms after `l23` and *before* `r23` is
  sent, and the L reply follows `r23` by only 6-20 ms (`L:2025_11_12.txt:452-460`,
  `L:2025_11_08.txt:908-913`). Either the lowercase request goes to the other lens than
  its letter says, or the log's lens attribution for these packets is off. The firmware answers `#t` on the lens that
  received it (`F:ble/ble_proto.c:spec_ble_command_hook`). A scenario should accept one
  `6E` reply from each lens without asserting the pairing.
