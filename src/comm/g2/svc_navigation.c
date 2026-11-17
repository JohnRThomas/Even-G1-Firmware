/*
 * Phone protocol: navigation (0x08), the phone's turn-by-turn route, as a G2 serves it
 * (firmware 2.3.2.14: navigation_data_handler 0x5aaad4, navigation_ui_reflash_page_handler
 * 0x56d340, navigation_ui_event_handler 0x5a9336), on a hub page (ui/hub/hub.h).
 *
 * Every message is a navigation_main_msg_ctx {1 cmd (Navigation_Cmd_list), 2 magicRandom, one
 * sub-message}: 3 extend_info {1 errorCode, 2 errorMessage, 3 errorIndex} for the simple
 * commands, 4 LocationList, 5 basic_info, 6 mini_map_msg, 7 max_map_msg, 12 the answer to a
 * change of the travel mode. A G2 answers from its navigation page, each command only where
 * the page takes it, with the command, its magic and an empty sub-message:
 *  - START opens the page that waits for the route and is answered by it; with navigation up
 *    already, in silent mode or during an update it is dropped without an answer;
 *  - the first BASIC_INFO builds the map page, every later one updates it; RECALCULATING and
 *    NAVIGATION_COMPLETE are taken on the map page only, ERROR_INFO only while the page waits;
 *  - the heartbeat, EXIT and the travel-mode answer are taken on every page;
 *  - a message that does not fit the G2's message descriptor, a command the page does not
 *    take, and everything but START while navigation is not up, gets no answer at all.
 * The map pictures are the exception: their fragments are acknowledged whether or not
 * navigation is up (checked and kept only while it is), and so is a location list whose
 * counts do not match.
 * The page closes itself 20 s after the last message it was handed (its heartbeat counter),
 * through a notice; the end pages (arrival, error, lost connection) close after about 4 s.
 * Every exit of the page is reported: OS_NOTIFY_EXIT (13) {3: {}}. A tap on the map page
 * switches between its two views and reports the one that is up: OS_NOTIFY_REVIEW_CHANGED
 * (14) {9: {1: 2 the overview, 1 the turn}}. What the glasses send has magic 0.
 *
 * Started on the glasses (the menu's "Navigate", the shortcut's long press) the page asks the
 * app for the favourite places (1 {3: {}}), lists them, asks for the travel mode and names
 * both to the app (4 {8: {1 name, 3 index, 4 mode}}), which then sends the route.
 *
 * The map page's first view (navigation_ui_create_map_page 0x56960c): the time and the travel
 * mode at the top left, the distance and the time to go at the top right, the manoeuvre's
 * arrow, its distance and the road at the bottom left, the mini map (the middle of the phone's
 * 170 x 170 picture) at the bottom right. Its second view has the arrival and the speed in the
 * top line too and the overview below. The glasses' menu over the map page has the travel
 * mode (push 18, answered by 19) and "End session" (push 20).
 *
 * Not here: the overview picture (576 x 188, an LZ4 block of up to 60000 bytes, more than
 * the hub's image and this hardware's heap take: its fragments are acknowledged and counted,
 * the second view says "Loading map"); the compass (pushes 15 to 17, the calibration page,
 * the mini map turned by the heading: it shows north up).
 *
 * Runs on the master (the hub's pages are the master's). The page's events and the time-outs
 * are handled on the BLE work thread (navigation_tick()), so that the service's state and its
 * pushes have one thread.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include "comm/g2/nav_art.h"
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_navigation.h"
#include "system/clock.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"
#include "util/date.h"

enum nav_cmd {
	NAV_HEARTBEAT = 0,      /* APP_SEND_HEARTBEAT_CMD */
	NAV_LIST_REQUEST = 1,   /* OS_NOTIFY_MENU_STARTUP_REQUEST_LOCATION_LIST */
	NAV_LOCATION_LIST = 2,  /* APP_RESPONSE_LOCATION_LIST */
	NAV_LOCATION_NONE = 3,  /* APP_RESPONSE_LOCATION_NONE */
	NAV_SELECTED = 4,       /* OS_NOTIFY_LOCATION_SELECTED */
	NAV_START = 5,          /* APP_REQUEST_START_UP */
	NAV_ERROR_INFO = 6,     /* APP_SEND_ERROR_INFO_MSG */
	NAV_BASIC_INFO = 7,     /* APP_SEND_BASIC_INFO */
	NAV_MINI_MAP = 8,       /* APP_SNED_MINI_MAP_FILE */
	NAV_MAX_MAP = 9,        /* APP_SEND_MAX_MAP_FILE */
	NAV_RECALCULATING = 10, /* APP_REQUEST_RECALCULATING_LOCATION_START */
	NAV_COMPLETE = 11,      /* APP_REQUEST_NAVIGATION_COMPLETE */
	NAV_EXIT = 12,          /* APP_REQUEST_EXIT */
	NAV_NOTIFY_EXIT = 13,   /* OS_NOTIFY_EXIT */
	NAV_VIEW_CHANGED = 14,  /* OS_NOTIFY_REVIEW_CHANGED */
	NAV_SWITCH_REQ = 18,    /* OS_NOTIFY_REQUEST_SWITCH_TRANSPORT_METHOD */
	NAV_SWITCH_RSP = 19,    /* APP_RESPONSE_SWITCH_TRANSPORT_METHOD */
	NAV_END_REQ = 20,       /* OS_NOTIFY_REQUEST_END_SESSION */
};

/* envelope fields of the sub-messages */
#define F_EXT        3  /* extend_info_msg */
#define F_LIST       4  /* LocationList_msg {1 listNum, 2 locationName, 3 locationIconIndex} */
#define F_BASIC      5  /* basic_info_msg */
#define F_SELECT     8  /* os_select_location_msg {1 locationName, 3 locationIndex, 4 method} */
#define F_VIEW       9  /* view_info_msg {1 viewIndex} */
#define F_SWITCH     11 /* switch_transport_method_info_msg {1 method: 1 walking, 2 cycling} */
#define F_SWITCH_RSP 12 /* switch_transport_method_response_info_msg {1 status} */

/* basic_info_msg {1 directionSignIndex, 2 distance, 3 roadName, 4 spendTime, 5 remainDistance,
 * 6 etaTime, 7 speed, 8 navigateWorkMethod, 9 errorCode, 10 basicInfoIndex} */
#define B_DIRECTION 1
#define B_DISTANCE  2
#define B_SPEED     7
#define B_METHOD    8
#define B_ERROR     9
#define B_INDEX     10

#define METHOD_WALK 1 /* navigateWorkMethod; anything else is shown as cycling */

/* what a G2 takes (descriptor 0x7b0598): its texts are arrays of 64 characters */
static const struct pb_limit nav_limits[] = {
	{{3, 2}, PB_LIM_BYTES, 63},   /* extend_info.errorMessage */
	{{4, 2}, PB_LIM_COUNT, 20},   /* LocationList.locationName */
	{{4, 2}, PB_LIM_BYTES, 63},
	{{5, 2}, PB_LIM_BYTES, 63},   /* basic_info: distance .. speed */
	{{5, 3}, PB_LIM_BYTES, 63},
	{{5, 4}, PB_LIM_BYTES, 63},
	{{5, 5}, PB_LIM_BYTES, 63},
	{{5, 6}, PB_LIM_BYTES, 63},
	{{5, 7}, PB_LIM_BYTES, 63},
	{{6, 3}, PB_LIM_BYTES, 8192}, /* mini_map.mapRawData */
	{{7, 6}, PB_LIM_BYTES, 4096}, /* max_map.mapRawData */
	{{8, 1}, PB_LIM_BYTES, 63},   /* os_select_location.locationName */
};
#define LIST_MAX  20 /* places of a location list */
#define FIELD_MAX 63 /* bytes of a text field (the G2's arrays) */

/*
 * The G2's page counts 20 steps of 61 display ticks (16 ms or more each) from the last
 * message it was handed and leaves its end pages after 240 ticks. A travel mode picked in
 * the glasses' menu waits for the app's answer as long as the menu shows an entry loading
 * (RAM 0x20005aa0; navigation's own fallback is 7 s, 0x56d188).
 */
#define BEAT_MS 20000
#define END_MS  4000
#define MENU_MS 6000

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

/* the G2's texts (English) */
#define TXT_START     "Starting Navigate"
#define TXT_SELECT    "Select destination:"
#define TXT_HOW       "How are you getting there?"
#define TXT_ROUTE_TO  "Loading %s route to\n"
#define TXT_SWITCHING "Switching travel mode"
#define TXT_SWITCH    "Switch failed, Navigate closed."
#define TXT_OFF_ROUTE "You have gone off route\nRecalculating..."
#define TXT_COMPLETE  "Navigation complete"
#define TXT_TIMEOUT   "Connection timeout\nProcess stopped"
#define TXT_LOADING   "Loading map"
#define TXT_LOADING_2 "Loading\nmap"
#define TXT_FAILED    "Failed to start Navigate\n"
#define TXT_UNLOCK    "Unlock your phone to continue navigation."
#define TXT_LOST      "Connection lost. To continue please\nreconnect your glasses to the app."

