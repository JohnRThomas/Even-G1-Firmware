/*
 * Phone protocol: notification settings (0x04). The notifications and the app
 * whitelist themselves arrive as JSON files on the file service (svc_file.c).
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"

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

G2_SERVICE_DEFINE(notification, .sid = SID_NOTIFICATION, .handle = handle_notification);
