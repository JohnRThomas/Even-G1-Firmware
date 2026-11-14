/*
 * Phone protocol: module configure (0x20), the interface language and the dashboard's
 * auto-close time.
 */
#include "comm/ble/proto.h"
#include "comm/g2/service.h"

static struct {
	uint16_t screen_off_s;
	uint8_t language;
} mc = {.screen_off_s = 30};

/* G2 language index -> G1 language code (gui_strings.c) */
static uint8_t g1_language(uint32_t app_index)
{
	static const uint8_t map[] = {
		[0] = 0,  /* English */
		[1] = 6,  /* German */
		[2] = 5,  /* French */
		[3] = 7,  /* Spanish */
		[4] = 14, /* Italian */
		[5] = 3,  /* Japanese */
		[6] = 1,  /* Chinese (traditional): the one Chinese table */
		[7] = 1,  /* Chinese (simplified) */
		[8] = 4,  /* Korean */
	};

	return app_index < ARRAY_SIZE(map) ? map[app_index] : 0;
}

static void handle_module_config(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				 uint32_t magic)
{
	struct pb_writer w;
	const uint8_t *sub;
	uint32_t sub_len;
	size_t mark;

	switch (cmd) {
	case 0: {
		/* {3:{1 languageIndex}}: UI language */
		uint8_t a[1];

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		mc.language = (uint8_t)pb_get_varint(sub, sub_len, 1, 0);
		a[0] = g1_language(mc.language);
		g1_subcmd(ctx, BLE_CMD_LANGUAGE_SET, 0, 1, a, 1, NULL, NULL);
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 3, sub, sub_len);
		reply_send(msg, &w);
		break;
	}
	case 1:
		/* read the dashboard auto-close time */
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 4);
		pb_put_varint(&w, 1, mc.screen_off_s);
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		break;
	case 2:
		/* set it; the G1 dashboard has no such timer, the value is kept for read-back */
		sub = pb_get_bytes(msg->payload, msg->len, 4, &sub_len);
		mc.screen_off_s = (uint16_t)pb_get_varint(sub, sub_len, 1, mc.screen_off_s);
		reply_begin(&w, cmd, magic);
		pb_put_bytes(&w, 4, sub, sub_len);
		reply_send(msg, &w);
		break;
	default:
		link_ack(msg, FRAME_STATUS_OK);
		break;
	}
}

G2_SERVICE_DEFINE(module_config, .sid = SID_MODULE_CONFIG, .handle = handle_module_config);
