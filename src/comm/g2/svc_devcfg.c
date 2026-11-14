/*
 * Phone protocol: device config (0x80), the only service the phone sends to both lenses and
 * the only one accepted before the authentication (services_handle()).
 */
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "comm/ble/ble.h"
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "main.h"
#include "system/system_state.h"
#include "services/storage/settings_records.h"

/* G1 brightness level range the G2 slider (1..50) is scaled to */
#define G1_BRIGHTNESS_MAX 42

enum devcfg_cmd {
	DEVCFG_AUTH = 4,
	DEVCFG_ROLE = 5,
	DEVCFG_RING_INFO = 6,
	DEVCFG_BLE_PARAM = 7,
	DEVCFG_DISCONNECT = 8,
	DEVCFG_UNPAIR = 9,
	DEVCFG_EXCEPTION = 10,
	DEVCFG_SET_INFO = 11,
	DEVCFG_GET_INFO = 12,
	DEVCFG_FACTORY_RESET = 13,
	DEVCFG_HEARTBEAT = 14,
	DEVCFG_QUICK_RESTART = 15,
	DEVCFG_TIME_SYNC = 128,
	DEVCFG_AUDIO_CONTROL = 129,
};

/* ---- state kept for the phone session ---- */
static struct {
	uint8_t pipe_role; /* 0 both, 1 right, 2 left */
	int64_t last_heartbeat_ms;
	/* "authenticated" push, sent once the link is encrypted */
	bool auth_push_pending;
	int64_t auth_push_due_ms;
} dc;

#define AUTH_PUSH_DELAY_MS 100

/* which field of the 0x80 package carries each command's sub-message */
static uint32_t devcfg_field(uint32_t cmd)
{
	switch (cmd) {
	case DEVCFG_AUTH:
		return 3;
	case DEVCFG_ROLE:
		return 4;
	case DEVCFG_RING_INFO:
		return 5;
	case DEVCFG_BLE_PARAM:
		return 6;
	case DEVCFG_DISCONNECT:
		return 7;
	case DEVCFG_UNPAIR:
		return 8;
	case DEVCFG_EXCEPTION:
		return 9;
	case DEVCFG_SET_INFO:
		return 10;
	case DEVCFG_GET_INFO:
		return 11;
	case DEVCFG_FACTORY_RESET:
		return 12;
	case DEVCFG_HEARTBEAT:
		return 13;
	case DEVCFG_QUICK_RESTART:
		return 14;
	default:
		return cmd; /* 128 and 129 use their own number */
	}
}

static uint32_t g1_to_app_brightness_percent(uint8_t level)
{
	if (level > G1_BRIGHTNESS_MAX) {
		level = G1_BRIGHTNESS_MAX;
	}
	return (level * 100 + G1_BRIGHTNESS_MAX / 2) / G1_BRIGHTNESS_MAX;
}

