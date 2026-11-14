/*
 * Phone protocol: ring relay (0x91, UX_RING_DATA_RELAY_ID), what the app tells the
 * glasses about its R1 ring. RingDataPackage {1 commandId, 2 magicRandom, oneof
 * 3 RingEvent {1 ringMac (6 bytes), 2 eventId (1 BLE_ADV), 3 eventParam,
 * 4 errorCode}, 4 RingRawData}.
 *
 * The G2 answers an EVENT (command 1) with command 1, the request's magic and the
 * event's MAC, id and parameter, errorCode SUCCESS (left out, as 0 fields are),
 * whatever the event id; it answers no other command, nor a MAC longer than
 * 6 bytes, which its decoder rejects. This hardware has no ring radio: the event
 * is answered and nothing else happens.
 */
#include "comm/g2/service.h"

enum ring_cmd {
	RING_EVENT = 1,
};

#define RING_MAC_LEN 6

static void handle_ring(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			uint32_t magic)
{
	const uint8_t *ev, *mac;
	uint32_t ev_len, mac_len = 0;
	struct pb_writer w;
	size_t mark;
	uint32_t v;

	if (cmd != RING_EVENT) {
		return;
	}
	ev = pb_get_bytes(msg->payload, msg->len, 3, &ev_len);
	mac = pb_get_bytes(ev, ev_len, 1, &mac_len);
	if (mac_len > RING_MAC_LEN) {
		return;
	}
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, 3);
	if (mac_len != 0) {
		pb_put_bytes(&w, 1, mac, mac_len);
	}
	for (uint32_t num = 2; num <= 3; num++) {
		v = (uint32_t)pb_get_varint(ev, ev_len, num, 0);
		if (v != 0) {
			pb_put_varint(&w, num, v);
		}
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

G2_SERVICE_DEFINE(ring, .sid = SID_RING_2, .handle = handle_ring);
