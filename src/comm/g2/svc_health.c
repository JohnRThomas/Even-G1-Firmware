/*
 * Phone protocol: health (0x0E), the day's numbers the app has from the phone and
 * the ring. HealthDataPackage {1 commandId, 2 magicRandom, oneof 3 singleData,
 * 4 multData, 5 singleHighlight, 6 multHighlight}: command n carries field n + 2.
 *
 * The G2 keeps each message for its health page and widget and answers it with the
 * command, the magic and, in field n + 2, what its encoder copies back
 * (APP_PbTxEncodeHealth*): the HealthSingleData of SINGLE_DATA {1 dataType, 2 goal,
 * 3 value, 4 avgValue, 5 duration, 7 trend}, only the dataType of MULT_DATA and of
 * SINGLE_HIGHLIGHT, the dataType and errorCode of each highlight of MULT_HIGHLIGHT;
 * its own errorCode SUCCESS, and like every 0 field left out. Any other command is
 * not answered. This firmware has no health page and its dashboard no health pane:
 * the numbers are answered and not kept.
 */
#include <zephyr/sys/util.h>
#include "comm/g2/service.h"

/* eHealthCommandId */
enum health_cmd {
	HEALTH_SINGLE_DATA = 1,
	HEALTH_MULT_DATA = 2,
	HEALTH_SINGLE_HIGHLIGHT = 3,
	HEALTH_MULT_HIGHLIGHT = 4,
};

/* the fields of the request's sub-message copied into the answer (bit n: field n) */
static const uint8_t echo_fields[] = {
	[HEALTH_SINGLE_DATA] = BIT(1) | BIT(2) | BIT(3) | BIT(4) | BIT(5) | BIT(7),
	[HEALTH_MULT_DATA] = BIT(1),
	[HEALTH_SINGLE_HIGHLIGHT] = BIT(1),
	[HEALTH_MULT_HIGHLIGHT] = BIT(1), /* the highlights, each copied with HIGHLIGHT_FIELDS */
};

/* HealthSingleHighlight {1 dataType, 3 errorCode}; not its text */
#define HIGHLIGHT_FIELDS (BIT(1) | BIT(3))

/*
 * Copies the fields of `in` named in `mask`, numbers that are 0 left out; a
 * sub-message among them is copied with the fields named in `sub_mask`, and none
 * below that.
 */
static void copy_fields(struct pb_writer *w, const uint8_t *in, uint32_t len, uint32_t mask,
			uint32_t sub_mask)
{
	struct pb_reader r;
	struct pb_field f;
	size_t mark;

	if (in == NULL) {
		return;
	}
	pb_reader_init(&r, in, len);
	while (pb_next(&r, &f)) {
		if (f.num >= 32 || !(mask & BIT(f.num))) {
			continue;
		}
		if (f.wire == PB_WIRE_VARINT && f.varint != 0) {
			pb_put_varint(w, f.num, f.varint);
		} else if (f.wire == PB_WIRE_FIXED32 && f.varint != 0) {
			pb_put_fixed32(w, f.num, (uint32_t)f.varint);
		} else if (f.wire == PB_WIRE_BYTES && sub_mask != 0) {
			mark = pb_sub_begin(w, f.num);
			copy_fields(w, f.data, f.len, sub_mask, 0);
			pb_sub_end(w, mark);
		}
	}
}

static void handle_health(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			  uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	struct pb_writer w;
	size_t mark;

	if (cmd == 0 || cmd >= ARRAY_SIZE(echo_fields)) {
		return;
	}
	sub = pb_get_bytes(msg->payload, msg->len, cmd + 2, &sub_len);
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, cmd + 2);
	copy_fields(&w, sub, sub_len, echo_fields[cmd],
		    cmd == HEALTH_MULT_HIGHLIGHT ? HIGHLIGHT_FIELDS : 0);
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

G2_SERVICE_DEFINE(health, .sid = SID_HEALTH, .handle = handle_health);
