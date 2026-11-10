/*
 * Phone link silence policy: drop a phone that has stopped talking to us.
 *
 * The monitor thread (threads.c) calls ble_drop_silent_phone() once a second with the
 * current connection and uptime; the decision itself is here so it can be unit tested on
 * the host with an injected clock and a fake bt_conn_disconnect().
 */
#ifndef PHONE_SILENCE_H_
#define PHONE_SILENCE_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>
#include <glasses_state.h>

/* Silence after which an Android phone is disconnected, in milliseconds */
#define PHONE_SILENCE_MS 30000

/*
 * Disconnect conn when the phone is Android, the glasses are not in DFU mode (work_mode 1)
 * and nothing has been received on the application protocol for more than PHONE_SILENCE_MS.
 * iOS phones are exempt: ANCS traffic keeps their link useful without app packets.
 * last_rx_time is refreshed on a drop so the next check waits a full period again.
 * Returns true when the link was dropped.
 */
bool ble_drop_silent_phone(struct GlassesState *state, struct bt_conn *conn, int64_t now_ms);

#endif /* PHONE_SILENCE_H_ */
