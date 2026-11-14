/*
 * Phone protocol: content services mapped onto the G1 features.
 *
 * Dashboard (0x01), menu (0x03), notification (0x04) with the file service
 * (0xC4/0xC5) that carries notification and whitelist JSON, translate (0x05),
 * teleprompter (0x06), Even AI (0x07) with the microphone stream, navigation
 * (0x08), quicklist (0x0C), app sync (0x0D), EvenHub pages (0xE0), and the
 * services the G1 has no equivalent for, which are acknowledged only.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/ble/internal.h"
#include "comm/ble/proto.h"
#include "system/clock.h"

/* G1 packet limits */
#define G1_PKT_MAX      0x300
#define G1_TEXT_CHUNK   180
#define G1_TEXT_MAX     0x200
#define G1_SUBCMD_CHUNK 200

/* G1 text page status bytes (0x4e): kind in the high nibble, bit 0 = new content */
#define G1_TEXT_AI_STREAMING 0x31
#define G1_TEXT_AI_COMPLETE  0x41
#define G1_TEXT_MANUAL_PAGE  0x51

/* which phone app the glasses currently run, for app sync and exit events */
enum app_id {
	APP_NONE = 0,
	APP_TRANSLATE = SID_TRANSLATE,
	APP_TELEPROMPTER = SID_TELEPROMPTER,
	APP_EVEN_AI = SID_EVEN_AI,
	APP_NAVIGATION = SID_NAVIGATION,
	APP_EVENHUB = SID_EVENHUB,
};

static struct {
	enum app_id app;
	/* Even AI */
	char ai_text[G1_TEXT_MAX + 1];
	uint16_t ai_len;
	/* teleprompter */
	uint32_t tp_page;
	uint32_t tp_total_pages;
	uint8_t tp_mode;
	uint8_t tp_countdown;
	bool tp_started;
	/* navigation */
	bool nav_running;
	/* EvenHub */
	bool hub_page_shown;
	/* a text page sent to a closed screen is repeated once the screen is open */
	char page_text[G1_TEXT_MAX + 1];
	uint16_t page_len;
	uint8_t page_status;
	bool page_resend;
	bool page_mirrored; /* it came from the master, not from this lens's phone */
	/* dashboard content assembled from one-item-per-message pushes */
	struct {
		uint8_t count;
		char title[41];
		char time[21];
		char location[41];
	} sched[8];
	uint8_t sched_count;
	struct {
		char code[0x20];
		char name[0x40];
		char price[0x10];
		char rate[0x10];
		uint8_t trend;
	} stock[4];
	uint8_t stock_count;
} st;

static uint8_t pkt[G1_PKT_MAX];
static uint8_t g1_seq;
static struct k_timer page_timer;
static volatile bool page_timer_fired;
#define PAGE_RESEND_MS 400
/* scratch for message bodies and text, used by one handler at a time */
#define SCRATCH_SIZE   1100
static uint8_t scratch[SCRATCH_SIZE];
static char *const scratch_text = (char *)scratch;

/* ---- file service (EFS) receive state ---- */
#define EFS_FILE_MAX 0x4000
#define EFS_META_LEN 92

enum efs_type {
	EFS_TYPE_WHITELIST = 0,
	EFS_TYPE_NOTIFICATION = 1,
};

enum efs_status {
	EFS_OK = 0,
	EFS_REJECTED = 1,
	EFS_CRC = 2,
	EFS_IO = 3,
	EFS_NO_RESOURCES = 5,
	EFS_CHECK_FAILED = 6,
};

static struct {
	uint8_t *buf;
	uint32_t type;
	uint32_t length;
	uint32_t crc;
	uint32_t received;
	bool active;
} efs;

/* ---- G1 packet helpers ---- */

static uint8_t next_g1_seq(void)
{
	g1_seq++;
	if (g1_seq == 0) {
		g1_seq = 1;
	}
	return g1_seq;
}

static uint8_t g1_send(struct ble_context *ctx, uint16_t len)
{
	return g1_cmd(ctx, pkt, len, NULL, NULL);
}

/* [cmd, u16 len, seq, sub, u16 total, u16 idx] header of the chunked G1 commands */
static void put_chunk_hdr(uint8_t cmd, uint8_t sub, uint16_t total, uint16_t idx)
{
	pkt[0] = cmd;
	pkt[3] = next_g1_seq();
	pkt[4] = sub;
	pkt[5] = (uint8_t)total;
	pkt[6] = (uint8_t)(total >> 8);
	pkt[7] = (uint8_t)idx;
	pkt[8] = (uint8_t)(idx >> 8);
}

static void set_pkt_len(uint16_t len)
{
	pkt[1] = (uint8_t)len;
	pkt[2] = (uint8_t)(len >> 8);
}

/* Sends a chunked sub-command whose payload starts at byte 9. */
static void g1_send_chunked(struct ble_context *ctx, uint8_t cmd, uint8_t sub,
			    const uint8_t *payload, uint16_t len)
{
	uint16_t total = (len + G1_SUBCMD_CHUNK - 1) / G1_SUBCMD_CHUNK;
	uint8_t seq = next_g1_seq();

	if (total == 0) {
		total = 1;
	}
	for (uint16_t idx = 1; idx <= total; idx++) {
		uint16_t off = (idx - 1) * G1_SUBCMD_CHUNK;
		uint16_t n = len - off < G1_SUBCMD_CHUNK ? len - off : G1_SUBCMD_CHUNK;

		put_chunk_hdr(cmd, sub, total, idx);
		pkt[3] = seq;
		memcpy(&pkt[9], payload + off, n);
		set_pkt_len(9 + n);
		g1_send(ctx, 9 + n);
	}
}

/* Text stream commands 0x0d / 0x0f / 0x4e: [cmd, seq, total, idx, status, char_pos BE, (scroll,
 * pages), text] */
static void g1_text_stream(struct ble_context *ctx, uint8_t cmd, uint8_t status, const char *text,
			   uint16_t len, uint8_t scroll_pct, uint8_t pages)
{
	uint8_t hdr = cmd == BLE_CMD_TEXT_SET ? 9 : 7;
	uint8_t total = (uint8_t)((len + G1_TEXT_CHUNK - 1) / G1_TEXT_CHUNK);
	uint8_t seq = next_g1_seq();

	if (len > G1_TEXT_MAX) {
		len = G1_TEXT_MAX;
	}
	if (total == 0) {
		total = 1;
	}
	/* the text screen draws its "listening" prompt when it opens and the text on the
	 * next update, so a page sent to a closed screen is repeated a little later */
	if (cmd == BLE_CMD_TEXT_SET && get_dashboard_state()->dash_buf->type <= 6) {
		memcpy(st.page_text, text, len);
		st.page_len = len;
		st.page_status = status;
		st.page_resend = true;
		st.page_mirrored = link_mirrored();
		page_timer_fired = false;
		k_timer_start(&page_timer, K_MSEC(PAGE_RESEND_MS), K_NO_WAIT);
	}
	for (uint8_t idx = 0; idx < total; idx++) {
		uint16_t off = idx * G1_TEXT_CHUNK;
		uint16_t n = len - off < G1_TEXT_CHUNK ? len - off : G1_TEXT_CHUNK;

		pkt[0] = cmd;
		pkt[1] = seq;
		pkt[2] = total;
		pkt[3] = idx;
		pkt[4] = status;
		pkt[5] = 0;
		pkt[6] = 0;
		if (hdr == 9) {
			pkt[7] = scroll_pct;
			pkt[8] = pages;
		}
		memcpy(&pkt[hdr], text + off, n);
		g1_send(ctx, hdr + n);
	}
}

