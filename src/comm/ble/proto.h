/*
 * The BLE work thread (proto.c), which runs the phone link's messages and the reports the
 * glasses send on their own (report.c).
 */
#ifndef G1_BLE_PROTO_H_
#define G1_BLE_PROTO_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include "system/glasses_state.h"

#include "system/logging.h"

int start_ble_work_thread(struct ble_context *ctx);

#endif /* G1_BLE_PROTO_H_ */
