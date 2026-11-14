/*
 * Phone protocol: Even AI (0x07), the assistant, on hub pages (ui/hub/hub.h).
 *
 * Every message is EvenAIDataPackage {1 commandId, 2 magicRandom, <field>: the command's
 * message}: CTRL 1 (field 3), VAD_INFO 2 (4), ASK 3 (5), ANALYSE 4 (6), REPLY 5 (7), SKILL 6
 * (8), PROMPT 7 (9), EVENT 8 (10), HEARTBEAT 9 (11), CONFIG 10 (13), HOME 11 (15), HISTORY 12
 * (16); COMM_RSP 0xA1 (12) answers a command the glasses do not know (app 2.4.0 protos.md,
 * even_ai; tests/reg/ref_g2/evenai_*.ref).
 *
 * A session: the left touch bar's long press opens the listening page and pushes CTRL
 * WAKE_UP; the app answers CTRL ENTER, from which on the microphone streams to the app and
 * the app's HEARTBEAT keeps the session open; the question (ASK) is shown dimmed and the
 * answer (REPLY, SKILL) below it, the newest line at the bottom; CTRL EXIT closes it. The
 * glasses end it themselves on the close gesture (double tap), without an ENTER within 5 s of
 * the wake-up and without a heartbeat for 10 s (the G2 firmware's timers), and report CTRL
 * EXIT.
 *
 * Runs on the master: the pages are the hub's, replicated to the left lens by the hub; the
 * page's events arrive on the system work queue and are sent from the BLE work thread
 * (even_ai_tick()).
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/ble/report.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "services/audio/audio_stream.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"

enum ai_cmd {
	AI_CTRL = 1,
	AI_ASK = 3,
	AI_REPLY = 5,
	AI_SKILL = 6,
	AI_PROMPT = 7,
	AI_EVENT = 8,
	AI_HEARTBEAT = 9,
	AI_HOME = 11,
	AI_COMM_RSP = 0xa1,
};

/* EvenAIDataPackage field of the message of commands 1..12 */
static const uint8_t cmd_field[] = {0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 16};
#define F_CTRL     3
#define F_EVENT    10
#define F_COMM_RSP 12

/* EvenAIControl.status (eEvenAIStatus) */
enum ai_status {
	ST_WAKE_UP = 1,
	ST_ENTER = 2,
	ST_EXIT = 3,
};

#define F_TRIGGER             3 /* EvenAIControl.triggerInfo {1 source} */
#define TRIGGER_LONG_PRESS    2 /* eEvenAITriggerSource */
#define EV_STREAM_COMPLETE    2 /* eEvenAIEvent */
#define EV_SUGGESTION_CONFIRM 9
#define F_SUGGESTION          7 /* EvenAIEvent.suggestionConfirmInfo {1 suggestionId} */

/* the G2's Even AI timers: 5000 ms from the wake-up to the ENTER, 10000 ms of heartbeat */
#define WAKE_TIMEOUT_S      5
#define HEARTBEAT_TIMEOUT_S 10

#define STR_LISTENING 86 /* gui_strings: "Even AI listening..." */

/* ---- pages ---- */

enum {
	ID_DIALOG = 1,
	ID_GREETING = 2,
	ID_SUGGESTIONS = 3,
};

#define LINE_H          58 /* a 27 px line of the panel on the canvas (hub.h: 17 / 36) */
#define DIALOG_CAP      1024
#define GREETING_CAP    96
#define MAX_SUGGESTIONS 8
#define SKILL_TEXT_MAX  320

static void on_event(const struct hub_event *e);

/* NOLINTBEGIN(performance-no-int-to-ptr): HUB_SID() carries a gui_strings id */
/* the dialog: the listening notice, then the question dimmed with the answer below it, the
 * newest line at the bottom */
