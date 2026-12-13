/*
 * IMU (LSM6DSO) fusion context: sensor setup, mode switching, the
 * head-angle threshold calculation and the fusion thread (head-up /
 * bow-head gesture detection, motion/still detection).
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <g1_log.h>

#include "../ahrs/ahrs.h"
#include "../ble/ble_cmd.h"
#include "../ble/ble_proto.h"
#include "../display/proxy_thread.h"
#include "../main.h"
#include "../notify/notify.h"
#include "../production_test/production_test.h"
#include "../storage/storage.h"
#include "../threads/threads.h"
#include "glasses_state.h"
#include "imu_fusion.h"

#define IMU_FUSION_STACK_SIZE 0x700
#define IMU_FUSION_PRIORITY   (-11)

static K_THREAD_STACK_DEFINE(imu_fusion_stack, IMU_FUSION_STACK_SIZE);
static struct k_thread imu_fusion_thread_data;

static void imu_fusion_thread(void* p1, void* p2, void* p3);
static int imu_fusion_init(struct imu_ctx* c);

/* motion / still detection state */
struct imu_motion {
  uint8_t warmed_up;
  uint8_t state;      /* 0 idle, 1 moving, 2 settled */
  uint32_t samples;
  int move_cnt;
  int still_cnt;
  int sign[3];
  float prev[3];
  float start[3];
  float accum[3];
};

static const float imu_motion_thr[3] = {0.2f, 0.15f, 0.15f};

static int imu_last_div = 300;
static int imu_angle_threshold = 150;
static uint8_t imu_last_wear = 3;

static struct imu_motion imu_motion;
uint32_t imu_pitch_x100;
uint32_t imu_yaw_x100;
uint32_t imu_roll_x100;
atomic_t dashboard_head_up_opened;
static int imu_last_ref;
static int imu_last_base;
static uint32_t imu_last_ms;
static int imu_last_pitch;
static int imu_trigger_count;
static int imu_level_pitch;
static uint8_t imu_last_level;

/* 6-byte "look up" notification for the app */
#define IMU_LOOKUP_MSG_CMD ((uint16_t)BLE_CMD_DASHBOARD_LOCK_SET + 0x0600U)

struct imu_lookup_msg {
  uint16_t cmd; /* enum ble_cmd in the low byte, the message's length in the high byte */
  uint16_t f2;
  uint8_t action;
  uint8_t status;
};

static void send_dashboard_lock_info(void) {
  if (atomic_test_bit(&dashboard_lock_requested, 1) && !atomic_test_bit(&dashboard_head_up_opened, 1) &&
      !atomic_test_bit(&dashboard_lock_reported, 1) && atomic_test_bit(&dashboard_lock_requested, 1)) {
    struct imu_lookup_msg msg = {.cmd = IMU_LOOKUP_MSG_CMD, .action = 1, .status = 1};

    send_response_data_to_msgqueue(&msg, sizeof(msg));
    send_response_data_to_ble();
    atomic_set_bit(&dashboard_lock_reported, 1);
  }
}

static int update_head_up_thresholds(struct imu_ctx* c) {
  if ((c->ref != imu_last_ref) || (c->level != imu_last_level) || (c->wear != imu_last_wear) ||
      (c->div != imu_last_div) || (c->base != imu_last_base)) {
    int offset;
    int scaled;
    int t;

    imu_last_ref = c->ref;
    imu_last_level = c->level;
    imu_last_wear = c->wear;
    imu_last_div = c->div;
    imu_last_base = c->base;

    if (c->wear == 0) {
      offset = -350;
    } else {
      offset = (c->wear != 2) ? 0 : 700;
    }

    /* angle threshold: level scaled by 1900 in mode 2, else by 4000 */
    if (c->mode == IMU_ATTITUDE_LOOK_UP) {
      scaled = c->level * 1900;
    } else {
      scaled = c->level * 4000;
    }
    imu_angle_threshold = scaled / c->div;
    is_master();

    t = (50 * c->level) + offset;
    if (c->base != 0) {
      c->thr_low = c->base - t;
      c->thr_high = c->base - 4500 - t;
    } else if (c->ref != 0) {
      c->thr_low = c->ref - t;
      c->thr_high = c->ref - 4500 - t;
    } else {
      /* no reference: as from a level pitch of -63 degrees, with a 30 degree window */
      c->thr_low = -6300 - t;
      c->thr_high = -9300 - t;
    }
  }

  return imu_angle_threshold;
}

