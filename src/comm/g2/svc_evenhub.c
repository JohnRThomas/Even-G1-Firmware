/*
 * Phone protocol: EvenHub (0xE0), pages that apps of the phone put on the glasses, shown by
 * the hub (ui/hub/hub.h).
 *
 * Every message is {1 cmd, 2 magic, <field>: sub-message}. The app creates a page of text,
 * list and image containers (cmd 0) and replaces them (7), changes a text (5), sends a
 * picture in fragments (3), closes the page (9), keeps it alive with heartbeats (12) and
 * switches the microphone (15) and the IMU reports (19) on and off; the glasses send the
 * page's input and system events (cmd 2, field 13) and the IMU reports. Field numbers and
 * results: the G2 app's evenhub_main_msg_ctx (tests/reg/ref_g2/evenhub_*.ref, g2-python
 * widgets/evenhub.py); what neither says follows the G2 firmware.
 *
 * Runs on the master (the hub's pages are the master's); the hub's events arrive on the
 * system work queue and are sent from the BLE work thread (evenhub_tick()).
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "services/imu/imu_fusion.h"
#include "ui/hub/hub.h"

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
	F_SHUTDOWN_REPLY = 12,
	F_EVENT = 13,
	F_HEARTBEAT_REPLY = 15,
	F_AUDIO = 18,
	F_AUDIO_REPLY = 19,
	F_IMU = 22,
	F_IMU_REPLY = 23,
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
	SHUTDOWN_NO_PAGE = 11,
};

/* SendDeviceEvent: 1 List_ItemEvent, 3 Sys_ItemEvent {1 type, 2 source, 3 IMU, 4 exitReason} */
#define EV_LIST 1
#define EV_SYS  3
#define EVT_IMU 8 /* IMU_DATA_REPORT */

/* the G2's decoder holds 4 lists, 8 texts and 4 images, and a page at most 12 containers */
#define MAX_LISTS  4
#define MAX_TEXTS  8
#define MAX_IMAGES 4
#define MAX_TOTAL  12
#define TEXT_MAX   2047 /* bytes of a text the G2 keeps */
#define TIMEOUT_S  30   /* the page closes without a heartbeat (only that) for this long */
#define IMU_MIN_MS 100  /* reportFreq: a pace code 100..1000, used as the report period */
#define IMU_MAX_MS 1000

/* ---- state ---- */

/* hub events waiting for the BLE work thread */
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(evenhub_evq, sizeof(struct hub_event), 8, 2);

static struct {
	atomic_t imu_on;
	uint16_t imu_ms;
	int64_t imu_next_ms;
	struct k_timer imu_timer;
	/* the picture being received: a 4-bit palette BMP */
	struct {
		uint32_t session; /* MapSessionId, 0: none */
		uint32_t total;   /* MapTotalSize */
		uint32_t compress;
		uint32_t index; /* last fragment */
		uint32_t received;
		uint8_t id; /* container */
		bool ok;    /* header understood, hub image begun */
		uint8_t w, h;
		bool top_down;
		uint16_t pixels; /* file offset of the pixels */
		uint16_t src_stride, dst_stride;
		uint8_t grey[16]; /* palette index -> grey */
	} img;
} eh;

/* ---- events: hub (system work queue) -> phone (BLE work thread) ---- */

static void stop_io(void)
{
	mic_release(SID_EVENHUB);
	if (atomic_cas(&eh.imu_on, 1, 0)) {
		k_timer_stop(&eh.imu_timer);
	}
}

static void on_event(const struct hub_event *e)
{
	if (e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT) {
		stop_io();
	}
	/* the G2 reports nothing when a page it created comes up */
	if (e->reason == HUB_ENTER_FIRST) {
		return;
	}
	k_msgq_put(&evenhub_evq, e, K_NO_WAIT);
	link_kick();
}

static void put_nonzero(struct pb_writer *w, uint32_t num, uint32_t v)
{
	if (v != 0) {
		pb_put_varint(w, num, v);
	}
}

/* EventSourceType of a touch: TOUCH_EVENT_FROM_GLASSES_R 1, _FROM_GLASSES_L 3 */
static uint32_t touch_source(const struct hub_event *e)
{
	return e->lens == HUB_LENS_LEFT ? 3 : 1;
}

