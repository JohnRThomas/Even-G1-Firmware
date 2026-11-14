/*
 * Phone protocol: onboarding (0x10), the on-glasses part of a new user's first steps.
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "system/monitor.h"

static void handle_onboarding(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;

	switch (cmd) {
	case 1: {
		/* CONFIG {3:{1 processId}}: 4 = finish (sent on every connect), 1 = start the
		 * on-glasses tutorial */
		uint32_t process;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		process = (uint32_t)pb_get_varint(sub, sub_len, 1, 4);
		if (process == 4) {
			g1_simple(ctx, BLE_CMD_TUTORIAL_CONTROL, 1, 10, 0, 0, 0);
		} else if (process == 1) {
			g1_simple(ctx, BLE_CMD_TUTORIAL_CONTROL, 1, 1, 0, 0, 0);
		}
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 3);
		pb_put_varint(&w, 1, process);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case 2:
		/* heartbeat: keeps the G1 tutorial alive */
		g1_simple(ctx, BLE_CMD_TUTORIAL_CONTROL, 1, 0x12, 0, 0, 0);
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 4, NULL, 0);
		reply_send(msg, &w);
		break;
	case 3: {
		/* EVENT {5:{1 event}}: 1 = wear status query, reply {5:{1:1, 2 worn}} */
		uint32_t event;

		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		event = (uint32_t)pb_get_varint(sub, sub_len, 1, 1);
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 5);
		pb_put_varint(&w, 1, event);
		if (event == 1) {
			/* wear state event 6 = worn */
			pb_put_varint(&w, 2, get_wear_state_event() == 6);
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	default:
		link_ack(msg, FRAME_STATUS_OK);
		break;
	}
}

G2_SERVICE_DEFINE(onboarding, .sid = SID_ONBOARDING, .handle = handle_onboarding);