static void imu_fusion_set(struct imu_ctx* c, uint32_t val) {
  c->sample_period_ms = val;
}

int update_imu_mode(struct imu_ctx* c, uint8_t mode) {
  int retry;
  int ret;

  if (is_master() != 1) {
    return 0;
  }

  if (c->inited) {
    G1_LOG_WRN("imu_fusion: algo is existed\n\n");
    return -1;
  }

  is_master();
  c->dev = DEVICE_DT_GET(DT_NODELABEL(lsm6dso));

  switch (mode) {
    case 1:
      c->odr.val1 = 12;
      c->odr.val2 = 0;
      break;
    case 2:
      c->odr.val1 = 26;
      c->odr.val2 = 0;
      break;
    case 0:
      c->odr.val1 = 0;
      c->odr.val2 = 0;
      break;
    default:
      break;
  }

  retry = 1;
  while (true) {
    ret = sensor_attr_set(c->dev, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_SAMPLING_FREQUENCY, &c->odr);
    if (ret >= 0) {
      break;
    }
    G1_LOG_WRN("c->imu_fusion: Cannot set sampling frequency for accelerometer ret %d "
               "retry_time %d.\n\n",
               ret, retry);
    if (++retry <= 20) {
      k_sleep(K_MSEC(5));
    } else {
      return -3;
    }
  }

  if (mode <= 2) {
    c->odr.val1 = 0;
    c->odr.val2 = 0;
  }

  retry = 1;
  while (true) {
    ret = sensor_attr_set(c->dev, SENSOR_CHAN_GYRO_XYZ, SENSOR_ATTR_SAMPLING_FREQUENCY, &c->odr);
    if (ret >= 0) {
      break;
    }
    G1_LOG_WRN("c->imu_fusion: Cannot set sampling frequency for gyro %d.\n\n", retry);
    if (++retry <= 20) {
      k_sleep(K_MSEC(5));
    } else {
      return -4;
    }
  }

  G1_LOG_WRN("imu sensor update to mode %d\n", mode);

  return 0;
}

static int imu_fusion_deinit(struct imu_ctx* c) {
  ARG_UNUSED(c);
  return 0;
}

static int imu_fusion_get(struct imu_ctx* c) {
  ARG_UNUSED(c);
  return 0;
}

int register_imu_funsion_context(struct imu_ctx* c) {
  c->init_cb = imu_fusion_init;
  c->deinit_cb = imu_fusion_deinit;
  c->get_cb = imu_fusion_get;
  c->set_cb = imu_fusion_set;
  G1_LOG_WRN("exit\n\n");

  return 0;
}

