/*
 * Phone protocol: navigation (0x08), the phone's turn-by-turn route, as a G2 serves it
 * (firmware 2.3.0.24: navigation_data_handler 0x5a59a8, navigation_ui_reflash_page_handler
 * 0x568068, navigation_ui_event_handler 0x5a4232), on a hub page (ui/hub/hub.h).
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
 * The map pictures are the exception: their fragments are checked and acknowledged whether or
 * not navigation is up, and so is a location list whose counts do not match.
 * The page closes itself 20 s after the last message it was handed (its heartbeat counter),
 * through a notice; the end pages (arrival, error, lost connection) close after about 4 s.
 * Every exit of the page is reported: OS_NOTIFY_EXIT (13) {3: {}}. A tap on the map page
 * switches between its two views and reports the one that is up: OS_NOTIFY_REVIEW_CHANGED
 * (14) {9: {1: 2 the overview, 1 the turn}}. What the glasses send has magic 0.
 *
 * The page shows the manoeuvre (an arrow of the font and words), the distance to it and the
 * road at the top, the time, distance, arrival and speed to go below, and the mini map (the
 * middle of the phone's 170 x 170 picture, north up: this hardware has no compass) at the
 * bottom right.
 *
 * Not here: the overview picture (576 x 188, an LZ4 block of up to 60000 bytes, more than
 * this hardware's heap takes: its fragments are acknowledged and counted, the second view
 * says "Loading map"); navigation started from the glasses' menu (pushes 1 and 4, the location and mode lists);
 * the compass (pushes 15 to 17). The glasses' menu over the route has the travel mode (push
 * 18, answered by 19) and "End session" (push 20).
 *
 * Runs on the master (the hub's pages are the master's). The page's events and the time-outs
 * are handled on the BLE work thread (navigation_tick()), so that the service's state and its
 * pushes have one thread.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"

enum nav_cmd {
	NAV_HEARTBEAT = 0,      /* APP_SEND_HEARTBEAT_CMD */
	NAV_LIST_REQUEST = 1,   /* OS_NOTIFY_MENU_STARTUP_REQUEST_LOCATION_LIST */
	NAV_LOCATION_LIST = 2,  /* APP_RESPONSE_LOCATION_LIST */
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
#define F_VIEW       9  /* view_info_msg {1 viewIndex} */
#define F_SWITCH     11 /* switch_transport_method_info_msg {1 method: 1 walking, 2 cycling} */
#define F_SWITCH_RSP 12 /* switch_transport_method_response_info_msg {1 status} */

/* basic_info_msg {1 directionSignIndex, 2 distance, 3 roadName, 4 spendTime, 5 remainDistance,
 * 6 etaTime, 7 speed, 8 navigateWorkMethod, 9 errorCode, 10 basicInfoIndex} */
#define B_DIRECTION 1
#define B_DISTANCE  2
#define B_ROAD      3
#define B_TIME      4
#define B_SPEED     7
#define B_ERROR     9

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
#define LIST_MAX 20 /* places of a location list */

/*
 * The G2's page counts 20 steps of 61 display ticks (16 ms or more each) from the last
 * message it was handed and leaves its end pages after 240 ticks.
 */
#define BEAT_MS 20000
#define END_MS  4000

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

#define STR_RECALCULATING 72 /* gui_strings: "You have gone off route.\nRecalculating..." */

/* the G2's texts (English) */
#define TXT_START    "Starting Navigate"
#define TXT_COMPLETE "Navigation complete"
#define TXT_TIMEOUT  "Connection timeout\nProcess stopped"
#define TXT_LOADING  "Loading map"
#define TXT_FAILED   "Failed to start Navigate\n"
#define TXT_UNLOCK   "Unlock your phone to continue navigation."

/* the start's failure by extend_info.errorIndex (navigation_ui_startup_failed_exit_page
 * 0x56553c): 2, 3, 5, any other; 4 is TXT_UNLOCK alone */
static const char *const fail_reason[] = {
	"Something went wrong",
	"Please enable full location access to use this feature",
	"Location is too close",
	"Location is too far away",
};

/* ---- the page ---- */

enum nav_container {
	C_ROUTE = 1, /* manoeuvre, distance and road; the messages */
	C_TRIP = 2,  /* time, distance, arrival and speed to go */
	C_MAP = 3,   /* the mini map */
};

