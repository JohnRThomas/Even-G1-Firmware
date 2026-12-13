/*
 * Proxy thread: queues BLE responses, streams QuickNote audio files to the
 * app and forwards settings / events to the slave arm.
 */
#include <stdint.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "../ble/ble_cmd.h"
#include "../sensors_audio/sensors_audio.h"
#include "../storage/storage.h"
#include "../threads/threads.h"
#include "../utils/common_utils.h"
#include "display_thread.h"
#include "g1_log.h"
#include "glasses_state.h"
#include "proxy_thread.h"

#define FLASH_DEV DEVICE_DT_GET(DT_NODELABEL(mx25r64))

#define VOICE_MANAGER_ADDR  0x400000
#define VOICE_MANAGER_MAGIC 0x5aa5aa5aU
#define VOICE_BLOCK_NUM     4
#define AUDIO_CHUNK_SIZE    0xbe
#define AUDIO_PKT_HDR_SIZE  10
#define AUDIO_RETRY_COUNT   3
#define SYNC_RETRY_COUNT    3
#define SYNC_TIMEOUT        5000

#define PROXY_STACK_SIZE 0x800
#define PROXY_PRIORITY   (-12)

K_MSGQ_DEFINE(proxy_msgq, sizeof(struct proxy_msg), 16, 4);

static K_THREAD_STACK_DEFINE(proxy_stack, PROXY_STACK_SIZE);
static struct k_thread proxy_thread;

static k_tid_t proxy_tid;
static int audio_file_start;
static int audio_file_end;
static int audio_pkt_total;
static int audio_file_size;
static int audio_pkt_index;
static int audio_file_sent;
static uint8_t response_buf[PROXY_MSG_DATA_MAX];
static uint8_t response_pending;
static uint8_t audio_file_buf[0xe6];
static uint8_t audio_block_idx;
static uint8_t audio_response_packet_buf[0xe6];
static uint8_t audio_pkt_seq;
static uint8_t audio_sending;
static uint16_t response_len;

#define VOICE_MGR ((struct proxy_voice_manager*)audio_file_buf)

int start_proxy_thread_handler(void* gs) {
  proxy_tid = k_thread_create(&proxy_thread, proxy_stack, PROXY_STACK_SIZE, proxy_thread_handler, gs, NULL, NULL,
                              PROXY_PRIORITY, 0, K_NO_WAIT);
  return proxy_tid == NULL ? -1 : 0;
}

