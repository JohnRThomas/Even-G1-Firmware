/*
 * Phone protocol: teleprompter (0x06) on the G1 teleprompter. The phone sends one
 * page at a time on request.
 */
#include <string.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"
#include "system/clock.h"

static struct {
	uint32_t tp_page;
	uint32_t tp_total_pages;
	uint8_t tp_mode;
	uint8_t tp_countdown;
} st;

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
	if (!g1_running.tp_started) {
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
	g1_running.tp_started = true;
	g1_running.app = APP_TELEPROMPTER;
}

static void tp_close(struct ble_context *ctx)
{
	if (g1_running.tp_started) {
		put_chunk_hdr(BLE_CMD_TELEPROMPTER_INFO, 5, 0, 0);
		pkt[5] = 0;
		set_pkt_len(6);
		g1_send(ctx, 6);
	}
	g1_running.tp_started = false;
	if (g1_running.app == APP_TELEPROMPTER) {
		g1_running.app = APP_NONE;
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
			g1_running.tp_started = false;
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

/* the running app exited (G1 event 0x00, routed while the teleprompter runs) */
static void teleprompter_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	if (pkt_in[0] == BLE_CMD_EVENT && pkt_in[1] == 0x00) {
		tp_status_notify(4);
		g1_running.tp_started = false;
	}
}

static void teleprompter_init(void)
{
	memset(&st, 0, sizeof(st));
}

G2_SERVICE_DEFINE(teleprompter, .sid = SID_TELEPROMPTER, .handle = handle_teleprompter,
		  .event = teleprompter_event, .init = teleprompter_init);