/* Copies a protobuf string field into a fixed C buffer. */
static void field_string(const uint8_t *msg, uint32_t len, uint32_t num, char *out, size_t size)
{
	pb_get_string(msg, len, num, out, size);
}

/* Appends a [tag, len, bytes] TLV with a one-byte length. */
static uint16_t put_tlv(uint8_t *dst, uint8_t tag, const char *s, uint8_t max)
{
	uint8_t n = (uint8_t)strlen(s);

	if (n > max) {
		n = max;
	}
	dst[0] = tag;
	dst[1] = n;
	memcpy(&dst[2], s, n);
	return 2 + n;
}

static void exit_running_app(struct ble_context *ctx)
{
	g1_simple(ctx, BLE_CMD_BITMAP_HIDE, 0, 0, 0, 0, 0);
	st.app = APP_NONE;
}

/* One G1 app runs at a time: leaving the current one before another starts. */
static void switch_app(struct ble_context *ctx, enum app_id app)
{
	if (st.app != APP_NONE && st.app != app) {
		exit_running_app(ctx);
		st.hub_page_shown = false;
		st.tp_started = false;
		st.nav_running = false;
	}
	st.app = app;
}

static void mic(struct ble_context *ctx, bool on)
{
	g1_simple(ctx, BLE_CMD_MICROPHONE_SET, 1, on ? 1 : 0, 0, 0, 0);
}

/* ---- 0x01 dashboard ---- */

enum dash_cmd {
	DASH_RESPOND = 1,
	DASH_RECEIVE = 2,
	DASH_REQUEST_NEWS_INFO_V2 = 5,
	DASH_APP_REQUEST_NEWS_INFO = 7,
	DASH_APP_SEND_NEWS_DATA = 9,
	DASH_APP_CLEAR_ALL = 13,
};

#define G1_NEWS_SLOTS 4

static void send_calendar(struct ble_context *ctx)
{
	uint8_t *body = scratch;
	uint16_t n = 4;

	body[0] = 0; /* display mode */
	body[1] = 1; /* area */
	body[2] = 3; /* list of events */
	body[3] = st.sched_count;
	for (uint8_t i = 0; i < st.sched_count; i++) {
		n += put_tlv(&body[n], 1, st.sched[i].title, 0x40);
		n += put_tlv(&body[n], 2, st.sched[i].time, 0x20);
		n += put_tlv(&body[n], 3, st.sched[i].location, 0x40);
	}
	g1_send_chunked(ctx, BLE_CMD_DASHBOARD_SET, DASHBOARD_SUB_PANE_CALENDAR, body, n);
}

static void send_stocks(struct ble_context *ctx)
{
	uint8_t *body = scratch;
	uint16_t n = 5;

	body[0] = 0;
	body[1] = 2;
	body[2] = 2; /* items */
	body[3] = st.stock_count;
	body[4] = 1; /* add */
	for (uint8_t i = 0; i < st.stock_count; i++) {
		n += put_tlv(&body[n], 1, st.stock[i].code, 0x1f);
		n += put_tlv(&body[n], 2, st.stock[i].name, 0x3f);
		n += put_tlv(&body[n], 3, st.stock[i].price, 0x0f);
		n += put_tlv(&body[n], 4, "", 0x0f);
		n += put_tlv(&body[n], 5, st.stock[i].rate, 0x0f);
		body[n++] = 6;
		body[n++] = 1;
		body[n++] = st.stock[i].trend;
	}
	g1_send_chunked(ctx, BLE_CMD_DASHBOARD_SET, DASHBOARD_SUB_PANE_STOCK, body, n);
}

static void send_news_item(struct ble_context *ctx, uint8_t slot, const char *source,
			   const char *text)
{
	uint8_t *body = scratch;
	uint16_t n = 5;
	uint16_t tlen = strlen(text);

	if (tlen > 0x117) {
		tlen = 0x117;
	}
	body[0] = 0;
	body[1] = 3;
	body[2] = 2; /* item */
	body[3] = slot + 1;
	body[4] = 1; /* add */
	n += put_tlv(&body[n], 1, source, 0x3f);
	body[n++] = 2;
	body[n++] = (uint8_t)tlen;
	body[n++] = (uint8_t)(tlen >> 8);
	memcpy(&body[n], text, tlen);
	n += tlen;
	g1_send_chunked(ctx, BLE_CMD_DASHBOARD_SET, DASHBOARD_SUB_PANE_NEWS, body, n);
}

/* float (fixed32) protobuf field as a C float, or dflt */
static float field_float(const uint8_t *msg, uint32_t len, uint32_t num, float dflt)
{
	struct pb_field f;
	float v;
	uint32_t bits;

	if (!pb_find(msg, len, num, &f) || f.wire != PB_WIRE_FIXED32) {
		return dflt;
	}
	bits = (uint32_t)f.varint;
	memcpy(&v, &bits, sizeof(v));
	return v;
}

