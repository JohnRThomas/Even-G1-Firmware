/*
 * Phone protocol: Terminal (0x30), the coding-agent console, as a G2 serves it (firmware
 * 2.3.0.24: Terminal_common_data_handler 0x602162, the pb part 0x5eb9aa / 0x5eb7b0, the event
 * handlers of table 0x73b6ac, the UI 0x6022f2, the timers 0x606a12; ai_helpers/fw2/g2fw/notes/
 * app_services_lists_term.md), on a hub page.
 *
 * Every message is TerminalDataPackage {1 commandId, 2 magicRandom, <field>: the command's
 * message}, and every request is answered with TERMINAL_COMM_RESP {1: 240, 2: magic, 40:
 * {1 errCode}}: 1 for a message that does not fit the G2's descriptor, a command the glasses
 * do not take or one its handler refuses; 0 otherwise, and for the repeat of the message
 * before it within 3 s (not carried out). Any accepted message keeps the session: 20 s
 * without one end it (EXIT_NOTIFY).
 *
 * The page (opened by OPEN, ended by CLOSE, the user, the watchdog or another app): the
 * session list ("New session" and the sessions, the current one in focus), a session's
 * screen (its title and content; over it the voice input, the interrupt question, a query,
 * the notice of another session that awaits the user), the pending new session, and the
 * waiting screen while the app answers a switch. The glasses tell the app each screen
 * (DISPLAY_STATE_NOTIFY 167) and each move of a focus (169, 170).
 *
 * The G2's gestures on the G1's bars (ui/input.h): the right bar's tap is the click, the left
 * bar's the slide down; a double tap goes back (from a session to the list) or, on the list,
 * asks to end Terminal (ui/hub/hub_question.h); a long press dictates, or asks to interrupt
 * the agent while it works.
 *
 * Runs on the master (services_mirrored()); the hub replicates the page. Requests come on the
 * BLE work thread; the page's events and the deadlines are handed to term_tick() there, which
 * is the only place that changes the state or sends.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "main.h"
#include "comm/ble/report.h"
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"

enum term_cmd {
	T_OPEN = 1,
	T_CLOSE = 2,
	T_ASR_RESULT = 3,
	T_SESSION_STATE = 4,
	T_CONTENT_UPSERT = 5,
	T_QUERY = 6,
	T_ERROR_MSG = 7,
	T_SESSION_LIST = 8,
	T_SWITCH_RESULT = 9,
	T_SESSION_CHANGE = 10,
	T_NEW_SESSION_RESULT = 11,
	T_CONTENT_SYNC = 12,
	T_NEW_SESSION_START = 13,
	T_START_REQUEST = 161,
	T_VOICE_INPUT = 162,
	T_QUERY_REPLY = 163,
	T_AGENT_INTERRUPT = 164,
	T_SWITCH_REQUEST = 165,
	T_NEW_SESSION_REQUEST = 166,
	T_DISPLAY_STATE = 167,
	T_NEW_SESSION_CANCEL = 168,
	T_LIST_FOCUS = 169,
	T_OVERLAY_FOCUS = 170,
	T_EXIT_NOTIFY = 171,
	T_AGENT_FILTER = 172,
	T_AWAIT_DISMISS = 173,
	T_THINKING_WORD = 174,
	T_COMM_RESP = 240,
	T_HEART_BEAT = 255,
};

/* the package's field of the message of each command the app sends, 0: none it may send */
static uint8_t cmd_field(uint32_t cmd)
{
	static const uint8_t f[] = {0, 3, 4, 5, 6, 7, 8, 15, 10, 11, 12, 13, 14, 16};

	if (cmd < ARRAY_SIZE(f)) {
		return f[cmd];
	}
	return cmd == T_AGENT_FILTER ? 29 : cmd == T_HEART_BEAT ? 41 : 0;
}

/* the field of the message of each of the glasses' commands, 161..174 */
static const uint8_t push_field[] = {20, 22, 23, 24, 25, 26, 28, 27, 30, 31, 21, 29, 32, 33};

#define ERR_FAIL       1 /* TerminalErrorCode */
#define ERR_ASR_FAILED 2

/* TerminalSessionState */
#define ST_IDLE       1
#define ST_AWAIT_USER 5
#define ST_WORKING(s) ((s) >= 2 && (s) <= 4)

/* TerminalDisplayStateNotify, TerminalOverlayKind */
enum { DS_OFF = 1, DS_LIST = 2, DS_ACTIVE = 3, DS_PENDING = 4 };
enum { OV_NONE = 0, OV_INTERRUPT = 1, OV_VOICE = 2, OV_QUERY = 3, OV_AWAIT = 4 };

#define RESULT_SUCCESS 1 /* TerminalOperationResultCode */
#define PHASE_BEGIN    1 /* TerminalContentSyncPhase */
#define PHASE_END      2
#define KIND_USER      1 /* TerminalContentKind */

/* TerminalVoiceCmd */
enum { V_START = 1, V_STOP_MANUAL = 2, V_STOP_TIMEOUT = 3, V_CONFIRM = 4, V_CANCEL = 5 };

/* the G2's limits (descriptor 0x7b35b0); a session title deeper than a path reaches is
 * checked by valid_list() */