void proxy_thread_handler(void* p1, void* p2, void* p3) {
  ARG_UNUSED(p2);
  ARG_UNUSED(p3);

  struct GlassesState* gs = p1;
  struct proxy_msg msg;
  int ret;
  int retry;
  int n;
  uint8_t buf[2];

  memset(&msg, 0, sizeof(msg));
  while (1) {
    if ((gs->work_mode == WORK_MODE_DFU) || (gs->work_mode == WORK_MODE_NETCORE_OFF)) {
      k_sleep(K_MSEC(5000));
      continue;
    }
    if (!(gs->module_mask & (uint16_t)WORK_MODULE_BLE)) {
      k_sleep(K_MSEC(1000));
      continue;
    }
    memset(&msg, 0, sizeof(msg));
    ret = k_msgq_get(&proxy_msgq, &msg, K_FOREVER);
    if (ret != 0) {
      continue;
    }

    switch (msg.type) {
      case PROXY_MSG_RESPONSE_LOAD:
        memset(response_buf, 0, sizeof(response_buf));
        n = MIN(msg.len, PROXY_MSG_DATA_MAX);
        memcpy(response_buf, msg.data, n);
        response_len = n;
        response_pending = 1;
        break;

      case PROXY_MSG_RESPONSE_SEND:
        if (response_pending) {
          int64_t now_ms = 0;

          ret = gs->ble_context.write(response_buf, response_len);
          if (ret < 0) {
            G1_LOG_WRN("Failed to send data over BLE connection: ret = %d \n", ret);
          }
          get_wall_clock_ms(&now_ms);
          response_pending = 0;
          response_len = 0;
        }
        break;

      case PROXY_MSG_AUDIO_FILE:
        if (msg.data[0] == 0) {
          audio_block_idx = msg.data[1] - 1;
          if (!device_is_ready(FLASH_DEV)) {
            G1_LOG_ERR(" [%s] device not ready.\n\n", FLASH_DEV->name);
            break;
          }
          memset(audio_file_buf, 0, sizeof(audio_file_buf));
          if (get_dashboard_state()->flash_read(get_dashboard_state(), VOICE_MANAGER_ADDR, audio_file_buf,
                                                sizeof(audio_file_buf)) != 0) {
            G1_LOG_ERR(" form address [%d] read data failed.\n\n", VOICE_MANAGER_ADDR);
            break;
          }
          if ((VOICE_MGR->magic == VOICE_MANAGER_MAGIC) &&
              (VOICE_MGR->blocks[audio_block_idx].state == (uint32_t)VOICE_BLOCK_USED)) {
            audio_file_start = VOICE_MGR->blocks[audio_block_idx].start_addr;
            audio_file_end = VOICE_MGR->blocks[audio_block_idx].end_addr;
          }
          memset(audio_file_buf, 0, sizeof(audio_file_buf));
          if (get_dashboard_state()->flash_read(get_dashboard_state(), audio_file_start, audio_file_buf,
                                                AUDIO_CHUNK_SIZE) != 0) {
            G1_LOG_ERR(" form address [%d] read data failed.\n\n", VOICE_MANAGER_ADDR);
            break;
          }
          audio_pkt_total = (audio_file_end - audio_file_start) / AUDIO_CHUNK_SIZE;
          if (((audio_file_end - audio_file_start) % AUDIO_CHUNK_SIZE) != 0) {
            audio_pkt_total++;
          }
          audio_file_size = audio_file_end - audio_file_start;
          audio_pkt_seq = 0;
          audio_pkt_index = 0;
          audio_file_sent = 0;
          memset(audio_response_packet_buf, 0, sizeof(audio_response_packet_buf));
          audio_response_packet_buf[0] = BLE_CMD_QUICK_NOTE_CONTROL;
          audio_response_packet_buf[2] = 0;
          audio_response_packet_buf[3] = audio_pkt_seq;
          audio_pkt_seq++;
          audio_response_packet_buf[4] = QUICK_NOTE_SUB_AUDIO_FILE;
          audio_response_packet_buf[5] = audio_pkt_total;
          audio_response_packet_buf[6] = (uint32_t)audio_pkt_total >> 8U;
          audio_pkt_index++;
          audio_response_packet_buf[7] = audio_pkt_index;
          audio_response_packet_buf[8] = (uint32_t)audio_pkt_index >> 8U;
          audio_response_packet_buf[9] = audio_block_idx + 1;
          n = MIN(audio_file_size - audio_file_sent, AUDIO_CHUNK_SIZE);
          memcpy(&audio_response_packet_buf[AUDIO_PKT_HDR_SIZE], audio_file_buf, n);
          audio_response_packet_buf[1] = n + AUDIO_PKT_HDR_SIZE;
          retry = AUDIO_RETRY_COUNT;
          for (;;) {
            ret = gs->ble_context.write(audio_response_packet_buf, audio_response_packet_buf[1]);
            if (ret < 0) {
              G1_LOG_WRN("Failed to send data over BLE connection: ret = %d \n", ret);
              if (--retry != 0) {
                G1_LOG_WRN("retry send audio data first packet\n");
              } else {
                G1_LOG_WRN("send audio stream more than retry count,break audio send process....\n");
                break;
              }
            } else {
              audio_sending = 1;
              audio_file_sent += n;
              setAudioBlockInUse(audio_block_idx + 1);
              sendAudioStreamFileToApp(1, 0);
              break;
            }
          }
        } else if (msg.data[0] == 1) {
          if (!audio_sending) {
            clearAudioBlockInUse();
            break;
          }
          if (audio_file_sent >= audio_file_size) {
            audio_sending = 0;
            audio_pkt_total = 0;
            audio_file_size = 0;
            audio_file_sent = 0;
            audio_pkt_seq = 0;
            audio_pkt_index = 0;
            audio_file_end = 0;
            audio_file_start = 0;
            clearAudioBlockInUse();
            G1_LOG_ERR("app request over size data ,break,last packet timestamp = %d\n",
                       get_dashboard_state()->dashboard_ts->ts);
          } else {
            memset(audio_response_packet_buf, 0, sizeof(audio_response_packet_buf));
            n = MIN(audio_file_size - audio_file_sent, AUDIO_CHUNK_SIZE);
            audio_response_packet_buf[0] = BLE_CMD_QUICK_NOTE_CONTROL;
            audio_response_packet_buf[1] = n + AUDIO_PKT_HDR_SIZE;
            audio_response_packet_buf[2] = 0;
            audio_response_packet_buf[3] = audio_pkt_seq;
            audio_pkt_seq++;
            audio_response_packet_buf[4] = QUICK_NOTE_SUB_AUDIO_FILE;
            audio_response_packet_buf[5] = audio_pkt_total;
            audio_response_packet_buf[6] = (uint32_t)audio_pkt_total >> 8U;
            audio_pkt_index++;
            audio_response_packet_buf[7] = audio_pkt_index;
            audio_response_packet_buf[8] = (uint32_t)audio_pkt_index >> 8U;
            audio_response_packet_buf[9] = audio_block_idx + 1;
            memset(audio_file_buf, 0, sizeof(audio_file_buf));
            if (get_dashboard_state()->flash_read(get_dashboard_state(), audio_file_start + audio_file_sent,
                                                  audio_file_buf, n) != 0) {
              G1_LOG_ERR(" form address [%d] read data failed.\n\n", VOICE_MANAGER_ADDR);
              audio_sending = 0;
              clearAudioBlockInUse();
              break;
            }
            memcpy(&audio_response_packet_buf[AUDIO_PKT_HDR_SIZE], audio_file_buf, n);
            retry = AUDIO_RETRY_COUNT;
            for (;;) {
              ret = gs->ble_context.write(audio_response_packet_buf, audio_response_packet_buf[1]);
              if (ret < 0) {
                G1_LOG_WRN("Failed to send data over BLE connection: ret = %d \n", ret);
                if (--retry != 0) {
                  G1_LOG_WRN("retry send audio data\n");
                } else {
                  G1_LOG_WRN("send audio stream more than retry count,break audio send process....\n");
                  audio_sending = 0;
                  clearAudioBlockInUse();
                  break;
                }
              } else {
                audio_file_sent += n;
                sendAudioStreamFileToApp(1, 0);
                break;
              }
            }
          }
        } else {
          /* nothing to do */
        }
        break;

      case PROXY_MSG_AUDIO_INFO: {
        uint8_t* p;
        int cnt = 0;

        if (!device_is_ready(FLASH_DEV)) {
          G1_LOG_ERR(" [%s] device not ready.\n\n", FLASH_DEV->name);
          break;
        }
        memset(audio_file_buf, 0, sizeof(audio_file_buf));
        if (get_dashboard_state()->flash_read(get_dashboard_state(), VOICE_MANAGER_ADDR, audio_file_buf,
                                              sizeof(audio_file_buf)) != 0) {
          G1_LOG_ERR(" form address [%d] read data failed.\n\n", VOICE_MANAGER_ADDR);
          break;
        }
        memset(audio_response_packet_buf, 0, sizeof(audio_response_packet_buf));
        if (msg.data[0] == 0) {
          audio_response_packet_buf[0] = BLE_CMD_QUICK_NOTE_CONTROL;
        } else {
          audio_response_packet_buf[0] = 0x21;
        }
        audio_response_packet_buf[2] = 0;
        audio_response_packet_buf[3] = audio_pkt_seq;
        audio_pkt_seq++;
        audio_response_packet_buf[4] = QUICK_NOTE_SUB_AUDIO_INFO;
        p = &audio_response_packet_buf[6];
        for (int i = 0; i < VOICE_BLOCK_NUM; i++) {
          if (VOICE_MGR->blocks[i].state == (uint32_t)VOICE_BLOCK_USED) {
            p[0] = i + 1;
            cnt++;
            sys_put_le32(VOICE_MGR->blocks[i].timestamp, &p[1]);
            sys_put_le32(VOICE_MGR->blocks[i].crc32, &p[5]);
            p += 9;
          }
        }
        audio_response_packet_buf[1] = (cnt * 9) + 6;
        audio_response_packet_buf[5] = cnt;
        for (int i = 0; i < audio_response_packet_buf[1]; i++) {
          G1_LOG_DBG("audio_response_packet_buf[%d] = %d\n\n", i, audio_response_packet_buf[i]);
        }
        ret = gs->ble_context.write(audio_response_packet_buf, audio_response_packet_buf[1]);
        if (ret < 0) {
          G1_LOG_WRN("Failed to send data over BLE connection: ret = %d \n", ret);
        }
        break;
      }

      case PROXY_MSG_POWER: {
        uint8_t on = msg.data[0];

        buf[0] = 7;
        buf[1] = on;

        for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
          if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
            G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec quick note start function.\n", i);
          } else {
            display_powerEvent(on);
            k_yield();
            break;
          }
        }
        break;
      }

      case PROXY_MSG_LANGUAGE: {
        enum language lang = (enum language)msg.data[0];

        buf[0] = 8;
        buf[1] = (uint8_t)lang;

        for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
          if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
            G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec quick note start function.\n", i);
          } else {
            upgradeAppLanguageInfoToFlash(lang);
            break;
          }
        }
        break;
      }

      case PROXY_MSG_STARTUP_MODE: {
        uint8_t mode = msg.data[0];

        buf[0] = 9;
        buf[1] = mode;

        for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
          if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
            G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec quick note start function.\n", i);
          } else {
            upgradeDashboardStartupModeInfoToFlash(mode);
            break;
          }
        }
        break;
      }

      case PROXY_MSG_DOUBLE_CLICK:
        if ((get_dashboard_state()->double_tap_customize == 4) &&
            (get_dashboard_state()->dashboard_mode == SCREEN_IDLE) && (get_dashboard_state()->is_master == 1)) {
          buf[0] = 0x0a;
          buf[1] = 1;

          for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
            if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
              G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec double click startup dashboard function.\n", i);
            } else {
              atomic_or(&dashboard_flags, 2);
              get_dashboard_state()->double_tap_dashboard_on = 1;
              break;
            }
          }
        }
        if ((get_dashboard_state()->dashboard_mode == SCREEN_DASHBOARD) &&
            (get_dashboard_state()->double_tap_dashboard_on || get_dashboard_state()->dashboard_ts->dashboard_hold) &&
            (get_dashboard_state()->is_master == 1)) {
          buf[0] = 0x0a;
          buf[1] = 2;

          for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
            if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
              G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec double click startup dashboard function.\n", i);
            } else {
              atomic_or(&dashboard_flags, 2);
              get_dashboard_state()->double_tap_dashboard_on = 0;
              get_dashboard_state()->dashboard_ts->dashboard_hold = 0;
              break;
            }
          }
        }
        break;

      case PROXY_MSG_DOUBLE_TAP: {
        uint8_t mode = msg.data[0];

        buf[0] = 0x0c;
        buf[1] = mode;

        for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
          if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
            G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec double_tap_customize\n", i);
          } else {
            upgradeDoubleTapCustomizeToFlash(mode);
            break;
          }
        }
        break;
      }

      case PROXY_MSG_LONGPRESS_TAP: {
        uint8_t mode = msg.data[0];

        buf[0] = 0x0d;
        buf[1] = mode;

        for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
          if (sync_to_slave(get_dashboard_state(), SYNC_CMD_SUBCMD, buf, 2) >= SYNC_TIMEOUT) {
            G1_LOG_WRN("SYNC TO Slave failed %d times,don't exec longpress_tap_customize\n", i);
          } else {
            upgradeLongpressTapCustomizeToFlash(mode);
            break;
          }
        }
        break;
      }

      default:
        G1_LOG_ERR("received unkonwn command,drop it\n");
        break;
    }
  }
}

