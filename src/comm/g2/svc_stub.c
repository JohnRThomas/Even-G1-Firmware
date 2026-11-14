/*
 * Phone protocol: the services without a handler of their own, which are acknowledged
 * only. apps_handle() (service.c) passes every service id without a registered
 * service here.
 */
#include "system/logging.h"
#include "comm/g2/service.h"

void handle_stub(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;

	/* echo cmd + magic */
	G1_LOG_INF("phone sid 0x%02x cmd %u: acknowledged only\n", msg->sid, cmd);
	reply_begin(&w, cmd, magic);
	reply_send(msg, &w);
}
