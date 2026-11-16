/*
 * Phone protocol: Even AI (0x07), the assistant, as a G2 serves it (firmware 2.3.0.24:
 * APP_PbRxEvenAIFrameDataProcess 0x4fa3d0, the page logic 0x4f92b6, even_ai_timer.c
 * 0x4fa012..0x4fa3ce, EvenAI_ui_event_handler 0x4f9e2c; ai_helpers/fw2/g2fw/notes/
 * app_services_ai_tp.md), on a hub page (ui/hub/hub.h).
 *
 * Every message is EvenAIDataPackage {1 commandId, 2 magicRandom, <field>: the command's
 * message}: CTRL 1 (field 3), VAD_INFO 2 (4), ASK 3 (5), ANALYSE 4 (6), REPLY 5 (7), SKILL 6
 * (8), PROMPT 7 (9), EVENT 8 (10), HEARTBEAT 9 (11), CONFIG 10 (13); COMM_RSP 0xa1 (12).
 * - A message that does not fit the G2's descriptor (a number over a byte, a text over 512
 *   bytes, a skill's over 256) does not decode: no answer.
 * - The magic of the message before it: COMM_RSP FAIL (7), nothing done.
 * - Command 0 and those the G2 does not know: COMM_RSP NOT_SUPPORT (8). HOME (11) and
 *   HISTORY (12) of app 2.4.0 are served as the app defines them (a G2 2.3.0.24 refuses them).
 * - A CTRL other than WAKE_UP / ENTER / EXIT and a VAD_INFO other than 1..3 are not answered.
 * - Every other command is answered with its message's fixed fields (the G2 re-encodes it).
 *
 * A session: the Even AI entry of the glasses' menu opens the listening page and pushes CTRL
 * WAKE_UP; the app answers CTRL ENTER (or opens a session with ENTER by itself), from which on
 * the microphone streams to the app. The question (ASK) is shown dimmed and the answer (REPLY,
 * SKILL) below it, the newest line at the bottom; an answer is shown only after a question.
 * The page exits on the app's EXIT, a double click, another app's page, and the G2's timers:
 * 10 s without a message of the app; 5 s after a wake-up without ENTER, then the "trouble
 * understanding" notice for 3 s; 3 s after a PROMPT; 60 s after the last question or answer
 * (10 s instead of 3 in duplex mode). Every exit pushes CTRL EXIT, except after a skill that
 * hands over to Translate or the teleprompter.
 *
 * Runs on the master: the page is the hub's, replicated to the left lens by the hub. Requests
 * come on the BLE work thread; the page's events (system work queue) and the deadlines (a
 * timer) are handed to even_ai_tick() there, which is the only place that sends a push.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "main.h"
#include "comm/ble/report.h"
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/screens/ui_notification.h"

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
	AI_HOME = 11,
	AI_HISTORY = 12,
	AI_COMM_RSP = 0xa1,
};

/* EvenAIDataPackage field of the message of commands 1..12 */
static const uint8_t cmd_field[] = {0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 16};
/*
 * The fields of the request's message the answer carries (bit n: field n), as a G2's
 * encoders (0x4fa800..0x4fc3c4) write them: CTRL {1 status}, VAD {1}, ASK {1 cmdCnt},
 * ANALYSE {}, REPLY {1 cmdCnt}, SKILL {2 skillId}, PROMPT {1}, EVENT {1}, HEARTBEAT {1 hbCnt,
 * and 2 the errorCode}, CONFIG {1 voiceSwitch, 2 streamSpeed, 4 duplexMode}; HOME and HISTORY
 * every number (app 2.4.0).
 */
static const uint8_t answer_fields[] = {0,    BIT(1), BIT(1), BIT(1), 0,    BIT(1), BIT(2),
					BIT(1), BIT(1), BIT(1), 0x16, 0xfe,   0xfe};
#define F_CTRL      3
#define F_VAD       4
#define F_EVENT     10
#define F_HEARTBEAT 11
#define F_COMM_RSP  12

