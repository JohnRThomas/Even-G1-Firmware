/*
 * Phone protocol: app sync (0x0D), which app runs in the foreground.
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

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
		return g1_running.app == APP_EVENHUB ? SID_EVENHUB : SID_EVEN_AI;
	case 0:
		return 0;
	default:
		return g1_running.app;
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

/* G1 events that change the foreground app: the running app exited, dashboard shown or
 * closed */
static void app_sync_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	if (pkt_in[0] != BLE_CMD_EVENT) {
		return;
	}
	switch (pkt_in[1]) {
	case 0x00: /* running app exited */
	case 0x1e: /* dashboard shown */
	case 0x1f: /* dashboard closed */
		app_sync_notify();
		break;
	default:
		break;
	}
}

G2_SERVICE_DEFINE(app_sync, .sid = SID_APP_SYNC, .handle = handle_app_sync,
		  .event = app_sync_event);