static const struct hub_container_def dialog_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = ID_DIALOG,
	 .flags = HUB_CF_TAIL,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H,
	 .cap = DIALOG_CAP,
	 .text = HUB_SID(STR_LISTENING)},
};
/* NOLINTEND(performance-no-int-to-ptr) */

/*
 * The notice of each eEvenAIPrompt as a gui_strings id: NETWORK_ERR "Network Error",
 * BLE_DISCONNECT "Bluetooth disconnected", TROUBLE_UNDERSTAND "I'm having trouble
 * understanding ..."; the others (server, command, audio errors) have no string of their own.
 */
static const uint8_t prompt_str[] = {[1] = 82, [2] = 95, [4] = 96};
#define PROMPT_OTHER "Something went wrong"

/* the home page: the greeting, the suggestions (the left touch bar moves, the right one picks) */
static const struct hub_container_def home_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = ID_GREETING,
	 .w = HUB_CANVAS_W,
	 .h = LINE_H,
	 .cap = GREETING_CAP},
	{.kind = HUB_KIND_LIST,
	 .id = ID_SUGGESTIONS,
	 .flags = HUB_CF_CAPTURE,
	 .y = LINE_H,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H - LINE_H,
	 .cap = MAX_SUGGESTIONS * (HUB_ITEM_MAX + 1)},
};

/* after the wake-up, the session waits for the ENTER; then it lives on the heartbeat */
static const struct hub_page_def wake_page = {
	.owner = SID_EVEN_AI,
	.count = ARRAY_SIZE(dialog_c),
	.flags = HUB_PF_TIMEOUT(WAKE_TIMEOUT_S),
	.containers = dialog_c,
	.on_event = on_event,
};
static const struct hub_page_def dialog_page = {
	.owner = SID_EVEN_AI,
	.count = ARRAY_SIZE(dialog_c),
	.flags = HUB_PF_TIMEOUT(HEARTBEAT_TIMEOUT_S),
	.containers = dialog_c,
	.on_event = on_event,
};
static const struct hub_page_def home_page = {
	.owner = SID_EVEN_AI,
	.count = ARRAY_SIZE(home_c),
	.flags = HUB_PF_TIMEOUT(HEARTBEAT_TIMEOUT_S),
	.containers = home_c,
	.on_event = on_event,
};

/* ---- state ---- */

/* what the hub's events leave for the BLE work thread */
#define P_WAKE BIT(0) /* CTRL WAKE_UP */
#define P_PICK BIT(1) /* EVENT SUGGESTION_CONFIRM */
#define P_EXIT BIT(2) /* CTRL EXIT */

static struct {
	atomic_t pending; /* P_* */
	atomic_t mic_on;
	bool home;      /* the home page is shown, not the dialog */
	bool asked;     /* a question is shown: its answer may follow */
	bool answering; /* the answer has begun */
	uint8_t suggestions;
	uint32_t suggestion_id[MAX_SUGGESTIONS]; /* of each item of the home page */
	uint32_t picked;
} ai;

static bool in_session(void)
{
	return hub_owner() == SID_EVEN_AI;
}

static void mic(bool on)
{
	if (on && atomic_cas(&ai.mic_on, 0, 1)) {
		report_audio_seq_reset();
		request_dmic_stream_start();
	} else if (!on && atomic_cas(&ai.mic_on, 1, 0)) {
		dmic_stream_stop();
	}
}

/* opens a page of the session; a new page starts a new turn */
static int show(const struct hub_page_def *page)
{
	int err = hub_open(page);

	if (err == 0) {
		ai.home = page == &home_page;
		ai.asked = false;
		ai.answering = false;
	}
	return err;
}

/* bytes of the n bytes at s that fit in max, cut before a split character */
static uint32_t utf8_fit(const char *s, uint32_t n, uint32_t max)
{
	if (n <= max) {
		return n;
	}
	while (max > 0 && (s[max] & 0xc0) == 0x80) {
		max--;
	}
	return max;
}

/* ---- pushes (BLE work thread) ---- */

