# Differences from a real G2

What this firmware still shows differently from an Even G2, on the screens that follow the G2's
layout. The G2 reference is its firmware: the positions and sizes come from the decompiled
layout code of 2.3.0.24, and since 2026-11-16 from pictures of what 2.3.2.14 really draws, made
by running that firmware in an emulator (`ai_helpers/fw2/g2emu`, the frames and how each was
made in `ai_helpers/fw2/g2ref/INDEX.md`). The dashboard, the notification card, the menu and the
system pages were laid beside those frames with the same data (section "Compared with the
emulator" at the end). The frames and `ai_helpers/fw2/g2fw/tools/dash_ref.py`'s renders hold
Even's artwork, so keep them out of the repository.

Decision of 2026-11-15 (John): use the G1's own fonts and icons to get as close as possible, and
do not ship artwork taken from the G2 firmware. Most entries below follow from that. The other
entries are data the G1 does not keep, or features not built yet.

Each entry says what the G2 does, what we do, and what would close the gap.

## Dashboard: main page (`src/ui/screens/dashboard_g2.c`)

### Watch face

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| 1 | Clock digits (layout 1, clock style 0) | Its own 62-px digit font: each digit an 18 x 21 grid of 2 x 2 px dots, 3 px apart (53 x 62 px), 12 px between the two digits | Same grid, size, places and dots, but the segment shapes are the G1 clock font's (39-px font sampled onto the grid): corners, "1", "4", "7" differ | The G2 digit font |
| 2 | Date | 19-px font at (0, 1): "Sat 14" with capitals 14 px high (rows 2 to 15), wide letters | The G1's 26-px text font, its capitals from the same row 2 but 16 px high (rows 2 to 17) and thinner | A small font; the G1 has no text font under 26 px |
| 3 | Glasses battery | 31 x 10 icon at (169, 5): a "G" and five bars, lit in 20 % steps, the rest dim | Same shape and steps, drawn with rectangles; the "G" is our own stroke drawing | The G2 icons |
| 4 | Ring battery | Second icon beside the glasses one when a ring is paired | Not drawn: the G1 has no ring support | Ring support |
| 5 | Complication icons | 24 x 24: weather (16 kinds), bell, Bluetooth-off, sunset / sunrise, rain cloud / umbrella, heart, steps, calories, SpO2, sleep | The G1's 20 x 20 / 20 x 26 icons where it has one (weather, bell, Bluetooth-off, the heavy-rain icon as the rain cloud), centred in the 24 x 24 box; our own 16-px line drawings for the others | The G2 icons |
| 6 | Complication texts | 19-px font, temperature as "22℃" | G1 26-px font, temperature as "22°C"; in layout 1 a left text that would run into the right complication is cut with "..." | A small font with ℃ / ℉ |
| 8 | Clock style 1 (layout 1) and layout 2 | "HH:MM" in a 30-px digit font (layout 2 with clock type 0: a 32-px one), the colon a glyph of the font | Both in the G1's one 32-px digit font; the colon two 4 x 4 dots, 6 px from the digits | The G2 clock fonts |
| 8a | Watch face 3 | Two 26 x 26 dot-matrix icons with the hour and the minute hand, the time, date and weather line in its 19-px font, the date at y 226 above the weather line | The two faces are our own drawing (twelve dim dots, the hand four white dots); the G1's 26-px font, so the date stands at y 220 above the weather line | The G2 icons and font |
| 8b | Watch face 4 | Up to three world clocks: hand icons, city and time, date or UTC offset in a 12-px font | Shown as the built-in face (layout 1, stacked digits, temperature and unread count): its three lines a clock do not fit in the G1's 26-px font | A small font |

### Tiles

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| 10 | Tile dots | Inactive dots 0x222222 at opacity 150 (about level 1) | Level 1 of 15 | Nothing; check on glasses |
| 12 | Tile paging | A slide up / down brings the next / previous tile in front; at the last tile the tiles bounce | "Next" is the tap on the left bar and "previous" the triple tap (entry 50); past the last tile "next" goes back to the first, since the triple tap is an awkward gesture | A swipe |
| 13 | Animations | Fade-in 250 ms; tile slide 390 ms with an end bounce; expand 352 → 576 px in 250 ms | Instant | Animations (cosmetic) |
| 14 | Behind another app | The dashboard stays on the display, its borders and white text dimmed to 0x333333 (level 3): beside the menu (a 212-px panel on the left), below a notification card (from row 198), around the close and the shortcut question, above Even AI's listening frame and the QuickNote card | The dashboard is not drawn at all then: these are hub pages that take the whole display, and the dashboard comes back when they close | Draw them over the (dimmed) dashboard |

### Widget tiles

| # | Widget | G2 | Ours | To close |
|---|---|---|---|---|
| 15 | All | Its own Latin font (line 27, baseline 5) with kerning | The G1's 26-px font, about 4 % wider and without kerning: long texts are cut ("...") or wrap a little earlier; glyphs differ | The G2 font (or its metrics: `CONFIG_HUB_G2_METRICS`) |
| 16 | Stock | Trend arrows 24 x 24 | The G1's 20 x 20 arrows | The G2 icons |
| 17 | Calendar | Calendar, map-pin and clock icons beside title, place and time | Calendar and pin icons are the G1's; the clock is our own drawing | The G2 icons |
| 17a | Calendar | An event is dropped 15 minutes after its end; the check runs after every 3601 ticks of a dashboard that stays up | The same rule, the period taken as 55.4 s (65 ticks a second, the rate the auto-close time implies) | Measure the tick on glasses |
| 20 | News | Loading: an animated spinner (25 frames) | "Loading..." text | A spinner |
| 21 | QuickList | Check icons (ring / check mark), empty-list icon (list sheet) | Ring and check mark drawn by us; empty list shows the G1 quick note icon | The G2 icons |
| 23 | Health | Icons for steps, calories, sleep, heart rate, SpO2 | Our own 16-px drawings at the G2's places | The G2 icons |
| 23a | Health | Units and words in the glasses' language | English ("bpm", as the G2's English) | The G2's string tables |