#define SESSIONS_MAX 10
#define AGENTS_MAX   10
#define TITLE_MAX    128
#define OPTIONS_MAX  8
static const struct pb_limit term_limits[] = {
	{{3, 1}, PB_LIM_COUNT, AGENTS_MAX}, {{3, 1, 2}, PB_LIM_BYTES, 64},
	{{5, 1}, PB_LIM_BYTES, 512},        {{7, 4}, PB_LIM_BYTES, 512},
	{{8, 2}, PB_LIM_BYTES, 1024},       {{8, 3}, PB_LIM_COUNT, OPTIONS_MAX},
	{{8, 3, 2}, PB_LIM_BYTES, 128},     {{10, 2}, PB_LIM_COUNT, SESSIONS_MAX},
	{{10, 2, 2}, PB_LIM_BYTES, TITLE_MAX},
};

/* the G2's timers (ms) */
#define REPEAT_MS    3000  /* the same magic again: the app's repeat */
#define WATCHDOG_MS  20000 /* without an accepted message */
#define RECORD_MS    60000 /* the longest dictation */
#define ASR_MS       20000 /* from the end of a dictation to its final result */
#define WAIT_MS      5000  /* a switch or a new session the app does not answer */
#define SYNC_MS      5000  /* a content sync the app does not end */
#define NOTICE_MS    5000  /* the notice of a close for a reason */
#define YES_MS       500   /* from the close question's "Yes" to the end */
#define CONNECT_MS   1000  /* "Connecting to host" stays at least this long */

/* ---- the page ---- */

enum { C_HEAD = 1, C_BODY = 2, C_LIST = 3, C_OVER = 4, C_OPTS = 5 };

#define HEAD_H   32
#define BODY_CAP 512
#define ROW_TEXT 48 /* bytes kept of a session's title, an option's text */
#define ROWS_MAX (SESSIONS_MAX + 1)

static void on_event(const struct hub_event *e);

/* the bases: the head over a text (a session's content, a notice) or over the list; a list's
 * focus is the service's (it reports each move), so no list captures */
/* the console as a G2 draws it (0x6092cc; rendering_spec.md part (c)): the session's rows in
 * a frame, 28 px apart, the newest at the bottom, and the status line under the frame */
static const struct hub_container_def text_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_HEAD,
	 .flags = HUB_CF_NOWRAP | HUB_CF_DOTS,
	 .x = 12,
	 .y = 248,
	 .w = 552,
	 .h = 39,
	 .cap = ROW_TEXT + 8},
	{.kind = HUB_KIND_TEXT,
	 .id = C_BODY,
	 .flags = HUB_CF_TAIL,
	 .border_width = 1,
	 .border_color = 15,
	 .border_radius = 6,
	 .padding = 16,
	 .line_space = 1,
	 .w = HUB_CANVAS_W,
	 .h = 244,
	 .cap = BODY_CAP},
};
static const struct hub_container_def list_c[] = {
	{.kind = HUB_KIND_TEXT, .id = C_HEAD, .w = HUB_CANVAS_W, .h = HEAD_H, .cap = 32},
	{.kind = HUB_KIND_LIST,
	 .id = C_LIST,
	 .flags = HUB_CF_SEL_BORDER,
	 .y = HEAD_H,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H - HEAD_H,
	 .cap = ROWS_MAX * (ROW_TEXT + 1)},
};
/* an overlay over a session: a box with its text, and a query's options in it */
static const struct hub_container_def over_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_OVER,
	 .flags = HUB_CF_OPAQUE,
	 .border_width = 1,
	 .border_color = 15,
	 .border_radius = 10,
	 .padding = 12,
	 .x = 40,
	 .y = 40,
	 .w = 496,
	 .h = 228,
	 .cap = 256},
	{.kind = HUB_KIND_LIST,
	 .id = C_OPTS,
	 .flags = HUB_CF_SEL_BORDER,
	 .x = 56,
	 .y = 112,
	 .w = 464,
	 .h = 148,
	 .cap = 8 * (ROW_TEXT + 1)},
};

/* ---- state ---- */

enum screen { SC_OFF, SC_CONNECT, SC_LIST, SC_WAIT, SC_PENDING, SC_ACTIVE, SC_NOTICE };
enum voice { VO_NONE, VO_REC, VO_ASR, VO_CONFIRM };

struct session {
	uint32_t id;
	uint32_t agent;
	uint8_t state;
	char title[ROW_TEXT];
};

/* deadlines, uptime ms (0: none) */
enum { D_WATCHDOG, D_RECORD, D_ASR, D_WAIT, D_SYNC, D_NOTICE, D_YES, D_CONNECT, D_COUNT };

K_MSGQ_DEFINE(term_evq, sizeof(struct hub_event), 8, 2);

