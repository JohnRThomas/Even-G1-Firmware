/*
 * Phone protocol: service handlers.
 *
 * Every message is a protobuf whose first two fields are the command id (1)
 * and a request id (2, "magic") that the reply echoes. The handlers map each
 * service onto the G1 command handlers through g1_run(); what the G1 side
 * cannot do is acknowledged so the app keeps working, and listed in
 * ai_helpers/G2_PROTOCOL_WRITEUP.md.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include "system/logging.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/internal.h"
#include "comm/ble/proto.h"
#include "comm/ble/ble.h"
#include "main.h"
#include "system/monitor.h"
#include "system/system_state.h"
#include "services/production_test/production_test.h"
#include "services/storage/settings_records.h"

/* Firmware version string reported to the phone app for both lenses. It is the value the G2 layer has
 * reported since it was written and does not follow the build's VERSION file. */
#define FW_VERSION_STRING "2.4.0.0"

/* G1 brightness level range the G2 slider (1..50) is scaled to */
#define G1_BRIGHTNESS_MAX  42
#define APP_BRIGHTNESS_MAX 50

/* ---- device config (0x80) ---- */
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

/* ---- settings (0x09) ---- */
enum setting_cmd {
	SETTING_SET = 1,
	SETTING_READ = 2,
	SETTING_EVENT = 3,
	SETTING_DEVICE_ACK = 4,
	SETTING_APP_ACK = 5,
};

/* DeviceReceiveInfoFromAPP sub-messages */
enum setting_field {
	SET_BRIGHTNESS = 1,
	SET_Y = 2,
	SET_X = 3,
	SET_HEAD_UP = 4,
	SET_WEAR = 5,
	SET_SILENT = 6,
	SET_APP_PAGE = 7,
	SET_ADVANCED = 8,
	SET_UNITS = 9,
	SET_GESTURES = 10,
	SET_HAND = 11,
	SET_CONTROL = 12,
};

/* DeviceReceiveRequestFromAPP read-back fields */
enum readback_field {
	RB_TYPE = 1,
	RB_BRIGHTNESS = 2,
	RB_Y = 3,
	RB_X = 4,
	RB_LEFT_VERSION = 5,
	RB_RIGHT_VERSION = 6,
	RB_HEAD_UP = 7,
	RB_HEAD_UP_ANGLE = 8,
	RB_HEAD_UP_CALIB = 9,
	RB_WEAR = 10,
	RB_RUNNING = 11,
	RB_BATTERY = 12,
	RB_CHARGING = 13,
	RB_SILENT = 14,
	RB_LEFT_CALIB = 15,
	RB_RIGHT_CALIB = 16,
	RB_RECALIB_OK = 17,
	RB_AUTO_BRIGHTNESS = 18,
	RB_UNREAD = 19,
};

/* ---- state kept for the phone session ---- */
static struct {
	uint8_t pipe_role;         /* 0 both, 1 right, 2 left */
	int64_t last_heartbeat_ms;
	/* dashboard time/weather, re-sent to the G1 clock whenever a part changes */
	uint32_t utc_s;
	int64_t utc_ms;
	uint8_t weather_icon;
	int8_t temperature;
	uint8_t temp_unit;         /* 0 C, 1 F */
	uint8_t time_12h;
	uint8_t date_format;
	bool time_valid;
	/* module config */
	uint16_t screen_off_s;
	uint8_t language;
	/* "authenticated" push, sent once the link is encrypted */
	bool auth_push_pending;
	int64_t auth_push_due_ms;
} svc;

#define AUTH_PUSH_DELAY_MS 100

static uint8_t tx_payload[TX_PAYLOAD_MAX];
static uint8_t g1_resp[128];

/* ---- helpers ---- */

void reply_begin(struct pb_writer *w, uint32_t cmd, uint32_t magic)
{
	pb_writer_init(w, tx_payload, sizeof(tx_payload));
	if (cmd != 0) {
		pb_put_varint(w, 1, cmd);
	}
	pb_put_varint(w, 2, magic);
}

int reply_send(const struct link_msg *req, struct pb_writer *w)
{
	if (w->err) {
		G1_LOG_ERR("phone sid 0x%02x: reply too large\n", req->sid);
		return -ENOMEM;
	}
	return link_reply(req, w->buf, w->len);
}

