/*
 * Message timeout / sync state and the screen state machine run by
 * ble_msg_dispatch_thread (screen_task_dispatch and the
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
#include "services/notifications/notify.h"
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
#include "ui/screens/ui_notification.h"
#include "services/storage/setting_store.h"
#include "comm/g2/svc_onboarding.h"
#include "ui/hub/hub.h"
#include "ui/input.h"
#include "ui/screen_ids.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_lists.h"
#include "comm/g2/svc_settings.h"
#include "ui/sys_menu.h"
#include "ui/sys_pages.h"
#include "ui/screens/dashboard.h"
#include "ui/screens/ui_bitmap.h"

uint8_t msg_busy;
uint8_t new_msg_signal_received;
atomic_t dashboard_flags;
atomic_t close_app_flags;

static K_THREAD_STACK_DEFINE(screen_task_stack, 0x800);
static struct k_thread screen_task_thread_data;
static uint8_t msg_timeout_flag;

/* the dashboard (master): when it was last opened, clicked or slid on (its auto-close time
 * counts from there), a double click asks for its end, a notification lies over it */
static int64_t dashboard_used_ms;
static bool dashboard_close_asked;
static bool dashboard_under;
static bool dashboard_running;
/* the dashboard that follows the "Silent Mode off" page is due then (0: none) */
static int64_t dashboard_due_ms;
/* the head is up and that was taken (or dropped) already: only a new raising counts */
static bool head_up_taken;
/* the bar whose long press went to the page in front */
#define BAR_NONE 0xff
static uint8_t long_bar = BAR_NONE;

void set_msg_timeout_flag(void)
{
	k_uptime_get();
	if (count_unread_messages()) {
		msg_timeout_flag = 1;
	}
}

uint8_t take_msg_timeout_flag(void)
{
	uint8_t ret = msg_timeout_flag;

	if (ret) {
		msg_timeout_flag = 0;
	}
	return ret;
}

/*
 * The message shown is closed without having been read: it counts as unread again, so that
 * it stays among the kept ones and does not come up again by itself. On both lenses (the
 * slave: MSG_SIGNAL_KEEP).
 */
void notification_keep_shown(void)
{
	uint8_t idx = get_cur_show_msg_idx();
	struct notif_msg *m;

	if (idx < count_messages()) {
		m = get_message_by_index(idx);
		if (m->read) {
			m->read = 0;
			m->start_show_time = 0;
		}
	}
	get_dashboard_state()->unread_msg_num = count_unread_messages();
}

int sync_message_signal_to_slave(uint8_t signal)
{
	int64_t start = k_uptime_get();
	uint8_t data[2] = {0};
	int ret;

	data[0] = signal;
	ret = sync_to_slave(get_dashboard_state(), 7, data, 1);
	if (get_dashboard_state()->sync_ack != 2) {
		G1_LOG_ERR("%s failed !", __func__);
	} else {
		G1_LOG_INF("%s successfully !", __func__);
	}
	if (start + 3000 < k_uptime_get()) {
		G1_LOG_ERR("retry sync_to_slave failed !");
	}
	return ret;
}

static void check_showing_message(void)
{
	while (get_msg_show_state() == 5 && cur_message_show_state() == 2) {
		G1_LOG_INF("[csh_debug_msg] check showing msg timeout \n");
		if (sync_message_signal_to_slave(2) >= 3000) {
			continue;
		}
		g_arrMsgContent_count();
		if (get_dashboard_state()->unread_msg_num) {
			set_msg_show_state(6);
		} else {
			set_msg_show_state(0);
			return;
		}
	}
}

static uint32_t get_msg_stay_time(int type, uint32_t def)
{
	switch (type) {
	case 11:
		return 31536000;
	case 12:
		return 1;
	default:
		return def;
	}
}

void handle_msg_touch_key(void)
{
	k_uptime_get();
	G1_LOG_INF("[csh_debug_msg] set touch key flag get_msg_show_state() %d\n",
		   get_msg_show_state());
	if (get_msg_show_state() == 2 || get_msg_show_state() == 4) {
		g_arrMsgContent_count();
		get_dashboard_state()->stay_time_left_s =
			get_msg_stay_time(get_dashboard_state()->display_mode,
					  get_dashboard_state()->message_stay_time);
	}
	get_dashboard_state()->unread_msg_num = count_unread_messages();
	if (get_dashboard_state()->unread_msg_num) {
		clear_timeout_message(1);
		mark_cur_message_read();
		msg_timeout_flag = 1;
	} else {
		set_msg_show_state(0);
		if (get_dashboard_state()->dashboard_mode != 1 &&
		    get_dashboard_state()->imu.mode == 2) {
			trigger_screen_state_change("IMU:wakeup:dashboard", get_dashboard_state(),
						    1);
		}
		if (get_dashboard_state()->is_master == 1) {
			get_dashboard_state()->stay_time_left_s = 0;
		}
	}
}