static void handle_dashboard(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub, *content, *widget, *item;
	uint32_t sub_len, content_len, widget_len, item_len;
	size_t mark;

	switch (cmd) {
	case DASH_RECEIVE: {
		uint32_t pkg;

		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		pkg = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		/* display setting: time and temperature formats */
		item = pb_get_bytes(sub, sub_len, 2, &item_len);
		if (item != NULL) {
			struct pb_field f;
			int half = -1, fahrenheit = -1;

			if (pb_find(item, item_len, 6, &f)) {
				half = f.varint != 0;
			}
			if (pb_find(item, item_len, 7, &f)) {
				fahrenheit = f.varint == 2;
			}
			services_set_display_units(ctx, half, fahrenheit);
		}
		content = pb_get_bytes(sub, sub_len, 3, &content_len);
		/* weather: content.status.weather {1 temperature f32 C, 2 unit, 3 type} */
		item = pb_get_bytes(content, content_len, 1, &item_len);
		item = pb_get_bytes(item, item_len, 1, &item_len);
		if (item != NULL) {
			float t = field_float(item, item_len, 1, 0.0f);

			services_set_weather(ctx, (uint8_t)pb_get_varint(item, item_len, 3, 0),
					     (int)(t + (t < 0 ? -0.5f : 0.5f)));
		}
		widget = pb_get_bytes(content, content_len, 2, &widget_len);
		/* schedule: {1 total, 2 index, 3 {2 title, 3 location, 4 time}} one event per
		 * message */
		item = pb_get_bytes(widget, widget_len, 3, &item_len);
		if (item != NULL) {
			uint32_t total = (uint32_t)pb_get_varint(item, item_len, 1, 0);
			uint32_t idx = (uint32_t)pb_get_varint(item, item_len, 2, 0);
			const uint8_t *ev;
			uint32_t ev_len;

			if (idx == 0) {
				st.sched_count = 0;
			}
			ev = pb_get_bytes(item, item_len, 3, &ev_len);
			if (ev != NULL && idx < ARRAY_SIZE(st.sched) &&
			    st.sched_count < ARRAY_SIZE(st.sched)) {
				field_string(ev, ev_len, 2, st.sched[st.sched_count].title,
					     sizeof(st.sched[0].title));
				field_string(ev, ev_len, 3, st.sched[st.sched_count].location,
					     sizeof(st.sched[0].location));
				field_string(ev, ev_len, 4, st.sched[st.sched_count].time,
					     sizeof(st.sched[0].time));
				st.sched_count++;
			}
			if (total == 0 || idx + 1 >= total ||
			    st.sched_count == ARRAY_SIZE(st.sched)) {
				send_calendar(ctx);
			}
		}
		/* stocks: {1 total, 2 index, 3 {1 code, 4 changePercent f32, 5 price f32, 6 name,
		 * 13 trend}} */
		item = pb_get_bytes(widget, widget_len, 2, &item_len);
		if (item != NULL) {
			uint32_t total = (uint32_t)pb_get_varint(item, item_len, 1, 0);
			uint32_t idx = (uint32_t)pb_get_varint(item, item_len, 2, 0);
			const uint8_t *s;
			uint32_t s_len;

			if (idx == 0) {
				st.stock_count = 0;
			}
			s = pb_get_bytes(item, item_len, 3, &s_len);
			if (s != NULL && st.stock_count < ARRAY_SIZE(st.stock)) {
				float price = field_float(s, s_len, 5, 0.0f);
				float rate = field_float(s, s_len, 4, 0.0f);
				uint8_t i = st.stock_count++;

				field_string(s, s_len, 1, st.stock[i].code,
					     sizeof(st.stock[0].code));
				field_string(s, s_len, 6, st.stock[i].name,
					     sizeof(st.stock[0].name));
				snprintf(st.stock[i].price, sizeof(st.stock[0].price), "%.2f",
					 (double)price);
				snprintf(st.stock[i].rate, sizeof(st.stock[0].rate), "%+.2f%%",
					 (double)rate);
				st.stock[i].trend = (uint8_t)pb_get_varint(s, s_len, 13, 0);
			}
			if (total == 0 || idx + 1 >= total ||
			    st.stock_count == ARRAY_SIZE(st.stock)) {
				send_stocks(ctx);
			}
		}
		/* news in this message (V2) is not accepted by the G2 either; V3 uses cmd 9 */
		reply_begin(&w, DASH_RESPOND, magic);
		mark = pb_sub_begin(&w, 3);
		if (pkg != 0) {
			pb_put_varint(&w, 1, pkg);
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case DASH_REQUEST_NEWS_INFO_V2:
		reply_begin(&w, 6, magic);
		mark = pb_sub_begin(&w, 8);
		pb_put_varint(&w, 1, G1_NEWS_SLOTS);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case DASH_APP_REQUEST_NEWS_INFO:
		reply_begin(&w, 8, magic);
		mark = pb_sub_begin(&w, 10);
		pb_put_varint(&w, 1, G1_NEWS_SLOTS);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case DASH_APP_SEND_NEWS_DATA: {
		/* {1 sessionId, 2 status, 3 total, 4 index, 5 newsId, 6 title, 7 time, 8 source, 9
		 * content} */
		char *text = scratch_text;
		char source[0x40];
		char title[0x80];
		uint32_t slot;
		size_t n;

		sub = pb_get_bytes(msg->payload, msg->len, 11, &sub_len);
		slot = (uint32_t)pb_get_varint(sub, sub_len, 5, 0);
		field_string(sub, sub_len, 6, title, sizeof(title));
		field_string(sub, sub_len, 8, source, sizeof(source));
		n = strlen(title);
		memcpy(text, title, n);
		if (n < 0x118 - 2) {
			text[n++] = '\n';
			n += pb_get_string(sub, sub_len, 9, &text[n], 0x118 - n);
		}
		text[n] = '\0';
		if (slot < G1_NEWS_SLOTS) {
			send_news_item(ctx, (uint8_t)slot, source, text);
		}
		reply_begin(&w, 10, magic);
		mark = pb_sub_begin(&w, 12);
		for (uint32_t f = 1; f <= 4; f++) {
			uint64_t v = pb_get_varint(sub, sub_len, f, 0);

			if (v) {
				pb_put_varint(&w, f, v);
			}
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case DASH_APP_CLEAR_ALL:
		reply_begin(&w, 14, magic);
		pb_put_bytes(&w, 16, NULL, 0);
		reply_send(msg, &w);
		break;
	default:
		reply_begin(&w, DASH_RESPOND, magic);
		pb_put_bytes(&w, 3, NULL, 0);
		reply_send(msg, &w);
		break;
	}
}

/* ---- 0x03 menu ---- */

static void handle_menu(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;

	/* the G1 has no on-glasses app menu; the list is accepted */
	reply_begin(&w, 1, magic);
	pb_put_bytes(&w, 4, NULL, 0);
	reply_send(msg, &w);
}

/* ---- 0x04 notification + file service ---- */

static void handle_notification(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;

	switch (cmd) {
	case 1: {
		/* control {1 notifEnable, 2 autoDisplay, 3 displayTime s, 5 doNotDisturb} */
		struct pb_field f;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		if (pb_find(sub, sub_len, 1, &f)) {
			g1_simple(ctx, BLE_CMD_NOTIFY_EN, 1, f.varint != 0, 0, 0, 0);
		}
		{
			uint8_t mode = (uint8_t)pb_get_varint(sub, sub_len, 2, 0);
			uint8_t stay = (uint8_t)pb_get_varint(sub, sub_len, 3, 5);

			g1_simple(ctx, BLE_CMD_NOTIF_AUTO_DISPLAY_SET, 2, mode, stay, 0, 0);
		}
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 3, sub, sub_len);
		reply_send(msg, &w);
		break;
	}
	case 4:
		/* whitelist check: answer "differs" so the app uploads its whitelist file */
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 7);
		pb_put_varint(&w, 1, 3);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	default:
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, cmd == 3 ? 6 : 3, NULL, 0);
		reply_send(msg, &w);
		break;
	}
}

/* CRC-32C, MSB-first, init 0, no final xor (check value 0xc052a8c8 for "123456789") */
static uint32_t crc32c_msb(const uint8_t *data, size_t len)
{
	uint32_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i] << 24;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x1edc6f41u : crc << 1;
		}
	}
	return crc;
}

static void efs_reset(void)
{
	if (efs.buf != NULL) {
		k_free(efs.buf);
	}
	memset(&efs, 0, sizeof(efs));
}

static void efs_reply(const struct link_msg *req, uint8_t cid, uint8_t status)
{
	uint8_t rsp[2] = {cid, status};

	link_reply(req, rsp, sizeof(rsp));
}

/* Replaces the JSON root key the phone app uses with the one the G1 parser expects. */
static void rename_json_root(char *json, size_t *len, const char *from, const char *to)
{
	char *at = strstr(json, from);
	size_t flen = strlen(from), tlen = strlen(to);

	if (at == NULL || tlen > flen) {
		return;
	}
	memmove(at + tlen, at + flen, *len - (at - json) - flen + 1);
	memcpy(at, to, tlen);
	*len -= flen - tlen;
}