#define FIELD_MAX 63  /* bytes of a text field (the G2's arrays) */
#define ROUTE_CAP 160 /* arrow, distance, manoeuvre and road */
#define TRIP_CAP  128 /* two lines */

/* the mini map: the phone's picture is MINI_SRC pixels square, 4 bits a pixel, its rows
 * MINI_STRIDE bytes; the MINI_W x MINI_W pixels from MINI_CROP on are shown
 * (navigation_update_rotated_img 0x56d434), as many rows of them as a hub image takes */
#define MINI_SRC    170
#define MINI_STRIDE 88
#define MINI_CROP   25
#define MINI_W      120
#define MINI_H      MIN(MINI_W, HUB_IMAGE_MAX_H)
#define MINI_SKIP   ((MINI_W - MINI_H) / 2)

/* three lines and two below them at the top of the canvas, the map in the bottom right
 * corner as on a G2 (456, 168) */
/* the G2's turn page (0x564500; rendering_spec.md part (c)): the trip at the top right, the
 * manoeuvre and the road at the bottom left (growing upward), the mini map at the bottom
 * right; lines 28 px apart */
static const struct hub_container_def nav_containers[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_ROUTE,
	 .flags = HUB_CF_BOTTOM,
	 .line_space = 1,
	 .x = 0,
	 .y = HUB_CANVAS_H - 3 * (HUB_LINE_H + 1),
	 .w = HUB_CANVAS_W - MINI_W - 8,
	 .h = 3 * (HUB_LINE_H + 1),
	 .cap = ROUTE_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_TRIP,
	 .flags = HUB_CF_RIGHT,
	 .line_space = 1,
	 .x = 0,
	 .y = 0,
	 .w = HUB_CANVAS_W,
	 .h = 2 * (HUB_LINE_H + 1),
	 .cap = TRIP_CAP},
	{.kind = HUB_KIND_IMAGE,
	 .id = C_MAP,
	 .x = HUB_CANVAS_W - MINI_W,
	 .y = HUB_CANVAS_H - MINI_W + MINI_SKIP,
	 .w = MINI_W,
	 .h = MINI_H},
};

/*
 * The manoeuvre of directionSignIndex (NavigateRoadSignType 1..35, g2-python's DIRECTION
 * table): one byte a code, the arrow in the high nibble (U+2190 + n, in the panel's font) and
 * the words in the low one (the n-th string of turn_words).
 */
enum turn_arrow {
	A_LEFT = 0x0,
	A_UP = 0x1,
	A_RIGHT = 0x2,
	A_DOWN = 0x3,
	A_UP_LEFT = 0x6,
	A_UP_RIGHT = 0x7,
	A_DOWN_RIGHT = 0x8,
	A_DOWN_LEFT = 0x9,
};

enum turn_word {
	W_DEPART = 1,
	W_STRAIGHT,
	W_RIGHT,
	W_LEFT,
	W_SLIGHT_RIGHT,
	W_SLIGHT_LEFT,
	W_SHARP_RIGHT,
	W_SHARP_LEFT,
	W_UTURN,
	W_ROUNDABOUT,
	W_ROUNDABOUT_EXIT,
	W_MERGE,
	W_KEEP_RIGHT,
	W_KEEP_LEFT,
};

static const char turn_words[] = "\0Depart\0Straight on\0Turn right\0Turn left\0Slight right\0"
				 "Slight left\0Sharp right\0Sharp left\0U-turn\0Roundabout\0"
				 "Exit roundabout\0Merge\0Keep right\0Keep left";

#define T(arrow, word) ((arrow) << 4 | (word))