/* what a G2 takes (descriptor 0x7ad490): every number a byte, but the skill's skillParam */
static const struct pb_limit ai_limits[] = {
	{{3}, PB_LIM_U8, UINT8_MAX},  {{4}, PB_LIM_U8, UINT8_MAX},  {{5}, PB_LIM_U8, UINT8_MAX},
	{{5, 4}, PB_LIM_BYTES, 512},  {{6}, PB_LIM_U8, UINT8_MAX},  {{7}, PB_LIM_U8, UINT8_MAX},
	{{7, 4}, PB_LIM_BYTES, 512},  {{8, 4}, PB_LIM_BYTES, 256},  {{9}, PB_LIM_U8, UINT8_MAX},
	{{10}, PB_LIM_U8, UINT8_MAX}, {{11}, PB_LIM_U8, UINT8_MAX}, {{13}, PB_LIM_U8, UINT8_MAX},
};

/* EvenAIControl.status (eEvenAIStatus) */
enum ai_status {
	ST_WAKE_UP = 1,
	ST_ENTER = 2,
	ST_EXIT = 3,
};

#define F_TRIGGER             3 /* EvenAIControl.triggerInfo {1 source} (app 2.4.0) */
#define TRIGGER_MENU          3 /* eEvenAITriggerSource: the glasses' menu */
#define EV_STREAM_COMPLETE    2 /* eEvenAIEvent */
#define EV_SUGGESTION_CONFIRM 9
#define F_SUGGESTION          7 /* EvenAIEvent.suggestionConfirmInfo {1 suggestionId} */

/* eEvenAISkill: what a G2 does with a skill's result (page logic 0x4f92b6) */
enum ai_skill {
	SKILL_BRIGHTNESS = 1,
	SKILL_TRANSLATE = 2,
	SKILL_NOTIFICATION = 3,
	SKILL_TELEPROMPT = 4,
	SKILL_NAVIGATE = 5,
	SKILL_CONVERSATE = 6,
	SKILL_QUICKLIST = 7,
	SKILL_AUTO_BRIGHTNESS = 8,
};

/* the G2's timers (ms) */
#define WAKE_MS      5000  /* from the wake-up to the ENTER */
#define TROUBLE_MS   3000  /* the "trouble understanding" notice, a PROMPT's (duplex: 10000) */
#define DUPLEX_MS    10000
#define ANSWER_MS    60000 /* after the last question or answer */
#define HEARTBEAT_MS 10000 /* without a message of the app */

#define STR_LISTENING 86 /* gui_strings: "Even AI listening..." */

/* ---- the page (rendering_spec.md 4.1 and part (c)) ---- */

enum {
	ID_FRAME = 1,
	ID_DIALOG = 2,
	ID_LISTEN = 3,
	ID_GREETING = 4,
	ID_SUGGESTIONS = 5,
};

/* the frame and the texts of the left lens stand 16 px to the right (page init 0x4fe3c8) */
#define EYE_DX          16
#define DIALOG_CAP      1024
#define GREETING_CAP    96
#define MAX_SUGGESTIONS 8
#define SKILL_TEXT_MAX  320
/* grey-level codes of a HUB_CF_LEVELS text: the question dimmed, the answer white */
#define LEVEL_QUESTION "\x14"
#define LEVEL_ANSWER   "\x1f"

static void on_event(const struct hub_event *e);

/* NOLINTBEGIN(performance-no-int-to-ptr): HUB_SID() carries a gui_strings id */
/* listening, or a notice: the small frame at the bottom with one centred line */
static const struct hub_container_def listen_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = ID_FRAME,
	 .border_width = 1,
	 .border_color = 15,
	 .border_radius = 6,
	 .eye_dx = EYE_DX,
	 .y = 200,
	 .w = 560,
	 .h = 72},
	{.kind = HUB_KIND_TEXT,
	 .id = ID_LISTEN,
	 .flags = HUB_CF_CENTER | HUB_CF_DOTS,
	 .font = HUB_FONT_FG29,
	 .eye_dx = EYE_DX,
	 .x = 21,
	 .y = 217,
	 .w = 523,
	 .h = 30,
	 .cap = 96,
	 .text = HUB_SID(STR_LISTENING)},
};
/* NOLINTEND(performance-no-int-to-ptr) */

/* the dialog: questions dimmed with their answers below, the newest line at the bottom */
static const struct hub_container_def dialog_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = ID_FRAME,
	 .border_width = 1,
	 .border_color = 15,
	 .border_radius = 6,
	 .eye_dx = EYE_DX,
	 .y = 32,
	 .w = 560,
	 .h = 240},
	{.kind = HUB_KIND_TEXT,
	 .id = ID_DIALOG,
	 .flags = HUB_CF_TAIL | HUB_CF_LEVELS | HUB_CF_SCROLLBAR,
	 .font = HUB_FONT_FG29,
	 .eye_dx = EYE_DX,
	 .x = 21,
	 .y = 49,
	 .w = 540,
	 .h = 200,
	 .cap = DIALOG_CAP},
};