/* reply {1 cmd, 2 magic, field {inner}} where inner is a sub-message; result 0 is implied */
int reply_sub(const struct link_msg *req, uint32_t cmd, uint32_t magic, uint32_t field,
	      const uint8_t *inner, size_t inner_len)
{
	struct pb_writer w;

	reply_begin(&w, cmd, magic);
	pb_put_bytes(&w, field, inner, inner_len);
	return reply_send(req, &w);
}

/* reply {1 cmd, 2 magic, field {result_field: code}} */
int reply_result(const struct link_msg *req, uint32_t cmd, uint32_t magic, uint32_t field,
		 uint32_t result_field, uint32_t code)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, field);
	if (code != 0) {
		pb_put_varint(&w, result_field, code);
	}
	pb_sub_end(&w, mark);
	return reply_send(req, &w);
}

/*
 * Runs a 20-byte style G1 command and returns its status byte (0xc9 ok), or
 * 0 if nothing was captured. `out` receives the first response packet.
 */
uint8_t g1_cmd(struct ble_context *ctx, const uint8_t *pkt, uint16_t len, const uint8_t **out,
	       uint8_t *out_len)
{
	uint16_t resp_len;
	const uint8_t *first;
	uint8_t first_len;

	g1_run(ctx, pkt, len, g1_resp, sizeof(g1_resp), &resp_len);
	first = g1_resp_first(g1_resp, resp_len, &first_len);
	if (out != NULL) {
		*out = first;
		*out_len = first_len;
	}
	return first != NULL && first_len >= 2 ? first[1] : 0;
}

/* G1 command with up to four argument bytes */
uint8_t g1_simple(struct ble_context *ctx, uint8_t cmd, int nargs, uint8_t a, uint8_t b, uint8_t c,
		  uint8_t d)
{
	uint8_t pkt[5] = {cmd, a, b, c, d};

	return g1_cmd(ctx, pkt, 1 + nargs, NULL, NULL);
}

/* G1 GET returning its value bytes (after cmd and status) */
const uint8_t *g1_get(struct ble_context *ctx, uint8_t cmd, uint8_t *len)
{
	uint8_t pkt[1] = {cmd};
	const uint8_t *out;
	uint8_t out_len;

	g1_cmd(ctx, pkt, 1, &out, &out_len);
	if (out == NULL || out_len < 2) {
		*len = 0;
		return NULL;
	}
	*len = out_len - 2;
	return out + 2;
}

/* G1 sub-command packet: [cmd, u16 len, seq, sub, payload...] */
uint8_t g1_subcmd(struct ble_context *ctx, uint8_t cmd, uint8_t seq, uint8_t sub,
		  const uint8_t *payload, uint8_t payload_len, const uint8_t **out,
		  uint8_t *out_len)
{
	uint8_t pkt[5 + 64];
	uint16_t len = 5 + payload_len;

	if (payload_len > sizeof(pkt) - 5) {
		return 0;
	}
	pkt[0] = cmd;
	pkt[1] = (uint8_t)len;
	pkt[2] = (uint8_t)(len >> 8);
	pkt[3] = seq;
	pkt[4] = sub;
	memcpy(&pkt[5], payload, payload_len);
	return g1_cmd(ctx, pkt, len, out, out_len);
}

static uint8_t app_to_g1_brightness(uint32_t level)
{
	if (level > APP_BRIGHTNESS_MAX) {
		level = APP_BRIGHTNESS_MAX;
	}
	return (uint8_t)((level * G1_BRIGHTNESS_MAX + APP_BRIGHTNESS_MAX / 2) / APP_BRIGHTNESS_MAX);
}

static uint32_t g1_to_app_brightness_percent(uint8_t level)
{
	if (level > G1_BRIGHTNESS_MAX) {
		level = G1_BRIGHTNESS_MAX;
	}
	return (level * 100 + G1_BRIGHTNESS_MAX / 2) / G1_BRIGHTNESS_MAX;
}

/* Sends the G1 dashboard time/weather packet from the cached values. */
static void push_time_weather(struct ble_context *ctx)
{
	uint8_t pkt[0x16];

	if (!svc.time_valid) {
		return;
	}
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = BLE_CMD_DASHBOARD_SET;
	pkt[1] = sizeof(pkt);
	pkt[2] = 0;
	pkt[3] = 0;
	pkt[4] = DASHBOARD_SUB_TIME_WEATHER;
	memcpy(&pkt[5], &svc.utc_s, 4);
	memcpy(&pkt[9], &svc.utc_ms, 8);
	pkt[0x11] = svc.weather_icon;
	pkt[0x12] = (uint8_t)svc.temperature;
	pkt[0x13] = svc.temp_unit;
	pkt[0x14] = svc.time_12h;
	pkt[0x15] = svc.date_format;
	g1_cmd(ctx, pkt, sizeof(pkt), NULL, NULL);
}

