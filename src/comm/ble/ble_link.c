/*
 * Phone link: the BLE context, the GATT services, link state, message queues,
 * sending to the phone and the bridge that runs G1 commands on behalf of the
 * service handlers.
 *
 * Four services with one write and one notify characteristic each carry the
 * 0xAA frames: control (5401/5402), audio (6401/6402), file (7401/7402) and
 * OTA (0001/0002). Frames arriving on a write characteristic are reassembled
 * into messages and queued for the BLE work thread, which handles them through
 * services_handle(). The thread's own packet queue (enqueue_bt_data) carries
 * commands raised inside the firmware.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "system/logging.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/ble.h"
#include "comm/ble/proto.h"
#include "services/storage/settings_records.h"
#include "main.h"

#define EVEN_UUID(tail)                                                                            \
	BT_UUID_DECLARE_128(                                                                       \
		BT_UUID_128_ENCODE(0x00002760, 0x08c2, 0x11e1, 0x9073, 0x0e8ac72e##tail))

/* manufacturer data: company id 0x5245 ("RE"), 14-character pair serial, own MAC
 * (little-endian), flag; the app accepts serials starting S20, S21, S22, S28, S29, P10, P11 */
#define MANUF_COMPANY_ID   0x5245
#define MANUF_FLAG         0x02
#define PAIR_SERIAL_LEN    14
#define PAIR_SERIAL_PREFIX "S21"

/* largest frame written to a notify characteristic (8-byte header + 232 bytes) */
#define FRAG_CAP_MAX (FRAME_HDR_LEN + 232)

/* queued messages waiting for the work thread, and the memory they may take */
#define RX_QUEUE_BYTES_MAX (3 * (FRAME_PAYLOAD_MAX + sizeof(struct link_msg)))

struct pipe_state {
	bool notify_enabled;
	struct frame_rx rx;
};

static struct ble_context *link_ctx;
static struct bt_conn *link_conn;
static struct pipe_state pipes[PIPE_COUNT];
/* one reassembly buffer shared by the pipes: messages do not interleave across them */
static uint8_t rx_buf[FRAME_PAYLOAD_MAX + FRAME_CRC_LEN];
static enum link_pipe rx_buf_owner;
static bool authenticated;
static uint8_t tx_seq;
static K_MUTEX_DEFINE(tx_mutex);
static K_FIFO_DEFINE(rx_fifo);
static size_t rx_queued_bytes;
static struct k_spinlock rx_lock;
static uint8_t manuf_buf[2 + PAIR_SERIAL_LEN + 6 + 1];
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(bt_data_msgq, sizeof(struct bt_data_msg), BT_DATA_MSGQ_MAX, 4);

/* capture of G1 responses while a command runs for a service handler */
static struct {
	bool active;
	uint8_t cmd;
	uint8_t *buf;
	uint16_t cap;
	uint16_t len;
	int count;
} capture;
static uint8_t g1_pkt_buf[0x300];

static ssize_t pipe_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags);
static void ccc_control(const struct bt_gatt_attr *attr, uint16_t value);
static void ccc_audio(const struct bt_gatt_attr *attr, uint16_t value);
static void ccc_file(const struct bt_gatt_attr *attr, uint16_t value);
static void ccc_ota(const struct bt_gatt_attr *attr, uint16_t value);
static ssize_t gate_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags);

#define SERVICE_ATTRS(svc, wr, nt, ccc_cb, pipe)                                                   \
	BT_GATT_PRIMARY_SERVICE(EVEN_UUID(svc)),                                                   \
		BT_GATT_CHARACTERISTIC(EVEN_UUID(wr),                                              \
				       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,       \
				       BT_GATT_PERM_WRITE, NULL, pipe_write_cb, (void *)(pipe)),   \
		BT_GATT_CHARACTERISTIC(EVEN_UUID(nt), BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,      \
				       NULL, NULL, NULL),                                          \
		BT_GATT_CCC(ccc_cb, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE)

/* The GATT service macro defines non-static objects, and the pipe number is the write
 * characteristic's user data. */
/* NOLINTBEGIN(misc-use-internal-linkage, performance-no-int-to-ptr) */
/* The control service also carries the security gate 5403: the app writes one byte to it
 * first, and the "insufficient encryption" error it gets on an unencrypted link is what
 * makes it bond before going on. */
