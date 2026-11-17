/*
 * Phone protocol: EvenHub (0xE0), pages that apps of the phone put on the glasses, shown by
 * the hub (ui/hub/hub.h).
 *
 * Every message is {1 cmd, 2 magic, <field>: sub-message}. The app creates a page of text,
 * list and image containers (cmd 0) and replaces them (7), changes a text (5), sends a
 * picture in fragments (3), closes the page (9), keeps it alive with heartbeats (12) and
 * switches the microphone (15) and the motion reports (19) on and off; the glasses send the
 * page's input and system events (cmd 2, field 13) and the motion reports.
 *
 * What the glasses do with each is the G2's, read from its firmware 2.3.0.24 (the functions
 * are named where they are followed: evenhub_data_parser 0x4f01a4, the page's handlers
 * evenhub_ui_reflash_event_handler 0x4a453c, evenhub_ui_event_handler 0x4f8638 and
 * evenhub_page_event_handler 0x4f7d5e; ai_helpers/fw2/g2fw/notes/app_services.md, 1). Field
 * numbers: the G2 app's evenhub_main_msg_ctx (tests/reg/ref_g2/evenhub_*.ref). The page's menu
 * (MenuObject) joins the glasses' feature menu over the page, as in firmware 2.3.2.14's
 * evenhub_menu.c (below).
 *
 * Runs on the master (the hub's pages are the master's); the hub's events arrive on the
 * system work queue and are handled on the BLE work thread (evenhub_tick()).
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include "main.h"
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"

enum eh_cmd {
	EH_CREATE = 0,
	EH_CREATE_REPLY = 1,
	EH_EVENT = 2,
	EH_IMAGE = 3,
	EH_IMAGE_REPLY = 4,
	EH_TEXT = 5,
	EH_TEXT_REPLY = 6,
	EH_REBUILD = 7,
	EH_REBUILD_REPLY = 8,
	EH_SHUTDOWN = 9,
	EH_SHUTDOWN_REPLY = 10,
	EH_HEARTBEAT = 12,
	EH_AUDIO = 15,
	EH_AUDIO_REPLY = 16,
	EH_IMU = 19,
	EH_IMU_REPLY = 20,
	EH_MENU_CLICK = 21,       /* OS_NOTIFY_MENU_ITEM_CLICK_PACKET */
	EH_MENU_SWITCH = 22,      /* OS_NOTIFY_MENU_SUBITEM_SWITCH_PACKET */
	EH_MENU_SWITCH_REPLY = 23, /* APP_RESPONSE_MENU_SUBITEM_SWITCH_PACKET */
};

/* envelope field of each command's sub-message */
enum eh_field {
	F_CREATE = 3,
	F_CREATE_REPLY = 4,
	F_IMAGE = 5,
	F_IMAGE_REPLY = 6,
	F_REBUILD = 7,
	F_REBUILD_REPLY = 8,
	F_TEXT = 9,
	F_TEXT_REPLY = 10,
	F_SHUTDOWN = 11,
	F_SHUTDOWN_REPLY = 12,
	F_EVENT = 13,
	F_HEARTBEAT = 14,
	F_HEARTBEAT_REPLY = 15,
	F_AUDIO = 18,
	F_AUDIO_REPLY = 19,
	F_IMU = 22,
	F_IMU_REPLY = 23,
	F_MENU_CLICK = 24,        /* MenuItemClickEvent {1 ItemID} */
	F_MENU_SWITCH = 25,       /* MenuSubItemSwitchRequest {1 ParentItemID, 2 SubItemID, 3 SubItemIndex} */
	F_MENU_SWITCH_REPLY = 26, /* MenuSubItemSwitchResponse {1 ParentItemID, 2 SubItemID, 3 Status} */
};

/* results (the app's names) */
enum eh_result {
	CREATE_INVALID = 1,   /* APP_REQUEST_CREATE_INVAILD_CONTAINER */
	CREATE_OVERSIZE = 2,  /* APP_REQUEST_CREATE_OVERSIZE_RESPONSE_CONTAINER */
	CREATE_NO_MEMORY = 3, /* APP_REQUEST_CREATE_OUTOFMEMORY_CONTAINER */
	IMAGE_OK = 4,
	IMAGE_FAILED = 5,
	REBUILD_OK = 6,
	REBUILD_FAILED = 7,
	TEXT_OK = 8,
	TEXT_FAILED = 9,
	SHUTDOWN_OK = 10,
	SHUTDOWN_FAILED = 11,
	HEARTBEAT_OK = 12,
};

/* SendDeviceEvent: 1 List_ItemEvent, 2 Text_ItemEvent, 3 Sys_ItemEvent */
#define EV_LIST       1
#define EV_TEXT       2
#define EV_SYS        3
/* Sys_ItemEvent.EventType (OsEventTypeList) where it is not the hub's event */
#define EVT_COVERED   4 /* FOREGROUND_ENTER_EVENT: something came up over the page */
#define EVT_UNCOVERED 5 /* FOREGROUND_EXIT_EVENT: it has gone */
#define EVT_IMU       8 /* IMU_DATA_REPORT */

/*
 * What the G2's decoder holds (its nanopb descriptor at 0x7ad910): a message with more is not
 * decoded and not answered. A page may have 12 containers of the 4 + 8 + 4.
 */
#define MAX_LISTS    4
#define MAX_TEXTS    8
#define MAX_IMAGES   4
#define MAX_TOTAL    12
#define CNAME_MAX    15   /* bytes of a container name */
#define TEXT_MAX     999  /* of a text at the create */
#define UPGRADE_MAX  1999 /* of a text upgrade */
#define FRAGMENT_MAX 4096 /* of an image fragment's data */
#define MENU_ITEMS   10
#define MENU_SUBS    5
#define MENU_NAME    31

/* the page without a heartbeat (while nothing covers it): the time-out page, then the exit;
 * the G2 counts 900 and 240 display ticks of 16 ms or more (0x4f8638) */
#define TIMEOUT_MS      15000
#define TIMEOUT_EXIT_MS 4000
#define TICK_MS         1000
#define IMU_MIN_MS      100 /* reportFrq: the report interval (DRV_IMUAccelConfig 0x4b914a) */
#define IMU_MAX_MS      5000

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */
#define STR_BLUETOOTH  95 /* gui_strings: "Bluetooth disconnected" */

/* a BMP file: header, a 16-colour palette at 54, the pixels (later for a longer header) */
#define BMP_HEAD     118
#define BMP_HEAD_MAX 256

/* ---- state ---- */

/* hub events waiting for the BLE work thread */
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(evenhub_evq, sizeof(struct hub_event), 8, 2);

static struct {
	uint32_t widget;  /* CreateStartUpPageContainer.widgetId of the page */
	uint32_t session; /* its sessionId */
	bool has_session;
	bool timed_out;      /* the time-out page is up */
	bool covered;        /* the hub's screen is hidden, or the close question is up */
	bool asking;         /* the close question is over the page */
	bool mic;            /* the app's microphone is on */
	uint8_t exit_reason; /* systemExitReasonCode: 1 once the app asked for the shutdown */
	int64_t alive_ms;    /* the last heartbeat; time spent covered does not count */
	int64_t covered_ms;
	struct k_timer timer; /* wakes evenhub_tick() while the page is up */
	bool imu_on;
	uint16_t imu_ms;
	int64_t imu_next_ms;
	/* ContainerID of the page's containers: the hub's id of container i is i + 1 */
	uint8_t n_ids;
	uint32_t ids[MAX_TOTAL];
	/* the page's image containers */
	uint8_t n_images;
	struct {
		uint8_t id; /* the hub's */
		uint16_t w, h;
	} images[MAX_IMAGES];
	/* the picture being received: a 4-bit palette BMP, raw, RLE or LZ4 compressed */
	struct {
		uint32_t session; /* MapSessionId, 0: none */
		uint32_t total;   /* MapTotalSize */
		uint32_t compress;
		uint32_t index; /* last fragment */
		uint32_t received;
		uint32_t fed;    /* bytes of the BMP file seen */
		uint32_t pixels; /* file offset of the pixels */
		uint8_t id;      /* container */
		bool ok;         /* header accepted, hub image begun */
		bool top_down;
		bool rle_value; /* RLE: a run's count is read, its value is next */
		uint8_t rle_n;
		uint16_t w, h;
		uint16_t src_stride, dst_stride;
		uint8_t grey[16]; /* palette index -> grey */
		uint8_t head[BMP_HEAD];
		uint8_t *lz; /* LZ4: the compressed data at the end of the buffer it unpacks into */
		uint32_t lz_size;
	} img;
} eh;

