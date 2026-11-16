/*
 * Phone protocol: settings (0x09) and the glasses' status reports.
 *
 * G2SettingPackage {1 commandId, 2 magic, 3 DeviceReceiveInfoFromAPP (a write), 4
 * DeviceReceiveRequestFromAPP (the status), 5 DeviceSendInfoToAPP (a notice)} (app 2.4.0
 * protos.md, g2_setting). A write carries one member of DeviceReceiveInfoFromAPP and is
 * answered with itself; a read is answered with the full status, which the glasses also push
 * on their own when it changes (battery, charging, brightness, the dashboard opening or
 * closing). The app writes to the right lens; the lens bus runs every message on the left
 * lens too, so both hold the same settings and show the same screen. The phone hears the
 * right lens only: reports and notices go out from there.
 *
 * As on a G2 (firmware 2.3.0.24, setting.c and pb_service_setting.c), the member present tells
 * a write (3) from a read (4), whatever the command id, and a message whose magic is that of
 * the message before it is ignored.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "main.h"
#include "system/logging.h"
#include "system/monitor.h"
#include "comm/ble/report.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_settings.h"
#include "comm/g2/svc_onboarding.h"
#include "drivers/display/jbd_panel.h"
#include "services/imu/imu_fusion.h"
#include "services/notifications/notify.h"
#include "services/storage/file_storage.h"
#include "services/storage/flash_settings.h"
#include "services/storage/setting_store.h"
#include "services/tasks/tasks.h"
#include "system/retained_mem.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"
#include "ui/screens/ui_bitmap.h"
#include "ui/sys_menu.h"

/* Firmware version string reported to the phone app for both lenses. It is the value the G2 layer
 * has reported since it was written and does not follow the build's VERSION file. */
#define FW_VERSION_STRING "2.4.0.0"

/* g2_settingCommandId */
enum setting_cmd {
	SETTING_SET = 1,        /* DeviceReceiveInfo */
	SETTING_READ = 2,       /* DeviceReceiveRequest: read, and the status report */
	SETTING_NOTICE = 3,     /* DeviceSendToAPP */
	SETTING_DEVICE_ACK = 4, /* DeviceRespondToAPP */
	SETTING_APP_ACK = 5,    /* AppRespondToDevice */
};

/* DeviceReceiveInfoFromAPP members */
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
	SET_SHORTCUT = 13, /* APP_Send_Shortcut_Setting: firmware 2.3.2.14 and later */
};

/* DeviceReceiveRequestFromAPP: the status */
enum status_field {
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
	RB_COUNT
};

/* DeviceSendInfoToAPP, a oneof: the member tells the notices apart */
enum notice_field {
	NOTICE_RECALIBRATION = 1, /* currentRecalibrationStatus */
	NOTICE_SILENT = 2,        /* silentModeSwitch */
};

/* the app's brightness level (a G2 keeps it 2..100 and even) and the panel's 0..42 */
#define LEVEL_MIN              2
#define LEVEL_MAX              100
#define PANEL_LEVEL_MAX        42
/* a calibration step dims a lens by 3 %: 10, the G2's limit, is the G1's lowest coefficient 70 */
#define CALIBRATION_MAX        10
#define CALIBRATION_PCT        3
#define HEAD_UP_ANGLE_MAX      60
/* G1 screens and modes */
#define SCREEN_SETTING_DISPLAY 15 /* the dashboard drawn at the display position */
#define SCREEN_CALIBRATION     17 /* head-up zero position */
#define DISPLAY_NORMAL         10
#define DISPLAY_SILENT         12
#define STARTUP_HEAD_UP        0 /* get_dashboard_startup_mode(): head up opens the dashboard */
#define STARTUP_MANUAL         1
#define STARTUP_DOUBLE_TAP     2
/* the setting display closes this long after the last write that showed it */
#define SETTING_DISPLAY_S      10
/* what the app set going is looked at this often: the silent-mode notice, given up when it
 * has not come up after a while, and the dashboard asked for, likewise */
