/*
 * Even Realities G1 network core - ESB link between the two glasses
 * (derived from nrf/samples/esb/esb_ptx|esb_prx).
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#include <esb.h>
#include <nrf.h>

#include "net_common.h"
#include "app_esb.h"
#include "lens_link.h"
#include "main.h"
#include "timeslot.h"

/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
LOG_MODULE_REGISTER(app_esb);

uint8_t base_addr_0[4] = {0xC9, 0xC9, 0xC9, 0xC9};
uint8_t base_addr_1[4] = {0xA3, 0xA3, 0xA3, 0xA3};
uint8_t addr_prefix[2] = {0xE9, 0xD3};

static int esb_link_state = 1;

static app_esb_cb_t app_evt_cb;
static struct app_esb_evt app_evt;
static int tx_count;
static struct esb_ops *g_esb_ops;

static uint8_t tx_busy;
static uint8_t esb_prx;
static uint8_t radio_active;
static struct esb_payload rx_payload;
static struct esb_payload tx_payload;

/*
 * What the ESB TX FIFO holds, oldest first. The PTX sends one packet at a time: the sync
 * packet (or a lens bus frame, or an idle packet) first in a timeslot, then lens bus frames
 * while LENS_EXCHANGES_MAX allows. The PRX keeps PRX_FIFO_DEPTH acknowledgement payloads
 * queued; the ESB library sends the oldest with each acknowledgement and drops it (a TX
 * success event) when the next new packet shows that the PTX got it.
 */
enum fifo_kind {
	FIFO_SYNC = 1, /* esb_tx_buf: the master's sync or the slave's status packet */
	FIFO_IDLE,
	FIFO_LENS_DATA,
	FIFO_LENS_ACK,
};

struct fifo_entry {
	uint8_t kind;
	uint8_t tag;     /* lens_link tag */
	uint8_t offered; /* PRX: sent with an acknowledgement at least once */
};

#define LENS_EXCHANGES_MAX 3
#define PRX_FIFO_DEPTH     2

static struct fifo_entry fifo[CONFIG_ESB_TX_FIFO_SIZE];
static uint8_t fifo_first;
static uint8_t fifo_count;
static uint8_t slot_exchanges; /* PTX: packets started in this timeslot */
static uint8_t poll_more;      /* PTX: the PRX said it has more lens bus frames */
static uint8_t status_offered; /* PRX: the last packet was acknowledged with the status packet */

static K_THREAD_STACK_DEFINE(esb_thread_stack, 0x600);
static struct k_thread esb_thread_data;

static int esb_ipc_recv(struct net_ctx *ctx, const uint8_t *data, size_t len)
{
	uint8_t buf[252] = {0};

	memcpy(buf, data, len);

	if (net_mode_get() == 1) {
		return 0;
	}

	if (len > CONFIG_ESB_MAX_PAYLOAD_LENGTH) {
		NET_ERR("data len exceed:%d %d\n", len, CONFIG_ESB_MAX_PAYLOAD_LENGTH);
		return -1;
	}

	if (esb_tx_buf_len_get() != 0) {
		return -1;
	}

	esb_tx_buf_set(buf, len);
	esb_tx_state = 1;
	return 0;
}

static void esb_thread(void)
{
	struct esb_ops *ops = g_esb_ops;
	struct net_ctx *ctx = CONTAINER_OF(ops, struct net_ctx, esb);
	uint8_t buf[252] = {0};
	uint8_t retry;
	uint8_t lens_len;
	size_t len;

	esb_rx_msgq_init();

	while (1) {
		if (net_mode_get() == 1) {
			k_sleep(K_MSEC(5000));
			continue;
		}

		if (esb_tx_done == 2 && esb_evt_active == 0) {
			esb_tx_buf_clear();
			ipc_send_esb_status(2);
			esb_tx_done = 0;
		}

		/* everything received, sync and status packets to their endpoint, lens bus
		 * frames to theirs */
		while (esb_rx_msgq_get(&buf[1]) == 0) {
			lens_len = lens_link_frame_len(&buf[1], sizeof(buf) - 1);
			if (lens_len) {
				buf[0] = LENS_LINK_EP_ID;
				len = 1 + lens_len;
			} else {
				buf[0] = (ctx->role == 1) ? 6 : 4;
				len = sizeof(buf);
			}
			retry = 10;
			while (1) {
				if (ctx->ipc.send(buf, len) > 0) {
					break;
				}
				retry--;
				if (retry == 0) {
					break;
				}
				k_sleep(K_MSEC(10));
			}
		}
		lens_link_report();

		k_sem_take(&ctx->sem1, K_FOREVER);
	}
}

