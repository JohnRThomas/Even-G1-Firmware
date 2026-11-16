/*
 * Lens bus (lens_bus.h): messages cut into frames that fit an ESB payload, sent with a
 * go-back-N window and cumulative acknowledgements, and put together again on the other
 * lens. The same code runs on both lenses and in both directions; the network core
 * (net_core/src/lens_link.c) queues the frames and carries them over the ESB link after
 * the sync or status packet of each timeslot.
 *
 * Frame, at most LB_FRAME_MAX bytes (one ESB payload):
 *   [0]     LB_MAGIC: no sync, status or idle packet starts with it
 *   [1]     flags: kind (bits 0-1: 1 data, 2 acknowledgement), FIRST, LAST, SYNC, MORE
 *           (bit 4, set by the network core)
 *   [2]     frame length
 *   [3..4]  session: the sender's stream, random, drawn when it first sends
 *   [5]     seq: data frame number
 *   [6]     base: the oldest data frame the sender still holds; a receiver behind it skips
 *           to it (the sender gave a message up)
 *   [7..8]  ack session: the stream acknowledged (0: none received yet)
 *   [9]     ack: the next data frame expected of that stream
 *   first frame of a message: [10] type, [11..12] length, [13..16] CRC-32 of type and
 *   message; then the data.
 *
 * Every frame acknowledges; an acknowledgement-only frame is sent after frames arrived.
 * A receiver accepts only the next frame in order and drops the others (they come again).
 * The sender resends from its oldest unacknowledged frame after LB_RTO_MS, and gives the
 * oldest message up after LB_STALL_MS without progress (LB_STALL_DOWN_MS while the other
 * lens has not been heard since the last give-up).
 *
 * Flow control: the network core keeps LB_NET_SLOTS data frames until the radio has
 * delivered them and reports how many have left its queue; no more than that are handed
 * to it. Memory, all from the kernel heap but the thread's stack (the C library's malloc
 * gets what static data leaves of the RAM, and the firmware needs nearly all of it): at
 * most LB_TXQ_MAX messages and LB_TXQ_BYTES bytes queued, the message being put together,
 * LB_RXQ_LEN received frames waiting for the thread.
 *
 * The queue is short, and a sender it refuses (-EAGAIN) keeps its message and sends it
 * later: the hub's replication on its own timer, the phone link's mirror (ble_link.c) when
 * the room callback tells that a message has left the queue. A burst of mirrored phone
 * messages waits there, in order; so that it cannot keep the others out of the queue in
 * the meantime, a mirrored phone message is taken only while LB_TXQ_SPARE places and
 * LB_TXQ_SPARE_BYTES bytes stay free for them.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include "comm/esb/lens_bus.h"
#include "comm/ipc/ipc_host.h"
#include "system/glasses_state.h"
#include "system/logging.h"

#define LB_EP_ID     9    /* IPC endpoint id, both directions (LENS_LINK_EP_ID) */
#define LB_MAGIC     0xc5 /* LENS_LINK_MAGIC */
#define LB_STATUS    0x00 /* network core report: [LB_STATUS, frames that left its queue] */
#define LB_TYPE_MAX  15
#define LB_KIND_MASK 0x03
#define LB_KIND_DATA 1
#define LB_KIND_ACK  2
#define LB_F_FIRST   BIT(2)
#define LB_F_LAST    BIT(3)
#define LB_F_SYNC    BIT(5) /* the session has not been acknowledged yet */

#define LB_FRAME_MAX  251 /* CONFIG_ESB_MAX_PAYLOAD_LENGTH of the network core */
#define LB_HDR_LEN    10
#define LB_FIRST_LEN  7
#define LB_DATA_FIRST (LB_FRAME_MAX - LB_HDR_LEN - LB_FIRST_LEN)
#define LB_DATA_NEXT  (LB_FRAME_MAX - LB_HDR_LEN)