void services_set_weather(struct ble_context *ctx, uint8_t icon, int temperature_c)
{
	int t = svc.temp_unit ? temperature_c * 9 / 5 + 32 : temperature_c;

	svc.weather_icon = icon;
	svc.temperature = (int8_t)(t > 127 ? 127 : t < -128 ? -128 : t);
	push_time_weather(ctx);
}

void services_set_display_units(struct ble_context *ctx, int half_day, int temp_fahrenheit)
{
	if (half_day >= 0) {
		svc.time_12h = half_day != 0;
	}
	if (temp_fahrenheit >= 0) {
		svc.temp_unit = temp_fahrenheit != 0;
	}
	push_time_weather(ctx);
}

/* ---- 0x80 device config ---- */

static void handle_device_config(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				 uint32_t magic, const uint8_t *sub, uint32_t sub_len)
{
	uint32_t field = devcfg_field(cmd);

	switch (cmd) {
	case DEVCFG_AUTH: {
		/* AuthMgr {1 secAuth, 2 phoneType (3 iOS, 4 Android)}; reply {1 secAuth=1} */
		uint32_t phone = pb_get_varint(sub, sub_len, 2, 4);

		link_set_authenticated(true);
		svc.last_heartbeat_ms = k_uptime_get();
		svc.auth_push_due_ms = k_uptime_get() + AUTH_PUSH_DELAY_MS;
		svc.auth_push_pending = true;
		reply_sub(msg, cmd, magic, field, NULL, 0);
		/* the G1 session: MTU set marks it established, device info records the phone type
		 */
		g1_simple(ctx, BLE_CMD_MTU_SET, 1, 0xfb, 0, 0, 0);
		g1_simple(ctx, BLE_CMD_DEVICE_INFO_GET, 1, phone == 3 ? 2 : 1, 0, 0, 0);
		break;
	}
	case DEVCFG_ROLE:
		svc.pipe_role = (uint8_t)pb_get_varint(sub, sub_len, 1, 0);
		reply_result(msg, cmd, magic, field, 2, 0);
		break;
	case DEVCFG_HEARTBEAT:
		svc.last_heartbeat_ms = k_uptime_get();
		reply_sub(msg, cmd, magic, field, NULL, 0);
		break;
	case DEVCFG_TIME_SYNC: {
		/* TimeSync {1 unix seconds, 2 time zone in 15-minute units (sint32)} */
		svc.utc_s = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		svc.utc_ms = (int64_t)svc.utc_s * 1000;
		svc.time_valid = svc.utc_s != 0;
		reply_sub(msg, cmd, magic, field, NULL, 0);
		push_time_weather(ctx);
		break;
	}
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

/* ---- 0x09 settings ---- */

/* Appends the read-back sub-message (field 4) from the G1 state. */
static void put_settings_readback(struct ble_context *ctx, struct pb_writer *w, uint32_t type,
				  bool with_type)
{
	struct GlassesState *gs = get_dashboard_state();
	size_t mark = pb_sub_begin(w, 4);
	const uint8_t *v;
	uint8_t len;

	if (with_type) {
		pb_put_varint(w, RB_TYPE, type);
	}
	v = g1_get(ctx, BLE_CMD_BRIGHTNESS_GET, &len);
	if (v != NULL && len >= 2) {
		pb_put_varint(w, RB_BRIGHTNESS, g1_to_app_brightness_percent(v[0]));
		pb_put_varint(w, RB_AUTO_BRIGHTNESS, v[1]);
	}
	v = g1_get(ctx, BLE_CMD_RASTER_CONFIG_GET, &len);
	if (v != NULL && len >= 2) {
		pb_put_varint(w, RB_Y, v[0]);
		pb_put_varint(w, RB_X, v[1]);
	}
	pb_put_string(w, RB_LEFT_VERSION, FW_VERSION_STRING);
	pb_put_string(w, RB_RIGHT_VERSION, FW_VERSION_STRING);
	v = g1_get(ctx, BLE_CMD_HEAD_UP_ANGLE_GET, &len);
	if (v != NULL && len >= 2) {
		pb_put_varint(w, RB_HEAD_UP, v[1]);
		pb_put_varint(w, RB_HEAD_UP_ANGLE, v[0]);
	}
	v = g1_get(ctx, BLE_CMD_WEAR_DETECTION_GET, &len);
	if (v != NULL && len >= 1) {
		pb_put_varint(w, RB_WEAR, v[0]);
	}
	pb_put_varint(w, RB_RUNNING, gs->dashboard_mode != 0);
	v = g1_get(ctx, BLE_CMD_DEVICE_INFO_GET, &len);
	if (v != NULL && len >= 1) {
		pb_put_varint(w, RB_BATTERY, v[0]);
	}
	pb_put_varint(w, RB_CHARGING, ctx->charging);
	v = g1_get(ctx, BLE_CMD_SILENT_MODE_GET, &len);
	if (v != NULL && len >= 1) {
		pb_put_varint(w, RB_SILENT, v[0] == 12);
	}
	v = g1_get(ctx, BLE_CMD_NOTIF_COUNT_GET, &len);
	if (v != NULL && len >= 1) {
		pb_put_varint(w, RB_UNREAD, v[0]);
	}
	pb_sub_end(w, mark);
}

/* Applies one DeviceReceiveInfoFromAPP sub-message; returns the result code. */
static uint32_t apply_setting(struct ble_context *ctx, uint32_t field, const uint8_t *v,
			      uint32_t vlen)
{
	const uint8_t *cur;
	uint8_t len;
	uint8_t a[4];

	switch (field) {
	case SET_BRIGHTNESS: {
		/* {1 autoAdjust, 2 level, 3 leftCal, 4 rightCal} */
		struct pb_field f;
		uint8_t level = G1_BRIGHTNESS_MAX / 2, auto_on = 0;

		cur = g1_get(ctx, BLE_CMD_BRIGHTNESS_GET, &len);
		if (cur != NULL && len >= 2) {
			level = cur[0];
			auto_on = cur[1];
		}
		if (pb_find(v, vlen, 2, &f)) {
			level = app_to_g1_brightness((uint32_t)f.varint);
		}
		if (pb_find(v, vlen, 1, &f)) {
			auto_on = f.varint != 0;
		}
		g1_simple(ctx, BLE_CMD_BRIGHTNESS_SET, 2, level, auto_on, 0, 0);
		return 0;
	}
	case SET_Y:
	case SET_X: {
		/* {1 level}: display height (Y) or distance (X) gear */
		uint8_t height = 0, distance = 0;

		cur = g1_get(ctx, BLE_CMD_RASTER_CONFIG_GET, &len);
		if (cur != NULL && len >= 2) {
			height = cur[0];
			distance = cur[1];
		}
		if (field == SET_Y) {
			height = (uint8_t)pb_get_varint(v, vlen, 1, height);
		} else {
			distance = (uint8_t)pb_get_varint(v, vlen, 1, distance);
		}
		a[0] = 1;
		a[1] = height > 8 ? 8 : height;
		a[2] = distance > 9 ? 9 : distance;
		g1_subcmd(ctx, BLE_CMD_HARDWARE_SET, 0, HW_SUB_HEIGHT_DEPTH, a, 3, NULL, NULL);
		return 0;
	}
	case SET_HEAD_UP: {
		/* {1 switch, 2 angle, 3 calibSwitch, 4 calib} */
		struct pb_field f;
		uint8_t angle = 30, on = 1;

		cur = g1_get(ctx, BLE_CMD_HEAD_UP_ANGLE_GET, &len);
		if (cur != NULL && len >= 2) {
			angle = cur[0];
			on = cur[1];
		}
		if (pb_find(v, vlen, 2, &f)) {
			angle = (uint8_t)f.varint;
		}
		if (pb_find(v, vlen, 1, &f)) {
			on = f.varint != 0;
		}
		g1_simple(ctx, BLE_CMD_HEAD_UP_ANGLE_SET, 2, angle, on, 0, 0);
		if (pb_find(v, vlen, 3, &f)) {
			/* calibration: enable with the current pitch as the new base, or clear */
			if (f.varint) {
				a[0] = 1;
				a[1] = (uint8_t)pb_get_varint(v, vlen, 4, 1);
				g1_subcmd(ctx, BLE_CMD_HEAD_UP_CALIBRATION, 0, 2, a, 2, NULL, NULL);
			} else {
				g1_subcmd(ctx, BLE_CMD_HEAD_UP_CALIBRATION, 0, 1, NULL, 0, NULL,
					  NULL);
			}
		}
		return 0;
	}
	case SET_WEAR:
		g1_simple(ctx, BLE_CMD_WEAR_DETECTION_SET, 1, pb_get_varint(v, vlen, 1, 0) != 0, 0,
			  0, 0);
		return 0;
	case SET_SILENT:
		g1_simple(ctx, BLE_CMD_SILENT_MODE_SET, 2, pb_get_varint(v, vlen, 1, 0) ? 12 : 10,
			  0, 0, 0);
		return 0;
	case SET_ADVANCED:
		/* {1 killAllFeature}: close whatever is running */
		if (pb_get_varint(v, vlen, 1, 0)) {
			g1_simple(ctx, BLE_CMD_BITMAP_HIDE, 0, 0, 0, 0, 0);
		}
		return 0;
	case SET_UNITS: {
		/* {1 unitFormat, 2 distanceUnit, 3 timeFormat (1 = 12 h), 4 dateFormat, 5
		 * temperatureUnit (1 C, 2 F)} */
		struct pb_field f;

		if (pb_find(v, vlen, 3, &f)) {
			svc.time_12h = f.varint != 0;
		}
		if (pb_find(v, vlen, 4, &f)) {
			svc.date_format = (uint8_t)f.varint;
		}
		if (pb_find(v, vlen, 5, &f)) {
			svc.temp_unit = f.varint == 2;
		}
		push_time_weather(ctx);
		return 0;
	}
	case SET_APP_PAGE:
	case SET_GESTURES:
	case SET_HAND:
	case SET_CONTROL:
		/* no G1 counterpart: accepted and ignored */
		return 0;
	default:
		return RESULT_NOT_SUPPORT;
	}
}

static void handle_settings(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;

	switch (cmd) {
	case SETTING_SET: {
		/* every write carries one sub-message; the ack echoes it */
		struct pb_reader r;
		struct pb_field f;
		size_t mark;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 3);
		pb_reader_init(&r, sub, sub_len);
		while (sub != NULL && pb_next(&r, &f)) {
			if (f.wire == PB_WIRE_BYTES) {
				apply_setting(ctx, f.num, f.data, f.len);
				pb_put_bytes(&w, f.num, f.data, f.len);
			}
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case SETTING_READ: {
		uint32_t type;

		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		type = (uint32_t)pb_get_varint(sub, sub_len, 1, 1);
		reply_begin(&w, cmd, magic);
		put_settings_readback(ctx, &w, type, true);
		reply_send(msg, &w);
		break;
	}
	case SETTING_APP_ACK:
		break;
	default:
		reply_begin(&w, SETTING_DEVICE_ACK, magic);
		reply_send(msg, &w);
		break;
	}
}

/*
 * Pushes the settings read-back unprompted (battery, charging, brightness changes): the G2's
 * status report is type 2 with the read-back in field 4 (captured: "08 02 10 a6 01 22 ...");
 * type 3 is its recalibration / silent mode notice.
 */
static void push_settings_event(struct ble_context *ctx)
{
	struct pb_writer w;

	if (!link_authenticated()) {
		return;
	}
	reply_begin(&w, SETTING_READ, link_next_seq());
	put_settings_readback(ctx, &w, 0, false);
	if (!w.err) {
		link_notify(SID_SETTINGS, w.buf, w.len);
	}
}

/* ---- 0x10 onboarding ---- */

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

/* ---- 0x81 charging case ---- */

static void handle_case(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	size_t mark;

	/* {3:{}} asks for the case battery; the reply is {3:{1 soc}} */
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, 3);
	pb_put_varint(&w, 1, get_pt_level());
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/* ---- 0x20 module configure ---- */

/* G2 language index -> G1 language code (gui_strings.c) */
static uint8_t g1_language(uint32_t app_index)
{
	static const uint8_t map[] = {
		[0] = 0,  /* English */
		[1] = 6,  /* German */
		[2] = 5,  /* French */
		[3] = 7,  /* Spanish */
		[4] = 14, /* Italian */
		[5] = 3,  /* Japanese */
		[6] = 1,  /* Chinese (traditional): the one Chinese table */
		[7] = 1,  /* Chinese (simplified) */
		[8] = 4,  /* Korean */
	};

	return app_index < ARRAY_SIZE(map) ? map[app_index] : 0;
}

static void handle_module_config(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				 uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;

	switch (cmd) {
	case 0: {
		/* {3:{1 languageIndex}}: UI language */
		uint8_t a[1];

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		svc.language = (uint8_t)pb_get_varint(sub, sub_len, 1, 0);
		a[0] = g1_language(svc.language);
		g1_subcmd(ctx, BLE_CMD_LANGUAGE_SET, 0, 1, a, 1, NULL, NULL);
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 3, sub, sub_len);
		reply_send(msg, &w);
		break;
	}
	case 1:
		/* read the dashboard auto-close time */
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 4);
		pb_put_varint(&w, 1, svc.screen_off_s);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case 2:
		/* set it; the G1 dashboard has no such timer, the value is kept for read-back */
		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		svc.screen_off_s = (uint16_t)pb_get_varint(sub, sub_len, 1, svc.screen_off_s);
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 4, sub, sub_len);
		reply_send(msg, &w);
		break;
	default:
		link_ack(msg, FRAME_STATUS_OK);
		break;
	}
}

