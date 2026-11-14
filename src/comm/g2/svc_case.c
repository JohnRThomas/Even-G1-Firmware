/*
 * Phone protocol: the charging case (0x81).
 */
#include "comm/g2/service.h"
#include "services/production_test/production_test.h"

static void handle_case(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	struct pb_writer w;
	size_t mark;

	/* {3:{}} asks for the case battery; the reply is {3:{1 soc}} */
	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, 3);
	pb_put_varint(&w, 1, get_pt_level());
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

G2_SERVICE_DEFINE(glasses_case, .sid = SID_CASE, .handle = handle_case);
