/*
 * Phone protocol: service handlers.
 *
 * Every message is a protobuf whose first two fields are the command id (1)
 * and a request id (2, "magic") that the reply echoes. The services
 * themselves are comm/g2/svc_*.c; here are the reply helpers they share, the
 * dispatch to them, which messages the left lens mirrors, and the routing of
 * the glasses' own events.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include "system/logging.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/internal.h"
#include "comm/ble/proto.h"
#include "comm/ble/ble.h"
#include "main.h"
#include "system/monitor.h"
#include "system/system_state.h"
#include "services/production_test/production_test.h"
#include "services/storage/settings_records.h"

static uint8_t tx_payload[TX_PAYLOAD_MAX];
static uint8_t g1_resp[128];

/* ---- helpers ---- */

void reply_begin(struct pb_writer *w, uint32_t cmd, uint32_t magic)
{
	pb_writer_init(w, tx_payload, sizeof(tx_payload));
	if (cmd != 0) {
		pb_put_varint(w, 1, cmd);
	}
	pb_put_varint(w, 2, magic);
}

int reply_send(const struct link_msg *req, struct pb_writer *w)
{
	if (w->err) {
		G1_LOG_ERR("phone sid 0x%02x: reply too large\n", req->sid);
		return -ENOMEM;
	}
	return link_reply(req, w->buf, w->len);
}

/* reply {1 cmd, 2 magic, field {inner}} where inner is a sub-message; result 0 is implied */
int reply_sub(const struct link_msg *req, uint32_t cmd, uint32_t magic, uint32_t field,
	      const uint8_t *inner, size_t inner_len)
{
	struct pb_writer w;

	reply_begin(&w, cmd, magic);
	pb_put_bytes(&w, field, inner, inner_len);
	return reply_send(req, &w);
}

/* reply {1 cmd, 2 magic, field {result_field: code}} */
int reply_result(const struct link_msg *req, uint32_t cmd, uint32_t magic, uint32_t field,
		 uint32_t result_field, uint32_t code)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, field);
	if (code != 0) {
		pb_put_varint(&w, result_field, code);
	}
	pb_sub_end(&w, mark);
	return reply_send(req, &w);
}

/*
 * Runs a 20-byte style G1 command and returns its status byte (0xc9 ok), or
 * 0 if nothing was captured. `out` receives the first response packet.
 */
uint8_t g1_cmd(struct ble_context *ctx, const uint8_t *pkt, uint16_t len, const uint8_t **out,
	       uint8_t *out_len)
{
	uint16_t resp_len;
	const uint8_t *first;
	uint8_t first_len;

	g1_run(ctx, pkt, len, g1_resp, sizeof(g1_resp), &resp_len);
	first = g1_resp_first(g1_resp, resp_len, &first_len);
	if (out != NULL) {
		*out = first;
		*out_len = first_len;
	}
	return first != NULL && first_len >= 2 ? first[1] : 0;
}

/* G1 command with up to four argument bytes */
uint8_t g1_simple(struct ble_context *ctx, uint8_t cmd, int nargs, uint8_t a, uint8_t b, uint8_t c,
		  uint8_t d)
{
	uint8_t pkt[5] = {cmd, a, b, c, d};

	return g1_cmd(ctx, pkt, 1 + nargs, NULL, NULL);
}

/* G1 GET returning its value bytes (after cmd and status) */
const uint8_t *g1_get(struct ble_context *ctx, uint8_t cmd, uint8_t *len)
{
	uint8_t pkt[1] = {cmd};
	const uint8_t *out;
	uint8_t out_len;

	g1_cmd(ctx, pkt, 1, &out, &out_len);
	if (out == NULL || out_len < 2) {
		*len = 0;
		return NULL;
	}
	*len = out_len - 2;
	return out + 2;
}

/* G1 sub-command packet: [cmd, u16 len, seq, sub, payload...] */
uint8_t g1_subcmd(struct ble_context *ctx, uint8_t cmd, uint8_t seq, uint8_t sub,
		  const uint8_t *payload, uint8_t payload_len, const uint8_t **out,
		  uint8_t *out_len)
{
	uint8_t pkt[5 + 64];
	uint16_t len = 5 + payload_len;

	if (payload_len > sizeof(pkt) - 5) {
		return 0;
	}
	pkt[0] = cmd;
	pkt[1] = (uint8_t)len;
	pkt[2] = (uint8_t)(len >> 8);
	pkt[3] = seq;
	pkt[4] = sub;
	memcpy(&pkt[5], payload, payload_len);
	return g1_cmd(ctx, pkt, len, out, out_len);
}

bool services_mirrored(const struct link_msg *msg)
{
	switch (msg->sid) {
	case SID_DEVICE_CONFIG:
		/* each lens has its own session with the phone; but the app sets the time on
		 * the right lens only, and both lenses show it */
		return pb_get_varint(msg->payload, msg->len, 1, 0) == 128; /* TIME_SYNC */
	case SID_SETTINGS:
		/* the writes; a read (command 2) is the right lens's to answer */
		return pb_get_varint(msg->payload, msg->len, 1, 0) != 2;
	case SID_CASE:
	case SID_APP_SYNC:
	/* a hub page is the master's and reaches the slave as hub operations (ui/hub) */
	case SID_EVENHUB:
	case SID_TRANSLATE:
	case SID_TELEPROMPTER:
	case SID_EVEN_AI:
	case SID_NAVIGATION:
	case SID_TRANSCRIBE:
	case SID_CONVERSATE:
	case SID_NOTE:
	case SID_TERMINAL:
	/* the app's view of the right lens's log and files, and the update engine: the left
	 * lens has no way to answer */
	case SID_LOGGER:
	case SID_TRACEPOINT:
	case SID_OTA_CMD:
	case SID_OTA_DATA:
	case SID_OTA_EXPORT_CMD:
	case SID_OTA_EXPORT_DATA:
	case SID_FILE_EXPORT_CMD:
	case SID_FILE_EXPORT_DATA:
		return false;
	default:
		return true;
	}
}

