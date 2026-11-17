/*
 * Hub: one renderer for "pages of containers".
 *
 * A page belongs to one owner (a phone service id such as SID_EVENHUB, or a built-in app id
 * from HUB_OWNER_APP_FIRST up) and holds up to HUB_MAX_CONTAINERS containers, each a text, a
 * list or an image with a position, a size, a border and a padding on the logical canvas of
 * HUB_CANVAS_W x HUB_CANVAS_H (the G2's). Only one page exists at a time; it is shown on its
 * own screen (SCREEN_HUB) on both lenses, and the owner hears what happens to it through its
 * event callback. Another owner's page may lie over it as its guest (hub_guest_open(): Even
 * AI's box over a running app).
 *
 * Canvas transform. None: the frame buffer holds the canvas pixel for pixel, as a G2's does.
 * Canvas row y is frame-buffer row y (HUB_CANVAS_H is the buffer's height), canvas column x is
 * frame-buffer column X0 + x, X0 = gui_screen_x_offset(); the position settings place the
 * buffer on the panel (panel_window_update()).
 *
 * Rendering, as the G2's EvenHub containers (G2 firmware 2.3.0.24: text common_text_create
 * 0x4f4c0a, list common_list_create 0x4f3284, image common_image_create 0x4f1c52; LVGL 9.3).
 * Containers are drawn in the order of the definition, later ones over earlier ones; each is
 * clipped to its own box (x, y, w, h: border and padding included) and to the canvas, never by
 * another container. Under them the canvas is black, or shows the dashboard (HUB_PF_BACKDROP).
 * Border widths and the padding are pixels on all four sides; the border is drawn inside the
 * box, over the content.
 * - Text: the first line's top left is (x + border + padding, y + border + padding - scroll),
 *   lines wrap at w - 2 * padding (LVGL's rules: lv_text_get_next_line, 0x492ffc) and follow
 *   each other at the font's line height plus line_space; every line that reaches into the box
 *   is drawn, cut by the box. Advances and kerning are the G2 fonts' (CONFIG_HUB_G2_METRICS),
 *   the glyphs the G1's 26 px ones. A text higher than the box gets the G2's scroll bar with
 *   HUB_CF_SCROLLBAR.
 * - List: rows of HUB_ITEM_H px from (x + border + padding, y + border + padding), centred
 *   vertically when all fit in h - 2 * padding; the selected item white (and outlined with
 *   HUB_CF_SEL_BORDER), the others at HUB_LEVEL_DIM; an item too long ends in "...". The window
 *   moves by the G2's rule (common_list_inject_event 0x4f40c8).
 * - Image: pixel for pixel from the container's top-left corner, at any x.
 *
 * What a page lies over. A G2 keeps what a foreground app covers on the display, darkened; so
 * does the hub, in the frame buffer it draws into (no copy is kept: what is under a rectangle is
 * drawn again with it):
 * - the dashboard: a page with HUB_PF_BACKDROP has the dashboard's main page behind its
 *   containers, as it would show now (the clock, the tile in front, its data: the hub looks
 *   every display tick). Open such a page with sys_page_open_over_dashboard() (ui/sys_pages.h),
 *   which also has the dashboard come back after it.
 * - HUB_CF_DIM_UNDER on a container darkens all that is under it: the dashboard, and the page's
 *   containers before it (an overlay's or a question's first container: the app's page under
 *   them). HUB_CF_OPAQUE on a container makes its own box black first.
 *
 * Memory. A page's containers and content are one block of the kernel heap (k_malloc(),
 * CONFIG_HEAP_MEM_POOL_SIZE, shared with the phone link's receive queue and the file service),
 * sized when the page opens: 68 bytes a container plus the content's capacities (at most
 * HUB_TEXT_POOL_MAX). Each image is a block of its own, HUB_IMAGE_POOL_MAX for all of a page.
 * Replacing a page holds the old and the new block for a moment. A guest has the same of its
 * own while it is up.
 *
 * Threads and locking. Every function here may be called from any thread (the BLE work
 * thread, the screen task, the system work queue...). One mutex guards the page; functions
 * take it for the time of the change and never block on anything else while holding it. The
 * display thread draws under the same mutex. Event callbacks are called on the system work
 * queue, one at a time, in order, without the mutex held: they may call any hub function.
 *
 * Lenses. The master (right lens) owns the page: the functions that change it work on the
 * master only (-EPERM on the slave). Each change is applied locally and replicated to the
 * slave as an operation through the transport set with hub_sync_set_tx(); the slave applies
 * them with hub_sync_rx(). Both lenses open and close the hub screen from their own copy.
 * What the transport does not take at once follows as fast as it does: the slave shows a
 * large image seconds after the master (the lens bus carries some 9 KB a second).
 *
 * Usage, a built-in page in flash:
 *
 *     static const struct hub_str menu_items[] = {HUB_S("Start"), HUB_S("Stop")};
 *     static const struct hub_container_def demo_containers[] = {
 *         {.kind = HUB_KIND_TEXT, .id = 1, .x = 0, .y = 0, .w = 576, .h = 60,
 *          .flags = HUB_CF_CENTER, .text = HUB_SID(0x42)},
 *         {.kind = HUB_KIND_LIST, .id = 2, .x = 0, .y = 80, .w = 576, .h = 208,
 *          .flags = HUB_CF_CAPTURE, .border_width = 1, .border_color = 15, .padding = 4,
 *          .items = menu_items, .item_count = ARRAY_SIZE(menu_items)},
 *     };
 *     static void demo_event(const struct hub_event *e)
 *     {
 *         if (e->type == HUB_EVT_CLICK && e->id == 2) { ... e->index is the item ... }
 *         if (e->type == HUB_EVT_DOUBLE_CLICK) { hub_close(HUB_OWNER_APP_FIRST); }
 *     }
 *     static const struct hub_page_def demo_page = {
 *         .owner = HUB_OWNER_APP_FIRST, .containers = demo_containers,
 *         .count = ARRAY_SIZE(demo_containers), .flags = HUB_PF_TIMEOUT(30),
 *         .on_event = demo_event,
 *     };
 *     ...
 *     hub_open(&demo_page);
 *     hub_set_text(HUB_OWNER_APP_FIRST, 1, "Ready", 5);
 */