## Dashboard: the widgets' pages (`src/ui/screens/dashboard_pages.c`)

A click on a tile opens the widget as a page in the 576 x 288 focus frame, at the G2's places.
Fonts and icons differ as on the tiles (entries 5, 15, 16, 17, 21, 23).

| # | Page | G2 | Ours | To close |
|---|---|---|---|---|
| 30 | All | The frame grows from the tile (352 → 576 px in 250 ms) and shrinks back; an input during an animation waits | Instant | Animations (cosmetic) |
| 31 | All | A swipe down / up is "next" / "previous"; at an end nothing moves (or a rubber band of 32 px) | "Next" is the tap on the left bar, "previous" the triple tap (entry 50); at an end (the last page of quotes or of health, the bottom of a text, the last task) "next" goes back to the start | A swipe |
| 32 | Calendar, article | A swipe scrolls by the lines its distance covers | A tap scrolls four lines (112 px) | A swipe |
| 33 | Stocks | The page of quotes slides (250 ms) | Instant; the chart is plotted as the G2 plots it, from the same points | Animation (cosmetic) |
| 34 | Calendar | Keeps 175 bytes of a title, 282 of a place, 63 of a time | 64, 64 and 32 bytes | More RAM (8 events) |
| 35 | Health | "Avg.", the units of the sleep time and the heart rate in the glasses' language | English ("Avg.", "h", "m", "bpm", as the G2's English) | The G2's string tables |
| 36 | Health, insights | An icon by the insight's kind (it has a heart-rate and a temperature icon); a line of up to 255 bytes | Our drawing of the metric the insight is about (the flat-trend arrow for productivity and temperature); 159 bytes | The G2 icons; more RAM |
| 37 | News list | The end item shows a spinner while the app is asked for newer news, then "No updates" or, after 600 ticks, "Something went wrong" | "Updating news" as text; "Something went wrong" after 10 s; "No updates" is never shown (what tells the G2 so was not traced) | A spinner; trace the "no updates" answer |
| 38 | News list | The frame of the card in focus fades from one card to the next | Instant | Cosmetic |
| 39 | News article | Keeps 7049 bytes of the text; opens by growing out of its card (300 ms) | 2047 bytes (five articles: 10 KB of RAM; the G2's size would take 35 KB); instant | More RAM |
| 40 | QuickList | Past either end of a long list a "Loading" row with a spinner shows while the app sends more tasks | The app is asked at the same moments (within five rows of an end, 20 tasks or more), no row is shown; past the last task the frame goes back to the first | A loading row |
| 41 | QuickList | Keeps 200 bytes of a title; the frame and the scroll bar fade (100 / 250 ms) | 127 bytes; instant, the scroll bar always shown while the list is longer than the page | More RAM (40 tasks); cosmetic |
| 42 | QuickList | Tasks ticked while the phone is away are kept and reported when it is back | Reported at the page's closing only; without the phone the report is lost (the tasks still leave the list) | Keep the report |

## Input, menu and system pages (`src/ui/input.c`, `sys_menu.c`, `sys_pages.c`, `hub/hub_question.c`)

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| 50 | Slides | The touch bar is a slider: a slide forward (page event 0x44: next, down) and back (0x45: previous, up), with distance and speed | No slider: the left bar's tap is the slide forward where the page has something to slide through, three taps on either bar are the slide back; every slide is one step (28 px of text, one row) | G1 hardware |
| 51 | Double click | Reported at the second tap's release | Reported 300 ms after it, once no third tap followed (the triple tap must not also be a double click) | Another gesture for the slide back |
| 52 | Slide forward on a text that fits its box | The page's owner (an EvenHub app) gets SCROLL_BOTTOM | The left bar's tap is a click there (source: left bar), as the suite's `evenhub_text_events` claims; SCROLL_TOP comes with the triple tap | Decide which the left tap should be on such a page (`HUB_CF_SLIDES`) |
| 53 | Menu rows | A 24 x 24 icon before each launcher entry (dim, white in focus) | No icons: the G1 has none; the names stand where a G2 has them (x 63) | Menu icons |
| 53a | Launcher entry "QuickNote" | The tenth built-in entry since firmware 2.3.2.14 (`ID_MENU_NOTE`, app 0x113): it starts the note page | The entry is in the list; picking it closes the menu and starts nothing (what a G2 shows while the phone is away): the note service has no start of its own on the glasses yet | A start of the note page (the service's event `REPORT_EVENT_MENU_START \| SID_NOTE`) |
| 54 | Menu marks | Icons: chevron on a row that opens a level, check mark on the option in force, an animated spinner on the one asked for, an arrow in the row that leads back | The font's ">", "✓", "..." and "<" in their places | Icons |
| 55 | Menu movement | The list scrolls in 200 ms, a picked row grows and shrinks for 150 ms, a sub level slides in over 250 ms | Instant | Animations (cosmetic) |
| 56 | Long names | End in "..." at the label's width | Cut at the label's width | A per-line "..." in the hub's text |
| 57 | Menu over an app | The page under it is dimmed to 50 % | Not dimmed | Dimming in the hub renderer |
| 58 | Menu over the dashboard | The dashboard stays, dimmed, beside the menu | The dashboard gives way and comes back when the menu closes | Draw the menu over the dashboard screen |
| 59 | Feature menu: the apps' entries | Teleprompter: scroll mode, end session. Navigation: travel mode, end session. Translate: language. Conversate: interface, translation, end session. Terminal: view options. EvenHub: the page's own menu | Navigation's two and the teleprompter's scroll mode; the others show the fixed rows only ("Display off", "Brightness", "Close") | Register the rest (`sys_menu_set_app_items()`) |
| 60 | Display off | Fades out in 250 ms and powers the panel down | A black page over the app's, the panel stays powered | Panel power from the hub's screen |
| 61 | Brightness page | A 24 x 24 sun icon over the level's bars | The G1's 20 x 26 sun icon in its place | The G2 icon |
| 62 | Close question | An 18 x 18 arrow icon left of the option in focus | The font's ">" | The icon |
| 63 | System hint | A 24 x 24 icon before the long-press hint's text (a hand under a menu) | Our drawing of a list (18 x 14) in the icon's box; the pill and its text at the G2's places | The G2 icon |
| 63a | System hint | Firmware 2.3.2.14 wraps a text wider than the pill's 494 px into up to three lines | One line, cut with "..." (as 2.3.0.24) | Wrapping in the pill |
| 65 | Legal page | "Legal & Regulatory" at the top left, below it a table of two columns (x 0 and 240): the model names of glasses and case, FCC ID, IC and CAN ICES marks; a scroll bar at the right edge | Four centred lines of the G1's own text | The G1's regulatory text |
| 66 | An app started without the phone | The app's page says "Connection lost. To continue please reconnect your glasses to the app." (two centred lines, 5 s) | The same when the menu starts Conversate, Teleprompt, Translate, Navigate or Terminal; a long-press shortcut to one of them still starts nothing | The same page from the shortcut's start (`ui/screen_task.c`) |
| 67 | Even AI listening | "Even AI listening" in the bottom frame, an animated mark in the frame's lower edge | The G1's own string "Even AI listening..." (and its translations); no mark | The G2's string; a mark |
| 68 | Silent-mode page | Text alone in the middle of a black display: "Silent Mode off" in the menu's font (rows 135 to 151) | The G1's own page: its icon and its words on those rows | A hub page with the G2's words |

## Notifications (`src/ui/screens/ui_notification.c`)

The card and the list of a G2's notification app (app 4), from its layout code (page init
0x571034, card fill 0x570894, list 0x56f5f8, time text 0x56e95c; notes
`ai_helpers/fw2/g2fw/notes/pages_part_notif.md`). Checked against those positions in the
simulator, on both lenses, and against the emulator's frames of a card with a title, with a
title and a subtitle, with a long text, and of the empty list: frame, texts, time and dots
stand on the same pixels.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| N1 | App icon | 30 x 30, one of 29 designs chosen by the app's identifier (89 apps: mail, calendar, phone, messages and 24 brands such as WhatsApp, Slack, Instagram) | The G1's five 20 x 20 icons (message, call, missed call, mail, calendar), centred in the 30 x 30 box; the G2's mail, calendar, phone and message apps get theirs, every other app the message icon (the G2's icon of an unknown app) | The G2 icons |
| N2 | Texts | Its foreground font (line 29, baseline 23) | The G1's 26-px glyphs on the G2 font's advances and kerning (`CONFIG_HUB_G2_METRICS`): lines break where a G2's do, the letters differ | The G2 font |
| N4 | Paging | The next card slides in over 250 ms (ease in-out), the dot window scrolls in 200 ms; at either end the card bounces by 80 px | The next card replaces the shown one at once; nothing moves at the ends | Animations (cosmetic) |
| N5 | Dismiss | The card fades out in 250 ms, its dot in 200 ms, then the list slides | Instant | Animations (cosmetic) |
| N6 | Next / previous | Slides on the touch bar | Next: a tap on the left bar. Previous: the triple tap (entry 50) | A swipe |
| N7 | Kept texts | Title and subtitle 63 bytes, message 511, app identifier 63 | Title and subtitle 31 bytes, message 255, app identifier 31 (the record of the lens-to-lens sync): a long title ends earlier; three lines of message always fit | A larger record |
| N8 | Over the dashboard | The card lies over the dashboard: rows 0 to 197 are black around the card, below them the dashboard stays up, everything in it dimmed to 0x333333 (level 3) | The dashboard makes way and comes back when the card closes (the app is not told: for it the dashboard stays in the background) | Draw the dimmed dashboard under the card |
| N9 | Over an app | The card over the app's page, which is dimmed to 0x333333 and goes on | The same, as the hub's overlay, but the page is not dimmed; no card over a page of more than six containers or without room for the texts; the app-sync notice names no foreground app meanwhile | Dimming and a second page in the hub |
| N11 | Time text | In the glasses' language (its string table) | English; "Now", "…m ago", "…h ago", "Yesterday" also in French, German, Spanish and Italian (the G1's words); weekdays in the G1's languages | The G2's string table |
| N12 | Over the silent-mode, onboarding and position pages | The card comes up when the app's "do not disturb" is off | Kept, not shown: these screens do not give way to a page | Make them hub pages |