static int imu_fusion_init(struct imu_ctx* c) {
  int ret;

  if (c->inited) {
    G1_LOG_WRN("imu_fusion: algo is existed\n\n");
    return -1;
  }

  is_master();
  c->dev = DEVICE_DT_GET(DT_NODELABEL(lsm6dso));
  G1_LOG_WRN("imu_fusion: sensor device is ready:\n\n");

  c->odr.val1 = (is_master() != 1) ? 0 : 52;
  c->odr.val2 = 0;
  ret = sensor_attr_set(c->dev, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_SAMPLING_FREQUENCY, &c->odr);
  if (ret < 0) {
    G1_LOG_WRN("c->imu_fusion: Cannot set sampling frequency for accelerometer ret %d.\n\n", ret);
    return -3;
  }

  is_master();
  c->odr.val1 = 0;
  c->odr.val2 = 0;
  ret = sensor_attr_set(c->dev, SENSOR_CHAN_GYRO_XYZ, SENSOR_ATTR_SAMPLING_FREQUENCY, &c->odr);
  if (ret < 0) {
    G1_LOG_WRN("c->imu_fusion: Cannot set sampling frequency for gyro.\n\n");
    return -4;
  }

  c->sample_period_ms = 0;
  G1_LOG_WRN("sensor_fusion_init:\n\n");
  Mahony_init(&c->fusion);
  c->inited = 0;
  c->thread_running = 1;
  update_head_up_thresholds(c);

  k_thread_create(&imu_fusion_thread_data, imu_fusion_stack, IMU_FUSION_STACK_SIZE, imu_fusion_thread, c, NULL, NULL,
                  IMU_FUSION_PRIORITY, 0, K_NO_WAIT);

  return 0;
}