#ifndef G1_UI_HUB_HUB_H_
#define G1_UI_HUB_HUB_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- limits ---- */
#define HUB_CANVAS_W       576   /* logical canvas */
#define HUB_CANVAS_H       288
#define HUB_LINE_H         27    /* line height of HUB_FONT_BG27 (HUB_FONT_FG29: 29) */
#define HUB_ITEM_H         40    /* a list's row, unless item_h says otherwise */
#define HUB_SCROLL_STEP    28    /* px a G2 scrolls a text by for one swipe */
#define HUB_LEVEL_DIM      4 /* grey of unselected items and dimmed text (the G2's 0x444444) */
#define HUB_MAX_CONTAINERS 16 /* the G2's: 4 lists, 8 texts, 4 images */
#define HUB_NAME_MAX       16 /* bytes of a container name */
#define HUB_TEXT_POOL_MAX  6144 /* text and list item bytes of a page */
#define HUB_LIST_MAX_ITEMS 20
#define HUB_ITEM_MAX       63 /* bytes of one list item */
#define HUB_IMAGE_MAX_W    288 /* the G2's largest image container */
#define HUB_IMAGE_MAX_H    144
#define HUB_IMAGE_POOL_MAX 24576 /* bytes of all images of a page (4 bpp; 288 x 144 is 20736) */

/* ---- owners ---- */
#define HUB_OWNER_NONE      0x00 /* hub_owner() without a page; hub_close(): any page */
#define HUB_OWNER_APP_FIRST 0xf0 /* built-in apps use 0xf0..0xfe, phone services their sid */

/* ---- containers ---- */
enum hub_kind {
	HUB_KIND_TEXT = 0,
	HUB_KIND_LIST = 1,
	HUB_KIND_IMAGE = 2,
	HUB_KIND_NONE = 0xff, /* in events not tied to a container */
};

/* container flags (hub_container_def.flags) */
#define HUB_CF_CAPTURE    0x0001 /* takes the touch input; at most one container of a page */
#define HUB_CF_TAIL       0x0002 /* text: scrolled to its end (streamed text); hub_scroll ignored */
#define HUB_CF_CENTER     0x0004 /* text: every line centred horizontally */
#define HUB_CF_DIM        0x0008 /* text: all of it at HUB_LEVEL_DIM (a secondary text) */
#define HUB_CF_RIGHT      0x0010 /* text: every line right aligned */
#define HUB_CF_NOWRAP     0x0020 /* text: lines end at "\n" only (too long: cut by the box) */
/* text: what does not fit the box's whole lines is left out, the last line shown ends in
 * "..." (LVGL's LV_LABEL_LONG_DOT) */
