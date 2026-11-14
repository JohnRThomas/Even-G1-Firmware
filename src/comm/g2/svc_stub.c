/*
 * Phone protocol: the services the G1 has no equivalent for, which are acknowledged
 * only. apps_handle() (service.c) passes every service id without a registered
 * service here.
 */
#include "system/logging.h"
#include "comm/g2/service.h"

void handle_stub(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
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
