/*
 * Phone protocol: dashboard extension (0x1F), the watchface layout file. The app uploads
 * the watchface the user saved (where the clock sits, what is beside it, the widget
 * carousel) as a DashboardExtLayoutConfigureFile. Every message is a DashboardExtPackage
 * {1 cmdId, 2 magicRandom, cmdId + 3: the message of that command}:
 *   0 APP_REQUEST_PB_FILE_INFO    -> 1 OS_RESPONSE_PB_FILE_INFO {1 exists, 2 version, 3 hash}
 *   2 APP_REQUEST_UPGRADE_PB_FILE -> 3 OS_RESPONSE_UPGRADE_CMD {1 status}, then the push
 *                                    4 OS_NOTIFY_PB_FILE_TRANSMIT_START {1: 1}
 *   5 APP_SEND_PB_FILE_DATA {1 sessionId, 2 totalSize, 3 compressMode, 4 fragmentIndex,
 *     5 fragmentPacketSize, 6 rawData} -> 6 OS_RESPONSE_PB_FILE_DATA {1-5 echoed, 6 status},
 *     after the last fragment the push 7 OS_NOITFY_PB_FILE_UPDATE_SUCCESS {1: 0 done,
 *     1 failed}
 * The pushes carry the magic of the upgrade request. The glasses' own commands, unknown
 * ones and a data command without its message are not answered.
 *
 * What a G2 does (dashboard_ext.c, 0x519a82..0x51b2e8), and this does:
 * - the upgrade request closes the dashboard and keeps every screen from starting for up to
 *   10 s (DispStartBlocking), the transfer notice follows 800 ms later;
 * - the fragments come in order from index 0, up to 20480 bytes in all; any fragment out of
 *   line empties what was received and is answered with status 1;
 * - the complete file is stored as it is, without a look at its content (a compressed one is
 *   not stored: the update notice says failed);
 * - the update is reported done once BOTH lenses hold the file; then the block ends and the
 *   dashboard starts with the new layout;
 * - the info request tells whether a file is held and, when it decodes, its version and hash;
 * - the layout is checked when the dashboard is built, and one a G2 refuses falls back to the
 *   built-in layout (apply_layout()).
 *
 * Both lenses: the file is on the external flash of each (services/storage/watchface_store.c)
 * and read at start-up. The phone's messages are the right lens's only; it copies the file
 * to the left one over the lens bus, a chunk at a time, each asked for by the left lens (the
 * bus is reliable but slow, and a message it gives up is asked for again):
 *   right -> left  STATE {length, CRC-32}    what the right lens holds; sent after an upload,
 *                                            and whenever the dashboard closes
 *   left -> right  WANT {offset}             the left lens lacks that file: the next chunk
 *   right -> left  DATA {offset, length, CRC-32, bytes}
 *   left -> right  HAVE {length, CRC-32}     the left lens holds it (now, or already)
 *   right -> left  DASHBOARD {record}        not the file's: the dashboard's view and its
 *                                            calendar expiry (svc_dashboard.c), which share
 *                                            this lens bus channel
 * A G2 compares the two copies when the dashboard closes too, and deletes both when they
 * differ, leaving the repair to the app's next upload; here the right lens's copy wins.
 *
 * The dashboard draws from the layout (ui/screens/dashboard_g2.c): where the watch face
 * stands, the tiles and their order, and of the watch face layouts 1 and 2 with their clock
 * style and complications, and layout 3. Layout 4 (world clocks) is checked as a G2 checks it
 * and drawn as the built-in face.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include "comm/esb/lens_bus.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "main.h"
#include "services/storage/watchface_store.h"
#include "system/logging.h"
#include "ui/screen_ids.h"

enum ext_cmd {
	EXT_INFO = 0,
	EXT_UPGRADE = 2,
	EXT_TRANSMIT_START = 4,
	EXT_DATA = 5,
	EXT_UPDATE_DONE = 7,
};

/* OsStatus, and the cmd of OsNotifyPbFileUpdate */
#define EXT_OK     0
#define EXT_FAILED 1