#define HUB_CF_DOTS       0x0040
/* text: the box is only as high as its text (at most h) and keeps its bottom edge at y + h:
 * it grows upward with the text; the border follows */
#define HUB_CF_BOTTOM     0x0080
/* text: the bytes 0x10..0x1f in it set the grey level (0..15) of what follows them (they
 * count as characters). For pages of built-in owners: a phone's text must not get it. */
#define HUB_CF_LEVELS     0x0100
#define HUB_CF_SCROLLBAR  0x0200 /* text: the G2's scroll bar while the text overflows the box */
#define HUB_CF_SEL_BORDER 0x0400 /* list: the selected item is outlined (1 px white, radius 10) */
#define HUB_CF_OPAQUE     0x0800 /* the box is blackened first: it hides what is under it */
/* a capturing text that takes the slides whether its text scrolls or not: the left bar's tap
 * is always the slide forward on it (a page that moves a focus of its own by the SCROLL_TOP /
 * SCROLL_BOTTOM events) */
#define HUB_CF_SLIDES     0x1000
/* what lies under the container is darkened, as a G2 darkens what a foreground app (the menu, a
 * notification, a question, Even AI) covers: the page's containers before it are drawn at half
 * their grey levels (the root opacity 0x7F a G2's app page gets with page event 0x42), and the
 * dashboard behind the page (HUB_PF_BACKDROP) with its white at 0x333333 (0x4ab90c). Without
 * such a container a page shows what is under it as it is (the system hint, the brightness
 * page). The container itself hides nothing: see HUB_CF_OPAQUE. */
#define HUB_CF_DIM_UNDER  0x2000
/* text: the bytes 0x01..0x08 in it add 2 px each (2..16) of space below the line they stand
 * in (the space between two paragraphs; none after the text's last line). They count as
 * characters. For pages of built-in owners, as HUB_CF_LEVELS. */
#define HUB_CF_GAPS       0x4000

enum hub_font { /* hub_container_def.font: the G2's two text styles */
	HUB_FONT_BG27 = 0, /* line height 27, baseline 22 below the line's top */
	HUB_FONT_FG29 = 1, /* line height 29, baseline 23 (Even AI, menu, notifications) */
};

/*
 * A string of a definition: UTF-8 bytes and their length. len 0 means s is NUL-terminated
 * (NULL: empty); HUB_LEN_SID means s is a gui_strings id (get_string()), resolved in the
 * current language when the page opens.
 */
struct hub_str {
	const char *s;
	uint16_t len;
};
#define HUB_LEN_SID 0xffff
#define HUB_S(lit)  {(lit), sizeof(lit) - 1} /* a string literal */
#define HUB_SID(id) {(const char *)(uintptr_t)(id), HUB_LEN_SID} /* a localised string */

/*
 * One container. Positions and sizes are on the logical canvas. The content is copied when
 * the page opens: a definition can be a constant in flash or built on the stack.
 */
struct hub_container_def {
	uint8_t kind; /* enum hub_kind */
	uint8_t id; /* chosen by the owner, unique in the page */
	uint16_t flags; /* HUB_CF_* */
	uint8_t border_width; /* px, 0 = no border */
	uint8_t border_color; /* grey level 0..15 */
	uint8_t border_radius; /* px */
	uint8_t padding; /* px between the border and the content */
	uint8_t item_count; /* list: entries of items[] (<= HUB_LIST_MAX_ITEMS) */
	uint8_t selected; /* list: item selected when the page opens */
	uint8_t font; /* text, list: enum hub_font */
	uint8_t line_space; /* text: px between two lines, added to the font's line height */
	uint8_t level; /* text, the selected item of a list: grey 1..15; 0 = white (15) */
	uint8_t item_h; /* list: height of a row; 0 = HUB_ITEM_H */
	int8_t eye_dx; /* px added to x on the left lens (the G2's per-eye shifts) */
	/* list: width of an item's box; 0 = its text's + 24. Text: the width its lines wrap at
	 * when that is not the box's inner width (a column narrower than the box, which leaves
	 * the scroll bar a place of its own); 0 = w - 2 * padding */
	uint16_t item_w;
	uint16_t img_w; /* image: size of pixels[] (<= HUB_IMAGE_MAX_W x _H) */
	uint16_t img_h;
	uint16_t x, y, w, h;
	/*
	 * Bytes kept for the content in the page block: text, its UTF-8 text; list, its items
	 * (each item counts its length plus one). 0 = what the initial content needs; set it to
	 * let hub_put_text() / hub_set_list() store more later.
	 */
	uint16_t cap;
	struct hub_str name; /* <= HUB_NAME_MAX bytes, reported back in events */
	union {
		struct hub_str text; /* text: initial content */
		const struct hub_str *items; /* list: item_count items (cut to HUB_ITEM_MAX) */
		const uint8_t *pixels; /* image: 4 bpp, 2 pixels a byte (high nibble left),
					* (img_w + 1) / 2 bytes a row; NULL = no image */
	};
};