/* Head-up ("look up") / bow-head gesture detection. */
static void imu_head_gesture(struct imu_ctx* c, int pitch, int yaw, int roll, const float* angles) {
  struct GlassesState* gs = CONTAINER_OF(c, struct GlassesState, imu);
  struct esb_sync_pkt* sync = &gs->sync;
  int retry;

  if ((sync->screen_id == SCREEN_IDLE) && (abs(pitch - imu_last_pitch) < 50)) {
    imu_last_pitch = pitch;
    imu_trigger_count = 0;
    send_dashboard_lock_info();
    goto level_check;
  }

  imu_last_pitch = pitch;
  if (sync->screen_id == SCREEN_GYRO) {
    gs->tx_cmd = 12;
    gs->tx_arg = 0;
    memcpy(&gs->ui.ypr, angles, sizeof(gs->ui.ypr));
  }

  imu_pitch_x100 = pitch;
  imu_yaw_x100 = yaw;
  imu_roll_x100 = roll;

  if (c->mode != IMU_ATTITUDE_LOOK_UP) {
    if ((pitch <= c->thr_low) && (pitch >= c->thr_high)) {
      /* head is up: look up */
      k_uptime_ticks();
      if ((get_dashboard_state()->suspend_state != 0) && (get_dashboard_state()->suspend_state != 1)) {
        goto level_check;
      }
      imu_trigger_count++;
      if (BLE_DEBUG != 0) {
        ble_printk("trigger_count %d", imu_trigger_count);
      } else {
        printk("trigger_count %d", imu_trigger_count);
      }
      if (imu_trigger_count > 1) {
        imu_trigger_count = -3;
        if ((sync->screen_id != SCREEN_IDLE) || (pitch < imu_level_pitch)) {
          screen_switch_busy = 1;
          if (BLE_DEBUG != 0) {
            ble_printk(
              "look up################################################,screen_id is %d, pitch_y is %d, pitch_threshold_bow_head is %d, pitch_threshold_level is %d\n",
              sync->screen_id, pitch, c->thr_low, c->level);
          } else {
            printk(
              "look up################################################,screen_id is %d, pitch_y is %d, pitch_threshold_bow_head is %d, pitch_threshold_level is %d\n",
              sync->screen_id, pitch, c->thr_low, c->level);
          }
          retry = 101;
          while (!get_dashboard_state()->message_mode && push_msg_syncing && --retry) {
            k_sleep(K_MSEC(10));
          }
          report_event_to_phone(BLE_EVT_HEAD_UP);
          if ((sync->screen_id == SCREEN_TELEPROMPTER) || (sync->screen_id == SCREEN_QUICKNOTE) ||
              (sync->screen_id == SCREEN_NAVIGATION) || (sync->screen_id == SCREEN_TRANSLATE) ||
              (sync->screen_id == SCREEN_NEW_MESSAGE) || (sync->screen_id == SCREEN_NOTIFICATION) ||
              (sync->screen_id == SCREEN_BITMAP) || (sync->screen_id == SCREEN_ONBOARDING) ||
              (sync->screen_id == SCREEN_RASTER_HEIGHT) || (sync->screen_id == SCREEN_EVEN_AI) ||
              (sync->screen_id == SCREEN_EVEN_AI_V2_INFO) || (sync->screen_id == SCREEN_SET_IMU_PITCH) ||
              (sync->screen_id == SCREEN_PROMPT_INFO) || (sync->screen_id == SCREEN_TRANSCRIBE_INFO)) {
            c->mode = IMU_ATTITUDE_LOOK_UP;
            screen_switch_busy = 0;
            return;
          }
          if (!get_dashboard_startup_mode()) {
            if (atomic_test_bit(&dashboard_lock_requested, 1)) {
              if (!atomic_test_bit(&dashboard_head_up_opened, 1) && !atomic_test_bit(&dashboard_lock_reported, 1) &&
                  atomic_test_bit(&dashboard_lock_requested, 1)) {
                struct imu_lookup_msg msg = {
                  .cmd = IMU_LOOKUP_MSG_CMD,
                  .action = 1,
                  .status = 1,
                };

                send_response_data_to_msgqueue(&msg, sizeof(msg));
                send_response_data_to_ble();
                atomic_set_bit(&dashboard_lock_reported, 1);
              }
            } else {
              c->mode = IMU_ATTITUDE_LOOK_UP;
              if (!atomic_test_bit(&dashboard_head_up_opened, 1)) {
                atomic_set_bit(&dashboard_head_up_opened, 1);
              }
            }
          } else {
            c->mode = IMU_ATTITUDE_LOOK_UP;
          }
          screen_switch_busy = 0;
        }
      }
      goto level_check;
    }
  } else if ((pitch > (c->thr_low + 100)) || (pitch < c->thr_high)) {
    /* head went down: bow head */
    if (++imu_trigger_count < 2) {
      goto level_check;
    }
    imu_trigger_count = -3;
    screen_switch_busy = 1;
    if (BLE_DEBUG != 0) {
      ble_printk("bow head################################################\n");
    } else {
      printk("bow head################################################\n");
    }
    report_event_to_phone(BLE_EVT_HEAD_DOWN);
    c->mode = IMU_ATTITUDE_BOW_HEAD;
    if ((sync->screen_id == SCREEN_TELEPROMPTER) || (sync->screen_id == SCREEN_QUICKNOTE) ||
        (sync->screen_id == SCREEN_NAVIGATION) || (sync->screen_id == SCREEN_TRANSLATE) ||
        (sync->screen_id == SCREEN_BITMAP) || (sync->screen_id == SCREEN_ONBOARDING) ||
        (sync->screen_id == SCREEN_RASTER_HEIGHT) || (sync->screen_id == SCREEN_EVEN_AI) ||
        (sync->screen_id == SCREEN_EVEN_AI_V2_INFO) || (sync->screen_id == SCREEN_SET_IMU_PITCH) ||
        (sync->screen_id == SCREEN_PROMPT_INFO) || (sync->screen_id == SCREEN_TRANSCRIBE_INFO) ||
        (sync->screen_id == SCREEN_NOTIFICATION) || is_persist_task_active(gs, sync->screen_id)) {
      screen_switch_busy = 0;
      return;
    }
    gs->esb_arg2 = gs->panel.panel_brightness_level;
    if (sync->screen_id == SCREEN_WAIT_BLOW_HEAD) {
      sync_to_slave(gs, SYNC_CMD_EXIT_TASK, NULL, 0);
    } else if ((!gs->message_mode || cur_message_show_state() != 1) && !get_dashboard_startup_mode() &&
               !gs->dashboard_ts->dashboard_hold) {
      sync_to_slave(gs, SYNC_CMD_SUSPEND, NULL, 0);
    } else {
      /* nothing to do */
    }
    if (!gs->message_mode && !get_dashboard_startup_mode() && !gs->dashboard_ts->dashboard_hold) {
      exit_temp_task(gs, 0);
    }
    screen_switch_busy = 0;
    goto level_check;
  } else {
    /* nothing to do */
  }

  if (imu_trigger_count < 0) {
    imu_trigger_count++;
  } else {
    imu_trigger_count = 0;
  }
  return;

level_check:
  if ((c->mode == IMU_ATTITUDE_BOW_HEAD) && (imu_trigger_count <= 0)) {
    k_uptime_ticks();
    imu_level_pitch = pitch;
  }
}

