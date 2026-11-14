/*
 * Phone protocol: the G1 side shared by the content services (g1_bridge.h).
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/ble/proto.h"
#include "comm/g2/g1_bridge.h"

static struct {
	/* a text page sent to a closed screen is repeated once the screen is open */
	char page_text[G1_TEXT_MAX + 1];
	uint16_t page_len;
	uint8_t page_status;
	bool page_resend;
	bool page_mirrored; /* it came from the master, not from this lens's phone */
} st;

struct g1_running_app g1_running;

uint8_t pkt[G1_PKT_MAX];
static uint8_t g1_seq;
static struct k_timer page_timer;
static volatile bool page_timer_fired;
#define PAGE_RESEND_MS 400
uint8_t scratch[SCRATCH_SIZE];
char *const scratch_text = (char *)scratch;

/* ---- G1 packet helpers ---- */

uint8_t next_g1_seq(void)
{
	g1_seq++;
	if (g1_seq == 0) {
		g1_seq = 1;
	}
	return g1_seq;
}

uint8_t g1_send(struct ble_context *ctx, uint16_t len)
{
	return g1_cmd(ctx, pkt, len, NULL, NULL);
}

/* [cmd, u16 len, seq, sub, u16 total, u16 idx] header of the chunked G1 commands */
void put_chunk_hdr(uint8_t cmd, uint8_t sub, uint16_t total, uint16_t idx)
{
	pkt[0] = cmd;
	pkt[3] = next_g1_seq();
	pkt[4] = sub;
	pkt[5] = (uint8_t)total;
	pkt[6] = (uint8_t)(total >> 8);
	pkt[7] = (uint8_t)idx;
	pkt[8] = (uint8_t)(idx >> 8);
}

void set_pkt_len(uint16_t len)
{
	pkt[1] = (uint8_t)len;
	pkt[2] = (uint8_t)(len >> 8);
}

/* Sends a chunked sub-command whose payload starts at byte 9. */
void g1_send_chunked(struct ble_context *ctx, uint8_t cmd, uint8_t sub, const uint8_t *payload,
		     uint16_t len)
{
	uint16_t total = (len + G1_SUBCMD_CHUNK - 1) / G1_SUBCMD_CHUNK;
	uint8_t seq = next_g1_seq();

	if (total == 0) {
		total = 1;
	}
	for (uint16_t idx = 1; idx <= total; idx++) {
		uint16_t off = (idx - 1) * G1_SUBCMD_CHUNK;
		uint16_t n = len - off < G1_SUBCMD_CHUNK ? len - off : G1_SUBCMD_CHUNK;

		put_chunk_hdr(cmd, sub, total, idx);
		pkt[3] = seq;
		memcpy(&pkt[9], payload + off, n);
		set_pkt_len(9 + n);
		g1_send(ctx, 9 + n);
	}
}

/* Text stream commands 0x0d / 0x0f / 0x4e: [cmd, seq, total, idx, status, char_pos BE, (scroll,
 * pages), text] */
void g1_text_stream(struct ble_context *ctx, uint8_t cmd, uint8_t status, const char *text,
		    uint16_t len, uint8_t scroll_pct, uint8_t pages)
{
	uint8_t hdr = cmd == BLE_CMD_TEXT_SET ? 9 : 7;
	uint8_t total = (uint8_t)((len + G1_TEXT_CHUNK - 1) / G1_TEXT_CHUNK);
	uint8_t seq = next_g1_seq();

	if (len > G1_TEXT_MAX) {
		len = G1_TEXT_MAX;
	}
	if (total == 0) {
		total = 1;
	}
	/* the text screen draws its "listening" prompt when it opens and the text on the
	 * next update, so a page sent to a closed screen is repeated a little later */
	if (cmd == BLE_CMD_TEXT_SET && get_dashboard_state()->dash_buf->type <= 6) {
		memcpy(st.page_text, text, len);
		st.page_len = len;
		st.page_status = status;
		st.page_resend = true;
		st.page_mirrored = link_mirrored();
		page_timer_fired = false;
		k_timer_start(&page_timer, K_MSEC(PAGE_RESEND_MS), K_NO_WAIT);
	}
	for (uint8_t idx = 0; idx < total; idx++) {
		uint16_t off = idx * G1_TEXT_CHUNK;
		uint16_t n = len - off < G1_TEXT_CHUNK ? len - off : G1_TEXT_CHUNK;

		pkt[0] = cmd;
		pkt[1] = seq;
		pkt[2] = total;
		pkt[3] = idx;
		pkt[4] = status;
		pkt[5] = 0;
		pkt[6] = 0;
		if (hdr == 9) {
			pkt[7] = scroll_pct;
			pkt[8] = pages;
		}
		memcpy(&pkt[hdr], text + off, n);
		g1_send(ctx, hdr + n);
	}
}