static const char txt_none[] = "Add destinations to your favorites in the app\n"
			       "for direct access on your glasses";

/* the start's failure by extend_info.errorIndex (navigation_ui_startup_failed_exit_page
 * 0x56a6d8): 0 to 5, and any other as 1; 4 is TXT_UNLOCK alone */
static const char *const fail_reason[] = {
	"Location is too far away",
	"Location is too far away",
	"Something went wrong",
	"Please enable full location access to use this feature",
	NULL,
	"Location is too close",
};

static const char *const nav_modes[] = {"Walking", "Cycling"};

/* ---- the pages ---- */

enum nav_container {
	C_MSG = 1, /* a page with one text */
	/* the map page's first view */
	C_CLOCK,
	C_MODE,
	C_TRIP,  /* the distance and the time to go */
	C_TURN,
	C_DIST,
	C_ROAD,
	C_MAP,
	C_COVER, /* "Loading map" in the mini map's place */
	/* its second view, over the first */
	C_B_BACK,
	C_B_CLOCK,
	C_B_MODE,
	C_B_TRIP, /* arrival, speed, distance and time to go */
	C_B_COVER,
	/* the location list and the travel modes */
	C_HEAD,
	C_NAMES,
	C_FRAME,
	C_OWN,  /* and the next: the names that stand a pixel off the others */
	C_ICON = C_OWN + 2, /* and the next LIST_ROWS - 1 */
};
#define B_COUNT 5 /* containers of the second view */

/*
 * The map page (0x56960c). First view: the time at (0, 0), the travel mode's icon 16 px
 * after it at y 2; the time to go against the right edge with the distance to go 16 px
 * before it; the manoeuvre 60 x 60 at (0, 228), its distance at (72, 232), the road at
 * (72, 260) in a box of 368 px (a longer name wraps, and only its first line is on the
 * canvas); the mini map 120 x 120 in the bottom right corner. Second view: the same top line
 * with the arrival and, unless walking, the speed before the distance; the overview 576 x 188
 * at (0, 32), here its cover's text.
 */
#define TOP_GAP  16
#define MODE_Y   2
#define TURN_Y   (HUB_CANVAS_H - NAV_TURN_W)
#define DIST_X   72
#define DIST_Y   232
#define ROAD_Y   260
#define ROAD_W   368
#define MINI_W   120
#define MINI_X   (HUB_CANVAS_W - MINI_W)
#define MINI_Y   (HUB_CANVAS_H - MINI_W)
#define MAX_Y    32
#define TRIP_CAP (4 * (FIELD_MAX + 3))

/* the mini map: the phone's picture is MINI_SRC pixels square, 4 bits a pixel, its rows
 * MINI_STRIDE bytes; the MINI_W x MINI_W pixels from MINI_CROP on are shown
 * (navigation_update_rotated_img 0x572864) */
#define MINI_SRC    170
#define MINI_STRIDE 88
#define MINI_CROP   25
#define MINI_LEN    (MINI_W / 2 * MINI_W)

/*
 * The location list (navigation_ui_create_location_list_page 0x56b43c) and the travel modes
 * (navigation_ui_create_mode_list_page 0x56ba10): rows of 40 px, each a 24 x 24 icon 12 px
 * inside the row and the name 8 px after it, the row in focus white and outlined (1 px,
 * radius 10) around both, the others at 0x444444 with a dimmed icon. The list has its
 * heading at (0, 0) and five rows from y 60, a name at most 490 px wide and ending in "..."
 * beyond that; the two modes stand at (16, 56) under their heading at (16, 16).
 */
#define LIST_ROWS 5
#define LIST_Y    60
#define MODE_X    16
#define MODE_TOP  56
#define ROW_H     40
#define ROW_PAD   12
#define ROW_GAP   8
#define NAME_X    (ROW_PAD + NAV_ICON_W + ROW_GAP)
#define NAME_W    490
#define NAME_DY   7 /* a name's line below its row's top */
#define ICON_DIM  6 /* grey of an icon out of focus (opacity 100 of 255; the modes' 90) */

/* ---- map transfers ---- */

/* what the acknowledgement rules need of a map fragment, in this order */
enum map_slot {
	M_SESSION, /* mapSessionId */
	M_TOTAL,   /* the whole map's size */
	M_MODE,    /* compressMode */
	M_INDEX,   /* mapFragmentIndex */
	M_PACKET,  /* mapFragmentPacketSize */
	M_ERROR,   /* errorCode */
	M_DATA,    /* mapRawData: its length */
	M_SLOTS,
};

enum map_kind {
	MAP_MINI,
	MAP_MAX,
	MAP_KINDS,
};

struct map_fields {
	uint8_t field;        /* envelope field */
	uint8_t num[M_SLOTS]; /* field number of each slot */
	uint16_t max;         /* bytes of a whole map the G2 keeps */
};

static const struct map_fields maps[MAP_KINDS] = {
	/* mini_map_msg {1 mapSize, 2 compressMode, 3 mapRawData, 4 errorCode, 5 rotationAngle,
	 * 6 miniMapBorderEn, 7 mapSessionId, 8 mapFragmentIndex, 9 mapFragmentPacketSize} */
	{6, {7, 1, 2, 8, 9, 4, 3}, 18000},
	/* max_map_msg {1 mapSessionId, 2 mapTotalSize, 3 compressMode, 4 mapFragmentIndex,
	 * 5 mapFragmentPacketSize, 6 mapRawData, 7 errorCode} */
	{7, {1, 2, 3, 4, 5, 7, 6}, 60000},
};

enum map_mode { /* compressMode */
	MAP_RAW = 0,
	MAP_RLE = 1, /* pairs {count, value} */
	MAP_LZ4 = 2, /* one LZ4 block */
};

/* a transfer being received; one is open while something of it was counted (the G2's test) */
struct map_rx {
	uint32_t key[3]; /* its session, size and mode (M_SESSION..M_MODE) */
	uint32_t index;
	uint32_t received;
};

/* the mini map's buffer: the picture as it unpacks (a G2 keeps maps[MAP_MINI].max bytes),
 * and behind it room for an LZ4 block that is unpacked in place */
#define MINI_BUF (18000 + 18000 / 256 + 32)

/* ---- state (BLE work thread) ---- */

enum nav_state { /* the G2's navigation_ui_state values in brackets */
	NAV_NONE,
	NAV_MENU, /* started on the glasses: waiting for the app's places (0) */
	NAV_WAIT, /* waiting for the route (1) */
	NAV_LIST, /* the location list (2) */
	NAV_MODE, /* the travel modes (9) */
	NAV_MAP,  /* the map page (5) */
	NAV_END,  /* an end page: arrival, error (4), lost connection, no places (8) */
};

/* page events for navigation_tick() */
#define EV_CLICK   BIT(0)
#define EV_INPUT   BIT(1) /* a double click: handed to the page, which asks whether to close */
#define EV_GONE    BIT(2) /* closed by someone else (another page, the system) */
#define EV_COVERED BIT(3) /* something else took the panel */
#define EV_QUIT    BIT(4) /* the close question's YES */
#define EV_M_END   BIT(5) /* the glasses' menu: "End session" */
#define EV_M_MODE  BIT(6) /* ... a travel mode (nav_want) */
#define EV_FWD     BIT(7) /* the slide forward */
#define EV_REV     BIT(8) /* the slide back */
#define EV_BACK    BIT(9) /* a double click on the travel modes: the list again */
#define EV_MENU    BIT(10) /* the launcher's entry or the shortcut: the start on the glasses */

enum timer {
	T_BEAT,  /* nothing was handed to the page for BEAT_MS */
	T_END,   /* the end page's time is over */
	T_MENU,  /* the app did not answer the menu's travel mode */
	T_CLOCK, /* the minute is over */
	T_TIMERS
};

/* a place of the app's list */
struct nav_place {
	uint8_t len;
	uint8_t icon; /* locationIconIndex */
	char name[FIELD_MAX];
};

/* basic_info's texts, as the top lines need them */
enum info_text {
	I_DISTANCE, /* to the manoeuvre */
	I_ROAD,
	I_TIME,   /* spendTime: the time to go */
	I_REMAIN, /* the distance to go */
	I_ETA,
	I_SPEED,
	I_TEXTS,
};

/*
 * The route's entries in the glasses' menu (ui/sys_menu.h; a G2's menu_set_custom with the
 * table at RAM 0x20005cc0 when the map page is built): "Travel mode" with its two methods,
 * and "End session", which a G2 puts in the fourth row, after "Brightness" (the entry's
 * byte +0x1d). navigation_state_cb (0x56cb90) hears the picks.
 */
enum {
	ITEM_MODE = 1,
	ITEM_END = 2
};
static struct sys_menu_item nav_menu[] = {
	{.name = "Travel mode",
	 .options = nav_modes,
	 .option_count = ARRAY_SIZE(nav_modes),
	 .id = ITEM_MODE,
	 .checked = SYS_MENU_NONE,
	 .pending = SYS_MENU_NONE},
	{.name = "End session", .id = ITEM_END, .pos = 4},
};
static uint8_t nav_want; /* the method picked: 0 walking, 1 cycling */