static bool page_open(void)
{
	return hub_owner() == SID_EVENHUB;
}

/* the hub's id of the first container with a ContainerID (as a G2 looks one up), 0: none */
static uint8_t hub_id(uint64_t id)
{
	for (int i = 0; i < eh.n_ids; i++) {
		if (eh.ids[i] == id) {
			return i + 1;
		}
	}
	return 0;
}

/* ---- events to the app ---- */

static void put_nonzero(struct pb_writer *w, uint32_t num, uint32_t v)
{
	if (v != 0) {
		pb_put_varint(w, num, v);
	}
}

/* {1: 2, 13: SendDeviceEvent {which: {...}}}, magic 0 as all of a G2's events (0x4ef958) */
static void event_begin(struct pb_writer *w, uint32_t which, size_t mark[2])
{
	reply_begin(w, EH_EVENT, 0);
	mark[0] = pb_sub_begin(w, F_EVENT);
	mark[1] = pb_sub_begin(w, which);
}

static void event_send(struct pb_writer *w, const size_t mark[2])
{
	pb_sub_end(w, mark[1]);
	pb_sub_end(w, mark[0]);
	link_notify(SID_EVENHUB, w->buf, w->len);
}

/*
 * Sys_ItemEvent {1 type, 2 source (touch events), 4 systemExitReasonCode, 5 widgetId,
 * 6 sessionId}: the exit events name the page (evenhub_SendSystemExitEvent_cmd 0x4ef83e).
 */
static void push_sys(uint32_t type, uint32_t source)
{
	struct pb_writer w;
	size_t mark[2];

	event_begin(&w, EV_SYS, mark);
	put_nonzero(&w, 1, type);
	put_nonzero(&w, 2, source);
	if (type == HUB_EVT_SYSTEM_EXIT) {
		put_nonzero(&w, 4, eh.exit_reason);
	}
	if (type == HUB_EVT_SYSTEM_EXIT || type == HUB_EVT_ABNORMAL_EXIT) {
		pb_put_varint(&w, 5, eh.widget);
		if (eh.has_session) {
			pb_put_varint(&w, 6, eh.session);
		}
	}
	event_send(&w, mark);
}

/*
 * A container's event: List_ItemEvent {1 id, 2 name, 4 index, 5 type: CLICK (0)} without the
 * item's name (common_list_event_callback 0x4a28a8), or Text_ItemEvent {1 id, 2 name, 3 type:
 * SCROLL_TOP / SCROLL_BOTTOM} (common_text_event_callback 0x4a2958).
 */
static void push_container(const struct hub_event *e)
{
	char name[HUB_NAME_MAX + 1] = "";
	struct pb_writer w;
	size_t mark[2];

	hub_get_name(e->owner, e->id, name, sizeof(name));
	event_begin(&w, e->kind == HUB_KIND_LIST ? EV_LIST : EV_TEXT, mark);
	put_nonzero(&w, 1, eh.ids[(uint8_t)(e->id - 1) % MAX_TOTAL]);
	if (name[0]) {
		pb_put_string(&w, 2, name);
	}
	if (e->kind == HUB_KIND_LIST) {
		put_nonzero(&w, 4, e->index);
	} else {
		pb_put_varint(&w, 3, e->type);
	}
	event_send(&w, mark);
}

/* IMU_DATA_REPORT: the accelerometer's vector in g, as a G2 reports its own (0x4ef726) */
static void push_imu(void)
{
	const int *accel = get_dashboard_state()->accel; /* 0.1 m/s2 */
	struct pb_writer w;
	size_t mark[2], imu;

	event_begin(&w, EV_SYS, mark);
	pb_put_varint(&w, 1, EVT_IMU);
	imu = pb_sub_begin(&w, 3);
	for (int i = 0; i < 3; i++) {
		pb_put_float(&w, i + 1, accel[i] / 98.0665f);
	}
	pb_sub_end(&w, imu);
	event_send(&w, mark);
}

/*
 * ---- the page's menu (firmware 2.3.2.14, evenhub_menu.c) ----
 *
 * A page created or rebuilt with a MenuObject puts its items into the glasses' feature menu
 * over the page (evenhub_menu_apply 0x4f87d4 -> menu_set_custom), after "Display off" and at
 * the items' Position; without one the menu has its fixed rows only. An item without
 * sub-items closes the menu and is reported, {1: 21, 24: {1 ItemID}} (eh_menu_l1_select_cb
 * 0x4f8178); one with sub-items opens them, the one CheckedIndex names (from 1) marked, and a
 * pick shows "loading" and asks the app, {1: 22, 25: {1 ParentItemID, 2 SubItemID,
 * 3 SubItemIndex from 1}} (eh_menu_l2_select_cb 0x4f8266). The app's answer {1: 23, 26: {1, 2,
 * 3 Status}} for that sub-item moves the mark when Status is 0, ends the loading either way
 * (evenhub_menu_handle_switch_response 0x4f8564; another one is dropped); without an answer
 * the loading ends after 6.5 s (evenhub_menu_loading_fallback_tick 0x4f84ea). One switch at a
 * time; a new menu cancels the one in flight.
 *
 * Like a G2's, the menu is rewritten in place by a rebuild (the menu over the page may show
 * the new names at once); its memory comes from the kernel heap at the page's first menu and
 * goes with the page.
 */
#define MENU_WAIT_MS 6500 /* 0x1963 ms */
#define MENU_PICKED  BIT(16)

struct eh_menu {
	struct sys_menu_item items[MENU_ITEMS];
	const char *opts[MENU_ITEMS][MENU_SUBS];
	char names[MENU_ITEMS][MENU_NAME + 1];
	char subs[MENU_ITEMS][MENU_SUBS][MENU_NAME + 1];
	uint32_t ids[MENU_ITEMS];
	uint32_t sub_ids[MENU_ITEMS][MENU_SUBS];
	uint8_t n;
};

static struct eh_menu *menu;
static uint8_t menu_wait = SYS_MENU_NONE; /* the item whose switch awaits the app's answer */
static int64_t menu_asked_ms;
/* the pick the BLE work thread is to send: MENU_PICKED | item << 8 | option + 1 */
static atomic_t menu_pick;

/* the feature menu's pick (system work queue): the item's index + 1, the option or -1 */
static void menu_picked(uint8_t id, int option)
{
	if (id != 0 && id <= MENU_ITEMS && option < MENU_SUBS) {
		atomic_set(&menu_pick, MENU_PICKED | (id - 1) << 8 | (option + 1));
		link_kick();
	}
}

/* the switch in flight is over: its loading mark goes */
static void menu_settle(void)
{
	if (menu != NULL && menu_wait != SYS_MENU_NONE) {
		menu->items[menu_wait].pending = SYS_MENU_NONE;
		sys_menu_update(SID_EVENHUB);
	}
	menu_wait = SYS_MENU_NONE;
}

