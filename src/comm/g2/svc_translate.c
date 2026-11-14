/*
 * Phone protocol: translate (0x05) on the G1 translate screen.
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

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

/* the running app exited (G1 event 0x00, routed while translate runs) */
static void translate_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	if (pkt_in[0] == BLE_CMD_EVENT && pkt_in[1] == 0x00) {
		translate_notify(2); /* CLOSE */
	}
}

G2_SERVICE_DEFINE(translate, .sid = SID_TRANSLATE, .handle = handle_translate,
		  .event = translate_event);