/* A complete file arrived: hand it to the G1 whitelist or notification parser. */
static void efs_deliver(struct ble_context *ctx)
{
	char *json = (char *)efs.buf;
	size_t len = efs.length;
	uint8_t total, idx;

	json[len] = '\0';
	switch (efs.type) {
	case EFS_TYPE_WHITELIST:
		/* 0x04 chunks: [cmd, total, idx, json] with 0-based idx */
		total = (uint8_t)((len + G1_TEXT_CHUNK - 1) / G1_TEXT_CHUNK);
		for (idx = 0; idx < total; idx++) {
			size_t off = idx * G1_TEXT_CHUNK;
			size_t n = len - off < G1_TEXT_CHUNK ? len - off : G1_TEXT_CHUNK;

			pkt[0] = BLE_CMD_NOTIFI_WHITELIST_SET;
			pkt[1] = total;
			pkt[2] = idx;
			memcpy(&pkt[3], json + off, n);
			g1_send(ctx, 3 + n);
		}
		break;
	case EFS_TYPE_NOTIFICATION: {
		/* 0x4b chunks: [cmd, msg_id, total, idx, json] */
		uint8_t msg_id = next_g1_seq();

		rename_json_root(json, &len, "android_notification", "ncs_notification");
		total = (uint8_t)((len + G1_TEXT_CHUNK - 1) / G1_TEXT_CHUNK);
		for (idx = 0; idx < total; idx++) {
			size_t off = idx * G1_TEXT_CHUNK;
			size_t n = len - off < G1_TEXT_CHUNK ? len - off : G1_TEXT_CHUNK;

			pkt[0] = BLE_CMD_NOTIFICATION_SEND;
			pkt[1] = msg_id;
			pkt[2] = total;
			pkt[3] = idx;
			memcpy(&pkt[4], json + off, n);
			g1_send(ctx, 4 + n);
		}
		break;
	}
	default:
		G1_LOG_ERR("phone efs: file type %u not supported\n", efs.type);
		break;
	}
}

static void handle_file_cmd(struct ble_context *ctx, struct link_msg *msg)
{
	uint8_t cid;

	if (msg->len < 1) {
		return;
	}
	cid = msg->payload[0];
	switch (cid) {
	case 0: {
		/* START: [0] + {u32 fileType, u32 length, u32 crc32c, char path[80]} */
		uint32_t v[3];

		if (msg->len < 1 + EFS_META_LEN) {
			efs_reply(msg, cid, EFS_REJECTED);
			return;
		}
		memcpy(v, &msg->payload[1], sizeof(v));
		efs_reset();
		if (v[0] != EFS_TYPE_WHITELIST && v[0] != EFS_TYPE_NOTIFICATION) {
			efs_reply(msg, cid, EFS_REJECTED);
			return;
		}
		if (v[1] == 0 || v[1] > EFS_FILE_MAX) {
			efs_reply(msg, cid, EFS_NO_RESOURCES);
			return;
		}
		efs.buf = k_malloc(v[1] + 1);
		if (efs.buf == NULL) {
			efs_reply(msg, cid, EFS_NO_RESOURCES);
			return;
		}
		efs.type = v[0];
		efs.length = v[1];
		efs.crc = v[2];
		efs.active = true;
		efs_reply(msg, cid, EFS_OK);
		break;
	}
	case 1:
		/* DATA prefix: the block follows on the data service id; not acknowledged */
		break;
	case 2:
		/* RESULT_CHECK */
		if (!efs.active || efs.received != efs.length ||
		    crc32c_msb(efs.buf, efs.length) != efs.crc) {
			efs_reply(msg, cid, EFS_CHECK_FAILED);
			efs_reset();
			return;
		}
		efs_reply(msg, cid, EFS_OK);
		efs_deliver(ctx);
		efs_reset();
		break;
	default:
		efs_reply(msg, cid, EFS_REJECTED);
		break;
	}
}

static void handle_file_data(struct ble_context *ctx, struct link_msg *msg)
{
	if (!efs.active) {
		efs_reply(msg, 1, EFS_REJECTED);
		return;
	}
	if (efs.received + msg->len > efs.length) {
		efs_reply(msg, 1, EFS_CHECK_FAILED);
		return;
	}
	memcpy(efs.buf + efs.received, msg->payload, msg->len);
	efs.received += msg->len;
	/* the reply travels on the command service id */
	{
		struct link_msg hdr = *msg;

		hdr.sid = SID_FILE_CMD;
		efs_reply(&hdr, 1, EFS_OK);
	}
}

/* ---- 0x05 translate ---- */

#define G1_TRANSLATE_STATUS 0x31

static void translate_notify(uint32_t ctrl)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, 0xa1, link_next_seq());
	mark = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, ctrl);
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_TRANSLATE, w.buf, w.len);
	}
}

static void handle_translate(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	uint32_t err = 0;

	switch (cmd) {
	case 1: {
		/* CTRL {1 cmd (1 OPEN, 2 CLOSE, 3 PAUSE, 4 RESUME), 2 languagePair "EN>ES"} */
		uint32_t ctrl;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		ctrl = (uint32_t)pb_get_varint(sub, sub_len, 1, 1);
		switch (ctrl) {
		case 1:
			switch_app(ctx, APP_TRANSLATE);
			g1_simple(ctx, BLE_CMD_TRANSLATE_CONTROL, 3, 0, 1, 2, 0);
			mic(ctx, true);
			break;
		case 2:
			g1_simple(ctx, BLE_CMD_TRANSLATE_CONTROL, 3, 1, 0, 0, 0);
			mic(ctx, false);
			exit_running_app(ctx);
			break;
		case 3:
		case 4:
			g1_simple(ctx, BLE_CMD_TRANSLATE_CONTROL, 3, ctrl == 3, 0, 0, 0);
			break;
		default:
			err = RESULT_NOT_SUPPORT;
			break;
		}
		reply_result(msg, 0xa2, magic, 7, 1, err);
		if (err == 0) {
			translate_notify(ctrl);
		}
		break;
	}
	case 2: {
		/* RESULT {1 srcText, 2 dstText, 4 endFlag} */
		char *text = scratch_text;
		size_t n;

		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		n = pb_get_string(sub, sub_len, 1, text, G1_TEXT_MAX + 1);
		if (n) {
			g1_text_stream(ctx, BLE_CMD_TRANSLATE_SRC_TEXT, G1_TRANSLATE_STATUS, text,
				       n, 0, 0);
		}
		n = pb_get_string(sub, sub_len, 2, text, G1_TEXT_MAX + 1);
		if (n) {
			g1_text_stream(ctx, BLE_CMD_TRANSLATE_DST_TEXT, G1_TRANSLATE_STATUS, text,
				       n, 0, 0);
		}
		reply_result(msg, 0xa2, magic, 7, 1, 0);
		break;
	}
	case 255:
		/* heartbeat */
		reply_sub(msg, cmd, magic, 8, NULL, 0);
		break;
	default:
		reply_result(msg, 0xa2, magic, 7, 1, RESULT_NOT_SUPPORT);
		break;
	}
}

