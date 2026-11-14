/*
 * Phone protocol: quicklist (0x0C) on the G1 quick note slots.
 */
#include <string.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

#define G1_NOTE_SLOTS 4

static void send_note(struct ble_context *ctx, uint8_t slot, const char *title, bool present)
{
	uint8_t tl = (uint8_t)strlen(title);
	uint16_t n;

	if (tl > 0x28) {
		tl = 0x28;
	}
	put_chunk_hdr(BLE_CMD_QUICK_NOTE_CONTROL, 3, 1, 1);
	pkt[9] = slot + 1;
	pkt[10] = present ? 1 : 0;
	pkt[11] = tl;
	memcpy(&pkt[12], title, tl);
	n = 12 + tl;
	pkt[n++] = 0; /* text length */
	pkt[n++] = 0;
	set_pkt_len(n);
	g1_send(ctx, n);
}

static void handle_quicklist(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;
	char title[0x29];

	switch (cmd) {
	case 2: {
		/* MULT_ITEMS {1 dataType (1 FULL, 2 ADD, 3 MODIFY, 4 DELETE), 2 total, 3 rep item{2
		 * index, 5 title}} */
		struct pb_reader r;
		struct pb_field f;
		uint32_t type;
		uint8_t used = 0;

		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		type = (uint32_t)pb_get_varint(sub, sub_len, 1, 1);
		pb_reader_init(&r, sub, sub_len);
		while (sub != NULL && pb_next(&r, &f)) {
			uint32_t idx;

			if (f.num != 3 || f.wire != PB_WIRE_BYTES) {
				continue;
			}
			idx = (uint32_t)pb_get_varint(f.data, f.len, 2, used);
			if (idx >= G1_NOTE_SLOTS) {
				continue;
			}
			pb_get_string(f.data, f.len, 5, title, sizeof(title));
			send_note(ctx, (uint8_t)idx, title, type != 4);
			if (idx + 1 > used) {
				used = idx + 1;
			}
		}
		if (type == 1) {
			for (uint8_t i = used; i < G1_NOTE_SLOTS; i++) {
				send_note(ctx, i, "", false);
			}
		}
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 4);
		pb_put_varint(&w, 1, type);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	}
	case 1: {
		/* one item */
		uint32_t idx;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		idx = (uint32_t)pb_get_varint(sub, sub_len, 2, 0);
		if (idx < G1_NOTE_SLOTS) {
			pb_get_string(sub, sub_len, 5, title, sizeof(title));
			send_note(ctx, (uint8_t)idx, title, true);
		}
		reply_sub(msg, cmd, magic, 3, NULL, 0);
		break;
	}
	default:
		reply_sub(msg, cmd, magic, 5, NULL, 0);
		break;
	}
}

G2_SERVICE_DEFINE(quicklist, .sid = SID_QUICKLIST, .handle = handle_quicklist);