#define START_NOTICE_MS 800   /* the transfer notice after the upgrade request */
#define START_BLOCK_MS  10000 /* DispStartBlockingEn(10000) */
#define RESYNC_MS       2000  /* the left lens is asked again while the notice waits for it */
#define NOTICE_MAX_MS   30000 /* ... and no longer than this */
#define POLL_MS         200   /* the tick while a notice is due or owed */
#define LAYOUT_FILE_MAX 4096  /* a larger file is kept and not loaded (0x51aed8) */

/* DashboardExtLayoutConfigureFile.pos */
#define POS_CENTER 1
#define POS_MAX    2

/* lens bus messages: [op, u32 ... little endian] */
enum wf_op {
	WF_STATE = 1,
	WF_WANT = 2,
	WF_DATA = 3,
	WF_HAVE = 4,
	/* the dashboard's own records (svc_dashboard.c), the op before them */
	WF_DASHBOARD = 5,
};
#define WF_CHUNK    1024
#define WF_DATA_HDR 13 /* op, offset, length, CRC-32 */

/* a lens bus message on its way from the bus thread to the work thread */
struct wf_peer_msg {
	void *fifo_reserved;
	uint16_t len;
	uint8_t data[];
};

static struct {
	/* the file held */
	bool exists;
	uint32_t len;
	uint32_t crc;
	char version[16]; /* pbFileVersion; empty when the file does not decode */
	char hash[32];    /* pbFileHashCode */
	/* the upload (right lens) */
	uint32_t magic;     /* of the upgrade request, carried by the pushes */
	int64_t start_due;  /* when the transfer notice is due; 0: none */
	int64_t owed_until; /* stored here: the update notice waits for the left lens; 0: no */
	int64_t sync_ms;    /* when the left lens was last told */
	bool dashboard_up;  /* at the last tick */
	/* no screen starts (display_start_blocked()), until block_until (k_uptime_get_32()) */
	bool blocked;
	uint32_t block_until;
	/* the file being received: from the phone, or (left lens) from the right lens */
	uint8_t *rx;
	uint32_t session, total, compress, last_idx, got;
	uint32_t rx_crc; /* left lens: of the file asked for */
} wf;

static K_FIFO_DEFINE(peer_fifo);
static struct k_timer wf_timer;

bool display_start_blocked(void)
{
	if (wf.blocked && (int32_t)(wf.block_until - k_uptime_get_32()) <= 0) {
		/* "DispStartBlocking timer expired, flag cleared" */
		wf.blocked = false;
	}
	return wf.blocked;
}

static void rx_drop(void)
{
	k_free(wf.rx);
	wf.rx = NULL;
	wf.got = 0;
}

/* ---- the layout ---- */

/* The values of the repeated enum field `num`, packed or one by one; returns how many there
 * are, of which the first `max` are in out. No value of these enums needs a second byte: one
 * that has it is given as 0xff, out of every range. */
static uint32_t get_list(const uint8_t *m, uint32_t len, uint32_t num, uint8_t *out, uint32_t max)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t n = 0;
	bool wide = false;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num != num) {
			continue;
		}
		if (f.wire == PB_WIRE_VARINT) {
			if (n < max) {
				out[n] = (uint8_t)MIN(f.varint, 0xff);
			}
			n++;
		}
		for (uint32_t i = 0; f.wire == PB_WIRE_BYTES && i < f.len; i++) {
			if (f.data[i] & 0x80) {
				wide = true;
				continue;
			}
			if (n < max) {
				out[n] = wide ? 0xff : f.data[i];
			}
			n++;
			wide = false;
		}
	}
	return n;
}

/*
 * The watchface part of a layout as dashboard_layout_set (0x576d9e -> 0x576a78) checks it:
 * the limits of the fields 1..3 of WatchfaceLayout1Cfg..4Cfg (0: not checked), each value
 * taken as a byte; of Layout2 the first three entries of its list (field 4) are components
 * too (0..9).
 */