int send_response_data_to_msgqueue(const void* data, uint32_t len) {
  struct proxy_msg msg;

  if (get_dashboard_state()->is_master == 2) {
    return 0;
  }
  memset(&msg, 0, sizeof(msg));
  msg.type = PROXY_MSG_RESPONSE_LOAD;
  if (len > (uint32_t)PROXY_MSG_DATA_MAX) {
    G1_LOG_ERR("send data length more than %d,can't load it,exit ...\n", PROXY_MSG_DATA_MAX);
    return -1;
  }
  if (data != NULL) {
    memcpy(msg.data, data, len);
    msg.len = len;
  }
  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) == 0) {
    return 0;
  }
  printk("message queue send failed %s\r\n", __func__);
  return -1;
}

int send_response_data_to_ble(void) {
  if (get_dashboard_state()->is_master != 2) {
    struct proxy_msg msg = {.type = PROXY_MSG_RESPONSE_SEND};

    if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
      printk("message queue send failed %s\r\n", __func__);
      return -1;
    }
  }
  return 0;
}

int sendAudioStreamFileToApp(uint8_t cmd, uint8_t block) {
  struct proxy_msg msg = {.type = PROXY_MSG_AUDIO_FILE, .len = 2, .data = {cmd, block}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int requestAudioInfoToApp(uint8_t cmd) {
  struct proxy_msg msg = {.type = PROXY_MSG_AUDIO_INFO, .len = 1, .data = {cmd}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int SendPowerInfoToSlave(uint8_t on) {
  struct proxy_msg msg = {.type = PROXY_MSG_POWER, .len = 1, .data = {on}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int SendSystemLanguageInfoToSlave(enum language lang) {
  struct proxy_msg msg = {.type = PROXY_MSG_LANGUAGE, .len = 1, .data = {(uint8_t)lang}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int SendDashBoardStartupModeInfoToSlave(uint8_t mode) {
  struct proxy_msg msg = {.type = PROXY_MSG_STARTUP_MODE, .len = 1, .data = {mode}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int SlaveDoubleClickEventInject(void) {
  struct proxy_msg msg = {.type = PROXY_MSG_DOUBLE_CLICK};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int SendDoubleTapCustomizeToSlave(uint8_t mode) {
  struct proxy_msg msg = {.type = PROXY_MSG_DOUBLE_TAP, .len = 1, .data = {mode}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}

int SendLongpressTapCustomizeToSlave(uint8_t mode) {
  struct proxy_msg msg = {.type = PROXY_MSG_LONGPRESS_TAP, .len = 1, .data = {mode}};

  if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT) != 0) {
    printk("message queue send failed %s\r\n", __func__);
    return -1;
  }
  return 0;
}