static struct {
	atomic_t ev;
	uint8_t state;     /* enum nav_state */
	uint8_t armed;     /* BIT(enum timer) */
	bool view_b;       /* the map page shows its second view, the overview */
	bool off_route;    /* ... its "recalculating" text, in the place of both */
	bool cached;       /* a map page was built from info (0x20078674): it can come back */
	bool map_seen;     /* the map page took a message since the start (0x20078675) */
	uint8_t run;       /* the mini map as RLE: a pair's count, read */
	bool run_read;
	uint8_t pending;   /* the method asked of the app (1, 2), 0: none */
	uint8_t turn;      /* the manoeuvre and the method the page's pictures show */
	uint8_t icon;
	uint8_t place_n;
	uint8_t place_sel;
	uint8_t place_top; /* the list's first row */
	uint8_t mode_sel;
	uint16_t clock_w;
	uint32_t last_index; /* basicInfoIndex the map page showed last (0x20077c48) */
	uint32_t at[T_TIMERS];
	uint32_t unpacked; /* the mini map as RLE: bytes of the picture so far */
	uint8_t *mini;     /* the mini map being received: MINI_BUF bytes of the kernel heap */
	uint8_t *shot;     /* the mini map as it is shown: MINI_LEN bytes of the kernel heap */
	struct nav_place *places;
	struct map_rx map[MAP_KINDS];
	struct {
		bool valid;
		uint8_t code;   /* directionSignIndex */
		uint8_t method; /* navigateWorkMethod */
		char text[I_TEXTS][FIELD_MAX + 1];
	} info;
} nav;

static void nav_event(const struct hub_event *e);
static void nav_menu_pick(uint8_t id, int option);

static void timer_fn(struct k_timer *t)
{
	link_kick();
}
static K_TIMER_DEFINE(nav_timer, timer_fn, NULL);

static void arm(enum timer t, uint32_t ms)
{
	nav.at[t] = k_uptime_get_32() + ms;
	nav.armed |= BIT(t);
}

/* the page was handed something: its heartbeat counter starts again (0x56d340, its first
 * lines). The end pages have their own time. */
static void beat(void)
{
	if (nav.state != NAV_NONE && nav.state != NAV_END) {
		arm(T_BEAT, BEAT_MS);
	}
}

/* a push {1 cmd, 2: 0, field: {1 v}}, a zero left out */
static void push(uint32_t cmd, uint32_t field, uint32_t v)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, 0);
	mark = pb_sub_begin(&w, field);
	if (v != 0) {
		pb_put_varint(&w, 1, v);
	}
	pb_sub_end(&w, mark);
	link_notify(SID_NAVIGATION, w.buf, w.len);
}

/* ---- pages of one text ---- */

/* The page's containers: its page when none is up, else in the place of the ones that are.
 * What lay over the old ones goes with them; the glasses' menu comes back by itself, the close
 * question where the caller puts it back (asked_again()). */
static int page_put(const struct hub_container_def *c, uint8_t n)
{
	if (hub_owner() == SID_NAVIGATION) {
		return hub_rebuild(SID_NAVIGATION, c, n);
	}
	return hub_open_containers(SID_NAVIGATION, c, n, 0, nav_event);
}

enum msg_align {
	MSG_LEFT,   /* a label as wide as its longest line, the lines starting at its left */
	MSG_CENTRE, /* ... every line in its middle */
	MSG_WRAP,   /* the same in a label of MSG_WRAP_W px, which wraps */
};
#define MSG_WRAP_W 570

/*
 * A text alone in the middle of the canvas, as the G2's pages of one label
 * (navigation_ui_startup_page_create 0x568994 and the exit pages 0x56a484..0x56a840).
 */
static int message(const char *text, size_t len, enum msg_align align)
{
	struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = C_MSG,
		.flags = (align != MSG_LEFT ? HUB_CF_CENTER : 0) |
			 (align != MSG_WRAP ? HUB_CF_NOWRAP : 0),
		.w = HUB_CANVAS_W,
		.text = {text, len},
	};
	const char *s = text, *end = text + len, *nl;
	uint16_t lines = 1, rows;
	int width = 0, err;

	if (len == 0) {
		c.text.s = NULL;
	}
	for (; s < end; s = nl + 1) {
		nl = memchr(s, '\n', end - s);
		width = MAX(width, hub_text_width(HUB_FONT_BG27, s, (nl ? nl : end) - s));
		if (nl == NULL) {
			break;
		}
		lines++;
	}
	/* the label is as wide as its longest line; LVGL puts its middle on the canvas's:
	 * half the canvas less half the label, each rounded down */
	width = align == MSG_WRAP ? MSG_WRAP_W : width;
	if (width < HUB_CANVAS_W) {
		c.x = HUB_CANVAS_W / 2 - width / 2;
		c.w = width;
	}
	for (int pass = 0;; pass++) {
		c.h = lines * HUB_LINE_H;
		c.y = HUB_CANVAS_H / 2 - c.h / 2;
		err = page_put(&c, 1);
		/* a label that wraps is as high as the lines it came to */
		if (err != 0 || align != MSG_WRAP || pass != 0 ||
		    hub_text_info(SID_NAVIGATION, C_MSG, &lines, &rows) != 0 || lines == rows) {
			return err;
		}
		lines = MIN(lines, HUB_CANVAS_H / HUB_LINE_H);
	}
}

static void map_clear(void)
{
	k_free(nav.mini);
	nav.mini = NULL;
	k_free(nav.shot);
	nav.shot = NULL;
	memset(nav.map, 0, sizeof(nav.map));
}

static void places_drop(void)
{
	k_free(nav.places);
	nav.places = NULL;
	nav.place_n = 0;
}

/* no entries of navigation's in the glasses' menu, which then has no "Display off" either
 * (menu_set_custom(0, 0, 8, 1): when the page starts, 0x5a9336, and when the route's page gives
 * way, 0x56d340) */
static void menu_bare(void)
{
	sys_menu_set_app_items(SID_NAVIGATION, NULL, 0, SYS_MENU_NO_DISPLAY_OFF, NULL);
}

/*
 * The page has gone, or goes now (the G2's display exit): the app is told, whoever ended the
 * route (navigation_ui_exit_page_handler 0x57040c -> OS_NOTIFY_EXIT). This is also what the
 * close question's YES leads to.
 */
static void leave(void)
{
	hub_close(SID_NAVIGATION);
	sys_menu_clear_app_items(SID_NAVIGATION);
	map_clear();
	places_drop();
	nav.state = NAV_NONE;
	nav.armed = 0;
	nav.pending = 0;
	if (link_active()) {
		push(NAV_NOTIFY_EXIT, F_EXT, 0);
	}
}

/* an end page: the message for END_MS, then the page closes */
static void end_page(const char *text, enum msg_align align)
{
	if (message(text, strlen(text), align) != 0) {
		leave();
		return;
	}
	places_drop();
	nav.state = NAV_END;
	nav.armed = 0;
	nav.pending = 0;
	arm(T_END, END_MS);
}

/* ---- the map page ---- */

/* "%02d:%02d", with " AM" / " PM" after an hour of 1..12 in the 12-hour setting (0x56960c) */
static size_t clock_text(char *out, size_t size)
{
	struct bp_date d = {0};
	int hour;

	timestamp_to_date(get_date(), &d);
	hour = d.hour;
	if (get_dashboard_state()->dashboard_ts->time_disp_mode != 1) {
		return snprintf(out, size, "%02d:%02d", hour, d.minute);
	}
	return snprintf(out, size, "%02d:%02d %s", hour % 12 == 0 ? 12 : hour % 12, d.minute,
			hour < 12 ? "AM" : "PM");
}

/* the clock of the views that are up, and the time until the minute is over */
static void clock_draw(void)
{
	struct bp_date d = {0};
	char t[12];
	size_t n = clock_text(t, sizeof(t));

	hub_set_text(SID_NAVIGATION, C_CLOCK, t, n);
	if (nav.view_b) {
		hub_set_text(SID_NAVIGATION, C_B_CLOCK, t, n);
	}
	timestamp_to_date(get_date(), &d);
	arm(T_CLOCK, (60 - d.second % 60) * 1000);
}

/*
 * Texts of a top line, 16 px apart as a G2's labels. What parts them is a "~" drawn black
 * between two grey-level bytes (HUB_CF_LEVELS): 16 px wide in the G2's font, and nothing kerns
 * with a level byte. Should the font give it another width, blanks do.
 */
static size_t trip_text(char *out, size_t size, const uint8_t *which, int n)
{
	static const char black[] = "\x10~\x1f";
	const char *gap =
		hub_text_width(HUB_FONT_BG27, black, sizeof(black) - 1) == TOP_GAP ? black : "   ";
	size_t len = 0;

	for (int i = 0; i < n; i++) {
		len += snprintf(&out[len], size - len, "%s%s", nav.info.text[which[i]],
				i + 1 < n ? gap : "");
	}
	return len;
}