/* ---- dispatch ---- */

bool services_mirrored(const struct link_msg *msg)
{
	switch (msg->sid) {
	case SID_DEVICE_CONFIG:
		/* each lens has its own session with the phone; but the app sets the time on
		 * the right lens only, and both lenses show it */
		return pb_get_varint(msg->payload, msg->len, 1, 0) == DEVCFG_TIME_SYNC;
	case SID_CASE:
	case SID_APP_SYNC:
	/* the app's view of the right lens's log and files, and the update engine: the left
	 * lens has no way to answer */
	case SID_LOGGER:
	case SID_TRACEPOINT:
	case SID_OTA_CMD:
	case SID_OTA_DATA:
	case SID_OTA_EXPORT_CMD:
	case SID_OTA_EXPORT_DATA:
	case SID_FILE_EXPORT_CMD:
	case SID_FILE_EXPORT_DATA:
		return false;
	default:
		return true;
	}
}

void services_init(void)
{
	apps_init();
	memset(&svc, 0, sizeof(svc));
	svc.screen_off_s = 30;
	svc.temp_unit = 0;
	svc.time_12h = 1;
}

void services_handle(struct ble_context *ctx, struct link_msg *msg)
{
	uint32_t cmd = (uint32_t)pb_get_varint(msg->payload, msg->len, 1, 0);
	uint32_t magic = (uint32_t)pb_get_varint(msg->payload, msg->len, 2, 0);
	const uint8_t *sub;
	uint32_t sub_len;

	G1_LOG_INF("phone rx sid 0x%02x cmd %u magic %u len %d flags 0x%02x origin %d\n", msg->sid,
		   cmd, magic, msg->len, msg->flags, msg->origin);
	/* a mirrored message passed the master's check */
	if (msg->sid != SID_DEVICE_CONFIG && msg->origin != LINK_FROM_MASTER &&
	    !link_authenticated()) {
		G1_LOG_ERR("phone sid 0x%02x before authentication\n", msg->sid);
		link_ack(msg, FRAME_STATUS_ERR);
		return;
	}
	switch (msg->sid) {
	case SID_DEVICE_CONFIG:
		sub = pb_get_bytes(msg->payload, msg->len, devcfg_field(cmd), &sub_len);
		handle_device_config(ctx, msg, cmd, magic, sub, sub_len);
		break;
	case SID_SETTINGS:
		handle_settings(ctx, msg, cmd, magic);
		break;
	case SID_ONBOARDING:
		handle_onboarding(ctx, msg, cmd, magic);
		break;
	case SID_CASE:
		handle_case(ctx, msg, cmd, magic);
		break;
	case SID_MODULE_CONFIG:
		handle_module_config(ctx, msg, cmd, magic);
		break;
	default:
		apps_handle(ctx, msg, cmd, magic);
		break;
	}
}