#define LB_NET_SLOTS     4 /* LENS_LINK_SLOTS */
#define LB_WINDOW        8
#define LB_TXQ_MAX       8
/* the largest message and 2 KB: two blocks of the file service (4.2 KB) fit as well */
#define LB_TXQ_BYTES     (LENS_BUS_MSG_MAX + 2048)
/* what LENS_BUS_PHONE_MSG leaves free of the queue */
#define LB_TXQ_SPARE       2
#define LB_TXQ_SPARE_BYTES 512
#define LB_RXQ_LEN       6
#define LB_TICK_MS       20
#define LB_RTO_MS        300
#define LB_STALL_MS      2000
#define LB_STALL_DOWN_MS 500

#define LB_STACK_SIZE 2048 /* the receive callbacks run on it (hub operations) */
#define LB_PRIORITY   (-11)

struct lb_msg {
	int64_t queued_ms;
	uint32_t crc;
	uint16_t len;
	uint8_t type;
	uint8_t nfrags;
	uint8_t assigned; /* frames given a number so far */
	uint8_t first_seq;
	uint8_t data[];
};

struct lb_rx_item {
	uint8_t len;
	uint8_t data[LB_FRAME_MAX];
};

static K_THREAD_STACK_DEFINE(lb_stack, LB_STACK_SIZE);
static struct k_thread lb_thread_data;
static K_SEM_DEFINE(lb_wake, 0, 1);
static struct k_msgq lb_rxq;
static struct ipc_ep_cfg lb_ep;
static bool lb_running;
static lens_bus_rx_t lb_cb[LB_TYPE_MAX + 1];

/* messages waiting, oldest first; filled by lens_bus_send(), emptied by the thread */
static struct lb_msg *txq[LB_TXQ_MAX];
static uint8_t txq_head;
static uint8_t txq_count;
static size_t txq_bytes;
/* a message was refused for want of room: the room callback is due when one leaves */
static bool txq_refused;
static struct k_spinlock txq_lock;
static void (*room_cb)(void);

static struct {
	uint16_t session;
	bool synced;            /* the other lens acknowledged this session */
	uint8_t base;           /* oldest frame not acknowledged */
	uint8_t top;            /* next frame number to give out */
	uint8_t next;           /* next frame to send, base..top */
	uint8_t handed;         /* data frames handed to the network core */
	volatile uint8_t net_done; /* ... that left its queue, as it reported */
	int64_t base_sent_ms;   /* when the frame at base was handed over last */
	int64_t progress_ms;    /* when the oldest message last made progress */
	const struct lb_msg *stall_msg; /* the message progress_ms is about */
	volatile bool down;     /* gave a message up, the other lens not heard since */
} tx;

static struct {
	uint16_t session; /* the other lens's stream */
	uint8_t next;     /* next frame expected */
	bool ack_due;
	bool active;      /* a message is being put together */
	uint8_t type;
	uint16_t total;
	uint16_t got;
	uint32_t crc;
	uint8_t *buf;     /* total bytes, while active */
} rx;

static uint8_t frags_for(size_t len)
{
	if (len <= LB_DATA_FIRST) {
		return 1;
	}
	return 1 + DIV_ROUND_UP(len - LB_DATA_FIRST, LB_DATA_NEXT);
}

static struct lb_msg *msg_at(uint8_t i)
{
	return txq[(txq_head + i) % LB_TXQ_MAX];
}

static uint8_t queued(void)
{
	k_spinlock_key_t key = k_spin_lock(&txq_lock);
	uint8_t n = txq_count;

	k_spin_unlock(&txq_lock, key);
	return n;
}

static void pop_head(void)
{
	struct lb_msg *m;
	bool refused;
	k_spinlock_key_t key = k_spin_lock(&txq_lock);

	m = txq[txq_head];
	txq[txq_head] = NULL;
	txq_head = (txq_head + 1) % LB_TXQ_MAX;
	txq_count--;
	txq_bytes -= m->len;
	refused = txq_refused;
	txq_refused = false;
	k_spin_unlock(&txq_lock, key);
	k_free(m);
	if (refused && room_cb != NULL) {
		room_cb();
	}
}