#define POLL_MS                200
#define SILENT_NOTICE_MAX_MS   6000
#define DASHBOARD_ASK_MAX_MS   3000

static struct {
	uint8_t read_type; /* settingInfoType of the last read, copied into the status (4.1) */
	bool recalibrated; /* headUpRecalibrationSuccess (4.17) */
	/* the magic of the message before; a G2 keeps it for as long as it runs */
	uint32_t last_magic;
	/* the app switched silent mode: its notice is to be followed (SILENT_*) */
	uint8_t silent_notice;
	bool silent_notice_seen;
	int64_t silent_notice_ms;
	/* when the dashboard was asked for (show_dashboard()), 0: not, or it has come */
	int64_t dashboard_asked_ms;
} st;

/* st.silent_notice */
enum {
	SILENT_NONE = 0,
	SILENT_TURNED_ON,  /* the "silent mode on" notice is up or about to be */
	SILENT_TURNED_OFF, /* the "silent mode off" notice */
};

static struct k_timer setting_display_timer;
static struct k_timer poll_timer;
/* pushes are built here: a write's answer is being built in the shared reply buffer meanwhile */
static uint8_t push_buf[96];

static uint8_t panel_level(uint32_t level)
{
	return (uint8_t)((level * PANEL_LEVEL_MAX + LEVEL_MAX / 2) / LEVEL_MAX);
}

static uint32_t app_level(uint8_t panel)
{
	uint32_t level = ((panel * LEVEL_MAX + PANEL_LEVEL_MAX / 2) / PANEL_LEVEL_MAX) & ~1u;

	return CLAMP(level, LEVEL_MIN, LEVEL_MAX);
}

/* autoBrightnessLevel: the level the app wrote while the panel is at it, else the panel's own
 * (the light sensor's, as a G2 reports the level its sensor sets) */
static uint32_t brightness_level(const struct jbd_panel_context *p)
{
	if (p->app_brightness != 0 && panel_level(p->app_brightness) == p->panel_brightness_level) {
		return p->app_brightness;
	}
	return app_level(p->panel_brightness_level);
}

/* the gauge's 93..96 % are the G1's last steps to full (as its battery report counts them) */
static uint32_t battery_percent(const struct GlassesState *gs)
{
	switch (gs->battery_left) {
	case 93:
		return gs->battery_soc_flag ? 95 : 94;
	case 94:
		return gs->battery_soc_flag ? 97 : 96;
	case 95:
		return 98;
	case 96:
		return 99;
	default:
		return MIN(gs->battery_left, 100);
	}
}

/* Appends the status (field 4); like a G2, fields at 0 are left out. */
static void put_status(struct pb_writer *w)
{
	struct GlassesState *gs = get_dashboard_state();
	uint32_t v[RB_COUNT] = {0};
	size_t mark = pb_sub_begin(w, 4);

	v[RB_TYPE] = st.read_type;
	v[RB_BRIGHTNESS] = brightness_level(&gs->panel);
	v[RB_Y] = gs->panel.height_level;
	v[RB_X] = gs->panel.distance_level;
	v[RB_HEAD_UP] = get_dashboard_startup_mode() == STARTUP_HEAD_UP;
	v[RB_HEAD_UP_ANGLE] = gs->imu.level;
	v[RB_WEAR] = gs->check_mode != 0;
	/* deviceRunningStatus: a G2 sets it while its dashboard runs */
	v[RB_RUNNING] = gs->dashboard_ts->dashboard_on != 0;
	v[RB_BATTERY] = battery_percent(gs);
	v[RB_CHARGING] = gs->ble_context.charging != 0;
	v[RB_SILENT] = gs->display_mode == DISPLAY_SILENT;
	v[RB_LEFT_CALIB] = gs->panel.brightness_calibration & 0x0f;
	v[RB_RIGHT_CALIB] = gs->panel.brightness_calibration >> 4;
	v[RB_RECALIB_OK] = st.recalibrated;
	v[RB_AUTO_BRIGHTNESS] = gs->opt3007_context.auto_brightness != 0;
	/* the notifications the glasses keep, the one shown included (a G2's
	 * SVC_ANCC_GetNotifCount(), setting_build_full_status_package 0x4aa24e) */
	v[RB_UNREAD] = count_messages();
	for (uint32_t i = RB_TYPE; i < RB_COUNT; i++) {
		if (i == RB_LEFT_VERSION || i == RB_RIGHT_VERSION) {
			pb_put_string(w, i, FW_VERSION_STRING);
		} else if (v[i] != 0) {
			pb_put_varint(w, i, v[i]);
		}
	}
	pb_sub_end(w, mark);
}

