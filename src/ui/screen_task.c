/*
 * The screen state machine run by ble_msg_dispatch_thread (screen_task_dispatch and the
 * process_for_* screen handlers).
 */
#include <string.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "system/logging.h"
#include "ui/screen_task.h"
#include "comm/ble/ble.h"
#include "ui/display_thread.h"
#include "main.h"
#include "services/production_test/production_test.h"
#include "services/storage/storage.h"
#include "ui/screens/ui.h"
#include "system/monitor.h"
#include "system/system_state.h"
#include "comm/esb/esb.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/report.h"
#include "services/tasks/tasks.h"
#include "drivers/mic/dmic.h"
#include "services/power/charger_box.h"
#include "ui/screens/ui_raster_height.h"
#include "services/storage/setting_store.h"
#include "comm/g2/svc_onboarding.h"
#include "ui/hub/hub.h"
#include "ui/input.h"
#include "ui/screen_ids.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_lists.h"
#include "comm/g2/svc_note.h"
#include "comm/g2/svc_settings.h"
#include "comm/g2/svc_navigation.h"
#include "comm/g2/svc_speech.h"
#include "comm/g2/svc_teleprompter.h"
#include "comm/g2/svc_terminal.h"
#include "ui/sys_menu.h"
#include "ui/sys_pages.h"
#include "ui/screens/dashboard.h"
#include "ui/screens/ui_bitmap.h"
#include "ui/screens/ui_onboarding.h"

atomic_t dashboard_flags;
atomic_t close_app_flags;

static K_THREAD_STACK_DEFINE(screen_task_stack, 0x800);
static struct k_thread screen_task_thread_data;

/* the dashboard (master): when it was last opened, clicked or slid on (its auto-close time
 * counts from there), a double click asks for its end */
static int64_t dashboard_used_ms;
static bool dashboard_close_asked;
static bool dashboard_running;
/* the dashboard that follows the "Silent Mode off" page is due then (0: none) */
static int64_t dashboard_due_ms;
/* the head is up and that was taken (or dropped) already: only a new raising counts */
static bool head_up_taken;
/* the bar whose long press went to the page in front */
#define BAR_NONE 0xff
static uint8_t long_bar = BAR_NONE;

/*
 * Screen / task state machine run by ble_msg_dispatch_thread
 * (state->dashboard_mode is the current screen id).
 */
#define SCREEN_CHANGED 0xb      /* the screen id changed: dispatch again */
#define TASK_EXITED    (-1)     /* the task finished: back to idle */

static void clear_dashboard_flag(void)
{
	if (atomic_test_bit(&dashboard_flags, 1)) {
		atomic_clear_bit(&dashboard_flags, 1);
	}
}

/* leave the current screen: the caller goes back to the idle screen */
#define TASK_EXIT(why)                                                                             \
	do {                                                                                       \
		*reason = (why);                                                                   \
		return TASK_EXITED;                                                                \
	} while (0)

/* DFU in progress (local or reported by the box) */
#define IS_DFU(state) ((state)->work_mode == 1 || get_dashboard_state()->work_mode == 8)

/* ---- the dashboard's start and end (master) ---- */

void dashboard_open(void)
{
	struct GlassesState *state = get_dashboard_state();

	/* SVC_Settings_AppLaunchCheck (0x46f402): not in silent mode, not during an update */
	if (state->is_master != 1 || state->display_mode == DISPLAY_MODE_SILENT || IS_DFU(state)) {
		return;
	}
	/* the idle screen opens it on both lenses, and it stays until it is let go of */
	state->dashboard_ts->dashboard_hold = DASHBOARD_HOLD_PHONE;
}

/*
 * Master, nothing displayed: what starts the dashboard by itself. The head came up (a G2's
 * look-up event, _SyncScheduleManagerThreadHandler 0x4678a4: "imu startup enable,start up
 * dashboard app"): once per raising, with the head-up switch on, outside the onboarding and
 * unless input events are blocked then (DRV_IMUSendUIEvent 0x4b8864 asks
 * SVC_Settings_InputEventCheck: the event is dropped, the head has to come up again). And
 * the dashboard that follows the "Silent Mode off" page.
 */
static void idle_dashboard_starts(struct GlassesState *state, struct imu_ctx *ctx)
{
	if (ctx->mode != 2) {
		head_up_taken = false;
	} else if (!head_up_taken && state->suspend_state != 5) {
		head_up_taken = true;
		/* "imu startup disable(head_up_switch off),drop lookup event", "onboarding is
		 * running,drop lookup event" */
		if (!get_dashboard_startup_mode() && !onboarding_running() && input_allowed()) {
			dashboard_open();
		}
	}
	if (dashboard_due_ms != 0 && k_uptime_get() >= dashboard_due_ms) {
		dashboard_due_ms = 0;
		dashboard_open();
	}
}

