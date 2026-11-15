/*
 * Settings records on the external mx25r64 QSPI flash: sys settings,
 * user settings, serial number.  The raw read / write-and-verify
 * helpers are in flash_settings.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include "system/logging.h"
#include "services/storage/storage.h"
#include "services/storage/settings_records.h"
#include "ui/screens/dashboard.h"
#include "main.h"
#include "services/notifications/notify.h"
#include "services/production_test/production_test.h"
#include "system/retained_mem.h"
#include "system/power.h"
#include "system/system_state.h"
#include "services/storage/flash_settings.h"
#include "services/storage/setting_store.h"
#include "services/storage/watchface_store.h"

char SERIAL_NUMBER[32] = "S100demodevice";
char glasses_name[32] = "S100demoglasses";

int save_sys_settings(struct GlassesState *gs, int force)
{
	struct sys_settings s = {0};

	s.valid = 1;
	s.aging_discharge_time_s = gs->aging_discharge_time_s;
	s.esb_channel = gs->esb_channel;
	s.imu_base = gs->imu.ref;
	s.lux_base_max = gs->opt3007_context.lux_base_max;
	s.panel_voltage = gs->panel.voltage;
	memcpy(s.sn, SERIAL_NUMBER, 16);
	memcpy(s.name, glasses_name, 16);
	s.esb_master_addr = gs->esb_master_addr;
	s.esb_slave_addr = gs->esb_slave_addr;
	s.aging_test_count = gs->aging_test_count;
	s.aging_start_soc = gs->aging_start_soc;
	s.aging_charge_time_s = gs->aging_charge_time_s;
	s.canvas_x = gs->canvas_x;
	s.canvas_y = gs->canvas_y;
	s.lux_base[1] = gs->lux_base_low;
	s.lux_base[0] = gs->lux_base_mid;
	s.lux_base[2] = gs->lux_base_high;
	s.lux_base_spare = gs->lux_base_spare;
	s.luminance_curve = gs->luminance_curve;
	s.luminance_curve_a1 = gs->luminance_curve_a1;
	s.lum_base[0] = gs->panel.lum_base_0;
	s.lum_base[1] = gs->panel.lum_base_1;
	s.lum_base[2] = gs->panel.lum_gear;
	s.aging_discharge_step_s = gs->aging_discharge_step_raw;
	s.aging_elapsed_s = gs->aging_elapsed_s;
	s.aging_touch_count = gs->aging_touch_count;
	s.aging_charge_check_result = gs->aging_charge_check_result;
	flash_settings_write_and_verify(SYS_SETTINGS_ADDR, &s, sizeof(s));
	return 0;
}

int load_sys_setting(struct GlassesState *gs)
{
	struct sys_settings s;

	memset(&s, 0, sizeof(s));
	if (flash_settings_read(SYS_SETTINGS_ADDR, &s, sizeof(s))) {
		G1_LOG_WRN("sys_flash_settings_read error!\n");
		return -1;
	}
	G1_LOG_WRN("read sys settings success!\n");
	gs->aging_discharge_time_s = s.aging_discharge_time_s;
	gs->first_enter_flag = s.valid;
	gs->esb_channel = s.esb_channel;
	gs->imu.ref = s.imu_base;
	gs->opt3007_context.lux_base_max = s.lux_base_max;
	gs->panel.voltage = s.panel_voltage;
	if (s.sn[0] != 0xff) {
		memcpy(SERIAL_NUMBER, s.sn, 16);
	}
	if (s.name[0] != 0xff) {
		memcpy(glasses_name, s.name, 16);
	}
	gs->esb_master_addr = s.esb_master_addr;
	gs->esb_slave_addr = s.esb_slave_addr;
	gs->aging_test_count = s.aging_test_count;
	gs->aging_start_soc = s.aging_start_soc;
	gs->aging_charge_time_s = s.aging_charge_time_s;
	gs->canvas_x = s.canvas_x;
	gs->canvas_y = s.canvas_y;
	gs->lux_base_low = s.lux_base[1];
	gs->lux_base_mid = s.lux_base[0];
	gs->lux_base_high = s.lux_base[2];
	gs->lux_base_spare = s.lux_base_spare;
	gs->luminance_curve = s.luminance_curve;
	gs->luminance_curve_a1 = s.luminance_curve_a1;
	gs->panel.lum_base_0 = s.lum_base[0];
	gs->panel.lum_base_1 = s.lum_base[1];
	gs->panel.lum_gear = s.lum_base[2];
	gs->aging_discharge_step_raw = s.aging_discharge_step_s;
	gs->aging_elapsed_s = s.aging_elapsed_s;
	gs->aging_touch_count = s.aging_touch_count;
	gs->aging_charge_check_result = s.aging_charge_check_result;
	if (s.valid != 1) {
		G1_LOG_WRN("FIRST BOOT, full default sys value!\n");
		gs->esb_channel = 0xff;
		gs->aging_discharge_time_s = 0;
		gs->opt3007_context.lux_base_max = 80000;
		gs->imu.ref = 0;
		gs->panel.voltage = 0;
		gs->canvas_x = 0x20;
		gs->canvas_y = 0x20;
		gs->aging_test_count = 0;
		gs->aging_start_soc = 0;
		gs->aging_charge_time_s = 0;
		gs->luminance_curve = 128000;
		gs->panel.lum_base_0 = 0x3f;
		gs->panel.lum_base_1 = 0x3f;
		gs->panel.lum_gear = 0x3f;
		gs->lux_base_low = 0;
		gs->lux_base_mid = 0;
		gs->lux_base_high = 0;
		gs->lux_base_spare = 0;
		gs->luminance_curve_a1 = 0;
		memset(&gs->aging_discharge_step_raw, 0, sizeof(gs->aging_discharge_step_raw));
		gs->aging_elapsed_s = 0;
		gs->aging_touch_count = 0;
		gs->aging_charge_check_result = 0;
		save_sys_settings(gs, 0);
	}
	gs->first_enter_flag = 1;
	if (gs->panel.voltage != 1) {
		gs->panel.voltage = 0;
	}
	if (gs->luminance_curve == 0 || gs->luminance_curve == -1) {
		gs->luminance_curve = 128000;
	}
	if (gs->canvas_x < 22 || gs->canvas_x > 42) {
		gs->canvas_x = 0x20;
	}
	if (gs->canvas_y > 64) {
		gs->canvas_y = 0x20;
	} else if (gs->canvas_y < 4) {
		gs->canvas_y = 4;
	}
	if (gs->panel.lum_gear == 0 || gs->panel.lum_gear > 63) {
		gs->panel.lum_gear = 0x3f;
	}
	if (gs->aging_touch_count == 0xff) {
		gs->aging_touch_count = 0;
	}
	return 0;
}

/*
 * The G2 position level nearest to a G1 gear, for a record written before the levels existed.
 *
 * Height: a gear put the top of the 136-row screens at panel row 35 * (8 - gear) + canvas_y; a
 * level puts it at 192 - 16 * level + (canvas_y - 32) + 76 (panel_window_update(), the screens
 * in the middle of the 288-row window). The nearest level is within 9 rows of the gear's row
 * for gears 1 to 7; the window cannot go as far as gears 0 and 8 did (44 rows short).
 *
 * Distance: a gear shifted the picture by 22, 8, 0, -4, -8, -10, -12, -14, -16 columns (gears
 * 1..9, left lens; the right lens the other way), a level shifts it by 8, 0, -8.
 *
 * A gear out of range counts as the default gear, 3.
 */