/* Starts a push {1 cmd, 2 the lens's own counter}; false if this lens does not report. */
static bool push_begin(struct pb_writer *w, uint32_t cmd)
{
	if (is_master() != 1 || !link_authenticated()) {
		return false;
	}
	pb_writer_init(w, push_buf, sizeof(push_buf));
	pb_put_varint(w, 1, cmd);
	pb_put_varint(w, 2, link_next_seq());
	return true;
}

static void push_send(struct pb_writer *w)
{
	if (!w->err) {
		link_notify(SID_SETTINGS, w->buf, w->len);
	}
}

/* The status report: the read's answer, pushed. */
static void push_status(void)
{
	struct pb_writer w;

	if (push_begin(&w, SETTING_READ)) {
		put_status(&w);
		push_send(&w);
	}
}

/* {1: 3, 5: {member: value}}; the member is written even when the value is 0 */
static void push_notice(uint32_t member, uint32_t value)
{
	struct pb_writer w;
	size_t mark;

	if (push_begin(&w, SETTING_NOTICE)) {
		mark = pb_sub_begin(&w, 5);
		pb_put_varint(&w, member, value);
		pb_sub_end(&w, mark);
		push_send(&w);
	}
}

/* Opens a persistent screen. update_persist_task_status() does not restart a stopped task of
 * the same id, which a page opened a second time is. */
static void open_screen(struct GlassesState *gs, uint8_t screen)
{
	if (gs->task_status->task == screen && gs->task_status->status == 1) {
		gs->task_status->task = 0;
	}
	/* the dashboard makes way the way it does for a task the phone starts */
	if (gs->dashboard_mode == 6 && !gs->dashboard_ts->exit_pending) {
		gs->dashboard_ts->exit_pending = 1;
	}
	update_persist_task_status(gs, screen, 2);
}

static void setting_display_expired(struct k_timer *timer)
{
	get_dashboard_state()->raster_height_cfg[0] = 0;
}

/*
 * The setting display: a G2 shows its dashboard while the user changes the display position
 * or when the app asks for the display (setting_display_start). On the G1 that is the raster
 * height screen, the dashboard drawn at the configured position, here closed a while after
 * the last write since the app sends no "done".
 */
static void show_setting_display(struct GlassesState *gs)
{
	/* it replaces nothing but the dashboard (a G2 then only keeps its own dashboard up) */
	if (gs->display_mode == DISPLAY_SILENT ||
	    (gs->dashboard_mode > 1 && gs->dashboard_mode != 6 &&
	     gs->dashboard_mode != SCREEN_SETTING_DISPLAY)) {
		return;
	}
	gs->dashboard_ts->dashboard_on = 1;
	gs->raster_height_cfg[0] = 1;
	open_screen(gs, SCREEN_SETTING_DISPLAY);
	k_timer_start(&setting_display_timer, K_SECONDS(SETTING_DISPLAY_S), K_NO_WAIT);
}

/*
 * A G2 starts its dashboard to show the result of a write made while nothing is displayed
 * (RequestDisplayStartUp(1), 0x46bd10; refused in silent mode, SVC_Settings_AppLaunchCheck
 * 0x46f402). The master opens it from idle and has the slave follow (ui/screen_task.c); it
 * stays up until its auto-close time or a double tap, as a G2's does.
 */