static struct {
	bool opened;   /* by the phone, not closed by it */
	bool loaded;   /* the current session's content is here (a SESSION_CHANGE came) */
	bool pending;  /* a new session is pending */
	bool syncing;  /* a content sync bracket is open */
	bool asked;    /* NEW_SESSION_REQUEST sent: its result opens the pending screen */
	uint8_t screen;
	uint8_t overlay;
	uint8_t voice;
	uint8_t focus;   /* the list's or the overlay's focused row */
	uint8_t n_sessions;
	uint8_t n_options;
	uint8_t base;       /* the page's base: 0 none, 1 text, 2 list */
	uint8_t over_n;     /* containers of the overlay on it */
	uint32_t current;   /* currentSessionId */
	uint32_t synced;    /* the session of the sync, open or force-completed */
	uint32_t filter;    /* the agent the list shows, 0: all */
	uint32_t await;     /* the session whose AWAIT_USER is shown over the current one */
	uint32_t query;     /* queryId shown */
	uint32_t option_id[OPTIONS_MAX];
	char option[OPTIONS_MAX][ROW_TEXT];
	char question[ROW_TEXT * 2];
	struct session sessions[SESSIONS_MAX];
	char asr[ROW_TEXT * 4]; /* the dictation recognised so far */
	uint8_t magic;          /* of the last decoded message */
	int64_t magic_ms;       /* 0: none */
	int64_t due[D_COUNT];
	struct k_timer timer;
} t;

static bool page_up(void)
{
	return hub_owner() == SID_TERMINAL;
}

static struct session *find(uint32_t id)
{
	for (int i = 0; i < t.n_sessions; i++) {
		if (t.sessions[i].id == id) {
			return &t.sessions[i];
		}
	}
	return NULL;
}

/* ---- deadlines ---- */

static void arm(void)
{
	int64_t next = 0;

	for (int i = 0; i < D_COUNT; i++) {
		if (t.due[i] != 0 && (next == 0 || t.due[i] < next)) {
			next = t.due[i];
		}
	}
	if (next == 0) {
		k_timer_stop(&t.timer);
	} else {
		k_timer_start(&t.timer, K_MSEC(MAX(next - k_uptime_get(), 1)), K_NO_WAIT);
	}
}

static void set_due(int which, uint32_t ms)
{
	t.due[which] = ms ? k_uptime_get() + ms : 0;
	arm();
}

static void timer_fn(struct k_timer *timer)
{
	link_kick();
}

/* ---- pushes: notifies with the magic of the last request plus one ---- */

/* {1 cmd, 2 magic, field: {1 a, 2 b, 3 c}}, the zeros left out */
static void push3(uint32_t cmd, uint32_t a, uint32_t b, uint32_t c)
{
	uint8_t buf[24];
	struct pb_writer w;
	size_t mark;
	const uint32_t v[] = {a, b, c};

	if (!link_active()) {
		return;
	}
	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, cmd);
	pb_put_varint(&w, 2, (uint8_t)(t.magic + 1));
	mark = pb_sub_begin(&w, push_field[cmd - T_START_REQUEST]);
	for (int i = 0; i < ARRAY_SIZE(v); i++) {
		if (v[i] != 0) {
			pb_put_varint(&w, i + 1, v[i]);
		}
	}
	pb_sub_end(&w, mark);
	link_notify(SID_TERMINAL, w.buf, w.len);
}

/* TERMINAL_THINKING_WORD_SYNC {1 sessionId, 2 text}: the word the glasses show while the
 * agent works (0x603308) */
static void push_thinking(uint32_t id)
{
	static const char *const words[] = {"Thinking", "Pondering", "Working", "Mulling"};
	const char *s = words[k_uptime_get_32() % ARRAY_SIZE(words)];
	uint8_t buf[40];
	struct pb_writer w;
	size_t mark;

	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, T_THINKING_WORD);
	pb_put_varint(&w, 2, (uint8_t)(t.magic + 1));
	mark = pb_sub_begin(&w, 33);
	pb_put_varint(&w, 1, id);
	pb_put_bytes(&w, 2, s, strlen(s));
	pb_sub_end(&w, mark);
	link_notify(SID_TERMINAL, w.buf, w.len);
}

static void push_voice(uint32_t cmd)
{
	push3(T_VOICE_INPUT, cmd, 0, 0);
}

/* the screen the glasses are on (0x5ec112) */
static void push_display(void)
{
	uint8_t ov = t.overlay == OV_AWAIT ? OV_NONE : t.overlay;

	switch (t.screen) {
	case SC_LIST:
	case SC_WAIT:
		push3(T_DISPLAY_STATE, DS_LIST, 0, 0);
		break;
	case SC_PENDING:
		push3(T_DISPLAY_STATE, DS_PENDING, 0, 0);
		break;
	case SC_ACTIVE:
		push3(T_DISPLAY_STATE, DS_ACTIVE, t.current, ov);
		break;
	default:
		push3(T_DISPLAY_STATE, DS_OFF, 0, 0);
		break;
	}
}

/* ---- drawing ---- */

static void set_text(uint8_t id, const char *s)
{
	hub_set_text(SID_TERMINAL, id, s, strlen(s));
}

/* the base (1 text, 2 list), opened or rebuilt when it changes; no overlay on it */
static int base(uint8_t which)
{
	const struct hub_container_def *c = which == 2 ? list_c : text_c;
	int err;

	if (page_up() && t.base == which) {
		if (t.over_n != 0) {
			hub_trim(SID_TERMINAL, t.over_n);
			t.over_n = 0;
		}
		return 0;
	}
	if (!page_up()) {
		/* the glasses' menu over Terminal: its fixed rows ("Close" comes as the close
		 * question's YES, ui/sys_menu.h); the agent filter is not here yet */
		sys_menu_set_app_items(SID_TERMINAL, NULL, 0, 0, NULL);
	}
	err = page_up() ? hub_rebuild(SID_TERMINAL, c, 2)
			: hub_open_containers(SID_TERMINAL, c, 2, 0, on_event);
	t.base = err == 0 ? which : 0;
	t.over_n = 0;
	return err;
}

