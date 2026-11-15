/*
 * Dashboard: "new message" page, dashboard info init (quick notes), the
 * notes / stocks / news / calendar page index helpers, the dashboard renderer
 * DashBoard_Reflash and the dashboard screen task ui_DashBoard_task with its
 * app sync helpers.  They share dashboard_prv.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include "ui/screens/dashboard.h"
#include "ui/sys_pages.h"
#include "comm/ble/proto.h"
#include "ui/display_thread.h"
#include "comm/proxy_thread.h"
#include "ui/gui/gui.h"
#include "services/imu/imu_fusion.h"
#include "main.h"
#include "services/notifications/notify.h"
#include "drivers/display/panel.h"
#include "services/storage/storage.h"
#include "ui/screens/ui.h"
#include "util/common_utils.h"
#include "system/retained_mem.h"
#include "system/monitor.h"
#include "comm/esb/esb.h"
#include "comm/ble/report.h"
#include "system/clock.h"
#include "util/date.h"
#include "drivers/mic/dmic.h"
#include "drivers/display/panel_fb.h"
#include "drivers/display/jbd_panel_flush.h"
#include "services/storage/setting_store.h"
#include "comm/g2/svc_lists.h"

struct stock_item stock_items[4];
struct news_item news_items[5];
struct schedule_item schedule_items[8];

uint8_t notes_index;
uint8_t stocks_index;
uint8_t news_index;
uint8_t calendar_index;

void dashboard_draw_add_note_hint(void)
{
	uint8_t flag = get_glasses_ble_status();
	uint8_t lang = get_current_language();
	const char *str;

	if (flag == 1) {
		if (dashboard_prv.language != lang) {
			dashboard_prv.language = lang;
			clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0,
				      gui_screen_x_offset() + 266, gui_screen_y_offset() + 28,
				      gui_screen_x_offset() + 564, gui_screen_y_offset() + 136);
			reflash_fb_data_to_lcd(
				get_dashboard_state()->panel.current_row,
				get_dashboard_state()->panel.current_column,
				gui_screen_x_offset() + 266, gui_screen_y_offset() + 28,
				gui_screen_x_offset() + 564, gui_screen_y_offset() + 136);
		}
		str = get_string(0x53);
		gui_utf_draw_middle(0, str, 0, gui_screen_x_offset() + 266,
				    gui_screen_y_offset() + 40, gui_screen_x_offset() + 564,
				    gui_screen_y_offset() + 94, 2, 0, 0, NULL, 0);
	} else {
		if (dashboard_prv.language != lang) {
			dashboard_prv.language = lang;
			clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0,
				      gui_screen_x_offset() + 266, gui_screen_y_offset() + 28,
				      gui_screen_x_offset() + 564, gui_screen_y_offset() + 136);
			reflash_fb_data_to_lcd(
				get_dashboard_state()->panel.current_row,
				get_dashboard_state()->panel.current_column,
				gui_screen_x_offset() + 266, gui_screen_y_offset() + 28,
				gui_screen_x_offset() + 564, gui_screen_y_offset() + 136);
		}
		str = get_string(0x53);
		gui_utf_draw_middle(0, str, 0, gui_screen_x_offset() + 224,
				    gui_screen_y_offset() + 40, gui_screen_x_offset() + 522,
				    gui_screen_y_offset() + 94, 2, 0, 0, NULL, 0);
	}
}

void dashboard_draw_add_note_hint_wide(void)
{
	uint8_t lang = get_current_language();

	if (dashboard_prv.language != lang) {
		dashboard_prv.language = lang;
		clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0,
			      gui_screen_x_offset() + 210, gui_screen_y_offset() + 28,
			      gui_screen_x_offset() + 564, gui_screen_y_offset() + 136);
		reflash_fb_data_to_lcd(get_dashboard_state()->panel.current_row,
				       get_dashboard_state()->panel.current_column,
				       gui_screen_x_offset() + 210, gui_screen_y_offset() + 28,
				       gui_screen_x_offset() + 564, gui_screen_y_offset() + 136);
	}
	gui_utf_draw_middle(0, get_string(0x53), 0, gui_screen_x_offset() + 184,
			    gui_screen_y_offset() + 40, gui_screen_x_offset() + 564,
			    gui_screen_y_offset() + 94, 2, 0, 0, NULL, 0);
}

void init_dashboard_info(void)
{
	if (is_ncs_mem_initialized() == 0) {
		G1_LOG_INF("system startup ,NCS memory is vaild\n");
		restore_dashboard_ts_from_ncs_mem();
	} else {
		G1_LOG_INF("system startup ,NCS memory is invaild\n");
		get_dashboard_state()->dashboard_ts->ts = 1704067200;          /* 2024-01-01 */
		get_dashboard_state()->dashboard_ts->ms_ts = 1704067200000ULL;
		set_wall_clock_ms(get_dashboard_state()->dashboard_ts->ms_ts);
	}
}