static const uint8_t turns[] = {
	T(A_UP, W_DEPART),                  /* 1 DEPART */
	T(A_UP, W_STRAIGHT),                /* 2 STRAIGHT */
	T(A_RIGHT, W_RIGHT),                /* 3 TURN_RIGHT */
	T(A_LEFT, W_LEFT),                  /* 4 TURN_LEFT */
	T(A_UP_RIGHT, W_SLIGHT_RIGHT),      /* 5 TURN_SLIGHT_RIGHT */
	T(A_UP_LEFT, W_SLIGHT_LEFT),        /* 6 TURN_SLIGHT_LEFT */
	T(A_DOWN_RIGHT, W_SHARP_RIGHT),     /* 7 TURN_SHARP_RIGHT */
	T(A_DOWN_LEFT, W_SHARP_LEFT),       /* 8 TURN_SHARP_LEFT */
	T(A_DOWN, W_UTURN),                 /* 9 UTURN_CLOCKWISE */
	T(A_DOWN, W_UTURN),                 /* 10 UTURN_COUNTERCLOCKWISE */
	T(A_DOWN_RIGHT, W_ROUNDABOUT),      /* 11 ROUNDABOUT_SHARP_RIGHT_CW */
	T(A_RIGHT, W_ROUNDABOUT),           /* 12 ROUNDABOUT_RIGHT_CCW */
	T(A_RIGHT, W_ROUNDABOUT),           /* 13 ROUNDABOUT_RIGHT_CW */
	T(A_UP_RIGHT, W_ROUNDABOUT),        /* 14 ROUNDABOUT_SLIGHT_RIGHT_CCW */
	T(A_UP_RIGHT, W_ROUNDABOUT),        /* 15 ROUNDABOUT_SLIGHT_RIGHT_CW */
	T(A_UP, W_ROUNDABOUT),              /* 16 ROUNDABOUT_STRAIGHT_CCW */
	T(A_UP, W_ROUNDABOUT),              /* 17 ROUNDABOUT_STRAIGHT_CW */
	T(A_UP_LEFT, W_ROUNDABOUT),         /* 18 ROUNDABOUT_SLIGHT_LEFT_CCW */
	T(A_UP_LEFT, W_ROUNDABOUT),         /* 19 ROUNDABOUT_SLIGHT_LEFT_CW */
	T(A_LEFT, W_ROUNDABOUT),            /* 20 ROUNDABOUT_LEFT_CCW */
	T(A_LEFT, W_ROUNDABOUT),            /* 21 ROUNDABOUT_LEFT_CW */
	T(A_DOWN_LEFT, W_ROUNDABOUT),       /* 22 ROUNDABOUT_SHARP_LEFT_CCW */
	T(A_DOWN_LEFT, W_ROUNDABOUT),       /* 23 ROUNDABOUT_SHARP_LEFT_CW */
	T(A_DOWN, W_ROUNDABOUT),            /* 24 ROUNDABOUT_UTURN_CCW */
	T(A_DOWN, W_ROUNDABOUT),            /* 25 ROUNDABOUT_UTURN_CW */
	T(A_UP, W_ROUNDABOUT),              /* 26 ROUNDABOUT_CCW */
	T(A_UP, W_ROUNDABOUT),              /* 27 ROUNDABOUT_CW */
	T(A_UP_RIGHT, W_ROUNDABOUT_EXIT),   /* 28 ROUNDABOUT_EXIT_CCW */
	T(A_UP_LEFT, W_ROUNDABOUT_EXIT),    /* 29 ROUNDABOUT_EXIT_CW */
	T(A_UP_RIGHT, W_MERGE),             /* 30 MERGE_RIGHT */
	T(A_UP_LEFT, W_MERGE),              /* 31 MERGE_LEFT */
	T(A_UP_RIGHT, W_KEEP_RIGHT),        /* 32 FORK_RIGHT */
	T(A_UP_LEFT, W_KEEP_LEFT),          /* 33 FORK_LEFT */
	T(A_UP, W_MERGE),                   /* 34 MERGE_UNSPECIFIED */
	T(A_DOWN_RIGHT, W_ROUNDABOUT),      /* 35 ROUNDABOUT_SHARP_RIGHT_CCW */
};

/* between the texts of a line */
#define SEP " \xc2\xb7 "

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
	NAV_WAIT, /* waiting for the route (1) */
	NAV_MAP,  /* the map page (5) */
	NAV_END,  /* an end page: arrival, error (4), lost connection (8) */
};

/* page events for navigation_tick() */
#define EV_CLICK   BIT(0)
#define EV_INPUT   BIT(1) /* a double click: handed to the page, which asks whether to close */
#define EV_GONE    BIT(2) /* closed by someone else (another page, the system) */
#define EV_COVERED BIT(3) /* something else took the panel */
#define EV_QUIT    BIT(4) /* the close question's YES */
#define EV_M_END   BIT(5) /* the glasses' menu: "End session" */
#define EV_M_MODE  BIT(6) /* ... a travel mode (nav_want) */

enum timer {
	T_BEAT, /* nothing was handed to the page for BEAT_MS */
	T_END,  /* the end page's time is over */
	T_MENU, /* the app did not answer the menu's travel mode */
	T_TIMERS
};