static uint8_t height_level_from_gear(uint8_t gear)
{
	static const uint8_t level[] = {0, 0, 2, 4, 6, 8, 10, 12, 12};

	return gear < ARRAY_SIZE(level) ? level[gear] : PANEL_HEIGHT_LEVEL_DEFAULT;
}

static uint8_t distance_level_from_gear(uint8_t gear)
{
	static const uint8_t level[] = {0, 0, 1, 1, 2, 2, 2, 2, 2};

	return gear >= 1 && gear <= ARRAY_SIZE(level) ? level[gear - 1]
						      : PANEL_DISTANCE_LEVEL_DEFAULT;
}

BUILD_ASSERT(PANEL_HEIGHT_LEVEL_DEFAULT == 4 && PANEL_DISTANCE_LEVEL_DEFAULT == 1,
	     "the defaults are the levels of the default gears (3, 3) in the tables above");

int save_usr_settings(struct GlassesState *gs, int unused)
{
	struct usr_settings s = {0};

	s.display_mode = gs->display_mode;
	s.wakeup_angle = gs->imu.level;
	s.brightness_level = gs->panel.panel_brightness_level;
	s.dof3_enable = gs->imu.dof3_enable;
	s.imu_div = gs->imu.div;
	s.auto_brightness = gs->opt3007_context.auto_brightness;
	s.bonded = gs->bonded;
	s.check_mode = gs->check_mode;
	s.raster_height_gear = gs->panel.raster_height_offset;
	s.bonded_addr = gs->bonded_addr_raw;
	s.imu_wear = gs->imu.wear;
	s.message_mode = gs->message_mode;
	s.charge_limit_upper = gs->charge_limit_upper;
	s.charge_limit_lower = gs->charge_limit_lower;
	s.test_mode = get_pt_test_mode();
	s.canvas_distance_gear = gs->panel.canvas_distance_gear;
	s.user_horiz_pitch = gs->imu.base;
	s.message_stay_time = gs->message_stay_time;
	s.double_tap_customize = gs->double_tap_customize;
	s.date_format = gs->dashboard_ts->date_format;
	s.brightness_percent = gs->panel.brightness_percent;
	s.longpress_head_up_mic = gs->f_1246_pair;
	s.app_brightness = gs->panel.app_brightness;
	s.brightness_calibration = gs->panel.brightness_calibration;
	s.position_level[0] = gs->panel.height_level + 1;
	s.position_level[1] = gs->panel.distance_level + 1;
	s.dashboard_auto_close = (uint16_t)(MIN(gs->dashboard_auto_close, 0xfffd) + 1);
	flash_settings_write_and_verify(USR_SETTINGS_ADDR, &s, sizeof(s));
	return 0;
}