/* ---- 0x06 teleprompter ---- */

enum tp_cmd {
	TP_CONTROL = 1,
	TP_FILE_LIST = 2,
	TP_PAGE_DATA = 3,
	TP_PAGE_AI_SYNC = 4,
	TP_STATUS_NOTIFY = 0xa1,
	TP_PAGE_DATA_REQUEST = 0xa4,
	TP_COMM_RESP = 0xa6,
	TP_HEARTBEAT = 255,
};

static void tp_comm_resp(const struct link_msg *msg, uint32_t magic, uint32_t err)
{
	reply_result(msg, TP_COMM_RESP, magic, 12, 1, err);
}

static void tp_request_page(uint32_t page)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, TP_PAGE_DATA_REQUEST, link_next_seq());
	mark = pb_sub_begin(&w, 10);
	pb_put_varint(&w, 1, page);
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_TELEPROMPTER, w.buf, w.len);
	}
}

static void tp_status_notify(uint32_t ctrl)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, TP_STATUS_NOTIFY, link_next_seq());
	mark = pb_sub_begin(&w, 7);
	pb_put_varint(&w, 1, ctrl);
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_TELEPROMPTER, w.buf, w.len);
	}
}

/* G1 teleprompter text: sub 1 (first page) or sub 3 (update), text then an 8-byte timestamp */
static void tp_show_text(struct ble_context *ctx, const char *text, uint16_t len)
{
	uint16_t n = 0;
	int64_t ts = 0;

	if (len > G1_TEXT_MAX) {
		len = G1_TEXT_MAX;
	}
	get_wall_clock_ms(&ts);
	if (!st.tp_started) {
		put_chunk_hdr(BLE_CMD_TELEPROMPTER_INFO, 1, 1, 1);
		pkt[9] = st.tp_countdown;
		pkt[10] = st.tp_mode;
		pkt[11] = 0; /* scroll percent */
		n = 12;
	} else {
		put_chunk_hdr(BLE_CMD_TELEPROMPTER_INFO, 3, 1, 1);
		pkt[9] = 0;  /* scroll percent */
		pkt[10] = 0; /* mark position */
		pkt[11] = 0;
		n = 12;
	}
	memcpy(&pkt[n], text, len);
	n += len;
	memcpy(&pkt[n], &ts, sizeof(ts));
	n += sizeof(ts);
	set_pkt_len(n);
	g1_send(ctx, n);
	st.tp_started = true;
	st.app = APP_TELEPROMPTER;
}

static void tp_close(struct ble_context *ctx)
{
	if (st.tp_started) {
		put_chunk_hdr(BLE_CMD_TELEPROMPTER_INFO, 5, 0, 0);
		pkt[5] = 0;
		set_pkt_len(6);
		g1_send(ctx, 6);
	}
	st.tp_started = false;
	if (st.app == APP_TELEPROMPTER) {
		st.app = APP_NONE;
	}
}

static void handle_teleprompter(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;

	switch (cmd) {
	case TP_CONTROL: {
		/* {1 cmd (1 START, 2 PAUSE, 3 RESUME, 4 CLOSE), 2 setting{1 mode, 2 startPage, 4
		 * totalPages, 8 countdown}} */
		uint32_t ctrl;
		const uint8_t *set;
		uint32_t set_len;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		ctrl = (uint32_t)pb_get_varint(sub, sub_len, 1, 1);
		set = pb_get_bytes(sub, sub_len, 2, &set_len);
		switch (ctrl) {
		case 1:
			switch_app(ctx, APP_TELEPROMPTER);
			st.tp_started = false;
			st.tp_mode = (uint8_t)pb_get_varint(set, set_len, 1, 1);
			st.tp_page = (uint32_t)pb_get_varint(set, set_len, 2, 0);
			st.tp_total_pages = (uint32_t)pb_get_varint(set, set_len, 4, 1);
			st.tp_countdown = (uint8_t)pb_get_varint(set, set_len, 8, 0);
			tp_comm_resp(msg, magic, 0);
			tp_request_page(st.tp_page);
			return;
		case 2:
		case 3: {
			int64_t ts = 0;
			uint32_t counter = 0;

			get_wall_clock_ms(&ts);
			put_chunk_hdr(BLE_CMD_TELEPROMPTER_SUSPEND, 6, 0, 0);
			pkt[5] = ctrl == 2;
			memcpy(&pkt[6], &ts, sizeof(ts));
			memcpy(&pkt[14], &counter, sizeof(counter));
			set_pkt_len(18);
			g1_send(ctx, 18);
			break;
		}
		case 4:
			tp_close(ctx);
			break;
		default:
			break;
		}
		tp_comm_resp(msg, magic, 0);
		break;
	}
	case TP_PAGE_DATA: {
		/* {1 pageId, 2 lineCount, 3 text} */
		char *text = scratch_text;
		size_t n;

		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		st.tp_page = (uint32_t)pb_get_varint(sub, sub_len, 1, st.tp_page);
		n = pb_get_string(sub, sub_len, 3, text, G1_TEXT_MAX + 1);
		tp_show_text(ctx, text, n);
		tp_comm_resp(msg, magic, 0);
		break;
	}
	case TP_HEARTBEAT: {
		struct pb_writer w;
		size_t mark;

		/* keeps the G1 teleprompter alive; reply with our page position */
		put_chunk_hdr(BLE_CMD_TELEPROMPTER_POSITION_SET, 4, 0, 0);
		pkt[5] = 0;
		set_pkt_len(6);
		g1_send(ctx, 6);
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 13);
		if (st.tp_page) {
			pb_put_varint(&w, 3, st.tp_page);
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case TP_FILE_LIST:
	case TP_PAGE_AI_SYNC:
	default:
		tp_comm_resp(msg, magic, 0);
		break;
	}
}

/* ---- 0x07 Even AI ---- */

enum ai_cmd {
	AI_CTRL = 1,
	AI_VAD = 2,
	AI_ASK = 3,
	AI_ANALYSE = 4,
	AI_REPLY = 5,
	AI_SKILL = 6,
	AI_PROMPT = 7,
	AI_EVENT = 8,
	AI_HEARTBEAT = 9,
	AI_CONFIG = 10,
	AI_COMM_RSP = 0xa1,
};

static void ai_notify(uint32_t cmd, uint32_t field, uint32_t value)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, link_next_seq());
	mark = pb_sub_begin(&w, field);
	pb_put_varint(&w, 1, value);
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_EVEN_AI, w.buf, w.len);
	}
}

static void ai_exit(struct ble_context *ctx)
{
	mic(ctx, false);
	if (st.app == APP_EVEN_AI) {
		exit_running_app(ctx);
	}
	st.ai_len = 0;
}