/* BLE work thread: the pick of the feature menu to the app */
static void menu_send_pick(void)
{
	atomic_val_t p = atomic_clear(&menu_pick);
	uint8_t i = (uint8_t)(p >> 8);
	int option = (int)(p & 0xff) - 1;
	struct sys_menu_item *it;
	struct pb_writer w;
	size_t mark;

	if (!(p & MENU_PICKED) || menu == NULL || i >= menu->n) {
		return;
	}
	it = &menu->items[i];
	if (option < 0) {
		reply_begin(&w, EH_MENU_CLICK, 0);
		mark = pb_sub_begin(&w, F_MENU_CLICK);
		pb_put_varint(&w, 1, menu->ids[i]);
	} else {
		if (menu_wait != SYS_MENU_NONE || option >= it->option_count) {
			return; /* "begin_loading failed" */
		}
		menu_wait = i;
		menu_asked_ms = k_uptime_get();
		it->pending = (uint8_t)option;
		sys_menu_update(SID_EVENHUB);
		reply_begin(&w, EH_MENU_SWITCH, 0);
		mark = pb_sub_begin(&w, F_MENU_SWITCH);
		pb_put_varint(&w, 1, menu->ids[i]);
		pb_put_varint(&w, 2, menu->sub_ids[i][option]);
		pb_put_varint(&w, 3, option + 1);
	}
	pb_sub_end(&w, mark);
	link_notify(SID_EVENHUB, w.buf, w.len);
}

/* APP_RESPONSE_MENU_SUBITEM_SWITCH: the answer to the switch in flight */
static void handle_menu_answer(struct link_msg *msg)
{
	uint32_t len;
	const uint8_t *m = pb_get_bytes(msg->payload, msg->len, F_MENU_SWITCH_REPLY, &len);
	struct sys_menu_item *it;

	if (m == NULL || menu == NULL || menu_wait == SYS_MENU_NONE) {
		return; /* "no pending request, drop" */
	}
	it = &menu->items[menu_wait];
	if (pb_get_varint(m, len, 1, 0) != menu->ids[menu_wait] ||
	    pb_get_varint(m, len, 2, 0) != menu->sub_ids[menu_wait][it->pending]) {
		return; /* "id mismatch, stale, drop" */
	}
	if (pb_get_varint(m, len, 3, 0) == 0) {
		it->checked = it->pending;
	}
	menu_settle();
}

/* a name of the menu message (checked: at most MENU_NAME bytes) */
static void menu_name(char *out, const struct pb_field *f)
{
	size_t n = MIN(f->len, MENU_NAME);

	memcpy(out, f->data, n);
	out[n] = '\0';
}

/* one MenuItemProperty {1 ItemName, 2 ItemID, 3 Position, 4 SubItems[], 5 CheckedIndex} */
static void menu_item(uint8_t i, const uint8_t *m, uint32_t len)
{
	struct sys_menu_item *it = &menu->items[i];
	struct pb_reader r, rs;
	struct pb_field f, fs;
	uint32_t checked = 0;
	uint8_t k = 0;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.wire == PB_WIRE_VARINT) {
			if (f.num == 2) {
				menu->ids[i] = f.varint;
			} else if (f.num == 3) {
				it->pos = (uint8_t)MIN(f.varint, UINT8_MAX);
			} else if (f.num == 5) {
				checked = f.varint;
			}
		} else if (f.wire == PB_WIRE_BYTES && f.num == 1) {
			menu_name(menu->names[i], &f);
		} else if (f.wire == PB_WIRE_BYTES && f.num == 4 && k < MENU_SUBS) {
			pb_reader_init(&rs, f.data, f.len);
			while (pb_next(&rs, &fs)) {
				if (fs.num == 1 && fs.wire == PB_WIRE_BYTES) {
					menu_name(menu->subs[i][k], &fs);
				} else if (fs.num == 2 && fs.wire == PB_WIRE_VARINT) {
					menu->sub_ids[i][k] = fs.varint;
				}
			}
			menu->opts[i][k] = menu->subs[i][k];
			k++;
		}
	}
	it->name = menu->names[i];
	it->id = i + 1;
	it->options = k ? menu->opts[i] : NULL;
	it->option_count = k;
	/* CheckedIndex counts from 1; 0, or one past the sub-items, marks none */
	it->checked = checked != 0 && checked <= k ? (uint8_t)(checked - 1) : SYS_MENU_NONE;
	it->pending = SYS_MENU_NONE;
}

/* The page's menu after a create or rebuild (checked by check_menu()): its items in the
 * feature menu, or the fixed rows alone without one. BLE work thread. */
static void menu_apply(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t item_len;
	bool items = m != NULL && pb_get_bytes(m, len, 1, &item_len) != NULL;
	uint8_t n = 0;

	/* "menu apply: cancel in-flight switch pairing" */
	menu_settle();
	atomic_clear(&menu_pick);
	if (items && menu == NULL) {
		menu = k_malloc(sizeof(*menu));
	}
	if (!items || menu == NULL) {
		/* "no custom menu carried, register default (fixed items only)" */
		sys_menu_set_app_items(SID_EVENHUB, NULL, 0, 0, NULL);
		return;
	}
	memset(menu, 0, sizeof(*menu));
	pb_reader_init(&r, m, len);
	while (n < MENU_ITEMS && pb_next(&r, &f)) {
		if (f.num == 1 && f.wire == PB_WIRE_BYTES) {
			menu_item(n++, f.data, f.len);
		}
	}
	menu->n = n;
	sys_menu_set_app_items(SID_EVENHUB, menu->items, n, 0, menu_picked);
}

/* the page has gone: its menu with it */
static void menu_drop(void)
{
	sys_menu_clear_app_items(SID_EVENHUB);
	menu_wait = SYS_MENU_NONE;
	atomic_clear(&menu_pick);
	k_free(menu);
	menu = NULL;
}

/* ---- the page ---- */

/* the motion reports on or off; the timer that wakes evenhub_tick() runs either way, faster
 * for the reports */
static void imu_set(bool on)
{
	k_timeout_t period = on ? K_MSEC(IMU_MIN_MS) : K_MSEC(TICK_MS);

	eh.imu_on = on;
	eh.imu_next_ms = k_uptime_get() + eh.imu_ms;
	k_timer_start(&eh.timer, period, period);
}

static void image_drop(void)
{
	k_free(eh.img.lz);
	eh.img.lz = NULL;
	eh.img.session = 0;
}

/*
 * The page has gone (DISPLAY_EXIT of 0x4f8638): the microphone and the motion reports stop
 * and the app is told, with reason 1 after its own shutdown request.
 */
static void page_gone(void)
{
	mic_release(SID_EVENHUB);
	eh.mic = false;
	eh.imu_on = false;
	k_timer_stop(&eh.timer);
	image_drop();
	menu_drop();
	push_sys(HUB_EVT_SYSTEM_EXIT, 0);
}

static void page_end(void)
{
	hub_close(SID_EVENHUB);
	page_gone();
}

static void on_event(const struct hub_event *e)
{
	k_msgq_put(&evenhub_evq, e, K_NO_WAIT);
	link_kick();
}

/* EventSourceType of a touch: TOUCH_EVENT_FROM_GLASSES_R 1, _FROM_GLASSES_L 3 */
static uint32_t touch_source(const struct hub_event *e)
{
	return e->lens == HUB_LENS_LEFT ? 3 : 1;
}

/*
 * "End this feature?", No / Yes, over the page: the G2's system close popup, which a shutdown
 * with an exitMode other than 0 starts (0x4eee94); ui/hub/hub_question.h draws it and moves
 * its focus.
 */
/*
 * The question comes up (the page is covered: FOREGROUND_ENTER, no heartbeat counted) or
 * goes (FOREGROUND_EXIT).
 */
static void ask_show(bool show)
{
	if (show == eh.asking || (show && hub_question_open(SID_EVENHUB) != 0)) {
		return;
	}
	if (!show) {
		hub_question_close(SID_EVENHUB);
	}
	eh.asking = show;
	if (eh.covered != show) {
		eh.covered = show;
		eh.alive_ms += show ? 0 : k_uptime_get() - eh.covered_ms;
		eh.covered_ms = k_uptime_get();
		push_sys(show ? EVT_COVERED : EVT_UNCOVERED, 0);
	}
}

