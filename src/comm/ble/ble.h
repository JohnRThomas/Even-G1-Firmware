/*
 * Bluetooth link of the glasses: stack bring-up and advertising, the
 * connection with the phone (pairing, bonding, MTU) and the packet queue to
 * the BLE work thread.  Implemented in ble_conn.c and ble_link.c; the phone
 * link itself (GATT services, sending, the service handlers) is declared in
 * ble_link.h and the ANCS client in ancs.h.
 */
#ifndef G1_BLE_H_
#define G1_BLE_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/addr.h>
#include "system/glasses_state.h"

#define BT_DATA_MSGQ_MAX 96

/* One report packet queued to the BLE work thread (enqueue_bt_data / dequeue_bt_data,
 * report.h) */
struct bt_data_msg {
	uint8_t len;
	uint8_t data[3];
};

/* ble_link.c */
int enqueue_bt_data(void *data, uint8_t len);
int dequeue_bt_data(struct bt_data_msg *out);
struct ble_context *get_ble_context(void);
void ble_context_init(struct ble_context *ctx);

/* ble_conn.c */
struct bt_conn;
/* The bond with the phone now connected is deleted when its link closes. */
void ble_forget_phone_at_disconnect(void);
struct bt_conn *get_current_conn(void);
/* enables the stack, registers the pairing callbacks, initialises the ANCS
 * client and starts advertising */
int ble_link_start(struct ble_context *ctx);
int bt_start(void);
int stop_ble_advertising(void);
bool is_ble_device_bound(void);

#endif /* G1_BLE_H_ */