/* the texts of the map page's views from the route's info (0x569158) */
static void map_texts(void)
{
	/* walking has no speed (the label is hidden) */
	static const uint8_t a[] = {I_REMAIN, I_TIME};
	static const uint8_t b_ride[] = {I_ETA, I_SPEED, I_REMAIN, I_TIME};
	static const uint8_t b_walk[] = {I_ETA, I_REMAIN, I_TIME};
	bool walk = nav.info.method == METHOD_WALK;
	char t[TRIP_CAP];
	size_t n;

	hub_set_text(SID_NAVIGATION, C_DIST, nav.info.text[I_DISTANCE],
		     strlen(nav.info.text[I_DISTANCE]));
	hub_set_text(SID_NAVIGATION, C_ROAD, nav.info.text[I_ROAD], strlen(nav.info.text[I_ROAD]));
	n = trip_text(t, sizeof(t), a, ARRAY_SIZE(a));
	hub_set_text(SID_NAVIGATION, C_TRIP, t, n);
	if (nav.view_b) {
		n = trip_text(t, sizeof(t), walk ? b_walk : b_ride,
			      walk ? ARRAY_SIZE(b_walk) : ARRAY_SIZE(b_ride));
		hub_set_text(SID_NAVIGATION, C_B_TRIP, t, n);
	}
}

/* a picture of the page that is up, drawn anew */
static void art_put(uint8_t id, const uint8_t *px, uint16_t w)
{
	if (hub_image_begin(SID_NAVIGATION, id, w, w) == 0) {
		hub_image_data(SID_NAVIGATION, id, 0, px, w / 2 * w);
		hub_image_end(SID_NAVIGATION, id);
	}
}

/* the mini map in its place, and its cover's text away */
static void mini_draw(void)
{
	if (nav.shot == NULL || nav.state != NAV_MAP || nav.off_route) {
		return;
	}
	art_put(C_MAP, nav.shot, MINI_W);
	hub_set_text(SID_NAVIGATION, C_COVER, NULL, 0);
}

/* the second view over the first: a black canvas, the top line, the overview's cover */
static int view_b_put(void)
{
	uint16_t x = nav.clock_w + TOP_GAP;
	struct hub_container_def c[B_COUNT] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_B_BACK,
		 .flags = HUB_CF_OPAQUE,
		 .w = HUB_CANVAS_W,
		 .h = HUB_CANVAS_H},
		{.kind = HUB_KIND_TEXT,
		 .id = C_B_CLOCK,
		 .flags = HUB_CF_NOWRAP,
		 .w = x,
		 .h = HUB_LINE_H,
		 .cap = 12},
		{.kind = HUB_KIND_IMAGE,
		 .id = C_B_MODE,
		 .x = x,
		 .y = MODE_Y,
		 .w = NAV_ICON_W,
		 .h = NAV_ICON_W,
		 .img_w = NAV_ICON_W,
		 .img_h = NAV_ICON_W},
		{.kind = HUB_KIND_TEXT,
		 .id = C_B_TRIP,
		 .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT | HUB_CF_LEVELS,
		 .x = x + NAV_ICON_W,
		 .w = HUB_CANVAS_W - x - NAV_ICON_W,
		 .h = HUB_LINE_H,
		 .cap = TRIP_CAP},
		{.kind = HUB_KIND_TEXT,
		 .id = C_B_COVER,
		 .flags = HUB_CF_NOWRAP | HUB_CF_CENTER,
		 .y = MAX_Y,
		 .w = HUB_CANVAS_W,
		 .h = HUB_LINE_H,
		 .text = HUB_S(TXT_LOADING)},
	};
	uint8_t *px = k_malloc(NAV_ICON_LEN);
	int err;

	if (px != NULL) {
		nav_art_icon(px, nav.icon == METHOD_WALK ? NAV_ICON_WALK : NAV_ICON_BIKE, 15);
		c[2].pixels = px;
	}
	err = hub_append(SID_NAVIGATION, c, ARRAY_SIZE(c));
	k_free(px);
	return err;
}

/*
 * The map page from the route's info (navigation_ui_create_map_page 0x56960c): the first
 * view, and the second over it if that was up; the mini map if one is in. The route's
 * entries come into the glasses' menu, the method the info names ticked.
 */
static int map_open(void)
{
	char clock[12];
	size_t n = clock_text(clock, sizeof(clock));
	uint16_t x = hub_text_width(HUB_FONT_BG27, clock, n) + TOP_GAP;
	struct hub_container_def c[] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_CLOCK,
		 .flags = HUB_CF_NOWRAP,
		 .w = x,
		 .h = HUB_LINE_H,
		 .cap = sizeof(clock)},
		{.kind = HUB_KIND_IMAGE,
		 .id = C_MODE,
		 .x = x,
		 .y = MODE_Y,
		 .w = NAV_ICON_W,
		 .h = NAV_ICON_W,
		 .img_w = NAV_ICON_W,
		 .img_h = NAV_ICON_W},
		{.kind = HUB_KIND_TEXT,
		 .id = C_TRIP,
		 .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT | HUB_CF_LEVELS,
		 .x = x + NAV_ICON_W,
		 .w = HUB_CANVAS_W - x - NAV_ICON_W,
		 .h = HUB_LINE_H,
		 .cap = TRIP_CAP},
		{.kind = HUB_KIND_IMAGE,
		 .id = C_TURN,
		 .y = TURN_Y,
		 .w = NAV_TURN_W,
		 .h = NAV_TURN_W,
		 .img_w = NAV_TURN_W,
		 .img_h = NAV_TURN_W},
		{.kind = HUB_KIND_TEXT,
		 .id = C_DIST,
		 .flags = HUB_CF_NOWRAP,
		 .x = DIST_X,
		 .y = DIST_Y,
		 .w = MINI_X - DIST_X,
		 .h = HUB_LINE_H,
		 .cap = FIELD_MAX},
		{.kind = HUB_KIND_TEXT,
		 .id = C_ROAD,
		 .x = DIST_X,
		 .y = ROAD_Y,
		 .w = ROAD_W,
		 .h = HUB_CANVAS_H - ROAD_Y,
		 .cap = FIELD_MAX},
		{.kind = HUB_KIND_IMAGE,
		 .id = C_MAP,
		 .x = MINI_X,
		 .y = MINI_Y,
		 .w = MINI_W,
		 .h = MINI_W},
		{.kind = HUB_KIND_TEXT,
		 .id = C_COVER,
		 .x = MINI_X,
		 .y = MINI_Y,
		 .w = MINI_W,
		 .h = 2 * HUB_LINE_H,
		 .cap = sizeof(TXT_LOADING_2),
		 .text = HUB_S(TXT_LOADING_2)},
	};
	uint8_t *px = k_malloc(NAV_ART_MAX + NAV_ICON_LEN);
	int err;

	nav.turn = nav.info.code;
	nav.icon = nav.info.method;
	if (px != NULL) {
		nav_art_turn(px, nav.turn);
		nav_art_icon(&px[NAV_ART_MAX],
			     nav.icon == METHOD_WALK ? NAV_ICON_WALK : NAV_ICON_BIKE, 15);
		c[1].pixels = &px[NAV_ART_MAX];
		c[3].pixels = px;
	}
	c[0].text = (struct hub_str){clock, n};
	err = page_put(c, ARRAY_SIZE(c));
	k_free(px);
	if (err != 0) {
		return err;
	}
	nav.state = NAV_MAP;
	nav.off_route = false;
	nav.cached = true;
	nav.clock_w = x - TOP_GAP;
	if (nav.view_b && view_b_put() != 0) {
		nav.view_b = false;
	}
	clock_draw();
	map_texts();
	mini_draw();
	nav_menu[0].checked =
		nav.info.method == 1 || nav.info.method == 2 ? nav.info.method - 1 : SYS_MENU_NONE;
	nav_menu[0].pending = SYS_MENU_NONE;
	sys_menu_set_app_items(SID_NAVIGATION, nav_menu, ARRAY_SIZE(nav_menu), 0, nav_menu_pick);
	return 0;
}

/* basic_info into the route's info: the texts, each cut at a G2's 63 bytes; a control
 * character is a blank (the top lines' text takes the bytes 0x10..0x1f as grey levels) */
static void info_take(const uint8_t *m, uint32_t len)
{
	struct pb_field f;

	nav.info.valid = true;
	nav.info.code = pb_get_varint(m, len, B_DIRECTION, 0);
	nav.info.method = pb_get_varint(m, len, B_METHOD, 0);
	for (int i = 0; i < I_TEXTS; i++) {
		size_t n = 0;

		if (pb_find(m, len, B_DISTANCE + i, &f) && f.wire == PB_WIRE_BYTES) {
			n = MIN(f.len, FIELD_MAX);
			for (size_t k = 0; k < n; k++) {
				nav.info.text[i][k] = f.data[k] < 0x20 ? ' ' : f.data[k];
			}
		}
		nav.info.text[i][n] = '\0';
	}
}

/* The close question was up before the page was rebuilt for a reroute: it is put back over the
 * new page, the same option in focus (a G2's stays over "You have gone off route" and over the
 * map that comes back, REAL-G2-DIFFERENCES.md V12). */
static void asked_again(bool asked)
{
	if (asked) {
		hub_question_reopen(SID_NAVIGATION);
	}
}

