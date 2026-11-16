/*
 * Phone transport: 0xAA frames carrying one service message, fragmented
 * to the link's payload size and protected by a CRC-16 over the whole payload.
 *
 *   [0] 0xAA  [1] direction  [2] sequence  [3] fragment data length
 *   [4] fragment count  [5] fragment number (1-based)  [6] service id  [7] flags
 *   [8..] fragment data; the last fragment ends with the CRC (little-endian)
 *
 * Direction 0x21 is phone -> glasses, 0x12 glasses -> phone. A frame with a
 * zero data length is a control frame (an acknowledgement, status in the flags).
 */
#ifndef FRAME_H_
#define FRAME_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define FRAME_MAGIC          0xaa
#define FRAME_DIR_TO_GLASSES 0x21
#define FRAME_DIR_TO_PHONE   0x12
#define FRAME_HDR_LEN        8
#define FRAME_CRC_LEN        2

/* flags byte (header byte 7) */
#define FRAME_FLAG_NOTIFY          0x01 /* glasses -> phone: unsolicited push */
#define FRAME_FLAG_RESP_REQUESTED  0x01
#define FRAME_FLAG_STATUS_SHIFT    1
#define FRAME_FLAG_STATUS_MASK     0x1e
#define FRAME_FLAG_SYNC            0x20
#define FRAME_STATUS(flags)        (((flags) & FRAME_FLAG_STATUS_MASK) >> FRAME_FLAG_STATUS_SHIFT)
#define FRAME_FLAGS_FROM_STATUS(s) (((s) << FRAME_FLAG_STATUS_SHIFT) & FRAME_FLAG_STATUS_MASK)

/* status values carried in a control frame (eErrorCode) */
#define FRAME_STATUS_OK      0
#define FRAME_STATUS_ERR     1 /* CRC: the message was not received, send it again */
#define FRAME_STATUS_TIMEOUT 3 /* a fragment did not come in time */

/* largest reassembled payload accepted from the phone: a news article as a G2 takes it
 * (7049 bytes of content, 127 each of title and source: about 7350). Bitmaps for the
 * display are sent through the file service in 4 KiB chunks, everything else is far
 * smaller. */
#define FRAME_PAYLOAD_MAX   7400
/* a partially received message is given up this long after its last fragment */
#define FRAME_RX_TIMEOUT_MS 1500

struct frame_msg {
	uint8_t dir;
	uint8_t seq;
	uint8_t sid;
	uint8_t flags;
	uint16_t len;          /* payload length without the CRC */
	const uint8_t *payload;
};

/*
 * Reassembly of fragmented messages, up to FRAME_RX_CONTEXTS at a time as on a G2, each keyed
 * on the link it comes from (`tag`), direction, sequence byte and service id. The fragments'
 * data is appended in the order it arrives; the CRC of the whole tells a message put together
 * wrongly. A message's buffer comes from the heap when its first fragment arrives.
 */
#define FRAME_RX_CONTEXTS 4

struct frame_rx_ctx {
	uint8_t active;
	uint8_t tag;
	uint8_t dir;
	uint8_t seq;
	uint8_t sid;
	uint8_t total;
	uint8_t seen[32];      /* bitmap of the fragment numbers received */
	uint16_t len;
	uint16_t cap;
	int64_t last_ms;
	uint8_t *buf;          /* reassembly buffer of `cap` bytes */
};

struct frame_rx {
	struct frame_rx_ctx ctx[FRAME_RX_CONTEXTS];
	uint8_t *done;         /* the buffer of the message returned last */
};

enum frame_rx_result {
	FRAME_RX_NONE = 0, /* not a frame of this layer */
	FRAME_RX_MORE,     /* a fragment of the message (seq, sid) in *msg: the next one is due */
	FRAME_RX_MSG,      /* *msg holds a complete message with a good CRC */
	FRAME_RX_CONTROL,  /* *msg holds a header-only control frame */
	FRAME_RX_BAD,      /* the message (seq, sid) in *msg is lost: CRC wrong, or no start */
	FRAME_RX_DROPPED,  /* the last fragment again: dropped */
};

/* CRC-16/CCITT-FALSE: polynomial 0x1021, initial value 0xffff, no final xor. */
uint16_t frame_crc16(const uint8_t *data, size_t len);

/* Gives up every message being put together (a zeroed frame_rx is a reset one). */
void frame_rx_reset(struct frame_rx *rx);
/*
 * Feeds one packet received on the link `tag`, whose fragments carry at most `frag_max`
 * bytes; `now_ms` drives the reassembly timeout. The payload of a complete message is valid
 * as long as `pkt` is and until the next call.
 */
enum frame_rx_result frame_rx_feed(struct frame_rx *rx, uint8_t tag, const uint8_t *pkt,
				   uint16_t len, uint16_t frag_max, int64_t now_ms,
				   struct frame_msg *msg);

typedef int (*frame_write_fn)(const uint8_t *data, uint16_t len);

/*
 * Sends one message as a sequence of frames of at most `frag_cap` bytes each
 * (header included). Returns 0 or the first error from `write`.
 */
int frame_send(frame_write_fn write, uint16_t frag_cap, uint8_t dir, uint8_t seq, uint8_t sid,
	       uint8_t flags, const uint8_t *payload, uint16_t len);

/* Sends a header-only control frame carrying `status`. */
int frame_send_control(frame_write_fn write, uint8_t dir, uint8_t seq, uint8_t sid, uint8_t status);

#endif /* FRAME_H_ */