/* the list's rows: "New session", then the sessions of the agent filtered for */
static uint8_t rows(struct hub_str *items, uint32_t *ids)
{
	uint8_t n = 0;

	items[n] = (struct hub_str)HUB_S("+ New session");
	ids[n++] = 0;
	for (int i = 0; i < t.n_sessions; i++) {
		if (t.filter != 0 && t.sessions[i].agent != t.filter) {
			continue;
		}
		items[n] = (struct hub_str){t.sessions[i].title, 0};
		ids[n++] = t.sessions[i].id;
	}
	return n;
}

static void draw_list(void)
{
	struct hub_str items[ROWS_MAX];
	uint32_t ids[ROWS_MAX];
	uint8_t n = rows(items, ids);

	if (base(2) != 0) {
		return;
	}
	set_text(C_HEAD, t.screen == SC_WAIT ? "Terminal: loading..." : "Terminal");
	t.focus = MIN(t.focus, n - 1);
	hub_set_list(SID_TERMINAL, C_LIST, items, n, t.focus);
}

/* the focus on the current session's row (0, "New session", without one) */
static void focus_current(void)
{
	struct hub_str items[ROWS_MAX];
	uint32_t ids[ROWS_MAX];
	uint8_t n = rows(items, ids);

	t.focus = 0;
	for (uint8_t i = 1; i < n; i++) {
		if (ids[i] == t.current) {
			t.focus = i;
		}
	}
}

/* the session's head: its title, and that the agent works */
static void draw_head(void)
{
	const struct session *s = find(t.current);
	char head[ROW_TEXT + 8];

	snprintf(head, sizeof(head), "%s%s", s != NULL ? s->title : "Terminal",
		 s != NULL && ST_WORKING(s->state) ? " ..." : "");
	set_text(C_HEAD, head);
}

/* the overlay's text, in its box */
static void draw_overlay(void)
{
	const struct session *a = find(t.await);
	char text[ROW_TEXT + sizeof(t.asr) + 40];

	switch (t.overlay) {
	case OV_QUERY: {
		struct hub_str items[OPTIONS_MAX];

		for (int i = 0; i < t.n_options; i++) {
			items[i] = (struct hub_str){t.option[i], 0};
		}
		set_text(C_OVER, t.question);
		hub_set_list(SID_TERMINAL, C_OPTS, items, t.n_options, t.focus);
		return;
	}
	case OV_INTERRUPT:
		set_text(C_OVER, "Interrupt the agent?\nTap: interrupt\nDouble tap: go on");
		return;
	case OV_VOICE:
		snprintf(text, sizeof(text), "%s\n%s",
			 t.voice == VO_REC	   ? "Listening..."
			 : t.voice == VO_CONFIRM ? "Tap: send, double tap: cancel"
						 : "Recognising...",
			 t.asr);
		set_text(C_OVER, text);
		return;
	case OV_AWAIT:
		snprintf(text, sizeof(text), "%s needs you\nTap: open it\nDouble tap: dismiss",
			 a != NULL ? a->title : "A session");
		set_text(C_OVER, text);
		return;
	default:
		return;
	}
}

/* a session's screen with its overlay */
static void draw_session(void)
{
	uint8_t n = t.overlay == OV_NONE ? 0 : t.overlay == OV_QUERY ? 2 : 1;

	if (base(1) != 0) {
		return;
	}
	draw_head();
	if (n != 0 && hub_append(SID_TERMINAL, over_c, n) == 0) {
		t.over_n = n;
		draw_overlay();
	}
}

/* draws the screen and, unless `quiet`, tells the app */
static void show(uint8_t screen, bool quiet)
{
	t.screen = screen;
	switch (screen) {
	case SC_LIST:
	case SC_WAIT:
		t.overlay = OV_NONE;
		draw_list();
		break;
	case SC_ACTIVE:
		draw_session();
		break;
	case SC_PENDING:
		t.overlay = OV_NONE;
		if (base(1) == 0) {
			set_text(C_HEAD, "New session");
			set_text(C_BODY, "Starting...");
		}
		break;
	case SC_CONNECT:
		if (base(1) == 0) {
			set_text(C_HEAD, "Terminal");
			set_text(C_BODY, "Connecting to host");
		}
		return;
	default:
		return;
	}
	if (!quiet) {
		push_display();
	}
}

/* the list, with its focus reported (169) */
static void show_list(bool quiet)
{
	show(SC_LIST, quiet);
	push3(T_LIST_FOCUS, t.focus, 0, 0);
}

/* an overlay comes or goes over the session's screen (reported, but for the await notice,
 * which is no overlay of the app's) */
static void set_overlay(uint8_t ov)
{
	bool quiet = ov == OV_AWAIT || (ov == OV_NONE && t.overlay == OV_AWAIT);

	t.overlay = ov;
	t.focus = 0;
	if (t.screen == SC_ACTIVE) {
		show(SC_ACTIVE, quiet);
	}
}

/* ---- the session's end ---- */

static void voice_off(void)
{
	mic_release(SID_TERMINAL);
	set_due(D_RECORD, 0);
	set_due(D_ASR, 0);
	t.voice = VO_NONE;
}