static void handle_even_ai(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;

	switch (cmd) {
	case AI_CTRL: {
		/* {1 status (2 ENTER, 3 EXIT)} */
		uint32_t status;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		status = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		if (status == 2) {
			switch_app(ctx, APP_EVEN_AI);
			st.ai_len = 0;
			mic(ctx, true);
		} else if (status == 3) {
			ai_exit(ctx);
		}
		reply_sub(msg, cmd, magic, 3, sub, sub_len);
		break;
	}
	case AI_ASK: {
		/* {4 text}: the recognised question */
		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		st.ai_len =
			(uint16_t)pb_get_string(sub, sub_len, 4, st.ai_text, sizeof(st.ai_text));
		mic(ctx, false);
		if (st.ai_len) {
			g1_text_stream(ctx, BLE_CMD_TEXT_SET, G1_TEXT_AI_STREAMING, st.ai_text,
				       st.ai_len, 0, 1);
		}
		st.ai_len = 0;
		st.app = APP_EVEN_AI;
		reply_sub(msg, cmd, magic, 5, NULL, 0);
		break;
	}
	case AI_ANALYSE:
		reply_sub(msg, cmd, magic, 6, NULL, 0);
		break;
	case AI_REPLY: {
		/* {4 text chunk, 6 fTextEnd}: the answer, streamed */
		struct pb_field f;
		bool end;

		sub = pb_get_bytes(msg->payload, msg->len, 7, &sub_len);
		end = pb_get_varint(sub, sub_len, 6, 0) != 0;
		if (pb_find(sub, sub_len, 4, &f) && f.wire == PB_WIRE_BYTES) {
			uint16_t room = G1_TEXT_MAX - st.ai_len;
			uint16_t n = f.len < room ? f.len : room;

			memcpy(&st.ai_text[st.ai_len], f.data, n);
			st.ai_len += n;
			st.ai_text[st.ai_len] = '\0';
		}
		g1_text_stream(ctx, BLE_CMD_TEXT_SET,
			       end ? G1_TEXT_AI_COMPLETE : G1_TEXT_AI_STREAMING, st.ai_text,
			       st.ai_len, 0, 1);
		reply_sub(msg, cmd, magic, 7, NULL, 0);
		if (end) {
			ai_notify(AI_EVENT, 10, 2); /* STREAM_COMPLETE */
		}
		break;
	}
	case AI_HEARTBEAT: {
		/* keeps the G1 text page alive */
		put_chunk_hdr(BLE_CMD_EVENAI_STATUS, 5, 0, 0);
		pkt[5] = 0;
		set_pkt_len(6);
		g1_send(ctx, 6);
		sub = pb_get_bytes(msg->payload, msg->len, 11, &sub_len);
		reply_sub(msg, cmd, magic, 11, sub, sub_len);
		break;
	}
	case AI_CONFIG:
		reply_sub(msg, cmd, magic, 13, NULL, 0);
		break;
	case AI_PROMPT: {
		/* {1 promptType}: an error shown as text */
		static const char *const prompts[] = {
			"",      "Network error", "No response", "Timeout", "Busy",
			"Error", "Error",         "Error",       "Error",   "Command failed",
		};
		uint32_t type;

		sub = pb_get_bytes(msg->payload, msg->len, 9, &sub_len);
		type = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		if (type >= ARRAY_SIZE(prompts)) {
			type = ARRAY_SIZE(prompts) - 1;
		}
		g1_text_stream(ctx, BLE_CMD_TEXT_SET, G1_TEXT_AI_COMPLETE, prompts[type],
			       strlen(prompts[type]), 0, 1);
		reply_sub(msg, cmd, magic, 9, NULL, 0);
		break;
	}
	case AI_SKILL:
		reply_sub(msg, cmd, magic, 8, NULL, 0);
		break;
	default:
		reply_result(msg, AI_COMM_RSP, magic, 12, 1, RESULT_NOT_SUPPORT);
		break;
	}
}

/* ---- 0x08 navigation ---- */

static void nav_sub(struct ble_context *ctx, uint8_t sub, const uint8_t *payload, uint8_t len)
{
	put_chunk_hdr(BLE_CMD_NAVIGATION_INFO, sub, 0, 0);
	if (len) {
		memcpy(&pkt[5], payload, len);
	} else {
		pkt[5] = 0;
		len = 1;
	}
	set_pkt_len(5 + len);
	g1_send(ctx, 5 + len);
}

/* appends a NUL-terminated string field of at most `max` bytes */
static uint16_t put_cstr(uint8_t *dst, const uint8_t *msg, uint32_t len, uint32_t num, uint8_t max)
{
	size_t n = pb_get_string(msg, len, num, (char *)dst, max);

	if (n == 0) {
		memcpy(dst, "--", 3);
		n = 2;
	}
	return (uint16_t)(n + 1);
}

static void handle_navigation(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	uint32_t err = 0;

	switch (cmd) {
	case 0: /* heartbeat */
		if (st.nav_running) {
			nav_sub(ctx, 4, NULL, 0);
		}
		break;
	case 5: /* start */
		switch_app(ctx, APP_NAVIGATION);
		nav_sub(ctx, 0, NULL, 0);
		st.nav_running = true;
		break;
	case 7: {
		/* BASIC_INFO {1 direction, 2 distance, 3 roadName, 4 spendTime, 5 remainDistance, 6
		 * eta, 7 speed} */
		uint8_t body[5 + 5 * 0x40];
		uint16_t n = 5;
		uint16_t x = 240, y = 60;

		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		body[0] = (uint8_t)pb_get_varint(sub, sub_len, 1, 0);
		memcpy(&body[1], &x, 2);
		memcpy(&body[3], &y, 2);
		n += put_cstr(&body[n], sub, sub_len, 4, 0x17); /* time remaining */
		n += put_cstr(&body[n], sub, sub_len, 5, 0x17); /* distance remaining */
		n += put_cstr(&body[n], sub, sub_len, 3, 0x3f); /* road name */
		n += put_cstr(&body[n], sub, sub_len, 2, 0x17); /* distance to the turn */
		n += put_cstr(&body[n], sub, sub_len, 7, 0x17); /* speed */
		if (!st.nav_running) {
			switch_app(ctx, APP_NAVIGATION);
			nav_sub(ctx, 0, NULL, 0);
			st.nav_running = true;
		}
		nav_sub(ctx, 1, body, (uint8_t)n);
		break;
	}
	case 11: { /* arrived */
		uint8_t body[2 + 8] = {1, 'A', 'r', 'r', 'i', 'v', 'e', 'd', 0, 0};

		nav_sub(ctx, 6, body, 9);
		break;
	}
	case 12: /* stop */
		if (st.nav_running) {
			nav_sub(ctx, 5, NULL, 0);
		}
		st.nav_running = false;
		if (st.app == APP_NAVIGATION) {
			st.app = APP_NONE;
		}
		break;
	case 8:
	case 9:
		/* map bitmaps use a different pixel format from the G1 maps */
		err = RESULT_NOT_SUPPORT;
		break;
	default:
		break;
	}
	reply_result(msg, cmd, magic, 3, 1, err);
}

/* ---- 0x0C quicklist ---- */

#define G1_NOTE_SLOTS 4

static void send_note(struct ble_context *ctx, uint8_t slot, const char *title, bool present)
{
	uint8_t tl = (uint8_t)strlen(title);
	uint16_t n;

	if (tl > 0x28) {
		tl = 0x28;
	}
	put_chunk_hdr(BLE_CMD_QUICK_NOTE_CONTROL, 3, 1, 1);
	pkt[9] = slot + 1;
	pkt[10] = present ? 1 : 0;
	pkt[11] = tl;
	memcpy(&pkt[12], title, tl);
	n = 12 + tl;
	pkt[n++] = 0; /* text length */
	pkt[n++] = 0;
	set_pkt_len(n);
	g1_send(ctx, n);
}