/* the map page shows the route's info: what changed of its pictures, and the texts
 * (0x569158) */
static void map_update(void)
{
	uint8_t *px;

	if (nav.off_route) {
		/* the page is the rerouting text alone: both views come back */
		bool asked = hub_question_up(SID_NAVIGATION);

		map_open();
		asked_again(asked);
		return;
	}
	if (nav.turn == nav.info.code && nav.icon == nav.info.method) {
		map_texts();
		return;
	}
	px = k_malloc(NAV_ART_MAX);
	if (px != NULL && nav.turn != nav.info.code) {
		nav_art_turn(px, nav.info.code);
		art_put(C_TURN, px, NAV_TURN_W);
	}
	if (px != NULL && nav.icon != nav.info.method) {
		nav_art_icon(px, nav.info.method == METHOD_WALK ? NAV_ICON_WALK : NAV_ICON_BIKE,
			     15);
		art_put(C_MODE, px, NAV_ICON_W);
		if (nav.view_b) {
			art_put(C_B_MODE, px, NAV_ICON_W);
		}
	}
	k_free(px);
	nav.turn = nav.info.code;
	nav.icon = nav.info.method;
	map_texts();
}

/* ---- the mini map ---- */

/*
 * The picture is in: a BMP of 4 bits a pixel with its palette at offset 54, bottom-up unless
 * its height is negative; a palette entry's grey is (220 R + 36 G) >> 8 (0x567d1c). Whatever
 * size it claims it is read as MINI_SRC pixels square, and its middle is what the page shows
 * (0x572864; a G2 turns it by its compass first), under the wearer's arrow and inside the
 * frame's corners (the images a G2 lays over it, 0x56960c).
 */
static void mini_take(const uint8_t *bmp, uint32_t n)
{
	uint8_t grey[16] = {0};
	uint32_t colors, base, at;
	uint8_t *row;
	bool up;
	uint8_t px;

	if (n < 54 || bmp[0] != 'B' || bmp[1] != 'M' || sys_get_le16(&bmp[28]) != 4) {
		return;
	}
	if (nav.shot == NULL) {
		nav.shot = k_malloc(MINI_LEN);
	}
	if (nav.shot == NULL) {
		return;
	}
	colors = sys_get_le32(&bmp[46]);
	colors = colors == 0 || colors > 16 ? 16 : colors;
	for (uint32_t i = 0; i < 16; i++) {
		at = 54 + 4 * i;
		/* an index past the palette is index 0 */
		grey[i] = i >= colors || at + 2 >= n ? grey[0]
						     : (220 * bmp[at + 2] + 36 * bmp[at + 1]) >> 12;
	}
	up = (int32_t)sys_get_le32(&bmp[22]) > 0;
	for (uint32_t y = 0; y < MINI_W; y++) {
		row = &nav.shot[y * (MINI_W / 2)];
		base = MINI_CROP + y;
		base = sys_get_le32(&bmp[10]) + (up ? MINI_SRC - 1 - base : base) * MINI_STRIDE;
		for (uint32_t x = 0; x < MINI_W; x++) {
			at = base + (MINI_CROP + x) / 2;
			px = at < n ? bmp[at] : 0;
			px = grey[(MINI_CROP + x) & 1 ? px & 0x0f : px >> 4];
			row[x / 2] = x & 1 ? row[x / 2] | px : px << 4;
		}
		nav_art_map_marks(row, y, MINI_W);
	}
}

/* a fragment's data into the mini map's buffer, by the transfer's compressMode
 * (store_mini_map_data 0x56c5fc unpacks the whole; here RLE is unpacked as it comes) */
static void mini_store(const struct map_rx *rx, const uint8_t *d, uint32_t n)
{
	uint32_t total = rx->key[M_TOTAL];
	uint32_t run;

	if (nav.mini == NULL || n == 0) {
		return;
	}
	if (rx->key[M_MODE] == MAP_LZ4) {
		if (rx->received + n <= total) {
			memcpy(nav.mini + MINI_BUF - total + rx->received, d, n);
		}
	} else if (rx->key[M_MODE] == MAP_RLE) {
		for (uint32_t i = 0; i < n; i++) {
			if (nav.run_read) {
				run = MIN(nav.run, maps[MAP_MINI].max - nav.unpacked);
				memset(nav.mini + nav.unpacked, d[i], run);
				nav.unpacked += run;
			} else {
				nav.run = d[i];
			}
			nav.run_read = !nav.run_read;
		}
	} else {
		memcpy(nav.mini + rx->received, d, n);
	}
}

/*
 * The transfer is complete: the picture is unpacked where the page takes map pictures (while
 * it waits for the route and on the map page, 0x56d340 states 1 and 5), kept as the page
 * shows it and drawn if the map page is up; the page that is built later shows it too.
 */
static void mini_done(const struct map_rx *rx)
{
	uint32_t total = rx->key[M_TOTAL];
	uint32_t n = rx->received;

	if (nav.mini != NULL && (nav.state == NAV_MAP || nav.state == NAV_WAIT)) {
		if (rx->key[M_MODE] == MAP_LZ4) {
			n = lz4_unpack(nav.mini, nav.mini + MINI_BUF - total, total);
		} else if (rx->key[M_MODE] == MAP_RLE) {
			n = nav.unpacked;
		}
		mini_take(nav.mini, n);
	}
	k_free(nav.mini);
	nav.mini = NULL;
	mini_draw();
}

/* ---- map fragments ---- */

/*
 * A fragment of a map (0x5aaad4, commands 8 and 9), acknowledged with its session, size,
 * mode, index and packet size and the errorCode. While navigation is not up it is dropped,
 * with errorCode 0 ("fragment %d arrived while navigation not running, drop"). With no
 * transfer open it must be fragment 0; with one open it must carry the same session, size and
 * mode and the next index, and the whole may not exceed the G2's buffer. A refused fragment
 * (errorCode 7) drops the open transfer; fragment 0 does not restart one. The mini map is
 * kept as it comes and shown when complete; the overview is only counted.
 */
static void handle_map(struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	enum map_kind kind = cmd - NAV_MINI_MAP;
	const struct map_fields *k = &maps[kind];
	struct map_rx *rx = &nav.map[kind];
	uint32_t v[M_SLOTS] = {0};
	const uint8_t *data = NULL;
	struct pb_writer w;
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *m;
	uint32_t len = 0;
	bool done = false;
	size_t mark;

	m = pb_get_bytes(msg->payload, msg->len, k->field, &len);
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		for (int i = 0; i < M_SLOTS; i++) {
			if (f.num == k->num[i] && (f.wire == PB_WIRE_BYTES) == (i == M_DATA)) {
				v[i] = i == M_DATA ? f.len : f.varint;
				data = i == M_DATA ? f.data : data;
			}
		}
	}
	v[M_ERROR] = 0;
	if (nav.state == NAV_NONE) {
		/* nothing is kept */
	} else if (rx->received == 0 && rx->index == 0 && v[M_INDEX] != 0) {
		v[M_ERROR] = RESULT_FAIL; /* none open: answered with the fragment's own values */
	} else if ((rx->received == 0 && rx->index == 0) ||
		   (memcmp(rx->key, v, sizeof(rx->key)) == 0 && v[M_INDEX] == rx->index + 1)) {
		if (v[M_INDEX] == 0) {
			memcpy(rx->key, v, sizeof(rx->key));
			if (kind == MAP_MINI) {
				k_free(nav.mini);
				nav.mini = v[M_TOTAL] <= k->max ? k_malloc(MINI_BUF) : NULL;
				nav.unpacked = 0;
				nav.run_read = false;
			}
		}
		rx->index = v[M_INDEX];
		if (rx->received + v[M_DATA] > k->max) {
			v[M_ERROR] = RESULT_FAIL;
		} else {
			if (kind == MAP_MINI) {
				mini_store(rx, data, v[M_DATA]);
			}
			rx->received += v[M_DATA];
			done = rx->received == v[M_TOTAL];
		}
	} else {
		/* out of turn: the mini map's answer has the open transfer's session, size and
		 * mode, the overview's has none (its record is cleared first) */
		v[M_ERROR] = RESULT_FAIL;
		memset(v, 0, sizeof(rx->key));
		if (kind == MAP_MINI) {
			memcpy(v, rx->key, sizeof(rx->key));
		}
	}
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, k->field);
	for (int i = 0; i < M_DATA; i++) {
		if (v[i]) {
			pb_put_varint(&w, k->num[i], v[i]);
		}
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
	if (done) {
		/* a complete map is handed to the page */
		if (kind == MAP_MINI) {
			mini_done(rx);
		}
		beat();
	}
	if (done || (v[M_ERROR] != 0 && (rx->received != 0 || rx->index != 0))) {
		if (kind == MAP_MINI) {
			k_free(nav.mini);
			nav.mini = NULL;
		}
		memset(rx, 0, sizeof(*rx));
	}
}

/* ---- the location list and the travel modes ---- */

/*
 * A place's name as its row shows it; a control character is a blank (a line break would be
 * a row). A name wider than NAME_W is the label's LV_LABEL_LONG_DOT: the first line of the
 * name wrapped at NAME_W (after a break character, or where it is full), and "..." from the
 * letter on that line that the dots' room at the label's end starts in, or in the place of
 * the line's last letter when it ends before that. Returns its bytes, *width its px.
 */