/*
 * Send the display position (distance and height level) to the slave.  A macro, not a
 * function: the log carries the __func__ of the screen handler that expands it.
 */
#define sync_canvas_to_slave(state)                                                                \
	do {                                                                                       \
		uint8_t data[3];                                                                   \
                                                                                                   \
		G1_LOG_WRN("master sync distance_level:%d,height_level:%d\n",                      \
			   (state)->panel.distance_level, (state)->panel.height_level);            \
		data[0] = 0xb;                                                                     \
		data[1] = (state)->panel.distance_level;                                           \
		data[2] = (state)->panel.height_level;                                             \
		sync_to_slave((state), 0xc, data, 3);                                              \
		panel_window_update(state);                                                        \
	} while (0)

/*
 * While a watchface layout is uploaded nothing starts from the idle display, as on a G2
 * (DispStartBlockingEn 0x4674f0: every start request is dropped): what asked for the
 * dashboard meanwhile (a double tap, the phone, a raised head) is forgotten on both lenses.
 */
static void drop_start_requests(struct GlassesState *state, struct imu_ctx *ctx)
{
	bool asked = state->double_tap_dashboard_on || state->dashboard_ts->dashboard_hold;
	uint8_t d[2] = {0x0a, 2};

	state->double_tap_dashboard_on = 0;
	state->dashboard_ts->dashboard_hold = 0;
	dashboard_due_ms = 0;
	sys_pages_drop_starts();
	if (ctx->mode == 2) {
		/* this raising of the head is used up: only a new head-up opens the dashboard */
		head_up_taken = true;
	}
	if (asked) {
		sync_to_slave(state, 6, d, 2);
	}
}

static int process_for_IDLE(struct GlassesState *state, struct imu_ctx *ctx)
{
	struct msg_status *persist = state->task_status;
	int cnt;
	int i;
	bool show;
	bool coming = false;
	bool blocked;

	clear_dashboard_flag();
	if (!is_persist_task_active(state, state->dashboard_mode)) {
		/* unless the dashboard comes next, or a page that lies over the dashboard which
		 * has just made way for it (the dashboard goes on behind the page, as a G2's
		 * stays under a foreground app), the display goes off first */
		coming = state->dashboard_ts->dashboard_hold != 0 ||
			 (hub_screen_wanted() && hub_over_dashboard());
		if (!coming) {
			trigger_screen_state_change("goto idle1", state, 0);
			if (get_dashboard_state()->is_master == 2 &&
			    k_sem_count_get(&get_dashboard_state()->sem_2) == 0) {
				k_sem_give(&get_dashboard_state()->sem_2);
			}
		}
		state->dashboard_mode = 0;
		state->task_status->task = 0;
		state->task_status->status = 1;
		if (!coming) {
			i = 100;
			while (state->suspend_state != 1) {
				k_msleep(10);
				if (!--i) {
					break;
				}
			}
		}
		G1_LOG_WRN(
			"Now, I will goto run IDLE ^v^ g->persist_task->screen_id %d, persist->status %d pkg->screen_id %d\n",
			state->task_status->task, persist->status, state->dashboard_mode);
	}
	cnt = 0;
	while (1) {
		if (IS_DFU(state)) {
			break;
		}
		if (state->display_mode == DISPLAY_MODE_SILENT ||
		    (state->is_master == 1 && !is_ble_device_bound())) {
			/* nothing starts in silent mode or without a phone bound, and nothing is
			 * owed afterwards */
			state->dashboard_ts->dashboard_hold = 0;
		}
		blocked = state->is_master == 1 && display_start_blocked();
		if (blocked) {
			drop_start_requests(state, ctx);
		} else if (state->is_master == 1) {
			idle_dashboard_starts(state, ctx);
			sys_pages_idle();
		}
		if (coming && state->dashboard_ts->dashboard_hold == 0 && !hub_screen_wanted()) {
			/* what the display stayed on for does not come any more (the page closed
			 * before its screen opened): it goes off after all */
			coming = false;
			trigger_screen_state_change("goto idle1", state, 0);
		}
		if (!blocked && !is_in_box() &&
		    !(state->display_mode == 12 &&
		      (persist->task != 7 || state->dashboard_mode != 7))) {
			if (is_persist_task_active(state, state->dashboard_mode) == 1) {
				state->dashboard_mode = persist->task;
				if (state->dashboard_ts->exit_pending) {
					state->dashboard_ts->exit_pending = 0;
				}
				trigger_screen_state_change("BLE:wakeup:persist_task", state, 1);
				break;
			}
			/* a hub page comes up from idle, and back after what covered it */
			if (hub_screen_wanted()) {
				update_persist_task_status(state, SCREEN_HUB, 2);
				trigger_screen_state_change("hub:page", state, 1);
				break;
			}
			if (get_pt_test_mode() != 1) {
				if (!is_ble_device_bound() ||
				    get_dashboard_state()->bitmap_info->sync_pending) {
					cnt++;
					if ((cnt & 0x1f) == 0) {
						G1_LOG_ERR(
							"There is an unfinished task,skip the local tasks:%d,%d\n",
							is_ble_device_bound(),
							get_dashboard_state()
								->bitmap_info->sync_pending);
					}
				} else {
					if (state->dashboard_ts->exit_pending &&
					    state->dashboard_ts->dashboard_hold) {
						/* a dashboard that is asked for now is not the
						 * one that was to make way */
						state->dashboard_ts->exit_pending = 0;
					}
					if (state->dashboard_ts->exit_pending) {
						cnt++;
						k_msleep(50);
						if (cnt >= 80) {
							state->dashboard_ts->exit_pending = 0;
						} else if (cnt % 40 == 0) {
							G1_LOG_WRN(
								"dashboard wait for starting other task\n");
						}
						continue;
					}
					/* the dashboard was asked for (dashboard_open(); on the
					 * slave: by the master) */
					show = state->dashboard_ts->dashboard_hold != 0;
					if (show) {
						clear_dashboard_flag();
						if (state->is_master == 1) {
							sync_canvas_to_slave(state);
							if (is_persist_task_active(
								    state, state->dashboard_mode) ==
							    1) {
								continue;
							}
							/* the phone had it opened: the slave
							 * holds its own too */
							if (state->dashboard_ts->dashboard_hold ==
							    DASHBOARD_HOLD_PHONE) {
								uint8_t hold[2] = {0x0a, 3};

								sync_to_slave(state, 6, hold, 2);
							}
						}
						get_dashboard_state()->dashboard_ts->dashboard_on =
							1;
						update_temp_task_status(state, 6, 2);
						trigger_screen_state_change("IMU:wakeup:dashboard",
									    state, 1);
						return SCREEN_CHANGED;
					}
				}
			}
		}
		cnt++;
		if (state->is_master == 1) {
			ctx->set_cb(ctx, 0x50);
		}
		k_sleep(K_MSEC(50));
	}
	if (state->is_master == 1) {
		ctx->set_cb(ctx, 0x26);
	}
	return 0;
}