static void esb_thread_start(void)
{
	k_thread_create(&esb_thread_data, esb_thread_stack, 0x600, (k_thread_entry_t)esb_thread,
			NULL, NULL, NULL, K_PRIO_COOP(5), 0, K_NO_WAIT);
}

void esb_ops_init(struct esb_ops *ops)
{
	struct net_ctx *ctx = CONTAINER_OF(ops, struct net_ctx, esb);
	uint8_t *buf;

	ops->buf = k_malloc(ESB_OPS_BUF_SIZE);
	memset(ops->buf, 0, ESB_OPS_BUF_SIZE);
	buf = ops->buf;
	buf[0] = 0xfb;
	memcpy(&buf[0x11], ctx->mac1, 6);

	ops->start = esb_thread_start;
	if (ctx->role == 1) {
		ops->ep.id = 2;
		ops->ep.name = "cpunet-esbm";
	} else {
		ops->ep.id = 4;
		ops->ep.name = "cpunet-esbs";
	}
	ops->ep.cb = esb_ipc_recv;
	ctx->ipc.reg(&ops->ep);
	g_esb_ops = ops;
	lens_link_init(ctx);
}

static void event_handler(struct esb_evt const *event);

static int esb_initialize(uint8_t prx)
{
	int err;
	struct esb_config config = ESB_DEFAULT_CONFIG;

	config.protocol = ESB_PROTOCOL_ESB_DPL;
	config.retransmit_delay = 300;
	config.retransmit_count = 5;
	config.bitrate = ESB_BITRATE_2MBPS;
	config.event_handler = event_handler;
	config.mode = prx ? ESB_MODE_PRX : ESB_MODE_PTX;
	config.tx_mode = ESB_TXMODE_MANUAL_START;
	config.payload_length = CONFIG_ESB_MAX_PAYLOAD_LENGTH;
	config.selective_auto_ack = true;
	config.use_fast_ramp_up = true;

	err = esb_init(&config);
	if (err) {
		return err;
	}

	esb_set_tx_power(3);

	if (esb_link_state == 2) {
		uint8_t channel = esb_channel / 5 + 80;

		esb_set_rf_channel(channel);
	}

	err = esb_set_base_address_0(base_addr_0);
	if (err) {
		return err;
	}

	err = esb_set_base_address_1(base_addr_1);
	if (err) {
		return err;
	}

	err = esb_set_prefixes(addr_prefix, ARRAY_SIZE(addr_prefix));
	if (err) {
		return err;
	}

	err = esb_enable_pipes(3);
	if (err) {
		return err;
	}

	NVIC_SetPriority(RADIO_IRQn, 0);

	if (prx == 1) {
		err = esb_start_rx();
		if (err) {
			NET_ERR("esb_start_rx fail\n");
			return err;
		}
	}

	return err;
}

/* Queues tx_payload (data and length set) in the ESB TX FIFO and notes what it is. */
static int fifo_push(uint8_t kind, uint8_t tag)
{
	struct fifo_entry *e;

	tx_payload.pipe = 0;
	tx_payload.noack = 0;
	if (fifo_count >= ARRAY_SIZE(fifo) || esb_write_payload(&tx_payload)) {
		return -ENOMEM;
	}
	e = &fifo[(fifo_first + fifo_count) % ARRAY_SIZE(fifo)];
	e->kind = kind;
	e->tag = tag;
	e->offered = 0;
	fifo_count++;
	return 0;
}

/* The oldest queued payload left the ESB FIFO: the radio delivered it, or not. */
static void fifo_pop(bool delivered)
{
	const struct fifo_entry *e = &fifo[fifo_first];

	if (fifo_count == 0) {
		return;
	}
	if (e->kind == FIFO_LENS_DATA) {
		lens_link_resolved(LENS_LINK_KIND_DATA, e->tag, delivered);
	} else if (e->kind == FIFO_LENS_ACK) {
		lens_link_resolved(LENS_LINK_KIND_ACK, e->tag, delivered);
	}
	fifo_first = (fifo_first + 1) % ARRAY_SIZE(fifo);
	fifo_count--;
}

static int load_sync(void)
{
	size_t len = esb_tx_buf_len_get();

	memcpy(tx_payload.data, esb_tx_buf, len);
	tx_payload.length = len;
	return fifo_push(FIFO_SYNC, 0);
}