/* Notes that a message found no room, if one is queued whose leaving will make some. */
static int refuse(void)
{
	k_spinlock_key_t key = k_spin_lock(&txq_lock);
	bool queued_any = txq_count != 0;

	txq_refused = txq_refused || queued_any;
	k_spin_unlock(&txq_lock, key);
	return queued_any ? -EAGAIN : -ENOMEM;
}

int lens_bus_send(enum lens_bus_type type, const void *hdr, size_t hdr_len, const void *data,
		  size_t len)
{
	size_t total = hdr_len + len;
	uint8_t t = (uint8_t)type;
	uint8_t max_count = LB_TXQ_MAX;
	size_t max_bytes = LB_TXQ_BYTES;
	struct lb_msg *m;
	k_spinlock_key_t key;

	if (type < 1 || type > LB_TYPE_MAX) {
		return -EINVAL;
	}
	if (total == 0 || total > LENS_BUS_MSG_MAX || (hdr_len && hdr == NULL) ||
	    (len && data == NULL)) {
		return -EMSGSIZE;
	}
	if (!lb_running) {
		return -ENODEV;
	}
	if (type == LENS_BUS_PHONE_MSG) {
		max_count -= LB_TXQ_SPARE;
		max_bytes -= LB_TXQ_SPARE_BYTES;
	}
	/* a look before the copy is made: a full queue is the usual answer during a burst */
	key = k_spin_lock(&txq_lock);
	if (txq_count >= max_count || txq_bytes + total > max_bytes) {
		txq_refused = true;
		k_spin_unlock(&txq_lock, key);
		return -EAGAIN;
	}
	k_spin_unlock(&txq_lock, key);
	m = k_malloc(sizeof(*m) + total);
	if (m == NULL) {
		/* the heap is short while messages wait here and at their senders: room
		 * comes as they leave */
		return refuse();
	}
	if (hdr_len) {
		memcpy(m->data, hdr, hdr_len);
	}
	if (len) {
		memcpy(m->data + hdr_len, data, len);
	}
	m->type = t;
	m->len = (uint16_t)total;
	m->crc = crc32_ieee_update(crc32_ieee(&t, 1), m->data, total);
	m->nfrags = frags_for(total);
	m->assigned = 0;
	m->first_seq = 0;
	m->queued_ms = k_uptime_get();

	key = k_spin_lock(&txq_lock);
	if (txq_count >= max_count || txq_bytes + total > max_bytes) {
		txq_refused = true;
		k_spin_unlock(&txq_lock, key);
		k_free(m);
		return -EAGAIN;
	}
	txq[(txq_head + txq_count) % LB_TXQ_MAX] = m;
	txq_count++;
	txq_bytes += total;
	k_spin_unlock(&txq_lock, key);
	k_sem_give(&lb_wake);
	return 0;
}

void lens_bus_on_room(void (*cb)(void))
{
	room_cb = cb;
}

bool lens_bus_peer_down(void)
{
	return tx.down;
}

void lens_bus_register(enum lens_bus_type type, lens_bus_rx_t cb)
{
	if (type >= 1 && type <= LB_TYPE_MAX) {
		lb_cb[type] = cb;
	}
}

/* ---- frames ---- */

static void put_hdr(uint8_t *f, uint8_t flags, uint8_t flen, uint8_t seq)
{
	f[0] = LB_MAGIC;
	f[1] = flags;
	f[2] = flen;
	sys_put_le16(tx.session, &f[3]);
	f[5] = seq;
	f[6] = tx.base;
	sys_put_le16(rx.session, &f[7]);
	f[9] = rx.next;
}

/* Hands a frame (buf[1..]) to the network core; buf[0] is the endpoint id. */
static int hand_over(uint8_t *buf, uint8_t flen)
{
	buf[0] = LB_EP_ID;
	return global_ipc_service_send(buf, 1 + flen) < 0 ? -EIO : 0;
}

static void send_ack(void)
{
	uint8_t buf[1 + LB_HDR_LEN];

	put_hdr(&buf[1], LB_KIND_ACK, LB_HDR_LEN, 0);
	if (hand_over(buf, LB_HDR_LEN) == 0) {
		rx.ack_due = false;
	}
}