static int dashboard_goto_persist_task(struct GlassesState *state)
{
	if (!task_uses_mic(state->task_status->task)) {
		dmic_stream_stop();
	}
	state->dashboard_mode = state->task_status->task;
	return SCREEN_CHANGED;
}

static int dashboard_show(struct GlassesState *state, struct imu_ctx *ctx, const char **reason)
{
	uint8_t d[2];
	bool do_close;
	bool auto_close;

	state->unknown_task_count = 0;
	clear_dashboard_flag();
	if (!dashboard_running) {
		/* it opens (not: it goes on after a pass with the display suspended) */
		dashboard_running = true;
		dashboard_used_ms = k_uptime_get();
		dashboard_close_asked = false;
	}
	while (1) {
		if (IS_DFU(state)) {
			update_persist_task_status_to_idle(state);
			TASK_EXIT("dashboard:imu-trigger-off-imm");
		}
		if (state->dashboard_mode == SCREEN_IDLE) {
			/* ended from outside (exit_running_task(): the app's "close all",
			 * silent mode) */
			TASK_EXIT("dashboard:ended");
		}
		/* it is up for as long as it is held (dashboard_open(); on the slave: by the
		 * master). A lowered head does not close it (the G2's dashboard leaves the
		 * head-down event out, 0x4ad1b4). */
		do_close = !state->dashboard_ts->dashboard_hold;
		/* The master lets go of it on both lenses: on a double click (page event 0x48 ->
		 * Dashboard_Fadeout_Anim_Start 0x500ac4), or when the auto-close time
		 * (GlassesState.dashboard_auto_close, set by the phone) has passed since it
		 * opened or was last clicked or slid on (0x4ad7e4, 0x4ad1b4). */
		auto_close = !do_close && state->is_master == 1 &&
			     (dashboard_close_asked ||
			      /* the upload of a watchface layout closes it too (a G2:
			       * RequestDisplayExit in handle_request_upgrade_pb_file 0x519b4a) */
			      display_start_blocked() ||
			      /* (not while a widget's page is open: 0x4ad7e4 counts only with no
			       * widget expanded; the gesture that closes the page starts the time
			       * again) */
			      (state->dashboard_auto_close != DASHBOARD_AUTO_CLOSE_NEVER &&
			       !dashboard_page_open() &&
			       k_uptime_get() - dashboard_used_ms >=
				       (int64_t)state->dashboard_auto_close * MSEC_PER_SEC));
		if (auto_close) {
			d[0] = 0x0a;
			d[1] = 2;
			sync_to_slave(state, 6, d, 2);
			state->dashboard_ts->dashboard_hold = 0;
		}
		if (do_close || auto_close) {
			clear_dashboard_flag();
			if (is_persist_task_active(state, state->dashboard_mode) == 1 &&
			    !state->dashboard_ts->exit_pending) {
				return dashboard_goto_persist_task(state);
			}
			dmic_stream_stop();
			sync_to_slave(state, 8, NULL, 0);
			update_persist_task_status_to_idle(state);
			TASK_EXIT("dashboard:imu-trigger-off-imm");
		}
		if (!state->dashboard_ts->exit_pending) {
			if (is_persist_task_active(state, state->dashboard_mode) == 1) {
				if (!task_uses_mic(state->task_status->task)) {
					dmic_stream_stop();
				}
				switch (state->sync_status.task) {
				case 7:
				case 14:
				case 15:
				case 17:
					state->dashboard_mode = state->sync_status.task;
					return SCREEN_CHANGED;
				default:
					state->unknown_task_count++;
					break;
				}
			}
			if (state->dashboard_mode == 1) {
				TASK_EXIT("dashboard:imu-trigger-off-imm");
			}
		}
		if (is_master() == 1 && state->dashboard_ts->exit_pending == 1) {
			state->dashboard_ts->exit_pending = 2;
		}
		/* asked to give way: to a task, or to a hub page, which comes up from idle */
		if (state->dashboard_ts->exit_pending == 2 &&
		    (is_persist_task_active(state, state->dashboard_mode) == 1 ||
		     hub_screen_wanted())) {
			d[0] = 2;
			d[1] = 9;
			if (sync_to_slave(state, 6, d, 2) < 3000) {
				G1_LOG_WRN("sync close dashboard!\n");
				display_close_screen(6);
				while (state->dashboard_ts->dashboard_on == 1) {
					k_sleep(K_MSEC(50));
				}
				state->dashboard_ts->exit_pending = 0;
				return dashboard_goto_persist_task(state);
			}
			G1_LOG_ERR("sync exit dashboard fail!\n");
		}
		if (state->suspend_state == 1) {
			k_sleep(K_MSEC(50));
			return 0;
		}
		get_dashboard_state();
		k_sleep(K_MSEC(50));
	}
}