/* The page goes: the app is told (EXIT_NOTIFY) unless it closed Terminal itself. */
static void end(bool tell)
{
	tell = tell && t.opened;
	voice_off();
	hub_close(SID_TERMINAL);
	for (int i = 0; i < D_COUNT; i++) {
		t.due[i] = 0;
	}
	arm();
	t.screen = SC_OFF;
	t.overlay = OV_NONE;
	t.base = 0;
	t.over_n = 0;
	t.opened = false;
	t.loaded = false;
	t.pending = false;
	t.syncing = false;
	t.asked = false;
	t.n_sessions = 0;
	if (tell) {
		push3(T_EXIT_NOTIFY, 0, 0, 0);
	}
}

/* ---- the user (BLE work thread) ---- */

static void dictate(void)
{
	t.voice = VO_REC;
	t.asr[0] = '\0';
	mic_acquire(SID_TERMINAL);
	set_due(D_RECORD, RECORD_MS);
	push_voice(V_START);
	set_overlay(OV_VOICE);
}

static void voice_cancel(void)
{
	voice_off();
	push_voice(V_CANCEL);
	set_overlay(OV_NONE);
}

/* the dictation's end: by the user (STOP_MANUAL) or its time (STOP_TIMEOUT); the final
 * result is awaited */
static void voice_stop(uint32_t why)
{
	mic_release(SID_TERMINAL);
	set_due(D_RECORD, 0);
	set_due(D_ASR, ASR_MS);
	t.voice = VO_ASR;
	push_voice(why);
	draw_overlay();
}

static void pick_row(void)
{
	struct hub_str items[ROWS_MAX];
	uint32_t ids[ROWS_MAX];
	uint8_t n = rows(items, ids);

	if (t.focus >= n) {
		return;
	}
	if (t.focus == 0) {
		/* NEW_SESSION_REQUEST {1 agentId} */
		t.asked = true;
		push3(T_NEW_SESSION_REQUEST, t.filter, 0, 0);
	} else if (ids[t.focus] == t.current && t.loaded) {
		/* the session whose content is here: back to it */
		show(SC_ACTIVE, false);
		return;
	} else {
		/* SESSION_SWITCH_REQUEST {1 sessionId, 2 fromNotification}: the list waits */
		push3(T_SWITCH_REQUEST, ids[t.focus], 0, 0);
	}
	set_due(D_WAIT, WAIT_MS);
	show(SC_WAIT, true);
}

static void on_list(const struct hub_event *e)
{
	struct hub_str items[ROWS_MAX];
	uint32_t ids[ROWS_MAX];

	switch (e->type) {
	case HUB_EVT_CLICK:
		if (e->lens == HUB_LENS_LEFT) {
			/* the slide down: the next row (0x60a384) */
			t.focus = (t.focus + 1) % rows(items, ids);
			hub_select(SID_TERMINAL, C_LIST, t.focus);
			push3(T_LIST_FOCUS, t.focus, 0, 0);
		} else {
			pick_row();
		}
		break;
	case HUB_EVT_DOUBLE_CLICK:
		hub_question_open(SID_TERMINAL);
		break;
	default:
		/* a hold does nothing here */
		break;
	}
}

static void on_session(const struct hub_event *e)
{
	const struct session *s = find(t.current);
	bool click = e->type == HUB_EVT_CLICK && e->lens != HUB_LENS_LEFT;
	bool slide = e->type == HUB_EVT_CLICK && e->lens == HUB_LENS_LEFT;
	bool dbl = e->type == HUB_EVT_DOUBLE_CLICK;

	switch (t.overlay) {
	case OV_VOICE:
		if (e->type == HUB_EVT_LONG_PRESS_RELEASE && t.voice == VO_REC) {
			voice_stop(V_STOP_MANUAL);
		} else if (click && t.voice == VO_CONFIRM) {
			/* "input confirmed, entering agent processing" */
			voice_off();
			push_voice(V_CONFIRM);
			set_overlay(OV_NONE);
		} else if (dbl && t.voice != VO_REC) {
			voice_cancel();
		}
		return;
	case OV_INTERRUPT:
		if (click) {
			push3(T_AGENT_INTERRUPT, t.current, 0, 0);
			set_overlay(OV_NONE);
		} else if (dbl) {
			set_overlay(OV_NONE);
		}
		return;
	case OV_QUERY:
		if (click && t.focus < t.n_options) {
			push3(T_QUERY_REPLY, t.query, t.option_id[t.focus], 0);
			set_overlay(OV_NONE);
		} else if (slide && t.n_options > 0) {
			t.focus = (t.focus + 1) % t.n_options;
			hub_select(SID_TERMINAL, C_OPTS, t.focus);
			push3(T_OVERLAY_FOCUS, OV_QUERY, t.focus, 0);
		}
		return;
	case OV_AWAIT:
		if (click) {
			/* the session that awaits the user: switch to it (fromNotification) */
			push3(T_SWITCH_REQUEST, t.await, 1, 0);
			set_overlay(OV_NONE);
			set_due(D_WAIT, WAIT_MS);
		} else if (dbl) {
			push3(T_AWAIT_DISMISS, t.await, 0, 0);
			set_overlay(OV_NONE);
		}
		return;
	default:
		break;
	}
	if (e->type == HUB_EVT_LONG_PRESS && !t.syncing && t.due[D_WAIT] == 0) {
		/* a long press dictates; while the agent works it asks to interrupt it */
		if (s != NULL && ST_WORKING(s->state)) {
			set_overlay(OV_INTERRUPT);
		} else {
			dictate();
		}
	} else if (dbl) {
		/* back to the list */
		focus_current();
		show_list(false);
	}
}

