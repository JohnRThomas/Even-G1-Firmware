/*
 * Message timeout / sync state and the screen state machine run by
 * ble_msg_dispatch_thread (screen_task_dispatch and the
 * process_for_* screen handlers).
 */
#include <string.h>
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
#include "comm/ble/report.h"
#include "services/tasks/tasks.h"
#include "drivers/mic/dmic.h"
#include "services/power/charger_box.h"
#include "ui/screens/ui_raster_height.h"
#include "ui/screens/ui_notification.h"
#include "services/storage/setting_store.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"
#include "comm/g2/svc_dashboard.h"

uint8_t msg_busy;
uint8_t new_msg_signal_received;
atomic_t dashboard_flags;
atomic_t close_app_flags;

static K_THREAD_STACK_DEFINE(screen_task_stack, 0x800);
static struct k_thread screen_task_thread_data;
static uint8_t msg_timeout_flag;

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

int send_msg_key_to_master(void)
{
	uint16_t retry = 1000;
	int i;
	int ret;
	struct notif_msg *msg;

	msg_busy = 1;
	do {
		msg = get_message_by_index(10);
		if (!msg->app_identifier[0] || !msg->pos) {
			break;
		}
		k_sleep(K_MSEC(1));
	} while (--retry);

	if (sync_to_master(get_dashboard_state(), 10, NULL, 0) < 2000 &&
	    get_dashboard_state()->sync_ack == 2) {
		for (i = 0; i < 10; i++) {
			if (new_msg_signal_received) {
				break;
			}
			k_sleep(K_MSEC(100));
		}
		if (new_msg_signal_received) {
			new_msg_signal_received = 0;
			get_dashboard_state()->unread_msg_num = count_unread_messages();
			ret = 0;
		} else {
			ret = -1;
		}
	} else {
		G1_LOG_ERR("#########timeout,should retry !");
		ret = -1;
	}
	msg_busy = 0;
	return ret;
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
static void task_stop(struct GlassesState *state, struct imu_ctx *ctx)
{
	sync_to_slave(state, 8, NULL, 0);
	if (ctx->mode == 2) {
		update_persist_task_status_to_wait_blow_head(state);
	} else {
		update_persist_task_status_to_idle(state);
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
	if (ctx->mode == 2) {
		/* only a new head-up opens the dashboard */
		ctx->mode = 1;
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

	clear_dashboard_flag();
	if (!is_persist_task_active(state, state->dashboard_mode)) {
		if (ctx->mode != 2) {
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
		if (ctx->mode != 2) {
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
		if (state->is_master == 1 && display_start_blocked()) {
			drop_start_requests(state, ctx);
		} else if (!is_in_box() &&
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
						if (state->dashboard_ts->exit_pending) {
							show = false;
						} else {
							show = (ctx->mode == 2 &&
								get_dashboard_state()
										->suspend_state !=
									5 &&
								!get_dashboard_startup_mode()) ||
							       state->double_tap_dashboard_on ||
							       state->dashboard_ts->dashboard_hold;
						}
					} else {
						show = state->double_tap_dashboard_on ||
						       state->dashboard_ts->dashboard_hold;
					}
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
						if (((ctx->mode == 1 &&
						      !get_dashboard_startup_mode()) ||
						     get_dashboard_startup_mode()) &&
						    (cur_message_show_state() == 1 ||
						     get_msg_show_state() == 1)) {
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

					if (state->message_mode && state->dashboard_mode == 4 &&
					    ((ctx->mode == 1 && !get_dashboard_startup_mode()) ||
					     get_dashboard_startup_mode())) {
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

static int process_for_wait_blow_head(struct GlassesState *state, struct imu_ctx *ctx)
{
	trigger_screen_state_change("WAIT_BLOW_HEAD", state, 0);
	while (1) {
		if (ctx->mode == 1 || get_dashboard_state()->double_tap_customize == 4) {
			state->dashboard_mode = 0;
			return SCREEN_CHANGED;
		}
		k_sleep(K_MSEC(50));
	}
}

static int process_for_message_show(struct GlassesState *state, struct imu_ctx *ctx,
				    const char **reason)
{
	uint16_t wait = 1000;
	int cnt;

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
	while (1) {
		if ((!state->message_mode
			     ? ctx->mode == 1 || !state->stay_time_left_s
			     : cur_message_show_state() == 2 || !state->stay_time_left_s) &&
		    state->display_mode == 10) {
			if (state->dashboard_mode == 6 ||
			    (state->dashboard_mode != 6 &&
			     ((!get_dashboard_startup_mode() && ctx->mode == 2) ||
			      (state->double_tap_customize == 4 &&
			       state->double_tap_dashboard_on == 1)))) {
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
		if ((state->message_mode && state->is_master == 1 &&
		     ((ctx->mode == 1 && !get_dashboard_startup_mode()) ||
		      get_dashboard_startup_mode())) &&
		    (cnt % 20 == 0 && state->stay_time_left_s < 30)) {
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
	int64_t shown = k_uptime_get();
	bool held = false;
	uint8_t d[2];
	bool do_close;
	bool auto_close;

	state->unknown_task_count = 0;
	clear_dashboard_flag();
	while (1) {
		if (IS_DFU(state)) {
			update_persist_task_status_to_idle(state);
			TASK_EXIT("dashboard:imu-trigger-off-imm");
		}
		if (state->dashboard_ts->dashboard_hold) {
			held = true;
		}
		if (!held) {
			do_close = (ctx->mode == 1 && !get_dashboard_startup_mode()) ||
				   (!get_dashboard_state()->double_tap_dashboard_on &&
				    get_dashboard_state()->double_tap_customize == 4);
		} else {
			do_close = !state->dashboard_ts->dashboard_hold;
		}
		/* the auto-close time (GlassesState.dashboard_auto_close, set by the phone) is
		 * over: the master closes it as on a head down; a dashboard the phone had
		 * opened is let go of on both lenses first, as a double tap does (ui/input.c) */
		auto_close = !do_close && state->is_master == 1 &&
			     (!held ||
			      state->dashboard_ts->dashboard_hold == DASHBOARD_HOLD_PHONE) &&
			     state->dashboard_auto_close != DASHBOARD_AUTO_CLOSE_NEVER &&
			     k_uptime_get() - shown >=
				     (int64_t)state->dashboard_auto_close * MSEC_PER_SEC;
		/* the upload of a watchface layout closes it the same way (a G2:
		 * RequestDisplayExit in handle_request_upgrade_pb_file 0x519b4a) */
		if (!do_close && state->is_master == 1 && display_start_blocked()) {
			auto_close = true;
		}
		if (auto_close && held) {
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
			if (auto_close) {
				/* the head is still up: only a new head-up opens it again */
				ctx->mode = 1;
			}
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

	/* the phone's request for the dashboard (comm/g2/svc_settings.c) ends with it (0: the
	 * dashboard goes on) */
	if (ret != 0 && state->dashboard_ts->dashboard_hold == DASHBOARD_HOLD_PHONE) {
		state->dashboard_ts->dashboard_hold = 0;
	}
	return ret;
}

static int process_for_not_disturb(struct GlassesState *state, const char **reason)
{
	state->bitmap_info->sync_pending = 0;
	while (1) {
		if (state->bitmap_info->enable &&
		    k_uptime_get() - state->bitmap_info->deadline > 1500) {
			state->bitmap_info->enable = 0;
		}
		if (IS_DFU(state)) {
			update_persist_task_status_to_idle(state);
			TASK_EXIT("not_disturb:dfu");
		}
		if (!state->bitmap_info->enable) {
			update_persist_task_status_to_idle(state);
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
 * The hub's page (ui/hub/hub.h), until it closes or silent mode, the case or a DFU hides it;
 * a new notification covers it, unless the app asked for running apps to be left alone
 * (avoidDisturbEnable). A hidden page that stays open comes back from idle.
 */
static int process_for_hub(struct GlassesState *state, const char **reason)
{
	int64_t kicked = 0;

	hub_screen_enter();
	while (1) {
		if (IS_DFU(state) || hub_owner() == HUB_OWNER_NONE || state->display_mode == 12 ||
		    is_in_box()) {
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
			task_stop(state, ctx);
			set_msg_show_state(6);
			TASK_EXIT("new-msg-timeout-goto-idle");
		}
		k_sleep(K_MSEC(50));
		cnt++;
		if (state->is_master == 1 && cnt % 20 == 0 && state->stay_time_left_s) {
			state->stay_time_left_s--;
		}
		if (!state->stay_time_left_s) {
			task_stop(state, ctx);
			set_msg_show_state(6);
			TASK_EXIT("new-msg-timeout-goto-idle");
		}
	}
}

/* Screen state machine of ble_msg_dispatch_thread: run the handler of the current
 * screen until a handler ends its task; a changed screen id dispatches again. */
int screen_task_dispatch(struct GlassesState *state, struct imu_ctx *ctx)
{
	int ret = 0;
	const char *reason = NULL;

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
		switch (state->dashboard_mode) {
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
		case 1:
			ret = process_for_wait_blow_head(state, ctx);
			break;
		default:
			k_sleep(K_MSEC(1000));
			break;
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
