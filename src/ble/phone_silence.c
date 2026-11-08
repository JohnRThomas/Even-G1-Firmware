/*
 * Phone link silence policy, see phone_silence.h.
 */
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include "phone_silence.h"

bool ble_drop_silent_phone(struct GlassesState *state, struct bt_conn *conn, int64_t now_ms)
{

			if (conn && false /* !state->phone_is_ios */ &&
			    (uint32_t)(k_uptime_get() - state->ble_context.last_rx_time) > 30000 && state->work_mode != 1) {
				state->ble_context.last_rx_time = k_uptime_get();
				bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
			}

	/* Remove the 30s timeout for android devices */
	if (conn == NULL /*|| state->phone_is_ios*/ || state->work_mode == 1) {
		return false;
	}
	/* last_rx_time is 32-bit: the same wrapping subtraction the monitor thread used */
	if ((uint32_t)(now_ms - state->ble_context.last_rx_time) <= PHONE_SILENCE_MS) {
		return false;
	}
	state->ble_context.last_rx_time = now_ms;
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	return true;
}