/* one event of the hub (evenhub_page_event_handler 0x4f7d5e) */
static void hub_event(const struct hub_event *e)
{
	int64_t now = k_uptime_get();

	if (e->type == HUB_EVT_SYSTEM_EXIT) {
		/* another feature took the page's place, or the system closed it */
		if (!page_open()) {
			page_gone();
		}
		return;
	}
	if (!page_open()) {
		return;
	}
	if (eh.asking && e->type != HUB_EVT_FOREGROUND_EXIT) {
		/* the touch bar is the question's: "No" or a double tap takes it away, "Yes"
		 * ends the page as well (system_close_handle_click 0x4ee840, 0x4eece0) */
		switch (hub_question_input(SID_EVENHUB, e)) {
		case HUB_Q_YES:
			ask_show(false);
			page_end();
			break;
		case HUB_Q_NO:
			ask_show(false);
			break;
		default:
			break;
		}
		return;
	}
	switch (e->type) {
	case HUB_EVT_FOREGROUND_EXIT:
		/* the hub's screen is hidden. Silent mode stops what is displayed (the page
		 * exits); anything else covers the page: FOREGROUND_ENTER, and the heartbeat
		 * is not counted meanwhile */
		if (get_dashboard_state()->display_mode == DISPLAY_SILENT) {
			page_end();
		} else if (!eh.covered) {
			eh.covered = true;
			eh.covered_ms = now;
			push_sys(EVT_COVERED, 0);
		}
		break;
	case HUB_EVT_FOREGROUND_ENTER:
		/* nothing is sent when the page appears, FOREGROUND_EXIT when it is back */
		if (eh.covered) {
			eh.covered = false;
			eh.alive_ms += now - eh.covered_ms;
			push_sys(EVT_UNCOVERED, 0);
		}
		break;
	case HUB_EVT_CLICK:
		/* a list's click is its event, a capturing text's a system event; without a
		 * capturing container a click is not reported */
		if (e->kind == HUB_KIND_LIST) {
			push_container(e);
		} else if (e->kind == HUB_KIND_TEXT) {
			push_sys(HUB_EVT_CLICK, touch_source(e));
		}
		break;
	case HUB_EVT_SCROLL_TOP:
	case HUB_EVT_SCROLL_BOTTOM:
		push_container(e);
		break;
	case HUB_EVT_EXIT_NOTIFY:
		/* the glasses' menu, "Close": page event 0x4f, evenhub_request_exit */
		page_end();
		break;
	default: /* double click, long press and its release */
		push_sys(e->type, touch_source(e));
		break;
	}
}

static void drain_events(void)
{
	struct hub_event e;

	while (k_msgq_get(&evenhub_evq, &e, K_NO_WAIT) == 0) {
		hub_event(&e);
	}
}

/* the page that replaces the app's when its heartbeat stops
 * (evenhub_ui_create_timeout_exit_page 0x4a43e0: the text in the middle of the canvas) */
/* NOLINTBEGIN(performance-no-int-to-ptr): HUB_SID() carries a gui_strings id */
static const struct hub_container_def timeout_page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = 1,
	 .flags = HUB_CF_CENTER,
	 .y = (HUB_CANVAS_H - HUB_LINE_H) / 2,
	 .w = HUB_CANVAS_W,
	 .h = HUB_LINE_H,
	 .text = HUB_SID(STR_BLUETOOTH)},
};
/* NOLINTEND(performance-no-int-to-ptr) */

static void evenhub_tick(struct ble_context *ctx)
{
	int64_t now;

	drain_events();
	/* the slave has the page too, as the master's copy: it is none of its business */
	if (!page_open() || is_master() != 1) {
		return;
	}
	now = k_uptime_get();
	if (!eh.covered) {
		if (!eh.timed_out && now - eh.alive_ms >= TIMEOUT_MS) {
			/* from here on a heartbeat no longer saves the page */
			eh.timed_out = true;
			eh.alive_ms = now;
			eh.n_ids = 0;
			eh.n_images = 0;
			image_drop();
			hub_rebuild(SID_EVENHUB, timeout_page, ARRAY_SIZE(timeout_page));
		} else if (eh.timed_out && now - eh.alive_ms >= TIMEOUT_EXIT_MS) {
			page_end();
			return;
		}
	}
	/* the timer's tick may come a little early */
	if (eh.imu_on && now + IMU_MIN_MS / 5 >= eh.imu_next_ms) {
		eh.imu_next_ms = MAX(eh.imu_next_ms, now - eh.imu_ms) + eh.imu_ms;
		push_imu();
	}
	menu_send_pick();
	if (menu_wait != SYS_MENU_NONE && now - menu_asked_ms > MENU_WAIT_MS) {
		/* no answer: the loading ends (0x4f84ea -> eh_menu_handle_timeout 0x4f8406) */
		menu_settle();
	}
}

static void timer_fn(struct k_timer *t)
{
	link_kick();
}

/* ---- create / rebuild ---- */

struct eh_page {
	struct hub_container_def c[MAX_TOTAL];
	struct hub_str items[MAX_LISTS][HUB_LIST_MAX_ITEMS];
	uint32_t z[MAX_TOTAL]; /* zOrderIndex, then the sort key */
	uint32_t ids[MAX_TOTAL]; /* ContainerID */
	uint8_t n;
	uint8_t count[3]; /* lists, texts, images */
	bool all_z; /* every container has a zOrderIndex */
	bool undecodable; /* beyond the G2 decoder's limits */
	bool bad; /* a container that cannot be made */
	bool bad_menu;
	bool has_session;
	const uint8_t *menu; /* MenuContainerProperty, NULL: none */
	uint32_t menu_len;
	uint32_t total; /* ContainerTotalNum */
	uint32_t widget;
	uint32_t session;
	uint32_t image_bytes;
};

/* a string of a message, within the decoder's limit for it */
static void pb_str(struct eh_page *pg, const struct pb_field *f, struct hub_str *s, size_t max)
{
	s->s = f->len ? (const char *)f->data : NULL;
	s->len = MIN(f->len, max);
	pg->undecodable |= f->len > max;
}

/* what a field of a container's message is */
enum eh_attr {
	A_NONE,
	A_X,
	A_Y,
	A_W,
	A_H,
	A_BORDER_WIDTH,
	A_BORDER_COLOR,
	A_BORDER_RADIUS,
	A_PADDING,
	A_ID,
	A_NAME,
	A_CAPTURE,
	A_CONTENT,
	A_ITEMS,
	A_ZORDER,
	A_TEXT_COLOR,
};

/*
 * Fields 1..14 of TextContainerProperty, ListContainerProperty and ImageContainerProperty
 * (11 of a list: List_ItemContainerProperty {1 ItemCount, 2 ItemWidth, 3 IsItemSelectBorderEn,
 * 4 ItemName[]}).
 */
static const uint8_t attrs[3][14] = {
	[HUB_KIND_TEXT] = {A_X, A_Y, A_W, A_H, A_BORDER_WIDTH, A_BORDER_COLOR, A_BORDER_RADIUS,
			   A_PADDING, A_ID, A_NAME, A_CAPTURE, A_CONTENT, A_ZORDER, A_TEXT_COLOR},
	[HUB_KIND_LIST] = {A_X, A_Y, A_W, A_H, A_BORDER_WIDTH, A_BORDER_COLOR, A_BORDER_RADIUS,
			   A_PADDING, A_ID, A_NAME, A_ITEMS, A_CAPTURE, A_ZORDER},
	[HUB_KIND_IMAGE] = {A_X, A_Y, A_W, A_H, A_ID, A_NAME, A_ZORDER},
};

/*
 * One container, with the G2's limits: position and size of a text or a list are clamped to
 * the canvas, border, radius and padding to 5, 10 and 32 (common_text_create 0x4f4c0a,
 * common_list_create 0x4f3284); an image must be 20..288 by 20..144 and a list have 1..20
 * items, or the container cannot be made (common_image_create 0x4f1c52).
 */