int clear_user_settings(struct GlassesState *gs)
{
	gs->display_mode = 10;
	gs->panel.panel_brightness_level = 0x15;
	gs->imu.dof3_enable = 1;
	gs->imu.div = 400;
	gs->opt3007_context.auto_brightness = 1;
	gs->check_mode = 1;
	gs->bonded = 0;
	gs->panel.raster_height_offset = 3;
	gs->panel.height_level = PANEL_HEIGHT_LEVEL_DEFAULT;
	gs->panel.distance_level = PANEL_DISTANCE_LEVEL_DEFAULT;
	memset(&gs->bonded_addr_raw, 0xff, sizeof(gs->bonded_addr_raw));
	gs->imu.level = 0x14;
	gs->imu.wear = 1;
	gs->message_mode = 0;
	gs->charge_limit_upper = 0;
	gs->charge_limit_lower = 0;
	set_test_mode(0);
	gs->panel.canvas_distance_gear = 3;
	gs->imu.base = 0;
	gs->message_stay_time = 15;
	gs->double_tap_customize = 0;
	gs->dashboard_ts->date_format = 0;
	gs->panel.brightness_percent = 100;
	gs->panel.app_brightness = 0;
	gs->panel.brightness_calibration = 0;
	gs->dashboard_auto_close = DASHBOARD_AUTO_CLOSE_DEFAULT;
	gs->f_1246_pair.a = 0;
	gs->f_1246_pair.b = 0;
	save_usr_settings(gs, 0);
	return 0;
}

