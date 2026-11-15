/*
 * Phone protocol: navigation (0x08), the phone's turn-by-turn route on a hub page
 * (ui/hub/hub.h).
 *
 * Every message is a navigation_main_msg_ctx {1 cmd (Navigation_Cmd_list), 2 magicRandom, one
 * sub-message}: 3 extend_info {1 errorCode, 2 errorMessage, 3 errorIndex} for the simple
 * commands, 5 basic_info, 6 mini_map_msg, 7 max_map_msg. The app opens the route (START), sends
 * a basic info on every progress update, keeps the route alive with a heartbeat every 5 s,
 * reroutes (RECALCULATING), ends it (NAVIGATION_COMPLETE, EXIT) or reports that it cannot
 * route (ERROR_INFO). Each request is answered with its command, its magic and the
 * sub-message's errorCode (0 left out); the glasses send OS_NOTIFY_EXIT whenever the page goes
 * away. Field numbers: the G2 app's navigation protos (tests/reg/ref_g2/navigation_*.ref,
 * g2-python apps/navigation.py); what they leave open follows the G2 firmware
 * (navigation_data_handler.c, navigation_ui_reflash_page_handler.c).
 *
 * The page shows the manoeuvre (an arrow of the font and words), the distance to it and the
 * road at the top, the time, distance, arrival and speed to go at the bottom. The map
 * pictures are acknowledged fragment by fragment and not kept: their pixel format is not
 * established.
 *
 * Runs on the master (the hub's pages are the master's). The page's events arrive on the
 * system work queue and are handled on the BLE work thread (navigation_tick()), so that the
 * service's state and its pushes have one thread.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "comm/g2/service.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"

enum nav_cmd {
	NAV_HEARTBEAT = 0,      /* APP_SEND_HEARTBEAT_CMD */
	NAV_START = 5,          /* APP_REQUEST_START_UP */
	NAV_ERROR_INFO = 6,     /* APP_SEND_ERROR_INFO_MSG */
	NAV_BASIC_INFO = 7,     /* APP_SEND_BASIC_INFO */
	NAV_MINI_MAP = 8,       /* APP_SNED_MINI_MAP_FILE */
	NAV_MAX_MAP = 9,        /* APP_SEND_MAX_MAP_FILE */
	NAV_RECALCULATING = 10, /* APP_REQUEST_RECALCULATING_LOCATION_START */
	NAV_COMPLETE = 11,      /* APP_REQUEST_NAVIGATION_COMPLETE */
	NAV_EXIT = 12,          /* APP_REQUEST_EXIT */
	NAV_NOTIFY_EXIT = 13,   /* OS_NOTIFY_EXIT */
};

/* envelope fields of the sub-messages */
#define F_EXT   3 /* extend_info_msg */
#define F_BASIC 5 /* basic_info_msg */

/* basic_info_msg {1 directionSignIndex, 2 distance, 3 roadName, 4 spendTime, 5 remainDistance,
 * 6 etaTime, 7 speed, 8 navigateWorkMethod, 9 errorCode, 10 basicInfoIndex} */
#define B_DIRECTION 1
#define B_DISTANCE  2
#define B_ROAD      3
#define B_TIME      4
#define B_SPEED     7
#define B_ERROR     9

/*
 * The G2 closes the route when no message came for 20 s (its heartbeat counter of 20 steps
 * of 61 display ticks, reloaded by every message) and leaves its end pages (arrival, error,
 * lost connection) after 240 ticks.
 */
#define ROUTE_TIMEOUT_S 20
#define END_S           4

#define FIELD_MAX 64 /* bytes of a text field kept (the app sends at most 60) */

/* gui_strings ids */
#define STR_ROUTE_GENERATING 71 /* "Your route is being generated..." */
#define STR_RECALCULATING    72 /* "You have gone off route.\nRecalculating..." */
#define STR_SERVICE_LOST     73 /* "Navigate Service Lost" */

/* ---- the page ---- */