BT_GATT_SERVICE_DEFINE(control_svc, SERVICE_ATTRS(5450, 5401, 5402, ccc_control, PIPE_CONTROL),
		       BT_GATT_CHARACTERISTIC(EVEN_UUID(5403), BT_GATT_CHRC_WRITE,
					      BT_GATT_PERM_WRITE_ENCRYPT, NULL, gate_write_cb,
					      NULL));
BT_GATT_SERVICE_DEFINE(audio_svc, SERVICE_ATTRS(6450, 6401, 6402, ccc_audio, PIPE_AUDIO));
BT_GATT_SERVICE_DEFINE(file_svc, SERVICE_ATTRS(7450, 7401, 7402, ccc_file, PIPE_FILE));
/* firmware update service: present so the app's subscription succeeds, transfers are refused */
BT_GATT_SERVICE_DEFINE(ota_svc, SERVICE_ATTRS(1001, 0001, 0002, ccc_ota, PIPE_OTA));
/* NOLINTEND(misc-use-internal-linkage, performance-no-int-to-ptr) */

/* index of the notify characteristic's value attribute in each service */
#define NOTIFY_ATTR_IDX 3

static const struct bt_gatt_attr *notify_attr(enum link_pipe pipe)
{
	switch (pipe) {
	case PIPE_AUDIO:
		return &audio_svc.attrs[NOTIFY_ATTR_IDX];
	case PIPE_FILE:
		return &file_svc.attrs[NOTIFY_ATTR_IDX];
	case PIPE_OTA:
		return &ota_svc.attrs[NOTIFY_ATTR_IDX];
	default:
		return &control_svc.attrs[NOTIFY_ATTR_IDX];
	}
}

/* ---- link state ---- */

bool link_active(void)
{
	return link_conn != NULL && pipes[PIPE_CONTROL].notify_enabled;
}

bool link_authenticated(void)
{
	return link_active() && authenticated;
}

void link_set_authenticated(bool v)
{
	authenticated = v;
}

static void drop_queue(void)
{
	struct link_msg *msg;

	while ((msg = k_fifo_get(&rx_fifo, K_NO_WAIT)) != NULL) {
		k_free(msg);
	}
	rx_queued_bytes = 0;
}

void link_on_connected(struct bt_conn *conn)
{
	link_conn = conn;
	authenticated = false;
	for (int i = 0; i < PIPE_COUNT; i++) {
		/* a bonded phone's subscriptions are restored by the host before this runs */
		pipes[i].notify_enabled = bt_gatt_is_subscribed(
			conn, notify_attr((enum link_pipe)i), BT_GATT_CCC_NOTIFY);
		frame_rx_reset(&pipes[i].rx);
	}
	link_ctx->send_enabled = pipes[PIPE_CONTROL].notify_enabled;
}

static struct frame_rx *rx_for(enum link_pipe pipe)
{
	if (rx_buf_owner != pipe) {
		frame_rx_reset(&pipes[rx_buf_owner].rx);
		rx_buf_owner = pipe;
	}
	return &pipes[pipe].rx;
}

void link_kick(void)
{
	if (link_ctx != NULL && link_active()) {
		k_sem_give(&link_ctx->rx_sem);
	}
}

void link_on_disconnected(void)
{
	link_conn = NULL;
	authenticated = false;
	for (int i = 0; i < PIPE_COUNT; i++) {
		pipes[i].notify_enabled = false;
	}
	link_ctx->send_enabled = false;
	drop_queue();
}

static void ccc_changed(enum link_pipe pipe, uint16_t value)
{
	pipes[pipe].notify_enabled = value == BT_GATT_CCC_NOTIFY;
	if (pipe == PIPE_CONTROL) {
		link_ctx->send_enabled = pipes[pipe].notify_enabled;
	}
	G1_LOG_INF("phone pipe %d notifications %s\n", pipe,
		   pipes[pipe].notify_enabled ? "on" : "off");
}

static void ccc_control(const struct bt_gatt_attr *attr, uint16_t value)
{
	ccc_changed(PIPE_CONTROL, value);
}