static const uint8_t wf_limits[4][3] = {
	{2, 10, 10}, /* 1: clockType, leftSelect, rightSelect */
	{3, 2, 2},   /* 2: alignIndex, clockType, dateEn */
	{3, 2, 2},   /* 3: alignIndex, dateEn, temperatureEn */
	{3, 4, 0},   /* 4: alignIndex, worldClockCnt */
};
#define WF_COMPONENTS 10

static bool watchface_ok(const uint8_t *m, uint32_t len, struct dash_layout *l)
{
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *cfg = NULL;
	uint32_t cfg_len = 0;
	uint32_t kind = 0;
	uint8_t list[3];
	uint8_t v[3];
	uint32_t n = 0;

	/* watchfaceLayoutConfigure: a oneof of layout1Msg..layout4Msg, the last one counts */
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num >= 1 && f.num <= 4 && f.wire == PB_WIRE_BYTES) {
			kind = f.num;
			cfg = f.data;
			cfg_len = f.len;
		}
	}
	if (kind == 0) {
		return false;
	}
	for (uint32_t i = 0; i < 3; i++) {
		uint8_t limit = wf_limits[kind - 1][i];

		v[i] = (uint8_t)pb_get_varint(cfg, cfg_len, i + 1, 0);
		if (limit != 0 && v[i] >= limit) {
			return false;
		}
	}
	if (kind == 2) {
		n = MIN(get_list(cfg, cfg_len, 4, list, sizeof(list)), sizeof(list));
		for (uint32_t i = 0; i < n; i++) {
			if (list[i] >= WF_COMPONENTS) {
				return false;
			}
		}
	}
	/* what the watch faces read of it (layout1_create 0x5d4a0c, layout 2 0x5d5f94) */
	l->face = (uint8_t)kind;
	if (kind == 1) {
		l->clock = v[0];
		l->n_comp = 2;
		l->comp[0] = v[1];
		l->comp[1] = v[2];
	} else {
		l->align = v[0];
	}
	if (kind == 2) {
		l->clock = v[1];
		l->date = v[2];
		l->n_comp = (uint8_t)n;
		memcpy(l->comp, list, n);
	} else if (kind == 3) {
		l->date = v[1];
		l->temp = v[2];
	}
	return true;
}

/*
 * The layout of a decoded file to the dashboard, as dashboard_ext_apply_layout_pb_to_runtime
 * and dashboard_layout_set take it (firmware 2.3.2.14: 0x52024c, 0x57c452); false where they
 * fall back to the built-in layout: a pos above 2, a widget other than 0..4 and 6 (the note;
 * 5, USER_DEF, is none: the switch over widget_seq in 0x52024c, FUN_0057c108) among the ones
 * counted, no watchface or one out of range, the clock in the centre with widgets beside it.
 */
static bool apply_layout(const uint8_t *m, uint32_t len)
{
	uint32_t pos = (uint32_t)pb_get_varint(m, len, 3, 0) & 0xff;
	struct dash_layout l = {.pos = (uint8_t)pos};
	uint8_t *seq = l.seq;
	const uint8_t *face;
	uint32_t face_len;
	uint32_t count;

	if (pos > POS_MAX) {
		return false;
	}
	/* the smaller of widgetCount and the entries of widgetSeq, at most five */
	count = get_list(m, len, 6, seq, sizeof(l.seq));
	count = MIN(MIN(count, (uint32_t)pb_get_varint(m, len, 4, 0) & 0xff), sizeof(l.seq));
	for (uint32_t i = 0; i < count; i++) {
		if (!DASH_WIDGET_KNOWN(seq[i])) {
			return false;
		}
	}
	face = pb_get_bytes(m, len, 7, &face_len);
	if (face == NULL || (pos == POS_CENTER && count != 0) ||
	    !watchface_ok(face, face_len, &l)) {
		return false;
	}
	l.count = (uint8_t)count;
	memset(&l.seq[count], 0, sizeof(l.seq) - count);
	dashboard_set_layout(&l);
	return true;
}

/* Reads the file held: whether there is one, its version and hash, and its layout to the
 * dashboard (the built-in one when there is no file or a G2 would not take its layout). */