/* screen 6: the dashboard, until it closes or gives way */
static int process_for_DASHBOARD_show(struct GlassesState *state, struct imu_ctx *ctx,
				      const char **reason)
{
	int ret = dashboard_show(state, ctx, reason);

	/* what asked for the dashboard, and what asked it to make way, end with it (0: the
	 * dashboard goes on) */
	if (ret != 0) {
		dashboard_running = false;
		state->dashboard_ts->dashboard_hold = 0;
		state->dashboard_ts->exit_pending = 0;
	}
	return ret;
}

/*
 * Screen 7: the page of a silent-mode switch ("Silent Mode activated" / "Silent Mode off" on a
 * G2, silent_mode_ui_event_handler 0x46eabc): closed after SILENT_PAGE_MS; after the "off"
 * page the master starts the dashboard SILENT_DASHBOARD_MS later.
 */
#define SILENT_PAGE_MS      3000 /* 180 display ticks */
#define SILENT_DASHBOARD_MS 500
#define SILENT_PAGE_OFF     1    /* bitmap_info->mode of the "off" page */

static int process_for_not_disturb(struct GlassesState *state, const char **reason)
{
	state->bitmap_info->sync_pending = 0;
	while (1) {
		if (state->bitmap_info->enable &&
		    k_uptime_get() - state->bitmap_info->deadline > SILENT_PAGE_MS) {
			state->bitmap_info->enable = 0;
		}
		if (IS_DFU(state)) {
			update_persist_task_status_to_idle(state);
			TASK_EXIT("not_disturb:dfu");
		}
		if (!state->bitmap_info->enable) {
			update_persist_task_status_to_idle(state);
			if (state->is_master == 1 && state->bitmap_info->mode == SILENT_PAGE_OFF &&
			    state->display_mode != DISPLAY_MODE_SILENT) {
				dashboard_due_ms = k_uptime_get() + SILENT_DASHBOARD_MS;
			}
			TASK_EXIT("not_disturb:self exit");
		}
		if (state->dashboard_mode == 1) {
			TASK_EXIT("not_disturb:imu-trigger-off-imm");
		}
		k_sleep(K_MSEC(50));
	}
}

