/*
 * Phone link: the BLE context, the GATT services, link state, message queues
 * and sending to the phone.
 *
 * Four services with one write and one notify characteristic each carry the
 * 0xAA frames: control (5401/5402), audio (6401/6402), file (7401/7402) and
 * OTA (0001/0002). Frames arriving on a write characteristic are reassembled
 * into messages and queued for the BLE work thread, which handles them through
 * services_handle(). A message lost on the way (wrong CRC, a fragment missing) is
 * answered with a control frame carrying its status, which makes the app send it
 * again. The thread's own packet queue (enqueue_bt_data) carries the reports raised
 * inside the firmware (report.h).
 *
 * The phone sends its features to the right lens (the master) only. The master hands
 * every such message to the slave over the lens bus as well, where it goes through the
 * same handlers with everything it would send to the phone dropped; the slave hands the
 * events it raises to the master, which reports them to the phone (services.c).
 *
 * The master handles and answers a phone message at once; the copy for the slave goes at the
 * lens bus's pace. The app sends bursts (nine stock quotes, five news articles, the calendar's
 * events back to back) faster than the radio link between the lenses carries them, so what
 * the lens bus has no room for waits here, in order, up to MIRROR_HOLD_BYTES_MAX, and goes
 * as the bus makes room (mirror_drain()). What does not get to the slave:
 *  - a message that arrives while as much as that is waiting already (the link has been slow
 *    for long): not mirrored, logged with its service id and sequence byte;
 *  - everything waiting when the lens bus gives the slave up (no answer for two seconds:
 *    switched off, restarting), and what the bus has no room for while the slave stays
 *    silent: dropped and counted, the count logged when the slave answers again. Each message
 *    that comes meanwhile is still tried, so the first one after the slave is back arrives.
 * The slave then lacks that data until the app sends it again (its periodic updates, its
 * requests after a reconnection): the lenses have no other copy of it to compare.
 */
#include <stdio.h>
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
#include "comm/ble/report.h"
#include "comm/esb/lens_bus.h"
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

/* What the queues are laid out for: a block of the file service (4 KiB and its header), the
 * largest message that comes in numbers. The one longer message of the app, a news article,
 * is cut when it is queued (services_trim()); any other one up to FRAME_PAYLOAD_MAX fits
 * each queue once. */
#define QUEUE_MSG_SIZE (4200 + sizeof(struct link_msg))
BUILD_ASSERT(FRAME_PAYLOAD_MAX <= 2 * 4200);

/* queued messages waiting for the work thread, and the memory they may take */
#define RX_QUEUE_BYTES_MAX (3 * QUEUE_MSG_SIZE)

/* messages from the other lens waiting for the work thread: the memory they may take, and
 * how long the lens bus thread waits for room before it drops one */
#define PEER_QUEUE_BYTES_MAX (2 * QUEUE_MSG_SIZE)
#define PEER_QUEUE_WAIT_MS   2000

/* a mirrored phone message: {pipe, seq, sid, flags} and the payload */
#define MIRROR_HDR_LEN        4
/* master: the memory the phone messages waiting for the lens bus may take. Two file blocks
 * fit the bus's own queue, so this is a burst of six of them with the bus at a standstill,
 * or some hundred messages of the usual size (a stock quote is about 150 bytes). */
#define MIRROR_HOLD_BYTES_MAX (4 * QUEUE_MSG_SIZE)
/* every phone message fits a lens bus message */
BUILD_ASSERT(FRAME_PAYLOAD_MAX + MIRROR_HDR_LEN <= LENS_BUS_MSG_MAX);
/* largest event packet the slave hands over */
#define PEER_EVENT_MAX 64

struct pipe_state {
	bool notify_enabled;
};

/* a transport status for the phone: {pipe, seq, sid, status} */
#define ACK_LEN 4

static struct ble_context *link_ctx;
static struct bt_conn *link_conn;
static struct pipe_state pipes[PIPE_COUNT];
/* the fragmented messages being put together, whatever their pipes */
static struct frame_rx rx;
/* the next fragment of a message is waited for FRAME_RX_TIMEOUT_MS: the message
 * {pipe, seq, sid} it belongs to */
