/*
 * Phone protocol: EvenHub pages (0xE0). The text objects of a page are shown as a
 * G1 text page; images are not drawn.
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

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
		       g1_running.hub_page_shown ? G1_TEXT_MANUAL_PAGE : G1_TEXT_AI_STREAMING, text,
		       n, 0, 1);
	g1_running.hub_page_shown = true;
	g1_running.app = APP_EVENHUB;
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
			g1_running.hub_page_shown = false;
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
			       g1_running.hub_page_shown ? G1_TEXT_MANUAL_PAGE
							 : G1_TEXT_AI_STREAMING,
			       text, n, 0, 1);
		g1_running.hub_page_shown = true;
		g1_running.app = APP_EVENHUB;
		reply_begin(&w, 6, magic);
		pb_put_bytes(&w, 10, NULL, 0);
		reply_send(msg, &w);
		break;
	}
	case HUB_SHUTDOWN:
		exit_running_app(ctx);
		g1_running.hub_page_shown = false;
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

G2_SERVICE_DEFINE(evenhub, .sid = SID_EVENHUB, .handle = handle_evenhub);