static void handle_quicklist(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;
	char title[0x29];

	switch (cmd) {
	case 2: {
		/* MULT_ITEMS {1 dataType (1 FULL, 2 ADD, 3 MODIFY, 4 DELETE), 2 total, 3 rep item{2
		 * index, 5 title}} */
		struct pb_reader r;
		struct pb_field f;
		uint32_t type;
		uint8_t used = 0;

		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		type = (uint32_t)pb_get_varint(sub, sub_len, 1, 1);
		pb_reader_init(&r, sub, sub_len);
		while (sub != NULL && pb_next(&r, &f)) {
			uint32_t idx;

			if (f.num != 3 || f.wire != PB_WIRE_BYTES) {
				continue;
			}
			idx = (uint32_t)pb_get_varint(f.data, f.len, 2, used);
			if (idx >= G1_NOTE_SLOTS) {
				continue;
			}
			pb_get_string(f.data, f.len, 5, title, sizeof(title));
			send_note(ctx, (uint8_t)idx, title, type != 4);
			if (idx + 1 > used) {
				used = idx + 1;
			}
		}
		if (type == 1) {
			for (uint8_t i = used; i < G1_NOTE_SLOTS; i++) {
				send_note(ctx, i, "", false);
			}
		}
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 4);
		pb_put_varint(&w, 1, type);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case 1: {
		/* one item */
		uint32_t idx;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		idx = (uint32_t)pb_get_varint(sub, sub_len, 2, 0);
		if (idx < G1_NOTE_SLOTS) {
			pb_get_string(sub, sub_len, 5, title, sizeof(title));
			send_note(ctx, (uint8_t)idx, title, true);
		}
		reply_sub(msg, cmd, magic, 3, NULL, 0);
		break;
	}
	default:
		reply_sub(msg, cmd, magic, 5, NULL, 0);
		break;
	}
}

/* ---- 0x0D app sync ---- */

static uint32_t foreground_app(void)
{
	switch (get_dashboard_state()->dashboard_mode) {
	case 6:
		return SID_DASHBOARD;
	case 9:
		return SID_TELEPROMPTER;
	case 10:
		return SID_NAVIGATION;
	case 11:
		return SID_TRANSLATE;
	case 0x10:
	case 0x14:
		return st.app == APP_EVENHUB ? SID_EVENHUB : SID_EVEN_AI;
	case 0:
		return 0;
	default:
		return st.app;
	}
}

/* sync_info_data_msg {1 backgroundAppID, 2 foregroundAppID}: the dashboard runs in the background
 */
static void put_sync_info(struct pb_writer *w)
{
	size_t mark = pb_sub_begin(w, 3);

	pb_put_varint(w, 1, SID_DASHBOARD);
	pb_put_varint(w, 2, foreground_app());
	pb_sub_end(w, mark);
}

static void handle_app_sync(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	struct pb_writer w;

	reply_begin(&w, cmd, magic);
	put_sync_info(&w);
	reply_send(msg, &w);
}

static void app_sync_notify(void)
{
	struct pb_writer w;

	/* cmd 1 = OS_NOTIFY_SYNC_INFO */
	reply_begin(&w, 1, link_next_seq());
	put_sync_info(&w);
	if (!w.err) {
		link_notify(SID_APP_SYNC, w.buf, w.len);
	}
}

/* ---- 0xE0 EvenHub ---- */

enum hub_cmd {
	HUB_CREATE_PAGE = 0,
	HUB_UPDATE_IMAGE = 3,
	HUB_TEXT_UPGRADE = 5,
	HUB_REBUILD_PAGE = 7,
	HUB_SHUTDOWN = 9,
	HUB_HEARTBEAT = 12,
	HUB_AUDIO_CONTROL = 15,
	HUB_OPEN_IMU = 19,
};