/* simple tasks: run until the task flag drops */
#define SIMPLE_TASK(name, flag, sleep_ms)                                                          \
	while (1) {                                                                                \
		if (IS_DFU(state)) {                                                               \
			update_persist_task_status_to_idle(state);                                 \
			TASK_EXIT(name ":dfu");                                                    \
		}                                                                                  \
		if (!(flag)) {                                                                     \
			sync_to_slave(state, 8, NULL, 0);                                          \
			update_persist_task_status_to_idle(state);                                 \
			if (state->is_master == 1) {                                               \
				k_sleep(K_MSEC(sleep_ms));                                         \
			}                                                                          \
			TASK_EXIT(name ":self exit");                                              \
		}                                                                                  \
		if (state->dashboard_mode == 1) {                                                  \
			TASK_EXIT(name ":imu-trigger-off-imm");                                    \
		}                                                                                  \
		k_sleep(K_MSEC(50));                                                               \
	}

static int process_for_onboarding(struct GlassesState *state, const char **reason)
{
	SIMPLE_TASK("onboarding", state->onboarding->active, 100)
}

static int process_for_raster_height(struct GlassesState *state, const char **reason)
{
	SIMPLE_TASK("raster_height", state->raster_height_cfg[0], 500)
}

static int process_for_set_imu_pitch(struct GlassesState *state, const char **reason)
{
	SIMPLE_TASK("set_imu_pitch", state->horiz_pitch_cfg[0], 500)
}

/*
 * The hub's page (ui/hub/hub.h), until it closes or silent mode or a DFU hides it. A hidden
 * page that stays open comes back from idle. In the case and off the head the page stays as
 * it is: only the panels are off (system/monitor.c).
 */
/*
 * The hub's page has closed. Where it lay over the dashboard and the dashboard comes back, the
 * display stays on for it, as it stays on a G2: the right lens has the dashboard asked for at
 * once (ui/sys_pages.c; the page's owner says so a moment after it closed the page), the left
 * lens hears of that from the right one, or else of the display going off. True: the dashboard
 * is asked for.
 */
static bool dashboard_back_after_page(struct GlassesState *state)
{
	int polls = state->is_master == 1 ? 4 : 20;

	if (IS_DFU(state) || state->display_mode == 12 || !hub_over_dashboard()) {
		return false;
	}
	while (hub_owner() == HUB_OWNER_NONE && state->dashboard_mode == SCREEN_HUB &&
	       state->screen_on && state->dashboard_ts->dashboard_hold == 0 && polls-- > 0) {
		if (state->is_master != 1 || !sys_pages_dashboard_back()) {
			k_msleep(25);
		}
	}
	return hub_owner() == HUB_OWNER_NONE && state->dashboard_mode == SCREEN_HUB &&
	       state->dashboard_ts->dashboard_hold != 0;
}

static int process_for_hub(struct GlassesState *state, const char **reason)
{
	int64_t kicked = 0;
	bool back;

	hub_screen_enter();
	while (1) {
		if (IS_DFU(state) || hub_owner() == HUB_OWNER_NONE || state->display_mode == 12) {
			back = dashboard_back_after_page(state);
			hub_screen_leave();
			update_persist_task_status_to_idle(state);
			if (back) {
				/* the idle screen opens the dashboard, the display on */
				return SCREEN_CHANGED;
			}
			TASK_EXIT("hub:closed");
		}
		if (state->dashboard_mode != SCREEN_HUB) {
			hub_screen_leave();
			return SCREEN_CHANGED;
		}
		/* the screen refresh thread opens the screen on the display thread; a slave's only
		 * does it on a sync round of the master: make sure the page gets drawn */
		if (hub_draw_pending() && state->suspend_state == 0 &&
		    k_uptime_get() - kicked > 300) {
			kicked = k_uptime_get();
			display_reflash_screen(SCREEN_HUB);
		}
		k_sleep(K_MSEC(50));
	}
}

/* ---- silent mode and the gestures (master, input thread: ui/input.c) ---- */

/*
 * Silent mode switched on the glasses, by the both-bars hold or the menu's entry
 * (SilentMode_ToggleByLocalLongPress 0x46e892): not while its page is showing. Both lenses
 * switch and show the page; the phone is told by the settings service (events 0x04 on,
 * 0x05 off).
 */
void silent_mode_toggle(void)
{
	struct GlassesState *state = get_dashboard_state();

	if (state->is_master != 1 || IS_DFU(state) ||
	    state->dashboard_mode == SCREEN_DO_NOT_DISTURB || state->bitmap_info->sync_pending) {
		return;
	}
	if (state->display_mode == DISPLAY_MODE_SILENT) {
		report_event_to_phone(5);
		if (sync_to_slave(state, 5, NULL, 0) < 3000) {
			show_not_disturb_bitmap(SILENT_PAGE_OFF);
		}
		state->display_mode = DISPLAY_MODE_NORMAL;
	} else {
		report_event_to_phone(4);
		sys_pages_close();
		sync_to_slave(state, 4, NULL, 0);
		exit_running_task(state, 0);
		state->display_mode = DISPLAY_MODE_SILENT;
		exit_running_task(state, 1);
		request_not_disturb_bitmap(0);
	}
	/* stored */
	state->dashboard_cmd = 3;
	k_sem_give(&state->dashboard_position_sem);
}