void services_init(void)
{
	apps_init();
}

void services_handle(struct ble_context *ctx, struct link_msg *msg)
{
	uint32_t cmd = (uint32_t)pb_get_varint(msg->payload, msg->len, 1, 0);
	uint32_t magic = (uint32_t)pb_get_varint(msg->payload, msg->len, 2, 0);

	G1_LOG_INF("phone rx sid 0x%02x cmd %u magic %u len %d flags 0x%02x origin %d\n", msg->sid,
		   cmd, magic, msg->len, msg->flags, msg->origin);
	/* a mirrored message passed the master's check */
	if (msg->sid != SID_DEVICE_CONFIG && msg->origin != LINK_FROM_MASTER &&
	    !link_authenticated()) {
		G1_LOG_ERR("phone sid 0x%02x before authentication\n", msg->sid);
		link_ack(msg, FRAME_STATUS_ERR);
		return;
	}
	apps_handle(ctx, msg, cmd, magic);
}

/* ---- glasses-originated G1 packets ---- */

/*
 * The app listens to the right lens only. The slave hands its events to the master
 * (services_event_for_master()), except the status ones each lens pushes on its own link
 * and its link's own events; audio and debug stay on each lens. Some events both lenses
 * raise for one occurrence, as they keep their state in step: the master reports the first
 * of the two copies and drops the other one when it comes within EVENT_PAIR_MS.
 */
#define EVENT_PAIR_MS 1500

static struct {
	int64_t ms; /* 0: free */
	uint8_t code;
	bool from_slave;
} event_seen[6];

/* events about the state the lenses share (exit, dashboard, onboarding, wear, case ...) */
static bool event_both_lenses(uint8_t code)
{
	switch (code) {
	case 0x00: /* running app exited */
	case 0x02: /* head up */
	case 0x03: /* head down */
	case 0x06: /* worn */
	case 0x07: /* taken off */
	case 0x08: /* in the case, lid open */
	case 0x0b: /* in the case, lid closed */
	case 0x0e: /* case charging state */
	case 0x0f: /* case battery */
	case 0x10: /* onboarding */
	case 0x13:
	case 0x14:
	case 0x15:
	case 0x16:
	case 0x18: /* recording ended */
	case 0x1e: /* dashboard shown */
	case 0x1f: /* dashboard closed */
		return true;
	default:
		return false;
	}
}

/* True if the other lens's copy of this event was reported already. */
static bool event_paired(uint8_t code, bool from_slave)
{
	int64_t now = k_uptime_get();
	size_t slot = 0;

	for (size_t i = 0; i < ARRAY_SIZE(event_seen); i++) {
		if (event_seen[i].ms != 0 && now - event_seen[i].ms > EVENT_PAIR_MS) {
			event_seen[i].ms = 0;
		}
		if (event_seen[i].ms != 0 && event_seen[i].code == code &&
		    event_seen[i].from_slave != from_slave) {
			event_seen[i].ms = 0;
			return true;
		}
		if (event_seen[i].ms < event_seen[slot].ms) {
			slot = i;
		}
	}
	event_seen[slot].ms = now;
	event_seen[slot].code = code;
	event_seen[slot].from_slave = from_slave;
	return false;
}

static void event_dispatch(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	switch (pkt[0]) {
	case BLE_CMD_EVENT:
		if (len < 3) {
			return;
		}
		apps_event(ctx, pkt, len);
		break;
	case BLE_CMD_DEBUG:
		break;
	default:
		apps_event(ctx, pkt, len);
		break;
	}
}

void services_event(const uint8_t *pkt, uint16_t len)
{
	struct ble_context *ctx = &get_dashboard_state()->ble_context;

	if (len == 0 || !link_authenticated()) {
		return;
	}
	if (is_master() == 1 && pkt[0] == BLE_CMD_EVENT && len >= 3 && event_both_lenses(pkt[1]) &&
	    event_paired(pkt[1], false)) {
		return;
	}
	event_dispatch(ctx, pkt, len);
}

void services_peer_event(const uint8_t *pkt, uint16_t len)
{
	struct ble_context *ctx = &get_dashboard_state()->ble_context;

	if (len < 3 || pkt[0] != BLE_CMD_EVENT || !link_authenticated()) {
		return;
	}
	if (event_both_lenses(pkt[1]) && event_paired(pkt[1], true)) {
		G1_LOG_WRN("event 0x%02x of the slave: reported already\n", pkt[1]);
		return;
	}
	G1_LOG_WRN("event 0x%02x of the slave\n", pkt[1]);
	event_dispatch(ctx, pkt, len);
}

bool services_event_for_master(const uint8_t *pkt, uint16_t len)
{
	if (len < 3 || pkt[0] != BLE_CMD_EVENT) {
		return false;
	}
	switch (pkt[1]) {
	case 0x09: /* charging state, battery, brightness: this lens's status push */
	case 0x0a:
	case 0x12:
	case 0x11: /* this lens's phone link bound */
		return false;
	default:
		return true;
	}
}

void services_event_follow(const uint8_t *pkt, uint16_t len)
{
	event_dispatch(&get_dashboard_state()->ble_context, pkt, len);
}

void services_tick(struct ble_context *ctx)
{
	apps_tick(ctx);
}