## The two lenses (`src/comm/ble/ble_link.c`, `src/comm/esb/lens_bus.c`)

A G2's temples are wired to each other; a G1's lenses share data over a radio link (the lens
bus), which is slower than the phone's link and can be away.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| L1 | Data for both lenses | Both temples have what the app sent as soon as it is sent | The right lens answers the app at once; the left lens gets its copy at the radio link's pace, about 10 KB or 35 short messages a second, so after a burst its picture follows the right one's: by half a second after nine stock quotes and the calendar, by a good second after five long news articles | Nothing; the radio link's speed |
| L2 | Left lens away | Cannot happen | While the left lens does not answer for two seconds (switched off, restarting), and when more than 16 KB already wait for it, what the app sends reaches the right lens only (logged: "not mirrored"). The left lens then shows what it had (or "Loading") until the app sends that data again: its periodic updates of the widgets, its requests after a reconnection | A copy of the shared data sent by the right lens when the left one is back |

## Compared with the emulator

Laid beside frames of firmware 2.3.2.14 from the emulator (2026-11-16), with the same data and
clock: the positions, sizes, line counts, grey levels and frames are the G2's to within what
the G1's font does to a text's width (a few pixels at its right end, 1 px at the top of a
capital). Where the frames lack something (see below) the GPU command lists of the emulator
gave the places of the images.