static struct k_timer rx_wait_timer;
static uint8_t rx_wait[3];
static bool authenticated;
/* uptime until which a firmware update counts as under way, 0: none (link_updating()) */
#define LINK_UPDATE_IDLE_MS 90000
static int64_t update_until;
static uint8_t tx_seq;
static K_MUTEX_DEFINE(tx_mutex);
static K_FIFO_DEFINE(rx_fifo);
static size_t rx_queued_bytes;
static struct k_spinlock rx_lock;
static K_FIFO_DEFINE(peer_fifo);
static size_t peer_queued_bytes;
static K_SEM_DEFINE(peer_space, 0, 1);
/* master, work thread only: mirrored phone messages the lens bus had no room for, oldest
 * first; the memory they take; how many were dropped since the slave stopped answering */
static K_FIFO_DEFINE(mirror_fifo);
static size_t mirror_held_bytes;
static uint16_t mirror_lost;
/* the BLE work thread, and how deep it is in handling whose phone output is dropped */
static k_tid_t work_tid;
static int quiet;
static uint8_t manuf_buf[2 + PAIR_SERIAL_LEN + 6 + 1];
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(bt_data_msgq, sizeof(struct bt_data_msg), BT_DATA_MSGQ_MAX, 4);
/* transport statuses waiting for the work thread */
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(ack_msgq, ACK_LEN, 4, 1);

static ssize_t pipe_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags);
static void ccc_control(const struct bt_gatt_attr *attr, uint16_t value);
static void ccc_audio(const struct bt_gatt_attr *attr, uint16_t value);
static void ccc_file(const struct bt_gatt_attr *attr, uint16_t value);
static void ccc_ota(const struct bt_gatt_attr *attr, uint16_t value);
static ssize_t gate_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags);
static int send_control(uint8_t pipe, uint8_t seq, uint8_t sid, uint8_t status);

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

/* Output to the phone is dropped: the work thread handles a message mirrored from the
 * master, or follows an event it handed to the master. */
static bool link_quiet(void)
{
	return quiet > 0 && k_current_get() == work_tid;
}

bool link_mirrored(void)
{
	return link_quiet();
}

void link_set_authenticated(bool v)
{
	authenticated = v;
}

/*
 * A firmware update is under way from the update engine's START until LINK_UPDATE_IDLE_MS
 * after the last of its traffic, or until the phone's link closes. As on a G2 (2.3.0.24: "OTA
 * is going, efs write cb failed" 0x4d6f4a, "... pb tx failed" 0x47ef04, "... pb notify failed"
 * 0x47f024, "... efs tx failed" 0x47f1fe; the end: _otaWatchdogCheck 0x44ab4a after 90 s
 * without update traffic, the connection's close 0x4d6594) the glasses then send nothing but
 * the update engine's answers, and what the phone writes to the file engine is dropped.
 */
void link_update_traffic(bool start)
{
	if (start || link_updating()) {
		update_until = k_uptime_get() + LINK_UPDATE_IDLE_MS;
	}
}

bool link_updating(void)
{
	return update_until != 0 && k_uptime_get() < update_until;
}

/* a new link starts with nothing received and nothing to answer */
static void rx_clear(void)
{
	k_timer_stop(&rx_wait_timer);
	frame_rx_reset(&rx);
	k_msgq_purge(&ack_msgq);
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
	}
	link_ctx->send_enabled = pipes[PIPE_CONTROL].notify_enabled;
	rx_clear();
}

void link_kick(void)
{
	/* also without a phone: the slave shows what the master mirrors */
	if (link_ctx != NULL) {
		k_sem_give(&link_ctx->rx_sem);
	}
}

void link_on_disconnected(void)
{
	link_conn = NULL;
	authenticated = false;
	update_until = 0;
	for (int i = 0; i < PIPE_COUNT; i++) {
		pipes[i].notify_enabled = false;
	}
	link_ctx->send_enabled = false;
	drop_queue();
	rx_clear();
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
	/* without what no handler reads of it */
	size_t len = services_trim(m->sid, m->payload, m->len, NULL);
	size_t size = sizeof(*msg) + len;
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
	msg->origin = LINK_FROM_PHONE;
	msg->len = (uint16_t)services_trim(m->sid, m->payload, m->len, msg->payload);
	key = k_spin_lock(&rx_lock);
	/* the queue counts what the work thread will take off it */
	rx_queued_bytes -= len - msg->len;
	k_spin_unlock(&rx_lock, key);
	if (msg->len == 0 && m->len != 0) {
		key = k_spin_lock(&rx_lock);
		rx_queued_bytes -= sizeof(*msg);
		k_spin_unlock(&rx_lock, key);
		k_free(msg);
		G1_LOG_ERR("phone rx sid 0x%02x seq %d: not cut to size, dropped\n", m->sid,
			   m->seq);
		return;
	}
	k_fifo_put(&rx_fifo, msg);
	if (link_ctx != NULL) {
		link_ctx->last_rx_time = k_uptime_get();
		k_sem_give(&link_ctx->rx_sem);
	}
}