/* app 2.4.0's home page: the greeting on the first line, the suggestions below it */
static const struct hub_container_def home_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = ID_GREETING,
	 .font = HUB_FONT_FG29,
	 .w = HUB_CANVAS_W,
	 .h = 29,
	 .cap = GREETING_CAP},
	{.kind = HUB_KIND_LIST,
	 .id = ID_SUGGESTIONS,
	 .flags = HUB_CF_CAPTURE,
	 .font = HUB_FONT_FG29,
	 .y = 40,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H - 40,
	 .cap = MAX_SUGGESTIONS * (HUB_ITEM_MAX + 1)},
};

/*
 * The notice of each eEvenAIPrompt as a gui_strings id: NETWORK_ERR "Network Error",
 * BLE_DISCONNECT "Bluetooth disconnected", TROUBLE_UNDERSTAND "I'm having trouble
 * understanding ..."; the others (server, command, audio errors) have no string of their own.
 */
static const uint8_t prompt_str[] = {[1] = 82, [2] = 95, [4] = 96};
#define PROMPT_TROUBLE 4
#define PROMPT_OTHER   "Something went wrong"

/* ---- state ---- */

/* what the page leaves for the BLE work thread */
#define P_PICK BIT(1) /* EVENT SUGGESTION_CONFIRM */
#define P_EXIT BIT(2) /* the page is gone: the session ends */

/* the page logic's states (0x4f92b6), as far as the deadlines tell them apart */
enum ai_state {
	S_NONE,    /* no page */
	S_WAKE,    /* woken by the user, waiting for the app's ENTER */
	S_TROUBLE, /* the wake-up was not answered: the notice, then the exit */
	S_ENTER,   /* in session, listening */
	S_ANSWER,  /* a question or an answer is shown */
	S_PROMPT,  /* a PROMPT's notice, then the exit */
};

static struct {
	atomic_t pending; /* P_* */
	uint8_t state;
	uint8_t layout;   /* 0 the listening frame, 1 the dialog, 2 the home page */
	bool asked;       /* a question is shown: its answer may follow */
	bool answering;   /* the answer to it has begun */
	bool handover;    /* the last thing shown hands over to another app: no EXIT */
	bool magic_valid; /* last_magic holds the previous message's */
	uint8_t last_magic;
	uint8_t counter; /* the glasses' own messages (0x200784af): the first has none */
	uint8_t duplex;  /* CONFIG duplexMode */
	uint16_t q_at;   /* the dialog character at which the question shown starts */
	uint8_t suggestions;
	uint32_t suggestion_id[MAX_SUGGESTIONS]; /* of each item of the home page */
	uint32_t picked;
	int64_t step_due; /* uptime of the state's deadline, 0: none */
	int64_t hb_due;   /* of the heartbeat's */
	struct k_timer timer;
} ai;

static bool in_session(void)
{
	return ai.state != S_NONE && hub_owner() == SID_EVEN_AI;
}

/* ---- deadlines (the timer only wakes the BLE work thread) ---- */

static void arm(void)
{
	int64_t next = ai.step_due;

	if (ai.hb_due != 0 && (next == 0 || ai.hb_due < next)) {
		next = ai.hb_due;
	}
	if (next == 0) {
		k_timer_stop(&ai.timer);
	} else {
		k_timer_start(&ai.timer, K_MSEC(MAX(next - k_uptime_get(), 1)), K_NO_WAIT);
	}
}

static void timer_fn(struct k_timer *t)
{
	link_kick();
}

/* the state and its deadline, ms from now (0: none) */
static void enter_state(uint8_t state, uint32_t ms)
{
	ai.state = state;
	ai.step_due = ms ? k_uptime_get() + ms : 0;
	arm();
}

/* every message of the app that the G2 takes restarts its heartbeat timer (0x4fa24e) */
static void heard(void)
{
	if (in_session()) {
		ai.hb_due = k_uptime_get() + HEARTBEAT_MS;
		arm();
	}
}

static uint32_t notice_ms(void)
{
	return ai.duplex == 1 ? DUPLEX_MS : TROUBLE_MS;
}

/* ---- pushes (BLE work thread) ---- */

