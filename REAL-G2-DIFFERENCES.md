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

## Input, menu and system pages (`src/ui/input.c`, `sys_menu.c`, `sys_pages.c`, `hub/hub_question.c`)

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| 24 | Slides | The touch bar is a slider: a slide forward (page event 0x44: next, down) and back (0x45: previous, up), with distance and speed | No slider: the left bar's tap is the slide forward where the page has something to slide through, three taps on either bar are the slide back; every slide is one step (28 px of text, one row) | G1 hardware |
| 25 | Double click | Reported at the second tap's release | Reported 300 ms after it, once no third tap followed (the triple tap must not also be a double click) | Another gesture for the slide back |
| 26 | Slide forward on a text that fits its box | The page's owner (an EvenHub app) gets SCROLL_BOTTOM | The left bar's tap is a click there (source: left bar), as the suite's `evenhub_text_events` claims; SCROLL_TOP comes with the triple tap | Decide which the left tap should be on such a page (`HUB_CF_SLIDES`) |
| 27 | Menu rows | A 24 x 24 icon before each launcher entry (dim, white in focus) | No icons: the G1 has none; the names stand where a G2 has them (x 63) | Menu icons |
| 28 | Menu marks | Icons: chevron on a row that opens a level, check mark on the option in force, an animated spinner on the one asked for, an arrow in the row that leads back | The font's ">", "✓", "..." and "<" in their places | Icons |
| 29 | Menu movement | The list scrolls in 200 ms, a picked row grows and shrinks for 150 ms, a sub level slides in over 250 ms | Instant | Animations (cosmetic) |
| 30 | Long names | End in "..." at the label's width | Cut at the label's width | A per-line "..." in the hub's text |
| 31 | Menu over an app | The page under it is dimmed to 50 % | Not dimmed | Dimming in the hub renderer |
| 32 | Menu over the dashboard | The dashboard stays, dimmed, beside the menu | The dashboard gives way and comes back when the menu closes | Draw the menu over the dashboard screen |
| 33 | Feature menu: the apps' entries | Teleprompter: scroll mode, end session. Navigation: travel mode, end session. Translate: language. Conversate: interface, translation, end session. Terminal: view options. EvenHub: the page's own menu | Navigation's two and the teleprompter's scroll mode; the others show the fixed rows only ("Display off", "Brightness", "Close") | Register the rest (`sys_menu_set_app_items()`) |
| 34 | Display off | Fades out in 250 ms and powers the panel down | A black page over the app's, the panel stays powered | Panel power from the hub's screen |
| 35 | Brightness page | A 24 x 24 sun icon over the level's bars | The G1's 20 x 26 sun icon in its place | The G2 icon |
| 36 | Close question | An 18 x 18 arrow icon left of the option in focus | The font's ">" | The icon |
| 37 | System hint | A 24 x 24 icon before the text (the long-press hint's: a hand under a menu) | Text only, the pill as wide as the text | Hint icons |
| 38 | Shortcut question | Its own page (app 0x118), layout not read | The close question's layout with the title "Close A / and open B?" | Read `scf_rebuild_content` (2.3.2.14 0x615b14) |
| 39 | Legal page | Model names and regulatory marks, scrolled by a slide | Four lines of the G1's own text | The G1's regulatory text |

## Not compared yet

- The expanded widget pages (`dashboard_expand`, news detail, stock chart, health pages) and the
  other G2-style pages (notifications, Even AI, teleprompter, navigation, translate,
  conversate, terminal, QuickNote).
- The real glasses: everything above was compared in the simulator. The G1 panel shows 4-bit
  grey levels where the G2 has 8-bit ones; the dim levels (dots, unlit battery bars, bar dots)
  need a look on hardware.

Known differences in text layout for all G2-style pages (fonts, line breaking, scrolling, CJK,
emoji) are in `ai_helpers/fw2/g2fw/notes/rendering_spec.md`, part (b).