/* Any context: a status for the phone, sent by the work thread (the BLE receive
 * thread must not wait for transmit buffers). */
static void queue_ack(uint8_t pipe, uint8_t seq, uint8_t sid, uint8_t status)
{
	uint8_t ack[ACK_LEN] = {pipe, seq, sid, status};

	if (k_msgq_put(&ack_msgq, ack, K_NO_WAIT) == 0 && link_ctx != NULL) {
		k_sem_give(&link_ctx->rx_sem);
	}
}

/* no fragment of the message for FRAME_RX_TIMEOUT_MS: it is lost (TIMEOUT) */
static void rx_wait_expired(struct k_timer *timer)
{
	queue_ack(rx_wait[0], rx_wait[1], rx_wait[2], FRAME_STATUS_TIMEOUT);
}

static ssize_t pipe_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags)
{
	enum link_pipe pipe = (enum link_pipe)(uintptr_t)attr->user_data;
	enum frame_rx_result res;
	struct frame_msg m;

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (link_conn == NULL) {
		link_on_connected(conn);
	}
	/* a fragment fills a write: the ATT payload less the frame header (a G2 takes
	 * MTU - 11 too) */
	res = frame_rx_feed(&rx, pipe, buf, len, bt_gatt_get_mtu(conn) - 3 - FRAME_HDR_LEN,
			    k_uptime_get(), &m);
	/* as on the G2, whatever is written ends the wait for a fragment, and a fragment
	 * that leaves a message incomplete starts it again */
	k_timer_stop(&rx_wait_timer);
	if (res == FRAME_RX_MORE) {
		rx_wait[0] = pipe;
		rx_wait[1] = m.seq;
		rx_wait[2] = m.sid;
		k_timer_start(&rx_wait_timer, K_MSEC(FRAME_RX_TIMEOUT_MS), K_NO_WAIT);
	}
	switch (res) {
	case FRAME_RX_MSG:
		queue_msg(pipe, &m);
		break;
	case FRAME_RX_BAD:
		G1_LOG_ERR("phone rx sid 0x%02x seq %d: lost (crc)\n", m.sid, m.seq);
		queue_ack(pipe, m.seq, m.sid, FRAME_STATUS_ERR);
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

/* ---- the other lens ---- */

/* master: hands a phone message to the lens bus for the slave */
static int mirror_send(const struct link_msg *msg)
{
	uint8_t hdr[MIRROR_HDR_LEN] = {msg->pipe, msg->seq, msg->sid, msg->flags};
	int err = lens_bus_send(LENS_BUS_PHONE_MSG, hdr, sizeof(hdr), msg->payload, msg->len);

	if (err != 0 && err != -EAGAIN) {
		G1_LOG_ERR("phone sid 0x%02x seq %d not mirrored: %d\n", msg->sid, msg->seq, err);
	}
	if (err == 0 && mirror_lost != 0 && !lens_bus_peer_down()) {
		G1_LOG_ERR("the left lens answers again: %u phone messages were not mirrored\n",
			   mirror_lost);
		mirror_lost = 0;
	}
	return err;
}

/* the slave does not answer: what waits for it would only be given up message by message */
static void mirror_flush(void)
{
	struct link_msg *msg;
	unsigned int n = 0;

	while ((msg = k_fifo_get(&mirror_fifo, K_NO_WAIT)) != NULL) {
		k_free(msg);
		n++;
	}
	mirror_held_bytes = 0;
	if (n != 0) {
		mirror_lost += n;
		G1_LOG_ERR("the left lens does not answer: %u phone messages not mirrored\n", n);
	}
}

/* master, work thread: the waiting messages go to the lens bus, as many as it takes */
static void mirror_drain(void)
{
	struct link_msg *msg;

	while ((msg = k_fifo_peek_head(&mirror_fifo)) != NULL) {
		if (lens_bus_peer_down()) {
			mirror_flush();
			return;
		}
		if (mirror_send(msg) == -EAGAIN) {
			/* the room callback wakes the thread when the bus has delivered one */
			return;
		}
		k_fifo_get(&mirror_fifo, K_NO_WAIT);
		mirror_held_bytes -= sizeof(*msg) + msg->len;
		k_free(msg);
	}
}

/*
 * master: a phone message that passed the checks goes to the slave as well (which ones:
 * services_mirrored()), behind those that wait already. True: the lens bus has no room
 * for it now; the caller hands it to mirror_hold() once it is handled.
 */
static bool mirror_to_slave(const struct link_msg *msg)
{
	if (is_master() != 1 || !services_mirrored(msg)) {
		return false;
	}
	return !k_fifo_is_empty(&mirror_fifo) || mirror_send(msg) == -EAGAIN;
}

/* master: keeps a handled phone message for the lens bus, or frees it */
static void mirror_hold(struct link_msg *msg)
{
	size_t size = sizeof(*msg) + msg->len;

	if (lens_bus_peer_down()) {
		/* the bus holds the messages it is trying the slave with */
		mirror_lost++;
		k_free(msg);
		mirror_flush();
		return;
	}
	if (mirror_held_bytes + size > MIRROR_HOLD_BYTES_MAX) {
		G1_LOG_ERR(
			"phone sid 0x%02x seq %d not mirrored: %u bytes wait for the left lens\n",
			msg->sid, msg->seq, (unsigned int)mirror_held_bytes);
		k_free(msg);
		return;
	}
	mirror_held_bytes += size;
	k_fifo_put(&mirror_fifo, msg);
}

/* Lens bus thread: queues a message of the other lens for the work thread, waiting a
 * while for room. */
static void peer_queue(uint8_t origin, const uint8_t *hdr, const uint8_t *payload, size_t len)
{
	size_t size = sizeof(struct link_msg) + len;
	int64_t until = k_uptime_get() + PEER_QUEUE_WAIT_MS;
	struct link_msg *msg = NULL;
	bool reserved = false;
	k_spinlock_key_t key;

	for (;;) {
		key = k_spin_lock(&rx_lock);
		if (peer_queued_bytes + size <= PEER_QUEUE_BYTES_MAX) {
			peer_queued_bytes += size;
			reserved = true;
		}
		k_spin_unlock(&rx_lock, key);
		if (reserved || k_uptime_get() >= until) {
			break;
		}
		k_sem_take(&peer_space, K_MSEC(100));
	}
	if (reserved) {
		msg = k_malloc(size);
	}
	if (msg == NULL) {
		if (reserved) {
			key = k_spin_lock(&rx_lock);
			peer_queued_bytes -= size;
			k_spin_unlock(&rx_lock, key);
		}
		G1_LOG_ERR("lens message (origin %d, %d bytes) dropped: no room\n", origin,
			   (int)len);
		return;
	}
	msg->pipe = hdr[0];
	msg->seq = hdr[1];
	msg->sid = hdr[2];
	msg->flags = hdr[3];
	msg->len = (uint16_t)len;
	msg->origin = origin;
	memcpy(msg->payload, payload, len);
	k_fifo_put(&peer_fifo, msg);
	if (link_ctx != NULL) {
		k_sem_give(&link_ctx->rx_sem);
	}
}

/* slave, lens bus thread: a phone message the master mirrored */
static void peer_phone_msg(const uint8_t *data, size_t len)
{
	if (is_master() != 2 || len < MIRROR_HDR_LEN || len - MIRROR_HDR_LEN > FRAME_PAYLOAD_MAX) {
		return;
	}
	peer_queue(LINK_FROM_MASTER, data, data + MIRROR_HDR_LEN, len - MIRROR_HDR_LEN);
}

/* master, lens bus thread: an event the slave raised */
static void peer_event(const uint8_t *data, size_t len)
{
	static const uint8_t hdr[MIRROR_HDR_LEN] = {PIPE_CONTROL, 0, 0, 0};

	if (is_master() != 1 || len == 0 || len > PEER_EVENT_MAX) {
		return;
	}
	peer_queue(LINK_FROM_SLAVE, hdr, data, len);
}

/* slave: an event for the phone goes to the master, which reports it */
static bool event_to_master(const uint8_t *data, uint16_t len)
{
	int err;

	if (is_master() != 2 || !services_event_for_master(data, len)) {
		return false;
	}
	if (link_quiet()) {
		/* raised while the master's own copy of a message is handled here: the master
		 * raises it itself */
		return true;
	}
	err = lens_bus_send(LENS_BUS_EVENT, NULL, 0, data, len);
	if (err) {
		G1_LOG_ERR("event 0x%02x 0x%02x not sent to the master: %d\n", data[0], data[1],
			   err);
	}
	/* the master's app state follows the event: so does this lens's, quietly */
	if (k_current_get() == work_tid) {
		quiet++;
		services_event_follow(data, len);
		quiet--;
	}
	return true;
}

static void handle_peer(struct ble_context *ctx, struct link_msg *msg)
{
	switch (msg->origin) {
	case LINK_FROM_MASTER:
		quiet++;
		services_handle(ctx, msg);
		quiet--;
		break;
	case LINK_FROM_SLAVE:
		services_peer_event(msg->payload, msg->len);
		break;
	default:
		break;
	}
}

bool link_process_pending(struct ble_context *ctx)
{
	uint8_t ack[ACK_LEN];
	struct link_msg *msg;
	bool handled = false;
	bool held;
	k_spinlock_key_t key;

	work_tid = k_current_get();
	for (;;) {
		mirror_drain();
		if (k_msgq_get(&ack_msgq, ack, K_NO_WAIT) == 0) {
			send_control(ack[0], ack[1], ack[2], ack[3]);
			handled = true;
			continue;
		}
		msg = k_fifo_get(&rx_fifo, K_NO_WAIT);
		if (msg != NULL) {
			key = k_spin_lock(&rx_lock);
			rx_queued_bytes -= sizeof(*msg) + msg->len;
			k_spin_unlock(&rx_lock, key);
			/* the slave's copy first, as far as the bus takes it: what the
			 * handler sends the slave itself (hub pages) follows it */
			held = mirror_to_slave(msg);
			services_handle(ctx, msg);
			if (held) {
				mirror_hold(msg);
			} else {
				k_free(msg);
			}
		} else {
			msg = k_fifo_get(&peer_fifo, K_NO_WAIT);
			if (msg == NULL) {
				break;
			}
			handle_peer(ctx, msg);
			key = k_spin_lock(&rx_lock);
			peer_queued_bytes -= sizeof(*msg) + msg->len;
			k_spin_unlock(&rx_lock, key);
			k_free(msg);
			k_sem_give(&peer_space);
		}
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

	if (link_quiet()) {
		return 0;
	}
	if (link_updating() && (sid < SID_OTA_CMD || sid > SID_OTA_EXPORT_DATA)) {
		return 0;
	}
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

static int send_control(uint8_t pipe, uint8_t seq, uint8_t sid, uint8_t status)
{
	int err;

	if (link_quiet()) {
		return 0;
	}
	if (link_conn == NULL || pipe >= PIPE_COUNT || !pipes[pipe].notify_enabled) {
		return -ENOTCONN;
	}
	k_mutex_lock(&tx_mutex, K_FOREVER);
	tx_pipe = (enum link_pipe)pipe;
	err = frame_send_control(notify_write, FRAME_DIR_TO_PHONE, seq, sid, status);
	k_mutex_unlock(&tx_mutex);
	return err;
}

int link_ack(const struct link_msg *req, uint8_t status)
{
	return send_control(req->pipe, req->seq, req->sid, status);
}

/* ---- the glasses' own reports ---- */

/*
 * The context's write function: a report packet (report.c) for the phone. On the slave
 * the master reports most of them (event_to_master()); the others go to the services.
 * Without a phone the packet is dropped, but for the one event that is heard then.
 */
static int link_write(const uint8_t *data, uint16_t len)
{
	if (event_to_master(data, len)) {
		return 0;
	}
	if (!link_active() && !services_event_without_phone(data, len)) {
		return -1;
	}
	services_event(data, len);
	return 0;
}

/* ---- the firmware's own report queue to the BLE work thread ---- */

int enqueue_bt_data(void *data, uint8_t len)
{
	struct bt_data_msg msg;
	int err;

	memset(&msg, 0, sizeof(msg));
	if (k_msgq_num_used_get(&bt_data_msgq) == BT_DATA_MSGQ_MAX) {
		k_msgq_get(&bt_data_msgq, &msg, K_NO_WAIT);
		G1_LOG_ERR("enqueue_bt_data drop package! \n");
	}
	msg.len = MIN(len, sizeof(msg.data));
	memcpy(msg.data, data, msg.len);
	err = k_msgq_put(&bt_data_msgq, &msg, K_NO_WAIT);
	if (err) {
		G1_LOG_ERR("enqueue_bt_data failed !\n");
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
	link_ctx = ctx;
	k_timer_init(&rx_wait_timer, rx_wait_expired, NULL);
	services_init();
	lens_bus_register(LENS_BUS_PHONE_MSG, peer_phone_msg);
	lens_bus_register(LENS_BUS_EVENT, peer_event);
	/* room on the lens bus: the work thread sends what waits (mirror_drain()) */
	lens_bus_on_room(link_kick);
	lens_bus_init();
}