static int load_idle(void)
{
	memset(tx_payload.data, 0, 32);
	tx_payload.data[0] = esb_prx == 0 ? 0x11 : 0x10;
	tx_payload.length = 32;
	return fifo_push(FIFO_IDLE, 0);
}

/* The next lens bus frame, data before acknowledgement. */
static int load_lens(bool mark_more)
{
	uint8_t len = 0;
	uint8_t tag = 0;
	uint8_t kind = lens_link_load(tx_payload.data, &len, &tag, mark_more);

	if (kind == 0) {
		return -ENODATA;
	}
	tx_payload.length = len;
	if (fifo_push(kind == LENS_LINK_KIND_DATA ? FIFO_LENS_DATA : FIFO_LENS_ACK, tag)) {
		lens_link_unload(kind, tag);
		return -ENOMEM;
	}
	return 0;
}

/* PTX, start of a timeslot: the sync packet, else a lens bus frame, else an idle packet. */
static void ptx_load_first(void)
{
	if (esb_tx_buf_len_get()) {
		if (load_sync() == 0) {
			esb_tx_kind = 1;
		}
	} else if (load_lens(false) == 0 || load_idle() == 0) {
		esb_tx_kind = 2;
	}
	if (esb_start_tx() == 0) {
		tx_count++;
		slot_exchanges++;
	}
}

/* PTX, a packet went through: the next lens bus frame of this timeslot, if any. */
static void ptx_load_next(void)
{
	if (!radio_active || fifo_count != 0 || slot_exchanges >= LENS_EXCHANGES_MAX) {
		return;
	}
	if (load_lens(false) != 0) {
		/* nothing of ours, but the PRX has more to send with acknowledgements */
		if (!poll_more || load_idle() != 0) {
			return;
		}
		poll_more = 0;
	}
	if (esb_start_tx() == 0) {
		tx_count++;
		slot_exchanges++;
	}
}

/*
 * PRX: keeps PRX_FIFO_DEPTH acknowledgement payloads queued: the status packet while there
 * is one (so it goes out with consecutive packets, as before), else lens bus frames, else
 * idle packets.
 */
static void prx_top_up(void)
{
	while (fifo_count < PRX_FIFO_DEPTH) {
		if (esb_tx_buf_len_get()) {
			if (load_sync()) {
				return;
			}
			esb_tx_kind = 1;
		} else if (load_lens(true) != 0) {
			if (load_idle()) {
				return;
			}
			esb_tx_kind = 2;
		}
	}
}

static void esb_send_idle(void)
{
	memset(tx_payload.data, 0, sizeof(tx_payload.data));
	tx_payload.data[0] = 0x11;
	tx_payload.length = CONFIG_ESB_MAX_PAYLOAD_LENGTH;

	if (fifo_push(FIFO_IDLE, 0)) {
		NET_ERR("esb_write_payload failed\n");
	}

	if (esb_start_tx()) {
		NET_ERR("esb_start_tx failed\n");
	}
}

static void event_handler(struct esb_evt const *event)
{
	enum esb_evt_id id = event->evt_id;

	switch (id) {
	case ESB_EVENT_TX_SUCCESS:
		tx_busy = 0;
		fifo_pop(true);
		if (esb_prx == 0) {
			ptx_load_next();
		}
		app_evt.type = id;
		app_evt_cb(&app_evt);
		break;
	case ESB_EVENT_TX_FAILED:
		/* the same packet again until the timeslot ends */
		if (esb_prx == 0 && esb_start_tx() == 0) {
			tx_count++;
		}
		if (radio_active && timeslot_radio_is_on()) {
			app_evt.type = id;
			app_evt_cb(&app_evt);
		}
		break;
	case ESB_EVENT_RX_RECEIVED:
		tx_busy = 0;
		if (esb_prx == 1) {
			/* the oldest queued payload went out with this packet's acknowledgement */
			status_offered = fifo_count != 0 && fifo[fifo_first].kind == FIFO_SYNC;
			if (fifo_count != 0) {
				fifo[fifo_first].offered = 1;
			}
			prx_top_up();
		}
		while (esb_read_rx_payload(&rx_payload) == 0) {
			if (esb_prx == 0 && rx_payload.data[0] == 0x11) {
				tx_busy = 1;
				esb_send_idle();
				continue;
			}
			if (esb_prx == 0 && rx_payload.data[0] == LENS_LINK_MAGIC &&
			    (rx_payload.data[1] & LENS_LINK_F_MORE)) {
				poll_more = 1;
			}
			esb_tx_state = 2;
			app_evt.type = 2;
			app_evt.data = rx_payload.data;
			app_evt.len = rx_payload.length;
			app_evt.rssi = rx_payload.rssi;
			app_evt.status_offered = status_offered;
			app_evt_cb(&app_evt);
		}
		if (esb_prx == 0) {
			ptx_load_next();
		}
		break;
	}
}