/* Copies a protobuf string field into a fixed C buffer. */
void field_string(const uint8_t *msg, uint32_t len, uint32_t num, char *out, size_t size)
{
	pb_get_string(msg, len, num, out, size);
}

/* Appends a [tag, len, bytes] TLV with a one-byte length. */
uint16_t put_tlv(uint8_t *dst, uint8_t tag, const char *s, uint8_t max)
{
	uint8_t n = (uint8_t)strlen(s);

	if (n > max) {
		n = max;
	}
	dst[0] = tag;
	dst[1] = n;
	memcpy(&dst[2], s, n);
	return 2 + n;
}

void exit_running_app(struct ble_context *ctx)
{
	g1_simple(ctx, BLE_CMD_BITMAP_HIDE, 0, 0, 0, 0, 0);
	g1_running.app = APP_NONE;
}

/* One G1 app runs at a time: leaving the current one before another starts. */
void switch_app(struct ble_context *ctx, enum app_id app)
{
	if (g1_running.app != APP_NONE && g1_running.app != app) {
		exit_running_app(ctx);
		g1_running.hub_page_shown = false;
		g1_running.tp_started = false;
		g1_running.nav_running = false;
	}
	g1_running.app = app;
}

void mic(struct ble_context *ctx, bool on)
{
	g1_simple(ctx, BLE_CMD_MICROPHONE_SET, 1, on ? 1 : 0, 0, 0, 0);
}

/* float (fixed32) protobuf field as a C float, or dflt */
float field_float(const uint8_t *msg, uint32_t len, uint32_t num, float dflt)
{
	struct pb_field f;
	float v;
	uint32_t bits;

	if (!pb_find(msg, len, num, &f) || f.wire != PB_WIRE_FIXED32) {
		return dflt;
	}
	bits = (uint32_t)f.varint;
	memcpy(&v, &bits, sizeof(v));
	return v;
}

/* ---- microphone stream ---- */

void send_audio_packet(const uint8_t *lc3, uint16_t len, uint8_t seq)
{
	/* 205 bytes: 5 x 40-byte LC3 frames, u16 energy, s16 direction (degrees), u8 counter */
	uint8_t out[205];

	if (len != 200) {
		return;
	}
	memcpy(out, lc3, 200);
	out[200] = 0;
	out[201] = 0;
	out[202] = 0;
	out[203] = 0;
	out[204] = seq;
	link_send_audio_raw(out, sizeof(out));
}

/* ---- text page resend ---- */

static void page_timer_expiry(struct k_timer *timer)
{
	page_timer_fired = true;
	link_kick();
}

void g1_bridge_init(void)
{
	memset(&st, 0, sizeof(st));
	memset(&g1_running, 0, sizeof(g1_running));
	k_timer_init(&page_timer, page_timer_expiry, NULL);
}

void g1_bridge_tick(struct ble_context *ctx)
{
	if (st.page_resend && page_timer_fired) {
		st.page_resend = false;
		if ((link_authenticated() || st.page_mirrored) &&
		    get_dashboard_state()->dash_buf->type > 6) {
			g1_text_stream(ctx, BLE_CMD_TEXT_SET, st.page_status, st.page_text,
				       st.page_len, 0, 1);
		}
	}
}