static void parse_container(struct eh_page *pg, uint8_t kind, struct hub_str *items,
			    const uint8_t *m, uint32_t len)
{
	struct hub_container_def *d = &pg->c[pg->n];
	bool image = kind == HUB_KIND_IMAGE;
	uint32_t count = 0, names = 0;
	bool has_z = false;
	struct pb_reader r, ri;
	struct pb_field f, fi;

	if (kind >= ARRAY_SIZE(attrs)) {
		return;
	}
	d->kind = kind;
	if (kind == HUB_KIND_LIST) {
		d->items = items;
	} else if (kind == HUB_KIND_TEXT) {
		/* every text has the scroll bar when it overflows */
		d->flags = HUB_CF_SCROLLBAR;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		uint8_t a = f.num >= 1 && f.num <= 14 ? attrs[kind][f.num - 1] : A_NONE;
		uint32_t v = MIN(f.varint, UINT16_MAX);

		if ((f.wire == PB_WIRE_BYTES) != (a == A_NAME || a == A_CONTENT || a == A_ITEMS)) {
			continue;
		}
		switch (a) {
		case A_X:
			d->x = MIN(v, HUB_CANVAS_W);
			break;
		case A_Y:
			d->y = MIN(v, HUB_CANVAS_H);
			break;
		case A_W:
			d->w = image ? v : MIN(v, HUB_CANVAS_W);
			break;
		case A_H:
			d->h = image ? v : MIN(v, HUB_CANVAS_H);
			break;
		case A_BORDER_WIDTH:
			d->border_width = MIN(v, 5);
			break;
		case A_BORDER_COLOR:
			/* 16 and anything beyond is white (get_color_from_index 0x4f2aa6) */
			d->border_color = MIN(v, 15);
			break;
		case A_BORDER_RADIUS:
			d->border_radius = MIN(v, 10);
			break;
		case A_PADDING:
			d->padding = MIN(v, 32);
			break;
		case A_ID:
			pg->ids[pg->n] = f.varint;
			break;
		case A_NAME:
			pb_str(pg, &f, &d->name, CNAME_MAX);
			break;
		case A_CAPTURE:
			/* only the value 1 binds the input (0x4f01a4) */
			if (f.varint == 1) {
				d->flags |= HUB_CF_CAPTURE;
			}
			break;
		case A_CONTENT:
			pb_str(pg, &f, &d->text, TEXT_MAX);
			break;
		case A_ITEMS:
			pb_reader_init(&ri, f.data, f.len);
			while (pb_next(&ri, &fi)) {
				if (fi.wire == PB_WIRE_BYTES && fi.num == 4) {
					if (names == HUB_LIST_MAX_ITEMS) {
						pg->undecodable = true;
						break;
					}
					pb_str(pg, &fi, &items[names++], HUB_ITEM_MAX);
				} else if (fi.wire != PB_WIRE_VARINT) {
					continue;
				} else if (fi.num == 1) {
					count = MIN(fi.varint, UINT8_MAX);
				} else if (fi.num == 2) {
					d->item_w = MIN(fi.varint, UINT16_MAX);
				} else if (fi.num == 3 && fi.varint) {
					d->flags |= HUB_CF_SEL_BORDER;
				}
			}
			break;
		case A_ZORDER:
			pg->z[pg->n] = f.varint;
			has_z = true;
			break;
		case A_TEXT_COLOR:
			/* TextColor 0..4: the greys 0x33, 0x66, 0x99, 0xcc, 0xff
			 * (get_text_color_from_level 0x4f568c) */
			d->level = 3 * MIN(v, 4) + 3;
			break;
		default:
			break;
		}
	}
	pg->all_z &= has_z;
	if (kind == HUB_KIND_LIST) {
		/* ItemCount items, named as far as names came (0x4a3e18) */
		pg->bad |= count == 0 || count > HUB_LIST_MAX_ITEMS;
		d->item_count = MIN(count, HUB_LIST_MAX_ITEMS);
	} else if (image) {
		pg->bad |=
			d->w < 20 || d->w > HUB_IMAGE_MAX_W || d->h < 20 || d->h > HUB_IMAGE_MAX_H;
		pg->image_bytes += (d->w + 1) / 2 * d->h;
	}
}

/*
 * MenuContainerProperty {1 MenuItems[] {1 ItemName, 2 ItemID, 3 Position, 4 SubItems[] {1
 * ItemName, 2 ItemID}, 5 CheckedIndex}}, as evenhub_menu_validate (0x4f6afa) checks it: every
 * item and sub-item has a name and an id other than 0, unique among its like; CheckedIndex
 * is at most the number of sub-items, Position at most the number of items + 3.
 */
static void check_menu(struct eh_page *pg, const uint8_t *m, uint32_t len)
{
	uint32_t ids[MENU_ITEMS + 1], sub_ids[MENU_SUBS + 1];
	uint32_t n = 0, max_pos = 0;
	struct pb_reader r[3];
	struct pb_field f[3];
	bool bad = false;

	pb_reader_init(&r[0], m, len);
	while (n <= MENU_ITEMS && pb_next(&r[0], &f[0])) {
		uint32_t subs = 0, checked = 0;
		bool named = false;

		if (f[0].num != 1 || f[0].wire != PB_WIRE_BYTES) {
			continue;
		}
		ids[n] = 0;
		pb_reader_init(&r[1], f[0].data, f[0].len);
		while (subs <= MENU_SUBS && pb_next(&r[1], &f[1])) {
			bool sub_named = false;

			if (f[1].wire == PB_WIRE_VARINT) {
				if (f[1].num == 2) {
					ids[n] = f[1].varint;
				} else if (f[1].num == 3) {
					max_pos = MAX(max_pos, f[1].varint);
				} else if (f[1].num == 5) {
					checked = f[1].varint;
				}
				continue;
			}
			if (f[1].num == 1) {
				named = f[1].len > 0;
				pg->undecodable |= f[1].len > MENU_NAME;
			}
			if (f[1].num != 4) {
				continue;
			}
			sub_ids[subs] = 0;
			pb_reader_init(&r[2], f[1].data, f[1].len);
			while (pb_next(&r[2], &f[2])) {
				if (f[2].num == 2) {
					sub_ids[subs] = f[2].varint;
				} else if (f[2].num == 1) {
					sub_named = f[2].len > 0;
					pg->undecodable |= f[2].len > MENU_NAME;
				}
			}
			bad |= sub_ids[subs] == 0 || !sub_named;
			for (uint32_t k = 0; k < subs; k++) {
				bad |= sub_ids[k] == sub_ids[subs];
			}
			subs++;
		}
		bad |= ids[n] == 0 || !named || checked > subs;
		for (uint32_t k = 0; k < n; k++) {
			bad |= ids[k] == ids[n];
		}
		pg->undecodable |= subs > MENU_SUBS;
		n++;
	}
	pg->undecodable |= n > MENU_ITEMS;
	pg->bad_menu = bad || max_pos > n + 3;
}

/*
 * Puts the containers in the order a G2 builds them in (0x4a1602), later ones being drawn
 * over earlier ones: lists, then texts, then images; when every container has a zOrderIndex
 * (and there are two or more), that order sorted by it.
 */
static void sort_page(struct eh_page *pg)
{
	static const uint8_t rank[] = {
		[HUB_KIND_LIST] = 0, [HUB_KIND_TEXT] = 1, [HUB_KIND_IMAGE] = 2};
	bool by_z = pg->all_z && pg->n >= 2;

	for (int i = 0; i < pg->n; i++) {
		struct hub_container_def d = pg->c[i];
		/* the sort is stable: equal keys stay in the message's order */
		uint32_t key = (by_z ? MIN(pg->z[i], UINT32_MAX >> 2) << 2 : 0) | rank[d.kind];
		uint32_t id = pg->ids[i];
		int k = i;

		for (; k > 0 && pg->z[k - 1] > key; k--) {
			pg->c[k] = pg->c[k - 1];
			pg->z[k] = pg->z[k - 1];
			pg->ids[k] = pg->ids[k - 1];
		}
		pg->c[k] = d;
		pg->z[k] = key;
		pg->ids[k] = id;
	}
}