/* {1: 2, 2: seq, 13: {3: {1 type, 2 source (touch events), 4 exitReason}}} */
static void push_sys(uint32_t type, uint32_t source, uint32_t exit_reason)
{
	struct pb_writer w;
	size_t ev, sys;

	reply_begin(&w, EH_EVENT, link_next_seq());
	ev = pb_sub_begin(&w, F_EVENT);
	sys = pb_sub_begin(&w, EV_SYS);
	put_nonzero(&w, 1, type);
	put_nonzero(&w, 2, source);
	put_nonzero(&w, 4, exit_reason);
	pb_sub_end(&w, sys);
	pb_sub_end(&w, ev);
	link_notify(SID_EVENHUB, w.buf, w.len);
}

/* {1: 2, 13: {1: {1 id, 2 name, 3 item, 4 index, 5 type}}} */
static void push_list(const struct hub_event *e)
{
	char name[HUB_NAME_MAX + 1] = "";
	char item[HUB_ITEM_MAX + 1] = "";
	struct pb_writer w;
	size_t ev, list;

	hub_get_name(e->owner, e->id, name, sizeof(name));
	hub_get_item(e->owner, e->id, e->index, item, sizeof(item));
	reply_begin(&w, EH_EVENT, link_next_seq());
	ev = pb_sub_begin(&w, F_EVENT);
	list = pb_sub_begin(&w, EV_LIST);
	put_nonzero(&w, 1, e->id);
	pb_put_string(&w, 2, name);
	pb_put_string(&w, 3, item);
	put_nonzero(&w, 4, e->index);
	put_nonzero(&w, 5, e->type);
	pb_sub_end(&w, list);
	pb_sub_end(&w, ev);
	link_notify(SID_EVENHUB, w.buf, w.len);
}

/*
 * A click on a list is a list event; on a capturing text a system event; without a capturing
 * container none (the G2 reports clicks of a bound container only). Every other event is a
 * system event of its type; a time-out is reported as ABNORMAL_EXIT (the session is lost).
 */
static void push_event(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
		if (e->kind == HUB_KIND_LIST) {
			push_list(e);
		} else if (e->kind == HUB_KIND_TEXT) {
			push_sys(HUB_EVT_CLICK, touch_source(e), 0);
		}
		break;
	case HUB_EVT_SYSTEM_EXIT:
		if (e->reason == HUB_EXIT_TIMEOUT) {
			push_sys(HUB_EVT_ABNORMAL_EXIT, 0, 0);
		} else {
			push_sys(HUB_EVT_SYSTEM_EXIT, 0, 0);
		}
		break;
	case HUB_EVT_DOUBLE_CLICK:
	case HUB_EVT_LONG_PRESS:
	case HUB_EVT_LONG_PRESS_RELEASE:
		push_sys(e->type, touch_source(e), 0);
		break;
	default:
		push_sys(e->type, 0, 0);
		break;
	}
}

static void push_imu(void)
{
	struct pb_writer w;
	size_t ev, sys, imu;

	reply_begin(&w, EH_EVENT, link_next_seq());
	ev = pb_sub_begin(&w, F_EVENT);
	sys = pb_sub_begin(&w, EV_SYS);
	pb_put_varint(&w, 1, EVT_IMU);
	imu = pb_sub_begin(&w, 3);
	/* the head's attitude in degrees: x pitch, y roll, z yaw */
	pb_put_float(&w, 1, (int32_t)imu_pitch_x100 / 100.0f);
	pb_put_float(&w, 2, (int32_t)imu_roll_x100 / 100.0f);
	pb_put_float(&w, 3, (int32_t)imu_yaw_x100 / 100.0f);
	pb_sub_end(&w, imu);
	pb_sub_end(&w, sys);
	pb_sub_end(&w, ev);
	link_notify(SID_EVENHUB, w.buf, w.len);
}

static void evenhub_tick(struct ble_context *ctx)
{
	struct hub_event e;
	int64_t now = k_uptime_get();

	while (k_msgq_get(&evenhub_evq, &e, K_NO_WAIT) == 0) {
		push_event(&e);
	}
	if (atomic_get(&eh.imu_on) && now >= eh.imu_next_ms) {
		eh.imu_next_ms = now + eh.imu_ms;
		push_imu();
	}
}

static void imu_timer_fn(struct k_timer *t)
{
	link_kick();
}

