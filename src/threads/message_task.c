/*
 * Message timeout / sync state and the screen state machine run by
 * ble_msg_dispatch_thread (screen_task_dispatch and the
 * process_for_* screen handlers).
 */
#include "../ble/ble_ancs.h"
#include "../ble/ble_cmd.h"
#include "../display/display_thread.h"
#include "../main.h"
#include "../notify/notify.h"
#include "../production_test/production_test.h"
#include "../sensors_audio/sensors_audio.h"
#include "../storage/storage.h"
#include "../ui/ui.h"
#include "g1_log.h"
#include "glasses_state.h"
#include "threads.h"
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

uint8_t msg_busy;
static uint8_t msg_timeout_flag;

void set_msg_timeout_flag(void) {
  k_uptime_get();
  if (count_unread_messages()) {
    msg_timeout_flag = 1;
  }
}

uint8_t take_msg_timeout_flag(void) {
  uint8_t ret = msg_timeout_flag;

  if (ret) {
    msg_timeout_flag = 0;
  }
  return ret;
}

int sync_message_signal_to_slave(uint8_t signal) {
  int64_t start = k_uptime_get();
  uint8_t data[2] = {0};
  int ret;

  data[0] = signal;
  ret = sync_to_slave(get_dashboard_state(), SYNC_CMD_MESSAGE_SIGNAL, data, 1);
  if (get_dashboard_state()->sync_ack != 2) {
    G1_PRINTK("%s failed !", __func__);
  } else {
    G1_PRINTK("%s successfully !", __func__);
  }
  if ((start + 3000) < k_uptime_get()) {
    G1_PRINTK("retry sync_to_slave failed !");
  }
  return ret;
}