/*
 * The route's entries in the glasses' menu (ui/sys_menu.h; a G2's menu_set_custom from
 * navigation_ui_rebuild_map_page_from_cache 0x567b28): "Travel mode" with its two methods and
 * "End session". A method picked is asked of the app (18) and shown as waiting until its
 * answer (19) or the menu's loading time-out; "End session" only asks (20): the page stays
 * until the app ends the route (navigation_state_cb 0x5678e4).
 */
#define MENU_MS 6000 /* the menu's loading time-out (RAM 0x20003a38) */
enum { ITEM_MODE = 1, ITEM_END = 2 };
static const char *const nav_modes[] = {"Walking", "Cycling"};
static struct sys_menu_item nav_menu[] = {
	{.name = "Travel mode",
	 .options = nav_modes,
	 .option_count = ARRAY_SIZE(nav_modes),
	 .id = ITEM_MODE,
	 .checked = SYS_MENU_NONE,
	 .pending = SYS_MENU_NONE},
	{.name = "End session", .id = ITEM_END},
};
static uint8_t nav_want; /* the method picked: 0 walking, 1 cycling */

static struct {
	atomic_t ev;
	uint8_t state;   /* enum nav_state */
	uint8_t armed;   /* BIT(enum timer) */
	bool view_b;     /* the map page shows its second view, the overview */
	bool off_route;  /* ... its "recalculating" text, over both views */
	uint8_t run;     /* the mini map as RLE: a pair's count, read */
	bool run_read;
	uint8_t route_len;
	uint32_t at[T_TIMERS];
	uint32_t unpacked; /* the mini map as RLE: bytes of the picture so far */
	uint8_t *mini;     /* the mini map being received: MINI_BUF bytes of the kernel heap */
	struct map_rx map[MAP_KINDS];
	char route[ROUTE_CAP]; /* the first view's text */
} nav;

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

/* the page was handed something: its heartbeat counter starts again (0x568068, its first
 * lines). The end pages have their own time. */
static void beat(void)
{
	if (nav.state == NAV_WAIT || nav.state == NAV_MAP) {
		arm(T_BEAT, BEAT_MS);
	}
}

/* ---- text ---- */

struct nav_text {
	size_t len;
	char buf[ROUTE_CAP + 32]; /* longer than both containers: the hub cuts at a character */
};

static void add(struct nav_text *t, const void *s, size_t n)
{
	n = MIN(n, sizeof(t->buf) - t->len);
	memcpy(&t->buf[t->len], s, n);
	t->len += n;
}

static void add_str(struct nav_text *t, const char *s)
{
	add(t, s, strlen(s));
}

/* a text field after `sep` (when something is before it) */
static void add_field(struct nav_text *t, const uint8_t *m, uint32_t len, uint32_t num,
		      const char *sep)
{
	struct pb_field f;

	if (!pb_find(m, len, num, &f) || f.wire != PB_WIRE_BYTES || f.len == 0) {
		return;
	}
	if (t->len) {
		add_str(t, sep);
	}
	add(t, f.data, MIN(f.len, FIELD_MAX));
}

static const char *turn_word(unsigned int n)
{
	const char *s = turn_words;

	while (n--) {
		s += strlen(s) + 1;
	}
	return s;
}

/* ---- page ---- */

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
	case HUB_EVT_DOUBLE_CLICK:
		/* the G2's close question (0x4eee94; ui/hub/hub_question.h): YES is leave() */
		hub_question_open(SID_NAVIGATION);
		ev = EV_INPUT;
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

/* the travel mode's entry: the method in force and the one asked for */
static void nav_menu_mode(uint8_t checked, uint8_t pending)
{
	nav_menu[0].checked = checked;
	nav_menu[0].pending = pending;
	sys_menu_update(SID_NAVIGATION);
}

/* the page with `text` at the top and nothing else */
static int open_page(const char *text, size_t len)
{
	struct hub_container_def c[ARRAY_SIZE(nav_containers)];

	memcpy(c, nav_containers, sizeof(c));
	c[0].text = (struct hub_str){text, len};
	if (hub_owner() == SID_NAVIGATION) {
		return hub_rebuild(SID_NAVIGATION, c, ARRAY_SIZE(c));
	}
	/* the glasses' menu over the route ("Close" comes as the close question's YES) */
	nav_menu[0].checked = SYS_MENU_NONE;
	nav_menu[0].pending = SYS_MENU_NONE;
	sys_menu_set_app_items(SID_NAVIGATION, nav_menu, ARRAY_SIZE(nav_menu), 0, nav_menu_pick);
	return hub_open_containers(SID_NAVIGATION, c, ARRAY_SIZE(c), 0, nav_event);
}

