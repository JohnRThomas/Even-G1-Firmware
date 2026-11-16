/*
 * Phone protocol: service handlers.
 *
 * Every message is a protobuf whose first two fields are the command id (1)
 * and a request id (2, "magic") that the reply echoes. The services
 * themselves are comm/g2/svc_*.c; here are the reply helpers they share, the
 * dispatch to them, which messages are dropped before it and which ones the left
 * lens mirrors, and the routing of the glasses' own events.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include "system/logging.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/internal.h"
#include "comm/ble/report.h"
#include "comm/ble/ble.h"
#include "main.h"
#include "system/monitor.h"
#include "system/system_state.h"
#include "services/production_test/production_test.h"
#include "services/storage/settings_records.h"
#include "ui/screens/dashboard.h"

static uint8_t tx_payload[TX_PAYLOAD_MAX];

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

/* the raw update and file engines (0xC0..0xC7) */
static bool sid_is_engine(uint8_t sid)
{
	return sid >= SID_OTA_CMD && sid <= SID_FILE_EXPORT_DATA;
}

/*
 * What a G2 does with a message of the phone before any service sees it (G2 firmware
 * 2.3.0.24, TPL_ReceivePacket 0x4cf470, the receive thread 0x486dd0, find_ui_DataHandler_by_id
 * 0x44407c): with flag bit 5 clear it stays on the lens that received it, where only device
 * config and the update and file engines are served; with bit 5 set it goes to the service
 * table of both lenses, which has no entry for the engines. Whatever falls through is dropped
 * without an answer, and so is a service's message that does not decode (every service but
 * the engines takes a protobuf). The left lens has no way to hand a message on to the right
 * one: of the services of the table it serves device config only.
 */
static bool services_dropped(const struct link_msg *msg)
{
	if (sid_is_engine(msg->sid)) {
		/* the file engine is not listened to during an update (link_updating()) */
		return (msg->flags & FRAME_FLAG_SYNC) != 0 ||
		       (link_updating() && msg->sid >= SID_FILE_CMD);
	}
	if (!pb_valid(msg->payload, msg->len)) {
		return true;
	}
	if (msg->sid == SID_DEVICE_CONFIG) {
		return false;
	}
	return !(msg->flags & FRAME_FLAG_SYNC) || is_master() != 1;
}

bool services_mirrored(const struct link_msg *msg)
{
	uint32_t cmd = (uint32_t)pb_get_varint(msg->payload, msg->len, 1, 0);

	if (services_dropped(msg)) {
		return false;
	}
	switch (msg->sid) {
	case SID_DEVICE_CONFIG:
		/* flag bit 5 runs a command on both lenses (the time, a restart, the factory
		 * reset); AUTH (4) and HEARTBEAT (14) are each link's own, whatever the flag */
		return (msg->flags & FRAME_FLAG_SYNC) && cmd != 4 && cmd != 14;
	case SID_CASE:
	case SID_APP_SYNC:
	/* the watchface layout file is the master's to take; it copies the file to the slave
	 * itself (comm/g2/svc_dashboard_ext.c) */
	case SID_DASHBOARD_EXT:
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
		/* settings too, reads included: each lens tells a repeated message by the
		 * one before it (svc_settings.c) */
		return true;
	}
}

/*
 * The one message of the app that is larger than a block of the file service is a news
 * article: its content comes with up to 7000 bytes (a G2 takes 7049), of which the news
 * widget keeps the first NEWS_BODY_MAX - 1. Such a field is cut to what is kept when the
 * message is queued (services_trim()), so that neither the queues of this lens nor the way
 * to the left one have to carry the rest: the handlers of both lenses see the cut message,
 * and store what they would have stored of the whole one.
 */
static const struct {
	uint8_t sid;
	uint8_t cmd;     /* the message's field 1 */
	uint8_t path[2]; /* the member of the message, and the field in it */
	uint16_t keep;   /* bytes of that field a handler reads */
} trims[] = {
	/* dashboard, APP_SEND_NEWS_DATA: AppSendNewsData.content (svc_dashboard.c
	 * store_news()) */
	{SID_DASHBOARD, 9, {11, 9}, NEWS_BODY_MAX - 1},
};

/* Copies a message with its first bytes field path[0] cut to `keep` bytes, or with depth 2
 * the field path[1] of the sub-message path[0]. */