enum nav_container {
	C_ROUTE = 1, /* manoeuvre, distance and road; the messages */
	C_TRIP = 2,  /* time, distance, arrival and speed to go */
};

#define ROUTE_CAP 160 /* arrow, distance, manoeuvre and road at FIELD_MAX each */
#define TRIP_CAP  128 /* two lines */

/* three lines and two below them, at the top of the canvas */
static const struct hub_container_def nav_containers[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_ROUTE,
	 .flags = HUB_CF_CENTER,
	 .x = 0,
	 .y = 0,
	 .w = HUB_CANVAS_W,
	 .h = 3 * HUB_LINE_H,
	 .cap = ROUTE_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_TRIP,
	 .flags = HUB_CF_CENTER,
	 .x = 0,
	 .y = 3 * HUB_LINE_H,
	 .w = HUB_CANVAS_W,
	 .h = 2 * HUB_LINE_H,
	 .cap = TRIP_CAP},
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

struct map_fields {
	uint8_t field;        /* envelope field */
	uint8_t num[M_SLOTS]; /* field number of each slot */
	uint16_t max;         /* bytes of a whole map the G2 keeps */
};

static const struct map_fields maps[] = {
	/* mini_map_msg {1 mapSize, 2 compressMode, 3 mapRawData, 4 errorCode, 5 rotationAngle,
	 * 6 miniMapBorderEn, 7 mapSessionId, 8 mapFragmentIndex, 9 mapFragmentPacketSize} */
	{6, {7, 1, 2, 8, 9, 4, 3}, 18000},
	/* max_map_msg {1 mapSessionId, 2 mapTotalSize, 3 compressMode, 4 mapFragmentIndex,
	 * 5 mapFragmentPacketSize, 6 mapRawData, 7 errorCode} */
	{7, {1, 2, 3, 4, 5, 7, 6}, 60000},
};

/* a transfer being received: counted, not kept */
struct map_rx {
	uint32_t key[3]; /* its session, size and mode (M_SESSION..M_MODE) */
	uint32_t index;
	uint32_t received;
	bool open;
};

/* ---- state ---- */

/* page events for the BLE work thread */
#define EV_USER_EXIT BIT(0) /* double tap: the user leaves navigation */
#define EV_CLOSED    BIT(1) /* closed by someone else (another page, the system) */
#define EV_TIMEOUT   BIT(2) /* the page's time-out */

/* the page this service opened last */
enum nav_page_kind {
	PAGE_NONE,  /* none, or closed by this service */
	PAGE_ROUTE, /* the route */
	PAGE_END,   /* an end page: arrival, error, lost connection */
};

static struct {
	atomic_t events;
	uint8_t page; /* enum nav_page_kind */
	struct map_rx map[ARRAY_SIZE(maps)];
} nav;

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

/* a text field of a message, at most FIELD_MAX bytes cut at a character; its length or 0 */
static size_t text_field(const uint8_t *m, uint32_t len, uint32_t num, const char **s)
{
	struct pb_field f;
	size_t n;

	if (!pb_find(m, len, num, &f) || f.wire != PB_WIRE_BYTES) {
		return 0;
	}
	n = f.len;
	if (n > FIELD_MAX) {
		n = FIELD_MAX;
		while (n > 0 && (f.data[n] & 0xc0) == 0x80) {
			n--;
		}
	}
	*s = (const char *)f.data;
	return n;
}

/* a text field after `sep` (when something is before it) */
static void add_field(struct nav_text *t, const uint8_t *m, uint32_t len, uint32_t num,
		      const char *sep)
{
	const char *s;
	size_t n = text_field(m, len, num, &s);

	if (n == 0) {
		return;
	}
	if (t->len) {
		add(t, sep, strlen(sep));
	}
	add(t, s, n);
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
	atomic_val_t ev = 0;

	if (e->type == HUB_EVT_DOUBLE_CLICK) {
		ev = EV_USER_EXIT;
	} else if (e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT) {
		ev = e->reason == HUB_EXIT_TIMEOUT ? EV_TIMEOUT : EV_CLOSED;
	}
	if (ev) {
		atomic_or(&nav.events, ev);
		link_kick();
	}
}