/* ---- glasses-originated G1 packets ---- */

/*
 * The app listens to the right lens only. The slave hands its events to the master
 * (services_event_for_master()), except the status ones each lens pushes on its own link
 * and its link's own events; audio and debug stay on each lens. Some events both lenses
 * raise for one occurrence, as they keep their state in step: the master reports the first
 * of the two copies and drops the other one when it comes within EVENT_PAIR_MS.
 */
#define EVENT_PAIR_MS 1500

static struct {
	int64_t ms; /* 0: free */
	uint8_t code;
	bool from_slave;
} event_seen[6];

/* events about the state the lenses share (exit, dashboard, onboarding, wear, case ...) */
static bool event_both_lenses(uint8_t code)
{
	switch (code) {
	case 0x00: /* running app exited */
	case 0x02: /* head up */
	case 0x03: /* head down */
	case 0x06: /* worn */
	case 0x07: /* taken off */
	case 0x08: /* in the case, lid open */
	case 0x0b: /* in the case, lid closed */
	case 0x0e: /* case charging state */
	case 0x0f: /* case battery */
	case 0x10: /* onboarding */
	case 0x13:
	case 0x14:
	case 0x15:
	case 0x16:
	case 0x18: /* recording ended */
	case 0x1e: /* dashboard shown */
	case 0x1f: /* dashboard closed */
		return true;
	default:
		return false;
	}
}