static int send_data(const struct lb_msg *m, uint8_t frag, uint8_t seq)
{
	uint8_t buf[1 + LB_FRAME_MAX];
	uint8_t *f = &buf[1];
	uint8_t flags = LB_KIND_DATA;
	size_t off = frag == 0 ? 0 : LB_DATA_FIRST + (size_t)(frag - 1) * LB_DATA_NEXT;
	size_t cap = frag == 0 ? LB_DATA_FIRST : LB_DATA_NEXT;
	size_t n = MIN(cap, (size_t)m->len - off);
	uint8_t pos = LB_HDR_LEN;

	if (frag == 0) {
		flags |= LB_F_FIRST;
		f[pos] = m->type;
		sys_put_le16(m->len, &f[pos + 1]);
		sys_put_le32(m->crc, &f[pos + 3]);
		pos += LB_FIRST_LEN;
	}
	if (frag + 1 == m->nfrags) {
		flags |= LB_F_LAST;
	}
	if (!tx.synced) {
		flags |= LB_F_SYNC;
	}
	memcpy(&f[pos], m->data + off, n);
	put_hdr(f, flags, (uint8_t)(pos + n), seq);
	return hand_over(buf, (uint8_t)(pos + n));
}

/* ---- sending ---- */

/* The message holding frame seq, and the frame's index in it. */
static const struct lb_msg *msg_of(uint8_t seq, uint8_t *frag)
{
	uint8_t n = queued();

	for (uint8_t i = 0; i < n; i++) {
		const struct lb_msg *m = msg_at(i);
		uint8_t d = seq - m->first_seq;

		if (m->assigned == 0) {
			break;
		}
		if (d < m->assigned) {
			*frag = d;
			return m;
		}
	}
	return NULL;
}

/* Gives the next frame of the queue a number. */
static struct lb_msg *assign_next(uint8_t *frag)
{
	uint8_t n = queued();

	if (tx.session == 0) {
		while (tx.session == 0) {
			tx.session = (uint16_t)(sys_rand32_get() ^ k_cycle_get_32());
		}
		tx.base = tx.top = tx.next = 0;
	}
	for (uint8_t i = 0; i < n; i++) {
		struct lb_msg *m = msg_at(i);

		if (m->assigned < m->nfrags) {
			if (m->assigned == 0) {
				m->first_seq = tx.top;
			}
			*frag = m->assigned++;
			tx.top++;
			return m;
		}
	}
	return NULL;
}

static uint8_t net_in_flight(void)
{
	return (uint8_t)(tx.handed - tx.net_done);
}

/* Frames up to seq ack (exclusive) arrived: drop the messages that are complete. */
static void tx_acked(uint8_t ack)
{
	int64_t now = k_uptime_get();
	uint8_t span = tx.top - tx.base;
	uint8_t n = ack - tx.base;
	const struct lb_msg *m;

	if (n == 0 || n > span) {
		return;
	}
	tx.base = ack;
	tx.synced = true;
	tx.base_sent_ms = now;
	tx.progress_ms = now;
	if ((uint8_t)(tx.next - tx.base) > (uint8_t)(tx.top - tx.base)) {
		tx.next = tx.base;
	}
	while (queued() != 0) {
		m = msg_at(0);
		if (m->assigned < m->nfrags || (uint8_t)(tx.base - m->first_seq) < m->nfrags) {
			break;
		}
		G1_LOG_WRN("lens bus: type %u, %u bytes delivered in %d ms\n", m->type, m->len,
			   (int)(now - m->queued_ms));
		pop_head();
	}
}