static void handle_device_config(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				 uint32_t magic)
{
	uint32_t field = devcfg_field(cmd);
	uint32_t sub_len;
	const uint8_t *sub = pb_get_bytes(msg->payload, msg->len, field, &sub_len);

	switch (cmd) {
	case DEVCFG_AUTH: {
		/* AuthMgr {1 secAuth, 2 phoneType (3 iOS, 4 Android)}; reply {1 secAuth=1} */
		uint32_t phone = pb_get_varint(sub, sub_len, 2, 4);

		link_set_authenticated(true);
		dc.last_heartbeat_ms = k_uptime_get();
		dc.auth_push_due_ms = k_uptime_get() + AUTH_PUSH_DELAY_MS;
		dc.auth_push_pending = true;
		reply_sub(msg, cmd, magic, field, NULL, 0);
		/* the G1 session: MTU set marks it established, device info records the phone type
		 */
		g1_simple(ctx, BLE_CMD_MTU_SET, 1, 0xfb, 0, 0, 0);
		g1_simple(ctx, BLE_CMD_DEVICE_INFO_GET, 1, phone == 3 ? 2 : 1, 0, 0, 0);
		break;
	}
	case DEVCFG_ROLE:
		dc.pipe_role = (uint8_t)pb_get_varint(sub, sub_len, 1, 0);
		reply_result(msg, cmd, magic, field, 2, 0);
		break;
	case DEVCFG_HEARTBEAT:
		dc.last_heartbeat_ms = k_uptime_get();
		reply_sub(msg, cmd, magic, field, NULL, 0);
		break;
	case DEVCFG_TIME_SYNC:
		/* TimeSync {1 unix seconds, 2 time zone in 15-minute units (sint32)} */
		reply_sub(msg, cmd, magic, field, NULL, 0);
		services_set_time(ctx, (uint32_t)pb_get_varint(sub, sub_len, 1, 0));
		break;
	case DEVCFG_UNPAIR: {
		/* UnpairInfo {1 dev (0 ring, 1 glasses, 2 both), 2 ringMac} */
		uint32_t dev = pb_get_varint(sub, sub_len, 1, 1);

		reply_result(msg, cmd, magic, field, 3, dev == 0 ? RESULT_NOT_SUPPORT : 0);
		if (dev != 0) {
			g1_simple(ctx, BLE_CMD_BT_UNPAIR, 0, 0, 0, 0, 0);
		}
		break;
	}
	case DEVCFG_DISCONNECT: {
		struct bt_conn *conn;

		reply_result(msg, cmd, magic, field, 3, 0);
		conn = get_current_conn();
		if (conn != NULL && pb_get_varint(sub, sub_len, 1, 1) != 0) {
			bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		break;
	}
	case DEVCFG_FACTORY_RESET:
		reply_result(msg, cmd, magic, field, 1, 0);
		g1_subcmd(ctx, BLE_CMD_HARDWARE_SET, 0, HW_SUB_USER_DATA_RESET, NULL, 0, NULL,
			  NULL);
		break;
	case DEVCFG_QUICK_RESTART:
		reply_result(msg, cmd, magic, field, 1, 0);
		system_reboot_delayed();
		break;
	case DEVCFG_GET_INFO: {
		/* DeviceInfo {1 repeated DeviceInfoValue {1 item, 7 {1 glassesSn}, 8 {1 deviceSn},
		 * 9 {1 mac}}} */
		struct pb_writer w;
		struct GlassesState *gs = get_dashboard_state();
		size_t m1, m2, m3;
		uint32_t item = 0;
		const uint8_t *val;
		uint32_t val_len;

		val = pb_get_bytes(sub, sub_len, 1, &val_len);
		if (val != NULL) {
			item = (uint32_t)pb_get_varint(val, val_len, 1, 0);
		}
		reply_begin(&w, cmd, magic);
		m1 = pb_sub_begin(&w, field);
		m2 = pb_sub_begin(&w, 1);
		pb_put_varint(&w, 1, item);
		if (item == 0 || item == 1) {
			uint8_t len;
			const uint8_t *b = g1_get(ctx, BLE_CMD_BRIGHTNESS_GET, &len);

			m3 = pb_sub_begin(&w, 2);
			if (b != NULL && len >= 2) {
				pb_put_varint(&w, 1, g1_to_app_brightness_percent(b[0]) / 2);
				pb_put_varint(&w, 2, b[1]);
			}
			pb_sub_end(&w, m3);
		}
		if (item == 0 || item == 5) {
			uint8_t len;
			const uint8_t *a = g1_get(ctx, BLE_CMD_HEAD_UP_ANGLE_GET, &len);

			m3 = pb_sub_begin(&w, 6);
			if (a != NULL && len >= 1) {
				pb_put_varint(&w, 1, a[0]);
			}
			pb_sub_end(&w, m3);
		}
		if (item == 0 || item == 6) {
			m3 = pb_sub_begin(&w, 7);
			pb_put_string(&w, 1, get_glasses_name());
			pb_sub_end(&w, m3);
		}
		if (item == 0 || item == 7) {
			m3 = pb_sub_begin(&w, 8);
			pb_put_string(&w, 1, get_serial_number());
			pb_sub_end(&w, m3);
		}
		if (item == 0 || item == 8) {
			m3 = pb_sub_begin(&w, 9);
			pb_put_bytes(&w, 1, is_master() == 1 ? gs->master_mac : gs->slave_mac, 6);
			pb_sub_end(&w, m3);
		}
		pb_sub_end(&w, m2);
		pb_sub_end(&w, m1);
		reply_send(msg, &w);
		break;
	}
	case DEVCFG_RING_INFO:
	case DEVCFG_BLE_PARAM:
		reply_result(msg, cmd, magic, field, 5, 0);
		break;
	case DEVCFG_EXCEPTION:
	case DEVCFG_SET_INFO:
		reply_result(msg, cmd, magic, field, 2, 0);
		break;
	case DEVCFG_AUDIO_CONTROL:
		reply_result(msg, cmd, magic, field, 3, 0);
		break;
	default:
		G1_LOG_ERR("phone devcfg: unknown cmd %u\n", cmd);
		reply_result(msg, cmd, magic, field, 1, RESULT_NOT_SUPPORT);
		break;
	}
}

/* {1:4, 2:tick, 3:{1 secAuth=1}} with the notify flag, after the link is encrypted */
static void send_auth_push(void)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, DEVCFG_AUTH, link_next_seq());
	mark = pb_sub_begin(&w, 3);
	pb_put_varint(&w, 1, 1);
	pb_sub_end(&w, mark);
	link_notify(SID_DEVICE_CONFIG, w.buf, w.len);
}

static void devcfg_tick(struct ble_context *ctx)
{
	if (dc.auth_push_pending && link_authenticated() && !ctx->security_pending &&
	    k_uptime_get() >= dc.auth_push_due_ms) {
		dc.auth_push_pending = false;
		send_auth_push();
	}
	if (!link_active()) {
		dc.auth_push_pending = false;
	}
}

G2_SERVICE_DEFINE(device_config, .sid = SID_DEVICE_CONFIG, .handle = handle_device_config,
		  .tick = devcfg_tick);