/* page flags (low 16 bits of hub_page_def.flags) */
#define HUB_PF_NO_INTERRUPT 0x0001 /* a new notification waits until the page closes */
/* the time-out watches the phone: only hub_keepalive() restarts it, the owner's changes do
 * not (an app whose session the phone keeps alive with heartbeats) */
#define HUB_PF_WATCHDOG     0x0002
/* a page without a capturing container whose owner moves through its content itself: it hears
 * the slides as SCROLL_BOTTOM (forward) and SCROLL_TOP (back) events of no container, and the
 * left bar's tap is the slide forward on it, not a click */
#define HUB_PF_SLIDES       0x0004
/* the page lies over the dashboard, which stays on the display behind it: the dashboard's main
 * page as it shows now is drawn under the page's containers (darkened when one of them has
 * HUB_CF_DIM_UNDER) and follows its changes, on both lenses. For a page that is opened while the
 * dashboard is up and gives the display back to it: sys_page_open_over_dashboard()
 * (ui/sys_pages.h) sets it. */
#define HUB_PF_BACKDROP     0x0008
/* high 16 bits: the page closes after this many seconds without a change by its owner or
 * hub_keepalive() (0 = never); the owner gets SYSTEM_EXIT with HUB_EXIT_TIMEOUT */
#define HUB_PF_TIMEOUT(s)   ((uint32_t)(s) << 16)

/* ---- events ---- */
/*
 * The EvenHub OsEventTypeList values, except that the two FOREGROUND events tell what happens
 * to the hub's page: the G2's events of these numbers are about the app that covers the page
 * (4: one came up over it, 5: it has gone; svc_evenhub.c translates).
 */
enum hub_event_type {
	HUB_EVT_CLICK = 0,
	HUB_EVT_SCROLL_TOP = 1, /* HUB_KEY_UP on a capturing text that is at its top */
	HUB_EVT_SCROLL_BOTTOM = 2, /* HUB_KEY_DOWN on one that is at its end */
	HUB_EVT_DOUBLE_CLICK = 3,
	HUB_EVT_FOREGROUND_ENTER = 4, /* the page is on the panel: the first time (reason
				       * HUB_ENTER_FIRST), or again after FOREGROUND_EXIT */
	HUB_EVT_FOREGROUND_EXIT = 5, /* a notification, silent mode or the case hides it */
	HUB_EVT_ABNORMAL_EXIT = 6, /* the page could not be kept (its content failed) */
	HUB_EVT_SYSTEM_EXIT = 7, /* the page was closed by someone else than its owner */
	HUB_EVT_LONG_PRESS = 9,
	HUB_EVT_LONG_PRESS_RELEASE = 10,
	/* not an EvenHub value: the system asks the owner to end its app, as the user's YES to
	 * its close question does (a G2's SYSTEM_EXIT_NOTIFY, page event 0x4f: the feature
	 * menu's "Close"). Only an owner that takes part in the feature menu gets it
	 * (ui/sys_menu.h); hub_question_event() answers it with HUB_Q_YES. */
	HUB_EVT_EXIT_NOTIFY = 11,
};

enum hub_exit_reason { /* hub_event.reason of the exit events and of FOREGROUND_ENTER */
	HUB_EXIT_REPLACED = 1, /* another owner opened a page */
	HUB_EXIT_TIMEOUT = 2, /* HUB_PF_TIMEOUT expired */
	HUB_EXIT_SYSTEM = 3, /* hub_close(HUB_OWNER_NONE) */
	HUB_ENTER_FIRST = 4, /* FOREGROUND_ENTER: the page appears for the first time */
};

