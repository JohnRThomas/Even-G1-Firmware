/*
 * Lens bus frames on the ESB link: the queue of data frames from the application core,
 * the latest acknowledgement frame, and the count of data frames that left the queue
 * (lens_link.h).
 *
 * The IPC thread is the only producer (ring_tail, the acknowledgement buffers, refused);
 * the radio side (timeslot callback and ESB event interrupt) is the only consumer
 * (ring_head, ring_load, delivered). The consumer runs at a higher priority than the
 * producer and never waits for it, so the producer publishes an entry only after it is
 * complete and the acknowledgement through a second buffer.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>

#include "net_common.h"
#include "lens_link.h"
#include "main.h"

struct ring_entry {
	uint8_t len;
	uint8_t born; /* timeslot number when queued */
	uint8_t data[CONFIG_ESB_MAX_PAYLOAD_LENGTH];
};

#define ACK_MAX 32

static struct net_ctx *ll_ctx;
static struct ipc_ep ll_ep;

static struct ring_entry ring[LENS_LINK_SLOTS];
static volatile uint8_t ring_tail; /* producer: next free entry */
static volatile uint8_t ring_head; /* consumer: oldest entry not delivered */
static uint8_t ring_load;          /* consumer: next entry not loaded in this timeslot */

static uint8_t ack_buf[2][ACK_MAX];
static uint8_t ack_len[2];
static volatile uint8_t ack_idx; /* buffer holding the latest acknowledgement */
static volatile uint8_t ack_gen; /* bumped by every new acknowledgement */
static uint8_t ack_done_gen;     /* generation the radio delivered last */
static uint8_t ack_loaded;       /* an acknowledgement is in the ESB TX FIFO ... */
static uint8_t ack_loaded_gen;   /* ... of this generation */

static volatile uint8_t slot_no;
static volatile uint8_t delivered; /* consumer: data frames delivered or expired */
static volatile uint8_t refused;   /* producer: data frames refused, ring full */
static uint8_t reported;           /* ESB thread: count last reported */

uint8_t lens_link_frame_len(const uint8_t *data, uint32_t len)
{
	if (len < LENS_LINK_HDR_MIN || data[0] != LENS_LINK_MAGIC || data[2] < LENS_LINK_HDR_MIN ||
	    data[2] > len) {
		return 0;
	}
	return data[2];
}

static int ll_ipc_recv(struct net_ctx *ctx, const uint8_t *data, size_t len)
{
	struct ring_entry *e;
	uint8_t i;

	if (net_mode_get() == 1 || len > CONFIG_ESB_MAX_PAYLOAD_LENGTH ||
	    lens_link_frame_len(data, len) != len) {
		return 0;
	}
	switch (data[1] & LENS_LINK_KIND_MASK) {
	case LENS_LINK_KIND_ACK:
		if (len > ACK_MAX) {
			return 0;
		}
		i = ack_idx ^ 1;
		memcpy(ack_buf[i], data, len);
		ack_len[i] = len;
		barrier_dmem_fence_full();
		ack_idx = i;
		barrier_dmem_fence_full();
		ack_gen++;
		break;
	case LENS_LINK_KIND_DATA:
		if ((uint8_t)(ring_tail - ring_head) >= LENS_LINK_SLOTS) {
			refused++;
			esb_thread_wake();
			return 0;
		}
		e = &ring[ring_tail % LENS_LINK_SLOTS];
		memcpy(e->data, data, len);
		e->len = len;
		e->born = slot_no;
		barrier_dmem_fence_full();
		ring_tail++;
		break;
	default:
		break;
	}
	return 0;
}

void lens_link_init(struct net_ctx *ctx)
{
	ll_ctx = ctx;
	ll_ep.id = LENS_LINK_EP_ID;
	ll_ep.name = "cpunet-lbus";
	ll_ep.cb = ll_ipc_recv;
	ctx->ipc.reg(&ll_ep);
}

void lens_link_slot_start(void)
{
	slot_no++;
	while (ring_head != ring_tail &&
	       (uint8_t)(slot_no - ring[ring_head % LENS_LINK_SLOTS].born) > LENS_LINK_TTL_SLOTS) {
		ring_head++;
		delivered++;
	}
	ring_load = ring_head;
	ack_loaded = 0;
}

uint8_t lens_link_load(uint8_t *data, uint8_t *len, uint8_t *tag, bool mark_more)
{
	const struct ring_entry *e;
	uint8_t gen, i;

	if (ring_load != ring_tail) {
		e = &ring[ring_load % LENS_LINK_SLOTS];
		memcpy(data, e->data, e->len);
		*len = e->len;
		*tag = ring_load++;
		if (mark_more && ring_load != ring_tail) {
			data[1] |= LENS_LINK_F_MORE;
		}
		return LENS_LINK_KIND_DATA;
	}
	gen = ack_gen;
	if (gen == ack_done_gen || (ack_loaded && ack_loaded_gen == gen)) {
		return 0;
	}
	i = ack_idx;
	memcpy(data, ack_buf[i], ack_len[i]);
	*len = ack_len[i];
	*tag = gen;
	ack_loaded = 1;
	ack_loaded_gen = gen;
	return LENS_LINK_KIND_ACK;
}

void lens_link_unload(uint8_t kind, uint8_t tag)
{
	if (kind == LENS_LINK_KIND_DATA) {
		if ((uint8_t)(tag + 1) == ring_load) {
			ring_load = tag;
		}
	} else if (kind == LENS_LINK_KIND_ACK && ack_loaded && ack_loaded_gen == tag) {
		ack_loaded = 0;
	}
}

void lens_link_resolved(uint8_t kind, uint8_t tag, bool delivered_now)
{
	if (kind == LENS_LINK_KIND_DATA) {
		/* frames leave the ESB FIFO in the order they were loaded, the ring's order */
		if (delivered_now && tag == ring_head) {
			ring_head++;
			delivered++;
			if ((uint8_t)(ring_load - ring_head) > LENS_LINK_SLOTS) {
				ring_load = ring_head;
			}
		}
	} else if (kind == LENS_LINK_KIND_ACK) {
		if (delivered_now) {
			ack_done_gen = tag;
		}
		if (ack_loaded && ack_loaded_gen == tag) {
			ack_loaded = 0;
		}
	}
}

bool lens_link_report_due(void)
{
	return (uint8_t)(delivered + refused) != reported;
}

void lens_link_report(void)
{
	uint8_t done = delivered + refused;
	uint8_t buf[3] = {LENS_LINK_EP_ID, LENS_LINK_STATUS, done};

	if (ll_ctx == NULL || done == reported) {
		return;
	}
	if (ll_ctx->ipc.send(buf, sizeof(buf)) > 0) {
		reported = done;
	}
}