/* Motion / still detection on the yaw/pitch/roll angles. */
static void imu_motion_detect(const float* angles) {
  float diff[3] = {0};
  float out[3];
  int moved;
  int i;

  for (i = 0; i < 3; i++) {
    diff[i] = angles[i] - imu_motion.prev[i];
  }
  memset(out, 0, sizeof(out));

  switch (imu_motion.state) {
    case 0:
      moved = 0;
      for (i = 0; i < 3; i++) {
        if (fabsf(diff[i]) > imu_motion_thr[i]) {
          int s = (diff[i] > 0.0f) ? 1 : -1;

          if (imu_motion.sign[i] == s) {
            moved++;
          }
          imu_motion.sign[i] = s;
        }
      }
      if (moved != 0) {
        if (imu_motion.move_cnt == 0) {
          memcpy(imu_motion.start, angles, 3U * sizeof(float));
          imu_motion.move_cnt = 1;
        } else if (++imu_motion.move_cnt > 4) {
          imu_motion.state = 1;
        } else {
          /* nothing to do */
        }
      }
      break;
    case 1: {
      float delta[3];

      for (i = 0; i < 3; i++) {
        delta[i] = angles[i] - imu_motion.start[i];
        if (fabsf(delta[i]) > 180.0f) {
          if (delta[i] > 0.0f) {
            delta[i] -= 360.0f;
          } else {
            delta[i] += 360.0f;
          }
        }
        out[i] = imu_motion.accum[i] + delta[i];
      }
      if ((fabsf(diff[0]) > 0.1f) || (fabsf(diff[1]) > 0.1f) || (fabsf(diff[2]) > 0.1f)) {
        imu_motion.still_cnt = 0;
      } else if (++imu_motion.still_cnt > 4) {
        imu_motion.state = 2;
        memcpy(imu_motion.accum, out, sizeof(out));
      } else {
        /* nothing to do */
      }
      break;
    }
    case 2:
      imu_motion.move_cnt = 0;
      imu_motion.still_cnt = 0;
      memset(imu_motion.sign, 0, sizeof(imu_motion.sign));
      imu_motion.state = 0;
      break;
    default:
      break;
  }

  memcpy(imu_motion.prev, angles, 3U * sizeof(float));
}