enum hub_lens {
	HUB_LENS_RIGHT = 0, /* the master's touch bar */
	HUB_LENS_LEFT = 1, /* the slave's, forwarded to the master */
};

struct hub_event {
	uint8_t type; /* enum hub_event_type */
	uint8_t owner; /* the page's owner */
	uint8_t id; /* input events: the capturing container (0 and HUB_KIND_NONE: none) */
	uint8_t kind; /* its enum hub_kind */
	int16_t index; /* list: the selected item, -1 otherwise */
	uint8_t lens; /* input events: enum hub_lens */
	uint8_t reason; /* exit events and FOREGROUND_ENTER: enum hub_exit_reason, 0 = none */
};

typedef void (*hub_event_cb)(const struct hub_event *evt);

struct hub_page_def {
	uint8_t owner; /* != HUB_OWNER_NONE */
	uint8_t count; /* containers */
	uint32_t flags; /* HUB_PF_* | HUB_PF_TIMEOUT(s) */
	const struct hub_container_def *containers;
	hub_event_cb on_event; /* may be NULL */
};

/*
 * Input mapping on the master while the page is on the panel (the G2's page events in
 * brackets; ui/input.h has the whole table of the G1's gestures):
 *   tap, right bar            CLICK (10) on the capturing container (a list: its selected
 *                             item)
 *   tap, left bar             the G2's slide forward (0x44, HUB_KEY_DOWN) when the capturing
 *                             container has something to slide through: a list with items, a
 *                             text longer than its box, a HUB_CF_SLIDES container. A CLICK
 *                             otherwise
 *   triple tap, either bar    the G2's slide back (0x45, HUB_KEY_UP)
 *   double tap                DOUBLE_CLICK (0x48; the page stays: the owner decides)
 *   long press / release      LONG_PRESS (8) / LONG_PRESS_RELEASE (0x4a)
 * The G1's bars sense no slide, hence the two stand-ins: the left bar's tap goes forward (the
 * next item, down), and three taps, which a G2 ignores, go back (the previous item, up).
 * What the slides do is the G2's: a capturing list moves its selection by one item, without
 * wrapping and without an event (common_list_inject_event 0x4f40c8); a capturing text scrolls
 * by HUB_SCROLL_STEP px, and at its end / top, or when all of it shows, the owner gets
 * SCROLL_BOTTOM / SCROLL_TOP instead (common_text_inject_event 0x4f620c); a page without a
 * capturing container does nothing with them. One case of a G2 has no G1 input: the slide
 * forward on a capturing text that fits its box (a G2 reports SCROLL_BOTTOM), where the left
 * bar's tap stays the click it is on every page with nothing to slide through; a page of the
 * glasses' own that wants it sets HUB_CF_SLIDES.
 * Events of a page without a capturing container carry id 0 and kind HUB_KIND_NONE.
 * While the glasses are not worn (get_wearing_state() 0: wear detection on and off the head,
 * or in the case) a gesture is dropped, as a G2 drops it (SVC_Settings_InputEventCheck
 * 0x46f178): hub_input() returns true and nothing happens.
 */

/* ---- pages ---- */

/*
 * Opens a page, replacing the open one (whose owner, if another, gets SYSTEM_EXIT with
 * HUB_EXIT_REPLACED). The screen comes up as soon as the running screen allows it (at once
 * from idle and over the dashboard, which gives way; after a notification otherwise); the
 * owner gets FOREGROUND_ENTER (HUB_ENTER_FIRST) when the page is on the panel, at once if the
 * hub screen is up already. Returns 0, or -EINVAL (bad
 * definition: count, kind, duplicate id, two capturing containers, too many items),
 * -E2BIG (content over HUB_TEXT_POOL_MAX / HUB_IMAGE_POOL_MAX), -ENOMEM (no heap), -EPERM
 * (slave). A failed open leaves the previous page as it was.
 */
int hub_open(const struct hub_page_def *def);
/* The same with the definition's parts as arguments (pages built at run time). */
int hub_open_containers(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint32_t flags,
			hub_event_cb on_event);
/*
 * Replaces the containers of the owner's open page, or of its guest; owner, flags and callback
 * stay. Errors as hub_open(), and -ENOENT when the owner has no open page or guest.
 */