/* {1 cmd, 2 counter, field: {1 value, sub: {1 sub_value}}}, sub 0: none */
static void push(uint32_t cmd, uint32_t field, uint32_t value, uint32_t sub, uint32_t sub_value)
{
	uint8_t buf[24];
	struct pb_writer w;
	size_t outer, inner;

	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, cmd);
	/* the counter where a reply has the magic; left out while it is 0 */
	if (ai.counter != 0) {
		pb_put_varint(&w, 2, ai.counter);
	}
	ai.counter++;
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

/* ---- the page ---- */

static int show_layout(uint8_t layout)
{
	static const struct {
		const struct hub_container_def *c;
		uint8_t n;
	} layouts[] = {
		{listen_c, ARRAY_SIZE(listen_c)},
		{dialog_c, ARRAY_SIZE(dialog_c)},
		{home_c, ARRAY_SIZE(home_c)},
	};
	int err;

	if (hub_owner() == SID_EVEN_AI) {
		if (ai.layout == layout) {
			return 0;
		}
		err = hub_rebuild(SID_EVEN_AI, layouts[layout].c, layouts[layout].n);
	} else {
		/* no hub time-out: the page lives on the service's own deadlines */
		err = hub_open_containers(SID_EVEN_AI, layouts[layout].c, layouts[layout].n, 0,
					  on_event);
	}
	if (err == 0) {
		ai.layout = layout;
		ai.q_at = 0;
		if (layout != 1) {
			ai.asked = false;
			ai.answering = false;
		}
	}
	return err;
}

/* the page opens, unless the G2's launch check refuses it (silent mode, an update) */
static int open_page(void)
{
	if (get_dashboard_state()->display_mode == 12 || link_updating()) {
		return -EPERM;
	}
	if (hub_owner() == SID_EVEN_AI) {
		return 0;
	}
	ai.layout = UINT8_MAX;
	ai.handover = false;
	ai.hb_due = k_uptime_get() + HEARTBEAT_MS;
	return show_layout(0);
}

/* one centred line in the small frame: listening, or a notice */
static void notice(const char *s)
{
	if (show_layout(0) == 0) {
		hub_set_text(SID_EVEN_AI, ID_LISTEN, s, strlen(s));
	}
}

/*
 * The session ends: the page goes (if it is still up), the microphone is released, the
 * deadlines stop, and the app is told with CTRL EXIT, unless the last thing shown handed over
 * to another app (the page's UI_EVENT_TYPE_EXIT, 0x4f9eba). BLE work thread.
 */
static void end_session(void)
{
	bool tell = ai.state != S_NONE && !ai.handover;

	hub_close(SID_EVEN_AI);
	mic_release(SID_EVEN_AI);
	ai.state = S_NONE;
	ai.step_due = 0;
	ai.hb_due = 0;
	arm();
	if (tell) {
		push(AI_CTRL, F_CTRL, ST_EXIT, 0, 0);
	}
}

/*
 * The user asks for Even AI from the glasses' menu (SVC_EvenAICtrl(1) 0x4a6362): refused in
 * silent mode and during an update; else CTRL WAKE_UP is pushed, the listening page comes up
 * with the microphone on, and the app has 5 s to answer with ENTER.
 */
static void wake(void)
{
	if (in_session() && ai.state != S_WAKE && ai.state != S_TROUBLE) {
		return;
	}
	if (open_page() != 0) {
		return;
	}
	notice(get_string(STR_LISTENING));
	if (link_active()) {
		mic_acquire(SID_EVEN_AI);
	}
	enter_state(S_WAKE, WAKE_MS);
	push(AI_CTRL, F_CTRL, ST_WAKE_UP, F_TRIGGER, TRIGGER_MENU);
}

/* a deadline has passed (BLE work thread) */
static void deadline(void)
{
	int64_t now = k_uptime_get();

	if (ai.hb_due != 0 && now >= ai.hb_due) {
		/* 0x4fa2e2: no message of the app for 10 s */
		end_session();
		return;
	}
	if (ai.step_due == 0 || now < ai.step_due) {
		return;
	}
	if (ai.state == S_WAKE) {
		/* 0x4fa168: the wake-up was not answered */
		notice(get_string(prompt_str[PROMPT_TROUBLE]));
		enter_state(S_TROUBLE, notice_ms());
	} else {
		end_session();
	}
}