/* the page with `text` at the top, closing after timeout_s without a change or keepalive */
static int open_page(const char *text, size_t len, uint8_t timeout_s)
{
	struct hub_container_def c[ARRAY_SIZE(nav_containers)];

	memcpy(c, nav_containers, sizeof(c));
	c[0].text = (struct hub_str){text, len};
	return hub_open_containers(SID_NAVIGATION, c, ARRAY_SIZE(c), HUB_PF_TIMEOUT(timeout_s),
				   nav_event);
}

/* an end page: the message for END_S, then the page closes and the app is told */
static int end_page(const char *text, size_t len)
{
	int err = open_page(text, len, END_S);

	if (err == 0) {
		nav.page = PAGE_END;
	}
	return err;
}

static bool running(void)
{
	return hub_owner() == SID_NAVIGATION && nav.page == PAGE_ROUTE;
}

/* OS_NOTIFY_EXIT {3: {}}: navigation left the glasses */
static void push_exit(void)
{
	struct pb_writer w;

	reply_begin(&w, NAV_NOTIFY_EXIT, link_next_seq());
	pb_put_bytes(&w, F_EXT, NULL, 0);
	link_notify(SID_NAVIGATION, w.buf, w.len);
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
			add(&t, SEP, strlen(SEP));
		}
		add(&t, word, strlen(word));
	}
	add_field(&t, m, len, B_ROAD, "\n");
	hub_set_text(SID_NAVIGATION, C_ROUTE, t.buf, t.len);

	t.len = 0;
	for (uint32_t num = B_TIME; num <= B_SPEED; num++) {
		add_field(&t, m, len, num, SEP);
	}
	hub_set_text(SID_NAVIGATION, C_TRIP, t.buf, t.len);
}

/* ---- map fragments ---- */

/*
 * Fragment 0 opens a transfer (replacing an unfinished one); every next one must carry the
 * same session, size and mode and the next index, and the whole may not exceed its size or
 * the G2's limit. A refused fragment drops the transfer. Returns the errorCode.
 */
static uint32_t map_fragment(struct map_rx *rx, uint16_t max, const uint32_t *v)
{
	if (v[M_INDEX] == 0) {
		memcpy(rx->key, v, sizeof(rx->key));
		rx->received = 0;
		rx->open = v[M_TOTAL] <= max;
	} else if (memcmp(rx->key, v, sizeof(rx->key)) != 0 || v[M_INDEX] != rx->index + 1) {
		rx->open = false;
	}
	if (!rx->open || rx->received + v[M_DATA] > v[M_TOTAL]) {
		rx->open = false;
		return RESULT_FAIL;
	}
	rx->index = v[M_INDEX];
	rx->received += v[M_DATA];
	/* complete: nothing is shown, the picture's format is not established */
	rx->open = rx->received < v[M_TOTAL];
	return 0;
}

/* acknowledged with the request's session, size, mode, index and packet size, and the
 * errorCode */
