/*
 * Phone link silence policy: whether to drop a phone that has stopped talking to us.
 *
 * The monitor thread (system/monitor.c) calls ble_drop_silent_phone() once a second with
 * the current connection and uptime; the decision itself is here so it can be unit tested
 * on the host with an injected clock and a fake bt_conn_disconnect().
 */
#ifndef G1_COMM_BLE_PHONE_SILENCE_H_
#define G1_COMM_BLE_PHONE_SILENCE_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>
#include "system/glasses_state.h"

/*
 * Returns true when the link was dropped. It never is: neither Android nor iOS phones are
 * disconnected for silence on the application protocol.
 */
bool ble_drop_silent_phone(struct GlassesState *state, struct bt_conn *conn, int64_t now_ms);

#endif /* G1_COMM_BLE_PHONE_SILENCE_H_ */