static void ccc_audio(const struct bt_gatt_attr *attr, uint16_t value)
{
	ccc_changed(PIPE_AUDIO, value);
}

static void ccc_file(const struct bt_gatt_attr *attr, uint16_t value)
{
	ccc_changed(PIPE_FILE, value);
}

static void ccc_ota(const struct bt_gatt_attr *attr, uint16_t value)
{
	ccc_changed(PIPE_OTA, value);
}

static ssize_t gate_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags)
{
	G1_LOG_INF("phone security gate written (%d bytes) on an encrypted link\n", len);
	if (link_conn == NULL) {
		link_on_connected(conn);
	}
	return len;
}

/* ---- advertising identity ---- */

void link_device_name(char *out, size_t size)
{
	struct GlassesState *gs = get_dashboard_state();
	const uint8_t *mac = is_master() == 1 ? gs->master_mac : gs->slave_mac;
	unsigned int pair = gs->esb_channel != 0xff ? gs->esb_channel : 0;

	snprintf(out, size, "Even G2_%u_%c_%02X%02X%02X", pair, is_master() == 1 ? 'R' : 'L',
		 mac[2], mac[1], mac[0]);
}

/*
 * The pair serial the app sees: CONFIG_PAIR_SERIAL if set, otherwise the lens serial with
 * its first three characters replaced by a prefix the app accepts, padded with '0' to 14
 * characters.
 */
static void pair_serial(char *out)
{
	const char *serial = CONFIG_PAIR_SERIAL[0] ? CONFIG_PAIR_SERIAL : get_serial_number();
	size_t n = strlen(serial);

	memset(out, '0', PAIR_SERIAL_LEN);
	if (n > PAIR_SERIAL_LEN) {
		n = PAIR_SERIAL_LEN;
	}
	memcpy(out, serial, n);
	if (!CONFIG_PAIR_SERIAL[0]) {
		memcpy(out, PAIR_SERIAL_PREFIX, 3);
	}
}

size_t link_manufacturer_data(uint8_t *out, size_t size)
{
	struct GlassesState *gs = get_dashboard_state();
	const uint8_t *mac = is_master() == 1 ? gs->master_mac : gs->slave_mac;
	size_t len = 2 + PAIR_SERIAL_LEN + 6 + 1;

	if (size < len) {
		return 0;
	}
	out[0] = MANUF_COMPANY_ID & 0xff;
	out[1] = MANUF_COMPANY_ID >> 8;
	pair_serial((char *)&out[2]);
	memcpy(&out[2 + PAIR_SERIAL_LEN], mac, 6);
	out[2 + PAIR_SERIAL_LEN + 6] = MANUF_FLAG;
	return len;
}

uint8_t *link_manufacturer_buf(size_t *len)
{
	*len = link_manufacturer_data(manuf_buf, sizeof(manuf_buf));
	return manuf_buf;
}

/* ---- receive ---- */

static void queue_msg(enum link_pipe pipe, const struct frame_msg *m)
{
	struct link_msg *msg;
	size_t size = sizeof(*msg) + m->len;
	k_spinlock_key_t key;

	key = k_spin_lock(&rx_lock);
	if (rx_queued_bytes + size > RX_QUEUE_BYTES_MAX) {
		k_spin_unlock(&rx_lock, key);
		G1_LOG_ERR("phone rx queue full, sid 0x%02x dropped\n", m->sid);
		return;
	}
	rx_queued_bytes += size;
	k_spin_unlock(&rx_lock, key);

	msg = k_malloc(size);
	if (msg == NULL) {
		key = k_spin_lock(&rx_lock);
		rx_queued_bytes -= size;
		k_spin_unlock(&rx_lock, key);
		G1_LOG_ERR("phone rx no memory for %d bytes\n", (int)size);
		return;
	}
	msg->pipe = pipe;
	msg->seq = m->seq;
	msg->sid = m->sid;
	msg->flags = m->flags;
	msg->len = m->len;
	memcpy(msg->payload, m->payload, m->len);
	k_fifo_put(&rx_fifo, msg);
	if (link_ctx != NULL) {
		link_ctx->last_rx_time = k_uptime_get();
		k_sem_give(&link_ctx->rx_sem);
	}
}