static void put_cut(struct pb_writer *w, const uint8_t *msg, size_t len, const uint8_t *path,
		    int depth, size_t keep)
{
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *at;
	bool done = false;
	size_t mark;

	pb_reader_init(&r, msg, len);
	for (at = r.p; pb_next(&r, &f); at = r.p) {
		if (done || f.num != path[0] || f.wire != PB_WIRE_BYTES) {
			pb_put_raw(w, at, r.p - at);
			continue;
		}
		done = true;
		if (depth == 1) {
			pb_put_bytes(w, f.num, f.data, MIN(f.len, keep));
		} else {
			mark = pb_sub_begin(w, f.num);
			put_cut(w, f.data, f.len, path + 1, depth - 1, keep);
			pb_sub_end(w, mark);
		}
	}
}

size_t services_trim(uint8_t sid, const uint8_t *payload, size_t len, uint8_t *out)
{
	struct pb_writer w;
	struct pb_field f;
	size_t room;

	for (size_t i = 0; i < ARRAY_SIZE(trims); i++) {
		if (trims[i].sid != sid || !pb_valid(payload, len) ||
		    pb_get_varint(payload, len, 1, 0) != trims[i].cmd ||
		    !pb_find(payload, len, trims[i].path[0], &f) || f.wire != PB_WIRE_BYTES ||
		    !pb_valid(f.data, f.len) || !pb_find(f.data, f.len, trims[i].path[1], &f) ||
		    f.wire != PB_WIRE_BYTES || f.len <= trims[i].keep) {
			continue;
		}
		/* the length fields may get shorter too; one byte more for the writer, which
		 * reserves two for a sub-message's length before it knows it */
		room = len - (f.len - trims[i].keep) + 1;
		if (out == NULL) {
			return room;
		}
		pb_writer_init(&w, out, room);
		put_cut(&w, payload, len, trims[i].path, 2, trims[i].keep);
		return w.err ? 0 : w.len;
	}
	if (out != NULL) {
		memcpy(out, payload, len);
	}
	return len;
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
	/* a mirrored message passed the master's checks. As on a G2, a request is served
	 * whether the phone has sent its AUTH or not (APP_BleEusWriteCb 0x4d6938 hands every
	 * write to the transport, and nothing on the way to a service reads the flag AUTH
	 * sets); only what the glasses send on their own waits for it. */
	if (msg->origin != LINK_FROM_MASTER && services_dropped(msg)) {
		G1_LOG_WRN("phone sid 0x%02x flags 0x%02x: dropped\n", msg->sid, msg->flags);
		return;
	}
	apps_handle(ctx, msg, cmd, magic);
}

/* ---- the glasses' report packets (report.h) ---- */

/*
 * The app listens to the right lens only. The slave hands its events to the master
 * (services_event_for_master()), except the status ones each lens pushes on its own link
 * and its link's own events; audio stays on each lens. Some events both lenses
 * raise for one occurrence, as they keep their state in step: the master reports the first
 * of the two copies and drops the other one when it comes within EVENT_PAIR_MS.
 */
#define EVENT_PAIR_MS 1500

static struct {
	int64_t ms; /* 0: free */
	uint8_t code;
	bool from_slave;
} event_seen[6];

/* events about the state the lenses share (exit, dashboard, wear, case ...) */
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
	case 0x18: /* long press released (a hub page's key, ui/hub) */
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
	case REPORT_EVENT:
		if (len < 3) {
			return;
		}
		apps_event(ctx, pkt, len);
		break;
	default:
		apps_event(ctx, pkt, len);
		break;
	}
}

/* Even AI's start on the glasses is heard without the phone too: its page then shows the
 * notice a G2 shows (svc_even_ai.c wake(); the page logic's WAKE_UP 0x4f935a) */
static bool event_without_phone(const uint8_t *pkt, uint16_t len)
{
	return len >= 2 && pkt[0] == REPORT_EVENT &&
	       pkt[1] == (REPORT_EVENT_MENU_START | SID_EVEN_AI);
}

void services_event(const uint8_t *pkt, uint16_t len)
{
	struct ble_context *ctx = &get_dashboard_state()->ble_context;

	if (len == 0 || (!link_authenticated() && !event_without_phone(pkt, len))) {
		return;
	}
	if (is_master() == 1 && pkt[0] == REPORT_EVENT && len >= 3 && event_both_lenses(pkt[1]) &&
	    event_paired(pkt[1], false)) {
		return;
	}
	event_dispatch(ctx, pkt, len);
}

void services_peer_event(const uint8_t *pkt, uint16_t len)
{
	struct ble_context *ctx = &get_dashboard_state()->ble_context;

	if (len < 3 || pkt[0] != REPORT_EVENT || !link_authenticated()) {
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
	if (len < 3 || pkt[0] != REPORT_EVENT) {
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