uint8_t getNotesIndex(void)
{
	dashboard_prv.notes_index = notes_index;
	set_ncs_mem_notes_index(notes_index);
	return dashboard_prv.notes_index;
}

int setNotesIndex(int idx)
{
	dashboard_prv.notes_index = idx;
	notes_index = idx;
	set_ncs_mem_notes_index(idx);
	return 0;
}

void cleanNotesIndex(void)
{
	dashboard_prv.notes_index = 0;
	notes_index = 0;
	set_ncs_mem_notes_index(0);
}

uint8_t get_pane_mode(void)
{
	return dashboard_prv.pane_mode;
}

/* advance the dashboard clock */
void update_dashboard_clock(struct GlassesState *gs, uint32_t *total_s)
{
	accumulate_elapsed_seconds(total_s, 0, 0);
	set_ncs_mem_ts(gs->dashboard_ts->ts);
}

/* 0 = battery ok for "power info" (left > 20 % or right in 3..20 %) */
int power_info_battery_ok(void)
{
	if (get_dashboard_state()->battery_left <= 20) {
		return 0;
	}
	if (get_dashboard_state()->battery_right > 20) {
		return -1;
	}
	return get_dashboard_state()->battery_right > 2 ? 0 : -1;
}

/* dashboard UI state (indices, last drawn modes), see dashboard.h */
struct dashboard_prv_data dashboard_prv;


#define DB_CLEAN_FB(x0, y0, x1, y1)                                                                \
	clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0, DB_X(x0), DB_Y(y0), DB_X(x1),  \
		      DB_Y(y1))
#define DB_REFLASH_FB(x0, y0, x1, y1)                                                              \
	reflash_fb_data_to_lcd(get_dashboard_state()->panel.current_row,                           \
			       get_dashboard_state()->panel.current_column, DB_X(x0), DB_Y(y0),    \
			       DB_X(x1), DB_Y(y1))

#define DB_TEXT(fn, str, font, x0, y0, x1, y1, lines)                                              \
	fn(0, str, font, DB_X(x0), DB_Y(y0), DB_X(x1), DB_Y(y1), lines, 0, 0, NULL, 0)

static inline bool db_notification_showing(void)
{
	return atomic_test_bit(&gui_flags, 1);
}

static inline void db_draw_clock(int x0, int y0, int x1, int y1)
{
	bool is_24h = get_dashboard_state()->dashboard_ts->time_disp_mode != 1;

	gui_clock_draw(get_date(), DB_X(x0), DB_Y(y0), DB_X(x1), DB_Y(y1), 1, is_24h);
}

void DashBoard_Reflash(struct db_info *db, struct GlassesState *gs, int refresh,
		       uint8_t display_mode)
{
	uint32_t connected;

	connected = get_glasses_ble_status();
	G1_LOG_INF("BLE Connect status : %s\n", connected == 1 ? "connect" : "disconnect");

	/* The dashboard does not start the microphone (the G1 app's head-up microphone): the G2
	 * app has it streamed for its voice features only, through their services. A stream
	 * still running when the phone is gone or the dashboard closes is stopped. */
	if (get_dashboard_state()->is_master == 1 && dmic_get_stop_state() != 1 &&
	    !(connected == 1 && get_dashboard_state()->head_up_mic_disabled == 0 &&
	      get_dashboard_state()->dashboard_ts->dashboard_on == 1 &&
	      get_dashboard_state()->dashboard_ts->exit_pending == 0)) {
		dmic_stream_stop();
	}

	/* the G2's main page (dashboard_g2.c); a refresh draws only what changed */
	dashboard_g2_draw(refresh == 1 || refresh == 4);
}

uint8_t getStocksIndex(void)
{
	dashboard_prv.stocks_index = stocks_index;
	G1_LOG_INF(" %s index = %d\n", __func__, stocks_index);
	return dashboard_prv.stocks_index;
}

int setStocksIndex(int idx)
{
	dashboard_prv.stocks_index = idx;
	stocks_index = idx;
	G1_LOG_INF(" %s index = %d\n", __func__, (uint8_t)idx);
	return 0;
}

void cleanStocksIndex(void)
{
	dashboard_prv.stocks_index = 0;
	stocks_index = 0;
	G1_LOG_INF(" %s index = %d\n", __func__, 0);
}

uint8_t getNewsIndex(void)
{
	dashboard_prv.news_index = news_index;
	G1_LOG_INF(" %s index = %d\n", __func__, news_index);
	return dashboard_prv.news_index;
}