/*
 * Screen / task state machine run by ble_msg_dispatch_thread
 * (state->dashboard_mode is the current screen id).
 */
#define SCREEN_CHANGED 0xb      /* the screen id changed: dispatch again */
#define TASK_EXITED    (-1)     /* the task finished: back to idle */

static void msg_led_update(void)
{
	if (cur_message_show_state() == 1) {
		set_msg_show_state(5);
	} else if (get_dashboard_state()->unread_msg_num) {
		set_msg_show_state(6);
	} else {
		set_msg_show_state(0);
	}
}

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

/* stop the task on both sides */
static void task_stop(struct GlassesState *state)
{
	sync_to_slave(state, 8, NULL, 0);
	update_persist_task_status_to_idle(state);
}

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
	bool next_msg;
	bool show;
	bool coming;
	bool blocked;

	clear_dashboard_flag();
	if (!is_persist_task_active(state, state->dashboard_mode)) {
		/* unless the dashboard comes next, the display goes off first */
		coming = state->dashboard_ts->dashboard_hold != 0;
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
		msg_led_update();
		take_msg_timeout_flag();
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
	msg_busy = 0;
	while (1) {
		if (IS_DFU(state)) {
			break;
		}
		next_msg = false;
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
					if (ctx->mode == 2) {
						if (get_dashboard_state()->suspend_state != 5 &&
						    is_message_showing()) {
							set_particle_pending();
							if (state->is_master == 1) {
								sync_message_signal_to_slave(1);
								clear_timeout_message(0);
								set_msg_timeout_flag();
								mark_cur_message_read();
								update_temp_task_status(state, 4,
											2);
								trigger_screen_state_change(
									"IMU:wakeup:uncomplete msg",
									state, 1);
							} else if (state->dashboard_mode != 4) {
								/* not the master: wait until the
								 * master switches the screen */
								cnt++;
								k_sleep(K_MSEC(50));
								continue;
							}
							G1_LOG_ERR("goto message show task !\n");
							return SCREEN_CHANGED;
						}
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
					if (state->message_mode) {
						if (cur_message_show_state() == 1 ||
						    get_msg_show_state() == 1) {
							set_particle_pending();
							if (state->is_master == 1) {
								sync_message_signal_to_slave(1);
								clear_timeout_message(0);
								set_msg_timeout_flag();
								mark_cur_message_read();
								update_temp_task_status(state, 4,
											2);
								trigger_screen_state_change(
									"IMU:wakeup:uncomplete msg",
									state, 1);
								return SCREEN_CHANGED;
							}
							if (state->dashboard_mode == 4) {
								G1_LOG_INF(
									"goto message show task !");
								return SCREEN_CHANGED;
							}
							next_msg = true;
						}

						if (!next_msg && state->message_mode) {
							next_msg = true;
						}
					}
					if ((!next_msg) && (get_msg_show_state() == 1)) {
						if (state->is_master == 1) {
							sync_message_signal_to_slave(0);
							update_temp_task_status(state, 5, 2);
							trigger_screen_state_change(
								"BLE:wakeup:new-unread_msg", state,
								1);
							G1_LOG_ERR(
								"goto new message come on task master!\r\n\n");
							return SCREEN_CHANGED;
						}
						if (state->dashboard_mode == 5) {
							G1_LOG_ERR(
								"goto new message come on task slave!\r\n\n");
							return SCREEN_CHANGED;
						}
					}

					if (state->message_mode && state->dashboard_mode == 4) {
						trigger_screen_state_change(
							"BLE:wakeup:next-unread_msg", state, 1);
						break;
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

static int process_for_message_show(struct GlassesState *state, struct imu_ctx *ctx,
				    const char **reason)
{
	uint16_t wait = 1000;
	/* it lies over the dashboard, which comes back after it */
	bool under = dashboard_under;
	uint32_t arrivals;
	int cnt;

	dashboard_under = false;
	while (get_dashboard_state()->unread_msg_num &&
	       get_msg_sync_state(get_dashboard_state()->unread_msg_num - 1) != 4) {
		wait--;
		k_sleep(K_MSEC(1));
		if (!wait) {
			break;
		}
	}
	cnt = 0;
	state->unknown_task_count = 0;
	set_msg_show_state(4);
	state->stay_time_left_s =
		get_msg_stay_time(state->display_mode, get_dashboard_state()->message_stay_time);
	arrivals = notification_arrivals();
	while (1) {
		/* a new notification while one is shown is shown in its place for the whole
		 * display time again (MessageNotify_ui_event_handler 0x4f8f98, FUN_00571888) */
		if (state->is_master == 1 && state->message_mode &&
		    notification_arrivals() != arrivals) {
			arrivals = notification_arrivals();
			mark_cur_message_read();
			notification_restart_shown();
			state->stay_time_left_s = get_msg_stay_time(
				state->display_mode, get_dashboard_state()->message_stay_time);
		}
		if ((!state->message_mode
			     ? ctx->mode == 1 || !state->stay_time_left_s
			     : cur_message_show_state() == 2 || !state->stay_time_left_s) &&
		    state->display_mode == 10) {
			if (state->dashboard_mode == 6) {
				if (get_dashboard_state()->message_mode &&
				    get_dashboard_state()->is_master == 1) {
					get_dashboard_state()->last_sync_ts -= 1000;
				}
				if (state->is_master == 1) {
					sync_canvas_to_slave(state);
					if (state->dashboard_ts->exit_pending) {
						state->dashboard_ts->exit_pending = 0;
					}
				}
				k_sleep(K_MSEC(500));
				get_dashboard_state()->dashboard_ts->dashboard_on = 1;
				update_temp_task_status(get_dashboard_state(), 6, 2);
				return SCREEN_CHANGED;
			}
			sync_to_slave(state, 8, NULL, 0);
			if (state->is_master == 1) {
				update_persist_task_status_to_idle(state);
				if (under) {
					dashboard_open();
				}
			} else if (state->dashboard_mode == 4) {
				k_sleep(K_MSEC(50));
				continue;
			}
			set_msg_show_state(5);
			if (state->is_master == 1) {
				k_sleep(K_MSEC(500));
			}
			if (get_msg_show_state() == 4) {
				continue;
			}
			TASK_EXIT("imu-trigger-off-imm");
		}
		if (IS_DFU(state) || get_dashboard_state()->display_mode == 12) {
			update_persist_task_status_to_idle(state);
			set_msg_show_state(5);
			TASK_EXIT("imu-trigger-off-imm");
		}
		if (state->dashboard_mode != 4) {
			if (state->dashboard_mode == 0) {
				TASK_EXIT("imu-trigger-off-imm");
			}
			return SCREEN_CHANGED;
		}
		cnt++;
		if (state->message_mode && state->is_master == 1 && cnt % 20 == 0 &&
		    state->stay_time_left_s != 0 && state->stay_time_left_s < 30) {
			state->stay_time_left_s--;
		}

		k_sleep(K_MSEC(50));
	}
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
		dashboard_under = false;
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
		if (state->dashboard_mode == 4) {
			dmic_stream_stop();
			dashboard_under = true;
			if (state->is_master == 2) {
				k_msleep(150);
			}
			G1_LOG_INF(
				"goto message show task becasse screen id is E_ID_SCREEN_ANCS_NOTIFICATION!");
			return SCREEN_CHANGED;
		}
		if (state->suspend_state == 1) {
			k_sleep(K_MSEC(50));
			return 0;
		}
		if (msg_timeout_flag && count_messages()) {
			dmic_stream_stop();
			set_particle_pending();
			set_msg_show_state(6);
			dashboard_under = true;
			update_temp_task_status(state, 4, 2);
			trigger_screen_state_change("display msg by touch", state, 1);
			return SCREEN_CHANGED;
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
 * The hub's page (ui/hub/hub.h), until it closes or silent mode or a DFU hides it; a new
 * notification covers it, unless the app asked for running apps to be left alone
 * (avoidDisturbEnable). A hidden page that stays open comes back from idle. In the case and
 * off the head the page stays as it is: only the panels are off (system/monitor.c).
 */
static int process_for_hub(struct GlassesState *state, const char **reason)
{
	int64_t kicked = 0;

	hub_screen_enter();
	while (1) {
		if (IS_DFU(state) || hub_owner() == HUB_OWNER_NONE || state->display_mode == 12) {
			hub_screen_leave();
			update_persist_task_status_to_idle(state);
			TASK_EXIT("hub:closed");
		}
		if (state->dashboard_mode != SCREEN_HUB) {
			hub_screen_leave();
			return SCREEN_CHANGED;
		}
		if (state->is_master == 1 && get_msg_show_state() == 1 && hub_interruptible() &&
		    !notification_avoid_disturb()) {
			hub_screen_leave();
			sync_message_signal_to_slave(0);
			update_temp_task_status(state, SCREEN_NEW_MESSAGE, 2);
			trigger_screen_state_change("hub:new-unread_msg", state, 1);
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

/* screen 5: a new notification came in; show it until it times out or the user acts */
static int process_for_new_message_come_on(struct GlassesState *state, struct imu_ctx *ctx,
					   const char **reason)
{
	int cnt;
	uint32_t msg_id;
	uint32_t id;

	state->stay_time_left_s =
		get_msg_stay_time(state->display_mode, get_dashboard_state()->message_stay_time);
	set_msg_show_state(2);
	cnt = 0;
	msg_id = 0;
	if (get_dashboard_state()->unread_msg_num) {
		msg_id = get_message_by_index(get_dashboard_state()->unread_msg_num - 1)->recv_time;
	}
	while (1) {
		if (IS_DFU(state) || get_dashboard_state()->display_mode == 12) {
			update_persist_task_status_to_idle(state);
			TASK_EXIT("message:imu-trigger-off-imm");
		}
		if (state->is_master == 1 && get_dashboard_state()->unread_msg_num) {
			id = get_message_by_index(get_dashboard_state()->unread_msg_num - 1)
				     ->recv_time;
			if (msg_id != id) {
				state->stay_time_left_s =
					get_msg_stay_time(state->display_mode,
							  get_dashboard_state()->message_stay_time);
				msg_id = id;
			}
		}
		if (state->dashboard_mode != 5) {
			G1_LOG_ERR("goto next screen, new screen %d !\r\n\n",
				   state->dashboard_mode);
			return SCREEN_CHANGED;
		}
		if (ctx->mode == 2 || state->display_mode == 11) {
			set_particle_pending();
			if (state->dashboard_mode == 5 && state->is_master == 1) {
				sync_message_signal_to_slave(1);
				clear_timeout_message(0);
				set_msg_timeout_flag();
				mark_cur_message_read();
				update_temp_task_status(state, 4, 2);
				trigger_screen_state_change("IMU:wakeup:new-notification", state,
							    1);
				G1_LOG_ERR("goto new message come on task master!\r\n\n");
				return SCREEN_CHANGED;
			}
		}
		if (!state->stay_time_left_s) {
			task_stop(state);
			set_msg_show_state(6);
			TASK_EXIT("new-msg-timeout-goto-idle");
		}
		k_sleep(K_MSEC(50));
		cnt++;
		if (state->is_master == 1 && cnt % 20 == 0 && state->stay_time_left_s) {
			state->stay_time_left_s--;
		}
		if (!state->stay_time_left_s) {
			task_stop(state);
			set_msg_show_state(6);
			TASK_EXIT("new-msg-timeout-goto-idle");
		}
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
 * A gesture on a shown notification (the G2's notification page, MessageNotify_Reflash
 * EventHandler 0x4f8e88): a click removes the message shown and goes to the next kept one,
 * or closes the display after the last; a double click closes the display and keeps the
 * message. (A G2's slide goes through the kept ones; this screen shows one message at a
 * time and has nothing to slide: either bar's tap is the click.)
 */
static void notification_gesture(struct GlassesState *state, enum page_gesture g)
{
	if (g == PAGE_CLICK) {
		/* the message sync thread drops it on both lenses and shows the next
		 * (comm/esb/esb_tx.c, handle_msg_touch_key()) */
		slave_msg_key_pending = 1;
	} else if (g == PAGE_BACK) {
		/* kept on both lenses, and its display time is over */
		sync_message_signal_to_slave(MSG_SIGNAL_KEEP);
		notification_keep_shown();
		state->stay_time_left_s = 0;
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
 * Pages this firmware has no start of its own for (the notification list, the quicklist,
 * the notes, teleprompter and navigation from the glasses) count as no shortcut.
 */
static const uint8_t shortcut_service[] = {
	[SHORTCUT_EVEN_AI] = SID_EVEN_AI,
	[SHORTCUT_CONVERSATE] = SID_CONVERSATE,
	[SHORTCUT_TRANSLATE] = SID_TRANSLATE,
	[SHORTCUT_TERMINAL] = SID_TERMINAL,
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
	case SCREEN_NOTIFICATION:
	case SCREEN_NEW_MESSAGE:
		notification_gesture(state, g);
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
		clear_timeout_message(0);
		if (state->is_master == 1) {
			check_showing_message();
		}
		if (state->dashboard_mode != 4) {
			msg_busy = 0;
		}
		if (!state->screen_on && is_task_running(state) == 1) {
			trigger_screen_state_change("BLE:wakeup:running_task", state, 1);
		}
		screen = state->dashboard_mode;
		switch (screen) {
		case 5:
			ret = process_for_new_message_come_on(state, ctx, &reason);
			break;
		case 4:
			ret = process_for_message_show(state, ctx, &reason);
			break;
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
		if (get_msg_show_state() == 1) {
			msg_led_update();
		}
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
