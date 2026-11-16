# Differences from a real G2

What this firmware still shows differently from an Even G2, on the screens that follow the G2's
layout. The G2 reference is its firmware 2.3.0.24 (2.3.2.14 draws these screens the same way):
the positions and sizes come from its decompiled layout code, and the comparison images were
rendered from its own fonts and icons with `ai_helpers/fw2/g2fw/tools/dash_ref.py`. That tool
reads a G2 firmware image you supply and its output holds Even's artwork, so keep both out of
the repository.

Decision of 2026-11-15 (John): use the G1's own fonts and icons to get as close as possible, and
do not ship artwork taken from the G2 firmware. Most entries below follow from that. The other
entries are data the G1 does not keep, or features not built yet.

Each entry says what the G2 does, what we do, and what would close the gap.

## Dashboard: main page (`src/ui/screens/dashboard_g2.c`)

### Watch face (layout 1, the G2's default)

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| 1 | Clock digits | Its own 62-px digit font: each digit an 18 x 21 grid of 2 x 2 px dots, 3 px apart (53 x 62 px), 12 px between the two digits | Same grid, size, places and dots, but the segment shapes are the G1 clock font's (39-px font sampled onto the grid): corners, "1", "4", "7" differ | The G2 digit font |
| 2 | Date | 19-px font at (0, 1): "Sun 14" with caps 14 px high | The G1's 26-px text font at (0, 0): larger and about 5 px taller | A small font; the G1 has no text font under 26 px |
| 3 | Glasses battery | 31 x 10 icon at (169, 5): a "G" and five bars, lit in 20 % steps, the rest dim | Same shape and steps, drawn with rectangles; the "G" is our own stroke drawing | The G2 icons |
| 4 | Ring battery | Second icon beside the glasses one when a ring is paired | Not drawn: the G1 has no ring support | Ring support |
| 5 | Complication icons | 24 x 24: weather (16 kinds), bell, Bluetooth-off | The G1's 20 x 20 / 20 x 26 icons, centred in the 24 x 24 box | The G2 icons |
| 6 | Complication texts | 19-px font, temperature as "22℃" | G1 26-px font, temperature as "22°C" | A small font with ℃ / ℉ |
| 7 | Complication choice | The saved watch face picks the left and right complication (temperature, sunset, next rain, notifications, heart rate, steps, calories, SpO2, sleep) | Always temperature (left) and unread count (right), the G2's default | Read the watch face's cfg from the layout file (`svc_dashboard_ext.c` checks it but does not use it) |
| 8 | Other watch faces | Layouts 2 (digital, rows), 3 (dot-matrix hands), 4 (world clocks) and clock style 1 | Layout 1 only | Build them |
| 9 | Watch face side | Left, centre or right as the layout says | Left with a widget, centred without | Honour the layout's position |

### Tiles

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| 10 | Tile dots | Inactive dots 0x222222 at opacity 150 (about level 1) | Level 1 of 15 | Nothing; check on glasses |
| 11 | Tile frame | 1 px, radius 6, LVGL's anti-aliased corners | 1 px, radius 6, hard-edged corners | Grey corner pixels |
| 12 | Other tiles | All widgets of the layout, reached by a slide | Only the first widget's tile shows | Tile paging |
| 13 | Animations | Fade-in 250 ms; tile slide 390 ms with an end bounce; expand 352 → 576 px in 250 ms | Instant | Animations (cosmetic) |
| 14 | Behind another app | Borders and white text dim to 0x333333 | Not dimmed | Dim when an app overlays the dashboard |

### Widget tiles

| # | Widget | G2 | Ours | To close |
|---|---|---|---|---|
| 15 | All | Its own Latin font (line 27, baseline 5) with kerning | The G1's 26-px font, about 4 % wider and without kerning: long texts are cut ("...") or wrap a little earlier; glyphs differ | The G2 font (or its metrics: `CONFIG_HUB_G2_METRICS`) |
| 16 | Stock | Three stocks a page, the page following the expanded view; trend arrows 24 x 24 | The first three; the G1's 20 x 20 arrows; at most four stocks kept | Stock paging; keep more stocks |
| 17 | Calendar | Calendar, map-pin and clock icons beside title, place and time | Calendar and pin icons are the G1's; no clock icon beside the time (the G1 has none) | A clock icon |
| 18 | Calendar | "No calendar" vs "No upcoming events" decided by the app's calendar permission flag | Decided by the schedule state the app sent | Keep the permission flag |
| 19 | News | Publish time right-aligned on the source line ("09:41", or "11/14" before today) | No time: our news records do not keep it; the source takes the whole line | Keep `reportTime` |
| 20 | News | Loading: an animated spinner (25 frames) | "Loading..." text | A spinner |
| 21 | QuickList | Check icons (ring / check mark), empty-list icon (list sheet) | Ring and check mark drawn by us; empty list shows the G1 quick note icon | The G2 icons |
| 22 | QuickList | A task with a due time shows a second line ("Today, 09:00") | No time line: the task store keeps no times | Keep the tasks' times |
| 23 | Health | Icons for steps, calories, sleep, heart rate, SpO2 | The G1 has none: "Sleep", "Heart", "SpO2" written instead, steps and calories labels start at x 0 instead of 32 | Health icons |

## Not compared yet

- The expanded widget pages (`dashboard_expand`, news detail, stock chart, health pages) and the
  other G2-style pages (notifications, menu, Even AI, teleprompter, navigation, translate,
  conversate, terminal, QuickNote).
- The real glasses: everything above was compared in the simulator. The G1 panel shows 4-bit
  grey levels where the G2 has 8-bit ones; the dim levels (dots, unlit battery bars, bar dots)
  need a look on hardware.

Known differences in text layout for all G2-style pages (fonts, line breaking, scrolling, CJK,
emoji) are in `ai_helpers/fw2/g2fw/notes/rendering_spec.md`, part (b).
