/*
 * Phone protocol: Even AI (0x07) on the G1 Even AI text page; the question is
 * recorded through the G1 microphone stream (g1_bridge.c).
 */
#include <string.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "comm/g2/g1_bridge.h"

static struct {
	char ai_text[G1_TEXT_MAX + 1];
	uint16_t ai_len;
} st;

enum ai_cmd {
	AI_CTRL = 1,
	AI_VAD = 2,
	AI_ASK = 3,
	AI_ANALYSE = 4,
	AI_REPLY = 5,
	AI_SKILL = 6,
	AI_PROMPT = 7,
	AI_EVENT = 8,
	AI_HEARTBEAT = 9,
	AI_CONFIG = 10,
	AI_COMM_RSP = 0xa1,
};

static void ai_notify(uint32_t cmd, uint32_t field, uint32_t value)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, link_next_seq());
	mark = pb_sub_begin(&w, field);
	pb_put_varint(&w, 1, value);
	pb_sub_end(&w, mark);
	if (!w.err) {
		link_notify(SID_EVEN_AI, w.buf, w.len);
	}
}

static void ai_exit(struct ble_context *ctx)
{
	mic(ctx, false);
	if (g1_running.app == APP_EVEN_AI) {
		exit_running_app(ctx);
	}
	st.ai_len = 0;
}

static void handle_even_ai(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	const uint8_t *sub;
	uint32_t sub_len;

	switch (cmd) {
	case AI_CTRL: {
		/* {1 status (2 ENTER, 3 EXIT)} */
		uint32_t status;

		sub = pb_get_bytes(msg->payload, msg->len, 3, &sub_len);
		status = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		if (status == 2) {
			switch_app(ctx, APP_EVEN_AI);
			st.ai_len = 0;
			mic(ctx, true);
		} else if (status == 3) {
			ai_exit(ctx);
		}
		reply_sub(msg, cmd, magic, 3, sub, sub_len);
		break;
	}
	case AI_ASK: {
		/* {4 text}: the recognised question */
		sub = pb_get_bytes(msg->payload, msg->len, 5, &sub_len);
		st.ai_len =
			(uint16_t)pb_get_string(sub, sub_len, 4, st.ai_text, sizeof(st.ai_text));
		mic(ctx, false);
		if (st.ai_len) {
			g1_text_stream(ctx, BLE_CMD_TEXT_SET, G1_TEXT_AI_STREAMING, st.ai_text,
				       st.ai_len, 0, 1);
		}
		st.ai_len = 0;
		g1_running.app = APP_EVEN_AI;
		reply_sub(msg, cmd, magic, 5, NULL, 0);
		break;
	}
	case AI_ANALYSE:
		reply_sub(msg, cmd, magic, 6, NULL, 0);
		break;
	case AI_REPLY: {
		/* {4 text chunk, 6 fTextEnd}: the answer, streamed */
		struct pb_field f;
		bool end;

		sub = pb_get_bytes(msg->payload, msg->len, 7, &sub_len);
		end = pb_get_varint(sub, sub_len, 6, 0) != 0;
		if (pb_find(sub, sub_len, 4, &f) && f.wire == PB_WIRE_BYTES) {
			uint16_t room = G1_TEXT_MAX - st.ai_len;
			uint16_t n = f.len < room ? f.len : room;

			memcpy(&st.ai_text[st.ai_len], f.data, n);
			st.ai_len += n;
			st.ai_text[st.ai_len] = '\0';
		}
		g1_text_stream(ctx, BLE_CMD_TEXT_SET,
			       end ? G1_TEXT_AI_COMPLETE : G1_TEXT_AI_STREAMING, st.ai_text,
			       st.ai_len, 0, 1);
		reply_sub(msg, cmd, magic, 7, NULL, 0);
		if (end) {
			ai_notify(AI_EVENT, 10, 2); /* STREAM_COMPLETE */
		}
		break;
	}
	case AI_HEARTBEAT: {
		/* keeps the G1 text page alive */
		put_chunk_hdr(BLE_CMD_EVENAI_STATUS, 5, 0, 0);
		pkt[5] = 0;
		set_pkt_len(6);
		g1_send(ctx, 6);
		sub = pb_get_bytes(msg->payload, msg->len, 11, &sub_len);
		reply_sub(msg, cmd, magic, 11, sub, sub_len);
		break;
	}
	case AI_CONFIG:
		reply_sub(msg, cmd, magic, 13, NULL, 0);
		break;
	case AI_PROMPT: {
		/* {1 promptType}: an error shown as text */
		static const char *const prompts[] = {
			"",      "Network error", "No response", "Timeout", "Busy",
			"Error", "Error",         "Error",       "Error",   "Command failed",
		};
		uint32_t type;

		sub = pb_get_bytes(msg->payload, msg->len, 9, &sub_len);
		type = (uint32_t)pb_get_varint(sub, sub_len, 1, 0);
		if (type >= ARRAY_SIZE(prompts)) {
			type = ARRAY_SIZE(prompts) - 1;
		}
		g1_text_stream(ctx, BLE_CMD_TEXT_SET, G1_TEXT_AI_COMPLETE, prompts[type],
			       strlen(prompts[type]), 0, 1);
		reply_sub(msg, cmd, magic, 9, NULL, 0);
		break;
	}
	case AI_SKILL:
		reply_sub(msg, cmd, magic, 8, NULL, 0);
		break;
	default:
		reply_result(msg, AI_COMM_RSP, magic, 12, 1, RESULT_NOT_SUPPORT);
		break;
	}
}

/* G1 events routed to Even AI: the running app exited (while Even AI runs), long press,
 * recording ended */
static void even_ai_event(struct ble_context *ctx, const uint8_t *pkt_in, uint16_t len)
{
	if (pkt_in[0] != BLE_CMD_EVENT) {
		return;
	}
	switch (pkt_in[1]) {
	case 0x00: /* running app exited */
		ai_notify(AI_CTRL, 3, 3); /* EXIT */
		break;
	case 0x17: /* long press: the user asks for Even AI */
		g1_running.app = APP_EVEN_AI;
		st.ai_len = 0;
		ai_notify(AI_CTRL, 3, 1); /* WAKE_UP */
		break;
	case 0x18: /* recording ended */
		if (g1_running.app == APP_EVEN_AI) {
			ai_notify(AI_VAD, 4, 2); /* END */
		}
		break;
	default:
		break;
	}
}

static void even_ai_init(void)
{
	memset(&st, 0, sizeof(st));
}

G2_SERVICE_DEFINE(even_ai, .sid = SID_EVEN_AI, .handle = handle_even_ai, .event = even_ai_event,
		  .init = even_ai_init);
