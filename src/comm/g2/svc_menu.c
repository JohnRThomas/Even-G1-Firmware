/*
 * Phone protocol: menu (0x03). The G1 has no on-glasses app menu.
 */
#include "comm/g2/service.h"

static void handle_menu(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;

	/* the G1 has no on-glasses app menu; the list is accepted */
	reply_begin(&w, 1, magic);
	pb_put_bytes(&w, 4, NULL, 0);
	reply_send(msg, &w);
}

G2_SERVICE_DEFINE(menu, .sid = SID_MENU, .handle = handle_menu);
