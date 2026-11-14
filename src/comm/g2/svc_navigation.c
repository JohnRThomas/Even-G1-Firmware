/*
 * Phone protocol: navigation (0x08) on the G1 navigation screen.
 */
#include <string.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

static void nav_sub(struct ble_context *ctx, uint8_t sub, const uint8_t *payload, uint8_t len)
{
	put_chunk_hdr(BLE_CMD_NAVIGATION_INFO, sub, 0, 0);
	if (len) {
		memcpy(&pkt[5], payload, len);
	} else {
		pkt[5] = 0;
		len = 1;
	}
	set_pkt_len(5 + len);
	g1_send(ctx, 5 + len);
}

/* appends a NUL-terminated string field of at most `max` bytes */
static uint16_t put_cstr(uint8_t *dst, const uint8_t *msg, uint32_t len, uint32_t num, uint8_t max)
{
	size_t n = pb_get_string(msg, len, num, (char *)dst, max);

	if (n == 0) {
		memcpy(dst, "--", 3);
		n = 2;
	}
	return (uint16_t)(n + 1);
}

static void handle_navigation(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;
	uint32_t err = 0;

	switch (cmd) {
	case 0: /* heartbeat */
		if (g1_running.nav_running) {
			nav_sub(ctx, 4, NULL, 0);
		}
		break;
	case 5: /* start */
		switch_app(ctx, APP_NAVIGATION);
		nav_sub(ctx, 0, NULL, 0);
		g1_running.nav_running = true;
		break;
	case 7: {
		/* BASIC_INFO {1 direction, 2 distance, 3 roadName, 4 spendTime, 5 remainDistance, 6
		 * eta, 7 speed} */
		uint8_t body[5 + 5 * 0x40];
		uint16_t n = 5;
		uint16_t x = 240, y = 60;

		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		body[0] = (uint8_t)pb_get_varint(sub, sub_len, 1, 0);
		memcpy(&body[1], &x, 2);
		memcpy(&body[3], &y, 2);
		n += put_cstr(&body[n], sub, sub_len, 4, 0x17); /* time remaining */
		n += put_cstr(&body[n], sub, sub_len, 5, 0x17); /* distance remaining */
		n += put_cstr(&body[n], sub, sub_len, 3, 0x3f); /* road name */
		n += put_cstr(&body[n], sub, sub_len, 2, 0x17); /* distance to the turn */
		n += put_cstr(&body[n], sub, sub_len, 7, 0x17); /* speed */
		if (!g1_running.nav_running) {
			switch_app(ctx, APP_NAVIGATION);
			nav_sub(ctx, 0, NULL, 0);
			g1_running.nav_running = true;
		}
		nav_sub(ctx, 1, body, (uint8_t)n);
		break;
	}
	case 11: { /* arrived */
		uint8_t body[2 + 8] = {1, 'A', 'r', 'r', 'i', 'v', 'e', 'd', 0, 0};

		nav_sub(ctx, 6, body, 9);
		break;
	}
	case 12: /* stop */
		if (g1_running.nav_running) {
			nav_sub(ctx, 5, NULL, 0);
		}
		g1_running.nav_running = false;
		if (g1_running.app == APP_NAVIGATION) {
			g1_running.app = APP_NONE;
		}
		break;
	case 8:
	case 9:
		/* map bitmaps use a different pixel format from the G1 maps */
		err = RESULT_NOT_SUPPORT;
		break;
	default:
		break;
	}
	reply_result(msg, cmd, magic, 3, 1, err);
}

/* the running app exited (G1 event 0x00, routed while navigation runs) */
static void navigation_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	if (pkt_in[0] == BLE_CMD_EVENT && pkt_in[1] == 0x00) {
		struct pb_writer w;

		reply_begin(&w, 13, link_next_seq());
		link_notify(SID_NAVIGATION, w.buf, w.len);
		g1_running.nav_running = false;
	}
}

G2_SERVICE_DEFINE(navigation, .sid = SID_NAVIGATION, .handle = handle_navigation,
		  .event = navigation_event);
