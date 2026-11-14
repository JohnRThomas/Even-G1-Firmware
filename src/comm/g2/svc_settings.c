/*
 * Phone protocol: settings (0x09) and the glasses' status reports.
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"

/* Firmware version string reported to the phone app for both lenses. It is the value the G2 layer
 * has reported since it was written and does not follow the build's VERSION file. */
#define FW_VERSION_STRING "2.4.0.0"

/* G1 brightness level range the G2 slider (1..50) is scaled to */
#define G1_BRIGHTNESS_MAX  42
#define APP_BRIGHTNESS_MAX 50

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
		 * temperatureUnit (1 C, 2 F)}; the time and weather cache is services.c's */
		struct pb_field f;
		int half = -1, fahrenheit = -1;

		if (pb_find(v, vlen, 4, &f)) {
			services_set_date_format((uint8_t)f.varint);
		}
		if (pb_find(v, vlen, 3, &f)) {
			half = f.varint != 0;
		}
		if (pb_find(v, vlen, 5, &f)) {
			fahrenheit = f.varint == 2;
		}
		services_set_display_units(ctx, half, fahrenheit);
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

/* G1 events 0x09 charging state, 0x0a battery percent, 0x12 brightness level */
static void settings_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	push_settings_event(ctx);
}

G2_SERVICE_DEFINE(settings, .sid = SID_SETTINGS, .handle = handle_settings,
		  .event = settings_event);