int hub_rebuild(uint8_t owner, const struct hub_container_def *c, uint8_t n);
/*
 * Adds containers to the owner's page, after (so: drawn over) the ones it has, and removes
 * the last n again: a question put over a page. An added container that captures takes the
 * input while it is there. Errors as hub_rebuild(); -EINVAL also for an id the page has.
 */
int hub_append(uint8_t owner, const struct hub_container_def *c, uint8_t n);
int hub_trim(uint8_t owner, uint8_t n);
/*
 * The system overlay: containers put over whatever page is open, of no owner of its own (the
 * glasses' menu over an app). While it is there its callback gets the touch input (its
 * capturing container is the one that captures), and the page's owner sees it as something
 * that covers the page: FOREGROUND_EXIT when it comes, FOREGROUND_ENTER when it goes. A new
 * page, the page rebuilt or closed, and containers added to it or taken from it by its owner
 * (hub_append(), hub_trim()) take the overlay away; its callback then gets SYSTEM_EXIT. So
 * does a guest that comes (reason HUB_EXIT_SYSTEM); an overlay that opens over a guest takes
 * the guest's place (hub_guest_open()).
 * HUB_OVL_QUIET: the owner is told nothing, and the overlay stays when the owner rebuilds or
 * reopens its page (the display switched off over an app that goes on); c must then stay
 * valid for as long as the overlay is up.
 * hub_overlay_open(): 0, -ENOENT (no page), -EBUSY (an overlay is up), or hub_open()'s errors.
 */
#define HUB_OVL_QUIET 0x01
int hub_overlay_open(const struct hub_container_def *c, uint8_t n, hub_event_cb cb, uint8_t flags);
/* Other containers for the overlay that is up (what it shows changed): nobody is told. An
 * error: they did not fit and the overlay has gone (the page's owner hears FOREGROUND_ENTER,
 * the overlay's callback nothing). -ENOENT: no overlay. */
int hub_overlay_replace(const struct hub_container_def *c, uint8_t n);
int hub_overlay_close(void);
bool hub_overlay_up(void);
/*
 * The guest: the page of another owner over the open page, as a G2 starts an app of its
 * foreground layer over the app of its background layer (Even AI's box over a running
 * teleprompter, navigation or EvenHub page: ReStartCommandDataHandler 0x443b42, the page
 * manager's overlay 0x45cf6a). The page goes on under it: its owner changes it as before, and
 * what it draws shows around and above the guest's containers, which are drawn over the
 * page's (darkened under a guest's container with HUB_CF_DIM_UNDER), on both lenses.
 * - The guest's owner changes its containers with the functions below as an owner changes its
 *   page's (their ids are the guest's own: the page may have the same ones); hub_rebuild(),
 *   hub_append() and hub_trim() work on them, hub_close() with its owner takes the guest away.
 * - Input: the guest's while it is there (its capturing container; of its flags HUB_PF_SLIDES
 *   counts, the others are the page's: a guest has no time-out).
 * - Events: the page's owner hears FOREGROUND_EXIT when the guest comes and FOREGROUND_ENTER
 *   when it goes, as for the system overlay. The guest's owner hears FOREGROUND_ENTER
 *   (HUB_ENTER_FIRST) when it is on the panel, the screen's FOREGROUND_EXIT / _ENTER while it
 *   is there (the page's owner hears the screen's FOREGROUND_EXIT too, not its _ENTER), and
 *   SYSTEM_EXIT when it is taken away: with the page (closed: HUB_EXIT_SYSTEM,
 *   replaced by another owner's: HUB_EXIT_REPLACED; a G2 stops the foreground app for a new
 *   background one), or by a system overlay (HUB_EXIT_REPLACED).
 * - One of them at a time over the page, as a G2's foreground layer holds one app: the guest
 *   takes the system overlay's place, and a system overlay opened later takes the guest's (the
 *   menu's gesture over Even AI ends it, input event 0x11 at 0x4447f0).
 * - hub_owner() stays the page's owner; hub_guest() is the guest's (HUB_OWNER_NONE: none).
 * hub_guest_open(): 0, -ENOENT (no page), -EINVAL (owner none or the page's), -EBUSY (another
 * owner's guest is up), -EPERM (slave), or hub_open()'s errors. Over a guest of the same owner
 * it is that guest rebuilt, with these flags and callback.
 */