int setNewsIndex(int idx)
{
	dashboard_prv.news_index = idx;
	news_index = idx;
	G1_LOG_INF(" %s index = %d\n", __func__, (uint8_t)idx);
	return 0;
}

void cleanNewsIndex(void)
{
	dashboard_prv.news_index = 0;
	news_index = 0;
	G1_LOG_INF(" %s index = %d\n", __func__, 0);
}

uint8_t getCalenadrIndex(void)
{
	dashboard_prv.calendar_index = calendar_index;
	G1_LOG_INF(" calendar %s index = %d\n", __func__, calendar_index);
	return dashboard_prv.calendar_index;
}

int setCalenadrIndex(int idx)
{
	dashboard_prv.calendar_index = idx;
	calendar_index = idx;
	G1_LOG_INF("calendar %s index = %d\n", __func__, (uint8_t)idx);
	return 0;
}

void cleanCalenadrIndex(void)
{
	dashboard_prv.calendar_index = 0;
	calendar_index = 0;
	G1_LOG_INF(" %s index = %d\n", __func__, 0);
}

void set_screen_cleared(void)
{
	dashboard_prv.screen_cleared = 0;
}

int ui_DashBoard_task(struct jbd_panel_context *panel, void *arg, int event)
{
	struct GlassesState *gs = get_dashboard_state();
	struct db_info *db = &gs->ui.db;
	struct dashboard_prv_data *prv = &dashboard_prv;

	set_frame_buffer(panel->panel_buffer);

	switch (prv->state) {
	case 0:
		G1_LOG_INF("Enter DASHBOARD_INIT_STATUS task....\n");
		if (event == UI_EVT_EXIT) {
			G1_LOG_INF("dashboard function exit ...\n");
			get_dashboard_state()->dashboard_ts->dashboard_on = 0;
			if (sys_page_dashboard_event(0x1f)) {
				report_event_to_phone(0x1f);
			}
			gui_screen_clear();
			memset(prv, 0, sizeof(*prv));
			return 0;
		}
		if (event == UI_EVT_ENTER &&
		    get_dashboard_state()->dashboard_ts->dashboard_on == 1 &&
		    gs->ui.db.dashboard_on == 1) {
			if (!prv->init_done) {
				G1_LOG_INF("DASHBOARD INIT .......\n");
				if (sys_page_dashboard_event(0x1e)) {
					report_event_to_phone(0x1e);
				}
				memset(prv, 0, sizeof(*prv));
				gui_screen_clear();
				prv->notes_index = notes_index;
				prv->stocks_index = stocks_index;
				prv->news_index = news_index;
				prv->calendar_index = calendar_index;
				prv->init_done = 1;
				prv->calendar_disp_mode = gs->ui.db.calendar_disp_mode;
				G1_LOG_INF(
					"quicknote index = %d,stocks index = %d,news index = %d,calendar = %d\n",
					notes_index, stocks_index, news_index, calendar_index);
				G1_LOG_INF("db_info->schedule_disp_status = %d\n",
					   gs->ui.db.calendar_disp_mode);
				G1_LOG_INF("db_info->stocks_disp_mode = %d\n",
					   gs->ui.db.stocks_disp_mode);
				G1_LOG_INF("db_info->news_disp_mode = %d\n",
					   gs->ui.db.news_disp_mode);
				G1_LOG_INF("db_info->schedule_disp_status = %d\n",
					   gs->ui.db.calendar_disp_mode);
				G1_LOG_INF("db_info->citywalk_disp_mode = %d\n",
					   gs->ui.db.citywalk_disp_mode);
				dashboard_g2_forget();
				DashBoard_Reflash(db, get_dashboard_state(), 1, gs->ui.db.display_mode);
				if (get_dashboard_state()->is_master == 1) {
					uint8_t sync[2];
					uint8_t idx;
					int val;
					int ret;

					sync[0] = 0x02;
					sync[1] = 0x02;
					if (prv->pane_mode == 0) {
						idx = getNotesIndex();
						val = sync[1] | ((idx << 4) & 0xf0);
						sync[1] = val;
						G1_LOG_INF(
							"master sync quicknote index to slave ,index = %d\n",
							val);
					} else if (prv->pane_mode == 1) {
						sync[1] = 0x04;
						idx = getStocksIndex();
						val = sync[1] | ((idx << 4) & 0xf0);
						sync[1] = val;
						G1_LOG_INF(
							"master sync stocks index to slave,index = %d\n",
							val);
					} else if (prv->pane_mode == 2) {
						sync[1] = 0x06;
						idx = getNewsIndex();
						val = sync[1] | ((idx << 4) & 0xf0);
						sync[1] = val;
						G1_LOG_INF(
							"master sync news index to slave,index = %d\n",
							val);
					} else if (prv->pane_mode == 3) {
						sync[1] = 0x08;
						idx = getCalenadrIndex();
						val = sync[1] | ((idx << 4) & 0xf0);
						sync[1] = val;
						G1_LOG_INF(
							"master sync news index to slave,index = %d\n",
							val);
					}
					ret = sync_to_slave(get_dashboard_state(), 6, sync, 2);
					if (ret >= 5000) {
						G1_LOG_WRN(
							"SYNC TO Slave failed...,don't exec key function.\n");
					} else {
						G1_LOG_INF(
							"sync to slave return value = %d,exec key function. ts = %d\n",
							ret, (uint32_t)get_date());
					}
				}
				prv->enter_ts = k_uptime_get();
				prv->state = 1;
				prv->screen_cleared = 1;
				set_display_wait_ms(0x42);
			}
			if (get_dashboard_state()->is_master == 1 && get_glasses_ble_status() != 1 &&
			    dmic_get_stop_state() != 1) {
				dmic_stream_stop();
			}
		}
		return 0;

	case 1:
		set_showing_notification_on_gui();
		G1_LOG_INF("Enter DASHBOARD_RUNING_STATUS task....\n");

		if (event == UI_EVT_EXIT) {
			G1_LOG_INF("dashboard function exit ...\n");
			get_dashboard_state()->dashboard_ts->dashboard_on = 0;
			if (sys_page_dashboard_event(0x1f)) {
				report_event_to_phone(0x1f);
			}
			gui_screen_fade_out();
			memset(prv, 0, sizeof(*prv));
			return 0;
		}
		if (event == UI_EVT_ENTER) {
			DashBoard_Reflash(db, get_dashboard_state(), event, gs->ui.db.display_mode);
			return 0;
		}
		if (event == UI_EVT_REFRESH) {
			G1_LOG_INF("current index = %d\n", gs->ui.db.display_mode);
			DashBoard_Reflash(db, get_dashboard_state(), 0, gs->ui.db.display_mode);
		}
		if (event == UI_EVT_INPUT) {
			uint8_t mode;

			G1_LOG_ERR("received key press event,dashboard_prv.display_mode = %d\n",
				   prv->display_mode);
			mode = prv->pane_mode;
			G1_LOG_ERR("_CurrentCustomAreaType = %d\n", mode);
			if ((mode == 0) && (prv->notes_count > 1)) {
				notes_index = prv->notes_index =
					(uint8_t)(prv->notes_index + 1) % prv->notes_count;
				set_ncs_mem_notes_index(notes_index);
				G1_LOG_INF("current quicknote index = %d\n", prv->notes_index);
			}

			if ((mode == 1) && (prv->stocks_count > 1)) {
				stocks_index = prv->stocks_index =
					(uint8_t)(prv->stocks_index + 1) % prv->stocks_count;
				G1_LOG_INF("current stocks index = %d\n", prv->stocks_index);
			}

			if ((mode == 2) &&
			    (prv->news_count > 1 && prv->news_index != ARRAY_SIZE(news_items) - 1)) {
				news_index = prv->news_index =
					(uint8_t)(prv->news_index + 1) % prv->news_count;
				G1_LOG_INF("current news index = %d\n", prv->news_index);
			}

			if ((mode == 3) && (prv->calendar_count != 0)) {
				calendar_index = prv->calendar_index =
					(uint8_t)(prv->calendar_index + 1) % prv->calendar_count;
				G1_LOG_ERR("current calendar index = %d\n", prv->calendar_index);
			}

			if (mode != 4) {
				DashBoard_Reflash(db, get_dashboard_state(), 4,
						  gs->ui.db.display_mode);
			}
		}
		if (event == UI_EVT_LOW_POWER) {
			G1_LOG_INF("received system low power event.\n");
			get_dashboard_state()->dashboard_ts->low_power = 1;
		}
		if (event == UI_EVT_POWER_RESUME) {
			G1_LOG_INF("received system  power resume event.\n");
			get_dashboard_state()->dashboard_ts->low_power = 0;
		}

		if (get_dashboard_state()->is_master == 1) {
			int low = power_info_battery_ok();
			int64_t now = k_uptime_get();

			if (low == 0) {
				if (get_dashboard_state()->dashboard_ts->low_power != 0) {
					if (prv->power_info_sent) {
						return 0;
					}
					if (now - prv->enter_ts <= 1500) {
						return 0;
					}
				}
				SendPowerInfoToSlave(1);
			} else {
				if (get_dashboard_state()->dashboard_ts->low_power != 1) {
					if (prv->power_info_sent) {
						return 0;
					}
					if (now - prv->enter_ts <= 1500) {
						return 0;
					}
				}
				SendPowerInfoToSlave(0);
			}
			prv->power_info_sent = 1;
		}
		break;
	default:
		break;
	}
	return 0;
}