/* a gesture on a hub page: the hub maps the bars itself (ui/hub/hub.h) */
static void hub_gesture(uint8_t event, uint8_t bar)
{
	enum hub_lens lens = bar == INPUT_BAR_LEFT ? HUB_LENS_LEFT : HUB_LENS_RIGHT;

	switch (event) {
	case INPUT_SINGLE_CLICK:
		hub_input(HUB_KEY_TAP, lens);
		break;
	case INPUT_TRIPLE_CLICK:
		/* the G1's slide back (ui/input.h) */
		hub_input(HUB_KEY_UP, lens);
		break;
	case INPUT_DOUBLE_CLICK:
		hub_input(HUB_KEY_DOUBLE_TAP, lens);
		break;
	case INPUT_LONG_PRESS:
		long_bar = bar;
		hub_input(HUB_KEY_LONG_PRESS, lens);
		break;
	case INPUT_RELEASE:
		/* the end of a long press the page was given */
		hub_input(HUB_KEY_LONG_RELEASE, lens);
		break;
	default:
		break;
	}
}

/*
 * A gesture on the dashboard (Dashboard_InputEventWarp 0x500bf8 and the widget pages'
 * handlers): a double click on the main page closes the dashboard (page event 0x48 ->
 * Dashboard_Fadeout_Anim_Start 0x500ac4); a click, a slide and, inside a widget's page, the
 * double click are the page's (ui/screens/dashboard_g2.c), and each starts the auto-close
 * time again (0x4ad1b4). The triple tap, the G1's slide back (ui/input.h), is
 * DASH_G_PREV.
 */
static void dashboard_screen_gesture(enum page_gesture g)
{
	if (g == PAGE_LONG_PRESS) {
		sys_page_dashboard_long_press();
	} else if (g == PAGE_BACK && !dashboard_page_open()) {
		dashboard_close_asked = true;
	} else if (g == PAGE_CLICK || g == PAGE_NEXT || g == PAGE_PREV || g == PAGE_BACK) {
		dashboard_used_ms = k_uptime_get();
		dashboard_gesture(g == PAGE_CLICK  ? DASH_G_CLICK
				  : g == PAGE_NEXT ? DASH_G_NEXT
				  : g == PAGE_PREV ? DASH_G_PREV
						   : DASH_G_BACK);
	}
}

/*
 * Master: an input event that passed the input manager (ui/input.c), for the screen that is
 * up. With nothing displayed (_SyncScheduleManagerThreadHandler 0x4678a4): a double click
 * starts the dashboard, click then long press the menu, ten clicks the legal page, anything
 * else is dropped ("idle only support touch bar double click event"). With a page displayed
 * (inputEventDataHandler 0x44480a) the page is given the event as its gesture
 * (input_page_gesture(), ui/input.h); click then long press is the menu's, ten clicks the
 * legal page's.
 */
/* the pad whose long press started QuickNote: its release ends the recording */
static uint8_t quicknote_bar = BAR_NONE;

/*
 * The long press of the pad the app gave a shortcut (firmware 2.3.2.14: the idle start
 * 0x467134, shortcut_decide 0x46bab4 over a page): its app starts as from the menu.
 * Pages this firmware has no start of its own for (the quicklist) count as no shortcut.
 */
static const uint8_t shortcut_service[] = {
	[SHORTCUT_EVEN_AI] = SID_EVEN_AI,
	[SHORTCUT_CONVERSATE] = SID_CONVERSATE,
	[SHORTCUT_TRANSLATE] = SID_TRANSLATE,
	[SHORTCUT_TELEPROMPT] = SID_TELEPROMPTER,
	[SHORTCUT_NAVIGATE] = SID_NAVIGATION,
	[SHORTCUT_TERMINAL] = SID_TERMINAL,
	[SHORTCUT_NOTE] = SID_NOTE,
};

