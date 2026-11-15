/*
 * Event reports to the phone (report.c).
 */
#ifndef G1_COMM_BLE_REPORT_H_
#define G1_COMM_BLE_REPORT_H_

#include <stdint.h>

struct ble_context;

/* Byte 0 of a report packet: what the BLE work thread is to send. The packets written to
 * the phone link's services start with the same byte. */
#define REPORT_AUDIO 0xf1 /* microphone audio; byte 2 REPORT_AUDIO_SEND: send what is queued */
#define REPORT_EVENT 0xf5 /* event: byte 1 its code, byte 2 its value */

/* the packets queued for the work thread: {kind, code, value} */
#define REPORT_PKT_LEN      3
#define REPORT_AUDIO_SEND   0xcc
/* byte 2 of an event queued without a value of its own */
#define REPORT_EVENT_QUEUED 0xcb
/* the head-up calibration page: a click on it, and its end by a double click */
#define REPORT_EVENT_CALIBRATION_CLICK 0x01
#define REPORT_EVENT_CALIBRATION_CLOSE 0x13
/*
 * Event codes from this up: the user started an app from the glasses' menu (ui/sys_pages.c; a
 * G2's menu_inject_event 0x460698 -> AsyncRequestDisplayStartUp(app, 500)). The low seven bits
 * are the app's service id; its service gets the event (comm/g2/service.c).
 */
#define REPORT_EVENT_MENU_START 0x80

extern uint8_t last_ble_cmd; /* pending event to the phone (0xff: none) */

void report_event_to_phone(int cmd);
/* the next audio report starts again at sequence number 0 */
void report_audio_seq_reset(void);
/* BLE work thread: sends what a queued report packet asks for */
void report_send(struct ble_context *ctx, const uint8_t *pkt, uint8_t len);

#endif /* G1_COMM_BLE_REPORT_H_ */