static void give_up_head(int64_t now)
{
	const struct lb_msg *m = msg_at(0);
	uint8_t end;

	if (m->assigned != 0) {
		/* skip what is left of it; the next data frame tells the other lens */
		end = m->assigned < m->nfrags ? tx.top : (uint8_t)(m->first_seq + m->assigned);
		if ((uint8_t)(end - tx.base) <= (uint8_t)(tx.top - tx.base)) {
			tx.base = end;
		}
		if ((uint8_t)(tx.next - tx.base) > (uint8_t)(tx.top - tx.base)) {
			tx.next = tx.base;
		}
	}
	G1_LOG_ERR("lens bus: type %u, %u bytes given up after %d ms (%u of %u frames sent)\n",
		   m->type, m->len, (int)(now - m->queued_ms), m->assigned, m->nfrags);
	/* before the room callback: a sender it wakes sees that the other lens is away */
	tx.down = true;
	pop_head();
	tx.progress_ms = now;
	tx.base_sent_ms = now;
}

static void tx_run(void)
{
	int64_t now = k_uptime_get();
	const struct lb_msg *m;
	uint8_t frag = 0;
	uint8_t seq;

	/* the oldest message: progress, or give it up */
	while (queued() != 0) {
		m = msg_at(0);
		if (m != tx.stall_msg) {
			tx.stall_msg = m;
			tx.progress_ms = now;
		}
		if (now - tx.progress_ms <= (tx.down ? LB_STALL_DOWN_MS : LB_STALL_MS)) {
			break;
		}
		give_up_head(now);
	}
	if (queued() == 0) {
		tx.stall_msg = NULL;
		return;
	}

	/* nothing acknowledged for a while: everything again from the oldest frame, once the
	 * network core has sent or dropped what it has */
	if (tx.base != tx.top && tx.next != tx.base && net_in_flight() == 0 &&
	    now - tx.base_sent_ms > LB_RTO_MS) {
		tx.next = tx.base;
	}

	while (net_in_flight() < LB_NET_SLOTS && (uint8_t)(tx.next - tx.base) < LB_WINDOW) {
		if (tx.next == tx.top) {
			m = assign_next(&frag);
			if (m == NULL) {
				break;
			}
			seq = tx.top - 1;
		} else {
			m = msg_of(tx.next, &frag);
			if (m == NULL) {
				tx.next = tx.top;
				continue;
			}
			seq = tx.next;
		}
		if (send_data(m, frag, seq)) {
			/* the IPC service is busy: this frame again next time */
			tx.next = seq;
			break;
		}
		tx.next = seq + 1;
		tx.handed++;
		if (seq == tx.base) {
			tx.base_sent_ms = now;
		}
	}
}

/* ---- receiving ---- */

static void rx_end(void)
{
	k_free(rx.buf);
	rx.buf = NULL;
	rx.active = false;
}

static void rx_drop_partial(const char *why)
{
	if (rx.active) {
		G1_LOG_ERR("lens bus: type %u message dropped at %u of %u bytes: %s\n", rx.type,
			   rx.got, rx.total, why);
	}
	rx_end();
}

static void deliver(void)
{
	uint8_t t = rx.type;

	if (rx.got != rx.total ||
	    crc32_ieee_update(crc32_ieee(&t, 1), rx.buf, rx.total) != rx.crc) {
		G1_LOG_ERR("lens bus: type %u message of %u bytes damaged\n", rx.type, rx.total);
	} else if (rx.type > LB_TYPE_MAX || lb_cb[rx.type] == NULL) {
		G1_LOG_ERR("lens bus: no receiver for type %u\n", rx.type);
	} else {
		G1_LOG_WRN("lens bus: type %u, %u bytes received\n", rx.type, rx.total);
		lb_cb[rx.type](rx.buf, rx.total);
	}
	rx_end();
}