static void load_file(void)
{
	struct pb_field ver, hash;
	uint8_t *buf = NULL;
	bool applied = false;

	wf.version[0] = '\0';
	wf.hash[0] = '\0';
	wf.exists = watchface_store_find(&wf.len, &wf.crc) == 0;
	if (wf.exists && wf.len <= LAYOUT_FILE_MAX) {
		buf = k_malloc(wf.len);
	}
	/* a file decodes when its fields can be read and the two texts fit the G2's (15 and
	 * 31 bytes) */
	if (buf != NULL && watchface_store_read(0, buf, wf.len) == 0 && pb_valid(buf, wf.len) &&
	    (!pb_find(buf, wf.len, 1, &ver) || ver.len < sizeof(wf.version)) &&
	    (!pb_find(buf, wf.len, 2, &hash) || hash.len < sizeof(wf.hash))) {
		pb_get_string(buf, wf.len, 1, wf.version, sizeof(wf.version));
		pb_get_string(buf, wf.len, 2, wf.hash, sizeof(wf.hash));
		applied = apply_layout(buf, wf.len);
	}
	k_free(buf);
	if (!applied) {
		dashboard_set_layout(NULL);
	}
}

/* ---- the two lenses ---- */

static void peer_send(uint8_t op, uint32_t a, uint32_t b, uint32_t c, const uint8_t *data,
		      size_t len)
{
	uint8_t hdr[WF_DATA_HDR];
	int err;

	hdr[0] = op;
	sys_put_le32(a, &hdr[1]);
	sys_put_le32(b, &hdr[5]);
	sys_put_le32(c, &hdr[9]);
	err = lens_bus_send(LENS_BUS_WATCHFACE, hdr, sizeof(hdr), data, len);
	if (err) {
		G1_LOG_WRN("watchface: op %u to the other lens: %d\n", op, err);
	}
}

/* right lens: tells the left one what file there is */
static void peer_sync(void)
{
	wf.sync_ms = k_uptime_get();
	peer_send(WF_STATE, wf.exists ? wf.len : 0, wf.exists ? wf.crc : 0, 0, NULL, 0);
}

static void push(uint32_t cmd, uint32_t value)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, wf.magic);
	mark = pb_sub_begin(&w, cmd + 3);
	if (value != 0) {
		pb_put_varint(&w, 1, value);
	}
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_DASHBOARD_EXT, w.buf, w.len);
	}
}

/* One message of the other lens (work thread). */
static void peer_handle(const uint8_t *m, size_t len)
{
	uint32_t a, b, c;
	uint8_t *chunk;
	uint32_t n;

	if (len < WF_DATA_HDR) {
		return;
	}
	a = sys_get_le32(&m[1]);
	b = sys_get_le32(&m[5]);
	c = sys_get_le32(&m[9]);
	switch (m[0]) {
	case WF_STATE: /* a: length, b: CRC-32 */
		if (is_master() == 1) {
			break;
		}
		if (a == 0 && wf.exists) {
			watchface_store_erase();
			load_file();
		}
		if (a == (wf.exists ? wf.len : 0) && (a == 0 || b == wf.crc)) {
			rx_drop();
			peer_send(WF_HAVE, a, b, 0, NULL, 0);
			break;
		}
		/* the file is not here: asked for from its start, or from where a transfer
		 * of it has got to */
		if (wf.rx == NULL || wf.total != a || wf.rx_crc != b) {
			rx_drop();
			wf.rx = a <= WATCHFACE_FILE_MAX ? k_malloc(a) : NULL;
			wf.total = a;
			wf.rx_crc = b;
		}
		if (wf.rx != NULL) {
			peer_send(WF_WANT, wf.got, 0, 0, NULL, 0);
		}
		break;
	case WF_WANT: /* a: offset */
		if (is_master() != 1 || !wf.exists || a >= wf.len) {
			break;
		}
		n = MIN(WF_CHUNK, wf.len - a);
		chunk = k_malloc(n);
		if (chunk != NULL && watchface_store_read(a, chunk, n) == 0) {
			peer_send(WF_DATA, a, wf.len, wf.crc, chunk, n);
		}
		k_free(chunk);
		break;
	case WF_DATA: /* a: offset, b: length, c: CRC-32 */
		n = len - WF_DATA_HDR;
		if (is_master() == 1 || wf.rx == NULL || b != wf.total || c != wf.rx_crc ||
		    a != wf.got || n > wf.total - wf.got) {
			break;
		}
		memcpy(&wf.rx[wf.got], &m[WF_DATA_HDR], n);
		wf.got += n;
		if (wf.got < wf.total) {
			peer_send(WF_WANT, wf.got, 0, 0, NULL, 0);
			break;
		}
		if (crc32_ieee(wf.rx, wf.total) == wf.rx_crc &&
		    watchface_store_write(wf.rx, wf.total) == 0) {
			load_file();
			peer_send(WF_HAVE, wf.len, wf.crc, 0, NULL, 0);
		}
		rx_drop();
		break;
	case WF_HAVE: /* a: length, b: CRC-32 */
		if (is_master() != 1 || wf.owed_until == 0 || !wf.exists || a != wf.len ||
		    b != wf.crc) {
			break;
		}
		/* both lenses hold the file ("DASHBOARD_EXT_PB_FILE_UPDATE_SUCCESS_DATA_PACKET",
		 * 0x51a8c0): the block ends, the app is told, the dashboard starts */
		wf.owed_until = 0;
		wf.blocked = false;
		dashboard_request_show();
		push(EXT_UPDATE_DONE, EXT_OK);
		break;
	default:
		break;
	}
}

