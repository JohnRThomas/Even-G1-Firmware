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
 *     after the last fragment the push 7 OS_NOITFY_PB_FILE_UPDATE_SUCCESS {1 status}
 * As on the G2, fragments come in order from index 0, uncompressed, and any error drops
 * the file (status 1); the pushes carry the magic of the upgrade request. The file is held
 * in RAM: after a restart the app finds none and uploads it again.
 * Of the layout the G1 dashboard can follow one thing: a watchface that is the clock alone
 * (centred, no widget) gives the dashboard its minimal layout.
 */
#include <string.h>
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"

enum ext_cmd {
	EXT_INFO = 0,
	EXT_UPGRADE = 2,
	EXT_TRANSMIT_START = 4,
	EXT_DATA = 5,
	EXT_UPDATE_DONE = 7,
};

/* OsStatus */
#define EXT_OK     0
#define EXT_FAILED 1

/* DashboardExtLayoutConfigureFile.pos: DASHBOARD_WATCHFACE_POS_CENTER */
#define POS_CENTER 1

/* layout files are well under 100 bytes; the G2 takes up to 20 KiB */
#define FILE_MAX 512

static struct {
	bool exists;
	char version[16]; /* pbFileVersion of the file held */
	char hash[32];    /* pbFileHashCode */
	uint32_t magic;   /* of the upgrade request, carried by the pushes */
	/* the file being received */
	bool receiving;
	uint32_t session, total, compress, last_idx, got;
	uint8_t buf[FILE_MAX];
} wf;

static void push(uint32_t cmd, uint32_t status)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, wf.magic);
	mark = pb_sub_begin(&w, cmd + 3);
	if (status != 0) {
		pb_put_varint(&w, 1, status);
	}
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_DASHBOARD_EXT, w.buf, w.len);
	}
}

/*
 * The file received: DashboardExtLayoutConfigureFile {1 pbFileVersion, 2 pbFileHashCode,
 * 3 pos, 4 widgetCount, 6 widgetSeq, 7 watchfaceLayout}. The G2 refuses a centred clock
 * with widgets (and shows its default layout, the clock left of the widgets).
 */
static void load_file(void)
{
	bool clock_only = pb_get_varint(wf.buf, wf.got, 3, 0) == POS_CENTER &&
			  pb_get_varint(wf.buf, wf.got, 4, 0) == 0;

	pb_get_string(wf.buf, wf.got, 1, wf.version, sizeof(wf.version));
	pb_get_string(wf.buf, wf.got, 2, wf.hash, sizeof(wf.hash));
	wf.exists = true;
	dashboard_set_clock_only(clock_only);
}

/* One fragment {1 sessionId, 2 totalSize, 3 compressMode, 4 fragmentIndex, 6 rawData};
 * returns the OsStatus and sets *done once the file is complete. */
static uint32_t receive_fragment(const uint8_t *m, uint32_t len, bool *done)
{
	uint32_t session = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t total = (uint32_t)pb_get_varint(m, len, 2, 0);
	uint32_t compress = (uint32_t)pb_get_varint(m, len, 3, 0);
	uint32_t idx = (uint32_t)pb_get_varint(m, len, 4, 0);
	const uint8_t *data;
	uint32_t n;

	data = pb_get_bytes(m, len, 6, &n);
	if (n == 0 || total == 0 || total > sizeof(wf.buf)) {
		goto drop;
	}
	if (idx == 0) {
		wf.receiving = true;
		wf.session = session;
		wf.total = total;
		wf.compress = compress;
		wf.got = 0;
	} else if (!wf.receiving || session != wf.session || total != wf.total ||
		   compress != wf.compress || idx != wf.last_idx + 1) {
		goto drop;
	}
	if (wf.got + n > wf.total) {
		goto drop;
	}
	memcpy(&wf.buf[wf.got], data, n);
	wf.got += n;
	wf.last_idx = idx;
	*done = wf.got == wf.total;
	return EXT_OK;
drop:
	wf.receiving = false;
	return EXT_FAILED;
}

static void handle_ext(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *m;
	uint32_t m_len;
	bool done = false;
	size_t mark;

	if (cmd != EXT_INFO && cmd != EXT_UPGRADE && cmd != EXT_DATA) {
		/* the glasses' own commands: echoed */
		reply_begin(&w, cmd, magic);
		reply_send(msg, &w);
		return;
	}
	m = pb_get_bytes(msg->payload, msg->len, cmd + 3, &m_len);
	reply_begin(&w, cmd + 1, magic);
	mark = pb_sub_begin(&w, cmd + 4);
	if (cmd == EXT_INFO) {
		if (wf.exists) {
			pb_put_varint(&w, 1, 1);
			pb_put_string(&w, 2, wf.version);
			pb_put_string(&w, 3, wf.hash);
		}
	} else if (cmd == EXT_UPGRADE) {
		/* accepted (status 0); the transfer starts anew */
		wf.magic = magic;
		wf.receiving = false;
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

	if (cmd == EXT_UPGRADE) {
		push(EXT_TRANSMIT_START, 1);
	} else if (done) {
		wf.receiving = false;
		if (wf.compress == 0) {
			load_file();
		}
		push(EXT_UPDATE_DONE, wf.compress == 0 ? EXT_OK : EXT_FAILED);
	}
}

G2_SERVICE_DEFINE(dashboard_ext, .sid = SID_DASHBOARD_EXT, .handle = handle_ext);