static size_t name_put(char *out, const char *name, size_t n, int *width)
{
	size_t line = 0, full = 0, cut = 0, next;
	int room;

	for (size_t i = 0; i < n; i++) {
		out[i] = (uint8_t)name[i] < 0x20 ? ' ' : name[i];
	}
	*width = hub_text_width(HUB_FONT_BG27, out, n);
	if (*width <= NAME_W) {
		return n;
	}
	room = NAME_W - hub_text_width(HUB_FONT_BG27, "...", 3);
	for (size_t i = 0; i < n; i = next) {
		for (next = i + 1; next < n && (out[next] & 0xc0) == 0x80; next++) {
		}
		if (hub_text_width(HUB_FONT_BG27, out, next) > NAME_W) {
			break;
		}
		full = next;
		/* LVGL's break characters (lv_text_is_break_char, 0x492ca4) */
		if (strchr(" ,.;:-_)]}", out[i]) != NULL) {
			line = next;
		}
		/* the last letter that begins before the dots' room, a blank at the line's
		 * end apart */
		if (out[i] != ' ' && hub_text_width(HUB_FONT_BG27, out, i) <= room) {
			cut = i;
		}
	}
	line = line != 0 ? line : full;
	/* the label keeps the width of that line as it was before the dots */
	*width = hub_text_width(HUB_FONT_BG27, out, line);
	while (cut >= line && cut > 0) {
		/* a letter of the next line: back to this line's last */
		do {
			cut--;
		} while (cut > 0 && ((out[cut] & 0xc0) == 0x80 || out[cut] == ' '));
	}
	memcpy(&out[cut], "...", 3);
	return cut + 3;
}

/* the icon of a place by its locationIconIndex (0x56b43c: 1, 2, any other) */
static enum nav_icon place_icon(uint8_t index)
{
	return index == 1 ? NAV_ICON_HOME : index == 2 ? NAV_ICON_WORK : NAV_ICON_PLACE;
}

/*
 * The rows' page as it is now: the location list's from place_top on under its heading, or
 * the two travel modes under theirs. Built anew for every change: the outline of the row in
 * focus moves and follows its name's width. The names' container takes the input: a click
 * picks the row in focus, the slides move the focus.
 *
 * A name stands 7 px below its row's top, and what is in the row in focus a pixel further
 * right and down, by the outline's width. The list's first place stands a pixel higher than
 * the others (a G2 lays a row's name out once, when it builds the row, and builds that one
 * with the outline).
 */
static int rows_show(bool modes)
{
	uint16_t x0 = modes ? MODE_X : 0, y0 = modes ? MODE_TOP : LIST_Y;
	uint8_t n = modes ? ARRAY_SIZE(nav_modes) : nav.place_n;
	uint8_t top = modes ? 0 : nav.place_top;
	uint8_t sel = modes ? nav.mode_sel : nav.place_sel;
	struct hub_container_def c[3 + 2 + LIST_ROWS] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_HEAD,
		 .flags = HUB_CF_NOWRAP,
		 .x = modes ? MODE_X : 0,
		 .y = modes ? MODE_X : 0,
		 .w = HUB_CANVAS_W - MODE_X,
		 .h = HUB_LINE_H,
		 .text = {modes ? TXT_HOW : TXT_SELECT}},
		{.kind = HUB_KIND_TEXT,
		 .id = C_NAMES,
		 .flags = HUB_CF_NOWRAP | HUB_CF_CAPTURE | HUB_CF_SLIDES,
		 .line_space = ROW_H - HUB_LINE_H,
		 .level = HUB_LEVEL_DIM,
		 .x = x0 + NAME_X,
		 .y = y0 + NAME_DY,
		 .w = NAME_W,
		 .h = (LIST_ROWS - 1) * ROW_H + HUB_LINE_H},
		{.kind = HUB_KIND_TEXT,
		 .id = C_FRAME,
		 .border_width = 1,
		 .border_color = 15,
		 .border_radius = 10,
		 .x = x0,
		 .h = ROW_H},
	};
	char text[LIST_ROWS * (FIELD_MAX + 4)];
	char own[2][FIELD_MAX + 3];
	uint8_t *px = k_malloc(LIST_ROWS * NAV_ICON_LEN);
	size_t len = 0, o = 0;
	uint8_t count = 3;
	int width, err;

	for (int k = 0, i = top; k < LIST_ROWS && i < n; k++, i++) {
		const char *name = modes ? nav_modes[i] : nav.places[i].name;
		size_t name_len = modes ? strlen(name) : nav.places[i].len;
		enum nav_icon icon = modes ? NAV_ICON_WALK + i : place_icon(nav.places[i].icon);
		bool focus = i == sel, first = !modes && i == 0;

		if (k != 0) {
			text[len++] = '\n';
		}
		if (focus || first) {
			/* a line of its own, a pixel off the others' */
			c[count++] = (struct hub_container_def){
				.kind = HUB_KIND_TEXT,
				.id = C_OWN + o,
				.flags = HUB_CF_NOWRAP,
				.level = focus ? 15 : HUB_LEVEL_DIM,
				.x = x0 + NAME_X + focus,
				.y = y0 + k * ROW_H + NAME_DY + focus - first,
				.w = NAME_W,
				.h = HUB_LINE_H,
				.text = {own[o], name_put(own[o], name, name_len, &width)},
			};
			if (c[count - 1].text.len == 0) {
				c[count - 1].text.s = NULL;
			}
			o++;
		} else {
			len += name_put(&text[len], name, name_len, &width);
		}
		if (focus) {
			c[2].y = y0 + k * ROW_H;
			c[2].w = NAME_X + width + ROW_PAD + 2;
		}
		if (px != NULL) {
			nav_art_icon(&px[k * NAV_ICON_LEN], icon, focus ? 15 : ICON_DIM);
			c[count++] = (struct hub_container_def){
				.kind = HUB_KIND_IMAGE,
				.id = C_ICON + k,
				.x = x0 + ROW_PAD + focus,
				.y = y0 + k * ROW_H + (ROW_H - NAV_ICON_W) / 2,
				.w = NAV_ICON_W,
				.h = NAV_ICON_W,
				.img_w = NAV_ICON_W,
				.img_h = NAV_ICON_W,
				.pixels = &px[k * NAV_ICON_LEN],
			};
		}
	}
	c[1].text = (struct hub_str){len ? text : NULL, len};
	err = page_put(c, count);
	k_free(px);
	return err;
}

/*
 * A slide moves the focus by a row, not beyond the ends (where a G2's list bounces); the
 * list's window follows so that a row before and after the one in focus stays in view where
 * the list has one (navigation_inject_event 0x5711d8, mode_inject_event 0x5723a0).
 */
static void rows_move(int step)
{
	bool modes = nav.state == NAV_MODE;
	int n = modes ? ARRAY_SIZE(nav_modes) : nav.place_n;
	int to = (modes ? nav.mode_sel : nav.place_sel) + step;
	int rel = to - nav.place_top;

	if (to < 0 || to >= n) {
		return;
	}
	if (modes) {
		nav.mode_sel = to;
	} else {
		nav.place_sel = to;
		if (rel < 2) {
			nav.place_top = MIN(nav.place_top, MAX(to - 1, 0));
		} else if (rel >= LIST_ROWS - 2) {
			nav.place_top = MAX(nav.place_top, MIN(to + 1, n - 1) - (LIST_ROWS - 1));
		}
	}
	rows_show(modes);
}

/* LocationList_msg: 1..20 places, as many names and as many icons, which may come packed
 * (0x5aaad4 "location list count invalid") */
static bool list_ok(const uint8_t *m, uint32_t len)
{
	uint32_t num = 0, names = 0, icons = 0;
	struct pb_reader r;
	struct pb_field f;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num == 1 && f.wire == PB_WIRE_VARINT) {
			num = f.varint;
		} else if (f.num == 2) {
			names++;
		} else if (f.num == 3 && f.wire == PB_WIRE_VARINT) {
			icons++;
		} else if (f.num == 3) {
			/* packed: a varint ends with a byte whose top bit is clear */
			for (uint32_t i = 0; i < f.len; i++) {
				icons += !(f.data[i] & 0x80);
			}
		}
	}
	return num >= 1 && num <= LIST_MAX && num == names && num == icons;
}