static void on_page_event(const struct hub_event *e)
{
	if (t.screen == SC_OFF) {
		return;
	}
	switch (hub_question_event(SID_TERMINAL, e)) {
	case HUB_Q_YES:
		set_due(D_YES, YES_MS);
		return;
	case HUB_Q_NO:
	case HUB_Q_TAKEN:
		return;
	default:
		break;
	}
	switch (e->type) {
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		/* another app's page, silent mode, the system */
		end(true);
		return;
	default:
		break;
	}
	switch (t.screen) {
	case SC_LIST:
		on_list(e);
		break;
	case SC_PENDING:
		if (e->type == HUB_EVT_DOUBLE_CLICK) {
			/* the pending new session abandoned */
			t.pending = false;
			push3(T_NEW_SESSION_CANCEL, 0, 0, 0);
			focus_current();
			show_list(false);
		}
		break;
	case SC_ACTIVE:
		on_session(e);
		break;
	default:
		break;
	}
}

/* page events (system work queue) -> term_tick() */
static void on_event(const struct hub_event *e)
{
	k_msgq_put(&term_evq, e, K_NO_WAIT);
	link_kick();
}

static void deadlines(void)
{
	int64_t now = k_uptime_get();
	bool hit[D_COUNT];

	for (int i = 0; i < D_COUNT; i++) {
		hit[i] = t.due[i] != 0 && now >= t.due[i];
		if (hit[i]) {
			t.due[i] = 0;
		}
	}
	arm();
	if (hit[D_WATCHDOG]) {
		/* "terminal heartbeat timeout" */
		end(true);
		return;
	}
	if (hit[D_YES]) {
		end(true);
		return;
	}
	if (hit[D_NOTICE]) {
		end(false);
		return;
	}
	if (hit[D_CONNECT] && t.screen == SC_CONNECT && t.opened) {
		focus_current();
		show_list(true);
	}
	if (hit[D_RECORD] && t.voice == VO_REC) {
		/* "voice recording 60s timeout" */
		voice_stop(V_STOP_TIMEOUT);
	}
	if (hit[D_ASR] && t.voice == VO_ASR) {
		/* "asr failed/timeout, back to idle" */
		voice_cancel();
	}
	if (hit[D_WAIT] && (t.screen == SC_WAIT || t.screen == SC_ACTIVE)) {
		/* "terminal operation timeout": the list comes back */
		t.asked = false;
		if (t.screen == SC_WAIT) {
			show_list(true);
		}
	}
	if (hit[D_SYNC]) {
		/* a bracket the app did not end is complete */
		t.syncing = false;
	}
}

static void term_tick(struct ble_context *ctx)
{
	struct hub_event e;

	if (is_master() != 1) {
		return;
	}
	while (k_msgq_get(&term_evq, &e, K_NO_WAIT) == 0) {
		if (e.owner == SID_TERMINAL) {
			on_page_event(&e);
		}
	}
	deadlines();
	/* without the phone there is nothing to show */
	if (t.screen != SC_OFF && !link_authenticated()) {
		end(false);
	}
}

/* ---- the app's commands ---- */

/* TerminalSessionList {1 currentSessionId, 2 sessions [{1 id, 2 title, 3 agentId, 4 state}]}:
 * at most 10, none without a title (0x607224, "session list rejected: empty title") */
static bool valid_list(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t n, count = 0;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num != 2 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		pb_get_bytes(f.data, f.len, 2, &n);
		if (n == 0 || n > TITLE_MAX || ++count > SESSIONS_MAX) {
			return false;
		}
	}
	return true;
}

static void take_list(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	const char *s;
	uint32_t n;

	t.current = (uint32_t)pb_get_varint(m, len, 1, 0);
	t.n_sessions = 0;
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && t.n_sessions < SESSIONS_MAX) {
		struct session *x = &t.sessions[t.n_sessions];

		if (f.num != 2 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		x->id = (uint32_t)pb_get_varint(f.data, f.len, 1, 0);
		x->agent = (uint32_t)pb_get_varint(f.data, f.len, 3, 0);
		x->state = (uint8_t)pb_get_varint(f.data, f.len, 4, 0);
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		n = MIN(n, sizeof(x->title) - 1);
		while (n > 0 && (s[n] & 0xc0) == 0x80) {
			n--;
		}
		memcpy(x->title, s, n);
		x->title[n] = '\0';
		t.n_sessions++;
	}
}

/* OPEN {1 agents, 2 sessionList}: the session list (0x602cce) */
static int term_open(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const uint8_t *list = pb_get_bytes(m, len, 2, &n);

	if (!valid_list(list, n)) {
		return ERR_FAIL;
	}
	/* the G2's launch check: no page in silent mode or during an update */
	if (get_dashboard_state()->display_mode == 12 || link_updating()) {
		return 0;
	}
	take_list(list, n);
	t.opened = true;
	t.loaded = false;
	t.filter = 0;
	t.await = 0;
	set_due(D_WATCHDOG, WATCHDOG_MS);
	if (t.screen == SC_CONNECT && t.due[D_CONNECT] != 0) {
		/* the glasses asked: the list follows once "Connecting" has been up long enough */
		return 0;
	}
	focus_current();
	/* the first list after the start is not reported as a display state (0x60ac56) */
	show_list(true);
	return 0;
}