/* nothing displayed, or the dashboard: true if the pad's app started */
static bool shortcut_start(uint8_t bar)
{
	uint8_t app = shortcut_app(bar);

	if (app == SHORTCUT_MENU) {
		sys_page_menu_gesture();
		return true;
	}
	if (app == SHORTCUT_QUICK_NOTE) {
		/* the draft records while the pad is held (note_foreground.c) */
		quicknote_bar = bar;
		note_draft_key(true);
		return true;
	}
	if (app == SHORTCUT_NOTIFICATION) {
		/* the list of the kept notifications, as from the menu (not over an app's
		 * page: there the long press stays the page's) */
		report_event_to_phone(REPORT_EVENT_MENU_START | SID_NOTIFICATION);
		return true;
	}
	if (app == SHORTCUT_TELEPROMPT) {
		/* its file list, or without the phone its notice */
		teleprompter_menu_start();
		return true;
	}
	if (app == SHORTCUT_NAVIGATE) {
		/* its start page, or without the phone its notice */
		navigation_menu_start();
		return true;
	}
	if (app == SHORTCUT_TERMINAL) {
		/* "Connecting to host", or without the phone its notice */
		terminal_menu_start();
		return true;
	}
	if (app == SHORTCUT_NOTE) {
		/* the Note app (0x113), as from the menu's "QuickNote" */
		note_menu_start();
		return true;
	}
	if (app == SHORTCUT_TRANSLATE || app == SHORTCUT_CONVERSATE) {
		/* its page that asks the app for a session, or without the phone its notice */
		speech_menu_start(shortcut_service[app]);
		return true;
	}
	if (app < ARRAY_SIZE(shortcut_service) && shortcut_service[app] != 0) {
		report_event_to_phone(REPORT_EVENT_MENU_START | shortcut_service[app]);
		return true;
	}
	return false;
}

/* the app the shortcut's question asks for ("YES, switch bg %d -> %d", 0x6159ca) */
static uint8_t shortcut_target;

static void shortcut_answer(bool yes)
{
	if (yes) {
		sys_page_switch_app(shortcut_target);
	}
}

/*
 * The shortcut's long press over an app's hub page (shortcut_decide 0x46bab4, shortcut_execute
 * 0x44431c). The menu comes up over the app; an app that is the one that runs says so
 * ("%s already open", the system hint, for 4 s); another app that runs is not ended before
 * the user says so ("Close %s\nand open %s?", NO in focus). A display that the menu switched
 * off is woken first, a long press while the question is up is dropped. True: the long press
 * was the shortcut's; false: the page's own, as without a shortcut.
 */
static bool shortcut_over_page(uint8_t bar)
{
	uint8_t app = shortcut_app(bar);
	uint8_t sid = app < ARRAY_SIZE(shortcut_service) ? shortcut_service[app] : 0;
	uint8_t owner = hub_owner();
	const char *name = sys_page_app_name(sid);
	const char *runs = sys_page_app_name(owner);
	char text[80];

	if (owner == HUB_OWNER_NONE || (sid == 0 && app != SHORTCUT_MENU)) {
		return false;
	}
	if (sys_menu_question_up()) {
		return true;
	}
	sys_menu_display_wake();
	if (app == SHORTCUT_MENU) {
		/* in front already: it stays */
		if (owner != SID_MENU && !hub_overlay_up()) {
			sys_page_menu_gesture();
		}
		return true;
	}
	if (sid == SID_EVEN_AI) {
		/* a page of the foreground layer: it starts over anything, and is woken again
		 * when it is what is up */
		report_event_to_phone(REPORT_EVENT_MENU_START | sid);
		return true;
	}
	if (owner == sid && name != NULL) {
		snprintf(text, sizeof(text), "%s already open", name);
		sys_menu_hint(text);
		return true;
	}
	/* the apps of a G2's background layer: the ones the menu names, and an EvenHub page */
	if (owner == SID_EVENHUB) {
		runs = "EvenHub";
	}
	if (runs == NULL || name == NULL || owner == SID_EVEN_AI || owner == SID_DASHBOARD ||
	    owner == SID_NOTIFICATION) {
		return false;
	}
	shortcut_target = sid;
	snprintf(text, sizeof(text), "Close %s\nand open %s?", runs, name);
	sys_menu_question(text, shortcut_answer);
	return true;
}

