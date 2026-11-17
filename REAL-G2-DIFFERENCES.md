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
| 14 | Behind another app | The dashboard stays on the display, darkened (0x4ab90c, 0x4ab78a): borders, white text and the white tile dot recoloured to 0x333333 (level 3), images at a quarter of their opacity, the grey tile dots unchanged: beside the menu, below a notification (card or list), around a question, above Even AI's listening frame and the QuickNote card. Not darkened under the system hint and the brightness page | The same picture behind the menu, the notification card and list (darkened) and the long-press hint (not darkened), on both lenses, following the clock and the widgets' data: the hub draws the dashboard's main page under such a page (`HUB_PF_BACKDROP`, `HUB_CF_DIM_UNDER`). Levels as the G2's frames (white 3, the frame's corners 2 / 1, grey dots 1); the G1's icons and our drawings are darkened as text is (white to 3, the unlit grey to 1), not as images. A widget's page that was open shows as the main page (it closes when the dashboard makes way). Even AI's box and the QuickNote panel lie over it too | Keep a widget's page open under a page |
| 14a | Behind another app: the change | The dashboard darkens in place, the page fades in over it (250 ms), and brightens in place when it has gone | The dashboard's screen closes and the page's opens, and back: the display stays on, but is black for about 0.1 s before the page and 0.2 s before the dashboard is back (the dashboard fades out first, as when it closes), and the left lens draws the page's parts as the lens bus brings them (0.15 s). The app is not told of the black moment: the sync info (0x0D) keeps the dashboard as the app in the background throughout, as on a G2 (`sys_page_dashboard_returning()`). When the page's owner starts another app instead (a menu entry), the display goes off in between as before | One screen for the dashboard and the page over it |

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
| 54 | Menu marks | Icons: chevron on a row that opens a level, check mark on the option in force, an animated spinner on the one asked for, an arrow in the row that leads back | The font's ">", "✓", "..." and "<" in their places | Icons |
| 55 | Menu movement | The list scrolls in 200 ms, a picked row grows and shrinks for 150 ms, a sub level slides in over 250 ms | Instant | Animations (cosmetic) |
| 56 | Long names | End in "..." at the label's width | Cut at the label's width | A per-line "..." in the hub's text |
| 57 | Menu, question or notification over an app | The app's page under it at half its brightness (root opacity 0x7F, page event 0x42: white at level 7, the grey 0x444444 at 2), and it goes on; not under the system hint and the brightness page. Seen over the navigation and the teleprompter pages | The same: the page's containers are drawn at half their grey levels while such a page lies over them (`HUB_CF_DIM_UNDER`) | Nothing |
| 58 | Menu entry picked over the dashboard | The dashboard stays the app in the background (the page manager's layers, 0x45db64): the list of notifications that the menu starts lies over the darkened dashboard (seen with the list started directly; the emulator's menu starts nothing without a phone) | The dashboard under the menu closes when an entry is picked (the app is told so): the list then comes up on black. Opened by a notification or by the pad's shortcut it lies over the dashboard | Keep the dashboard under the entry's app when that is a foreground app |
| 60 | Display off | Fades out in 250 ms and powers the panel down | A black page over the app's, the panel stays powered | Panel power from the hub's screen |
| 61 | Brightness page | A 24 x 24 sun icon over the level's bars | The G1's 20 x 26 sun icon in its place | The G2 icon |
| 62 | Close question | An 18 x 18 arrow icon left of the option in focus | The font's ">" | The icon |
| 63 | System hint | A 24 x 24 icon before the long-press hint's text (a hand under a menu) | Our drawing of a list (18 x 14) in the icon's box; the pill and its text at the G2's places | The G2 icon |
| 63a | System hint | Firmware 2.3.2.14 wraps a text wider than the pill's 494 px into up to three lines | One line, cut with "..." (as 2.3.0.24) | Wrapping in the pill |
| 65 | Legal page | "Legal & Regulatory" at the top left, below it a table of two columns (x 0 and 240): the model names of glasses and case, FCC ID, IC and CAN ICES marks; a scroll bar at the right edge | Four centred lines of the G1's own text | The G1's regulatory text |
| 66 | An app started without the phone | Teleprompt, Translate, Conversate, Navigate and Terminal, started from the menu (500 ms after the pick, the dashboard under the menu shown meanwhile: menu_inject_event 0x45fbc4) or by the shortcut (at once: 0x46bbd4): the app's own page says "Connection lost. To continue please reconnect your glasses to the app.", two centred lines in a label of content size in the canvas's middle (lit from (135, 123) to (439, 171) in the emulator), which fades in over 250 ms, stays 5 s and fades out over 250 ms (common_exit_prompt_show 0x5b5bb0; Navigate: its start page 0x568994, closed after 240 display ticks, about 3.9 s, with the page's fades); taps and slides do nothing on it; then the display goes off, also where the menu or the shortcut's long press lay over the dashboard (2.3.2.14 in the emulator) | The same picture, from the app's own service for both starts, then the display off; no fades: 5.5 s (Navigate 4 s), counted from the page's opening, so after the shortcut's long press on the dashboard about 0.7 s of it go to the dashboard's closing. From the menu the page comes as soon as the menu has gone, not 500 ms later over the dashboard (entry 58); Translate and Conversate come 500 ms after the shortcut's long press as after a menu pick | Fades; a start delay for each way of starting |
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
| N9 | Over an app | The card over the app's page, which is shown at half its brightness below row 198 and goes on | The same, as the hub's overlay; no card over a page of more than six containers or without room for the texts; the app-sync notice names no foreground app meanwhile | A second page in the hub |
| N11 | Time text | In the glasses' language (its string table) | English; "Now", "…m ago", "…h ago", "Yesterday" also in French, German, Spanish and Italian (the G1's words); weekdays in the G1's languages | The G2's string table |
| N12 | Over the silent-mode, onboarding and position pages | The card comes up when the app's "do not disturb" is off | Kept, not shown: these screens do not give way to a page | Make them hub pages |

## The two lenses (`src/comm/ble/ble_link.c`, `src/comm/esb/lens_bus.c`)

A G2's temples are wired to each other; a G1's lenses share data over a radio link (the lens
bus), which is slower than the phone's link and can be away.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| L1 | Data for both lenses | Both temples have what the app sent as soon as it is sent | The right lens answers the app at once; the left lens gets its copy at the radio link's pace, about 10 KB or 35 short messages a second, so after a burst its picture follows the right one's: by half a second after nine stock quotes and the calendar, by a good second after five long news articles | Nothing; the radio link's speed |
| L2 | Left lens away | Cannot happen | While the left lens does not answer for two seconds (switched off, restarting), and when more than 16 KB already wait for it, what the app sends reaches the right lens only (logged: "not mirrored"). The left lens then shows what it had (or "Loading") until the app sends that data again: its periodic updates of the widgets, its requests after a reconnection | A copy of the shared data sent by the right lens when the left one is back |

## Teleprompter (`src/comm/g2/svc_teleprompter.c`)

The script's page and the file list are pages of the hub, at the places of the G2's layout code
(script: `teleprompt_ui_action_main_page_create` 0x5744bc, scroll bar 0x573b58, title bar
0x572ef6 / 0x5751b4; file list: `teleprompt_ui_action_file_list_update` 0x5747b8, its rows
0x57415c; the end notices: `common_exit_prompt_show` 0x5a9e80; firmware 2.3.2.14 where it
differs: the empty list's and the dictation notice, 0x57a8e8 / 0x57a9e4; notes
`ai_helpers/fw2/g2fw/notes/pages_part_tp.md`). Checked in the simulator, on both lenses,
against frames of the G2 firmware 2.3.2.14 running in the emulator (`ai_helpers/fw2/g2emu`):
the file list, the script in manual and in AI mode, the paused script, the menu over both and
the notice without the phone. The emulator draws no icons, so the marks and the file icon
were placed by the layout code alone.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| T1 | Texts | Its background font (line 27, baseline 22) | The G1's 26-px glyphs on the G2 font's advances and kerning (`CONFIG_HUB_G2_METRICS`): a line is as wide as on a G2, the letters differ | The G2 font |
| T2 | Mode mark, manual and auto | "M" / "A" in a 19-px font (capitals 14 px high), 4 px below the title bar's top | The same letters in the G1's 26-px font, at the bar's top: about 4 px taller | A small font |
| T3 | Mode mark, AI | Six frames of 20 x 20 played once a second: a dot in the middle that spreads to two dots at the edges | A still mark of those shapes: a bar of 4 px in the middle and a dot at either edge | Animate it (cosmetic) |
| T4 | Pausing and resuming | The lines' window folds away over 300 ms while the title bar slides down to y 252, and back | Both at once | Animations (cosmetic) |
| T5 | Moving the view | Every move is an animated scroll of 200 to 400 ms; the app's sync within 10 lines too | The lines are replaced at once | Animations (cosmetic) |
| T6 | A slide on the script | Moves the view by the slide's length (doubled for a fast one), to whole lines | A slide has no length here (entry 50): forward and back each move a screen less one line; in PAGINATION mode a screen, as on a G2 | A swipe |
| T7 | Scroll bar | Track 0x444444 at half opacity, thumb and track with rounded ends (radius 1) | Track at grey level 2 of 15, square ends | Nothing; check the level on glasses |
| T8 | Under the close question, the menu or a notification | The page is dimmed to half | The same (entry 57); the pause mark takes the mode mark's place under the close question, as on a G2 | Nothing |
| T9 | The page appears | Fades in over 250 ms when its first lines are in; a notice fades in and out over 250 ms, the page fades out before the app's close notice | Instant; the notices stay for the same time in all | Animations (cosmetic) |
| T10 | File list: the file icon | 24 x 24: a sheet with three lines and a folded corner; a fifth as bright out of focus | The G1's 20 x 26 note-sheet icon in the middle of that box; grey level 3 of 15 out of focus | The G2 icon |
| T11 | File list: the row in focus | The focus fades from row to row over 200 ms, the list scrolls animated and bounces by 30 px at its ends; outline with anti-aliased corners | Instant, nothing moves at the ends; hard-edged corners | Animations (cosmetic) |
| T12 | File list: previous file | A slide back | The triple tap (entry 50) | A swipe |
| T14 | START that its CLOSE follows within 500 ms | The page that was asked for comes up as the file list and asks the app for its scripts | The same; the microphone an AI-mode START took is given back at once (a G2 keeps it until that page closes) | Nothing |
| T15 | File list: a name wider than 500 px | The label wraps at a word and its first line's last character becomes "..." (LVGL's dot mode); the outline is as wide as that line | Cut where the name and "..." fill 500 px, the outline as wide as that (the app cuts names at 30 characters, which never get that wide) | A text container a row with `HUB_CF_DOTS` |
| T16 | File list before the app's list has come | Draws nothing of its own (what is behind it on the panel was not established) | A black page | Nothing known |

