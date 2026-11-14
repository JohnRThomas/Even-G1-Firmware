/*
 * Phone protocol: dashboard (0x01). Display units and weather go to the G1
 * dashboard settings; calendar events and stocks, pushed one item per message,
 * are assembled into the G1 calendar and stock panes; news items fill the G1
 * news pane.
 */
#include <stdio.h>
#include <string.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

/* dashboard content assembled from one-item-per-message pushes */
static struct {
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

static void dashboard_init(void)
{
	memset(&st, 0, sizeof(st));
}

G2_SERVICE_DEFINE(dashboard, .sid = SID_DASHBOARD, .handle = handle_dashboard,
		  .init = dashboard_init);