int dashboard_peer_send(const void *data, size_t len)
{
	uint8_t op = WF_DASHBOARD;

	return lens_bus_send(LENS_BUS_WATCHFACE, &op, sizeof(op), data, len);
}

/* lens bus thread */
static void peer_rx(const uint8_t *data, size_t len)
{
	struct wf_peer_msg *msg;

	if (len >= 1 && data[0] == WF_DASHBOARD) {
		dashboard_peer_rx(&data[1], len - 1);
		return;
	}
	msg = k_malloc(sizeof(*msg) + len);

	if (msg == NULL) {
		return;
	}
	msg->len = (uint16_t)len;
	memcpy(msg->data, data, len);
	k_fifo_put(&peer_fifo, msg);
	link_kick();
}

/* ---- the phone ---- */

/* One fragment {1 sessionId, 2 totalSize, 3 compressMode, 4 fragmentIndex, 6 rawData}
 * (handle_send_pb_file_data 0x51a264); returns the OsStatus and sets *done once the file is
 * complete. Whatever is refused empties the receive cache. */
static uint32_t receive_fragment(const uint8_t *m, uint32_t len, bool *done)
{
	uint32_t session = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t total = (uint32_t)pb_get_varint(m, len, 2, 0);
	uint32_t compress = (uint32_t)pb_get_varint(m, len, 3, 0);
	uint32_t idx = (uint32_t)pb_get_varint(m, len, 4, 0);
	const uint8_t *data;
	uint32_t n;

	data = pb_get_bytes(m, len, 6, &n);
	if (n == 0 || total == 0 || total > WATCHFACE_FILE_MAX) {
		goto drop;
	}
	if (wf.rx == NULL) {
		/* the first fragment of a file */
		if (idx != 0 || n > total) {
			goto drop;
		}
		wf.rx = k_malloc(total);
		if (wf.rx == NULL) {
			goto drop;
		}
		wf.session = session;
		wf.total = total;
		wf.compress = compress;
	} else if (session != wf.session || total != wf.total || compress != wf.compress ||
		   idx != wf.last_idx + 1 || n > wf.total - wf.got) {
		goto drop;
	}
	memcpy(&wf.rx[wf.got], data, n);
	wf.got += n;
	wf.last_idx = idx;
	*done = wf.got == wf.total;
	return EXT_OK;
drop:
	rx_drop();
	return EXT_FAILED;
}

/* The file is complete (check_layout_pb_recv_complete 0x519f6c): stored as it is and read
 * back; the app hears of it once the left lens has it too, or at once when it failed. */