static void imu_fusion_thread(void* p1, void* p2, void* p3) {
  struct imu_ctx* c = p1;
  struct GlassesState* gs;
  float angles[3] = {0};
  struct sensor_value acc[3];
  struct sensor_value gyro[3];
  float ax;
  float ay;
  float az;
  float gx;
  float gy;
  float gz;
  float dt;
  uint32_t now;
  int yaw;
  int pitch;
  int roll;

  ARG_UNUSED(p2);
  ARG_UNUSED(p3);
  memset(acc, 0, sizeof(acc));
  memset(gyro, 0, sizeof(gyro));

  if (c->inited) {
    G1_LOG_WRN("error\n\n");
    return;
  }

  G1_LOG_WRN("start imu looper\n\n");
  c->mode = IMU_ATTITUDE_BOW_HEAD;
  gs = CONTAINER_OF(c, struct GlassesState, imu);
  now = 0;

  while (c->thread_running) {
    while ((gs->work_mode == WORK_MODE_DFU) || (gs->work_mode == WORK_MODE_NETCORE_OFF)) {
      k_sleep(K_MSEC(5000));
    }

    if (get_pt_test_mode() == 0) {
      if (gs->display_mode == DISPLAY_MODE_ALWAYS_ON) {
        c->mode = IMU_ATTITUDE_LOOK_UP;
        k_sleep(K_MSEC(1000));
        continue;
      }
      if (gs->display_mode == DISPLAY_MODE_NOT_DISTURB) {
        c->mode = IMU_ATTITUDE_BOW_HEAD;
        if (gs->sync.screen_id != SCREEN_BITMAP) {
          sync_to_slave(gs, SYNC_CMD_SUSPEND, NULL, 0);
          if (get_work_mode() == WORK_MODE_NORMAL_RUN) {
            change_work_mode(WORK_MODE_NORMAL_STANDBY);
          }
          exit_running_task(gs, 1);
        }
        k_sleep(K_MSEC(1000));
        continue;
      }
      if (!(gs->module_mask & (uint16_t)WORK_MODULE_IMU)) {
        c->mode = IMU_ATTITUDE_BOW_HEAD;
        k_sleep(K_MSEC(100));
        continue;
      }
      now = k_uptime_get();
      if ((now - imu_last_ms) > 1000U) {
        Mahony_init(&c->fusion);
      }
    }

    if (sensor_sample_fetch(c->dev) < 0) {
      k_sleep(K_MSEC(20));
      continue;
    }
    sensor_channel_get(c->dev, SENSOR_CHAN_ACCEL_XYZ, acc);
    sensor_channel_get(c->dev, SENSOR_CHAN_GYRO_XYZ, gyro);

    ax = (float)(sensor_value_to_double(&acc[0]) * 10.0);
    ay = (float)(sensor_value_to_double(&acc[1]) * 10.0);
    az = (float)(sensor_value_to_double(&acc[2]) * 10.0);
    gx = (float)sensor_value_to_double(&gyro[0]);
    gy = (float)sensor_value_to_double(&gyro[1]);
    gz = (float)sensor_value_to_double(&gyro[2]);

    gs->accel[0] = (int)ax;
    gs->accel[1] = (int)ay;
    gs->accel[2] = (int)az;

    gx = (float)(gx - 0.0585);
    gy = (float)(gy + 0.0325);
    gz = (float)(gz - 0.01);

    dt = Mahony_deltatUpdate(&c->fusion);
    Mahony_updateIMU(gx, gy, gz, ax, ay, az, dt, &c->fusion);
    angles[0] = Mahony_getYaw(&c->fusion);
    angles[1] = Mahony_getPitch(&c->fusion);
    angles[2] = Mahony_getRoll(&c->fusion);

    pitch = (int)(angles[1] * 100.0f);
    yaw = (int)(angles[0] * 100.0f);
    roll = (int)(angles[2] * 100.0f);
    imu_pitch_x100 = pitch;
    imu_yaw_x100 = yaw;
    imu_roll_x100 = roll;

    if ((get_pt_test_mode() == 1) && (gs->display_mode == DISPLAY_MODE_ALWAYS_ON)) {
      c->mode = IMU_ATTITUDE_LOOK_UP;
      k_sleep(K_MSEC(10));
      continue;
    }

    imu_last_ms = now;
    imu_motion.samples++;
    if (!imu_motion.warmed_up) {
      if (imu_motion.samples <= 200U) {
        k_sleep(K_MSEC(10));
        continue;
      }
      imu_motion.warmed_up = 1;
      memcpy(imu_motion.prev, angles, sizeof(angles));
    }

    update_head_up_thresholds(c);
    imu_head_gesture(c, pitch, yaw, roll, angles);

    imu_motion_detect(angles);

    if (c->mode == IMU_ATTITUDE_LOOK_UP) {
      k_sleep(K_MSEC(38));
    } else {
      k_sleep(K_MSEC(80));
    }
  }
}
