/*
 * Phone protocol: tracepoint (0x11, tracepoint_Cmd_list), the app's collection of
 * the glasses' usage-analytics files ("R:t<n>" = /log/tp/tp_<n>.bin). This
 * firmware records no tracepoints: the list is empty, the delete of a file fails
 * (there is no such file) and the delete of all of them succeeds with nothing to do.
 * A pull of a tracepoint file (file export, type 3) finds no file
 * (svc_file_export.c).
 */
#include "comm/g2/service.h"

/* tracepoint_Cmd_list */
enum tracepoint_cmd {
	TP_HEARTBEAT = 0,  /* TRACEPOINT_CONNECT_HEART_PACKET: not answered */
	TP_FILE_LIST = 1,  /* TRACEPOINT_REQUEST_FILE_NAME -> {3 {1 names}} */
	TP_DELETE = 2,     /* TRACEPOINT_DELETE_FILE_NAME {4 {1 name}} -> {5 {1 failed}} */
	TP_DELETE_ALL = 3, /* TRACEPOINT_DELETE_ALL_FILE -> {5 {1 failed}} */
};

static void handle_tracepoint(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			      uint32_t magic)
{
	switch (cmd) {
	case TP_FILE_LIST:
		reply_sub(msg, cmd, magic, 3, NULL, 0);
		break;
	case TP_DELETE:
		/* without its delMsg: "tracepoint delete file missing del_msg", nothing sent
		 * (G2 0x60d1f8) */
		if (pb_get_bytes(msg->payload, msg->len, 4, &(uint32_t){0}) == NULL) {
			break;
		}
		__fallthrough;
	case TP_DELETE_ALL:
		/* tracepoint_common_rsp_msg {1 failed}: 1 when a named file is not there */
		reply_result(msg, cmd, magic, 5, 1, cmd == TP_DELETE);
		break;
	default:
		break;
	}
}

G2_SERVICE_DEFINE(tracepoint, .sid = SID_TRACEPOINT, .handle = handle_tracepoint);