/* {1 cmd, 2 seq, field: {1 value, sub: {1 sub_value}}}, sub 0: none */
static void push(uint32_t cmd, uint32_t field, uint32_t value, uint32_t sub, uint32_t sub_value)
{
	struct pb_writer w;
	size_t outer, inner;

	reply_begin(&w, cmd, link_next_seq());
	outer = pb_sub_begin(&w, field);
	pb_put_varint(&w, 1, value);
	if (sub != 0) {
		inner = pb_sub_begin(&w, sub);
		pb_put_varint(&w, 1, sub_value);
		pb_sub_end(&w, inner);
	}
	pb_sub_end(&w, outer);
	link_notify(SID_EVEN_AI, w.buf, w.len);
}

/*
 * The user asks for Even AI: the listening page, unless a session is open, and CTRL WAKE_UP
 * with its trigger, the long press.
 */
static void wake(void)
{
	if (!in_session() && show(&wake_page) != 0) {
		return;
	}
	push(AI_CTRL, F_CTRL, ST_WAKE_UP, F_TRIGGER, TRIGGER_LONG_PRESS);
}

static void even_ai_tick(struct ble_context *ctx)
{
	atomic_val_t p = atomic_clear(&ai.pending);

	if (p & P_WAKE) {
		wake();
	}
	if (p & P_PICK) {
		push(AI_EVENT, F_EVENT, EV_SUGGESTION_CONFIRM, F_SUGGESTION, ai.picked);
	}
	if (p & P_EXIT) {
		push(AI_CTRL, F_CTRL, ST_EXIT, 0, 0);
	}
}

/* ---- the page's events (system work queue) ---- */

static void on_event(const struct hub_event *e)
{
	atomic_val_t p = 0;

	switch (e->type) {
	case HUB_EVT_DOUBLE_CLICK: /* the close gesture */
		if (hub_close(SID_EVEN_AI) == 0) {
			p = P_EXIT;
		}
		break;
	case HUB_EVT_SYSTEM_EXIT: /* timed out, replaced by another page, closed by the system */
	case HUB_EVT_ABNORMAL_EXIT:
		p = P_EXIT;
		break;
	case HUB_EVT_LONG_PRESS:
		if (e->lens == HUB_LENS_LEFT) {
			p = P_WAKE;
		}
		break;
	case HUB_EVT_CLICK:
		if (e->kind == HUB_KIND_LIST && e->index >= 0 && e->index < ai.suggestions) {
			ai.picked = ai.suggestion_id[e->index];
			p = P_PICK;
		}
		break;
	default:
		break;
	}
	if (p & P_EXIT) {
		mic(false);
	}
	if (p) {
		atomic_or(&ai.pending, p);
		link_kick();
	}
}

/* ---- commands ---- */

/* EvenAIControl {1 status}: ENTER opens the session's dialog and the microphone, EXIT ends it */
static void ctrl(uint32_t status)
{
	if (status == ST_ENTER && show(&dialog_page) == 0) {
		mic(true);
	} else if (status == ST_EXIT) {
		hub_close(SID_EVEN_AI);
		mic(false);
	}
}

/* the dialog page of the open session (over the home page) */
static bool dialog(void)
{
	return in_session() && (!ai.home || show(&dialog_page) == 0);
}

/* EvenAIAskInfo {4 text}: the question as recognised so far, shown dimmed */
static void ask(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const char *q = (const char *)pb_get_bytes(m, len, 4, &n);
	uint16_t chars = 0;

	if (n == 0 || !dialog()) {
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		chars += (q[i] & 0xc0) != 0x80;
	}
	hub_set_text(SID_EVEN_AI, ID_DIALOG, q, n);
	hub_set_dim(SID_EVEN_AI, ID_DIALOG, chars);
	ai.asked = true;
	ai.answering = false;
}

/* a part of the answer to the question shown, the first one on a line of its own; false when
 * there is no question to answer (the G2 shows no answer without one) */
