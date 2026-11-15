/*
 * Proxy thread (master): forwards the dashboard's power state and a double tap of the
 * slave to the slave lens, off the threads that raise them.
 */
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "system/logging.h"
#include "comm/proxy_thread.h"
#include "ui/display_thread.h"
#include "comm/esb/esb.h"
#include "ui/screen_task.h"

#define SYNC_RETRY_COUNT 3
#define SYNC_TIMEOUT     5000

#define PROXY_STACK_SIZE 0x800
#define PROXY_PRIORITY   (-12)

/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(proxy_msgq, sizeof(struct proxy_msg), 16, 4);

static K_THREAD_STACK_DEFINE(proxy_stack, PROXY_STACK_SIZE);
static struct k_thread proxy_thread;

static k_tid_t proxy_tid;

int start_proxy_thread_handler(void *gs)
{
	proxy_tid =
		k_thread_create(&proxy_thread, proxy_stack, PROXY_STACK_SIZE, proxy_thread_handler,
				gs, NULL, NULL, PROXY_PRIORITY, 0, K_NO_WAIT);
	return proxy_tid == NULL ? -1 : 0;
}

void proxy_thread_handler(void *p1, void *p2, void *p3)
{
	struct GlassesState *gs = p1;
	struct proxy_msg msg;
	int ret;
	uint8_t buf[2];

	memset(&msg, 0, sizeof(msg));
	while (1) {
		if (gs->work_mode == 1 || gs->work_mode == 8) {
			k_sleep(K_MSEC(5000));
			continue;
		}
		if (!(gs->module_mask & BIT(7))) {
			k_sleep(K_MSEC(1000));
			continue;
		}
		memset(&msg, 0, sizeof(msg));
		ret = k_msgq_get(&proxy_msgq, &msg, K_FOREVER);
		if (ret != 0) {
			continue;
		}

		switch (msg.type) {
		case PROXY_MSG_POWER: {
			uint8_t on = msg.data[0];

			buf[0] = 7;
			buf[1] = on;

			for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
				if (sync_to_slave(get_dashboard_state(), 6, buf, 2) >=
				    SYNC_TIMEOUT) {
					G1_LOG_WRN(
						"SYNC TO Slave failed %d times,don't exec power notify function.\n",
						i);
				} else {
					display_powerEvent(on);
					k_yield();
					break;
				}
			}
			break;
		}

		case PROXY_MSG_DOUBLE_CLICK:
			if (get_dashboard_state()->double_tap_customize == 4 &&
			    get_dashboard_state()->dashboard_mode == 0 &&
			    get_dashboard_state()->is_master == 1) {
				buf[0] = 0x0a;
				buf[1] = 1;

				for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
					if (sync_to_slave(get_dashboard_state(), 6, buf, 2) >=
					    SYNC_TIMEOUT) {
						G1_LOG_WRN(
							"SYNC TO Slave failed %d times,don't exec double click startup dashboard function.\n",
							i);
					} else {
						atomic_or(&dashboard_flags, 2);
						get_dashboard_state()->double_tap_dashboard_on = 1;
						break;
					}
				}
			}
			if (get_dashboard_state()->dashboard_mode == 6 &&
			    (get_dashboard_state()->double_tap_dashboard_on ||
			     get_dashboard_state()->dashboard_ts->dashboard_hold) &&
			    get_dashboard_state()->is_master == 1) {
				buf[0] = 0x0a;
				buf[1] = 2;

				for (int i = 1; i <= SYNC_RETRY_COUNT; i++) {
					if (sync_to_slave(get_dashboard_state(), 6, buf, 2) >=
					    SYNC_TIMEOUT) {
						G1_LOG_WRN(
							"SYNC TO Slave failed %d times,don't exec double click startup dashboard function.\n",
							i);
					} else {
						atomic_or(&dashboard_flags, 2);
						get_dashboard_state()->double_tap_dashboard_on = 0;
						get_dashboard_state()
							->dashboard_ts->dashboard_hold = 0;
						break;
					}
				}
			}
			break;

		default:
			G1_LOG_ERR("received unkonwn command,drop it\n");
			break;
		}
	}
}

int SendPowerInfoToSlave(uint8_t on)
{
	struct proxy_msg msg = {.type = PROXY_MSG_POWER, .len = 1, .data = {on}};

	if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT)) {
		printk("message queue send failed %s\r\n", __func__);
		return -1;
	}
	return 0;
}

int SlaveDoubleClickEventInject(void)
{
	struct proxy_msg msg = {.type = PROXY_MSG_DOUBLE_CLICK};

	if (k_msgq_put(&proxy_msgq, &msg, K_NO_WAIT)) {
		printk("message queue send failed %s\r\n", __func__);
		return -1;
	}
	return 0;
}