/*
 * CreateStartUpPageContainer {1 ContainerTotalNum, 2 ListObject[], 3 TextObject[],
 * 4 ImageObject[], 5 widgetId, 6 MenuObject, 7 sessionId} or RebuildPageContainer {1..4, 5
 * MenuObject}. False: the message has no such part or does not decode on a G2, and is not
 * answered.
 */
static bool parse_page(struct eh_page *pg, const struct link_msg *msg, bool create)
{
	static const uint8_t kinds[] = {HUB_KIND_LIST, HUB_KIND_TEXT, HUB_KIND_IMAGE};
	static const uint8_t max[] = {MAX_LISTS, MAX_TEXTS, MAX_IMAGES};
	struct pb_reader r;
	struct pb_field f;
	uint32_t len;
	const uint8_t *m =
		pb_get_bytes(msg->payload, msg->len, create ? F_CREATE : F_REBUILD, &len);

	memset(pg, 0, sizeof(*pg));
	pg->all_z = true;
	if (m == NULL) {
		return false;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		uint8_t k = f.num - 2;

		if (f.wire == PB_WIRE_VARINT) {
			if (f.num == 1) {
				pg->total = MIN(f.varint, UINT32_MAX);
			} else if (create && f.num == 5) {
				pg->widget = f.varint;
			} else if (create && f.num == 7) {
				pg->session = f.varint;
				pg->has_session = true;
			}
		} else if (f.wire != PB_WIRE_BYTES) {
			continue;
		} else if (f.num == (create ? 6 : 5)) {
			pg->menu = f.data;
			pg->menu_len = f.len;
			check_menu(pg, f.data, f.len);
		} else if (k < ARRAY_SIZE(kinds)) {
			if (pg->count[k] == max[k]) {
				return false;
			}
			/* all are counted, the 12 a page may have are kept */
			if (pg->n < MAX_TOTAL) {
				parse_container(pg, kinds[k],
						k == 0 ? pg->items[pg->count[0]] : NULL, f.data,
						f.len);
				pg->n++;
			}
			pg->count[k]++;
		}
	}
	sort_page(pg);
	return !pg->undecodable;
}

/* the checks made before a page is built (0x4f01a4): 0, or the create result */
static uint32_t check_page(const struct eh_page *pg)
{
	int capture = 0;

	if (pg->total > MAX_TOTAL || pg->count[0] + pg->count[1] + pg->count[2] > MAX_TOTAL) {
		return CREATE_OVERSIZE;
	}
	for (int i = 0; i < pg->n; i++) {
		capture += (pg->c[i].flags & HUB_CF_CAPTURE) != 0;
	}
	return capture > 1 || pg->bad_menu ? CREATE_INVALID : 0;
}

/*
 * Builds the page: 0, CREATE_INVALID for a container that cannot be made, CREATE_NO_MEMORY
 * when the hub has no room for it. A text can grow by text upgrades: the texts share what
 * the page's content leaves of the hub's text pool, up to an upgrade's size each.
 */
static uint32_t build_page(struct eh_page *pg, bool create)
{
	size_t used = 0;
	int err;

	if (pg->bad) {
		return CREATE_INVALID;
	}
	for (int i = 0; i < pg->n; i++) {
		const struct hub_container_def *d = &pg->c[i];

		if (d->kind == HUB_KIND_TEXT) {
			used += d->text.len;
		}
		for (int k = 0; d->kind == HUB_KIND_LIST && k < d->item_count; k++) {
			used += d->items[k].len + 1;
		}
	}
	if (used > HUB_TEXT_POOL_MAX || pg->image_bytes > HUB_IMAGE_POOL_MAX) {
		return CREATE_NO_MEMORY;
	}
	eh.n_images = 0;
	eh.n_ids = pg->n;
	memcpy(eh.ids, pg->ids, sizeof(eh.ids));
	for (int i = 0; i < pg->n; i++) {
		struct hub_container_def *d = &pg->c[i];

		d->id = i + 1;
		if (d->kind == HUB_KIND_TEXT) {
			d->cap = MIN(UPGRADE_MAX,
				     d->text.len + (HUB_TEXT_POOL_MAX - used) / pg->count[1]);
		} else if (d->kind == HUB_KIND_IMAGE) {
			eh.images[eh.n_images].id = d->id;
			eh.images[eh.n_images].w = d->w;
			eh.images[eh.n_images++].h = d->h;
		}
	}
	image_drop();
	err = create ? hub_open_containers(SID_EVENHUB, pg->c, pg->n, 0, on_event)
		     : hub_rebuild(SID_EVENHUB, pg->c, pg->n);
	if (err == 0) {
		/* the glasses' menu over the page: its fixed rows and the page's own items
		 * (evenhub_menu_apply, after the containers are built) */
		menu_apply(pg->menu, pg->menu_len);
	}
	if (err == 0 && eh.asking) {
		/* the question stays over the rebuilt page */
		hub_question_open(SID_EVENHUB);
	}
	return err == 0 ? 0 : err == -EINVAL ? CREATE_INVALID : CREATE_NO_MEMORY;
}

static void handle_create(struct link_msg *msg, uint32_t magic)
{
	const struct GlassesState *gs = get_dashboard_state();
	struct eh_page pg;
	uint32_t result;

	if (!parse_page(&pg, msg, true)) {
		return;
	}
	result = check_page(&pg);
	if (result != 0) {
		/* refused before a page is started */
		reply_result(msg, EH_CREATE_REPLY, magic, F_CREATE_REPLY, 1, result);
		return;
	}
	if (page_open()) {
		/* the same widget again: nothing, not even an answer. Another one: the
		 * running page exits and the new one starts */
		if (pg.widget == eh.widget) {
			return;
		}
		page_end();
	} else if (gs->display_mode == DISPLAY_SILENT || gs->work_mode == 1 || gs->work_mode == 8) {
		/* no app starts in silent mode or during an update, and the answer would be
		 * the started page's (SVC_Settings_AppLaunchCheck 0x46f402) */
		return;
	}
	eh.widget = pg.widget;
	eh.session = pg.session;
	eh.has_session = pg.has_session;
	eh.exit_reason = 0;
	eh.timed_out = false;
	eh.covered = false;
	eh.asking = false;
	eh.alive_ms = k_uptime_get();
	result = build_page(&pg, true);
	reply_result(msg, EH_CREATE_REPLY, magic, F_CREATE_REPLY, 1, result);
	if (result != 0) {
		/* the started page could not be built: it reports that and exits (0x4f8638) */
		push_sys(HUB_EVT_ABNORMAL_EXIT, 0);
		push_sys(HUB_EVT_SYSTEM_EXIT, 0);
	} else {
		imu_set(false);
	}
}

static void handle_rebuild(struct link_msg *msg, uint32_t magic)
{
	struct eh_page pg;
	bool running;
	uint32_t result = REBUILD_FAILED;

	if (!parse_page(&pg, msg, false)) {
		return;
	}
	running = page_open() && check_page(&pg) == 0;
	if (running) {
		if (eh.timed_out) {
			return; /* the time-out page does not answer a rebuild (0x4a453c) */
		}
		if (build_page(&pg, false) == 0) {
			result = REBUILD_OK;
		}
	}
	reply_result(msg, EH_REBUILD_REPLY, magic, F_REBUILD_REPLY, 1, result);
	if (running && result != REBUILD_OK) {
		/* the old containers are gone and the new ones failed: the page exits */
		push_sys(HUB_EVT_ABNORMAL_EXIT, 0);
		page_end();
	}
}

/*
 * TextContainerUpgrade {1 ContainerID, 2 ContainerName, 3 ContentOffset, 4 ContentLength,
 * 5 Content, 6 TextColor}: the container's whole text becomes Content (offset and length are
 * not read) and is shown from its top, in the grey of TextColor if that is there; an empty
 * Content leaves the text (0x4a453c, common_text_inject_event 0x4f620c).
 */