/* a list that list_ok() passed, kept for the list's page; false: no memory */
static bool list_take(const uint8_t *m, uint32_t len)
{
	uint32_t names = 0, icons = 0;
	struct pb_reader r;
	struct pb_field f;

	places_drop();
	nav.places = k_calloc(LIST_MAX, sizeof(nav.places[0]));
	if (nav.places == NULL) {
		return false;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num == 2 && f.wire == PB_WIRE_BYTES && names < LIST_MAX) {
			nav.places[names].len = MIN(f.len, FIELD_MAX);
			memcpy(nav.places[names++].name, f.data, MIN(f.len, FIELD_MAX));
		} else if (f.num == 3 && f.wire == PB_WIRE_VARINT && icons < LIST_MAX) {
			nav.places[icons++].icon = MIN(f.varint, UINT8_MAX);
		} else if (f.num == 3 && f.wire == PB_WIRE_BYTES) {
			uint32_t v = 0, shift = 0;

			for (uint32_t i = 0; i < f.len && icons < LIST_MAX; i++) {
				v |= (uint32_t)(f.data[i] & 0x7f) << MIN(shift, 28);
				shift += 7;
				if (!(f.data[i] & 0x80)) {
					nav.places[icons++].icon = MIN(v, UINT8_MAX);
					v = 0;
					shift = 0;
				}
			}
		}
	}
	nav.place_n = names;
	nav.place_sel = 0;
	nav.place_top = 0;
	return true;
}

/*
 * A click on the travel modes (0x56d340, state 9): the place and the mode are named to the
 * app, OS_NOTIFY_LOCATION_SELECTED {8: {1 name, 3 index, 4 mode: 1 walking, 2 cycling}}, and
 * the page waits for the route under "Loading Walk route to" / "Loading Bike route to" and
 * the place's name.
 */
static void mode_pick(void)
{
	const struct nav_place *p = &nav.places[nav.place_sel];
	char text[sizeof(TXT_ROUTE_TO) + 4 + FIELD_MAX];
	size_t name = p->len;
	struct pb_writer w;
	size_t n, mark;

	reply_begin(&w, NAV_SELECTED, 0);
	mark = pb_sub_begin(&w, F_SELECT);
	if (p->len != 0) {
		pb_put_bytes(&w, 1, p->name, p->len);
	}
	if (nav.place_sel != 0) {
		pb_put_varint(&w, 3, nav.place_sel);
	}
	pb_put_varint(&w, 4, nav.mode_sel + 1);
	pb_sub_end(&w, mark);
	link_notify(SID_NAVIGATION, w.buf, w.len);

	n = snprintf(text, sizeof(text), TXT_ROUTE_TO, nav.mode_sel == 0 ? "Walk" : "Bike");
	memcpy(&text[n], p->name, name);
	places_drop();
	if (message(text, n + name, MSG_WRAP) != 0) {
		leave();
		return;
	}
	nav.state = NAV_WAIT;
}

/* ---- the page's events ---- */

static void nav_event(const struct hub_event *e)
{
	atomic_val_t ev;

	switch (hub_question_event(SID_NAVIGATION, e)) {
	case HUB_Q_YES:
		atomic_or(&nav.ev, EV_QUIT);
		link_kick();
		return;
	case HUB_Q_NO:
	case HUB_Q_TAKEN:
		return;
	default:
		break;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		ev = EV_CLICK;
		break;
	case HUB_EVT_SCROLL_BOTTOM:
		ev = EV_FWD;
		break;
	case HUB_EVT_SCROLL_TOP:
		ev = EV_REV;
		break;
	case HUB_EVT_DOUBLE_CLICK:
		/* the G2's close question (0x4effc0(1, 8); ui/hub/hub_question.h: YES is
		 * leave()) on the pages that wait, the list and the map page; the travel modes
		 * go back to the list; the end pages take no double click */
		if (nav.state == NAV_MODE) {
			ev = EV_BACK;
		} else if (nav.state != NAV_END) {
			hub_question_open(SID_NAVIGATION);
			ev = EV_INPUT;
		} else {
			return;
		}
		break;
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		ev = EV_GONE;
		break;
	case HUB_EVT_FOREGROUND_EXIT:
		ev = EV_COVERED;
		break;
	default:
		/* a long press is not handed to the page */
		return;
	}
	atomic_or(&nav.ev, ev);
	link_kick();
}

static void nav_menu_pick(uint8_t id, int option)
{
	if (id == ITEM_MODE) {
		nav_want = (uint8_t)option;
	}
	atomic_or(&nav.ev, id == ITEM_MODE ? EV_M_MODE : EV_M_END);
	link_kick();
}

/* ---- dispatch ---- */

/* the launch check of a G2 (SVC_Settings_AppLaunchCheck 0x46f402): nothing starts in silent
 * mode or during an update */
static bool may_start(void)
{
	return get_dashboard_state()->display_mode != DISPLAY_SILENT && !link_updating();
}

/* what a start begins with (navigation_ui_startup_page_create 0x568994) */
static void started(enum nav_state state)
{
	atomic_clear(&nav.ev);
	map_clear();
	places_drop();
	menu_bare();
	nav.state = state;
	nav.armed = 0;
	nav.view_b = false;
	nav.off_route = false;
	nav.cached = false;
	nav.map_seen = false;
	nav.pending = 0;
	nav.last_index = 0;
	nav.info.valid = false;
	beat();
}

/*
 * START (0x5aaad4 -> RequestDisplayStartUp(8)): dropped with navigation up already
 * (_SyncScheduleManagerThreadHandler 0x467134 "received same app id") and by the launch
 * check; else the page that waits for the route comes up, over whatever is displayed, and
 * answers (0x568994).
 */
static void start(struct link_msg *msg, uint32_t magic)
{
	if (nav.state != NAV_NONE || !may_start() ||
	    message(TXT_START, strlen(TXT_START), MSG_LEFT) != 0) {
		return;
	}
	started(NAV_WAIT);
	reply_result(msg, NAV_START, magic, F_EXT, 1, 0);
}

/*
 * Navigation started on the glasses (0x568994 without data): the start page, and the app is
 * asked for its places, OS_NOTIFY_MENU_STARTUP_REQUEST_LOCATION_LIST {3: {}}; without the
 * phone the notice that the connection is lost, as an end page.
 */
static void menu_start(void)
{
	if (nav.state != NAV_NONE || !may_start()) {
		return;
	}
	if (!link_active()) {
		started(NAV_NONE);
		end_page(TXT_LOST, MSG_CENTRE);
		return;
	}
	if (message(TXT_START, strlen(TXT_START), MSG_LEFT) != 0) {
		return;
	}
	started(NAV_MENU);
	push(NAV_LIST_REQUEST, F_EXT, 0);
}

/* ERROR_INFO on the waiting page: the failure's page by errorIndex */
static void start_failed(uint32_t index)
{
	char text[sizeof(TXT_FAILED) + 64];

	if (index == 4) {
		end_page(TXT_UNLOCK, MSG_CENTRE);
		return;
	}
	snprintf(text, sizeof(text), TXT_FAILED "%s",
		 fail_reason[index < ARRAY_SIZE(fail_reason) ? index : 1]);
	end_page(text, MSG_CENTRE);
}

/*
 * The answer to a travel mode picked in the glasses' menu (0x56d340, 0xfa): status 0 with a
 * method asked for: that method is the route's, and the page goes on waiting for the route.
 * Anything else on the waiting page: the map page comes back as it was, or, if none was up,
 * the notice that the switch failed.
 */
static void switch_answer(uint32_t status)
{
	if (status == 0 && nav.pending != 0) {
		nav.info.method = nav.pending;
	} else if (nav.state == NAV_WAIT) {
		if (!nav.cached || !nav.info.valid || map_open() != 0) {
			end_page(TXT_SWITCH, MSG_LEFT);
		}
	}
	nav.pending = 0;
	nav.armed &= ~BIT(T_MENU);
}