static void rx_frame(const uint8_t *f, uint8_t flen)
{
	uint8_t flags = f[1];
	uint16_t session = sys_get_le16(&f[3]);
	uint8_t seq = f[5];
	uint8_t base = f[6];
	const uint8_t *d = f + LB_HDR_LEN;
	uint8_t dlen = flen - LB_HDR_LEN;
	uint8_t ahead;

	tx.down = false;
	if (tx.session != 0 && sys_get_le16(&f[7]) == tx.session) {
		tx_acked(f[9]);
	}
	if ((flags & LB_KIND_MASK) != LB_KIND_DATA || session == 0) {
		return;
	}
	ahead = base - rx.next;
	if (session != rx.session) {
		/* the other lens started (again) */
		rx_drop_partial("new session");
		rx.session = session;
		rx.next = base;
	} else if (ahead != 0 && ahead < 0x80) {
		rx_drop_partial("given up by the sender");
		rx.next = base;
	} else if ((flags & LB_F_SYNC) && (uint8_t)(rx.next - base) > LB_WINDOW) {
		/* a session number drawn again after a restart */
		rx_drop_partial("sender restarted");
		rx.next = base;
	}
	rx.ack_due = true;
	if (seq != rx.next) {
		return; /* a repeat, or one after a lost frame */
	}
	rx.next++;
	if (flags & LB_F_FIRST) {
		rx_drop_partial("next message started");
		if (dlen < LB_FIRST_LEN) {
			return;
		}
		rx.type = d[0];
		rx.total = sys_get_le16(&d[1]);
		rx.crc = sys_get_le32(&d[3]);
		rx.got = 0;
		if (rx.total != 0 && rx.total <= LENS_BUS_MSG_MAX) {
			rx.buf = k_malloc(rx.total);
			if (rx.buf == NULL) {
				G1_LOG_ERR(
					"lens bus: no memory for a type %u message of %u bytes\n",
					rx.type, rx.total);
			}
		}
		rx.active = rx.buf != NULL;
		d += LB_FIRST_LEN;
		dlen -= LB_FIRST_LEN;
	}
	if (!rx.active) {
		return; /* part of a message whose start was not received */
	}
	if (rx.got + dlen > rx.total) {
		rx_drop_partial("too long");
		return;
	}
	memcpy(&rx.buf[rx.got], d, dlen);
	rx.got += dlen;
	if (flags & LB_F_LAST) {
		deliver();
	}
}

/* IPC endpoint: frames from the other lens and the network core's queue reports. */
static int lb_ipc_recv(struct GlassesState *gs, const uint8_t *data, size_t len)
{
	/* the IPC service calls this for one message at a time */
	static struct lb_rx_item item;

	if (len == 2 && data[0] == LB_STATUS) {
		tx.net_done = data[1];
		k_sem_give(&lb_wake);
		return 0;
	}
	if (len < LB_HDR_LEN || len > LB_FRAME_MAX || data[0] != LB_MAGIC || data[2] != len) {
		return 0;
	}
	item.len = (uint8_t)len;
	memcpy(item.data, data, len);
	if (k_msgq_put(&lb_rxq, &item, K_NO_WAIT)) {
		G1_LOG_ERR("lens bus: receive queue full\n");
	}
	k_sem_give(&lb_wake);
	return 0;
}

static void lb_thread(void *p1, void *p2, void *p3)
{
	static struct lb_rx_item item;

	for (;;) {
		k_sem_take(&lb_wake, queued() != 0 || rx.ack_due ? K_MSEC(LB_TICK_MS) : K_FOREVER);
		while (k_msgq_get(&lb_rxq, &item, K_NO_WAIT) == 0) {
			rx_frame(item.data, item.len);
		}
		if (rx.ack_due) {
			send_ack();
		}
		tx_run();
	}
}

void lens_bus_init(void)
{
	struct GlassesState *gs = get_dashboard_state();

	if (lb_running) {
		return;
	}
	if (k_msgq_alloc_init(&lb_rxq, sizeof(struct lb_rx_item), LB_RXQ_LEN)) {
		G1_LOG_ERR("lens bus: no memory\n");
		return;
	}
	lb_ep.id = LB_EP_ID;
	lb_ep.name = "cpunet-lbus";
	lb_ep.recv_cb = lb_ipc_recv;
	gs->ipc_ctx.register_recv_cb(&lb_ep);
	k_thread_create(&lb_thread_data, lb_stack, K_THREAD_STACK_SIZEOF(lb_stack), lb_thread, NULL,
			NULL, NULL, LB_PRIORITY, 0, K_NO_WAIT);
	lb_running = true;
}