static bool answer(const char *s, uint32_t n)
{
	if (!in_session() || !ai.asked) {
		return false;
	}
	if (n > 0) {
		if (!ai.answering) {
			ai.answering = true;
			hub_append_text(SID_EVEN_AI, ID_DIALOG, "\n", 1);
		}
		hub_append_text(SID_EVEN_AI, ID_DIALOG, s, n);
	}
	return true;
}

struct text {
	char s[SKILL_TEXT_MAX];
	uint32_t n;
};

static void cat(struct text *t, const char *sep, const char *s, uint32_t n)
{
	if (n == 0) {
		return;
	}
	while (t->n > 0 && *sep && t->n < sizeof(t->s)) {
		t->s[t->n++] = *sep++;
	}
	n = utf8_fit(s, n, sizeof(t->s) - t->n);
	memcpy(&t->s[t->n], s, n);
	t->n += n;
}

static void cat_field(struct text *t, const char *sep, const uint8_t *m, uint32_t len, uint32_t num)
{
	uint32_t n;
	const char *s = (const char *)pb_get_bytes(m, len, num, &n);

	cat(t, sep, s, n);
}

/* EvenAISkillItemListUI's list (2 textList {1 items}, 3 todoList / 4 calendarList {1 items
 * [{1 title, 2 time, 3 place}]}): an item a line, the time first */
static void cat_list(struct text *t, const uint8_t *m, uint32_t len)
{
	static const uint8_t order[] = {2, 1, 3};
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *list;
	uint32_t list_len;

	for (uint32_t k = 2; k <= 4; k++) {
		list = pb_get_bytes(m, len, k, &list_len);
		pb_reader_init(&r, list, list_len);
		while (pb_next(&r, &f)) {
			const char *sep = "\n";

			if (f.num != 1 || f.wire != PB_WIRE_BYTES) {
				continue;
			}
			if (k == 2) {
				cat(t, sep, (const char *)f.data, f.len);
				continue;
			}
			for (int i = 0; i < ARRAY_SIZE(order); i++) {
				uint32_t before = t->n;

				cat_field(t, sep, f.data, f.len, order[i]);
				if (t->n != before) {
					sep = i == 0 ? " " : ", ";
				}
			}
		}
	}
}

/*
 * EvenAISkillInfo: a skill's result, shown as an answer: the text (4) or the texts of its UI,
 * one of 8 actionUi {1 primaryText, 2 secondaryText}, 9 itemListUi {1 resultText, a list},
 * 10 valueUi {4 resultText}, 11 featureUi {2 primaryText, 3 secondaryText}.
 */
static bool skill(const uint8_t *m, uint32_t len)
{
	static const uint8_t ui[][3] = {{8, 1, 2}, {9, 1, 0}, {10, 4, 0}, {11, 2, 3}};
	struct text t = {.n = 0};
	const uint8_t *u;
	uint32_t n;

	cat_field(&t, "", m, len, 4);
	for (int i = 0; i < ARRAY_SIZE(ui) && t.n == 0; i++) {
		u = pb_get_bytes(m, len, ui[i][0], &n);
		cat_field(&t, "", u, n, ui[i][1]);
		cat_field(&t, "\n", u, n, ui[i][2]);
		if (ui[i][0] == 9) {
			cat_list(&t, u, n);
		}
	}
	return answer(t.s, t.n);
}

/* EvenAIPromptInfo {1 promptType}: one of the glasses' notices instead of an answer */
static void prompt(uint32_t type)
{
	uint8_t id = type < ARRAY_SIZE(prompt_str) ? prompt_str[type] : 0;
	const char *s = id ? get_string(id) : PROMPT_OTHER;

	if (!dialog()) {
		return;
	}
	hub_set_text(SID_EVEN_AI, ID_DIALOG, s, strlen(s));
	hub_set_dim(SID_EVEN_AI, ID_DIALOG, 0);
	ai.asked = false;
}

