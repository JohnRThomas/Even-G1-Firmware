/*
 * Phone transport: frame assembly, fragmentation and CRC.
 */
#include <string.h>
#include <zephyr/sys/util.h>
#include "comm/ble/frame.h"

uint16_t frame_crc16(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xffff;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)data[i] << 8;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
					     : (uint16_t)(crc << 1);
		}
	}
	return crc;
}

void frame_rx_init(struct frame_rx *rx, uint8_t *buf, uint16_t cap)
{
	rx->buf = buf;
	rx->cap = cap;
	frame_rx_reset(rx);
}

void frame_rx_reset(struct frame_rx *rx)
{
	rx->active = 0;
	rx->len = 0;
	memset(rx->seen, 0, sizeof(rx->seen));
}

/* `len` bytes of payload and its CRC (low byte first): the payload into *msg,
 * FRAME_RX_MSG if the CRC is right */
static enum frame_rx_result finish(const uint8_t *data, uint16_t len, struct frame_msg *msg)
{
	if (len < FRAME_CRC_LEN) {
		return FRAME_RX_BAD;
	}
	msg->len = len - FRAME_CRC_LEN;
	msg->payload = data;
	return (data[msg->len] | (data[msg->len + 1] << 8)) == frame_crc16(data, msg->len)
		       ? FRAME_RX_MSG
		       : FRAME_RX_BAD;
}

/*
 * As the G2's transport does it (TPL_ReceivePacket): a single frame is checked on
 * its own and leaves a message being put together alone; a fragment numbered 1
 * starts a message, and one that belongs to none is waited on when more are to
 * come and answered as lost when it is the last; a fragment received already is
 * dropped; the last fragment completes the message whatever came before it.
 */
enum frame_rx_result frame_rx_feed(struct frame_rx *rx, uint8_t tag, const uint8_t *pkt,
				   uint16_t len, int64_t now_ms, struct frame_msg *msg)
{
	uint8_t dlen, total, num, bit;

	if (len < FRAME_HDR_LEN || pkt[0] != FRAME_MAGIC) {
		return FRAME_RX_NONE;
	}
	dlen = pkt[3];
	total = pkt[4];
	num = pkt[5];
	msg->dir = pkt[1];
	msg->seq = pkt[2];
	msg->sid = pkt[6];
	msg->flags = pkt[7];
	msg->len = 0;
	msg->payload = NULL;
	if (dlen == 0) {
		/* the peer's status of a message: a message being put together is given up */
		frame_rx_reset(rx);
		return FRAME_RX_CONTROL;
	}
	if (dlen > len - FRAME_HDR_LEN || total == 0 || num == 0 || num > total) {
		return FRAME_RX_NONE;
	}
	if (total == 1) {
		return finish(pkt + FRAME_HDR_LEN, dlen, msg);
	}
	if (rx->active && now_ms - rx->last_ms > FRAME_RX_TIMEOUT_MS) {
		frame_rx_reset(rx);
	}
	if (!rx->active || rx->tag != tag || rx->dir != pkt[1] || rx->seq != pkt[2] ||
	    rx->sid != pkt[6]) {
		if (num != 1) {
			return num < total ? FRAME_RX_MORE : FRAME_RX_BAD;
		}
		frame_rx_reset(rx);
		rx->active = 1;
		rx->tag = tag;
		rx->dir = pkt[1];
		rx->seq = pkt[2];
		rx->sid = pkt[6];
		rx->flags = pkt[7];
		rx->total = total;
	} else if (total != rx->total) {
		frame_rx_reset(rx);
		return FRAME_RX_BAD;
	}
	bit = num - 1;
	if (rx->seen[bit / 8] & BIT(bit % 8)) {
		if (num < total) {
			return FRAME_RX_MORE;
		}
		frame_rx_reset(rx);
		return FRAME_RX_DROPPED;
	}
	if (rx->len + dlen > rx->cap) {
		/* too large to keep: the rest of it belongs to no message */
		frame_rx_reset(rx);
		return num < total ? FRAME_RX_MORE : FRAME_RX_BAD;
	}
	memcpy(rx->buf + rx->len, pkt + FRAME_HDR_LEN, dlen);
	rx->len += dlen;
	rx->seen[bit / 8] |= BIT(bit % 8);
	rx->last_ms = now_ms;
	if (num < total) {
		return FRAME_RX_MORE;
	}
	msg->flags = rx->flags;
	rx->active = 0; /* the buffer stays as it is until the next fragment */
	return finish(rx->buf, rx->len, msg);
}

int frame_send(frame_write_fn write, uint16_t frag_cap, uint8_t dir, uint8_t seq, uint8_t sid,
	       uint8_t flags, const uint8_t *payload, uint16_t len)
{
	uint8_t frame[FRAME_HDR_LEN + 255];
	uint16_t crc = frame_crc16(payload, len);
	uint16_t body_len = len + FRAME_CRC_LEN;
	uint16_t chunk;
	uint16_t off = 0;
	uint8_t total, num = 1;
	int err;

	if (frag_cap < FRAME_HDR_LEN + 1) {
		return -1;
	}
	chunk = frag_cap - FRAME_HDR_LEN;
	if (chunk > 255) {
		chunk = 255;
	}
	total = (uint8_t)((body_len + chunk - 1) / chunk);
	if ((body_len + chunk - 1) / chunk > 255) {
		return -1;
	}
	while (off < body_len) {
		uint16_t n = body_len - off < chunk ? body_len - off : chunk;

		frame[0] = FRAME_MAGIC;
		frame[1] = dir;
		frame[2] = seq;
		frame[3] = (uint8_t)n;
		frame[4] = total;
		frame[5] = num++;
		frame[6] = sid;
		frame[7] = flags;
		for (uint16_t i = 0; i < n; i++) {
			uint16_t at = off + i;

			if (at < len) {
				frame[FRAME_HDR_LEN + i] = payload[at];
			} else if (at == len) {
				frame[FRAME_HDR_LEN + i] = (uint8_t)crc;
			} else {
				frame[FRAME_HDR_LEN + i] = (uint8_t)(crc >> 8);
			}
		}
		err = write(frame, FRAME_HDR_LEN + n);
		if (err) {
			return err;
		}
		off += n;
	}
	return 0;
}

int frame_send_control(frame_write_fn write, uint8_t dir, uint8_t seq, uint8_t sid, uint8_t status)
{
	uint8_t frame[FRAME_HDR_LEN] = {
		FRAME_MAGIC, dir, seq, 0, 0, 0, sid, (uint8_t)FRAME_FLAGS_FROM_STATUS(status),
	};

	return write(frame, sizeof(frame));
}