static void handle_navigation(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	uint32_t field = F_EXT;
	struct pb_field index;
	const uint8_t *sub;
	uint32_t len = 0;
	bool has_index;
	bool asked;

	/* "navigation protobuf decode failed": nothing is answered */
	if (!g2_header_fits(cmd, magic) ||
	    !pb_limits_ok(msg->payload, msg->len, nav_limits, ARRAY_SIZE(nav_limits))) {
		return;
	}
	sub = pb_get_bytes(msg->payload, msg->len, F_EXT, &len);
	switch (cmd) {
	case NAV_MINI_MAP:
	case NAV_MAX_MAP:
		handle_map(msg, cmd, magic);
		return;
	case NAV_LOCATION_LIST:
		/* a list that is wrong is refused under the command of the glasses' request for
		 * it; one that is right is for a navigation started on the glasses */
		sub = pb_get_bytes(msg->payload, msg->len, F_LIST, &len);
		if (sub == NULL) {
			return;
		}
		if (!list_ok(sub, len)) {
			reply_result(msg, NAV_LIST_REQUEST, magic, F_EXT, 1, 1);
			return;
		}
		break;
	case NAV_START:
		start(msg, magic);
		return;
	case NAV_SWITCH_RSP:
		/* "switch method response: bad msg_ctx tag %d, drop" */
		sub = pb_get_bytes(msg->payload, msg->len, F_SWITCH_RSP, &len);
		if (sub == NULL) {
			return;
		}
		break;
	case NAV_HEARTBEAT:
	case NAV_LOCATION_NONE:
	case NAV_ERROR_INFO:
	case NAV_BASIC_INFO:
	case NAV_RECALCULATING:
	case NAV_COMPLETE:
	case NAV_EXIT:
		break;
	default:
		/* a command of the glasses' own, an unknown one */
		return;
	}
	/* the rest is the page's (0x56d340): without it nothing is done and nothing answered */
	if (nav.state == NAV_NONE) {
		return;
	}
	beat();
	/* "a map page was up": it took a message */
	nav.map_seen |= nav.state == NAV_MAP;
	switch (cmd) {
	case NAV_LOCATION_LIST:
		/* on the start page only: answered under the request's command, and listed */
		if (nav.state != NAV_MENU || !list_take(sub, len)) {
			return;
		}
		reply_result(msg, NAV_LIST_REQUEST, magic, F_EXT, 1, 0);
		if (rows_show(false) != 0) {
			leave();
			return;
		}
		nav.state = NAV_LIST;
		return;
	case NAV_LOCATION_NONE:
		/* "receive none location list": its notice, no answer */
		if (nav.state == NAV_MENU) {
			end_page(txt_none, MSG_CENTRE);
		}
		return;
	case NAV_ERROR_INFO:
		if (nav.state != NAV_WAIT) {
			return;
		}
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		start_failed(pb_get_varint(sub, len, 3, 0) & 0xff);
		return;
	case NAV_BASIC_INFO:
		/* answered {5: {}}: the first builds the map page, a later one updates it and
		 * takes the rerouting text off */
		if (nav.state != NAV_WAIT && nav.state != NAV_MAP) {
			return;
		}
		sub = pb_get_bytes(msg->payload, msg->len, F_BASIC, &len);
		info_take(sub, len);
		has_index = pb_find(sub, len, B_INDEX, &index) && index.wire == PB_WIRE_VARINT;
		if (nav.state == NAV_MAP) {
			if (has_index) {
				nav.last_index = index.varint;
			}
			map_update();
		} else {
			/* waiting again after a map page: "basic info index is greater than
			 * navigation_map_reflash_index, skip" */
			if (nav.map_seen && has_index && nav.last_index < index.varint) {
				return;
			}
			if (map_open() != 0) {
				return;
			}
		}
		field = F_BASIC;
		break;
	case NAV_RECALCULATING:
		/* the rerouting text alone: the views, the map and what was received of the
		 * maps go */
		if (nav.state != NAV_MAP) {
			return;
		}
		asked = hub_question_up(SID_NAVIGATION);
		nav.off_route = true;
		message(TXT_OFF_ROUTE, strlen(TXT_OFF_ROUTE), MSG_LEFT);
		map_clear();
		asked_again(asked);
		break;
	case NAV_COMPLETE:
		if (nav.state != NAV_MAP) {
			return;
		}
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		end_page(TXT_COMPLETE, MSG_LEFT);
		return;
	case NAV_EXIT:
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		leave();
		return;
	case NAV_SWITCH_RSP:
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		switch_answer(pb_get_varint(sub, len, 1, 0) & 0xff);
		return;
	default: /* the heartbeat */
		break;
	}
	reply_result(msg, cmd, magic, field, field == F_BASIC ? B_ERROR : 1, 0);
}

/* ---- the BLE work thread's turn ---- */

/* a click (0x56d340, page message 0xf2 with event 10) */
static void click(void)
{
	switch (nav.state) {
	case NAV_MAP:
		/* the other view, and the app is told which (0x5aa6b0). Under the rerouting
		 * text only the choice changes. */
		if (hub_question_up(SID_NAVIGATION)) {
			break;
		}
		if (!nav.off_route &&
		    (nav.view_b ? hub_trim(SID_NAVIGATION, B_COUNT) : view_b_put()) != 0) {
			break;
		}
		nav.view_b = !nav.view_b;
		if (nav.view_b && !nav.off_route) {
			clock_draw();
			map_texts();
		}
		push(NAV_VIEW_CHANGED, F_VIEW, nav.view_b ? 2 : 1);
		break;
	case NAV_LIST:
		/* the place in focus: how to get there */
		nav.mode_sel = 0;
		if (rows_show(true) == 0) {
			nav.state = NAV_MODE;
		}
		break;
	case NAV_MODE:
		mode_pick();
		break;
	default:
		break;
	}
}

/*
 * The picks of the glasses' menu over the map page (navigation_state_cb 0x56cb90; a G2's
 * lens with the phone tells the app, its other lens sends the page on). "End session": the
 * app is told (20), and the page is the start page again, waiting for the app's places. A
 * travel mode: the app is asked for it (18), and the page waits for the route under
 * "Switching travel mode"; without the app's answer the switch has failed.
 */
static void menu_picks(atomic_val_t ev, uint8_t due)
{
	bool map = nav.state == NAV_MAP;

	nav.map_seen |= map && (ev & (EV_M_END | EV_M_MODE));
	if (ev & EV_M_END) {
		push(NAV_END_REQ, F_EXT, 0);
	} else if (ev & EV_M_MODE) {
		nav.pending = nav_want + 1;
		push(NAV_SWITCH_REQ, F_SWITCH, nav.pending);
		arm(T_MENU, MENU_MS);
	}
	if (map && (ev & (EV_M_END | EV_M_MODE))) {
		/* the route's page gives way (page messages 0xf8, 0xf9) */
		const char *text = ev & EV_M_END ? TXT_START : TXT_SWITCHING;

		nav.armed &= ~BIT(T_CLOCK);
		nav.view_b = false;
		if (message(text, strlen(text), MSG_LEFT) != 0) {
			leave();
			return;
		}
		if (ev & EV_M_END) {
			/* "end session: cancel in-flight switch pairing" */
			nav.pending = 0;
			nav.armed &= ~BIT(T_MENU);
			nav.cached = false;
		}
		nav.state = ev & EV_M_END ? NAV_MENU : NAV_WAIT;
		menu_bare();
	}
	if (due & BIT(T_MENU)) {
		/* "navigation: menu loading timeout": no method is asked for any more, and
		 * the page that waits for the switch gives up (nav_handle_menu_timeout
		 * 0x56cfac) */
		nav.pending = 0;
		if (nav.state == NAV_WAIT) {
			end_page(TXT_SWITCH, MSG_LEFT);
		}
	}
}

/*
 * The page's events and the time-outs. A page that went without us (another app's page, the
 * system) and one that silent mode hides (SilentMode_SetStatusFromApp 0x46e724 stops the
 * display) has left. Every input handed to the page restarts its heartbeat counter. Without
 * a message for BEAT_MS the page gives way to the notice of the lost connection (0x56a484).
 */
static void navigation_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&nav.ev);
	uint32_t now = k_uptime_get_32();
	uint32_t next = UINT32_MAX;
	uint8_t was = nav.armed;

	if ((ev & EV_MENU) && nav.state == NAV_NONE) {
		menu_start();
		ev = 0;
		was = nav.armed;
	}
	if (nav.state == NAV_NONE) {
		return;
	}
	for (int t = 0; t < T_TIMERS; t++) {
		if ((was & BIT(t)) && (int32_t)(now - nav.at[t]) >= 0) {
			nav.armed &= ~BIT(t);
		}
	}
	was &= ~nav.armed; /* the ones that are due */
	if ((ev & (EV_GONE | EV_QUIT)) || (was & BIT(T_END)) ||
	    ((ev & EV_COVERED) && get_dashboard_state()->display_mode == DISPLAY_SILENT)) {
		leave();
		return;
	}
	if (ev & (EV_CLICK | EV_INPUT | EV_FWD | EV_REV | EV_BACK)) {
		beat();
		was &= ~BIT(T_BEAT);
	}
	menu_picks(ev, was);
	if (ev & EV_CLICK) {
		click();
	}
	if ((ev & (EV_FWD | EV_REV)) && (nav.state == NAV_LIST || nav.state == NAV_MODE)) {
		rows_move(ev & EV_FWD ? 1 : -1);
	}
	if ((ev & EV_BACK) && nav.state == NAV_MODE) {
		/* "double click, back to location list": the place stays in focus, in the
		 * third row where the list has two places before and after it */
		nav.place_top = MAX(nav.place_n - LIST_ROWS, 0);
		if (nav.place_sel < nav.place_n - 2) {
			nav.place_top = MAX(nav.place_sel - 2, 0);
		}
		if (rows_show(false) == 0) {
			nav.state = NAV_LIST;
		}
	}
	if ((was & BIT(T_CLOCK)) && nav.state == NAV_MAP) {
		clock_draw();
	}
	if ((was & BIT(T_BEAT)) && nav.state != NAV_NONE && nav.state != NAV_END) {
		end_page(TXT_TIMEOUT, MSG_LEFT);
	}
	now = k_uptime_get_32();
	for (int t = 0; t < T_TIMERS; t++) {
		if (nav.armed & BIT(t)) {
			next = MIN(next, (uint32_t)MAX((int32_t)(nav.at[t] - now), 1));
		}
	}
	if (next != UINT32_MAX && nav.state != NAV_NONE) {
		k_timer_start(&nav_timer, K_MSEC(next), K_NO_WAIT);
	}
}

/* ui/sys_pages.c, ui/screen_task.c: the start is navigation_tick()'s (menu_start()) */
void navigation_menu_start(void)
{
	atomic_or(&nav.ev, EV_MENU);
	link_kick();
}

G2_SERVICE_DEFINE(navigation, .sid = SID_NAVIGATION, .handle = handle_navigation,
		  .tick = navigation_tick);
