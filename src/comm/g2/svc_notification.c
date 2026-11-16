/*
 * Phone protocol: notification service (0x04), NotificationDataPackage {1 commandId,
 * 2 magic, one payload field per command}. The notifications and the app whitelist
 * themselves arrive as files of the file service (svc_file.c).
 *   1 NOTIFICATION_CTRL            3 {1 notifEnable, 2 autoDispEnable, 3 dispTime (s),
 *                                     5 avoidDisturbEnable}; echoed
 *   2 app not whitelisted          4 {1 app id, 2 display name}; glasses -> app only
 *   3 NOTIFICATION_WHITELIST_CTRL  6 {1 whitelistDisable}; echoed
 *   4 NOTIFICATION_WHITELIST_CHK   7 {1 whitelistCrc} -> 7 {1 the CRC held,
 *                                     2 eWhitelistCheckStatus, 3 error}
 * Every other command is answered {1 0xA1, 2 magic, 5 {1 command, 2 not supported}}.
 * Field numbers and answers: the G2 firmware (openCFW pb_service_notification: the
 * descriptor ble-ancc/display_ble_ancc_pb_descriptor.c, app/message-notify/).
 */
#include <string.h>
#include <zephyr/sys/util.h>
#include "comm/ble/report.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_notification.h"
#include "services/notifications/notify.h"
#include "services/notifications/whitelist.h"
#include "ui/screens/ui_notification.h"

enum notif_cmd {
	NOTIF_CTRL = 1,
	NOTIF_NOT_WHITELISTED = 2,
	NOTIF_WHITELIST_CTRL = 3,
	NOTIF_WHITELIST_CHK = 4,
	NOTIF_COMMON_RSP = 0xa1,
};

/* the payload field of each command, 1..4 */
static const uint8_t payload_field[] = {3, 4, 6, 7};

/* eWhitelistCheckStatus */
enum {
	WL_FILE_INEXIST = 1,
	WL_CHECK_SUCCESS = 2,
	WL_CHECK_FAIL = 3,
};

/* dispTime 0: the G2's notification timer runs 10 s (msg_notif_timer.c) */
#define DISP_TIME_DEFAULT_S 10

static void handle_notification(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	uint32_t crc;
	size_t mark;

	if (!g2_header_fits(cmd, magic)) {
		return;
	}
	sub = pb_get_bytes(msg->payload, msg->len,
			   cmd - 1 < ARRAY_SIZE(payload_field) ? payload_field[cmd - 1] : 0,
			   &sub_len);
	reply_begin(&w, cmd, magic);
	switch (cmd) {
	case NOTIF_CTRL: {
		/* NotificationControl fields 1..5, an absent one is 0 */
		uint8_t v[5];

		for (int i = 0; i < 5; i++) {
			uint64_t raw = pb_get_varint(sub, sub_len, i + 1, 0);

			/* a byte each in the G2's message (descriptor 0x7b0760): a larger
			 * value fails its decode, and nothing is done or answered */
			if (raw > UINT8_MAX) {
				return;
			}
			v[i] = (uint8_t)raw;
		}
		/* avoidDisturbEnable: a new notification does not come up over a running app
		 * (other than the dashboard; G2 0x4a59e8) */
		notification_set_control(v[0] != 0, v[1] != 0, v[2] ? v[2] : DISP_TIME_DEFAULT_S,
					 v[4] != 0);
		/* the G2 echoes fields 1, 2, 3 and 5 of the request, leaving out zeros */
		mark = pb_sub_begin(&w, 3);
		for (int i = 0; i < 5; i++) {
			if (i != 3 && v[i] != 0) {
				pb_put_varint(&w, i + 1, v[i]);
			}
		}
		pb_sub_end(&w, mark);
		break;
	}
	case NOTIF_WHITELIST_CTRL:
		whitelist_set_disabled(pb_get_varint(sub, sub_len, 1, 0) != 0);
		mark = pb_sub_begin(&w, 6);
		if (whitelist_disabled()) {
			pb_put_varint(&w, 1, 1);
		}
		pb_sub_end(&w, mark);
		break;
	case NOTIF_WHITELIST_CHK:
		/* compared with the CRC-32C of the whitelist file held; without one the
		 * app is told FILE_INEXIST and sends its whitelist again */
		mark = pb_sub_begin(&w, 7);
		if (whitelist_file_crc(&crc)) {
			pb_put_varint(&w, 1, crc);
			pb_put_varint(&w, 2,
				      (uint32_t)pb_get_varint(sub, sub_len, 1, 0) == crc
					      ? WL_CHECK_SUCCESS
					      : WL_CHECK_FAIL);
		} else {
			pb_put_varint(&w, 2, WL_FILE_INEXIST);
			pb_put_varint(&w, 3, RESULT_FAIL);
		}
		pb_sub_end(&w, mark);
		break;
	default:
		reply_begin(&w, NOTIF_COMMON_RSP, magic);
		mark = pb_sub_begin(&w, 5);
		pb_put_varint(&w, 1, cmd);
		pb_put_varint(&w, 2, RESULT_NOT_SUPPORT);
		pb_sub_end(&w, mark);
		break;
	}
	reply_send(msg, &w);
}

void notification_report_not_whitelisted(const char *app_id, const char *name)
{
	/* the G2's strings are bounded to 33 characters */
	uint8_t buf[16 + 2 * (2 + 33)];
	struct pb_writer w;
	size_t mark;

	if (!link_authenticated()) {
		return;
	}
	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, NOTIF_NOT_WHITELISTED);
	pb_put_varint(&w, 2, link_next_seq());
	mark = pb_sub_begin(&w, 4);
	pb_put_bytes(&w, 1, app_id, MIN(strlen(app_id), 33));
	pb_put_bytes(&w, 2, name, MIN(strlen(name), 33));
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_NOTIFICATION, w.buf, w.len);
	}
}

/* glasses events routed here (service.c): the "Notifications" entry of the glasses' menu
 * (ui/sys_pages.c; a G2's menu_inject_event 0x460698 starts app 4, which opens on the list
 * without a closing time: MessageNotify_common_data_handler 0x4f8cf4) */
static void notification_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len >= 2 && pkt[1] == (REPORT_EVENT_MENU_START | SID_NOTIFICATION)) {
		notification_list_open();
	}
}

G2_SERVICE_DEFINE(notification, .sid = SID_NOTIFICATION, .handle = handle_notification,
		  .event = notification_event);