static ssize_t pipe_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags)
{
	enum link_pipe pipe = (enum link_pipe)(uintptr_t)attr->user_data;
	struct frame_msg m;

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (link_conn == NULL) {
		link_on_connected(conn);
	}
	switch (frame_rx_feed(rx_for(pipe), buf, len, k_uptime_get(), &m)) {
	case FRAME_RX_MSG:
		if (!m.crc_ok) {
			G1_LOG_ERR("phone rx sid 0x%02x seq %d: bad crc\n", m.sid, m.seq);
			break;
		}
		queue_msg(pipe, &m);
		break;
	case FRAME_RX_CONTROL:
		G1_LOG_INF("phone rx control sid 0x%02x seq %d status %d\n", m.sid, m.seq,
			   FRAME_STATUS(m.flags));
		break;
	case FRAME_RX_NONE:
		G1_LOG_ERR("phone rx pipe %d: %d bytes not a frame\n", pipe, len);
		break;
	default:
		break;
	}
	return len;
}

bool link_process_pending(struct ble_context *ctx)
{
	struct link_msg *msg;
	bool handled = false;
	k_spinlock_key_t key;

	while ((msg = k_fifo_get(&rx_fifo, K_NO_WAIT)) != NULL) {
		key = k_spin_lock(&rx_lock);
		rx_queued_bytes -= sizeof(*msg) + msg->len;
		k_spin_unlock(&rx_lock, key);
		services_handle(ctx, msg);
		k_free(msg);
		handled = true;
	}
	services_tick(ctx);
	return handled;
}

/* ---- send ---- */

static enum link_pipe tx_pipe;

static int notify_write(const uint8_t *data, uint16_t len)
{
	int err;

	if (link_conn == NULL || !pipes[tx_pipe].notify_enabled) {
		return -ENOTCONN;
	}
	err = bt_gatt_notify(link_conn, notify_attr(tx_pipe), data, len);
	if (err) {
		G1_LOG_ERR("phone notify pipe %d len %d: %d\n", tx_pipe, len, err);
	}
	return err;
}

uint8_t link_next_seq(void)
{
	tx_seq++;
	if (tx_seq == 0) {
		tx_seq = 1;
	}
	return tx_seq;
}

int link_send_on(enum link_pipe pipe, uint8_t seq, uint8_t sid, uint8_t flags,
		 const uint8_t *payload, uint16_t len)
{
	uint16_t cap;
	int err;

	if (link_conn == NULL || !pipes[pipe].notify_enabled) {
		return -ENOTCONN;
	}
	cap = bt_gatt_get_mtu(link_conn);
	cap = cap > 3 ? cap - 3 : 0;
	if (cap > FRAG_CAP_MAX) {
		cap = FRAG_CAP_MAX;
	}
	k_mutex_lock(&tx_mutex, K_FOREVER);
	tx_pipe = pipe;
	err = frame_send(notify_write, cap, FRAME_DIR_TO_PHONE, seq, sid, flags, payload, len);
	k_mutex_unlock(&tx_mutex);
	return err;
}

int link_notify(uint8_t sid, const uint8_t *payload, uint16_t len)
{
	return link_send_on(PIPE_CONTROL, link_next_seq(), sid, FRAME_FLAG_NOTIFY, payload, len);
}

bool link_audio_wanted(void)
{
	return link_active() && pipes[PIPE_AUDIO].notify_enabled;
}

int link_send_audio_raw(const uint8_t *data, uint16_t len)
{
	int err;

	if (!link_audio_wanted()) {
		return -ENOTCONN;
	}
	k_mutex_lock(&tx_mutex, K_FOREVER);
	tx_pipe = PIPE_AUDIO;
	err = notify_write(data, len);
	k_mutex_unlock(&tx_mutex);
	return err;
}

int link_reply(const struct link_msg *req, const uint8_t *payload, uint16_t len)
{
	return link_send_on((enum link_pipe)req->pipe, req->seq, req->sid, 0, payload, len);
}

int link_ack(const struct link_msg *req, uint8_t status)
{
	int err;

	if (link_conn == NULL || !pipes[req->pipe].notify_enabled) {
		return -ENOTCONN;
	}
	k_mutex_lock(&tx_mutex, K_FOREVER);
	tx_pipe = (enum link_pipe)req->pipe;
	err = frame_send_control(notify_write, FRAME_DIR_TO_PHONE, req->seq, req->sid, status);
	k_mutex_unlock(&tx_mutex);
	return err;
}