static void check_showing_message(void) {
  while ((get_msg_show_state() == 5) && (cur_message_show_state() == 2)) {
    G1_PRINTK("[csh_debug_msg] check showing msg timeout \n");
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

int send_msg_key_to_master(void) {
  uint16_t retry = 1000;
  int ret;

  msg_busy = 1;
  do {
    const struct notif_msg *msg = get_message_by_index(10);
    if (!msg->app_identifier[0] || !msg->pos) {
      break;
    }
    k_sleep(K_MSEC(1));
  } while (--retry);

  if ((sync_to_master(get_dashboard_state(), SLAVE_CMD_MSG_KEY, NULL, 0) < 2000U) &&
      (get_dashboard_state()->sync_ack == 2)) {
    for (int i = 0; i < 10; i++) {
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
    G1_PRINTK("#########timeout,should retry !");
    ret = -1;
  }
  msg_busy = 0;
  return ret;
}

uint32_t get_msg_stay_time(enum display_mode type, uint32_t def) {
  switch (type) {
    case DISPLAY_MODE_ALWAYS_ON:
      return 31536000;
    case DISPLAY_MODE_NOT_DISTURB:
      return 1;
    default:
      return def;
  }
}

void handle_msg_touch_key(void) {
  k_uptime_get();
  G1_PRINTK("[csh_debug_msg] set touch key flag get_msg_show_state() %d\n", get_msg_show_state());
  if ((get_msg_show_state() == 2) || (get_msg_show_state() == 4)) {
    g_arrMsgContent_count();
    get_dashboard_state()->stay_time_left_s =
      get_msg_stay_time(get_dashboard_state()->display_mode, get_dashboard_state()->message_stay_time);
  }
  get_dashboard_state()->unread_msg_num = count_unread_messages();
  if (get_dashboard_state()->unread_msg_num) {
    clear_timeout_message(1);
    mark_cur_message_read();
    msg_timeout_flag = 1;
  } else {
    set_msg_show_state(0);
    if ((get_dashboard_state()->dashboard_mode != SCREEN_WAIT_BLOW_HEAD) &&
        (get_dashboard_state()->imu.mode == IMU_ATTITUDE_LOOK_UP)) {
      trigger_screen_state_change("IMU:wakeup:dashboard", get_dashboard_state(), 1);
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

static void msg_led_update(void) {
  if (cur_message_show_state() == 1) {
    set_msg_show_state(5);
  } else if (get_dashboard_state()->unread_msg_num) {
    set_msg_show_state(6);
  } else {
    set_msg_show_state(0);
  }
}

static void clear_dashboard_flag(void) {
  if (atomic_test_bit(&dashboard_flags, 1)) {
    atomic_clear_bit(&dashboard_flags, 1);
  }
}

/* leave the current screen: the caller goes back to the idle screen */
#define TASK_EXIT(why)                                                                                                 \
  do {                                                                                                                 \
    *reason = (why);                                                                                                   \
    return TASK_EXITED;                                                                                                \
  } while (0)

/* DFU in progress (local or reported by the box) */
#define IS_DFU(state) (((state)->work_mode == 1) || (get_dashboard_state()->work_mode == 8))

/* stop the task on both sides */
static void task_stop(struct GlassesState *state, const struct imu_ctx *ctx) {
  sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
  if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
    update_persist_task_status_to_wait_blow_head(state);
  } else {
    update_persist_task_status_to_idle(state);
  }
}

/*
 * Send the canvas distance / raster height gears to the slave.  A macro, not a
 * function: the log carries the __func__ of the screen handler that expands it.
 */
#define sync_canvas_to_slave(state)                                                                                    \
  do {                                                                                                                 \
    uint8_t data[3];                                                                                                   \
                                                                                                                       \
    G1_LOG_WRN("master sync canvas_distance_gear:%d,raster_height_gear:%d\n", (state)->panel.canvas_distance_gear,     \
               (state)->panel.raster_height_offset);                                                                   \
    data[0] = 0xb;                                                                                                     \
    data[1] = (state)->panel.canvas_distance_gear;                                                                     \
    data[2] = (state)->panel.raster_height_offset;                                                                     \
    sync_to_slave((state), SYNC_CMD_STATUS, data, 3);                                                                  \
    cal_panel_canvas_coord(&(state)->panel.y_offset, (int *)&(state)->panel.current_column);                           \
  } while (0)

static int process_for_IDLE(struct GlassesState *state, struct imu_ctx *ctx) {
  struct msg_status *persist = state->task_status;
  int cnt;
  bool show;

  clear_dashboard_flag();
  reset_dash_buf(1);
  if (!is_persist_task_active(state, state->dashboard_mode)) {
    if (ctx->mode != IMU_ATTITUDE_LOOK_UP) {
      trigger_screen_state_change("goto idle1", state, 0);
      if ((get_dashboard_state()->is_master == 2) && (k_sem_count_get(&get_dashboard_state()->sem_2) == 0U)) {
        k_sem_give(&get_dashboard_state()->sem_2);
      }
    }
    state->dashboard_mode = SCREEN_IDLE;
    state->task_status->task = (uint32_t)SCREEN_IDLE;
    state->task_status->status = TASK_STOP;
    msg_led_update();
    take_msg_timeout_flag();
    if (ctx->mode != IMU_ATTITUDE_LOOK_UP) {
      int i = 100;
      /* Wait (up to 1 s) for the suspend to finish, but not past a task the phone started meanwhile:
       * its command resumes the system, so suspend_state may be 1 for only a few ms and the full 1 s
       * would pass before the task is shown (the master lens alone suspends on head down). */
      while ((state->suspend_state != 1) && !is_persist_task_active(state, state->dashboard_mode)) {
        k_msleep(10);
        if (!--i) {
          break;
        }
      }
    }
    G1_LOG_WRN("Now, I will goto run IDLE ^v^ g->persist_task->screen_id %d, persist->status %d pkg->screen_id %d\n",
               state->task_status->task, persist->status, state->dashboard_mode);
  }
  cnt = 0;
  msg_busy = 0;
  while (1) {
    if (IS_DFU(state)) {
      break;
    }
    // cppcheck-suppress [variableScope] ; set and read across the nested blocks below
    bool next_msg = false;
    if (!is_in_box() && !((state->display_mode == DISPLAY_MODE_NOT_DISTURB) &&
                          ((persist->task != (uint32_t)SCREEN_BITMAP) || (state->dashboard_mode != SCREEN_BITMAP)))) {
      if (is_persist_task_active(state, state->dashboard_mode) == 1) {
        state->dashboard_mode = (enum screen_id)persist->task;
        if (state->dashboard_ts->exit_pending) {
          state->dashboard_ts->exit_pending = 0;
        }
        if (state->evenai_buf->state > 1) {
          state->evenai_buf->state = 0;
        }
        trigger_screen_state_change("BLE:wakeup:persist_task", state, 1);
        break;
      }
      if (get_pt_test_mode() != 1) {
        if (state->onboarding->in_progress || !is_ble_device_bound() ||
            get_dashboard_state()->bitmap_info->sync_pending) {
          cnt++;
          if (((unsigned int)cnt & 0x1fU) == 0U) {
            G1_LOG_ERR("There is an unfinished task,skip the local tasks:%d,%d,%d\n", state->onboarding->in_progress,
                       is_ble_device_bound(), get_dashboard_state()->bitmap_info->sync_pending);
          }
        } else {
          if (state->dashboard_ts->exit_pending) {
            cnt++;
            k_msleep(50);
            if (cnt >= 80) {
              state->dashboard_ts->exit_pending = 0;
            } else if ((cnt % 40) == 0) {
              G1_LOG_WRN("dashboard wait for starting other task\n");
            } else {
              /* nothing to do */
            }
            continue;
          }
          if (state->evenai_buf->state > 1) {
            cnt++;
            k_msleep(50);
            if (cnt >= 100) {
              state->evenai_buf->state = 0;
            } else if ((cnt % 40) == 0) {
              G1_LOG_WRN("evenai v2 wait for starting other task\n");
            } else {
              /* nothing to do */
            }
            continue;
          }
          if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
            if ((get_dashboard_state()->suspend_state != 5) && is_message_showing()) {
              set_particle_pending();
              if (state->is_master == 1) {
                sync_message_signal_to_slave(1);
                clear_timeout_message(0);
                set_msg_timeout_flag();
                mark_cur_message_read();
                update_temp_task_status(state, SCREEN_NOTIFICATION, TASK_RUNNING);
                trigger_screen_state_change("IMU:wakeup:uncomplete msg", state, 1);
              } else if (state->dashboard_mode != SCREEN_NOTIFICATION) {
                /* not the master: wait until the master switches the screen */
                cnt++;
                k_sleep(K_MSEC(50));
                continue;
              } else {
                /* nothing to do */
              }
              G1_LOG_ERR("goto message show task !\n");
              return SCREEN_CHANGED;
            }
            if (state->dashboard_ts->exit_pending) {
              show = false;
            } else {
              show = ((get_dashboard_state()->suspend_state != 5) && !get_dashboard_startup_mode()) ||
                     state->double_tap_dashboard_on || state->dashboard_ts->dashboard_hold;
            }
          } else {
            show = state->double_tap_dashboard_on || state->dashboard_ts->dashboard_hold;
          }
          if (show) {
            clear_dashboard_flag();
            if (state->is_master == 1) {
              sync_canvas_to_slave(state);
              if (is_persist_task_active(state, state->dashboard_mode) == 1) {
                continue;
              }
            }
            if ((get_dashboard_state()->is_master == 1) && (get_glasses_ble_status() == 1) &&
                !get_dashboard_state()->head_up_mic_disabled && (dmic_get_stop_state() == 1)) {
              request_dmic_stream_start();
            }
            get_dashboard_state()->dashboard_ts->dashboard_on = 1;
            update_temp_task_status(state, SCREEN_DASHBOARD, TASK_RUNNING);
            trigger_screen_state_change("IMU:wakeup:dashboard", state, 1);
            return SCREEN_CHANGED;
          }
          if (state->message_mode) {
            if ((((ctx->mode == IMU_ATTITUDE_BOW_HEAD) && !get_dashboard_startup_mode()) ||
                 get_dashboard_startup_mode()) &&
                ((cur_message_show_state() == 1) || (get_msg_show_state() == 1))) {
              set_particle_pending();
              if (state->is_master == 1) {
                sync_message_signal_to_slave(1);
                clear_timeout_message(0);
                set_msg_timeout_flag();
                mark_cur_message_read();
                update_temp_task_status(state, SCREEN_NOTIFICATION, TASK_RUNNING);
                trigger_screen_state_change("IMU:wakeup:uncomplete msg", state, 1);
                return SCREEN_CHANGED;
              }
              if (state->dashboard_mode == SCREEN_NOTIFICATION) {
                G1_PRINTK("goto message show task !");
                return SCREEN_CHANGED;
              }
              next_msg = true;
            }
            if (!next_msg && state->message_mode) {
              next_msg = true;
            }
          }
          if (!next_msg && (get_msg_show_state() == 1)) {
            if (state->is_master == 1) {
              sync_message_signal_to_slave(0);
              update_temp_task_status(state, SCREEN_NEW_MESSAGE, TASK_RUNNING);
              trigger_screen_state_change("BLE:wakeup:new-unread_msg", state, 1);
              G1_LOG_ERR("goto new message come on task master!\r\n\n");
              return SCREEN_CHANGED;
            }
            if (state->dashboard_mode == SCREEN_NEW_MESSAGE) {
              G1_LOG_ERR("goto new message come on task slave!\r\n\n");
              return SCREEN_CHANGED;
            }
          }
          if (state->message_mode && (state->dashboard_mode == SCREEN_NOTIFICATION) &&
              (((ctx->mode == IMU_ATTITUDE_BOW_HEAD) && !get_dashboard_startup_mode()) ||
               get_dashboard_startup_mode())) {
            trigger_screen_state_change("BLE:wakeup:next-unread_msg", state, 1);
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

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_wait_blow_head(struct GlassesState *state, struct imu_ctx *ctx) {
  trigger_screen_state_change("WAIT_BLOW_HEAD", state, 0);
  while (1) {
    if ((ctx->mode == IMU_ATTITUDE_BOW_HEAD) || (get_dashboard_state()->double_tap_customize == 4)) {
      state->dashboard_mode = SCREEN_IDLE;
      return SCREEN_CHANGED;
    }
    if ((state->task_status->status == TASK_RUNNING) && (state->task_status->task == (uint32_t)SCREEN_EVEN_AI)) {
      state->dashboard_mode = SCREEN_EVEN_AI;
      trigger_screen_state_change("BLE:wakeup:persist_task", state, 1);
      return 0;
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_countdown(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  while (1) {
    if (!state->countdown_ts->enabled || (state->display_mode != DISPLAY_MODE_NORMAL)) {
      task_stop(state, ctx);
      if (state->is_master == 1) {
        k_sleep(K_MSEC(500));
      }
      TASK_EXIT("countdown:trigger-off-imm");
    }
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("countdown:imu-trigger-off-imm");
    }
    struct countdown_ts_context *cd = state->countdown_ts;
    if (cd->seconds == 0U) {
      cd->enabled = 0;
      update_persist_task_status(state, (enum screen_id)state->task_status->task, TASK_STOP);
      TASK_EXIT("countdown:ts is over");
    }
    if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
      if (state->unread_msg_num) {
        update_temp_task_status(state, SCREEN_NOTIFICATION, TASK_RUNNING);
        set_msg_timeout_flag();
      } else {
        get_dashboard_state()->dashboard_ts->dashboard_on = 1;
        update_temp_task_status(state, SCREEN_DASHBOARD, TASK_RUNNING);
      }
      update_persist_task_status(state, (enum screen_id)state->task_status->task, TASK_PAUSE);
      return SCREEN_CHANGED;
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("dashboard:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_message_show(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  uint16_t wait = 1000;
  int cnt;

  while (get_dashboard_state()->unread_msg_num &&
         (get_msg_sync_state(get_dashboard_state()->unread_msg_num - 1) != 4)) {
    wait--;
    k_sleep(K_MSEC(1));
    if (!wait) {
      break;
    }
  }
  cnt = 0;
  state->unknown_task_count = 0;
  set_msg_show_state(4);
  state->stay_time_left_s = get_msg_stay_time(state->display_mode, get_dashboard_state()->message_stay_time);
  while (1) {
    if ((!state->message_mode ? ((ctx->mode == IMU_ATTITUDE_BOW_HEAD) || !state->stay_time_left_s)
                              : ((cur_message_show_state() == 2) || !state->stay_time_left_s)) &&
        (state->display_mode == DISPLAY_MODE_NORMAL)) {
      if ((state->dashboard_mode == SCREEN_DASHBOARD) ||
          (!get_dashboard_startup_mode() && (ctx->mode == IMU_ATTITUDE_LOOK_UP)) ||
          ((state->double_tap_customize == 4) && (state->double_tap_dashboard_on == 1))) {
        if (get_dashboard_state()->message_mode && (get_dashboard_state()->is_master == 1)) {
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
        update_temp_task_status(get_dashboard_state(), SCREEN_DASHBOARD, TASK_RUNNING);
        return SCREEN_CHANGED;
      }
      sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
      if (state->is_master == 1) {
        update_persist_task_status_to_idle(state);
      } else if (state->dashboard_mode == SCREEN_NOTIFICATION) {
        k_sleep(K_MSEC(50));
        continue;
      } else {
        /* nothing to do */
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
    if (IS_DFU(state) || (get_dashboard_state()->display_mode == DISPLAY_MODE_NOT_DISTURB)) {
      update_persist_task_status_to_idle(state);
      set_msg_show_state(5);
      TASK_EXIT("imu-trigger-off-imm");
    }
    if (state->dashboard_mode != SCREEN_NOTIFICATION) {
      if (state->dashboard_mode == SCREEN_IDLE) {
        TASK_EXIT("imu-trigger-off-imm");
      }
      return SCREEN_CHANGED;
    }
    cnt++;
    if (state->message_mode && (state->is_master == 1) &&
        (((ctx->mode == IMU_ATTITUDE_BOW_HEAD) && !get_dashboard_startup_mode()) || get_dashboard_startup_mode()) &&
        ((cnt % 20) == 0) && (state->stay_time_left_s < 30)) {
      state->stay_time_left_s--;
    }
    k_sleep(K_MSEC(50));
  }
}

static int dashboard_goto_persist_task(struct GlassesState *state) {
  if (!task_uses_mic((enum screen_id)state->task_status->task)) {
    dmic_stream_stop();
  }
  state->dashboard_mode = (enum screen_id)state->task_status->task;
  return SCREEN_CHANGED;
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_DASHBOARD_show(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  bool held = false;
  uint8_t d[2];
  bool do_close;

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
      do_close =
        ((ctx->mode == IMU_ATTITUDE_BOW_HEAD) && !get_dashboard_startup_mode()) ||
        (!get_dashboard_state()->double_tap_dashboard_on && (get_dashboard_state()->double_tap_customize == 4));
    } else {
      do_close = !state->dashboard_ts->dashboard_hold;
    }
    if (do_close) {
      clear_dashboard_flag();
      if ((is_persist_task_active(state, state->dashboard_mode) == 1) && !state->dashboard_ts->exit_pending) {
        return dashboard_goto_persist_task(state);
      }
      dmic_stream_stop();
      sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
      update_persist_task_status_to_idle(state);
      TASK_EXIT("dashboard:imu-trigger-off-imm");
    }
    if (!state->dashboard_ts->exit_pending) {
      if (is_persist_task_active(state, state->dashboard_mode) == 1) {
        if (!task_uses_mic((enum screen_id)state->task_status->task)) {
          dmic_stream_stop();
        }
        switch (state->sync_status.task) {
          case SCREEN_BITMAP:
          case SCREEN_SCHEDULE:
          case SCREEN_TELEPROMPTER:
          case SCREEN_NAVIGATION:
          case SCREEN_TRANSLATE:
          case SCREEN_QUICKNOTE:
          case SCREEN_ONBOARDING:
          case SCREEN_RASTER_HEIGHT:
          case SCREEN_EVEN_AI:
          case SCREEN_SET_IMU_PITCH:
          case SCREEN_PROMPT_INFO:
          case SCREEN_TRANSCRIBE_INFO:
          case SCREEN_EVEN_AI_V2_INFO:
            state->dashboard_mode = (enum screen_id)state->sync_status.task;
            return SCREEN_CHANGED;
          default:
            state->unknown_task_count++;
            break;
        }
      }
      if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
        TASK_EXIT("dashboard:imu-trigger-off-imm");
      }
    }
    if ((is_master() == 1) && (state->dashboard_ts->exit_pending == 1)) {
      state->dashboard_ts->exit_pending = 2;
    }
    if ((state->dashboard_ts->exit_pending == 2) && (is_persist_task_active(state, state->dashboard_mode) == 1)) {
      d[0] = 2;
      d[1] = 9;
      if (sync_to_slave(state, SYNC_CMD_SUBCMD, d, 2) < 3000) {
        G1_LOG_WRN("sync close dashboard!\n");
        display_close_screen(SCREEN_DASHBOARD);
        while (state->dashboard_ts->dashboard_on == 1) {
          k_sleep(K_MSEC(50));
        }
        state->dashboard_ts->exit_pending = 0;
        return dashboard_goto_persist_task(state);
      }
      G1_LOG_ERR("sync exit dashboard fail!\n");
    }
    if (state->dashboard_mode == SCREEN_NOTIFICATION) {
      dmic_stream_stop();
      if (state->is_master == 2) {
        k_msleep(150);
      }
      G1_PRINTK("goto message show task becasse screen id is E_ID_SCREEN_ANCS_NOTIFICATION!");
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
      update_temp_task_status(state, SCREEN_NOTIFICATION, TASK_RUNNING);
      trigger_screen_state_change("display msg by touch", state, 1);
      return SCREEN_CHANGED;
    }
    get_dashboard_state();
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_unread_msg(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  state->schedule_notif_pending = 0;
  get_dashboard_state()->unread_msg_num = count_unread_messages();
  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("imu-trigger-off-imm");
    }
    if ((ctx->mode == IMU_ATTITUDE_BOW_HEAD) && (state->display_mode == DISPLAY_MODE_NORMAL)) {
      sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
      update_persist_task_status_to_idle(state);
      if (state->is_master == 1) {
        k_sleep(K_MSEC(500));
      }
      TASK_EXIT("imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_teleprompter(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  const struct teleprompter_info *blk = state->teleprompter;

  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("teleprompter:imu-trigger-off-imm");
    }
    if (!blk->ready) {
      dmic_stream_stop();
      if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
        trigger_screen_state_change("IMU:wakeup:dashboard", state, 1);
        teleprompter_state_reset();
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
        if (state->is_master == 1) {
          k_sleep(K_MSEC(500));
        }
        k_sleep(K_MSEC(300));
      } else {
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
        teleprompter_state_reset();
        if (state->is_master == 1) {
          k_sleep(K_MSEC(500));
        }
      }
      TASK_EXIT("temeprompter:self exit");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("dashboard:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_navigation(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  const struct nav_info *blk = state->nav;

  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("navigation:imu-trigger-off-imm");
    }
    if (!blk->running) {
      if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
        trigger_screen_state_change("IMU:wakeup:dashboard", state, 1);
        if (state->is_master == 1) {
          k_sleep(K_MSEC(500));
        }
        k_sleep(K_MSEC(300));
      } else {
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
        if (state->is_master == 1) {
          k_sleep(K_MSEC(500));
        }
      }
      TASK_EXIT("navigation:self exit");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("dashboard:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_translate(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("translate:self exit");
    }
    if (!state->translate_src->data[0] && !state->translate_dst->data[0]) {
      if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
        if (state->is_master == 1) {
          k_sleep(K_MSEC(500));
        }
        k_sleep(K_MSEC(300));
      } else {
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
        if (state->is_master == 1) {
          k_sleep(K_MSEC(500));
        }
      }
      TASK_EXIT("translate:self exit");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("dashboard:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_quicknote(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("quicknote:imu-trigger-off-imm");
    }
    if (!state->quicknote_show_info->enable) {
      if (ctx->mode == IMU_ATTITUDE_LOOK_UP) {
        task_stop(state, ctx);
        trigger_screen_state_change("IMU:wakeup:dashboard", state, 1);
      } else {
        sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
        update_persist_task_status_to_idle(state);
      }
      if (state->is_master == 1) {
        k_sleep(K_MSEC(500));
      }
      TASK_EXIT("quicknote:self exit");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("dashboard:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

static int process_for_not_disturb(struct GlassesState *state, const char **reason) {
  state->bitmap_info->sync_pending = 0;
  while (1) {
    if (state->bitmap_info->enable && ((k_uptime_get() - state->bitmap_info->deadline) > 1500)) {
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
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("not_disturb:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

/* simple tasks: run until the task flag drops */
// cppcheck-suppress [misra-c2012-20.7] ; name is pasted into string literals
#define SIMPLE_TASK(name, flag, sleep_ms)                                                                              \
  while (1) {                                                                                                          \
    if (IS_DFU(state)) {                                                                                               \
      update_persist_task_status_to_idle(state);                                                                       \
      TASK_EXIT(name ":dfu");                                                                                          \
    }                                                                                                                  \
    if (!(flag)) {                                                                                                     \
      sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);                                                               \
      update_persist_task_status_to_idle(state);                                                                       \
      if (state->is_master == 1) {                                                                                     \
        k_msleep(sleep_ms);                                                                                            \
      }                                                                                                                \
      TASK_EXIT(name ":self exit");                                                                                    \
    }                                                                                                                  \
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {                                                              \
      TASK_EXIT(name ":imu-trigger-off-imm");                                                                          \
    }                                                                                                                  \
    k_msleep(50);                                                                                                      \
  }

static int process_for_onboarding(struct GlassesState *state, const char **reason) {
  SIMPLE_TASK("onboarding", state->onboarding->active, 100)
}

static int process_for_raster_height(struct GlassesState *state, const char **reason) {
  SIMPLE_TASK("raster_height", state->raster_height_cfg[0], 500)
}

static int process_for_set_imu_pitch(struct GlassesState *state, const char **reason) {
  SIMPLE_TASK("set_imu_pitch", state->horiz_pitch_cfg[0], 500)
}

static int process_for_transcribe(struct GlassesState *state, const char **reason) {
  SIMPLE_TASK("transcribe", state->transcribe_buf->running, 500)
}

static int process_for_prompt(struct GlassesState *state, const char **reason) {
  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("prompt:dfu");
    }
    if ((state->is_master == 1) && state->ts_info->enable && ((k_uptime_get() - state->ts_info->ts) > 4000)) {
      state->ts_info->enable = 0;
    }
    if (!state->ts_info->enable) {
      sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
      update_persist_task_status_to_idle(state);
      if (state->is_master == 1) {
        k_sleep(K_MSEC(500));
      }
      TASK_EXIT("prompt:self exit");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("prompt:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_evenai(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  int cnt = 0;

  while (1) {
    if (state->display_mode == DISPLAY_MODE_NOT_DISTURB) {
      task_stop(state, ctx);
      reset_dash_buf(1);
      TASK_EXIT("evenai:self exit");
    }
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      reset_dash_buf(1);
      TASK_EXIT("evenai:self exit");
    }
    if (!get_glasses_ble_status() && (get_dashboard_state()->dash_buf->type > 1) &&
        (get_dashboard_state()->dash_buf->type < 10)) {
      get_dashboard_state()->dash_buf->type = 10;
    }
    const struct dash_data_buf *ai = state->dash_buf;
    uint8_t st = state->dash_buf->type;
    if (!ai->data[0] || !get_dashboard_state()->dash_buf->type ||
        (((st == 8) || (st == 11)) && !state->stay_time_left_s)) {
      if (state->is_master == 1) {
        report_event_to_phone(BLE_EVT_DOUBLE_TAP);
      }
      sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0);
      update_persist_task_status_to_idle(state);
      reset_dash_buf(1);
      TASK_EXIT("evenai:self exit");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      reset_dash_buf(1);
      TASK_EXIT("evenai:imu-trigger-off-imm");
    }
    cnt++;
    if ((state->is_master == 1) && ((st == 7) || (st == 8) || (st == 11)) && ((cnt % 20) == 0)) {
      state->stay_time_left_s--;
    }
    k_sleep(K_MSEC(50));
  }
}

static int process_for_even_ai_v2_show(struct GlassesState *state, const char **reason) {
  if ((get_dashboard_state()->is_master == 2) && (k_sem_count_get(&get_dashboard_state()->sem_2) == 0U)) {
    k_sem_give(&get_dashboard_state()->sem_2);
  }
  state->evenai_buf->ts = k_uptime_get();
  state->dashboard_ts->exit_pending = 0;
  while (1) {
    if (IS_DFU(state)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("evenai_v2:dfu");
    }
    if ((state->is_master == 1) && (state->evenai_buf->state == 1) &&
        ((((k_uptime_get() - state->evenai_buf->ts) > 5000) &&
          (((state->evenai_buf->sub == EVENAI_ACTION_LONG_PRESS) && (state->evenai_buf->action_status == 1)) ||
           ((state->evenai_buf->sub == EVENAI_ACTION_COMMAND) && (state->evenai_buf->action_status == 0x13)))) ||
         (((k_uptime_get() - state->evenai_buf->ts) > 15000) && (state->evenai_buf->sub == EVENAI_ACTION_LISTEN)))) {
      state->evenai_buf->state = 0;
    }
    if ((is_master() == 1) && (state->evenai_buf->state == 2)) {
      state->evenai_buf->state = 3;
    }
    if ((state->evenai_buf->state == 0) || (state->evenai_buf->state == 3)) {
      if (sync_to_slave(state, SYNC_CMD_EXIT_TASK, NULL, 0) < 3000) {
        update_persist_task_status_to_idle(state);
        TASK_EXIT("evenai_v2:self exit");
      }
      G1_LOG_ERR("sync exit evenai_v2 fail!\n");
    }
    if (state->dashboard_mode == SCREEN_WAIT_BLOW_HEAD) {
      TASK_EXIT("evenai_v2:imu-trigger-off-imm");
    }
    k_sleep(K_MSEC(50));
  }
}

/* screen 5: a new notification came in; show it until it times out or the user acts */
// cppcheck-suppress [constParameterPointer] ; the screen handlers share one signature
static int process_for_new_message_come_on(struct GlassesState *state, struct imu_ctx *ctx, const char **reason) {
  int cnt;
  uint32_t msg_id;

  state->stay_time_left_s = get_msg_stay_time(state->display_mode, get_dashboard_state()->message_stay_time);
  set_msg_show_state(2);
  cnt = 0;
  msg_id = 0;
  if (get_dashboard_state()->unread_msg_num) {
    msg_id = get_message_by_index(get_dashboard_state()->unread_msg_num - 1)->recv_time;
  }
  while (1) {
    if (IS_DFU(state) || (get_dashboard_state()->display_mode == DISPLAY_MODE_NOT_DISTURB)) {
      update_persist_task_status_to_idle(state);
      TASK_EXIT("message:imu-trigger-off-imm");
    }
    if ((state->is_master == 1) && get_dashboard_state()->unread_msg_num) {
      uint32_t id = get_message_by_index(get_dashboard_state()->unread_msg_num - 1)->recv_time;
      if (msg_id != id) {
        state->stay_time_left_s = get_msg_stay_time(state->display_mode, get_dashboard_state()->message_stay_time);
        msg_id = id;
      }
    }
    if (state->dashboard_mode != SCREEN_NEW_MESSAGE) {
      G1_LOG_ERR("goto next screen, new screen %d !\r\n\n", state->dashboard_mode);
      return SCREEN_CHANGED;
    }
    if ((ctx->mode == IMU_ATTITUDE_LOOK_UP) || (state->display_mode == DISPLAY_MODE_ALWAYS_ON)) {
      set_particle_pending();
      if (state->schedule_notif_pending == 1) {
        state->dashboard_mode = SCREEN_SCHEDULE;
        set_msg_show_state(4);
        return SCREEN_CHANGED;
      }
      if ((state->dashboard_mode == SCREEN_NEW_MESSAGE) && (state->is_master == 1)) {
        sync_message_signal_to_slave(1);
        clear_timeout_message(0);
        set_msg_timeout_flag();
        mark_cur_message_read();
        update_temp_task_status(state, SCREEN_NOTIFICATION, TASK_RUNNING);
        trigger_screen_state_change("IMU:wakeup:new-notification", state, 1);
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
    if ((state->is_master == 1) && ((cnt % 20) == 0) && state->stay_time_left_s) {
      state->stay_time_left_s--;
    }
    if (!state->stay_time_left_s) {
      state->schedule_notif_pending = 0;
      task_stop(state, ctx);
      set_msg_show_state(6);
      TASK_EXIT("new-msg-timeout-goto-idle");
    }
  }
}

/* Screen state machine of ble_msg_dispatch_thread: run the handler of the current
 * screen until a handler ends its task; a changed screen id dispatches again. */
int screen_task_dispatch(struct GlassesState *state, struct imu_ctx *ctx) {
  int ret = 0;
  const char *reason = NULL;

  do {
    memset(state->ui.buf, 0, sizeof(state->ui.buf));
    clear_timeout_message(0);
    if (state->is_master == 1) {
      check_showing_message();
    }
    if (state->dashboard_mode != SCREEN_NOTIFICATION) {
      msg_busy = 0;
    }
    if (!state->screen_on && (is_task_running(state) == 1)) {
      trigger_screen_state_change("BLE:wakeup:running_task", state, 1);
    }
    switch (state->dashboard_mode) {
      case SCREEN_NEW_MESSAGE:
        ret = process_for_new_message_come_on(state, ctx, &reason);
        break;
      case SCREEN_NOTIFICATION:
        ret = process_for_message_show(state, ctx, &reason);
        break;
      case SCREEN_DASHBOARD:
        ret = process_for_DASHBOARD_show(state, ctx, &reason);
        break;
      case SCREEN_COUNTDOWN:
        ret = process_for_countdown(state, ctx, &reason);
        break;
      case SCREEN_TELEPROMPTER:
        ret = process_for_teleprompter(state, ctx, &reason);
        break;
      case SCREEN_QUICKNOTE:
        ret = process_for_quicknote(state, ctx, &reason);
        break;
      case SCREEN_NAVIGATION:
        ret = process_for_navigation(state, ctx, &reason);
        break;
      case SCREEN_TRANSLATE:
        ret = process_for_translate(state, ctx, &reason);
        break;
      case SCREEN_SCHEDULE:
        ret = process_for_unread_msg(state, ctx, &reason);
        break;
      case SCREEN_BITMAP:
        ret = process_for_not_disturb(state, &reason);
        break;
      case SCREEN_ONBOARDING:
        ret = process_for_onboarding(state, &reason);
        break;
      case SCREEN_RASTER_HEIGHT:
        ret = process_for_raster_height(state, &reason);
        break;
      case SCREEN_EVEN_AI:
        ret = process_for_evenai(state, ctx, &reason);
        break;
      case SCREEN_EVEN_AI_V2_INFO:
        ret = process_for_even_ai_v2_show(state, &reason);
        break;
      case SCREEN_SET_IMU_PITCH:
        ret = process_for_set_imu_pitch(state, &reason);
        break;
      case SCREEN_PROMPT_INFO:
        ret = process_for_prompt(state, &reason);
        break;
      case SCREEN_TRANSCRIBE_INFO:
        ret = process_for_transcribe(state, &reason);
        break;
      case SCREEN_IDLE:
        ret = process_for_IDLE(state, ctx);
        break;
      case SCREEN_WAIT_BLOW_HEAD:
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

void reset_dash_buf(int clear) {
  get_dashboard_state()->esb_up_seq = 0;
  get_dashboard_state()->esb_down_seq = 0;
  get_dashboard_state()->esb_up_id = 0;
  get_dashboard_state()->esb_down_id = 0;
  get_dashboard_state()->esb_up_recving = 0;
  get_dashboard_state()->esb_down_recving = 0;
  if (clear != 0) {
    get_dashboard_state()->dash_buf->data[0] = 0;
    get_dashboard_state()->dash_buf->type = 0;
  } else {
    get_dashboard_state()->dash_buf->data[0] = 13;
  }
  memset(&get_dashboard_state()->dash_buf->data[1], 0, DASH_DATA_LEN - 1);
}
