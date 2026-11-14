/*
 * Reports the glasses send to the phone on their own: microphone audio (REPORT_AUDIO),
 * debug log lines (REPORT_DEBUG) and state events (REPORT_EVENT: battery, wear state,
 * brightness, ...). report_event_to_phone() and the DMIC driver queue a small packet for the
 * BLE work thread (proto.c), which hands it to report_send(); the packets it writes go to
 * the phone link's services (services_event()).
 */
#include <string.h>
#include <zephyr/kernel.h>

#include "system/logging.h"
#include "comm/ble/ble.h"
#include "comm/ble/report.h"
#include "services/production_test/production_test.h"
#include "services/tasks/tasks.h"
#include "drivers/mic/dmic.h"

static int dmic_send_count;
static int dmic_pkt_count;
static int send_fail_count;
static int dashboard_send_fail_count;
static uint8_t dmic_seq;
uint8_t last_ble_cmd = 0xff;

static int send_dmic_msg(struct ble_context *ctx)
{
	uint8_t buf[203] = {0};
	int ret;

	buf[0] = REPORT_AUDIO;
	do {
		buf[1] = dmic_seq;
		if (get_dmic_num_messages() == 0) {
			return 0;
		}
		ret = dequeue_dmic(&buf[2]);
		if (ret) {
			return ret;
		}
		ret = ctx->write(buf, 0xca);
		if (ret < 0) {
			if (get_dashboard_state()->dashboard_mode == 6) {
				if (dashboard_send_fail_count < 100) {
					dashboard_send_fail_count++;
				}
				send_fail_count = 0;
			} else {
				send_fail_count++;
				dashboard_send_fail_count = 0;
			}
			if (send_fail_count >= 10) {
				G1_LOG_ERR("BLE send failed for %d times\n", send_fail_count);
				send_fail_count = 0;
				exit_running_task(get_dashboard_state(), 1);
				return ret;
			}
		} else if (send_fail_count > 0) {
			send_fail_count--;
		}
		if (++dmic_pkt_count >= 10) {
			dmic_pkt_count = 0;
			int64_t now = k_uptime_ticks();

			dmic_send_count++;
			G1_LOG_ERR("time %d dmic_send_count %d send_fail_count %d\n",
				   (uint32_t)k_ticks_to_ms_ceil64(now), dmic_send_count * 10,
				   get_dashboard_state()->dashboard_mode == 6
					   ? dashboard_send_fail_count
					   : send_fail_count);
		}
		dmic_seq++;
	} while (dmic_seq & 3);
	return 0;
}

static int send_debug_msg(struct ble_context *ctx)
{
	char buf[DEBUG_MSG_SIZE + 4];

	while (1) {
		memset(&buf[1], 0, 0xca);
		buf[0] = REPORT_DEBUG;
		if (dequeue_debug(&buf[1])) {
			break;
		}
		ctx->write(buf, strlen(buf) + 1);
	}
	return 0;
}

static int deal_event_to_phone(struct ble_context *ctx, const uint8_t *evt)
{
	struct GlassesState *state = CONTAINER_OF(ctx, struct GlassesState, ble_context);
	uint8_t buf[21] = {0};

	switch (evt[1]) {
	case 9:
		memcpy(buf, evt, 3);
		break;
	case 0x0e:
		buf[0] = REPORT_EVENT;
		buf[1] = 0x0e;
		buf[2] = get_pt_level_flag();
		break;
	case 0x0f:
		buf[0] = REPORT_EVENT;
		buf[1] = 0x0f;
		buf[2] = get_pt_level();
		break;
	case 10:
		buf[0] = REPORT_EVENT;
		buf[1] = 10;
		switch (state->battery_left) {
		case 0x5d:
			buf[2] = state->battery_soc_flag ? 0x5f : 0x5e;
			break;
		case 0x5e:
			buf[2] = state->battery_soc_flag ? 0x61 : 0x60;
			break;
		case 0x5f:
			buf[2] = 0x62;
			break;
		case 0x60:
			buf[2] = 0x63;
			break;
		default:
			buf[2] = state->battery_left > 0x60 ? 0x64 : state->battery_left;
			break;
		}
		break;
	case 0x12:
		buf[0] = REPORT_EVENT;
		buf[1] = 0x12;
		buf[2] = state->panel.panel_brightness_level;
		break;
	case 0x1e:
		G1_LOG_WRN("send dashboard start...\n");
		__fallthrough;
	default:
		buf[0] = REPORT_EVENT;
		buf[1] = evt[1];
		break;
	}
	ctx->write(buf, sizeof(buf));
	return 0;
}

void report_audio_seq_reset(void)
{
	dmic_seq = 0;
}

void report_send(struct ble_context *ctx, const uint8_t *pkt, uint8_t len)
{
	switch (pkt[0]) {
	case REPORT_AUDIO:
		if (len >= 3 && pkt[2] == REPORT_AUDIO_SEND) {
			send_dmic_msg(ctx);
		}
		break;
	case REPORT_DEBUG:
		send_debug_msg(ctx);
		break;
	case REPORT_EVENT:
		deal_event_to_phone(ctx, pkt);
		break;
	default:
		break;
	}
}

void report_event_to_phone(int cmd)
{
	struct ble_context *ctx = get_ble_context();

	last_ble_cmd = cmd;
	if (ctx->receiver_thd_is_running || k_sem_count_get(&ctx->rx_sem)) {
		uint8_t buf[3];

		buf[0] = REPORT_EVENT;
		buf[1] = cmd;
		buf[2] = REPORT_EVENT_QUEUED;
		enqueue_bt_data(buf, sizeof(buf));
		last_ble_cmd = 0xff;
	} else if (!ctx->receiver_thd_is_running) {
		k_sem_give(&ctx->rx_sem);
		k_msleep(1);
	}
}