int load_usr_setting(struct GlassesState *gs)
{
	struct usr_settings s;
	uint8_t test_mode;

	memset(&s, 0, sizeof(s));
	gs->dashboard_auto_close = DASHBOARD_AUTO_CLOSE_DEFAULT;
	if (flash_settings_read(USR_SETTINGS_ADDR, &s, sizeof(s))) {
		G1_LOG_WRN("usr_flash_settings_read error!\n");
		return -1;
	}
	G1_LOG_WRN("read user settings success!\n");
	gs->display_mode = s.display_mode;
	gs->panel.panel_brightness_level = s.brightness_level;
	gs->imu.level = s.wakeup_angle;
	gs->imu.dof3_enable = s.dof3_enable;
	gs->imu.div = s.imu_div ? s.imu_div : 400;
	gs->opt3007_context.auto_brightness = s.auto_brightness;
	gs->bonded = s.bonded;
	gs->check_mode = s.check_mode;
	gs->panel.raster_height_offset = s.raster_height_gear;
	gs->bonded_addr_raw = s.bonded_addr;
	gs->imu.wear = s.imu_wear;
	gs->message_mode = s.message_mode > 1 ? 0 : s.message_mode;
	gs->message_stay_time = (s.message_stay_time == 0 || s.message_stay_time == 0xff)
					? 15
					: s.message_stay_time;
	gs->charge_limit_upper = s.charge_limit_upper;
	gs->charge_limit_lower = s.charge_limit_lower;
	test_mode = s.test_mode;
	gs->panel.canvas_distance_gear = s.canvas_distance_gear;
	gs->imu.base = s.user_horiz_pitch;
	gs->double_tap_customize = s.double_tap_customize;
	gs->dashboard_ts->date_format = s.date_format;
	gs->panel.brightness_percent = s.brightness_percent;
	gs->f_1246_pair = s.longpress_head_up_mic;
	gs->panel.app_brightness = s.app_brightness;
	gs->panel.brightness_calibration = s.brightness_calibration;
	/* the position: the levels if the record has them, else the nearest to its gears */
	if (s.position_level[0] >= 1 && s.position_level[0] <= PANEL_HEIGHT_LEVEL_MAX + 1) {
		gs->panel.height_level = s.position_level[0] - 1;
	} else {
		gs->panel.height_level = height_level_from_gear(s.raster_height_gear);
	}
	if (s.position_level[1] >= 1 && s.position_level[1] <= PANEL_DISTANCE_LEVEL_MAX + 1) {
		gs->panel.distance_level = s.position_level[1] - 1;
	} else {
		gs->panel.distance_level = distance_level_from_gear(s.canvas_distance_gear);
	}
	gs->dashboard_auto_close = s.dashboard_auto_close == 0 || s.dashboard_auto_close == 0xffff
					   ? DASHBOARD_AUTO_CLOSE_DEFAULT
					   : s.dashboard_auto_close - 1u;
	if (gs->display_mode == 0xff && gs->imu.dof3_enable == 0xff) {
		clear_user_settings(gs);
	}
	if (gs->display_mode == 11) {
		gs->display_mode = 10;
		save_usr_settings(gs, 0);
	}
	if (test_mode > 1) {
		test_mode = 0;
	}
	set_test_mode(test_mode);
	if (get_pt_test_mode() == 1) {
		gs->opt3007_context.auto_brightness = 0;
		gs->display_mode = 11;
		gs->panel.panel_brightness_level = 0x15;
		gs->panel.height_level = PANEL_HEIGHT_LEVEL_DEFAULT;
		gs->panel.distance_level = PANEL_DISTANCE_LEVEL_DEFAULT;
	} else {
		gs->display_mode = 10;
	}
	if (gs->imu.base == 0xffffffff) {
		gs->imu.base = 0;
	}
	if (gs->double_tap_customize > 5) {
		gs->double_tap_customize = 0;
	}
	if (gs->dashboard_ts->date_format > 2) {
		gs->dashboard_ts->date_format = 0;
	}
	if (gs->panel.brightness_percent < 70 || gs->panel.brightness_percent > 100) {
		gs->panel.brightness_percent = 100;
	}
	if (gs->panel.app_brightness > 100) {
		gs->panel.app_brightness = 0;
	}
	if ((gs->panel.brightness_calibration & 0x0f) > 10 ||
	    (gs->panel.brightness_calibration >> 4) > 10) {
		gs->panel.brightness_calibration = 0;
	}
	if (gs->f_1246_pair.a > 1) {
		gs->f_1246_pair.a = 0;
	}
	if (gs->f_1246_pair.b > 1) {
		gs->f_1246_pair.b = 0;
	}
	return 0;
}

/*
 * Earlier firmware kept a usage-statistics record here.  It is no longer written
 * or read; a user data reset still erases what an earlier firmware left behind.
 */
#define LEGACY_USAGE_STATS_ADDR 0x135000
#define LEGACY_USAGE_STATS_SIZE 0x11c

static int erase_legacy_usage_stats(void)
{
	uint8_t blank[LEGACY_USAGE_STATS_SIZE];

	memset(blank, 0xff, sizeof(blank));
	return flash_settings_write_and_verify(LEGACY_USAGE_STATS_ADDR, blank, sizeof(blank));
}

/*
 * The same for the G1's QuickNote texts and the table of its voice recordings (the
 * recordings themselves follow from 0x421000 and are unreachable without the table).
 */
#define LEGACY_VOICE_TABLE_ADDR 0x400000
#define LEGACY_QUICKNOTE_ADDR   0x403000

static void erase_legacy_quicknote(struct GlassesState *gs)
{
	if (gs->flash_erase != NULL) {
		gs->flash_erase(gs, LEGACY_VOICE_TABLE_ADDR, EXT_FLASH_SECTOR_SIZE);
		gs->flash_erase(gs, LEGACY_QUICKNOTE_ADDR, EXT_FLASH_SECTOR_SIZE);
	}
}

