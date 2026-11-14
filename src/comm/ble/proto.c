/*
 * The BLE work thread: it hands the phone link's messages to ble_link.c and sends the
 * reports the glasses raise themselves (report.c): the events report_event_to_phone()
 * queues and the microphone audio the DMIC driver signals.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "system/logging.h"
#include "comm/ble/ble.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/proto.h"
#include "comm/ble/report.h"
#include "drivers/mic/dmic.h"

#define BLE_WORK_THREAD_STACK_SIZE 0x3000
#define BLE_WORK_THREAD_PRIORITY   (-15)

static K_THREAD_STACK_DEFINE(ble_work_thread_stack, BLE_WORK_THREAD_STACK_SIZE);
static struct k_thread ble_work_thread_data;

static void ble_work_thread(void *p1, void *p2, void *p3)
{
	struct ble_context *ctx = p1;
	struct bt_data_msg msg;
	int err;

	G1_LOG_INF("start\n\n");
	err = ble_link_start(ctx);
	debug_init();
	if (err) {
		G1_LOG_INF("err:%d\n\n", err);
	}

	while (1) {
		if (!(get_dashboard_state()->module_mask & BIT(7))) {
			k_msleep(1000);
			continue;
		}
		if (dequeue_bt_data(&msg) != 0) {
			ctx->receiver_thd_is_running = 0;
			k_sem_take(&ctx->rx_sem, K_FOREVER);
			ctx->receiver_thd_is_running = 1;
			if (link_process_pending(ctx)) {
				continue;
			}
			msg.len = REPORT_PKT_LEN;
			if (last_ble_cmd != 0xff) {
				msg.data[0] = REPORT_EVENT;
				msg.data[1] = last_ble_cmd;
				last_ble_cmd = 0xff;
				msg.data[2] = REPORT_EVENT_QUEUED;
				if (msg.data[1] == 9 || msg.data[1] == 10) {
					msg.data[2] = ctx->charging;
				}
			} else if (dmic_send_pending) {
				msg.data[0] = REPORT_AUDIO;
				dmic_send_pending = 0;
				msg.data[1] = 0;
				msg.data[2] = REPORT_AUDIO_SEND;
			} else if (debug_pending) {
				msg.data[0] = REPORT_DEBUG;
				msg.data[1] = 0;
				msg.data[2] = REPORT_EVENT_QUEUED;
				debug_pending = 0;
			} else {
				continue;
			}
		}

		if (ctx->restart_adv) {
			err = stop_ble_advertising();
			if (err) {
				G1_LOG_WRN("bt_le_adv_stop failed!!! err=%d\n\n", err);
			} else {
				G1_LOG_INF("charge plug off, call bt_start. \n\n");
				err = bt_start();
				if (err) {
					printk("Advertising failed to start (err %d)\n", err);
				}
			}
			ctx->restart_adv = 0;
			continue;
		}
		report_send(ctx, msg.data, msg.len);
	}
}

int start_ble_work_thread(struct ble_context *ctx)
{
	k_thread_create(&ble_work_thread_data, ble_work_thread_stack,
			K_THREAD_STACK_SIZEOF(ble_work_thread_stack), ble_work_thread, ctx, NULL,
			NULL, BLE_WORK_THREAD_PRIORITY, 0, K_NO_WAIT);
	return 0;
}