void screen_gesture(uint8_t event, uint8_t bar)
{
	struct GlassesState *state = get_dashboard_state();
	uint8_t screen = state->dashboard_mode;
	/* what slides: the dashboard */
	enum page_gesture g = input_page_gesture(event, bar, screen == SCREEN_DASHBOARD);

	if (state->is_master != 1) {
		return;
	}
	/* the app's onboarding page takes the gestures while it is in front: its tutorial's,
	 * and none for the menu or a shortcut (ui/screens/ui_onboarding.c) */
	if (onboarding_page_gesture(event, bar)) {
		return;
	}
	if (event == INPUT_RELEASE && quicknote_bar == bar) {
		quicknote_bar = BAR_NONE;
		note_draft_key(false);
		return;
	}
	/* a release goes on only as the end of a long press that a hub page was given */
	if (event == INPUT_RELEASE) {
		if (long_bar == bar) {
			long_bar = BAR_NONE;
			if (screen == SCREEN_HUB) {
				hub_gesture(event, bar);
			}
		}
		return;
	}
	long_bar = BAR_NONE;
	if (event == INPUT_DECA_CLICK) {
		sys_page_legal();
		return;
	}
	if (event == INPUT_CLICK_THEN_LONG_PRESS) {
		sys_page_menu_gesture();
		return;
	}
	/* nothing displayed, or the dashboard: the pad with a shortcut starts its app; without
	 * one the long press is dropped, or the dashboard's (its hint) */
	if (event == INPUT_LONG_PRESS && hub_owner() == HUB_OWNER_NONE && !onboarding_running() &&
	    (screen == SCREEN_IDLE || screen == SCREEN_WAIT_HEAD_DOWN ||
	     screen == SCREEN_DASHBOARD) &&
	    shortcut_start(bar)) {
		return;
	}
	if (event == INPUT_LONG_PRESS && screen == SCREEN_HUB && !onboarding_running() &&
	    shortcut_over_page(bar)) {
		return;
	}
	switch (screen) {
	case SCREEN_IDLE:
	case SCREEN_WAIT_HEAD_DOWN:
		/* not under a hub page that waits for its screen */
		if (event == INPUT_DOUBLE_CLICK && hub_owner() == HUB_OWNER_NONE) {
			dashboard_open();
		}
		break;
	case SCREEN_HUB:
		hub_gesture(event, bar);
		break;
	case SCREEN_DASHBOARD:
		dashboard_screen_gesture(g);
		break;
	case SCREEN_RASTER_HEIGHT:
		/* the dashboard shown for a position setting: closed as the dashboard is */
		if (g == PAGE_BACK) {
			state->raster_height_cfg[0] = 0;
		}
		break;
	case SCREEN_SET_IMU_PITCH:
		/* the head-up calibration page (a G2's 0x46d1d8): a click takes the head's
		 * pitch as the zero position, a double click closes the page; both are the
		 * settings service's, which tells the app */
		if (g == PAGE_CLICK) {
			report_event_to_phone(REPORT_EVENT_CALIBRATION_CLICK);
		} else if (g == PAGE_BACK) {
			report_event_to_phone(REPORT_EVENT_CALIBRATION_CLOSE);
		}
		break;
	default:
		break;
	}
}

/* Screen state machine of ble_msg_dispatch_thread: run the handler of the current
 * screen until a handler ends its task; a changed screen id dispatches again. */
int screen_task_dispatch(struct GlassesState *state, struct imu_ctx *ctx)
{
	int ret = 0;
	const char *reason = NULL;
	uint8_t screen;

	do {
		memset(state->ui.buf, 0, sizeof(state->ui.buf));
		if (!state->screen_on && is_task_running(state) == 1) {
			trigger_screen_state_change("BLE:wakeup:running_task", state, 1);
		}
		screen = state->dashboard_mode;
		switch (screen) {
		case 6:
			ret = process_for_DASHBOARD_show(state, ctx, &reason);
			break;
		case 7:
			ret = process_for_not_disturb(state, &reason);
			break;
		case 14:
			ret = process_for_onboarding(state, &reason);
			break;
		case 15:
			ret = process_for_raster_height(state, &reason);
			break;
		case 17:
			ret = process_for_set_imu_pitch(state, &reason);
			break;
		case SCREEN_HUB:
			ret = process_for_hub(state, &reason);
			break;
		case 0:
			ret = process_for_IDLE(state, ctx);
			break;
		case SCREEN_WAIT_HEAD_DOWN:
			/* not used: a head that stays up starts nothing by itself */
			state->dashboard_mode = 0;
			ret = SCREEN_CHANGED;
			break;
		default:
			k_sleep(K_MSEC(1000));
			break;
		}
		/* a head that came up while something was displayed starts nothing afterwards
		 * (a G2 hands that event to the onboarding page only, 0x44480a) */
		if (screen > SCREEN_WAIT_HEAD_DOWN && ctx->mode == 2) {
			head_up_taken = true;
		}
	} while (ret == SCREEN_CHANGED);
	if (ret == TASK_EXITED) {
		trigger_screen_state_change(reason, state, 0);
		k_msleep(150);
	}
	return 0;
}

static void screen_task_thread(void *p1, void *p2, void *p3)
{
	struct GlassesState *state = p1;

	G1_LOG_WRN("enter\n");
	memset(state->task_status, 0, sizeof(struct msg_status));
	while (1) {
		if (!(state->module_mask & BIT(7))) {
			k_msleep(1000);
			continue;
		}
		screen_task_dispatch(state, &state->imu);
		while (state->work_mode == 1 || get_dashboard_state()->work_mode == 8) {
			k_sleep(K_MSEC(5000));
		}
		k_msleep(25);
	}
}

void screen_task_start(struct GlassesState *state)
{
	k_thread_create(&screen_task_thread_data, screen_task_stack,
			K_THREAD_STACK_SIZEOF(screen_task_stack), screen_task_thread, state, NULL,
			NULL, -12, 0, K_NO_WAIT);
}