void reset_all_usr_data(struct GlassesState *gs, int reboot)
{
	cleanNotesIndex();
	cleanStocksIndex();
	cleanNewsIndex();
	cleanCalenadrIndex();
	erase_legacy_quicknote(gs);
	watchface_store_erase();
	cleanAppLanguageInfo();
	k_msleep(200);
	cleanDashBoardStartUpModeInfo();
	k_msleep(200);
	clear_user_settings(gs);
	erase_legacy_usage_stats();
	k_msleep(500);
	deinit_ncs_memory();
	k_msleep(500);
	bt_unpair(BT_ID_DEFAULT, NULL);
	if (reboot) {
		G1_LOG_ERR("sys reboot because enter ship mode failed\n");
		system_reboot_delayed();
		return;
	}
	k_msleep(1000);
	set_shipmode(1);
	k_msleep(1000);
}

int get_settings_from_flash(struct GlassesState *gs)
{
	gs->store.write("dashboard_ts", gs->dashboard_ts, sizeof(struct dashboard_ts_context));
	gs->store.write("brightness_level", &gs->panel.panel_brightness_level, sizeof(uint8_t));
	gs->store.write("3dof_enable", &gs->imu.dof3_enable, sizeof(uint8_t));
	gs->store.write("display_mode", &gs->display_mode, sizeof(uint8_t));
	gs->store.write("wakeup_angle", &gs->imu.level, sizeof(uint8_t));
	gs->store.write("first_enter_flag", &gs->first_enter_flag, sizeof(int));
	return 0;
}

char *get_serial_number(void)
{
	return SERIAL_NUMBER;
}

char *get_glasses_name(void)
{
	return glasses_name;
}

int save_serial_number(const char *sn)
{
	snprintf(SERIAL_NUMBER, 16, "%s", sn);
	return 0;
}

int dump_serial_number(const char *name)
{
	snprintf(glasses_name, 16, "%s", name);
	return 0;
}

int read_sys_settting_from_flash(struct sys_settings *out)
{
	struct sys_settings s;

	memset(&s, 0, sizeof(s));
	if (flash_settings_read(SYS_SETTINGS_ADDR, &s, sizeof(s))) {
		G1_LOG_WRN("sys_flash_settings_read error!\n");
		return -1;
	}
	G1_LOG_WRN("read sys settings success!\n");
	out->valid = s.valid;
	out->aging_discharge_time_s = s.aging_discharge_time_s;
	out->esb_channel = s.esb_channel;
	out->imu_base = s.imu_base;
	out->lux_base_max = s.lux_base_max;
	out->panel_voltage = s.panel_voltage;
	if (s.sn[0] != 0xff) {
		memcpy(out->sn, s.sn, 16);
	}
	if (s.name[0] != 0xff) {
		memcpy(out->name, s.name, 16);
	}
	out->esb_master_addr = s.esb_master_addr;
	out->esb_slave_addr = s.esb_slave_addr;
	out->aging_test_count = s.aging_test_count;
	out->aging_start_soc = s.aging_start_soc;
	out->aging_charge_time_s = s.aging_charge_time_s;
	out->canvas_x = s.canvas_x;
	out->canvas_y = s.canvas_y;
	out->lux_base[1] = s.lux_base[1];
	out->lux_base[0] = s.lux_base[0];
	out->lux_base[2] = s.lux_base[2];
	out->lux_base_spare = s.lux_base_spare;
	out->luminance_curve = s.luminance_curve;
	out->luminance_curve_a1 = s.luminance_curve_a1;
	out->lum_base[0] = s.lum_base[0];
	out->lum_base[1] = s.lum_base[1];
	out->lum_base[2] = s.lum_base[2];
	out->aging_discharge_step_s = s.aging_discharge_step_s;
	out->aging_elapsed_s = s.aging_elapsed_s;
	out->aging_touch_count = s.aging_touch_count;
	out->aging_charge_check_result = s.aging_charge_check_result;
	return 0;
}

int read_usr_settting_from_flash(struct usr_settings *out)
{
	struct usr_settings s;

	memset(&s, 0, sizeof(s));
	if (flash_settings_read(USR_SETTINGS_ADDR, &s, sizeof(s))) {
		G1_LOG_WRN("usr_flash_settings_read error!\n");
		return -1;
	}
	G1_LOG_WRN("read usr settings success!\n");
	out->charge_limit_upper = s.charge_limit_upper;
	out->charge_limit_lower = s.charge_limit_lower;
	out->test_mode = s.test_mode;
	return 0;
}

int load_settings_from_flash(struct GlassesState *gs)
{
	if (load_sys_setting(gs) == 0) {
		load_usr_setting(gs);
	}
	return 0;
}