static void handle_text(struct link_msg *msg, uint32_t magic)
{
	struct pb_field text = {0}, f;
	uint32_t result = TEXT_FAILED;
	const uint8_t *sub;
	uint32_t sub_len;
	uint8_t id;
	int err;

	sub = pb_get_bytes(msg->payload, msg->len, F_TEXT, &sub_len);
	if (sub != NULL && pb_find(sub, sub_len, 5, &f) && f.wire == PB_WIRE_BYTES) {
		if (f.len > UPGRADE_MAX) {
			return;
		}
		text = f;
	}
	id = sub ? hub_id(pb_get_varint(sub, sub_len, 1, 0)) : 0;
	if (page_open() && id != 0) {
		err = text.len ? hub_set_text(SID_EVENHUB, id, (const char *)text.data, text.len)
			       : hub_append_text(SID_EVENHUB, id, NULL, 0);
		if (err == 0 || err == -E2BIG) {
			if (pb_find(sub, sub_len, 6, &f) && f.wire == PB_WIRE_VARINT) {
				hub_set_level(SID_EVENHUB, id, 3 * MIN(f.varint, 4) + 3);
			}
			result = TEXT_OK;
		}
	}
	reply_result(msg, EH_TEXT_REPLY, magic, F_TEXT_REPLY, 1, result);
}

/*
 * ShutDownContaniner {1 exitMode}. The answer first; then exitMode 0 ends the page, another
 * one asks the user, and the page ends if the answer is "Yes". Either way the page's exit,
 * whenever it comes, has reason 1 from here on (0x4a453c, 0x4f7cd6).
 */
static void handle_shutdown(struct link_msg *msg, uint32_t magic)
{
	uint32_t len;
	const uint8_t *sub = pb_get_bytes(msg->payload, msg->len, F_SHUTDOWN, &len);
	bool ok = page_open() && sub != NULL;

	reply_result(msg, EH_SHUTDOWN_REPLY, magic, F_SHUTDOWN_REPLY, 1,
		     ok ? SHUTDOWN_OK : SHUTDOWN_FAILED);
	if (!ok) {
		return;
	}
	eh.exit_reason = 1;
	if (pb_get_varint(sub, len, 1, 0) != 0 && !eh.timed_out) {
		ask_show(true);
		if (eh.asking) {
			return;
		}
	}
	page_end();
}

/*
 * The commands that only serve a running page, and are not answered without one: the
 * heartbeat HeartBeatPacket {1 Cnt}, answered with the same command number {15: {1 Cnt, 2:
 * 12}} (0x4ef1ae); AudioCtrCmd {1 AudoFuncEn}: 1 switches the microphone on, 0 off, the
 * answer is its state (0x4f8584); IMU_CtrlCmd {1 IMUReportEn, 2 reportFrq}: 1 starts the
 * reports every reportFrq ms (an interval out of range leaves the one it had), anything else
 * stops them, the answer is IMUReportEn as it came (common_imu_setting_cmd 0x4f0098).
 */
static void handle_running(struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	const uint8_t *sub;
	struct pb_writer w;
	uint32_t len = 0, v, freq;
	size_t mark;

	sub = pb_get_bytes(msg->payload, msg->len,
			   cmd == EH_HEARTBEAT ? F_HEARTBEAT
			   : cmd == EH_AUDIO   ? F_AUDIO
					       : F_IMU,
			   &len);
	if (!page_open() || (sub == NULL && cmd != EH_IMU)) {
		return;
	}
	v = pb_get_varint(sub, sub ? len : 0, 1, 0);
	if (cmd == EH_HEARTBEAT) {
		if (!eh.timed_out) {
			eh.alive_ms = k_uptime_get();
		}
		reply_begin(&w, EH_HEARTBEAT, magic);
		mark = pb_sub_begin(&w, F_HEARTBEAT_REPLY);
		put_nonzero(&w, 1, v);
		pb_put_varint(&w, 2, HEARTBEAT_OK);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
	} else if (cmd == EH_AUDIO) {
		if (v == 1) {
			mic_acquire(SID_EVENHUB);
			eh.mic = true;
		} else if (v == 0) {
			mic_release(SID_EVENHUB);
			eh.mic = false;
		}
		reply_result(msg, EH_AUDIO_REPLY, magic, F_AUDIO_REPLY, 1, eh.mic);
	} else {
		freq = pb_get_varint(sub, sub ? len : 0, 2, 0);
		if (freq >= IMU_MIN_MS && freq <= IMU_MAX_MS) {
			eh.imu_ms = freq;
		}
		imu_set(v == 1);
		reply_result(msg, EH_IMU_REPLY, magic, F_IMU_REPLY, 1, v);
	}
}

/* ---- image raw data ---- */

/*
 * The BMP's header, as common_image_set_data (0x4f2322) reads it: "BM", 4 bits a pixel, the
 * container's width and height (a positive height: the rows bottom-up), the palette at 54,
 * biClrUsed (0: 16) colours, a pixel beyond them being colour 0; a colour's grey is
 * (220 R + 36 G) >> 8 (0x56320c).
 */
static bool bmp_header(void)
{
	const uint8_t *d = eh.img.head;
	int32_t h = (int32_t)sys_get_le32(&d[22]);
	uint32_t colors = sys_get_le32(&d[46]);

	if (d[0] != 'B' || d[1] != 'M' || sys_get_le16(&d[28]) != 4 ||
	    sys_get_le32(&d[18]) != eh.img.w || (h < 0 ? -h : h) != eh.img.h) {
		return false;
	}
	eh.img.top_down = h < 0;
	eh.img.pixels = sys_get_le32(&d[10]);
	colors = colors ? colors : 16;
	for (uint32_t i = 0; i < 16; i++) {
		const uint8_t *bgr = &d[54 + 4 * (i < colors ? i : 0)];

		eh.img.grey[i] = (220 * bgr[2] + 36 * bgr[1]) >> 12;
	}
	return hub_image_begin(SID_EVENHUB, eh.img.id, eh.img.w, eh.img.h) == 0;
}

/* pixels in the len bytes at file offset `at`, converted to grey, row by row */
static void bmp_pixels(const uint8_t *d, uint32_t len, uint32_t at)
{
	uint8_t row[HUB_IMAGE_MAX_W / 2];

	for (uint32_t i = 0; eh.img.ok && i < len;) {
		uint32_t rel, r, col, n;

		if (at + i < eh.img.pixels) {
			i = eh.img.pixels - at;
			continue;
		}
		rel = at + i - eh.img.pixels;
		r = rel / eh.img.src_stride;
		col = rel % eh.img.src_stride;
		n = MIN(len - i, eh.img.src_stride - col);
		if (r >= eh.img.h) {
			break;
		}
		if (col < eh.img.dst_stride) {
			uint32_t m = MIN(n, eh.img.dst_stride - col);

			for (uint32_t k = 0; k < m; k++) {
				uint8_t b = d[i + k];

				row[k] = eh.img.grey[b >> 4] << 4 | eh.img.grey[b & 0x0f];
			}
			hub_image_data(
				SID_EVENHUB, eh.img.id,
				(eh.img.top_down ? r : eh.img.h - 1 - r) * eh.img.dst_stride + col,
				row, m);
		}
		i += n;
	}
}

/* the next bytes of the BMP file: its head is collected, then the pixels pass through */
static void bmp_feed(const uint8_t *d, uint32_t len)
{
	uint32_t at = eh.img.fed, n;

	eh.img.fed += len;
	if (at < BMP_HEAD) {
		n = MIN(len, BMP_HEAD - at);
		memcpy(&eh.img.head[at], d, n);
		if (at + n < BMP_HEAD) {
			return;
		}
		eh.img.ok = bmp_header();
		bmp_pixels(eh.img.head, BMP_HEAD, 0);
		d += n;
		len -= n;
		at = BMP_HEAD;
	}
	bmp_pixels(d, len, at);
}

/* CompressMode 1: {count, value} byte pairs (0x4f7aac) */
static void rle_feed(const uint8_t *d, uint32_t len)
{
	uint8_t run[UINT8_MAX];

	for (uint32_t i = 0; i < len; i++) {
		if (eh.img.rle_value) {
			memset(run, d[i], eh.img.rle_n);
			bmp_feed(run, eh.img.rle_n);
		} else {
			eh.img.rle_n = d[i];
		}
		eh.img.rle_value = !eh.img.rle_value;
	}
}