/* CLOSE {1 errCode}: Terminal ends without EXIT_NOTIFY; for a reason, after its notice */
static void term_close(uint32_t err)
{
	static const char *const why[] = {"", "Something went wrong", "Speech not recognised",
					  "No host", "Host offline"};

	if (t.screen == SC_OFF) {
		t.opened = false;
		return;
	}
	t.opened = false;
	if (err == 0 || err >= ARRAY_SIZE(why) || base(1) != 0) {
		end(false);
		return;
	}
	voice_off();
	t.screen = SC_NOTICE;
	set_text(C_HEAD, "Terminal");
	set_text(C_BODY, why[err]);
	set_due(D_WATCHDOG, 0);
	set_due(D_NOTICE, NOTICE_MS);
}

static void asr(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const char *s = (const char *)pb_get_bytes(m, len, 1, &n);

	if (t.voice != VO_REC && t.voice != VO_ASR) {
		return;
	}
	if (n > 0) {
		n = MIN(n, sizeof(t.asr) - 1);
		while (n > 0 && (s[n] & 0xc0) == 0x80) {
			n--;
		}
		memcpy(t.asr, s, n);
		t.asr[n] = '\0';
	}
	if (pb_get_varint(m, len, 3, 0) != 0 && t.voice == VO_ASR) {
		/* allFinal: the text to confirm, or nothing recognised */
		set_due(D_ASR, 0);
		if (t.asr[0] == '\0') {
			voice_cancel();
			return;
		}
		t.voice = VO_CONFIRM;
	}
	draw_overlay();
}

static int session_state(const uint8_t *m, uint32_t len)
{
	uint32_t id = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint8_t st = (uint8_t)pb_get_varint(m, len, 2, 0);
	struct session *s = find(id);
	uint8_t was;

	if (!t.opened || s == NULL) {
		return ERR_FAIL;
	}
	was = s->state;
	s->state = st;
	if (t.screen != SC_ACTIVE) {
		return 0;
	}
	if (id == t.current) {
		if (ST_WORKING(st) && !ST_WORKING(was)) {
			push_thinking(id);
		}
		draw_head();
	} else if (st == ST_AWAIT_USER && t.overlay == OV_NONE) {
		/* another session waits for the user: its notice over this one */
		t.await = id;
		set_overlay(OV_AWAIT);
	}
	return 0;
}

static int content(const uint8_t *m, uint32_t len)
{
	uint32_t id = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t n;
	const char *s = (const char *)pb_get_bytes(m, len, 4, &n);

	/* "content upsert session mismatch" */
	if (!t.opened || (id != t.current && !(t.syncing && id == t.synced))) {
		return ERR_FAIL;
	}
	if (t.screen == SC_ACTIVE && id == t.current && t.overlay == OV_NONE && n > 0) {
		hub_append_text(SID_TERMINAL, C_BODY, "\n", 1);
		if (pb_get_varint(m, len, 3, 0) == KIND_USER) {
			hub_append_text(SID_TERMINAL, C_BODY, "> ", 2);
		}
		hub_append_text(SID_TERMINAL, C_BODY, s, n);
	}
	return 0;
}

/* QUERY {1 queryId, 2 question, 3 options {1 optionId, 2 optionText}, 4 sessionId} */
static int query(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	const char *s;
	uint32_t n;

	if (!t.opened || pb_get_varint(m, len, 4, 0) != t.current) {
		/* "query session mismatch" */
		return ERR_FAIL;
	}
	t.query = (uint32_t)pb_get_varint(m, len, 1, 0);
	s = (const char *)pb_get_bytes(m, len, 2, &n);
	snprintf(t.question, sizeof(t.question), "%.*s", (int)MIN(n, sizeof(t.question) - 1), s);
	t.n_options = 0;
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && t.n_options < OPTIONS_MAX) {
		if (f.num != 3 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		t.option_id[t.n_options] = (uint32_t)pb_get_varint(f.data, f.len, 1, 0);
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		snprintf(t.option[t.n_options], ROW_TEXT, "%.*s", (int)MIN(n, ROW_TEXT - 1), s);
		t.n_options++;
	}
	if (t.screen == SC_ACTIVE && t.voice == VO_NONE) {
		set_overlay(OV_QUERY);
		push3(T_OVERLAY_FOCUS, OV_QUERY, 0, 0);
	}
	return 0;
}

static void session_change(uint32_t id)
{
	/* terminal_action_session_change 0x608284: the current one, its content cleared */
	t.current = id;
	t.loaded = true;
	t.pending = false;
	t.asked = false;
	t.overlay = OV_NONE;
	set_due(D_WAIT, 0);
	if (t.screen == SC_OFF || t.screen == SC_NOTICE || t.screen == SC_CONNECT) {
		return;
	}
	show(SC_ACTIVE, false);
	hub_set_text(SID_TERMINAL, C_BODY, NULL, 0);
}