static void handle_map(struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	const struct map_fields *k = &maps[cmd - NAV_MINI_MAP];
	uint32_t v[M_SLOTS] = {0};
	struct pb_writer w;
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *m;
	uint32_t len;
	size_t mark;

	m = pb_get_bytes(msg->payload, msg->len, k->field, &len);
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		for (int i = 0; i < M_SLOTS; i++) {
			if (f.num == k->num[i] && (f.wire == PB_WIRE_BYTES) == (i == M_DATA)) {
				v[i] = i == M_DATA ? f.len : f.varint;
			}
		}
	}
	v[M_ERROR] = map_fragment(&nav.map[cmd - NAV_MINI_MAP], k->max, v);
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, k->field);
	for (int i = 0; i < M_DATA; i++) {
		if (v[i]) {
			pb_put_varint(&w, k->num[i], v[i]);
		}
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/* ---- dispatch ---- */

/*
 * Without a running route (no page, or an end page) the route's commands fail; a heartbeat
 * is answered while the page is up. Every message of the app keeps the route alive.
 */
static void handle_navigation(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	bool route = running();
	uint32_t err = route ? 0 : RESULT_FAIL;
	const uint8_t *sub;
	uint32_t sub_len;
	const char *s;
	size_t n;

	if (route) {
		hub_keepalive(SID_NAVIGATION);
	}
	switch (cmd) {
	case NAV_HEARTBEAT:
		err = hub_owner() == SID_NAVIGATION ? 0 : RESULT_FAIL;
		break;
	case NAV_START:
		s = get_string(STR_ROUTE_GENERATING);
		err = RESULT_FAIL;
		if (open_page(s, strlen(s), ROUTE_TIMEOUT_S) == 0) {
			err = 0;
			nav.page = PAGE_ROUTE;
			memset(nav.map, 0, sizeof(nav.map));
		}
		break;
	case NAV_ERROR_INFO:
		/* extend_info.errorMessage, written by the app */
		if (route) {
			sub = pb_get_bytes(msg->payload, msg->len, F_EXT, &sub_len);
			n = text_field(sub, sub_len, 2, &s);
			if (n == 0) {
				s = "No route";
				n = strlen(s);
			}
			err = end_page(s, n) == 0 ? 0 : RESULT_FAIL;
		}
		break;
	case NAV_BASIC_INFO:
		/* answered {5: {9 errorCode}} */
		if (route) {
			sub = pb_get_bytes(msg->payload, msg->len, F_BASIC, &sub_len);
			show_basic_info(sub, sub_len);
		}
		reply_result(msg, cmd, magic, F_BASIC, B_ERROR, err);
		return;
	case NAV_MINI_MAP:
	case NAV_MAX_MAP:
		handle_map(msg, cmd, magic);
		return;
	case NAV_RECALCULATING:
		/* the new route's first basic info replaces the message */
		if (route) {
			s = get_string(STR_RECALCULATING);
			hub_set_text(SID_NAVIGATION, C_ROUTE, s, strlen(s));
			hub_set_text(SID_NAVIGATION, C_TRIP, "", 0);
			memset(nav.map, 0, sizeof(nav.map));
		}
		break;
	case NAV_COMPLETE:
		if (route) {
			s = "You have arrived";
			err = end_page(s, strlen(s)) == 0 ? 0 : RESULT_FAIL;
		}
		break;
	case NAV_EXIT:
		reply_result(msg, cmd, magic, F_EXT, 1, 0);
		nav.page = PAGE_NONE;
		/* the G2 tells the app of every exit of its page, this one too */
		if (hub_close(SID_NAVIGATION) == 0) {
			push_exit();
		}
		return;
	default:
		link_ack(msg, FRAME_STATUS_OK);
		return;
	}
	reply_result(msg, cmd, magic, F_EXT, 1, err);
}

/*
 * The page's events: the user's exit closes the page; a route that timed out shows the lost
 * connection for END_S; a page that went away is reported to the app. The exit of a page
 * that this service closed itself (EXIT) or replaced since (START) is not reported again.
 */
static void navigation_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&nav.events);
	const char *s;

	if ((ev & EV_USER_EXIT) && hub_close(SID_NAVIGATION) == 0) {
		ev |= EV_CLOSED;
	}
	if (!(ev & (EV_CLOSED | EV_TIMEOUT)) || hub_owner() == SID_NAVIGATION ||
	    nav.page == PAGE_NONE) {
		return;
	}
	if (nav.page == PAGE_ROUTE && !(ev & EV_CLOSED)) {
		s = get_string(STR_SERVICE_LOST);
		if (end_page(s, strlen(s)) == 0) {
			return;
		}
	}
	nav.page = PAGE_NONE;
	push_exit();
}

G2_SERVICE_DEFINE(navigation, .sid = SID_NAVIGATION, .handle = handle_navigation,
		  .tick = navigation_tick);