int hub_guest_open(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint32_t flags,
		   hub_event_cb cb);
uint8_t hub_guest(void);
/* Closes the owner's page (HUB_OWNER_NONE: whatever page is open), and the guest with it; or
 * the owner's guest. 0 or -ENOENT. */
int hub_close(uint8_t owner);
/* Sends the owner of the open page HUB_EVT_EXIT_NOTIFY; 0 or -ENOENT (the page is not its). */
int hub_exit_notify(uint8_t owner);
/* Owner of the open page, HUB_OWNER_NONE without one (a guest's: hub_guest()). */
uint8_t hub_owner(void);
/* Restarts the page's HUB_PF_TIMEOUT; 0 or -ENOENT. */
int hub_keepalive(uint8_t owner);

/*
 * The functions below change one container of the owner's page, or of the owner's guest. They
 * return 0, or -ENOENT (no such page or container), -EINVAL (the container is of another kind,
 * or a bad argument), -EPERM (slave).
 */

/*
 * Text, UTF-8. Positions are counted in characters, as the dimmed part is.
 *
 * hub_put_text() replaces the text from character `at` on with `text` (HUB_TEXT_END, or `at`
 * past the end: appends), as one operation: a streaming app rewrites its current line without
 * keeping or resending what is before it. What does not fit the container's capacity: a TAIL
 * container drops whole characters from the start (of `text` too when it alone is longer
 * than the capacity); any other container cuts `text` at a character boundary and returns
 * -E2BIG, the rest stored. Characters dropped from the start take the dimmed part and the
 * first line shown back with them, as hub_drop_text() does. Returns the character at which
 * `text` now starts (`at`, less what was dropped), or a negative error.
 * hub_set_text() is hub_put_text() at 0: the whole text is replaced, and the dimmed part and
 * the first line shown go back to 0 (0 on success). hub_append_text(): 0 on success.
 */
#define HUB_TEXT_END 0xffff
int hub_put_text(uint8_t owner, uint8_t id, uint16_t at, const char *text, size_t len);
#define hub_set_text(owner, id, text, len) hub_put_text(owner, id, 0, text, len)
static inline int hub_append_text(uint8_t owner, uint8_t id, const char *text, size_t len)
{
	int err = hub_put_text(owner, id, HUB_TEXT_END, text, len);

	return err > 0 ? 0 : err;
}
/*
 * Drops `chars` characters from the start of the text (what a reader of a scrolled text has
 * passed). The dimmed part shrinks by the characters dropped and the first line shown moves
 * back by the wrapped lines they took (the view stays on the same text when the cut follows
 * a "\n"). Returns the bytes dropped, or a negative error.
 */
int hub_drop_text(uint8_t owner, uint8_t id, uint16_t chars);
/* Draws the first `chars` characters dimmed (a teleprompter's part already read). */
int hub_set_dim(uint8_t owner, uint8_t id, uint16_t chars);
/*
 * Scrolls so that wrapped line `line` is the first one shown: 0 = the top, any line up to the
 * last (the rows below the text's end stay empty; a line beyond it counts as the last),
 * HUB_SCROLL_END = the text's end at the box's bottom.
 */
#define HUB_SCROLL_END (-1)
int hub_scroll(uint8_t owner, uint8_t id, int line);
/*
 * Scrolls by px pixels (down: > 0) as a G2 does for a swipe: not beyond the top or the text's
 * end. Returns 0 when the text moved, HUB_EVT_SCROLL_TOP / HUB_EVT_SCROLL_BOTTOM when it was
 * at that end already (within 3 px) or all of it shows, or a negative error.
 */
int hub_scroll_by(uint8_t owner, uint8_t id, int px);
/* Grey level (1..15) of a text. */
int hub_set_level(uint8_t owner, uint8_t id, uint8_t level);
/* Wrapped lines of the text and how many whole ones the container shows at once (pages = ceil). */
int hub_text_info(uint8_t owner, uint8_t id, uint16_t *lines, uint16_t *rows);
/* Width in px of one line of text in a font (enum hub_font), as a container lays it out: for
 * the boxes that a G2 sizes by their text. Any thread. */
int hub_text_width(uint8_t font, const char *text, size_t len);
/* Wraps a text as a text container with `width` px for its lines does: returns its lines and
 * stores in ends[] the byte at which each of the lines first .. first + max - 1 ends (the next
 * one starts there), for an owner that lays lines out itself (a box sized by its text, a view
 * of some lines of a long text). Any thread. */