/* True if the other lens's copy of this event was reported already. */
static bool event_paired(uint8_t code, bool from_slave)
{
	int64_t now = k_uptime_get();
	size_t slot = 0;

	for (size_t i = 0; i < ARRAY_SIZE(event_seen); i++) {
		if (event_seen[i].ms != 0 && now - event_seen[i].ms > EVENT_PAIR_MS) {
			event_seen[i].ms = 0;
		}
		if (event_seen[i].ms != 0 && event_seen[i].code == code &&
		    event_seen[i].from_slave != from_slave) {
			event_seen[i].ms = 0;
			return true;
		}
		if (event_seen[i].ms < event_seen[slot].ms) {
			slot = i;
		}
	}
	event_seen[slot].ms = now;
	event_seen[slot].code = code;
	event_seen[slot].from_slave = from_slave;
	return false;
}

static void event_dispatch(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	switch (pkt[0]) {
	case BLE_CMD_EVENT:
		if (len < 3) {
			return;
		}
		switch (pkt[1]) {
		case 0x09: /* charging state */
		case 0x0a: /* battery percent */
		case 0x12: /* brightness level */
			push_settings_event(ctx);
			break;
		default:
			apps_event(ctx, pkt, len);
			break;
		}
		break;
	case BLE_CMD_DEBUG:
		break;
	default:
		apps_event(ctx, pkt, len);
		break;
	}
}

