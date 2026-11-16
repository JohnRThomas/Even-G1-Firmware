/*
 * Phone link: GATT services, link state, message queue to the BLE work
 * thread and sending to the phone. The BLE context itself is set up by
 * ble_context_init() (ble.h).
 */
#ifndef BLE_LINK_H_
#define BLE_LINK_H_

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/conn.h>
#include "system/glasses_state.h"
#include "comm/ble/frame.h"
#include "comm/ble/pb.h"

/* service ids (header byte 6) */
enum service_id {
	SID_DASHBOARD = 0x01,
	SID_MENU = 0x03,
	SID_NOTIFICATION = 0x04,
	SID_TRANSLATE = 0x05,
	SID_TELEPROMPTER = 0x06,
	SID_EVEN_AI = 0x07,
	SID_NAVIGATION = 0x08,
	SID_SETTINGS = 0x09,
	SID_TRANSCRIBE = 0x0a,
	SID_CONVERSATE = 0x0b,
	SID_QUICKLIST = 0x0c,
	SID_APP_SYNC = 0x0d,
	SID_HEALTH = 0x0e,
	SID_LOGGER = 0x0f,
	SID_ONBOARDING = 0x10,
	SID_TRACEPOINT = 0x11,
	SID_NOTE = 0x12,
	SID_DASHBOARD_EXT = 0x1f,
	SID_MODULE_CONFIG = 0x20,
	SID_TERMINAL = 0x30,
	SID_DEVICE_CONFIG = 0x80,
	SID_CASE = 0x81,
	SID_RING = 0x90,
	SID_RING_2 = 0x91,
	SID_OTA_CMD = 0xc0,
	SID_OTA_DATA = 0xc1,
	SID_OTA_EXPORT_CMD = 0xc2,
	SID_OTA_EXPORT_DATA = 0xc3,
	SID_FILE_CMD = 0xc4,
	SID_FILE_DATA = 0xc5,
	SID_FILE_EXPORT_CMD = 0xc6,
	SID_FILE_EXPORT_DATA = 0xc7,
	SID_EVENHUB = 0xe0,
};

/* which characteristic pair a message travelled on */
enum link_pipe {
	PIPE_CONTROL = 0, /* 5401 / 5402 */
	PIPE_AUDIO = 1,   /* 6401 / 6402 */
	PIPE_FILE = 2,    /* 7401 / 7402 */
	PIPE_OTA = 3,     /* 0001 / 0002 */
	PIPE_COUNT
};

/* where a queued message comes from */
enum link_origin {
	LINK_FROM_PHONE = 0,
	LINK_FROM_MASTER, /* slave: a message the phone sent the master, mirrored */
	LINK_FROM_SLAVE,  /* master: a glasses event of the slave (payload: the report packet) */
};

/* a queued message from the phone */
struct link_msg {
	void *fifo_reserved;
	uint8_t pipe;
	uint8_t seq;
	uint8_t sid;
	uint8_t flags;
	uint16_t len;
	uint8_t origin; /* enum link_origin */
	uint8_t payload[];
};

/* largest protobuf reply built by a service handler */
#define TX_PAYLOAD_MAX 512

/* The phone has enabled notifications on the control pipe. */
bool link_active(void);
/* A message mirrored from the master is being handled: whatever it would send is dropped. */
bool link_mirrored(void);
/* Application-level authentication (service 0x80) succeeded on this connection. */
bool link_authenticated(void);
void link_set_authenticated(bool v);
/* The update engine (0xC0..0xC3) saw traffic; `start`: its START, which begins an update.
 * While one is under way (link_updating()) nothing but the engine's answers is sent. */
void link_update_traffic(bool start);
bool link_updating(void);
void link_on_connected(struct bt_conn *conn);
void link_on_disconnected(void);
/* Wakes the BLE work thread so pending link work (timed pushes) runs. */
void link_kick(void);

/* Advertising identity: name "Even G2_<pair>_<L|R>_<MAC tail>" and the 0x5245 manufacturer data. */
void link_device_name(char *out, size_t size);
size_t link_manufacturer_data(uint8_t *out, size_t size);
/* the manufacturer data in a static buffer, for the advertising data */
uint8_t *link_manufacturer_buf(size_t *len);

/*
 * Handles every queued message from the phone; called by the BLE work thread
 * when it wakes with nothing else to do. Returns true if a message was handled.
 */
bool link_process_pending(struct ble_context *ctx);

/* Next sequence number for a glasses-originated message. */
uint8_t link_next_seq(void);
/* Sends a message to the phone on the given pipe. */
int link_send_on(enum link_pipe pipe, uint8_t seq, uint8_t sid, uint8_t flags,
		 const uint8_t *payload, uint16_t len);
/* Sends a glasses-originated message on the control pipe. */
int link_notify(uint8_t sid, const uint8_t *payload, uint16_t len);
/* Replies to `req` on the pipe it came from, keeping its sequence number. */
int link_reply(const struct link_msg *req, const uint8_t *payload, uint16_t len);
/* The phone has enabled the microphone stream characteristic. */
bool link_audio_wanted(void);
/* Sends one microphone packet on the audio characteristic, without a frame header. */
int link_send_audio_raw(const uint8_t *data, uint16_t len);
/* Header-only acknowledgement of `req` with a status. */
int link_ack(const struct link_msg *req, uint8_t status);

/* ---- services.c ---- */
void services_init(void);
void services_handle(struct ble_context *ctx, struct link_msg *msg);
/* master: whether the slave handles this phone message as well */
bool services_mirrored(const struct link_msg *msg);
/*
 * A phone message as it is queued: what no handler reads of it is left out (a news article's
 * content beyond what the widget keeps). With out NULL: the room it needs, at most len;
 * otherwise writes it there and returns its length, 0 if it did not fit that room.
 */
size_t services_trim(uint8_t sid, const uint8_t *payload, size_t len, uint8_t *out);
/* translation of the glasses' report packets (events, audio; report.h) into phone messages */
void services_event(const uint8_t *pkt, uint16_t len);
/* an event that is heard without the phone too: Even AI's start on the glasses, whose page
 * then shows the notice a G2 shows (svc_even_ai.c wake(); the page logic's WAKE_UP 0x4f935a) */
bool services_event_without_phone(const uint8_t *pkt, uint16_t len);
/* master: the same for a packet the slave raised */
void services_peer_event(const uint8_t *pkt, uint16_t len);
/* slave: whether the packet is an event the master reports to the phone */
bool services_event_for_master(const uint8_t *pkt, uint16_t len);
/* slave: what services_event() does with such an event, without a phone link, which the
 * caller makes send nothing */
void services_event_follow(const uint8_t *pkt, uint16_t len);
/* periodic work (heartbeat timeout etc.), called from the BLE work thread */
void services_tick(struct ble_context *ctx);

#endif /* BLE_LINK_H_ */