## Notes (`src/comm/g2/svc_note.c`)

The Note app (app 0x113: the menu's "QuickNote" row, the NOTE shortcut) and QuickNote (app 0x112:
the QUICK_NOTE shortcut) follow `ai_helpers/fw2/g2fw/notes/pages_note_2_3_2_14.md` and the
emulator's frames: the list, the draft page, "Save changes?", the close question, a note's page,
"Connection time out", the exit prompt and QuickNote's panel and error panel have the G2's
places, sizes, texts and grey levels, and send what a G2 sends (167 / 168, 162 to 165, 161).

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| T20 | Animations | The draft's frame grows out of the "Create new note" row and shrinks back into it (300 ms), a note's frame grows out of its row and back (300 ms), the list scrolls (200 ms) and fades the focus frame (150 ms), bounces at its top, the app fades out (250 ms), the exit prompt fades in and out (250 ms), QuickNote's panel fades in and slides down out (250 ms), the dialog fades in (250 ms) | Each page in its final state at once | An animation step in the hub |
| T21 | Icons | Its own: the "+" of the create row, a note sheet and a push-pin (24 x 24, 0x7c993c, 0x7ce1f8, 0x7c9e44), the check of "Note saved", the Bluetooth and "!" icons of the error panel, the dialog's ">" (18 x 18), the note's own icon before "Connection time out" (0x5b98fc) | The G1's note sheet (20 x 26) and Bluetooth icon; a "+", a pin and a boxed "!" drawn of lines; the dialog's ">" is the font's; "Note saved" without an icon; before "Connection time out" the note's sheet or our pin at the decompile's place (the emulator draws no icon) | Nothing (the G1's own icons) |
| T22 | Voice animation | An equaliser of three bars (13 frames, 780 ms) while recording and three dots (9 frames, 900 ms) while the final text is awaited, its artwork | Three 2 px bars of our own heights and the dots, at its place, as a 12 x 12 image | Nothing |
| T23 | The notes kept | A window of 10 notes: the 5 an unasked list brings, and older ones it asks for (162 dir DOWN / UP) when the focus reaches the end, with a spinner, "No more notes available" or "Something went wrong" in a slot below the last row; titles of 128 bytes, summaries of 256 | The 5 notes the app pushes, no paging (a slide past the last row does nothing); titles cut at 40 bytes and summaries at 96 (one line and two lines are shown) | The asked batches and the slots |
| T24 | A note's pages | A cache of pages around the view (±3, 15 at most), asked for as the text scrolls and asked again after 500 ms or 5 s, after the two lenses agreed on the open note (163 after that handshake) | 163 at once; the pages asked for in order, four ahead, kept from the first up to 2 KB of text (some 25 lines); what does not fit is not shown | A window of pages |
| T25 | "Loading" | Three dots fading in one after the other (1600 ms) | "Loading", then one, two, three dots, every 400 ms | Nothing |
| T26 | A note's scroll | 28 px a slide, twice that for a fast swipe, a bounce of 32 px at its ends; the head scrolls with the lines | 28 px a slide (the left bar's tap or three taps); the head shows at the top only (2 px of it stay on a G2 one slide down) | Nothing |
| T27 | The draft's size | 60000 bytes of paragraphs and 1024 of live text ("ASR capacity rejected" beyond) | 2 KB for all of it; beyond, the draft fails as a G2's does ("Something went wrong. Note not saved.") | Nothing (RAM) |
| T28 | What lies under a page that covers the Note app | Dimmed to 30 % (opa 0x4c) under every overlay but the system hint (0x60093e): the dialog, the close question, the menu | Half of its levels (the hub's dimming): under "Save changes?", the close question and the menu | A dimming level per container |
| T29 | Dialog input | A slide at most every 300 ms; input locked until the dialog shows (2 s guard) | Every slide moves the focus | Nothing |
| T30 | QuickNote over the Note app's list | The QUICK_NOTE pad's long press over the list starts QuickNote's panel over it ("browser shortcut open", 0x5fe888) | Nothing happens | The panel as an overlay of the list |

## Navigation (`src/comm/g2/svc_navigation.c`, `nav_art.c`)

Navigation's pages are pages of the hub at the places of the G2's layout code, firmware
2.3.2.14: the pages of one text (`navigation_ui_startup_page_create` 0x568994 and the exit pages
0x56a484 to 0x56a840), the map page with its two views (`navigation_ui_create_map_page`
0x56960c, its texts 0x569158), the location list and the travel modes (0x56b43c, 0x56ba10); what
each page takes and sends is `navigation_ui_reflash_page_handler` 0x56d340 (notes
`ai_helpers/fw2/g2fw/notes/pages_nav_translate_conversate.md`, written from 2.3.0.24). Checked
in the simulator, on both lenses, against frames of the G2 firmware in the emulator
(`ai_helpers/fw2/g2emu`, the compass taken as calibrated). The emulator draws no images, so the
arrows, the icons and the maps were placed by the layout code alone.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| V1 | Texts | Its background font (line 27, baseline 22) | The G1's 26-px glyphs on the G2 font's advances and kerning: a line is as wide as on a G2, the letters differ | The G2 font |
| V2 | The manoeuvre | One of 35 pictures of 60 x 60 by `directionSignIndex` (0x5abf8c), strokes of 4 px | Drawn here from strokes of 4 px in the same box (`nav_art.c`): eight shapes and their mirror images, and a ring with the way out in one of eight directions for the roundabouts; the clockwise and counter-clockwise roundabouts look alike | The G2's pictures, or more shapes |
| V3 | Travel mode and place icons | 24 x 24 pictures: a walker, a bicycle; for a place its `locationIconIndex` 1, 2 or any other | Drawn here in the same boxes: walker, bicycle; house (1), case (2), pin (other). Which G2 picture stands for which index was not seen | The G2's pictures |
| V4 | Mini map: heading | Turned by the glasses' compass so that the way ahead is up, redrawn at every compass event; the heading goes to the app (15) | North up: this hardware is not known to have a compass. No OS_NOTIFY_COMPASS_CHANGED | A heading from the IMU |
| V5 | Compass calibration | A start without a calibrated compass shows "To calibrate look left to right, then up and down." with a spinner and tells the app (16, then 17); BASIC_INFO waits until it is done | Never: the page waits for the route at once | With V4 |
| V6 | Mini map: the wearer's arrow and the frame's corners | Pictures of 20 x 18 and 6 x 6 over the map | Drawn into the map's picture: an arrowhead of the same size at the same place; the corners as on a G2 (2 px at grey 7 round a 2-px bend) | Nothing but the arrow's exact shape |
| V7 | Overview (second view) | The app's picture of 576 x 188 at (0, 32) | Not drawn: its fragments are acknowledged as a G2 does, the view keeps "Loading map". The picture is 54 KB unpacked (an LZ4 block of up to 60000 bytes): more than the hub's largest image (288 x 144, 24 KB a page) and than the heap has beside the phone link | A hub image of that size (in strips), unpacked in pieces |
| V8 | Switching the view | The first view fades out and the second in, 100 ms each; a tap in between is kept and replayed | At once | Animations (cosmetic) |
| V9 | The page appears and goes | Fades in over 250 ms and out over 250 ms | At once | Animations (cosmetic) |
| V13 | Location list and travel modes: moving the focus | The focus fades from row to row over 200 ms, the list scrolls animated and bounces at its ends; the previous row is a slide back | Instant, nothing moves at the ends; the triple tap goes back (entry 50) | Animations (cosmetic); a swipe |
| V14 | Time-outs | Counted in display ticks of 16 ms or more: 1220 ticks without a message, 240 ticks of an end page | 20 s and 4 s | Nothing known (the tick's real length on a G2) |
| V15 | A mini map that completes while the list or an end page is up | Kept (its flag is the data handler's) and drawn from whatever the decode buffer holds when a map page is built | Dropped; one that comes while the page waits for the route or shows the map is kept and drawn, as on a G2 | Nothing |

## Even AI (`src/comm/g2/svc_even_ai.c`)

The dialog box of a G2's Even AI (app 7), from its layout and page code (page init 0x4fe3c8,
entries 0x4fd4aa / 0x4fd748, layout 0x4fda92, typing 0x4fc91e, scrolling 0x4fcff0; notes
`ai_helpers/fw2/g2fw/notes/pages_part_ai.md`) and from frames of the firmware 2.3.2.14 in the
emulator (`ai_helpers/fw2/g2ref/`, `evenai_*`). The frame, the text column, the grey levels,
the 8 / 16 px between question, answer and dialogs, the limits (five dialogs, 1024 bytes), the
typing, the timers and what is reported to the app are the G2's.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| E1 | What else comes up while Even AI is up | One app of the foreground layer at a time (ReStartCommandDataHandler 0x443b42, page priorities): the menu takes Even AI's place (its priority 255 is Even AI's), a notification card (100), the system hint (90) or the brightness page (200) does not come up over Even AI. The app under Even AI cannot end its page while Even AI is up ("foreground exist, can't close background app!!!", ui_display_thread_handler 0x4453b8): Even AI stays over the app's last picture | Even AI lies over the dashboard and over an app's page as on a G2 (`sys_page_open_over_dashboard()`, the hub's guest: `hub_guest_open()`): the app goes on under the box, darkened above it, is told it is covered and uncovered, and is in front again after Even AI with what it got meanwhile (compared with the emulator over an EvenHub page; over the teleprompter the emulator's log shows the same events, its frames do not show the script). The menu takes Even AI's place as on a G2. A notification that arrives shows no card while Even AI or the menu is up (it is kept in the list), as on a G2; the hint and the legal page still take Even AI's place: Even AI ends. An app that ends its page under Even AI takes Even AI with it (CTRL EXIT) | Priorities for the hub's overlay; a page kept until Even AI ends |
| E2 | Texts | Its foreground font (line 29, baseline 23) | The G1's 26-px glyphs on the G2 font's advances and kerning: lines break where a G2's do, the letters differ | The G2 font |
| E3 | Typing | One character each time 25 ms (CONFIG streamSpeed's upper four bits as ms, when set) have passed at a display tick: about 31 a second; the left temple in step every six characters | Three characters every 75 ms (40 a second: each step is a message to the left lens, which follows at the radio link's pace, entry L1) | Nothing; check the pace on glasses |
| E4 | Phase animation | Four animations of 16 to 25 frames (20 x 20 px, 50 ms a frame) in the gap of the bottom border: listening, a question comes, analysing, an answer comes | The same slot and phases with drawings of our own (5 x 5 blocks: level bars, lines being written, an arc going round, three dots), 400 ms a frame (each frame is sent to the left lens) | The G2's frames; a faster lens link |
| E5 | Skill results and notices | An icon of 24 x 24 px before the text (sun, sun with "A", bell, warning sign, Bluetooth), the text beside it (36 px in, 487 px wide, the entry at least 32 px high); the brightness result has its text 40 px lower and full width, and between icon and text a bar of 200 x 4 px with the level | No icon and no bar. The text of an entry that has an icon on a G2 starts 36 px in (six spaces), its further lines at the left edge and 523 px wide; an entry of one line is 29 px high; the brightness result is its text alone | Icons and a bar in a dialog entry (the dialogs are one text container) |
| E6 | Notice texts | Its string table: "Network error", "I'm having trouble understanding. Could you please rephrase that?" ... in the glasses' language | The G1's texts where it has one, in its languages ("Network Error", "Bluetooth disconnected", "I'm having trouble understanding your request. Please try asking again."; "Even AI listening" is the G1's text without its dots); the G2's English texts for the other notices | The G2's string table |
| E7 | Slides | A swipe moves the dialogs by its distance, to a multiple of 28 px, in 200 to 400 ms; inputs wait for the movement's end; every swipe is reported (EVENT SCROLL) and stops the 60-s timer | One step of 28 px a slide, at once; the same report and timer. The left bar's tap is the slide forward only while the dialogs are higher than their window (a tap otherwise, of no effect, as on a G2); the triple tap is the slide back always (entry 50) | A swipe |
| E8 | Full window | Dialogs higher than 198 px: the window is 2 px lower (rows 49 to 248) | The window stays at rows 47 to 246 | A window that moves with its height |
| E9 | A long dialog | A single dialog is not limited (the labels grow); a text that waits to be typed neither | The page holds 2048 bytes: a single dialog beyond that loses its question, then the start of its answer in steps of 256 characters. 1536 bytes can wait to be typed: what comes beyond is shown at once | More RAM |
| E9a | Window after a notice or a skill result | An entry that makes the dialogs higher than their window is laid out a step late: the window stops short of the end, by about the height of the entry, until the next change (the firmware 2.3.2.14 in the emulator; typed text follows at each character) | The window is at the end at once | Nothing |
| E10 | A notice while an answer is typed | The typing goes on above the notice | The rest of the answer is shown at once, then the notice | Typing into an entry that is not the last |
| E11 | Skill "notifications cleared" | Shows the text and empties the list of the notifications | Shows the text; the list is not emptied | A call of the notification store |
| E12 | App 2.4.0 | HOME, HISTORY and the skill messages' UI parts are not known to 2.3.x: refused, or nothing shown | Served as the app defines them: the home page with its suggestions, the UI parts' texts typed as an answer (the app's tests ask for it) | Nothing |
| E13 | Wake word, voice activity | The codec wakes Even AI by voice and reports speech (VAD) | Neither: the G1 has no such codec; Even AI starts from the menu, the shortcut or the app | G1 hardware |

## Terminal (`src/comm/g2/svc_terminal.c`)

The session list, the console with its status bar, the boxes over it (voice input and its
Send / Cancel, the stop question, a query's options, the notice of a session that awaits the
user) and the end notices are pages of the hub at the places of the G2's layout code (firmware
2.3.2.14: console 0x620994 and its rows 0x620460, status bar 0x61b84c / 0x61a9d0, the boxes'
frame 0x61af86, voice 0x622cb6 / 0x622fd8, stop question 0x623438, query 0x6213c2, notice
0x623848, session list 0x621e64 / 0x621c6c; notes `ai_helpers/fw2/g2fw/notes/pages_part_term.md`),
and the page's states, gestures and pushes follow its state machine (table 0x68e3f8, input
0x61d2ae). Checked in the simulator, on both lenses, against frames of that firmware in the
emulator: "Connecting to host", the session list (focus on every row, the agent filter, the
close question and the feature menu over it), the console (entries of every kind, more than
eight lines, an entry replaced, the status bar idle, thinking, responding and with the time
since the prompt), the console waiting for a session, the voice input (listening, with text,
released, Send / Cancel), the stop question, a query's panel and the notice of another session.
The emulator draws no icons, so the marks were placed by the layout code alone, and it gives a
slide no length, so the console's scrolling was read in the code only.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| R1 | Texts | Its background font (line 27) in the list and the console, its foreground font (line 29) in the boxes | The G1's 26-px glyphs on the G2 fonts' advances and kerning: lines break and end where a G2's do, the letters differ | The G2 fonts |
| R2 | Marks of rows and entries | 16 x 16 icons: the prompt's stroke "/", a chevron, "?", "+"; a fifth as bright out of focus and before tool activity and questions | The font's "/", ">", "?" and "+" in the icons' places (white for the icons' 0xd8, grey level 2 where a G2 dims them) | The G2 icons |
| R3 | Status bar's mark | The stroke, three bars while recording, and while the agent thinks a mark of six frames, 100 ms each: a dot that grows to a dash and parts into two that leave to the sides; nothing while it answers | The stroke and the bars drawn as lines and rectangles; the working mark's six shapes, one every 500 ms (each is sent to the other lens) | A faster step if the lens link takes it |
| R4 | Working mark in the session list | The same animation before a session at work | A still "-" | An image a row |
| R5 | Listening mark | 19 frames of 16 x 16 before the dictation's text, 60 ms each | The three bars, still, while the microphone records | Animate it (cosmetic) |
| R6 | Arrow before the option in focus | The chevron icon, 20 px before the options | The font's ">" there | The icon |
| R7 | Movement | The page and the notices fade in 250 ms, a box slides in and out over 200 ms, the list's focus fades from row to row over 200 ms and the list and the console scroll animated | Instant; the notices stay for the same time in all | Animations (cosmetic) |
| R8 | A slide on the console | Moves the view by the slide's length (doubled for a fast one), to whole lines | A slide has no length here (entry 50): forward and back each move a screen less one line | A swipe |
| R9 | Entries kept | 64 of up to 512 bytes each (33 KB) | 64 in 4800 bytes of the heap: with long entries the oldest go sooner | More memory |
| R10 | Dictation's text | Up to 2047 bytes; the box, at most 216 px high, shows its end with a line cut at the top | 511 bytes; five whole lines over the hint and four over Send / Cancel, the end | More memory |
| R11 | A query | Question up to 1024 bytes; a panel of at most 266 px that scrolls: with a long question the options come into view as one slides ("browsing"); 2 px between options, none inside one | Question 383 bytes; a question that leaves no room gives way to the options, and of more option lines than fit (eight) those around the one in focus show; a wrapped option's lines are 2 px further apart | Scrolling inside a box |
| R12 | Titles and agent names | 128 and 64 bytes | 95 and 31 (a row shows 500 px) | Nothing |
| R14 | Feature menu over a box | Comes up over the voice input, a question or a notice (a dictation that records ends as by a release) | Only over the list and the plain console: with a box up the page has no room for the menu's containers (the console's ten, a box's four to six, 16 a page) | A larger container limit in the hub |
| R15 | Notice of a waiting session | A title wider than 480 px wraps | Cut at 480 px | Nothing |
| R16 | Texts' language | The glasses' language (its string table) | English | The G2's string tables |
| R17 | A slide where nothing slides | Nothing (the notice of a waiting session takes a tap only) | The left bar's tap, the slide forward elsewhere, opens the notice's session as the right bar's does | Nothing |
| R18 | Moving the focus of a box | Not more often than every 300 ms | Every slide counts | Nothing |

## Translate, Conversate and Transcribe (`src/comm/g2/svc_speech.c`, `speech_art.c`)

Translate's and Conversate's pages are pages of the hub at the places of the G2's layout code,
firmware 2.3.2.14: Translate's page (`translate_ui_action_display_main_page` 0x626bcc, its boxes
0x625d10 / 0x625e1c / 0x625fc6, the text's update 0x626ce8, the switch of views 0x6272d4);
Conversate's loading page (0x5e0568), main page (0x5e0200), buttons (0x5dc830), note list
(0x5e3494), cue card (0x5e3aa8) and note page (0x5e4c9c); the end notices
(`common_exit_prompt_show` 0x5b5bb0); the menus' entries (0x626ed0, 0x5dd618) (notes
`ai_helpers/fw2/g2fw/notes/pages_nav_translate_conversate.md` and `pages_conversate.md`, written
from 2.3.0.24). Checked in the simulator, on both lenses, against frames of the G2 firmware in
the emulator (`ai_helpers/fw2/g2emu`, the phone taken as connected). The emulator draws no
images, so the listening mark, the buttons' icons and the menu's marks were placed by the
layout code alone.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| S1 | Texts | Its background font (line 27, baseline 22) | The G1's 26-px glyphs on the G2 font's advances and kerning: a line is as wide as on a G2, the letters differ | The G2 font |
| S2 | Translate: the language pair | "EN>ES" in a font of 19 px (capitals 14 px high), 16 px right of the listening mark | The same text in the G1's 26-px font: on the G2's base line under the status row at y 166 (capitals 2 px taller); 5 px lower in the row at the top of the second view, where a text cannot begin above the canvas | A small font |
| S3 | Listening mark | Six frames of 20 x 20 played once a second: a line of 2 px that spreads from the middle; in Conversate at a fifth of white | A still mark of those shapes: a bar of 4 px in the middle and a dot at either end; the pause mark (two bars) as on a G2 | Animate it (cosmetic) |
| S4 | Translate: switching the view | The source text fades in and the status row slides to the top over 300 ms; the app hears the mode when that is over | At once, the mode with it | Animations (cosmetic) |
| S5 | A page under the glasses' menu, the close question or a notification | Goes on being drawn, dimmed: new lines, a new cue's button, a card that pops up, a focus that times out | The lines go on. What needs other containers waits until what covers the page has gone: Translate's second view growing by a line, a cue's button, a card that pops up by itself, the main page after an "Interface" switch, the end of a focus | An overlay that stays over a rebuilt page |
| S6 | Conversate: the buttons' icons | Pictures of 24 x 24: the prepared note, "Skip & Start", one for each of the four cue types | Drawn here in the same boxes (`speech_art.c`): a sheet with a pencil, an arrow, and for the cue types 1 to 4 a book, a question mark, a person and a light bulb | The G2's pictures |
| S7 | Conversate: fades and moves | The main page fades in over 250 ms; a button's focus blends over 250 ms; the cue list's rows fade in one after the other; a card grows out of its button over 300 ms and shrinks back into it; outlines with anti-aliased corners | At once; hard-edged corners | Animations (cosmetic) |
| S8 | A slide on a cue's card or the prepared note | Moves the text by the slide's length to whole lines, animated; a slide back likewise | A slide has no length here (entry 50): forward and back (the triple tap) each move the text by a box less one line | A swipe |
| S9 | The prepared note | Up to 14000 bytes, each line cut at 128 bytes | The first 4000 bytes (kernel heap); a line is as long as it is | More heap |
| S10 | Cues kept in a session | All of them; the newest 20 as buttons | The newest 20, fewer when their texts are long: 2400 bytes for all | More heap |
| S11 | Note list: a title | Up to 128 bytes; the loading page names the note picked in full | The first 63 bytes are kept (a row shows 390 px of it); the loading page names it as far as that | Nothing known (the app's titles are short) |
| S12 | Menu: the switches of "Interface", the tick of a language | A switch picture per row; a tick picture at the language in force, a spinner while the app is asked | The menu's own marks: a tick for a switch that is on and for the language in force, "..." while the app is asked | The G2's pictures |
| S13 | Transcribe (service 0x0A) | Not served: firmware 2.3.2.14 has no handler and no page for it | Served as the app defines it, on Translate's first view: the listening mark, the speaker's name in the pair's place, three lines at the bottom | Nothing (the app 2.4.0 does not use it with a G2) |
| S14 | Translate: lines kept | Four lines of up to 1024 bytes each, per language | 512 bytes of translation and 384 of source text: more than the four lines shown, less than four lines of the longest kind | More RAM |
| S15 | Time-outs | Counted on display ticks, which lag: the focus, the loading page, a card's countdown, a switch asked in the menu (6600 ms) | The same times, on the clock | Nothing known |
| S16 | Conversate: the clock | Follows the minute on the next display tick | The same, within a second | Nothing |

## Onboarding (`src/ui/screens/ui_onboarding.c`, `src/comm/g2/svc_onboarding.c`)

The page of a G2's onboarding app (0x10) while the app sets the glasses up, firmware 2.3.2.14
(`app\gui\onboarding\*`: the steps 0x4bb3ec, the tutorial's pages 0x4bb7c0 with their
templates ROM 0x7ecfd0, the gestures 0x4b9e80 / 0x4ba9a6, the pages' timing 0x4baf6c, the end
0x4b9914; notes `ai_helpers/fw2/g2fw/notes/pages_onboarding_2_3_2_14.md`). A hub page whose
texts are containers and whose mock dashboard, stock page and menu box are drawn under them.
Checked in the simulator, on both lenses, against the emulator's frames of "Setting up…", the
tutorial's pages 0 to 16 and its last text, walked with the same gestures.

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| O1 | Page 2's tip | "Swipe down to switch widgets"; a slide forward goes on | "Tap the left side to switch widgets"; the left bar's tap goes on (entry 50) | A swipe; or other words (the owner's choice) |
| O2 | Page 16's tip | "Scroll to select the option “Close” to exit the feature"; slides move the focus, a click on "Close" goes on | "Tap the left side to select “Close”, then tap the right side to exit the feature": the left bar's tap moves the focus, the triple tap moves it back, the right bar's tap on "Close" goes on | A swipe; or other words (the owner's choice) |
| O3 | The tip's gesture picture | A 24 x 24 animation of the gesture, four loops of 18 to 47 frames at 50 ms | Our still drawings: two rings (double tap), a ring (tap), a tap over a held bar (tap then long press), an arrow to the left (the left bar's tap) | Animations (cosmetic) |
| O4 | Fades and slides | The dashboard fades in and out, the tile widens into the stock page and shrinks back, the menus slide in and out, the texts fade, 250 ms each; gestures made meanwhile wait for the end | Each page shows the end of its change at once; the pages that go on by themselves keep the G2's times (1.5 s, the last 3.75 s) | Animations (cosmetic) |
| O5 | Mock menu | 24 x 24 icons before the entries; image chevrons on "Translate from" and "Brightness" | No icons, the names in their place (entry 53); the font's ">" for the chevrons (entry 54) | Icons |
| O6 | Pictures of the mock dashboard and the stock page | The G2's weather, battery, bell, news and trend images | The G1's icons and our drawings as on the real dashboard (entries 1 to 30); the G1's "up" mark at every stock, where the G2 has its up arrow (ROM 0x7cdcf0) at all three | The G2's pictures |
| O7 | The bottom row's icon ("Setting up…", the reminder) | A 24 x 24 picture of a list (ROM 0x7c5d68) | Our drawing of three rows | The G2's picture |
| O8 | Texts | The glasses' language (the module's i18n texts, 33 languages) | English | The G2's string tables |
| O9 | The connect screen | "Setup your glasses using the Even Realities app.", one language every 6 s, when the onboarding app starts by itself (glasses worn whose onboarding is pending: new, or after a factory reset) | The page starts only with the app's CONFIG (a CONFIG with processId 0 shows the row in English); unbound glasses show the G1's binding tip (screen 14) | An onboarding-pending flag, kept over a factory reset |
| O10 | The reconnect reminder | Comes with the BLE status callback; the tutorial's timing goes on under it | The right lens looks at the link every 100 ms; the tutorial waits under the reminder | Nothing known |