static void file_received(void)
{
	bool ok = wf.compress == 0 && watchface_store_write(wf.rx, wf.total) == 0;

	rx_drop();
	if (!ok) {
		push(EXT_UPDATE_DONE, EXT_FAILED);
		return;
	}
	load_file();
	wf.owed_until = k_uptime_get() + NOTICE_MAX_MS;
	peer_sync();
	k_timer_start(&wf_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
}

static void handle_ext(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *m;
	uint32_t m_len;
	bool done = false;
	size_t mark;

	if (cmd != EXT_INFO && cmd != EXT_UPGRADE && cmd != EXT_DATA) {
		/* "received OS->APP cmd_id=%d, ignore" / "unknown cmd_id=%d" */
		return;
	}
	m = pb_get_bytes(msg->payload, msg->len, cmd + 3, &m_len);
	if (cmd == EXT_DATA && m == NULL) {
		/* "cmd APP_SEND_PB_FILE_DATA but which_msg_type=%d mismatch" */
		return;
	}
	reply_begin(&w, cmd + 1, magic);
	mark = pb_sub_begin(&w, cmd + 4);
	if (cmd == EXT_INFO) {
		if (wf.exists) {
			pb_put_varint(&w, 1, 1);
			if (wf.version[0] != '\0') {
				pb_put_string(&w, 2, wf.version);
			}
			if (wf.hash[0] != '\0') {
				pb_put_string(&w, 3, wf.hash);
			}
		}
	} else if (cmd == EXT_UPGRADE) {
		/* accepted (status 0): the dashboard closes and nothing starts for 10 s; the
		 * receive cache is emptied and the transfer announced 800 ms later (the tick) */
		wf.magic = magic;
		rx_drop();
		wf.owed_until = 0;
		wf.block_until = k_uptime_get_32() + START_BLOCK_MS;
		wf.blocked = true;
		wf.start_due = k_uptime_get() + START_NOTICE_MS;
		k_timer_start(&wf_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
	} else {
		uint32_t status = receive_fragment(m, m_len, &done);

		/* sessionId, totalSize, compressMode, fragmentIndex, fragmentPacketSize echoed */
		for (uint32_t f = 1; f <= 5; f++) {
			uint64_t v = pb_get_varint(m, m_len, f, 0);

			if (v != 0) {
				pb_put_varint(&w, f, v);
			}
		}
		if (status != EXT_OK) {
			pb_put_varint(&w, 6, status);
		}
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
	if (done) {
		file_received();
	}
}

static void wf_timer_kick(struct k_timer *timer)
{
	link_kick();
}

static void ext_tick(struct ble_context *ctx)
{
	bool up = get_dashboard_state()->dashboard_mode == SCREEN_DASHBOARD;
	struct wf_peer_msg *msg;
	int64_t now = k_uptime_get();

	while ((msg = k_fifo_get(&peer_fifo, K_NO_WAIT)) != NULL) {
		peer_handle(msg->data, msg->len);
		k_free(msg);
	}
	if (is_master() != 1) {
		return;
	}
	if (wf.start_due != 0 && now >= wf.start_due) {
		wf.start_due = 0;
		push(EXT_TRANSMIT_START, 1);
	}
	/* the copies are compared whenever the dashboard has closed (a G2: at its exit,
	 * dashboard_ext_report_pb_state_to_peer 0x51a0d2), and while the app waits for the
	 * left lens */
	if (wf.owed_until != 0 && now >= wf.owed_until) {
		wf.owed_until = 0;
	}
	if ((wf.dashboard_up && !up) || (wf.owed_until != 0 && now - wf.sync_ms >= RESYNC_MS)) {
		peer_sync();
	}
	wf.dashboard_up = up;
	if (wf.start_due == 0 && wf.owed_until == 0) {
		k_timer_stop(&wf_timer);
	}
}

static void ext_init(void)
{
	k_timer_init(&wf_timer, wf_timer_kick, NULL);
	lens_bus_register(LENS_BUS_WATCHFACE, peer_rx);
	load_file();
}

G2_SERVICE_DEFINE(dashboard_ext, .sid = SID_DASHBOARD_EXT, .handle = handle_ext, .tick = ext_tick,
		  .init = ext_init);