/* a length of an LZ4 sequence: the token's 4 bits, 15 continued by bytes while they are 255 */
static const uint8_t *lz4_length(const uint8_t *ip, const uint8_t *end, uint32_t *len)
{
	uint8_t b = UINT8_MAX;

	while (*len >= 15 && b == UINT8_MAX && ip < end) {
		b = *ip++;
		*len += b;
	}
	return ip;
}

/* CompressMode 2 (service.h; navigation's maps use it too): sequences of {token, literals,
 * 16-bit offset of the match} */
uint32_t lz4_unpack(uint8_t *buf, const uint8_t *src, uint32_t n)
{
	const uint8_t *ip = src, *end = src + n;
	uint8_t *op = buf;

	while (ip < end) {
		uint32_t token = *ip++, len = token >> 4, offset;

		ip = lz4_length(ip, end, &len);
		if (len > end - ip) {
			return 0;
		}
		memmove(op, ip, len);
		op += len;
		ip += len;
		if (ip == end) {
			break; /* the last sequence is literals only */
		}
		if (end - ip < 2) {
			return 0;
		}
		offset = sys_get_le16(ip);
		len = token & 0x0f;
		ip = lz4_length(ip + 2, end, &len);
		len += 4;
		if (offset == 0 || offset > op - buf || len > ip - op) {
			return 0;
		}
		for (; len > 0; len--, op++) {
			*op = *(op - offset);
		}
	}
	return op - buf;
}

/* a fragment's data, by the transfer's CompressMode (another value than 1 or 2: raw) */
static void image_store(const uint8_t *data, uint32_t n)
{
	if (eh.img.compress == 2) {
		if (eh.img.lz != NULL) {
			memcpy(eh.img.lz + eh.img.lz_size - eh.img.total + eh.img.received, data,
			       n);
		}
	} else if (eh.img.compress == 1) {
		rle_feed(data, n);
	} else {
		bmp_feed(data, n);
	}
}

/*
 * ImageRawDataUpdate {1 ContainerID, 2 ContainerName, 3 MapSessionId, 4 MapTotalSize,
 * 5 CompressMode, 6 MapFragmentIndex, 7 MapFragmentPacketSize, 8 MapRawData}: fragments of a
 * session from index 0 on (a session 0 is no session: it cannot have a second fragment), each
 * answered; one out of turn fails and ends the transfer, an index 0 of another session
 * starts a new one (0x4f01a4). The last fragment shows the picture if it is a BMP of the
 * container's size, and is answered as taken either way (0x4eff54).
 */
static uint32_t image_fragment(const uint8_t *m, uint32_t len)
{
	uint32_t session = pb_get_varint(m, len, 3, 0);
	uint32_t total = pb_get_varint(m, len, 4, 0);
	uint32_t compress = pb_get_varint(m, len, 5, 0);
	uint32_t index = pb_get_varint(m, len, 6, 0);
	uint32_t size = pb_get_varint(m, len, 7, 0);
	uint8_t id = hub_id(pb_get_varint(m, len, 1, 0));
	uint32_t data_len = 0, cap;
	const uint8_t *data = pb_get_bytes(m, len, 8, &data_len);
	int slot = -1;

	for (int i = 0; page_open() && i < eh.n_images; i++) {
		if (eh.images[i].id == id) {
			slot = i;
		}
	}
	if (slot < 0) {
		return IMAGE_FAILED; /* no such container, or not an image */
	}
	size = MIN(size, data ? data_len : 0);
	if (eh.img.session == 0 || session != eh.img.session || id != eh.img.id) {
		image_drop();
		if (index != 0) {
			return IMAGE_FAILED;
		}
		memset(&eh.img, 0, sizeof(eh.img));
		eh.img.session = session;
		eh.img.total = total;
		eh.img.compress = compress;
		eh.img.id = id;
		eh.img.w = eh.images[slot].w;
		eh.img.h = eh.images[slot].h;
		eh.img.dst_stride = (eh.img.w + 1) / 2;
		eh.img.src_stride = ROUND_UP(eh.img.dst_stride, 4);
		/* LZ4: the block is collected at the end of a buffer for the largest file the
		 * G2 takes (the container's pixels as bytes), a BMP's size at most, and is
		 * unpacked in place */
		cap = MIN(eh.img.w * eh.img.h, BMP_HEAD_MAX + eh.img.src_stride * eh.img.h);
		eh.img.lz_size = cap + (total >> 8) + 32;
		if (compress == 2 && total <= eh.img.lz_size) {
			eh.img.lz = k_malloc(eh.img.lz_size);
		}
	} else if (index != eh.img.index + 1 || total != eh.img.total ||
		   compress != eh.img.compress || eh.img.received + size > total) {
		image_drop();
		return IMAGE_FAILED;
	}
	eh.img.index = index;
	if (eh.img.received + size <= total) {
		image_store(data, size);
	}
	eh.img.received += size;
	if (eh.img.received == total) {
		if (eh.img.lz != NULL) {
			bmp_feed(eh.img.lz,
				 lz4_unpack(eh.img.lz, eh.img.lz + eh.img.lz_size - total, total));
		}
		if (eh.img.ok) {
			hub_image_end(SID_EVENHUB, eh.img.id);
		}
		image_drop();
	}
	return IMAGE_OK;
}

static void handle_image(struct link_msg *msg, uint32_t magic)
{
	struct pb_writer w;
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *sub;
	uint32_t sub_len = 0;
	uint32_t result;
	size_t mark;

	sub = pb_get_bytes(msg->payload, msg->len, F_IMAGE, &sub_len);
	if (sub != NULL && pb_find(sub, sub_len, 8, &f) && f.len > FRAGMENT_MAX) {
		return;
	}
	/* a message without the image part is answered as a failed fragment */
	result = sub ? image_fragment(sub, sub_len) : IMAGE_FAILED;
	/* ResponseImageRawDataCmd: the request's fields 1..7 and the result (0x4efcf4) */
	reply_begin(&w, EH_IMAGE_REPLY, magic);
	mark = pb_sub_begin(&w, F_IMAGE_REPLY);
	pb_reader_init(&r, sub, sub_len);
	while (pb_next(&r, &f)) {
		if (f.num >= 1 && f.num <= 7 && f.wire == PB_WIRE_VARINT) {
			put_nonzero(&w, f.num, f.varint);
		} else if (f.num == 2 && f.wire == PB_WIRE_BYTES) {
			pb_put_bytes(&w, 2, f.data, f.len);
		}
	}
	pb_put_varint(&w, 8, result);
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/* ---- dispatch ---- */

static void handle_evenhub(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	/* the command and the magic are bytes of the G2's record: more does not decode */
	if (!g2_header_fits(cmd, magic)) {
		return;
	}
	drain_events();
	switch (cmd) {
	case EH_CREATE:
		handle_create(msg, magic);
		break;
	case EH_IMAGE:
		handle_image(msg, magic);
		break;
	case EH_TEXT:
		handle_text(msg, magic);
		break;
	case EH_REBUILD:
		handle_rebuild(msg, magic);
		break;
	case EH_SHUTDOWN:
		handle_shutdown(msg, magic);
		break;
	case EH_HEARTBEAT:
	case EH_AUDIO:
	case EH_IMU:
		handle_running(msg, cmd, magic);
		break;
	case EH_MENU_SWITCH_REPLY:
		handle_menu_answer(msg);
		break;
	default:
		/* "receive unknown command, exit.": nothing */
		break;
	}
}

static void evenhub_init(void)
{
	k_timer_init(&eh.timer, timer_fn, NULL);
	eh.imu_ms = 500;
}

G2_SERVICE_DEFINE(evenhub, .sid = SID_EVENHUB, .handle = handle_evenhub, .tick = evenhub_tick,
		  .init = evenhub_init);