static int clocks_start(void)
{
	int err;
	int res;
	struct onoff_manager *clk_mgr;
	struct onoff_client clk_cli;

	clk_mgr = z_nrf_clock_control_get_onoff(CLOCK_CONTROL_NRF_SUBSYS_HF);
	if (!clk_mgr) {
		NET_ERR("Unable get Clock\n");
		return -ENXIO;
	}

	sys_notify_init_spinwait(&clk_cli.notify);

	err = onoff_request(clk_mgr, &clk_cli);
	if (err < 0) {
		NET_ERR("Clock request failed: %d\n", err);
		return err;
	}

	do {
		err = sys_notify_fetch_result(&clk_cli.notify, &res);
		if (!err && res) {
			NET_ERR("Clock can not starte %d\n", res);
			return res;
		}
	} while (err);

	return 0;
}

int app_esb_init(uint8_t prx, app_esb_cb_t cb)
{
	int err;

	app_evt_cb = cb;
	esb_prx = prx;

	NRF_P0->DIRSET = 0xF0000010;
	NRF_P0->OUTCLR = 0xF0000000;

	err = clocks_start();
	if (err < 0) {
		return err;
	}

	timeslot_handler_init(on_timeslot_start_stop);
	return 0;
}

static int app_esb_suspend(void)
{
	radio_active = 0;
	NRF_P0->OUTSET = BIT(29);

	if (esb_prx == 0) {
		unsigned int key = irq_lock();

		irq_disable(RADIO_IRQn);
		NVIC_DisableIRQ(RADIO_IRQn);

		NRF_RADIO->SHORTS = 0;
		NRF_RADIO->EVENTS_DISABLED = 0;
		NRF_RADIO->TASKS_DISABLE = 1;
		while (NRF_RADIO->EVENTS_DISABLED == 0) {
		}
		NRF_TIMER2->TASKS_STOP = 1;
		NRF_RADIO->INTENCLR = 0xFFFFFFFF;

		esb_disable();

		NVIC_ClearPendingIRQ(RADIO_IRQn);
		irq_unlock(key);
	} else if (esb_prx == 1) {
		esb_stop_rx();
	}

	NRF_P0->OUTCLR = BIT(29);
	NRF_VREQCTRL->VREGRADIO.VREQH = 1;
	return 0;
}

static int app_esb_resume(void)
{
	int err;

	NRF_P0->OUTSET = BIT(29);
	/* What the last timeslot left in the ESB FIFO is gone: an acknowledgement payload the
	 * PTX was sent counts as delivered (no new packet came to confirm it), everything else
	 * is loaded again. Done here rather than when the timeslot ends, which can interrupt
	 * the ESB event handler. */
	if (esb_prx == 1 && fifo_count != 0 && fifo[fifo_first].offered) {
		fifo_pop(true);
	}
	fifo_first = 0;
	fifo_count = 0;
	slot_exchanges = 0;
	poll_more = 0;
	lens_link_slot_start();

	err = esb_initialize(esb_prx);
	radio_active = 1;
	tx_busy = 1;
	if (esb_prx == 1) {
		prx_top_up();
	} else {
		ptx_load_first();
	}
	NRF_P0->OUTCLR = BIT(29);
	return err;
}

int on_timeslot_start_stop(int op)
{
	switch (op) {
	case 0:
		if (esb_link_state != 3) {
			NRF_P0->OUTSET = BIT(31);
			return app_esb_resume();
		}
		break;
	case 1:
		if (radio_active) {
			NRF_P0->OUTCLR = BIT(31);
			return app_esb_suspend();
		}
		break;
	default:
		break;
	}
	return op;
}

void esb_link_set_high(void)
{
	esb_link_state = 2;
}

void esb_link_set_low(void)
{
	esb_link_state = 1;
}

void esb_link_set_paused(void)
{
	esb_link_state = 3;
}

int esb_link_state_get(void)
{
	return esb_link_state;
}

int esb_tx_busy_get(void)
{
	return tx_busy;
}