int hub_text_wrap(uint8_t font, const char *text, size_t len, int width, int first, uint16_t *ends,
		  int max);

/*
 * List: replaces the items (<= HUB_LIST_MAX_ITEMS, within the container's cap); an item
 * longer than HUB_ITEM_MAX bytes is cut at a character boundary.
 */
int hub_set_list(uint8_t owner, uint8_t id, const struct hub_str *items, uint8_t count,
		 uint8_t selected);
/* Moves the selection to an item, the window following as for single steps to it. */
int hub_select(uint8_t owner, uint8_t id, int index);
/* Selected item (>= 0) or a negative error. */
int hub_selected(uint8_t owner, uint8_t id);
/* Copies a list item / the container's name, NUL-terminated; returns its length or < 0. */
int hub_get_item(uint8_t owner, uint8_t id, int index, char *out, size_t size);
int hub_get_name(uint8_t owner, uint8_t id, char *out, size_t size);

/*
 * Image content arriving in fragments: begin sizes it (w <= HUB_IMAGE_MAX_W, h <=
 * HUB_IMAGE_MAX_H), data stores 4 bpp bytes at a byte offset of the (w + 1) / 2 bytes a row
 * image, end shows it. A container that shows an image of the same size keeps showing it
 * while the new one is written over it (as a G2 does); otherwise the previous image is dropped
 * and nothing is shown until end. begin returns -E2BIG over HUB_IMAGE_POOL_MAX for the page,
 * -ENOMEM without heap.
 */
int hub_image_begin(uint8_t owner, uint8_t id, uint16_t w, uint16_t h);
int hub_image_data(uint8_t owner, uint8_t id, uint16_t offset, const uint8_t *data, size_t len);
int hub_image_end(uint8_t owner, uint8_t id);

/* ---- input (input.c, the G2 event path) ---- */
enum hub_key {
	HUB_KEY_TAP,
	HUB_KEY_DOUBLE_TAP,
	HUB_KEY_LONG_PRESS,
	HUB_KEY_LONG_RELEASE,
	HUB_KEY_DOWN, /* the G2's slides: forward (0x44), the next item / scroll down, */
	HUB_KEY_UP, /* and back (0x45), the previous item / scroll up */
};
/*
 * A touch gesture while the page is on the panel (master only). Returns true when the page
 * took it: the caller then does nothing else with it.
 */
bool hub_input(enum hub_key key, enum hub_lens lens);
/* ---- screen (screen_task.c, display_thread.c, screen_dispatch.c) ---- */
/* A page waits for its screen: process_for_IDLE() opens SCREEN_HUB. */
bool hub_screen_wanted(void);
/* The hub screen is on this lens's panel. */
bool hub_shown(void);
/* The open page, or without one the page that closed last, lies over the dashboard
 * (HUB_PF_BACKDROP). */
bool hub_over_dashboard(void);
/* A new notification may cover the page (no HUB_PF_NO_INTERRUPT). */
bool hub_interruptible(void);
/*
 * The hub screen's loop (process_for_hub): called when it starts and leaves. enter() with a
 * page open sends FOREGROUND_ENTER; leave() with the page still open FOREGROUND_EXIT.
 */
void hub_screen_enter(void);
void hub_screen_leave(void);
/* Changes with every change of the page, for the screen refresh thread. */
uint32_t hub_change_count(void);
/* The display thread has not drawn the page since the screen opened. */
bool hub_draw_pending(void);
/* The screen's ui_*_task() handler (display thread). */
int ui_hub_task(void *panel, void *ctx, int event);

/* ---- lens sync ---- */
/*
 * The transport to the other lens: sends one operation, hdr then data as one message, in
 * order, without blocking; returns 0 or -errno (the message was not queued). Set on both
 * lenses (the slave uses it to ask for a resync); NULL (the default) = no other lens.
 */
typedef int (*hub_sync_tx_t)(const void *hdr, size_t hdr_len, const void *data, size_t len);
void hub_sync_set_tx(hub_sync_tx_t tx);
/* One message from the other lens (the slave applies operations, the master answers resync
 * requests). */
void hub_sync_rx(const uint8_t *data, size_t len);

#endif /* G1_UI_HUB_HUB_H_ */