/* ---- bridge to the G1 handlers ---- */

/*
 * The context's write function. While a G1 command runs on behalf of a
 * service handler, its response packets are captured; everything else written
 * is an event to translate for the phone. Without a phone the packet is
 * dropped.
 */
static int link_write(const uint8_t *data, uint16_t len)
{
	if (!link_active()) {
		return -1;
	}
	if (capture.active && len > 0 && data[0] == capture.cmd) {
		if (capture.len + 1 + len <= capture.cap) {
			capture.buf[capture.len] = (uint8_t)len;
			memcpy(&capture.buf[capture.len + 1], data, len);
			capture.len += 1 + len;
			capture.count++;
		}
		return 0;
	}
	services_event(data, len);
	return 0;
}

int g1_run(struct ble_context *ctx, const uint8_t *pkt, uint16_t len, uint8_t *resp,
	   uint16_t resp_cap, uint16_t *resp_len)
{
	struct ble_req_hdr hdr;
	int count;

	if (len == 0 || len > sizeof(g1_pkt_buf)) {
		*resp_len = 0;
		return 0;
	}
	memset(g1_pkt_buf, 0, len < BLE_SMALL_PKT_MAX ? BLE_SMALL_PKT_MAX : len);
	memcpy(g1_pkt_buf, pkt, len);
	hdr.cmd = pkt[0];
	hdr.source = 1;
	hdr.len = len;

	capture.active = true;
	capture.cmd = pkt[0];
	capture.buf = resp;
	capture.cap = resp_cap;
	capture.len = 0;
	capture.count = 0;
	ble_process_req_dispatch(ctx, &hdr, g1_pkt_buf);
	capture.active = false;
	count = capture.count;
	*resp_len = capture.len;
	return count;
}

const uint8_t *g1_resp_first(const uint8_t *resp, uint16_t resp_len, uint8_t *len)
{
	if (resp_len < 2) {
		*len = 0;
		return NULL;
	}
	*len = resp[0];
	return resp + 1;
}

/* ---- the firmware's own packet queue to the BLE work thread ---- */

int enqueue_bt_data(void *data, uint8_t len)
{
	struct bt_data_msg msg;
	int err;

	memset(&msg, 0, sizeof(msg));
	if (k_msgq_num_used_get(&bt_data_msgq) == BT_DATA_MSGQ_MAX) {
		k_msgq_get(&bt_data_msgq, &msg, K_NO_WAIT);
		BLE_PRINTK("enqueue_bt_data drop package! \n");
	}
	msg.len = len;
	memcpy(msg.data, data, sizeof(msg.data));
	err = k_msgq_put(&bt_data_msgq, &msg, K_NO_WAIT);
	if (err) {
		BLE_PRINTK("enqueue_bt_data failed !\n");
	}
	return err;
}

int dequeue_bt_data(struct bt_data_msg *out)
{
	struct bt_data_msg msg;
	int err;

	memset(&msg, 0, sizeof(msg));
	err = k_msgq_get(&bt_data_msgq, &msg, K_NO_WAIT);
	if (!err) {
		memcpy(out, &msg, sizeof(msg));
	}
	return err;
}

struct ble_context *get_ble_context(void)
{
	return link_ctx;
}

void ble_context_init(struct ble_context *ctx)
{
	ctx->init_cb = start_ble_work_thread;
	ctx->write = link_write;
	k_sem_init(&ctx->rx_sem, 0, 1);
	k_sem_init(&ctx->tx_sem, 0, 2);
	ctx->connected = 0;
	ctx->send_enabled = 0;
	ctx->restart_adv = 0;
	ctx->small_buf = malloc(BLE_SMALL_BUF_SIZE);
	memset(ctx->small_buf, 0, BLE_SMALL_BUF_SIZE);
	link_ctx = ctx;
	for (int i = 0; i < PIPE_COUNT; i++) {
		frame_rx_init(&pipes[i].rx, rx_buf, sizeof(rx_buf));
	}
	services_init();
}