static void show_dashboard(struct GlassesState *gs)
{
	/* not while the glasses are off the head: a G2 runs its dashboard then with the
	 * graphics off, here there is nothing to run */
	if (is_master() != 1 || gs->display_mode == DISPLAY_SILENT || is_task_running(gs) ||
	    !get_wearing_state()) {
		return;
	}
	gs->dashboard_ts->dashboard_hold = DASHBOARD_HOLD_PHONE;
	st.dashboard_asked_ms = k_uptime_get();
	k_timer_start(&poll_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
}

/* leftCalibration / rightCalibration: a G2 keeps one side, the other goes back to 0; the lens
 * of that side is dimmed with the G1's brightness coefficient */
static void set_calibration(struct GlassesState *gs, bool left, uint32_t level)
{
	bool own = (is_master() == 1) != left;

	level = MIN(level, CALIBRATION_MAX);
	gs->panel.brightness_calibration = (uint8_t)(left ? level : level << 4);
	gs->panel.brightness_percent = (uint8_t)(100 - (own ? level * CALIBRATION_PCT : 0));
	set_brightness_to_panel_reg_in_running(gs->panel.panel_brightness_level);
}

/* DeviceReceive_Brightness {1 autoAdjust, 2 brightnessLevel, 3 leftCalibration, 4
 * rightCalibration}, a oneof. A level or a calibration written while nothing is displayed
 * brings the dashboard up to show it (G2 0x4701c0). */
static void set_brightness(struct GlassesState *gs, const uint8_t *v, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;

	pb_reader_init(&r, v, len);
	while (pb_next(&r, &f)) {
		if (f.wire != PB_WIRE_VARINT) {
			continue;
		}
		switch (f.num) {
		case 1:
			gs->opt3007_context.auto_brightness = f.varint != 0;
			break;
		case 2: {
			/* kept as written, 2..100 and even (G2 setting_manual_brightness) */
			uint32_t level = (uint32_t)CLAMP(f.varint, LEVEL_MIN, LEVEL_MAX) & ~1u;

			gs->panel.app_brightness = (uint8_t)level;
			gs->panel.set_brightness_cb(&gs->panel, panel_level(level));
			show_dashboard(gs);
			break;
		}
		case 3:
		case 4:
			set_calibration(gs, f.num == 3, (uint32_t)f.varint);
			show_dashboard(gs);
			break;
		default:
			break;
		}
	}
	storage_commit_request(0, 0);
}

/* headUpCalibrationSwitch: 1 shows the zero-position page ("look ahead, tap the touchpad") and
 * tells the app it is calibrating (status 0); 0 closes it (status 1), as a G2 does */
static void set_calibration_page(struct GlassesState *gs, bool on)
{
	uint8_t *cfg = gs->horiz_pitch_cfg;

	if (on) {
		if (cfg[0]) {
			return;
		}
		cfg[0] = 1;
		cfg[1] = 0;
		st.recalibrated = false;
		open_screen(gs, SCREEN_CALIBRATION);
		push_notice(NOTICE_RECALIBRATION, 0);
	} else if (cfg[0]) {
		cfg[0] = 0;
		st.recalibrated = false;
		push_notice(NOTICE_RECALIBRATION, 1);
		push_status();
	}
}

/* A tap on the calibration page takes the head's pitch as the new zero, as the page says. */
static void confirm_calibration(struct GlassesState *gs)
{
	if (!gs->horiz_pitch_cfg[0] || gs->horiz_pitch_cfg[1]) {
		return;
	}
	gs->imu.base = (int)imu_pitch_x100;
	gs->horiz_pitch_cfg[1] = 1;
	storage_commit_request(0, 0);
	st.recalibrated = true;
	push_status();
}

/* DeviceReceive_Head_UP_Setting {1 headUpSwitch, 2 headUpAngle, 3 headUpCalibrationSwitch, 4
 * headUpCalibration}, a oneof. The switch is the G1's dashboard start-up mode (head up or not);
 * member 4 is acknowledged only: a G2 (2.2.6.10) acts on 1 to 3. */
static void set_head_up(struct GlassesState *gs, const uint8_t *v, uint32_t len)
{
	struct pb_field f;

	if (pb_find(v, len, 1, &f)) {
		/* queued to the flash thread, which drops a mode already set; off leaves the
		 * double-tap mode (2) alone */
		if (f.varint != 0) {
			upgradeDashboardStartupModeInfoToFlash(STARTUP_HEAD_UP);
		} else if (get_dashboard_startup_mode() != STARTUP_DOUBLE_TAP) {
			upgradeDashboardStartupModeInfoToFlash(STARTUP_MANUAL);
		}
	}
	if (pb_find(v, len, 2, &f)) {
		gs->imu.level = (uint8_t)MIN(f.varint, HEAD_UP_ANGLE_MAX);
		storage_commit_request(0, 0);
	}
	if (pb_find(v, len, 3, &f)) {
		set_calibration_page(gs, f.varint != 0);
	}
}

/*
 * Silent mode was switched, by the app or on the glasses (the both-bars hold, the menu): the
 * app is told as a G2 tells it (silent mode's data handler 0x46e9a4 and page 0x46eabc): on, at
 * once (notify_silent_mode_to_app 0x4aac98) and again when the page has closed; off, when its
 * page has closed. The dashboard that follows the "off" page is the screen task's
 * (ui/screen_task.c).
 */
static void silent_notice_start(bool on)
{
	if (on) {
		push_notice(NOTICE_SILENT, 1);
	}
	st.silent_notice = on ? SILENT_TURNED_ON : SILENT_TURNED_OFF;
	st.silent_notice_seen = false;
	st.silent_notice_ms = k_uptime_get();
	k_timer_start(&poll_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
}

/*
 * silentModeSwitch: on ends what runs and turns the display off (the master shows the
 * silent-mode page first); off shows the page of its end.
 */
static void set_silent(struct GlassesState *gs, bool on)
{
	uint8_t mode = on ? DISPLAY_SILENT : DISPLAY_NORMAL;

	if (gs->display_mode == mode) {
		return;
	}
	if (on) {
		exit_running_task(gs, 0);
		gs->display_mode = mode;
		if (is_master() == 1) {
			request_not_disturb_bitmap(0);
		}
	} else {
		gs->display_mode = mode;
		show_not_disturb_bitmap(1);
	}
	storage_commit_request(0, 0);
	silent_notice_start(on);
}

/* the page of a silent-mode switch has closed (or never came up) */
static void silent_notice_follow(struct GlassesState *gs)
{
	bool shown = gs->dashboard_mode == SCREEN_DO_NOT_DISTURB;

	if (shown) {
		st.silent_notice_seen = true;
	}
	if (shown || (!st.silent_notice_seen &&
		      k_uptime_get() - st.silent_notice_ms < SILENT_NOTICE_MAX_MS)) {
		return;
	}
	if (st.silent_notice == SILENT_TURNED_ON) {
		if (gs->display_mode == DISPLAY_SILENT) {
			push_notice(NOTICE_SILENT, 1);
		}
	} else if (gs->display_mode != DISPLAY_SILENT) {
		push_notice(NOTICE_SILENT, 0);
	}
	st.silent_notice = SILENT_NONE;
}

static void settings_tick(struct ble_context *ctx)
{
	struct GlassesState *gs = get_dashboard_state();

	if (st.silent_notice != SILENT_NONE) {
		silent_notice_follow(gs);
	}
	if (st.dashboard_asked_ms != 0) {
		/* a dashboard that cannot come up now (the case, an update) is not owed */
		if (gs->dashboard_mode == SCREEN_DASHBOARD ||
		    gs->dashboard_ts->dashboard_hold != DASHBOARD_HOLD_PHONE) {
			st.dashboard_asked_ms = 0;
		} else if (k_uptime_get() - st.dashboard_asked_ms > DASHBOARD_ASK_MAX_MS) {
			gs->dashboard_ts->dashboard_hold = 0;
			st.dashboard_asked_ms = 0;
		}
	}
	if (st.silent_notice == SILENT_NONE && st.dashboard_asked_ms == 0) {
		k_timer_stop(&poll_timer);
	}
}

static void poll_kick(struct k_timer *timer)
{
	link_kick();
}

/* APP_Send_Universe_Setting {1 unitFormat, 2 distanceUnit, 3 timeFormat (0 24 h, 1 12 h), 4
 * dateFormat (0 yyyyMMdd, 1 MMddyyyy, 2 ddMMyyyy), 5 temperatureUnit (1 C, 2 F)}: the
 * dashboard's clock, date and temperature. The G1 dashboard shows the date without the year,
 * month first (its format 0) or day first (2). */
static void set_units(struct ble_context *ctx, struct GlassesState *gs, const uint8_t *v,
		      uint32_t len)
{
	struct dashboard_ts_context *ts = gs->dashboard_ts;
	struct pb_field f;

	if (pb_find(v, len, 3, &f)) {
		ts->time_disp_mode = f.varint != 0;
	}
	if (pb_find(v, len, 5, &f)) {
		ts->temp_unit = f.varint == 2;
	}
	if (pb_find(v, len, 4, &f)) {
		uint8_t date = f.varint == 2 ? 2 : 0;

		if (ts->date_format != date) {
			ts->date_format = date;
			storage_commit_request(0, 0);
		}
	}
	save_dashboard_ts_to_ncs_mem();
}

/* Applies one DeviceReceiveInfoFromAPP member. */
static void apply_setting(struct ble_context *ctx, uint32_t field, const uint8_t *v, uint32_t len)
{
	struct GlassesState *gs = get_dashboard_state();
	/* the one-value members carry it in their field 1 */
	uint64_t val = pb_get_varint(v, len, 1, 0);

	switch (field) {
	case SET_BRIGHTNESS:
		set_brightness(gs, v, len);
		break;
	case SET_Y:
		/* {1 yCoordinateLevel}: the height, 0..12 as on a G2; a display that the
		 * menu's "Display off" switched off comes back ("menu is off, wake up screen",
		 * 0x44480a) */
		gs->panel.height_level = (uint8_t)MIN(val, PANEL_HEIGHT_LEVEL_MAX);
		storage_commit_request(0, 0);
		sys_menu_display_wake();
		show_setting_display(gs);
		break;
	case SET_X:
		/* {1 xCoordinateLevel}: the distance, 0..2 as on a G2 */
		gs->panel.distance_level = (uint8_t)MIN(val, PANEL_DISTANCE_LEVEL_MAX);
		storage_commit_request(0, 0);
		sys_menu_display_wake();
		show_setting_display(gs);
		break;
	case SET_HEAD_UP:
		set_head_up(gs, v, len);
		break;
	case SET_WEAR:
		/* {1 wearDetectionSwitch}: off, the glasses count as worn; a change applies
		 * the wear state anew (WearDetect_SetEnable 0x4add6a) */
		if (gs->check_mode != (val != 0)) {
			gs->check_mode = val != 0;
			if (gs->check_mode) {
				onboarding_wear_detection_on();
			}
		}
		storage_commit_request(0, 0);
		break;
	case SET_SILENT:
		set_silent(gs, val != 0);
		break;
	case SET_ADVANCED:
		/* {1 killAllFeature}: close whatever runs, a hub page too (the master's
		 * RequestDisplayStop(0), setting_handle_advanced_setting 0x46c614) */
		if (val == 1) {
			exit_running_task(gs, 0);
			if (is_master() == 1) {
				hub_close(HUB_OWNER_NONE);
			}
		}
		break;
	case SET_UNITS:
		set_units(ctx, gs, v, len);
		break;
	case SET_CONTROL:
		/* {1 turnOnDevice}: the dashboard, unless something runs already
		 * (setting_handle_app_control_device 0x46d0a4) */
		if (val == 1) {
			show_dashboard(gs);
		}
		break;
	default:
		/* the app's page (7), gestures (10), ring hand (11): nothing on the G1 acts on
		 * them; acknowledged as a G2 does */
		break;
	}
}

/*
 * The long-press shortcut (2.3.2.14 setting_handle_shortcut 0x46c520): {1 glasses {1 target
 * (1 left pad, 2 right), 2 application}, 2 ring {1 application, 2 displayOffEnable}}. A
 * message with neither, a target over 2, an application over 11, or a target without an
 * application (or the other way round) is refused; a part that is absent keeps what is held.
 * Kept in the external flash beside the other settings, on each lens; none by default.
 */
#define SHORTCUT_ADDR  0x13d000
#define SHORTCUT_MAGIC 0x5c
#define SHORTCUT_APPS  11

static struct shortcut {
	uint8_t magic;
	uint8_t target;
	uint8_t app;
	uint8_t ring_app;
	uint8_t ring_display_off;
} shortcut;

static bool shortcut_set(const uint8_t *m, uint32_t len)
{
	uint32_t gl_len, ring_len;
	const uint8_t *gl = pb_get_bytes(m, len, 1, &gl_len);
	const uint8_t *ring = pb_get_bytes(m, len, 2, &ring_len);
	struct shortcut next = shortcut;

	if (gl == NULL && ring == NULL) {
		return false;
	}
	if (gl != NULL) {
		uint32_t target = (uint32_t)pb_get_varint(gl, gl_len, 1, 0);
		uint32_t app = (uint32_t)pb_get_varint(gl, gl_len, 2, 0);

		if (target > 2 || app > SHORTCUT_APPS || (target == 0) != (app == 0)) {
			return false;
		}
		next.target = target;
		next.app = app;
	}
	if (ring != NULL) {
		uint32_t app = (uint32_t)pb_get_varint(ring, ring_len, 1, 0);

		if (app > SHORTCUT_APPS) {
			return false;
		}
		next.ring_app = app;
		next.ring_display_off = app != 0 && pb_get_varint(ring, ring_len, 2, 0) != 0;
	}
	next.magic = SHORTCUT_MAGIC;
	if (memcmp(&next, &shortcut, sizeof(next)) != 0) {
		shortcut = next;
		flash_settings_write_and_verify(SHORTCUT_ADDR, &shortcut, sizeof(shortcut));
	}
	return true;
}

uint8_t shortcut_app(uint8_t bar)
{
	/* Shortcut_Glasses_Target: 1 the left pad, 2 the right one */
	return shortcut.magic == SHORTCUT_MAGIC && shortcut.target == bar + 1 ? shortcut.app : 0;
}

/* The member of a oneof that counts: the last one on the wire among first..last. */
static bool last_member(const uint8_t *buf, uint32_t len, uint32_t first, uint32_t last,
			struct pb_field *out)
{
	struct pb_reader r;
	struct pb_field f;
	bool found = false;

	pb_reader_init(&r, buf, len);
	while (buf != NULL && pb_next(&r, &f)) {
		if (f.wire == PB_WIRE_BYTES && f.num >= first && f.num <= last) {
			*out = f;
			found = true;
		}
	}
	return found;
}

static void handle_settings(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	struct pb_writer w;
	struct pb_field body, member;
	size_t mark;

	/* the G2's own message keeps the command in 8 bits (descriptor 0x7adb98): a larger
	 * one fails its decode, and nothing more happens */
	if (cmd > UINT8_MAX) {
		return;
	}
	/* setting_is_duplicate_message (0x4a9f0c): the magic of the message before, whatever
	 * that was and however long ago: ignored, no reply */
	if (magic == st.last_magic) {
		G1_LOG_WRN("phone settings: magic %u again, ignored\n", magic);
		return;
	}
	st.last_magic = magic;
	/* setting_data_recv_handler (0x46bde8): the package's member decides */
	if (!last_member(msg->payload, msg->len, 3, 7, &body)) {
		return;
	}
	switch (body.num) {
	case 3:
		if (cmd == SETTING_SET &&
		    last_member(body.data, body.len, SET_BRIGHTNESS, SET_SHORTCUT, &member) &&
		    member.num == SET_SHORTCUT) {
			/* the shortcut is answered with DeviceRespondToAPP {1 packageId: the magic,
			 * 2 receiveFlag} (2.3.2.14 setting_respond_to_app 0x4a4c40) */
			size_t m6;

			reply_begin(&w, SETTING_DEVICE_ACK, magic);
			m6 = pb_sub_begin(&w, 6);
			pb_put_varint(&w, 1, magic);
			if (!shortcut_set(member.data, member.len)) {
				pb_put_varint(&w, 2, 1);
			}
			pb_sub_end(&w, m6);
			break;
		}
		/* a write: the one member of DeviceReceiveInfoFromAPP is applied and the write
		 * comes back as command 1 (setting_respond_to_app 0x4aa148); a member the G2
		 * does not know leaves an empty one ("Unknown setting type: 0") */
		reply_begin(&w, SETTING_SET, magic);
		mark = pb_sub_begin(&w, 3);
		if (last_member(body.data, body.len, SET_BRIGHTNESS, SET_CONTROL, &member)) {
			apply_setting(ctx, member.num, member.data, member.len);
			pb_put_bytes(&w, member.num, member.data, member.len);
		}
		pb_sub_end(&w, mark);
		break;
	case 4:
		/* {4: {1 settingInfoType}}: every type is answered with the full status */
		st.read_type = (uint8_t)pb_get_varint(body.data, body.len, 1, 0);
		reply_begin(&w, SETTING_READ, magic);
		put_status(&w);
		break;
	default:
		/* a notice or an acknowledgement, which only the glasses send */
		return;
	}
	/* command 0: done, but not answered ("invalid command_id (0)", 0x4aa674) */
	if (cmd != 0) {
		reply_send(msg, &w);
	}
}

/*
 * Glasses events: the status report on a change of battery (0x0a), charging (0x09), brightness
 * (0x12) or of the dashboard (0x1e shown, 0x1f closed: the running status); the silent-mode
 * notices when the glasses switch it themselves (0x04 on, 0x05 off: ui/screen_task.c); a click
 * and a double click on the calibration page.
 */
static void settings_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	switch (pkt[1]) {
	case REPORT_EVENT_CALIBRATION_CLICK:
		confirm_calibration(get_dashboard_state());
		break;
	case REPORT_EVENT_CALIBRATION_CLOSE:
		/* RequestDisplayStop(9): the page's exit tells the app (Setting_ui_event_handler
		 * 0x46d2d8, event 5), and the screen task closes it on both lenses */
		set_calibration_page(get_dashboard_state(), false);
		break;
	case 0x04:
	case 0x05:
		silent_notice_start(pkt[1] == 0x04);
		break;
	default:
		push_status();
		break;
	}
}

static void settings_init(void)
{
	if (flash_settings_read(SHORTCUT_ADDR, &shortcut, sizeof(shortcut)) != 0 ||
	    shortcut.magic != SHORTCUT_MAGIC) {
		memset(&shortcut, 0, sizeof(shortcut));
	}
	k_timer_init(&setting_display_timer, setting_display_expired, NULL);
	k_timer_init(&poll_timer, poll_kick, NULL);
}

G2_SERVICE_DEFINE(settings, .sid = SID_SETTINGS, .handle = handle_settings, .event = settings_event,
		  .tick = settings_tick, .init = settings_init);