static void map_clear(void)
{
	k_free(nav.mini);
	nav.mini = NULL;
	memset(nav.map, 0, sizeof(nav.map));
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

/*
 * The page has gone, or goes now (the G2's display exit): the app is told, whoever ended the
 * route (navigation_ui_exit_page_handler 0x56afd8 -> OS_NOTIFY_EXIT 0x5a4760). This is also
 * what the close question's YES leads to.
 */
static void leave(void)
{
	hub_close(SID_NAVIGATION);
	map_clear();
	nav.state = NAV_NONE;
	nav.armed = 0;
	push(NAV_NOTIFY_EXIT, F_EXT, 0);
}

/* an end page: the message for END_MS, then the page closes */
static void end_page(const char *text, size_t len)
{
	if (open_page(text, len) != 0) {
		leave();
		return;
	}
	nav.state = NAV_END;
	nav.armed = 0;
	arm(T_END, END_MS);
}

/* the map page's top text: the first view's turn, the second view's cover (the overview
 * picture never comes here), or the rerouting text over both */
static void show_route(void)
{
	const char *s = nav.route;
	size_t n = nav.route_len;

	if (nav.off_route) {
		s = get_string(STR_RECALCULATING);
		n = strlen(s);
	} else if (nav.view_b) {
		s = TXT_LOADING;
		n = strlen(s);
	}
	hub_set_text(SID_NAVIGATION, C_ROUTE, s, n);
}

/* basic_info: the manoeuvre, its distance and the road; the trip below */
static void show_basic_info(const uint8_t *m, uint32_t len)
{
	uint32_t code = pb_get_varint(m, len, B_DIRECTION, 0);
	uint8_t turn = code >= 1 && code <= ARRAY_SIZE(turns) ? turns[code - 1] : 0;
	const char *word = turn_word(turn & 0x0f);
	struct nav_text t;

	t.len = 0;
	if (turn) {
		const uint8_t arrow[] = {0xe2, 0x86, 0x90 + (turn >> 4)};

		add(&t, arrow, sizeof(arrow));
	}
	add_field(&t, m, len, B_DISTANCE, " ");
	if (*word) {
		if (t.len) {
			add_str(&t, SEP);
		}
		add_str(&t, word);
	}
	add_field(&t, m, len, B_ROAD, "\n");
	nav.route_len = MIN(t.len, sizeof(nav.route));
	memcpy(nav.route, t.buf, nav.route_len);
	show_route();

	t.len = 0;
	for (uint32_t num = B_TIME; num <= B_SPEED; num++) {
		add_field(&t, m, len, num, SEP);
	}
	hub_set_text(SID_NAVIGATION, C_TRIP, t.buf, t.len);
}

/* ---- the mini map ---- */

/*
 * The picture is in: a BMP of 4 bits a pixel with its palette at offset 54, bottom-up unless
 * its height is negative; a palette entry's grey is (220 R + 36 G) >> 8 (0x56320c). Whatever
 * size it claims it is read as MINI_SRC pixels square, and its middle is shown
 * (0x56d434; a G2 turns it by its compass first).
 */
static void mini_show(const uint8_t *bmp, uint32_t n)
{
	uint8_t grey[16] = {0};
	uint8_t row[MINI_W / 2];
	uint32_t colors, base, at;
	bool up;
	uint8_t px;

	if (n < 54 || bmp[0] != 'B' || bmp[1] != 'M' || sys_get_le16(&bmp[28]) != 4 ||
	    hub_image_begin(SID_NAVIGATION, C_MAP, MINI_W, MINI_H) != 0) {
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
	for (uint32_t y = 0; y < MINI_H; y++) {
		base = MINI_CROP + MINI_SKIP + y;
		base = sys_get_le32(&bmp[10]) + (up ? MINI_SRC - 1 - base : base) * MINI_STRIDE;
		for (uint32_t x = 0; x < MINI_W; x++) {
			at = base + (MINI_CROP + x) / 2;
			px = at < n ? bmp[at] : 0;
			px = grey[(MINI_CROP + x) & 1 ? px & 0x0f : px >> 4];
			row[x / 2] = x & 1 ? row[x / 2] | px : px << 4;
		}
		hub_image_data(SID_NAVIGATION, C_MAP, y * sizeof(row), row, sizeof(row));
	}
	hub_image_end(SID_NAVIGATION, C_MAP);
}

/* a fragment's data into the mini map's buffer, by the transfer's compressMode
 * (store_mini_map_data 0x567428 unpacks the whole; here RLE is unpacked as it comes) */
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

/* the transfer is complete: the picture is drawn on the map page and not kept */
static void mini_done(const struct map_rx *rx)
{
	uint32_t total = rx->key[M_TOTAL];
	uint32_t n = rx->received;

	if (nav.mini != NULL && nav.state == NAV_MAP) {
		if (rx->key[M_MODE] == MAP_LZ4) {
			n = lz4_unpack(nav.mini, nav.mini + MINI_BUF - total, total);
		} else if (rx->key[M_MODE] == MAP_RLE) {
			n = nav.unpacked;
		}
		mini_show(nav.mini, n);
	}
	k_free(nav.mini);
	nav.mini = NULL;
}

/* ---- map fragments ---- */

/*
 * A fragment of a map (0x5a59a8, commands 8 and 9), acknowledged with its session, size,
 * mode, index and packet size and the errorCode, whether or not navigation is up. With no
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
	if (rx->received == 0 && rx->index == 0 && v[M_INDEX] != 0) {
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
		/* a complete map is handed to the page (if navigation is up) */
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

/* ---- dispatch ---- */

/* LocationList_msg: 1..20 places, as many names and as many icons, which may come packed
 * (0x5a59a8 "location list count invalid") */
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

/*
 * START (0x5a59a8 -> RequestDisplayStartUp(8)): dropped with navigation up already
 * (_SyncScheduleManagerThreadHandler 0x4678a4 "received same app id") and by the launch check
 * (SVC_Settings_AppLaunchCheck 0x46f402: silent mode, an update); else the page that waits
 * for the route comes up, over whatever is displayed, and answers
 * (navigation_ui_startup_page_create 0x563888).
 */
static void start(struct link_msg *msg, uint32_t magic)
{
	if (nav.state != NAV_NONE || get_dashboard_state()->display_mode == DISPLAY_SILENT ||
	    link_updating() || open_page(TXT_START, strlen(TXT_START)) != 0) {
		return;
	}
	atomic_clear(&nav.ev);
	map_clear();
	nav.state = NAV_WAIT;
	nav.view_b = false;
	nav.off_route = false;
	nav.route_len = 0;
	beat();
	reply_result(msg, NAV_START, magic, F_EXT, 1, 0);
}

/* ERROR_INFO on the waiting page: the failure's page by errorIndex */
static void start_failed(uint32_t index)
{
	struct nav_text t = {0};

	if (index == 4) {
		add_str(&t, TXT_UNLOCK);
	} else {
		add_str(&t, TXT_FAILED);
		add_str(&t, fail_reason[index == 2 ? 0 : index == 3 ? 1 : index == 5 ? 2 : 3]);
	}
	end_page(t.buf, t.len);
}

static void handle_navigation(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	uint32_t field = F_EXT;
	const uint8_t *sub;
	uint32_t len = 0;
	const char *s;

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
	default:
		break;
	}
	/* the rest is the page's (0x568068): without it nothing is done and nothing answered */
	if (nav.state == NAV_NONE) {
		return;
	}
	switch (cmd) {
	case NAV_ERROR_INFO:
		if (nav.state != NAV_WAIT) {
			break;
		}
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		start_failed(pb_get_varint(sub, len, 3, 0) & 0xff);
		return;
	case NAV_BASIC_INFO:
		/* answered {5: {}}: the first builds the map page, a later one updates it and
		 * takes the rerouting text off */
		if (nav.state == NAV_END) {
			break;
		}
		field = F_BASIC;
		nav.state = NAV_MAP;
		nav.off_route = false;
		sub = pb_get_bytes(msg->payload, msg->len, F_BASIC, &len);
		show_basic_info(sub, len);
		break;
	case NAV_RECALCULATING:
		/* the rerouting text alone: the trip, the map and what was received of the maps
		 * go */
		if (nav.state != NAV_MAP) {
			beat();
			return;
		}
		nav.off_route = true;
		s = get_string(STR_RECALCULATING);
		open_page(s, strlen(s));
		map_clear();
		break;
	case NAV_COMPLETE:
		if (nav.state != NAV_MAP) {
			beat();
			return;
		}
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		end_page(TXT_COMPLETE, strlen(TXT_COMPLETE));
		return;
	case NAV_EXIT:
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		leave();
		return;
	case NAV_SWITCH_RSP:
		/* the answer to a travel mode picked in the glasses' menu: acknowledged;
		 * status 0: the method asked for is in force, else the switch is undone
		 * (0x5a4f78) */
		sub = pb_get_bytes(msg->payload, msg->len, F_SWITCH_RSP, &len);
		if (sub == NULL) {
			return;
		}
		if (nav_menu[0].pending != SYS_MENU_NONE) {
			nav_menu_mode(pb_get_varint(sub, len, 1, 0) == 0 ? nav_menu[0].pending
									 : nav_menu[0].checked,
				      SYS_MENU_NONE);
			nav.armed &= ~BIT(T_MENU);
		}
		break;
	case NAV_HEARTBEAT:
		break;
	default:
		/* a correct location list or "no places" with no list page waiting, a command
		 * of the glasses' own, an unknown one: no answer */
		if (cmd == NAV_LOCATION_LIST || cmd == 3) {
			beat();
		}
		return;
	}
	beat();
	if (cmd == NAV_ERROR_INFO || (cmd == NAV_BASIC_INFO && field != F_BASIC)) {
		return; /* not taken on this page */
	}
	reply_result(msg, cmd, magic, field, field == F_BASIC ? B_ERROR : 1, 0);
}

/*
 * The page's events and the time-outs. A page that went without us (another app's page, the
 * system) and one that silent mode hides (SilentMode_SetStatusFromApp 0x46e724 stops the
 * display) has left. A tap on the map page switches the view and tells the app (0x5a5584);
 * every input handed to the page restarts its heartbeat counter. Without a message for BEAT_MS
 * the route gives way to the notice of the lost connection (0x5652e4).
 */
static void navigation_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&nav.ev);
	uint32_t now = k_uptime_get_32();
	uint32_t next = UINT32_MAX;
	uint8_t was = nav.armed;

	if (nav.state == NAV_NONE) {
		return;
	}
	nav.armed = 0;
	for (int t = 0; t < T_TIMERS; t++) {
		if ((was & BIT(t)) && (int32_t)(now - nav.at[t]) < 0) {
			nav.armed |= BIT(t);
		}
	}
	was &= ~nav.armed; /* the ones that are due */
	if ((ev & (EV_GONE | EV_QUIT)) || (was & BIT(T_END)) ||
	    ((ev & EV_COVERED) && get_dashboard_state()->display_mode == DISPLAY_SILENT)) {
		leave();
		return;
	}
	if (ev & (EV_CLICK | EV_INPUT)) {
		beat();
		was &= ~BIT(T_BEAT);
	}
	if (ev & EV_M_END) {
		push(NAV_END_REQ, F_EXT, 0);
	}
	if ((ev & EV_M_MODE) && nav_menu[0].pending == SYS_MENU_NONE) {
		nav_menu_mode(nav_menu[0].checked, nav_want);
		push(NAV_SWITCH_REQ, F_SWITCH, nav_want + 1);
		arm(T_MENU, MENU_MS);
	}
	if (was & BIT(T_MENU)) {
		/* "navigation: menu loading timeout": the method stays as it was */
		nav_menu_mode(nav_menu[0].checked, SYS_MENU_NONE);
	}
	if ((ev & EV_CLICK) && nav.state == NAV_MAP) {
		nav.view_b = !nav.view_b;
		show_route();
		push(NAV_VIEW_CHANGED, F_VIEW, nav.view_b ? 2 : 1);
	}
	if ((was & BIT(T_BEAT)) && nav.state != NAV_END) {
		end_page(TXT_TIMEOUT, strlen(TXT_TIMEOUT));
	}
	for (int t = 0; t < T_TIMERS; t++) {
		if (nav.armed & BIT(t)) {
			next = MIN(next, (uint32_t)MAX((int32_t)(nav.at[t] - now), 1));
		}
	}
	if (next != UINT32_MAX) {
		k_timer_start(&nav_timer, K_MSEC(next), K_NO_WAIT);
	}
}

G2_SERVICE_DEFINE(navigation, .sid = SID_NAVIGATION, .handle = handle_navigation,
		  .tick = navigation_tick);