static void even_ai_tick(struct ble_context *ctx)
{
	atomic_val_t p = atomic_clear(&ai.pending);

	if (p & P_PICK) {
		push(AI_EVENT, F_EVENT, EV_SUGGESTION_CONFIRM, F_SUGGESTION, ai.picked);
	}
	if (p & P_EXIT) {
		end_session();
	}
	if (ai.state != S_NONE) {
		deadline();
	}
}

/* ---- the page's events (system work queue) ---- */

static void on_event(const struct hub_event *e)
{
	atomic_val_t p = 0;

	switch (e->type) {
	case HUB_EVT_DOUBLE_CLICK: /* the page stops (page event 0x48) */
	case HUB_EVT_SYSTEM_EXIT:  /* replaced by another app's page, closed by the system */
	case HUB_EVT_ABNORMAL_EXIT:
		p = P_EXIT;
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
	if (p) {
		atomic_or(&ai.pending, p);
		link_kick();
	}
}

/* ---- commands ---- */

/* EvenAIControl {1 status} */
static void ctrl(uint32_t status)
{
	switch (status) {
	case ST_WAKE_UP:
	case ST_ENTER:
		/* the session is open: the page (if it is not up), the microphone; a wake-up's
		 * timer stops at the ENTER (0x4f9456) */
		if (open_page() != 0) {
			break;
		}
		if (ai.state == S_NONE || ai.state == S_WAKE || ai.state == S_TROUBLE) {
			notice(get_string(STR_LISTENING));
		}
		mic_acquire(SID_EVEN_AI);
		if (status == ST_WAKE_UP) {
			enter_state(S_WAKE, WAKE_MS);
		} else if (ai.state != S_ANSWER) {
			enter_state(S_ENTER, 0);
		}
		break;
	case ST_EXIT:
		/* answered first; the page's exit pushes the glasses' own EXIT after it */
		if (ai.state != S_NONE) {
			atomic_or(&ai.pending, P_EXIT);
			link_kick();
		}
		break;
	default:
		break;
	}
}

/* the dialog of the open session, with a new turn's question or answer to come */
static bool dialog(void)
{
	return in_session() && ai.state != S_WAKE && ai.state != S_TROUBLE && show_layout(1) == 0;
}

/*
 * EvenAIAskInfo {4 text}: the question as recognised so far, dimmed. While it has no answer a
 * new text replaces it (the phone streams the recognition); after the answer it starts the
 * next dialog. An empty one changes nothing.
 */
static void ask(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const char *q = (const char *)pb_get_bytes(m, len, 4, &n);
	int at;

	if (n == 0 || !dialog()) {
		return;
	}
	if (ai.answering || !ai.asked) {
		uint16_t lines = 0;

		hub_text_info(SID_EVEN_AI, ID_DIALOG, &lines, NULL);
		if (lines > 0) {
			hub_append_text(SID_EVEN_AI, ID_DIALOG, "\n\n", 2);
		}
		ai.q_at = HUB_TEXT_END;
	}
	at = hub_put_text(SID_EVEN_AI, ID_DIALOG, ai.q_at, LEVEL_QUESTION, 1);
	if (at >= 0) {
		ai.q_at = at;
	}
	hub_append_text(SID_EVEN_AI, ID_DIALOG, q, n);
	ai.asked = true;
	ai.answering = false;
	enter_state(S_ANSWER, ANSWER_MS);
}

/* a part of the answer to the question shown; false when there is no question to answer (the
 * G2 shows none: "not asked, not allow to show reply") */
static bool answer(const char *s, uint32_t n)
{
	if (!ai.asked || !dialog()) {
		return false;
	}
	if (n > 0) {
		if (!ai.answering) {
			ai.answering = true;
			hub_append_text(SID_EVEN_AI, ID_DIALOG, "\n" LEVEL_ANSWER, 2);
		}
		hub_append_text(SID_EVEN_AI, ID_DIALOG, s, n);
	}
	enter_state(S_ANSWER, ANSWER_MS);
	return true;
}

struct text {
	char s[SKILL_TEXT_MAX];
	uint32_t n;
};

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

/* the texts of app 2.4.0's skill UIs: 8 actionUi {1 primaryText, 2 secondaryText}, 9
 * itemListUi {1 resultText, a list}, 10 valueUi {4 resultText}, 11 featureUi {2 primaryText,
 * 3 secondaryText}; a G2 2.3.0.24 does not decode them */
static void skill_ui_text(struct text *t, const uint8_t *m, uint32_t len)
{
	static const uint8_t ui[][3] = {{8, 1, 2}, {9, 1, 0}, {10, 4, 0}, {11, 2, 3}};
	const uint8_t *u;
	uint32_t n;

	for (int i = 0; i < ARRAY_SIZE(ui) && t->n == 0; i++) {
		u = pb_get_bytes(m, len, ui[i][0], &n);
		cat_field(t, "", u, n, ui[i][1]);
		cat_field(t, "\n", u, n, ui[i][2]);
		if (ui[i][0] == 9) {
			cat_list(t, u, n);
		}
	}
}

/*
 * EvenAISkillInfo {2 skillId, 3 skillParam, 4 text, 6 fTextEnd}: shown only after a question,
 * by skill (0x4f92b6): BRIGHTNESS and AUTO_BRIGHTNESS show the text and are complete at once;
 * NOTIFICATION with param 1 ends Even AI for the list of the notifications, with param 2
 * shows the text and is complete; NAVIGATE, CONVERSATE and
 * QUICKLIST with param 0 show the text as an answer; TRANSLATE_CTRL and TELEPROMPT show
 * nothing and hand over to that app (no EXIT); the others show nothing. Returns true when the
 * stream is complete now (EVENT STREAM_COMPLETE).
 */
static bool skill(const uint8_t *m, uint32_t len)
{
	uint32_t id = pb_get_varint(m, len, 2, 0);
	uint32_t param = pb_get_varint(m, len, 3, 0);
	bool end = pb_get_varint(m, len, 6, 0) != 0;
	struct text t = {.n = 0};

	if (!ai.asked) {
		return false;
	}
	ai.handover = id == SKILL_TRANSLATE || id == SKILL_TELEPROMPT;
	cat_field(&t, "", m, len, 4);
	if (t.n == 0) {
		/* app 2.4.0 puts the result in a skill UI, which a 2.3.0.24 message never has */
		skill_ui_text(&t, m, len);
	}
	switch (id) {
	case SKILL_BRIGHTNESS:
	case SKILL_AUTO_BRIGHTNESS:
		return answer(t.s, t.n);
	case SKILL_NOTIFICATION:
		if (param == 1) {
			atomic_or(&ai.pending, P_EXIT);
			link_kick();
			notification_list_open();
			return false;
		}
		return param == 2 && answer(t.s, t.n);
	case SKILL_NAVIGATE:
	case SKILL_CONVERSATE:
	case SKILL_QUICKLIST:
		return param == 0 && answer(t.s, t.n) && end;
	case SKILL_TRANSLATE:
	case SKILL_TELEPROMPT:
		return false;
	default:
		/* a G2 2.3.0.24 shows nothing; app 2.4.0's skill UIs are shown */
		return pb_get_bytes(m, len, 4, &(uint32_t){0}) == NULL && t.n > 0 &&
		       answer(t.s, t.n) && end;
	}
}

/* EvenAIPromptInfo {1 promptType}: one of the glasses' notices; the session ends 3 s later */
static void prompt(uint32_t type)
{
	uint8_t id = type < ARRAY_SIZE(prompt_str) ? prompt_str[type] : 0;

	if (!in_session()) {
		return;
	}
	notice(id ? get_string(id) : PROMPT_OTHER);
	enter_state(S_PROMPT, notice_ms());
}

/* EvenAIHomeInfo {1 greeting, 2 suggestions [{1 suggestionId, 2 text}]}: app 2.4.0's home */
static void home(const uint8_t *m, uint32_t len)
{
	struct hub_str items[MAX_SUGGESTIONS];
	struct pb_reader r;
	struct pb_field f;
	const char *s;
	uint32_t n;
	uint8_t count = 0;

	if (!in_session() || show_layout(2) != 0) {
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
		/* the hub cuts a longer one at a character */
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		items[count] = (struct hub_str){n ? s : "", MIN(n, HUB_ITEM_MAX + 1)};
		ai.suggestion_id[count++] = pb_get_varint(f.data, f.len, 1, 0);
	}
	ai.suggestions = count;
	hub_set_list(SID_EVEN_AI, ID_SUGGESTIONS, items, count, 0);
}

/* the answer: the command, the magic and the fields of the request's message the G2 writes */
static void reply_answer(const struct link_msg *msg, uint32_t cmd, uint32_t magic,
			 const uint8_t *m, uint32_t len, int err)
{
	struct pb_writer w;
	struct pb_reader r;
	struct pb_field f;
	size_t mark;

	reply_begin(&w, cmd, magic);
	mark = pb_sub_begin(&w, cmd_field[cmd]);
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.wire == PB_WIRE_VARINT && f.varint != 0 && f.num < 8 &&
		    (answer_fields[cmd] & BIT(f.num))) {
			pb_put_varint(&w, f.num, f.varint);
		}
	}
	if (err != 0) {
		pb_put_varint(&w, 2, err);
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

static void handle_even_ai(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			   uint32_t magic)
{
	const uint8_t *m;
	uint32_t len, n, v;
	bool complete = false;
	int err = 0;

	if (!g2_header_fits(cmd, magic) ||
	    !pb_limits_ok(msg->payload, msg->len, ai_limits, ARRAY_SIZE(ai_limits))) {
		/* it does not decode: no answer (0x4fa3d0 returns before any reply) */
		return;
	}
	if (ai.magic_valid && magic == ai.last_magic) {
		/* "magic_random is equal to last_magic_random": FAIL, nothing done (0x4fa540) */
		reply_result(msg, AI_COMM_RSP, magic, F_COMM_RSP, 1, RESULT_FAIL);
		return;
	}
	ai.magic_valid = true;
	ai.last_magic = (uint8_t)magic;
	if (cmd == 0 || cmd >= ARRAY_SIZE(cmd_field)) {
		/* EvenAICommRsp {1 errorCode}: NOT_SUPPORT */
		reply_result(msg, AI_COMM_RSP, magic, F_COMM_RSP, 1, RESULT_NOT_SUPPORT);
		return;
	}
	m = pb_get_bytes(msg->payload, msg->len, cmd_field[cmd], &len);
	v = (uint32_t)pb_get_varint(m, len, 1, 0);
	/* the validations that leave a message unanswered */
	if ((cmd == AI_CTRL && (v < ST_WAKE_UP || v > ST_EXIT)) ||
	    (cmd == AI_VAD && (v < 1 || v > 3))) {
		return;
	}
	heard();
	switch (cmd) {
	case AI_CTRL:
		ctrl(v);
		break;
	case AI_ASK:
		ai.handover = false;
		ask(m, len);
		break;
	case AI_ANALYSE:
		/* the question is complete: its answer may come */
		if (in_session() && ai.layout == 1) {
			ai.asked = true;
		}
		break;
	case AI_REPLY: { /* EvenAIReplyInfo {4 text, 6 fTextEnd}: a part of the answer */
		const char *s = (const char *)pb_get_bytes(m, len, 4, &n);

		ai.handover = false;
		complete = answer(s, n) && pb_get_varint(m, len, 6, 0) != 0;
		break;
	}
	case AI_SKILL:
		complete = in_session() && skill(m, len);
		break;
	case AI_PROMPT:
		ai.handover = false;
		prompt(v);
		break;
	case AI_HEARTBEAT:
		/* NOT_SUPPORT unless Even AI is the app on the display (0x4fc134) */
		err = in_session() ? 0 : RESULT_NOT_SUPPORT;
		break;
	case AI_CONFIG: /* EvenAIConfig {1 voiceSwitch, 2 streamSpeed, 4 duplexMode} */
		ai.duplex = (uint8_t)pb_get_varint(m, len, 4, 0);
		break;
	case AI_HOME:
		home(m, len);
		break;
	default: /* VAD_INFO, EVENT, HISTORY: answered only */
		break;
	}
	reply_answer(msg, cmd, magic, m, len, err);
	/* the answer shown is complete: EVENT STREAM_COMPLETE */
	if (complete) {
		push(AI_EVENT, F_EVENT, EV_STREAM_COMPLETE, 0, 0);
	}
}

/* glasses events routed here (service.c): the Even AI entry of the glasses' menu
 * (ui/sys_pages.c; a G2's menu_inject_event 0x460698 -> SVC_EvenAICtrl(1)) */
static void even_ai_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len >= 2 && pkt[1] == (REPORT_EVENT_MENU_START | SID_EVEN_AI)) {
		wake();
	}
}

static void even_ai_init(void)
{
	k_timer_init(&ai.timer, timer_fn, NULL);
}

G2_SERVICE_DEFINE(even_ai, .sid = SID_EVEN_AI, .handle = handle_even_ai, .event = even_ai_event,
		  .tick = even_ai_tick, .init = even_ai_init);