- Dashboard main page: watch face 1 (date, stacked digits, tile dots), the tiles of news,
  stocks, calendar, quicklist and health, empty and with data.
- The widgets' pages: news list and article, stocks, calendar, quicklist (also empty), health
  (both pages).
- Notification card (with and without a subtitle, a long text cut with dots, a second
  notification's dots) and the empty list.
- Menu (every row in focus), brightness page, close question, shortcut question, system hint.
- "Connection lost" of an app started without the phone.

## Not compared yet

- What the emulator does not show: every icon and image (it has no copy of them: battery,
  Bluetooth-off, weather and health icons, the widgets' icons, the bars of the health goals,
  the stock chart, the menu's icons, the questions' arrow), so our drawings of those were only
  placed, not looked at; the left lens (it emulates the right one alone) and with it the
  16-px shift between the eyes; animations.
- What the emulator was not brought to show: the complications of watch face 1 (they need a
  phone link), watch faces 2 to 4 and the 12-hour clock (the layout file and the setting did
  not take), the stocks page with more than three quotes (its page dots), a scrolled
  calendar or article (its slide carries no distance), the news list's end item, the
  Even AI dialog, teleprompter, navigation, translate, conversate, terminal and QuickNote
  pages, the onboarding.
- The real glasses: everything above was compared in the simulator. The G1 panel shows 4-bit
  grey levels where the G2 has 8-bit ones; the dim levels (dots, unlit battery bars, bar dots,
  ticked tasks, scroll bars) need a look on hardware.

Known differences in text layout for all G2-style pages (fonts, line breaking, scrolling, CJK,
emoji) are in `ai_helpers/fw2/g2fw/notes/rendering_spec.md`, part (b).