void services_event(const uint8_t *pkt, uint16_t len)
{
	struct ble_context *ctx = &get_dashboard_state()->ble_context;

	if (len == 0 || !link_authenticated()) {
		return;
	}
	if (is_master() == 1 && pkt[0] == BLE_CMD_EVENT && len >= 3 && event_both_lenses(pkt[1]) &&
	    event_paired(pkt[1], false)) {
		return;
	}
	event_dispatch(ctx, pkt, len);
}

void services_peer_event(const uint8_t *pkt, uint16_t len)
{
	struct ble_context *ctx = &get_dashboard_state()->ble_context;

	if (len < 3 || pkt[0] != BLE_CMD_EVENT || !link_authenticated()) {
		return;
	}
	if (event_both_lenses(pkt[1]) && event_paired(pkt[1], true)) {
		G1_LOG_WRN("event 0x%02x of the slave: reported already\n", pkt[1]);
		return;
	}
	G1_LOG_WRN("event 0x%02x of the slave\n", pkt[1]);
	event_dispatch(ctx, pkt, len);
}

bool services_event_for_master(const uint8_t *pkt, uint16_t len)
{
	if (len < 3 || pkt[0] != BLE_CMD_EVENT) {
		return false;
	}
	switch (pkt[1]) {
	case 0x09: /* charging state, battery, brightness: this lens's status push */
	case 0x0a:
	case 0x12:
	case 0x11: /* this lens's phone link bound */
		return false;
	default:
		return true;
	}
}

void services_event_follow(const uint8_t *pkt, uint16_t len)
{
	event_dispatch(&get_dashboard_state()->ble_context, pkt, len);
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

void services_tick(struct ble_context *ctx)
{
	if (svc.auth_push_pending && link_authenticated() && !ctx->security_pending &&
	    k_uptime_get() >= svc.auth_push_due_ms) {
		svc.auth_push_pending = false;
		send_auth_push();
	}
	if (!link_active()) {
		svc.auth_push_pending = false;
	}
	apps_tick(ctx);
}