/* EvenAIHomeInfo {1 greeting, 2 suggestions [{1 suggestionId, 2 text}]}: the home page */
static void home(const uint8_t *m, uint32_t len)
{
	struct hub_str items[MAX_SUGGESTIONS];
	struct pb_reader r;
	struct pb_field f;
	const char *s;
	uint32_t n;
	uint8_t count = 0;

	if (!in_session() || show(&home_page) != 0) {
		return;
	}
	s = (const char *)pb_get_bytes(m, len, 1, &n);
	if (n > 0) {
		hub_set_text(SID_EVEN_AI, ID_GREETING, s, n);
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && count < MAX_SUGGESTIONS) {
		if (f.num != 2 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		n = utf8_fit(s, n, HUB_ITEM_MAX);
		items[count] = (struct hub_str){n ? s : "", n};
		ai.suggestion_id[count++] = pb_get_varint(f.data, f.len, 1, 0);
	}
	ai.suggestions = count;
	hub_set_list(SID_EVEN_AI, ID_SUGGESTIONS, items, count, 0);
}

/*
 * The answer to commands 1..12: the command, the magic and the request's message with its
 * numbers (every varint that is not 0), as the G2 answers (it re-encodes the request; the
 * texts do not come back: a REPLY is answered {7: {}}, evenai_session.ref).
 */
static void reply_echo(const struct link_msg *msg, uint32_t cmd, uint32_t magic, uint32_t field,
		       const uint8_t *m, uint32_t len)
{
	struct pb_writer w;
	struct pb_reader r;
	struct pb_field f;
	size_t mark;

	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, field);
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.wire == PB_WIRE_VARINT && f.varint != 0) {
			pb_put_varint(&w, f.num, f.varint);
		}
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

static void handle_even_ai(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	const uint8_t *m;
	uint32_t len, n;
	bool shown = false;

	if (cmd == 0 || cmd >= ARRAY_SIZE(cmd_field)) {
		/* EvenAICommRsp {1 errorCode}: NOT_SUPPORT */
		reply_result(msg, AI_COMM_RSP, magic, F_COMM_RSP, 1, RESULT_NOT_SUPPORT);
		return;
	}
	m = pb_get_bytes(msg->payload, msg->len, cmd_field[cmd], &len);
	switch (cmd) {
	case AI_CTRL:
		ctrl(pb_get_varint(m, len, 1, 0));
		break;
	case AI_ASK:
		ask(m, len);
		break;
	case AI_REPLY: { /* EvenAIReplyInfo {4 text, 6 fTextEnd}: a part of the answer */
		const char *s = (const char *)pb_get_bytes(m, len, 4, &n);

		shown = answer(s, n);
		break;
	}
	case AI_SKILL:
		shown = skill(m, len);
		break;
	case AI_PROMPT:
		prompt(pb_get_varint(m, len, 1, 0));
		break;
	case AI_HEARTBEAT:
		hub_keepalive(SID_EVEN_AI);
		break;
	case AI_HOME:
		home(m, len);
		break;
	default: /* VAD_INFO, ANALYSE, EVENT, CONFIG, HISTORY: answered only */
		break;
	}
	reply_echo(msg, cmd, magic, cmd_field[cmd], m, len);
	/* the last part of an answer (fTextEnd) is out: EVENT STREAM_COMPLETE */
	if (shown && pb_get_varint(m, len, 6, 0) != 0) {
		push(AI_EVENT, F_EVENT, EV_STREAM_COMPLETE, 0, 0);
	}
}

/* G1 events routed here (service.c): 0x17, the left touch bar's long press while no hub page
 * is on the panel */
static void even_ai_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len >= 2 && pkt[1] == 0x17) {
		wake();
	}
}

G2_SERVICE_DEFINE(even_ai, .sid = SID_EVEN_AI, .handle = handle_even_ai, .event = even_ai_event,
		  .tick = even_ai_tick);