static bool page_open(void)
{
	return hub_owner() == SID_EVENHUB;
}

/* ---- create / rebuild ---- */

struct eh_page {
	struct hub_container_def c[MAX_TOTAL];
	struct hub_str items[MAX_LISTS][HUB_LIST_MAX_ITEMS];
	uint8_t n;
	uint8_t count[3]; /* lists, texts, images */
	uint8_t capture;
	uint32_t total; /* ContainerTotalNum */
	bool bad;       /* a container the hub cannot have */
};

static void pb_str(const struct pb_field *f, struct hub_str *s, size_t max)
{
	s->s = f->len ? (const char *)f->data : NULL;
	s->len = MIN(f->len, max);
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

static void parse_container(struct eh_page *pg, struct hub_container_def *d, uint8_t kind,
			    struct hub_str *items, const uint8_t *m, uint32_t len)
{
	struct pb_reader r, ri;
	struct pb_field f, fi;

	d->kind = kind;
	if (kind == HUB_KIND_LIST) {
		d->items = items;
	} else if (kind == HUB_KIND_TEXT) {
		/* every text of a G2 page has the scroll bar when it overflows (0x4f4c0a) */
		d->flags = HUB_CF_SCROLLBAR;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		uint8_t a = f.num >= 1 && f.num <= 14 ? attrs[kind][f.num - 1] : A_NONE;
		uint64_t v = f.varint;

		if ((f.wire == PB_WIRE_BYTES) != (a == A_NAME || a == A_CONTENT || a == A_ITEMS)) {
			continue;
		}
		switch (a) {
		case A_X:
			d->x = MIN(v, UINT16_MAX);
			break;
		case A_Y:
			d->y = MIN(v, UINT16_MAX);
			break;
		case A_W:
			d->w = MIN(v, UINT16_MAX);
			break;
		case A_H:
			d->h = MIN(v, UINT16_MAX);
			break;
		case A_BORDER_WIDTH:
			d->border_width = MIN(v, UINT8_MAX);
			break;
		case A_BORDER_COLOR:
			d->border_color = MIN(v, 15);
			break;
		case A_BORDER_RADIUS:
			d->border_radius = MIN(v, UINT8_MAX);
			break;
		case A_PADDING:
			d->padding = MIN(v, UINT8_MAX);
			break;
		case A_ID:
			pg->bad |= v > UINT8_MAX;
			d->id = v;
			break;
		case A_NAME:
			pb_str(&f, &d->name, HUB_NAME_MAX);
			break;
		case A_CAPTURE:
			if (v) {
				d->flags |= HUB_CF_CAPTURE;
			}
			break;
		case A_CONTENT:
			pb_str(&f, &d->text, TEXT_MAX);
			break;
		case A_ITEMS:
			if (items == NULL) {
				break;
			}
			pb_reader_init(&ri, f.data, f.len);
			while (pb_next(&ri, &fi)) {
				if (fi.num == 4 && fi.wire == PB_WIRE_BYTES &&
				    d->item_count < HUB_LIST_MAX_ITEMS) {
					/* one byte over: the hub cuts at a character */
					pb_str(&fi, &items[d->item_count++], HUB_ITEM_MAX + 1);
				} else if (fi.num == 2 && fi.wire == PB_WIRE_VARINT) {
					d->item_w = MIN(fi.varint, UINT16_MAX);
				} else if (fi.num == 3 && fi.wire == PB_WIRE_VARINT && fi.varint) {
					d->flags |= HUB_CF_SEL_BORDER;
				}
			}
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
}

/* CreateStartUpPageContainer / RebuildPageContainer {1 total, 2 lists, 3 texts, 4 images} */
static void parse_page(struct eh_page *pg, const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;

	memset(pg, 0, sizeof(*pg));
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		/* fields 2, 3, 4: lists, texts, images */
		static const uint8_t kinds[] = {HUB_KIND_LIST, HUB_KIND_TEXT, HUB_KIND_IMAGE};
		static const uint8_t max[] = {MAX_LISTS, MAX_TEXTS, MAX_IMAGES};
		struct hub_container_def *d;
		uint8_t k = f.num - 2;

		if (f.num == 1 && f.wire == PB_WIRE_VARINT) {
			pg->total = f.varint;
		}
		if (f.wire != PB_WIRE_BYTES || k >= ARRAY_SIZE(kinds)) {
			continue;
		}
		/* all are counted, those the G2's decoder holds are kept */
		if (pg->count[k]++ < max[k] && pg->n < MAX_TOTAL) {
			d = &pg->c[pg->n];
			parse_container(pg, d, kinds[k],
					k == 0 ? pg->items[pg->count[0] - 1] : NULL, f.data, f.len);
			pg->capture += (d->flags & HUB_CF_CAPTURE) != 0;
			pg->n++;
		}
	}
}

/* the G2's checks of a page: 0, or the create result */
static uint32_t check_page(const struct eh_page *pg)
{
	if (pg->total > MAX_TOTAL || pg->count[0] + pg->count[1] + pg->count[2] > MAX_TOTAL ||
	    pg->count[0] > MAX_LISTS || pg->count[1] > MAX_TEXTS || pg->count[2] > MAX_IMAGES) {
		return CREATE_OVERSIZE;
	}
	if (pg->capture > 1 || pg->bad) {
		return CREATE_INVALID;
	}
	return 0;
}

/*
 * Room for the texts to grow by text upgrades: what the lists leave of the hub's text pool,
 * shared by the texts, at most what the G2 keeps of a text.
 */
static void size_texts(struct eh_page *pg)
{
	size_t left = HUB_TEXT_POOL_MAX;

	for (int i = 0; i < pg->n; i++) {
		if (pg->c[i].kind == HUB_KIND_LIST) {
			for (int k = 0; k < pg->c[i].item_count; k++) {
				left -= MIN(left, pg->c[i].items[k].len + 1u);
			}
		}
	}
	for (int i = 0; i < pg->n; i++) {
		if (pg->c[i].kind == HUB_KIND_TEXT) {
			pg->c[i].cap = MIN(TEXT_MAX, left / pg->count[1]);
		}
	}
}

static int open_or_rebuild(struct eh_page *pg, bool create)
{
	size_texts(pg);
	if (create) {
		return hub_open_containers(SID_EVENHUB, pg->c, pg->n,
					   HUB_PF_TIMEOUT(TIMEOUT_S) | HUB_PF_WATCHDOG, on_event);
	}
	return hub_rebuild(SID_EVENHUB, pg->c, pg->n);
}

static void handle_create(struct link_msg *msg, uint32_t magic)
{
	struct eh_page pg;
	const uint8_t *sub;
	uint32_t sub_len;
	uint32_t result;
	int err;

	sub = pb_get_bytes(msg->payload, msg->len, F_CREATE, &sub_len);
	parse_page(&pg, sub, sub ? sub_len : 0);
	result = check_page(&pg);
	if (result == 0) {
		err = open_or_rebuild(&pg, true);
		result = err == 0 ? 0 : err == -EINVAL ? CREATE_INVALID : CREATE_NO_MEMORY;
	}
	reply_result(msg, EH_CREATE_REPLY, magic, F_CREATE_REPLY, 1, result);
}

static void handle_rebuild(struct link_msg *msg, uint32_t magic)
{
	struct eh_page pg;
	const uint8_t *sub;
	uint32_t sub_len;
	uint32_t result = REBUILD_FAILED;

	sub = pb_get_bytes(msg->payload, msg->len, F_REBUILD, &sub_len);
	parse_page(&pg, sub, sub ? sub_len : 0);
	if (page_open() && check_page(&pg) == 0 && open_or_rebuild(&pg, false) == 0) {
		result = REBUILD_OK;
	}
	reply_result(msg, EH_REBUILD_REPLY, magic, F_REBUILD_REPLY, 1, result);
}

/* TextContainerUpgrade {1 id, 2 name, 3 offset, 4 length, 5 content}: the G2 replaces the
 * whole text with the content */
static void handle_text(struct link_msg *msg, uint32_t magic)
{
	uint32_t result = TEXT_FAILED;
	const uint8_t *sub;
	uint32_t sub_len;
	struct pb_field f;
	uint64_t id;
	int err;

	sub = pb_get_bytes(msg->payload, msg->len, F_TEXT, &sub_len);
	id = sub ? pb_get_varint(sub, sub_len, 1, 0) : UINT64_MAX;
	if (page_open() && id <= UINT8_MAX) {
		if (!pb_find(sub, sub_len, 5, &f) || f.wire != PB_WIRE_BYTES) {
			f.data = NULL;
			f.len = 0;
		}
		err = hub_set_text(SID_EVENHUB, id, (const char *)f.data, f.len);
		if (err == 0 || err == -E2BIG) {
			result = TEXT_OK;
		}
	}
	reply_result(msg, EH_TEXT_REPLY, magic, F_TEXT_REPLY, 1, result);
}

static void handle_shutdown(struct link_msg *msg, uint32_t magic)
{
	bool open = page_open();

	/* exit mode 0 closes at once; the G2 asks the user for the others, this closes too */
	reply_result(msg, EH_SHUTDOWN_REPLY, magic, F_SHUTDOWN_REPLY, 1,
		     open ? SHUTDOWN_OK : SHUTDOWN_NO_PAGE);
	if (open) {
		hub_close(SID_EVENHUB);
		stop_io();
		eh.img.session = 0;
		/* SYSTEM_EXIT, exitReason 1: the app closed it */
		push_sys(HUB_EVT_SYSTEM_EXIT, 0, 1);
	}
}

/* HeartBeatPacket: answered {15: {1 value, 2 12}} like the G2, and only with a page */
static void handle_heartbeat(struct link_msg *msg, uint32_t magic)
{
	struct pb_writer w;
	size_t mark;

	if (hub_keepalive(SID_EVENHUB) != 0) {
		return;
	}
	reply_begin(&w, EH_HEARTBEAT, magic);
	mark = pb_sub_begin(&w, F_HEARTBEAT_REPLY);
	pb_put_varint(&w, 2, EH_HEARTBEAT);
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/* AudioCtrCmd {1 on}: the microphone, for a running page */
static void handle_audio(struct link_msg *msg, uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	bool on;

	sub = pb_get_bytes(msg->payload, msg->len, F_AUDIO, &sub_len);
	on = sub != NULL && pb_get_varint(sub, sub_len, 1, 0) != 0;
	if (!page_open()) {
		on = false;
	} else if (on) {
		mic_acquire(SID_EVENHUB);
	} else {
		mic_release(SID_EVENHUB);
	}
	reply_result(msg, EH_AUDIO_REPLY, magic, F_AUDIO_REPLY, 1, on);
}

/* IMU_CtrlCmd {1 on, 2 reportFreq}: the head's attitude reported as system events */
static void handle_imu(struct link_msg *msg, uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	bool on;

	sub = pb_get_bytes(msg->payload, msg->len, F_IMU, &sub_len);
	on = sub != NULL && pb_get_varint(sub, sub_len, 1, 0) != 0 && page_open();
	if (on) {
		eh.imu_ms = CLAMP(pb_get_varint(sub, sub_len, 2, 500), IMU_MIN_MS, IMU_MAX_MS);
		eh.imu_next_ms = k_uptime_get() + eh.imu_ms;
		atomic_set(&eh.imu_on, 1);
		k_timer_start(&eh.imu_timer, K_MSEC(eh.imu_ms), K_MSEC(eh.imu_ms));
	} else if (atomic_cas(&eh.imu_on, 1, 0)) {
		k_timer_stop(&eh.imu_timer);
	}
	reply_result(msg, EH_IMU_REPLY, magic, F_IMU_REPLY, 1, on);
}

/* ---- image raw data ---- */

/* the BMP's header, all in fragment 0: 4 bits a pixel, no compression, a 16-colour palette */
static bool bmp_header(const uint8_t *d, uint32_t len)
{
	uint32_t info, off, colors, w;
	int32_t h;

	if (len < 54 || d[0] != 'B' || d[1] != 'M') {
		return false;
	}
	off = sys_get_le32(&d[10]);
	info = sys_get_le32(&d[14]);
	w = sys_get_le32(&d[18]);
	h = (int32_t)sys_get_le32(&d[22]);
	colors = sys_get_le32(&d[46]);
	colors = colors ? colors : 16;
	if (sys_get_le16(&d[28]) != 4 || sys_get_le32(&d[30]) != 0 || colors > 16 || off > len ||
	    14 + info + 4 * colors > off || w == 0 || w > HUB_IMAGE_MAX_W || h == 0 ||
	    h < -HUB_IMAGE_MAX_H || h > HUB_IMAGE_MAX_H) {
		return false;
	}
	eh.img.w = w;
	eh.img.h = h < 0 ? -h : h;
	eh.img.top_down = h < 0;
	eh.img.pixels = off;
	eh.img.src_stride = (w * 4 + 31) / 32 * 4;
	eh.img.dst_stride = (w + 1) / 2;
	memset(eh.img.grey, 0, sizeof(eh.img.grey));
	for (uint32_t i = 0; i < colors; i++) {
		const uint8_t *bgr = &d[14 + info + 4 * i];

		eh.img.grey[i] = (bgr[2] * 77 + bgr[1] * 150 + bgr[0] * 29) >> 12;
	}
	return hub_image_begin(SID_EVENHUB, eh.img.id, eh.img.w, eh.img.h) == 0;
}

/* pixels of a fragment that starts at file offset `at`, converted to grey, row by row */
static void bmp_pixels(const uint8_t *d, uint32_t len, uint32_t at)
{
	uint8_t row[HUB_IMAGE_MAX_W / 2];

	for (uint32_t i = 0; i < len;) {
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

/*
 * ImageRawDataUpdate {1 id, 2 name, 3 MapSessionId, 4 MapTotalSize, 5 CompressMode,
 * 6 MapFragmentIndex, 7 MapFragmentPacketSize, 8 MapRawData}: fragments of a session from
 * index 0 on, each answered with the request's fields and a result; the last one shows the
 * picture. Only uncompressed BMPs (CompressMode 0) are taken.
 */
static uint32_t image_fragment(const uint8_t *m, uint32_t len)
{
	uint32_t session = pb_get_varint(m, len, 3, 0);
	uint32_t total = pb_get_varint(m, len, 4, 0);
	uint32_t compress = pb_get_varint(m, len, 5, 0);
	uint32_t index = pb_get_varint(m, len, 6, 0);
	uint64_t id = pb_get_varint(m, len, 1, 0);
	uint32_t data_len;
	const uint8_t *data = pb_get_bytes(m, len, 8, &data_len);
	char name[2];

	if (!page_open() || id > UINT8_MAX || data == NULL ||
	    hub_get_name(SID_EVENHUB, id, name, sizeof(name)) < 0) {
		return IMAGE_FAILED;
	}
	if (index == 0) { /* a new transfer, replacing an unfinished one */
		eh.img.session = session;
		eh.img.total = total;
		eh.img.compress = compress;
		eh.img.received = 0;
		eh.img.id = id;
		eh.img.ok = compress == 0 && data_len <= total && bmp_header(data, data_len);
	} else if (eh.img.session == 0 || session != eh.img.session || id != eh.img.id ||
		   index != eh.img.index + 1 || total != eh.img.total ||
		   compress != eh.img.compress || eh.img.received + data_len > total) {
		eh.img.session = 0;
		return IMAGE_FAILED;
	}
	if (!eh.img.ok) {
		eh.img.session = 0;
		return IMAGE_FAILED;
	}
	eh.img.index = index;
	bmp_pixels(data, data_len, eh.img.received);
	eh.img.received += data_len;
	if (eh.img.received == eh.img.total) {
		eh.img.session = 0;
		if (hub_image_end(SID_EVENHUB, eh.img.id) != 0) {
			return IMAGE_FAILED;
		}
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
	result = sub ? image_fragment(sub, sub_len) : IMAGE_FAILED;
	/* ResponseImageRawDataCmd: the request's fields 1..7 and the result */
	reply_begin(&w, EH_IMAGE_REPLY, magic);
	mark = pb_sub_begin(&w, F_IMAGE_REPLY);
	pb_reader_init(&r, sub, sub ? sub_len : 0);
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
		handle_heartbeat(msg, magic);
		break;
	case EH_AUDIO:
		handle_audio(msg, magic);
		break;
	case EH_IMU:
		handle_imu(msg, magic);
		break;
	default:
		link_ack(msg, FRAME_STATUS_OK);
		break;
	}
}

static void evenhub_init(void)
{
	k_timer_init(&eh.imu_timer, imu_timer_fn, NULL);
}

G2_SERVICE_DEFINE(evenhub, .sid = SID_EVENHUB, .handle = handle_evenhub, .tick = evenhub_tick,
		  .init = evenhub_init);