static int content_sync(const uint8_t *m, uint32_t len)
{
	uint32_t id = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t phase = (uint32_t)pb_get_varint(m, len, 2, 0);

	if (phase == PHASE_BEGIN) {
		if (!t.opened || id != t.current) {
			return ERR_FAIL;
		}
		t.syncing = true;
		t.synced = id;
		set_due(D_SYNC, SYNC_MS);
		return 0;
	}
	if (phase == PHASE_END) {
		/* an END after a completed bracket is taken and ignored */
		if (t.syncing && id == t.synced) {
			t.syncing = false;
			set_due(D_SYNC, 0);
			return 0;
		}
		return !t.syncing && t.synced != 0 && id == t.synced ? 0 : ERR_FAIL;
	}
	return ERR_FAIL;
}

/* NEW_SESSION_START: only on the list or a session, nothing pending, loading or syncing
 * (0x60807c) */
static int new_session_start(void)
{
	if (!t.opened || t.pending || t.syncing || t.due[D_WAIT] != 0 ||
	    (t.screen != SC_LIST && t.screen != SC_ACTIVE) || t.voice != VO_NONE) {
		return ERR_FAIL;
	}
	t.pending = true;
	show(SC_PENDING, false);
	return 0;
}

static int command(uint32_t cmd, const uint8_t *m, uint32_t len)
{
	uint32_t v = (uint32_t)pb_get_varint(m, len, 1, 0);

	switch (cmd) {
	case T_OPEN:
		return term_open(m, len);
	case T_CLOSE:
		term_close(v);
		return 0;
	case T_ASR_RESULT:
		asr(m, len);
		return 0;
	case T_SESSION_STATE:
		return session_state(m, len);
	case T_CONTENT_UPSERT:
		return content(m, len);
	case T_QUERY:
		return query(m, len);
	case T_ERROR_MSG:
		if (v == ERR_ASR_FAILED && (t.voice == VO_ASR || t.voice == VO_REC)) {
			voice_cancel();
		}
		return 0;
	case T_SESSION_LIST:
		if (!valid_list(m, len)) {
			return ERR_FAIL;
		}
		take_list(m, len);
		if (t.screen == SC_LIST) {
			show(SC_LIST, true);
		}
		return 0;
	case T_SWITCH_RESULT:
	case T_NEW_SESSION_RESULT:
		if (v == RESULT_SUCCESS && cmd == T_NEW_SESSION_RESULT && t.asked &&
		    t.screen == SC_WAIT) {
			t.asked = false;
			t.pending = true;
			set_due(D_WAIT, 0);
			show(SC_PENDING, false);
		} else if (v != RESULT_SUCCESS && t.screen == SC_WAIT) {
			t.asked = false;
			set_due(D_WAIT, 0);
			show_list(true);
		}
		return 0;
	case T_SESSION_CHANGE:
		session_change(v);
		return 0;
	case T_CONTENT_SYNC:
		return content_sync(m, len);
	case T_NEW_SESSION_START:
		return new_session_start();
	case T_AGENT_FILTER:
		/* the list shows the sessions of that agent, all for none */
		t.filter = v;
		if (t.screen == SC_LIST) {
			t.focus = 0;
			show(SC_LIST, true);
			push3(T_LIST_FOCUS, 0, 0, 0);
		}
		return 0;
	case T_HEART_BEAT:
		return 0;
	default:
		/* "unsupported terminal command id" */
		return ERR_FAIL;
	}
}

static void handle_terminal(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	const uint8_t *m;
	uint32_t len;
	int64_t now = k_uptime_get();
	int err;

	if (!g2_header_fits(cmd, magic) ||
	    !pb_limits_ok(msg->payload, msg->len, term_limits, ARRAY_SIZE(term_limits))) {
		/* it does not decode */
		err = ERR_FAIL;
	} else if (t.magic_ms != 0 && magic == t.magic && now - t.magic_ms < REPEAT_MS) {
		/* "terminal duplicate packet": taken, not carried out */
		err = 0;
	} else {
		t.magic = (uint8_t)magic;
		t.magic_ms = now;
		m = pb_get_bytes(msg->payload, msg->len, cmd_field(cmd), &len);
		err = cmd_field(cmd) == 0 && cmd != T_HEART_BEAT && cmd != T_AGENT_FILTER
			      ? ERR_FAIL
			      : command(cmd, m, len);
		if (err == 0 && t.opened && t.screen != SC_OFF && t.screen != SC_NOTICE) {
			/* every accepted message keeps the session */
			set_due(D_WATCHDOG, WATCHDOG_MS);
		}
	}
	reply_result(msg, T_COMM_RESP, magic, 40, 1, err);
}

/*
 * The Terminal entry of the glasses' menu (ui/sys_pages.c): with the phone there, "Connecting
 * to host" and START_REQUEST, which the app answers with OPEN (0x603ea4); without it nothing.
 */
static void term_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len < 2 || pkt[1] != (REPORT_EVENT_MENU_START | SID_TERMINAL) || !link_active() ||
	    t.screen != SC_OFF) {
		return;
	}
	show(SC_CONNECT, true);
	if (page_up()) {
		set_due(D_CONNECT, CONNECT_MS);
		push3(T_START_REQUEST, 0, 0, 0);
	}
}

static void term_init(void)
{
	k_timer_init(&t.timer, timer_fn, NULL);
}

G2_SERVICE_DEFINE(terminal, .sid = SID_TERMINAL, .handle = handle_terminal, .event = term_event,
		  .tick = term_tick, .init = term_init);