## Note tile (`src/ui/screens/dashboard_g2.c`, `src/comm/g2/svc_note.c`)

Firmware 2.3.2.14's dashboard widget of the notes (`widget_component_seq` 6; spec section 6 of
`ai_helpers/fw2/g2fw/notes/pages_note_2_3_2_14.md`): a layout with it is taken (0x52024c, 5 and
anything above 6 still fall back), the tile shows the five notes the app pushed unasked
(`NoteWidget_init_Reflash` 0x57cd96: head, up to two lines of summary while there is room, 24 px
apart; without notes "No notes available", without the phone "Bluetooth disconnected"), and a click
opens the Note app's list without its "Create new note" row on the dashboard (0x501a14 ->
0x57cb12: rows from x 8, 10 px apart, LVGL's 1-px scroll bar), a note's page as the Note app's,
page states 7 and 8 when they change, the main page's state with widget 6 after a double tap.
Laid beside the emulator's frames: the tile (empty with and without the phone, five notes, two),
the list (focus on the first, second and fifth note, two notes), the empty page with and without
the phone, a note's "Connection time out" and its "Bluetooth disconnected" (entries T20 to T30
apply here too).

| # | Element | G2 | Ours | To close |
|---|---|---|---|---|
| N1 | Icons | The push-pin and the note sheet, 24 x 24 (0x7c9e44, 0x7ce1f8), on the tile, its rows, the notices | The G1's note sheet (20 x 26); the pin drawn by us (16 px on the tile, 24 px on the page) | Nothing (the G1's own icons) |
| N2 | The page's coming and going | The tile widens into the page (250 ms) and back; the dashboard's screen stays, the page is built in the widened tile | The page is a hub page over the dashboard (`sys_page_open_over_dashboard()`): the dashboard's screen makes way and comes back, black for a moment between (entry 14a); no animation (entry T20) | One screen for the dashboard and the page |
| N3 | The ends of the list | A slide past the last note asks the app for older ones (162 dir DOWN) with a spinner, a slide back on the first bounces 32 px | Nothing moves (as the Note app's list, T23); no bounce | The asked batches |
| N4 | The left lens | Takes the list as a snapshot the two lenses agree on (0x51509c); the master without the phone tells it to clear its copy ("sync clear to peer") | The right lens gives the left one its notes for the tile in a record of its own on the lens bus at each change and at each opening of a dashboard with the tile; the page is a hub page and reaches the left lens as such | Nothing known |
| N5 | QuickNote over the page | Not traced (the QUICK_NOTE pad's long press over the dashboard's page) | Nothing starts while the page is open | Trace it |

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
- "Connection lost" of an app started without the phone: Teleprompt, Navigate, Translate and
  Terminal from the menu, the teleprompter from its shortcut, over the dashboard (entry 66).
- Teleprompter: the file list (focus on several rows), a script in manual and in AI mode,
  the paused script, the menu over the script and over the list (entries T1 to T16 say what
  differs).
- Terminal: "Connecting to host", the session list (focus on every row, the agent filter),
  the console (its entries, the scroll bar, the status bar's states, the time since the
  prompt), the console waiting for a session and for a new session's first prompt, the voice
  input and its Send / Cancel, the stop question, a query's panel, the notice of another
  session, the close question and the feature menu over the list (entries R1 to R18 say what
  differs).
- What stays behind a page: the dashboard beside the menu and below a notification's card
  (darkened: the same grey levels), under the system hint (as it is); an app's page at half its
  levels around the close question, beside the feature menu and below a card (the G2's frames of
  the navigation and teleprompter pages).
- Even AI: the dialog box over the frames `evenai_*` (listening, a question, analysing, an answer
  being typed, the notice without the phone; entries E1 to E13 say what differs), and over a
  running EvenHub page (2026-11-17): listening and an answer over the page, the page's texts
  changed by the app while the box is up (half their levels above the box's black band), the
  page after Even AI's double tap, and the menu's gesture over Even AI (the page's feature menu
  in Even AI's place).
- Navigation: the page that waits for the route, the map page's first and second view (walking
  and cycling, a road name longer than its box, the covers of the maps), the rerouting text,
  the arrival, the start on the glasses with the location list and the travel modes, the
  notices, and the menu's rows over the waiting page and over the map page (entries V1 to V15
  say what differs).
- Translate: the page after the app's open, a line while it is spoken and when it is finished,
  both views with the translation at two, three and four lines, the pair's label, the menu
  with "Translate from" and its languages, the close question over the page. Conversate: the
  loading page, the main page with its clock and its "Prep notes" button, a cue's button in
  focus, the focus on "Prep notes" with the cue list below, a cue's card of one line and of
  eight (its scroll bar), the note list with the focus on several rows, the menu over the main
  page and over the note list with "Translation" and "Interface" (entries S1 to S16 say what
  differs).
- Notes: the Note app's list with three notes (focus on "Create new note" and on a note, the thumb),
  the draft page (empty, recording, with two paragraphs), "Save changes?" over the draft, the close
  question over the list, "Connection time out", and QuickNote's panel over the dashboard (one and
  two lines) with its "Note saved" (entries T20 to T30 say what differs).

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
  Even AI's skill results and a long dialog, a slide on a teleprompter script or the
  terminal's console, the end notices of the terminal, Translate and Conversate that stay
  750 ms, navigation's compass calibration page and its maps (the frames have no images),
  Conversate's page of the prepared note and a cue's card that pops up by itself with its
  countdown (the emulator's clock runs past them), a note's page with its lines and the note
  list's paging (the emulator's Note app waits for the other lens before it asks for a note),
  the onboarding's connect screen, reconnect reminder and head-up step, Even AI over a
  teleprompter script or navigation (the emulator did not draw the script's page in that run;
  over an EvenHub page it was compared).
- The real glasses: everything above was compared in the simulator. The G1 panel shows 4-bit
  grey levels where the G2 has 8-bit ones; the dim levels (dots, unlit battery bars, bar dots,
  ticked tasks, scroll bars) need a look on hardware.

Known differences in text layout for all G2-style pages (fonts, line breaking, scrolling, CJK,
emoji) are in `ai_helpers/fw2/g2fw/notes/rendering_spec.md`, part (b).