/* Shows the text objects of a page (field 3 repeated, text in field 12) as one G1 text page. */
static void hub_show_page(struct ble_context *ctx, const uint8_t *page, uint32_t page_len)
{
	char *text = scratch_text;
	struct pb_reader r;
	struct pb_field f;
	size_t n = 0;

	pb_reader_init(&r, page, page_len);
	while (page != NULL && pb_next(&r, &f)) {
		if (f.num != 3 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		if (n > 0 && n < G1_TEXT_MAX) {
			text[n++] = '\n';
		}
		n += pb_get_string(f.data, f.len, 12, &text[n], G1_TEXT_MAX + 1 - n);
	}
	g1_text_stream(ctx, BLE_CMD_TEXT_SET,
		       st.hub_page_shown ? G1_TEXT_MANUAL_PAGE : G1_TEXT_AI_STREAMING, text, n, 0,
		       1);
	st.hub_page_shown = true;
	st.app = APP_EVENHUB;
}

static void handle_evenhub(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;

	switch (cmd) {
	case HUB_CREATE_PAGE:
	case HUB_REBUILD_PAGE:
		sub = pb_get_bytes(msg->payload, msg->len, cmd == HUB_CREATE_PAGE ? 3 : 7,
				   &sub_len);
		if (cmd == HUB_CREATE_PAGE) {
			switch_app(ctx, APP_EVENHUB);
			st.hub_page_shown = false;
		}
		hub_show_page(ctx, sub, sub_len);
		reply_begin(&w, cmd + 1, magic);
		mark = pb_sub_begin(&w, cmd == HUB_CREATE_PAGE ? 4 : 8);
		if (cmd == HUB_REBUILD_PAGE) {
			pb_put_varint(&w, 1, 6); /* rebuilt */
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case HUB_TEXT_UPGRADE: {
		/* {1 containerId, 5 text} */
		char *text = scratch_text;
		size_t n;

		sub = pb_get_bytes(msg->payload, msg->len, 9, &sub_len);
		n = pb_get_string(sub, sub_len, 5, text, G1_TEXT_MAX + 1);
		g1_text_stream(ctx, BLE_CMD_TEXT_SET,
			       st.hub_page_shown ? G1_TEXT_MANUAL_PAGE : G1_TEXT_AI_STREAMING, text,
			       n, 0, 1);
		st.hub_page_shown = true;
		st.app = APP_EVENHUB;
		reply_begin(&w, 6, magic);
		pb_put_bytes(&w, 10, NULL, 0);
		reply_send(msg, &w);
		break;
	}
	case HUB_SHUTDOWN:
		exit_running_app(ctx);
		st.hub_page_shown = false;
		reply_begin(&w, 10, magic);
		pb_put_bytes(&w, 12, NULL, 0);
		reply_send(msg, &w);
		break;
	case HUB_HEARTBEAT:
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 15);
		pb_put_varint(&w, 2, cmd);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case HUB_AUDIO_CONTROL: {
		uint32_t on;

		sub = pb_get_bytes(msg->payload, msg->len, 18, &sub_len);
		on = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		mic(ctx, on != 0);
		reply_begin(&w, 16, magic);
		mark = pb_sub_begin(&w, 19);
		pb_put_varint(&w, 1, on);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case HUB_OPEN_IMU:
		reply_begin(&w, 20, magic);
		mark = pb_sub_begin(&w, 23);
		pb_put_varint(&w, 1, RESULT_NOT_SUPPORT);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case HUB_UPDATE_IMAGE:
		/* {1 containerId, 2 name, 3..7 fragment info}: images are not drawn; report failure
		 */
		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		reply_begin(&w, 4, magic);
		mark = pb_sub_begin(&w, 6);
		pb_put_varint(&w, 1, pb_get_varint(sub, sub_len, 1, 0));
		pb_put_varint(&w, 8, 5);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	default:
		link_ack(msg, FRAME_STATUS_OK);
		break;
	}
}

/* ---- services without a G1 counterpart ---- */

static void handle_stub(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	size_t mark;

	switch (msg->sid) {
	case SID_DASHBOARD_EXT:
		/* watchface layout: no file on the glasses, upgrades refused */
		if (cmd == 0) {
			reply_begin(&w, 1, magic);
			mark = pb_sub_begin(&w, 4);
			pb_sub_end(&w, mark);
		} else if (cmd == 2) {
			reply_begin(&w, 3, magic);
			mark = pb_sub_begin(&w, 6);
			pb_put_varint(&w, 1, 1);
			pb_sub_end(&w, mark);
		} else {
			reply_begin(&w, cmd + 1, magic);
		}
		reply_send(msg, &w);
		break;
	case SID_HEALTH:
		/* echo the command: the data is accepted, the G1 dashboard has no health pane */
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, cmd + 2, NULL, 0);
		reply_send(msg, &w);
		break;
	case SID_OTA_CMD:
	case SID_OTA_EXPORT_CMD:
	case SID_FILE_EXPORT_CMD: {
		/* raw engines: [sub, status]; firmware updates come through the SMP DFU service */
		uint8_t rsp[2] = {msg->len ? msg->payload[0] : 0, EFS_REJECTED};

		link_reply(msg, rsp, sizeof(rsp));
		break;
	}
	case SID_OTA_DATA:
	case SID_OTA_EXPORT_DATA:
	case SID_FILE_EXPORT_DATA:
		break;
	default:
		/* transcribe, conversate, logger, tracepoint, terminal, ring: echo cmd + magic */
		G1_LOG_INF("phone sid 0x%02x cmd %u: acknowledged only\n", msg->sid, cmd);
		reply_begin(&w, cmd, magic);
		reply_send(msg, &w);
		break;
	}
}

/* ---- dispatch ---- */

static void page_timer_expiry(struct k_timer *timer)
{
	page_timer_fired = true;
	link_kick();
}

void apps_init(void)
{
	memset(&st, 0, sizeof(st));
	efs_reset();
	k_timer_init(&page_timer, page_timer_expiry, NULL);
}

void apps_handle(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	switch (msg->sid) {
	case SID_DASHBOARD:
		handle_dashboard(ctx, msg, cmd, magic);
		break;
	case SID_MENU:
		handle_menu(ctx, msg, cmd, magic);
		break;
	case SID_NOTIFICATION:
		handle_notification(ctx, msg, cmd, magic);
		break;
	case SID_FILE_CMD:
		handle_file_cmd(ctx, msg);
		break;
	case SID_FILE_DATA:
		handle_file_data(ctx, msg);
		break;
	case SID_TRANSLATE:
		handle_translate(ctx, msg, cmd, magic);
		break;
	case SID_TELEPROMPTER:
		handle_teleprompter(ctx, msg, cmd, magic);
		break;
	case SID_EVEN_AI:
		handle_even_ai(ctx, msg, cmd, magic);
		break;
	case SID_NAVIGATION:
		handle_navigation(ctx, msg, cmd, magic);
		break;
	case SID_QUICKLIST:
		handle_quicklist(ctx, msg, cmd, magic);
		break;
	case SID_APP_SYNC:
		handle_app_sync(ctx, msg, cmd, magic);
		break;
	case SID_EVENHUB:
		handle_evenhub(ctx, msg, cmd, magic);
		break;
	default:
		handle_stub(ctx, msg, cmd, magic);
		break;
	}
}

/* ---- glasses-originated G1 packets ---- */

static void send_audio_packet(const uint8_t *lc3, uint16_t len, uint8_t seq)
{
	/* 205 bytes: 5 x 40-byte LC3 frames, u16 energy, s16 direction (degrees), u8 counter */
	uint8_t out[205];

	if (len != 200) {
		return;
	}
	memcpy(out, lc3, 200);
	out[200] = 0;
	out[201] = 0;
	out[202] = 0;
	out[203] = 0;
	out[204] = seq;
	link_send_audio_raw(out, sizeof(out));
}

void apps_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	switch (pkt_in[0]) {
	case BLE_CMD_AUDIO:
		if (len >= 202) {
			send_audio_packet(&pkt_in[2], 200, pkt_in[1]);
		}
		break;
	case BLE_CMD_EVENT:
		switch (pkt_in[1]) {
		case 0x00: /* running app exited */
			if (st.app == APP_TELEPROMPTER) {
				tp_status_notify(4);
				st.tp_started = false;
			} else if (st.app == APP_NAVIGATION) {
				struct pb_writer w;

				reply_begin(&w, 13, link_next_seq());
				link_notify(SID_NAVIGATION, w.buf, w.len);
				st.nav_running = false;
			} else if (st.app == APP_EVEN_AI) {
				ai_notify(AI_CTRL, 3, 3); /* EXIT */
			} else if (st.app == APP_TRANSLATE) {
				translate_notify(2); /* CLOSE */
			}
			st.app = APP_NONE;
			st.hub_page_shown = false;
			app_sync_notify();
			break;
		case 0x17: /* long press: the user asks for Even AI */
			st.app = APP_EVEN_AI;
			st.ai_len = 0;
			ai_notify(AI_CTRL, 3, 1); /* WAKE_UP */
			break;
		case 0x18: /* recording ended */
			if (st.app == APP_EVEN_AI) {
				ai_notify(AI_VAD, 4, 2); /* END */
			}
			break;
		case 0x1e: /* dashboard shown */
		case 0x1f: /* dashboard closed */
			app_sync_notify();
			break;
		default:
			break;
		}
		break;
	case 0x0d:
	case 0x0f:
	case 0x4e:
	case 0x22:
	case 0x50:
	case 0xf6:
		/* deferred text acknowledgements, dashboard reports, lock reports and
		 * whitelist additions have no counterpart in the phone protocol */
		break;
	default:
		G1_LOG_INF("phone: g1 packet 0x%02x len %d not translated\n", pkt_in[0], len);
		break;
	}
}

void apps_tick(struct ble_context *ctx)
{
	if (st.page_resend && page_timer_fired) {
		st.page_resend = false;
		if ((link_authenticated() || st.page_mirrored) &&
		    get_dashboard_state()->dash_buf->type > 6) {
			g1_text_stream(ctx, BLE_CMD_TEXT_SET, st.page_status, st.page_text,
				       st.page_len, 0, 1);
		}
	}
}
