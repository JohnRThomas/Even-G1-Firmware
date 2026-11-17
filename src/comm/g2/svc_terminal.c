/*
 * Phone protocol: Terminal (0x30), the coding-agent console, as a G2 serves it (firmware
 * 2.3.2.14: Terminal_common_data_handler 0x619816, the app's commands 0x61e8ec to 0x61fd00,
 * the page's state machine terminal_ui_fsm_handler 0x61dac8 with its table 0x68e3f8, the
 * touch bar terminal_input_event_handler 0x61d2ae, the timers 0x61e0da; the notes
 * ai_helpers/fw2/g2fw/notes/app_services_lists_term.md and pages_part_term.md), on a hub page
 * laid out as the G2's (frames of the firmware in its emulator).
 *
 * Every message is TerminalDataPackage {1 commandId, 2 magicRandom, <field>: the command's
 * message}, and every request is answered with TERMINAL_COMM_RESP {1: 240, 2: magic, 40:
 * {1 errCode}}: 1 for a message that does not fit the G2's descriptor, a command the glasses
 * do not take or one its handler refuses; 0 otherwise, and for the repeat of the message
 * before it within 3 s (not carried out). Any accepted message keeps the page: 20 s without
 * one end it, through the notice that the connection is lost (EXIT_NOTIFY when it has gone).
 *
 * The pages: "Connecting to host" after a start on the glasses; the session list ("New
 * session" and the sessions, five rows of 40 px, the row in focus outlined); the console (the
 * session's entries in a frame, eight lines of 28 px, and the status bar under them), which
 * also waits for a session that was picked and for a new session's first prompt; over the
 * console the voice input with its Send / Cancel, the question that stops the agent and a
 * query's options, each a box at the bottom over the dimmed console, and at the top the notice
 * of another session that awaits the user; the notices of an end. The glasses tell the app
 * the screen they are on (DISPLAY_STATE_NOTIFY 167) and each move of a focus (169, 170).
 *
 * The G2's gestures on the G1's bars (ui/input.h): the right bar's tap is the click; the left
 * bar's tap is the slide forward (the next row or option, the console towards its end), three
 * taps the slide back; a double tap goes from a session to the list, takes a question or the
 * voice input away, or, on the list, asks to end Terminal (ui/hub/hub_question.h); a long
 * press dictates, or asks to stop the agent while it works.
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
#include "comm/g2/svc_terminal.h"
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

#define ERR_FAIL         1 /* TerminalErrorCode */
#define ERR_NO_HOST      3
#define ERR_HOST_OFFLINE 4

/* TerminalSessionState */
#define ST_IDLE       1
#define ST_THINKING   2
#define ST_TOOL       3
#define ST_RESPONDING 4
#define ST_AWAIT_USER 5
#define ST_WORKING(s) ((s) >= ST_THINKING && (s) <= ST_RESPONDING)

/* TerminalDisplayStateNotify, TerminalOverlayKind */
enum {
	DS_LIST = 2,
	DS_ACTIVE = 3,
	DS_PENDING = 4
};
enum {
	OV_NONE = 0,
	OV_INTERRUPT = 1,
	OV_VOICE = 2,
	OV_QUERY = 3
};

#define RESULT_SUCCESS 1 /* TerminalOperationResultCode */
#define PHASE_BEGIN    1 /* TerminalContentSyncPhase */
#define PHASE_END      2

/* TerminalContentKind */
enum {
	KIND_NONE,
	KIND_USER,
	KIND_AGENT,
	KIND_TOOL,
	KIND_QUERY,
	KIND_ANSWER
};

/* TerminalVoiceCmd */
enum {
	V_START = 1,
	V_STOP_MANUAL = 2,
	V_STOP_TIMEOUT = 3,
	V_CONFIRM = 4,
	V_CANCEL = 5
};

/* the G2's limits (descriptor 0x7b35b0); a session title deeper than a path reaches is
 * checked by valid_list() */
#define SESSIONS_MAX 10
#define AGENTS_MAX   10
#define TITLE_MAX    128
#define OPTIONS_MAX  8
#define CONTENT_MAX  512
static const struct pb_limit term_limits[] = {
	{{3, 1}, PB_LIM_COUNT, AGENTS_MAX},    {{3, 1, 2}, PB_LIM_BYTES, 64},
	{{5, 1}, PB_LIM_BYTES, 512},           {{7, 4}, PB_LIM_BYTES, CONTENT_MAX},
	{{8, 2}, PB_LIM_BYTES, 1024},          {{8, 3}, PB_LIM_COUNT, OPTIONS_MAX},
	{{8, 3, 2}, PB_LIM_BYTES, 128},        {{10, 2}, PB_LIM_COUNT, SESSIONS_MAX},
	{{10, 2, 2}, PB_LIM_BYTES, TITLE_MAX},
};

/* the G2's timers (ms) */
#define REPEAT_MS   3000  /* the same magic again: the app's repeat */
#define WATCHDOG_MS 20000 /* without an accepted message (terminal_heartbeat_check 0x619304) */
#define RECORD_MS   60000 /* the longest dictation */
#define ASR_MS      20000 /* from the end of a dictation to its final result */
#define WAIT_MS     5000  /* a switch or a new session the app does not answer */
#define SYNC_MS     5000  /* a content sync that stands still */
#define YES_MS      500   /* from the close question's "Yes" to the end */
#define CONNECT_MS  1000  /* "Connecting to host" stays at least this long */
#define WORD_MS     2000  /* a thinking word stays at least this long */
/* an end notice (common_exit_prompt_show 0x5b5bb0): 250 ms in, held 750 or 5000 ms, 250 ms out */
#define NOTICE_MS   1250
#define NOTICE_LONG 5500
#define TICK_MS     500 /* the working mark's step; the time since the prompt is looked at */

#define DISPLAY_SILENT 12   /* GlassesState.display_mode: silent mode */
#define NEW_ID         0xffffffffu /* the session a pending new session is until the app names it */

/* the G2's texts (its English table) */
#define TXT_CONNECTING "Connecting to host"
#define TXT_WAITING    "Waiting input"
#define TXT_HOLD_INPUT "[Tap & hold to input]"
#define TXT_HOLD_STOP  "[Tap & hold to stop response]"
#define TXT_RELEASE    "[Release to finish recording]"
#define TXT_LISTENING  "Listening..."
#define TXT_PROCESSING "[Processing]"
#define TXT_CONFIRM    "Confirm input?"
#define TXT_SWIPE      "[Swipe to select]"
#define TXT_SELECT     "Select an option"
#define TXT_SWIPE_TAP  "[Swipe & tap]"
#define TXT_STOP       "Stop Agent response?"
#define TXT_PERMISSION "Permission needed"
#define TXT_NEW        "New session"
#define TXT_ALL        "All sessions"
#define TXT_VIEW       "View options"
#define TXT_CLOSED     "Terminal closed."
#define TXT_WELCOME    "Welcome to Even Terminal.\nStart by connecting to a Host in the app."
#define TXT_WORKSPACE  "Workspace connection lost.\nPlease check your app."

/* the words beside the working mark (table 0x7a5d74; not translated on a G2 either) */
static const char *const words[] = {
	"Architecting...", "Cogitating...", "Computing...", "Exploring...",  "Planning...",
	"Generating...",   "Inferring...",  "Pondering...", "Processing...", "Thinking...",
};

/* ---- the pages ---- */

enum {
	C_TEXT = 1, /* the notices */
	/* the session list */
	C_NAMES,
	C_MARKS,
	C_FOCUS,
	C_FILTER,
	/* the console */
	C_FRAME,
	C_ICONS,
	C_BODY,
	C_BAR,
	C_BAR2,
	C_LINE,
	C_SICON,
	C_STATUS,
	C_HINT,
	C_TIME,
	/* what lies over it */
	C_GROUND,
	C_BOX,
	C_OTEXT,
	C_OLINE,
	C_OPTS,
	C_ARROW,
};

#define GREY_OFF  3 /* 0x333333: hints, tool activity, an option out of focus */
#define GREY_ICON 13 /* the G2's icons are 0xd8 */
#define LV(l)     ((char)(0x10 + (l))) /* in a HUB_CF_LEVELS text: the grey of what follows */
#define PITCH     (HUB_LINE_H + 1) /* a console line */

/*
 * The console (0x620994; pages_part_term.md 2): a frame around the canvas; the entries in
 * (1, 17) 576 x 224, eight lines of 28 px, each entry's mark at x 9 and its text from x 29,
 * 538 px wide; LVGL's scroll bar, 4 px at x 567, while there is more than fits; the status
 * bar at y 247: a line of 540 px, the state's mark at (6, 259), its text at x 28, the hint
 * at the right (to x 568) and before it the time since the prompt.
 */
#define CON_Y     17
#define CON_ROWS  8
#define CON_W     538
#define VIEW_CAP  1056 /* bytes of the lines shown, of a query's options */
#define BAR_TRACK 212 /* the scroll area less LVGL's 6 px at either end */
#define BAR_MIN   8
#define SICON     16
#define STATUS_Y  254
#define HINT_R    568

enum con_at {
	AT_FRAME,
	AT_ICONS,
	AT_BODY,
	AT_BAR,
	AT_BAR2,
	AT_LINE,
	AT_SICON,
	AT_STATUS,
	AT_HINT,
	AT_TIME
};

static const struct hub_container_def con_c[] = {
	[AT_FRAME] = {.kind = HUB_KIND_TEXT,
		      .id = C_FRAME,
		      .border_width = 1,
		      .border_color = 15,
		      .border_radius = 6,
		      .w = HUB_CANVAS_W,
		      .h = HUB_CANVAS_H},
	[AT_ICONS] = {.kind = HUB_KIND_TEXT,
		      .id = C_ICONS,
		      .flags = HUB_CF_NOWRAP | HUB_CF_LEVELS,
		      .line_space = 1,
		      .x = 9,
		      .y = CON_Y,
		      .w = 20,
		      .h = CON_ROWS * PITCH,
		      .cap = CON_ROWS * 3},
	[AT_BODY] = {.kind = HUB_KIND_TEXT,
		     .id = C_BODY,
		     .flags = HUB_CF_NOWRAP | HUB_CF_LEVELS,
		     .line_space = 1,
		     .x = 29,
		     .y = CON_Y,
		     .w = CON_W,
		     .h = CON_ROWS * PITCH,
		     .cap = VIEW_CAP},
	/* the scroll bar's track, in two images (one may be 144 rows high) */
	[AT_BAR] = {.kind = HUB_KIND_IMAGE,
		    .id = C_BAR,
		    .x = 567,
		    .y = CON_Y + 6,
		    .w = 4,
		    .h = BAR_TRACK / 2},
	[AT_BAR2] = {.kind = HUB_KIND_IMAGE,
		     .id = C_BAR2,
		     .x = 567,
		     .y = CON_Y + 6 + BAR_TRACK / 2,
		     .w = 4,
		     .h = BAR_TRACK / 2},
	/* a line: a box of one row that is all border */
	[AT_LINE] = {.kind = HUB_KIND_TEXT,
		     .id = C_LINE,
		     .border_width = 1,
		     .border_color = 15,
		     .x = 28,
		     .y = 247,
		     .w = 540,
		     .h = 1},
	[AT_SICON] =
		{.kind = HUB_KIND_IMAGE, .id = C_SICON, .x = 6, .y = 259, .w = SICON, .h = SICON},
	[AT_STATUS] = {.kind = HUB_KIND_TEXT,
		       .id = C_STATUS,
		       .flags = HUB_CF_NOWRAP,
		       .x = 28,
		       .y = STATUS_Y,
		       .w = 240,
		       .h = HUB_LINE_H,
		       .cap = 24},
	[AT_HINT] = {.kind = HUB_KIND_TEXT,
		     .id = C_HINT,
		     .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT,
		     .level = GREY_OFF,
		     .x = HINT_R - 330,
		     .y = STATUS_Y,
		     .w = 330,
		     .h = HUB_LINE_H,
		     .cap = 40},
	/* w follows the hint beside it (console()) */
	[AT_TIME] = {.kind = HUB_KIND_TEXT,
		     .id = C_TIME,
		     .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT,
		     .x = 100,
		     .y = STATUS_Y,
		     .h = HUB_LINE_H,
		     .cap = 12},
};

/*
 * The session list (0x621e64, its rows 0x621c6c; pages_part_term.md 5): "New session" and the
 * sessions, 40 px a row, five in view; a row's mark 12 px inside its border, its text 8 px
 * after the mark, at most 500 px wide; the row in focus white in an outline (1 px, radius 6)
 * as wide as its text, the others at 0x444444 with their mark at a fifth; "[All sessions]"
 * or the agent shown at the right of the first row (to x 564) when there are several.
 */
#define LIST_ROWS 5
#define ROW_H     40
#define LABEL_Y   6 /* a row's label, 27 px high, in the middle of it */
#define ROW_PAD   12
#define MARK_X    (1 + ROW_PAD)
#define NAME_X    (MARK_X + 16 + 8)
#define NAME_W    500
#define MARK_DIM  2 /* a mark out of focus (opacity 0x33) */
#define FILTER_R  564

/*
 * What lies over the console (0x61af86: the box; the panels 0x622cb6, 0x622fd8, 0x623438,
 * 0x6213c2): a black ground of 572 px with a box of 556 px at its left on the right lens and
 * at its right on the left one, its bottom at y 278, as high as what it holds; texts in the
 * 29-px font from 29 px inside the box; its line 520 px.
 */
#define GROUND_W   572
#define BOX_X      2
#define BOX_EYE    16
#define BOX_W      556
#define BOX_BOTTOM 278
#define BOX_IN     29
#define BOX_TEXT_W 520
#define FG_H       29
#define OPT_PITCH  31 /* "Send" and "Cancel", "Yes" and "Cancel" */
#define OPTS_H     76 /* the two of them under their line */
/* lines of a dictation in view: the G2's panel is 216 px at most, over its hint or over Send
 * and Cancel */
#define VOICE_ROWS 5
#define SEND_ROWS  4
#define QUERY_MAX  266

/* ---- state ---- */

/* the G2's states of the page (TERMINAL_UI_STATE_*, table 0x20004da8) */
enum ui {
	U_CLOSED,
	U_CONNECTING,
	U_IDLE,
	U_CLOSING,
	U_CAPTURING, /* the dictation records */
	U_ASR, /* its text is awaited */
	U_FINAL, /* Send / Cancel */
	U_PROCESSING,
	U_INTERRUPT,
	U_QUERY,
	U_NOTE, /* another session awaits the user */
	U_LIST,
	U_PENDING, /* a new session waits for its first prompt */
};
#define IN(...)          ((BIT_MASK_OF(__VA_ARGS__) & BIT(t.ui)) != 0)
#define BIT_MASK_OF(...) (FOR_EACH(BIT, (|), __VA_ARGS__))

enum page {
	P_NONE,
	P_TEXT,
	P_LIST,
	P_CONSOLE
};
enum sicon {
	I_NONE,
	I_SLASH,
	I_VOICE,
	I_SPIN
};
enum op {
	OP_NONE,
	OP_SWITCH,
	OP_CHANGE,
	OP_NEW
}; /* what D_WAIT waits for */

#define TITLE_KEEP 96 /* bytes kept of a session's title: a row shows 500 px */
#define AGENT_KEEP 32 /* of an agent's name: the menu shows 31 */
#define ASR_KEEP   512
#define ASK_KEEP   384
#define OPT_KEEP   129 /* an option whole (128 bytes) */

struct session {
	uint32_t id;
	uint32_t agent;
	uint32_t since; /* uptime s of its prompt's confirmation, 0: none */
	uint8_t state;
	bool seen; /* its wait for the user was shown or passed over */
	char title[TITLE_KEEP];
};

struct agent {
	uint32_t id;
	char name[AGENT_KEEP];
};

/* deadlines, uptime ms (0: none) */
enum {
	D_WATCHDOG,
	D_RECORD,
	D_ASR,
	D_WAIT,
	D_SYNC,
	D_NOTICE,
	D_YES,
	D_CONNECT,
	D_TICK,
	D_COUNT
};

K_MSGQ_DEFINE(term_evq, sizeof(struct hub_event), 8, 2);

/* what term_tick() is asked for from other threads */
#define ASK_START  BIT(0) /* the glasses' menu or shortcut */
#define ASK_FILTER BIT(1) /* the menu's "View options": menu_want */
static atomic_t asked;
static uint8_t menu_want;

static struct term {
	/* the app's (terminal_data.c) */
	bool run; /* opened by the phone, not closed by it */
	bool pending; /* a new session is pending */
	bool submitted; /* ... and its first prompt was confirmed */
	bool syncing; /* a content sync bracket is open */
	bool loaded; /* the bound session's content is here */
	uint8_t n_agents;
	uint8_t n_sessions;
	uint8_t n_options;
	uint32_t current; /* currentSessionId; NEW_ID while a new session is pending */
	uint32_t bound; /* the session the content is of */
	uint32_t synced; /* the session of the open sync */
	uint32_t filter; /* the agent the list shows, 0: all */
	uint32_t query; /* queryId */
	uint32_t pend_since;
	uint16_t asr_len; /* the dictation recognised so far */
	uint16_t asr_done; /* ... of it, the sentences that are final */
	/* the page's (terminal_ui.c) */
	uint8_t ui;
	uint8_t page; /* enum page: what the hub page holds */
	uint8_t over; /* containers over the console */
	uint8_t over_kind; /* OV_* of the box at the bottom, for the app */
	uint8_t over_rows; /* lines of its text */
	uint8_t over_mode; /* the voice input's box: VB_* */
	uint8_t sel; /* the option in focus over the console */
	uint8_t top; /* list: the first row in view */
	uint8_t ret; /* the state a notice came over */
	uint8_t sicon; /* enum sicon shown */
	uint8_t spin; /* the working mark's step */
	uint8_t word_i;
	uint8_t op; /* enum op */
	uint8_t close_code;
	int8_t focus; /* list: -1 "New session", else the row of the sessions shown */
	bool blocked; /* a session's content is being synced: no input */
	bool loading; /* list: a row was picked, the console waits for the app */
	bool hidden; /* ... its entries are not shown meanwhile */
	bool first_list; /* the list after a start is not reported as a display state */
	bool follow; /* the console stays at its end */
	bool word; /* a thinking word is up */
	bool timed; /* the time since the prompt is up */
	bool activated; /* notice: the switch to its session was asked */
	bool deferred; /* a query came under the stop question */
	bool close_wait; /* connecting: the app's close waits for the minimum time */
	uint16_t line; /* console: the first line in view */
	uint16_t bar_y; /* the scroll bar drawn, BAR_NONE: none */
	uint16_t bar_len;
	uint32_t note; /* the session whose wait is shown */
	uint32_t target; /* the session the stop question is about */
	uint32_t word_ms;
	uint32_t secs; /* the time shown */
	/* the link's */
	uint8_t magic; /* of the last decoded message */
	int64_t magic_ms; /* 0: none */
	int64_t due[D_COUNT];
	struct k_timer timer;
} t;

#define BAR_NONE UINT16_MAX

/*
 * The session's entries (terminal_data.c 0x61a59e: 64 records of 512 bytes on a G2), packed
 * one after the other in td->store, the oldest first: {contentId, bytes, wrapped lines, kind}
 * and the text. The oldest go when there are 64 or the room is used up.
 */
#define STORE_CAP   4800
#define RECORDS_MAX 64
#define REC_HDR     9
static struct {
	uint16_t used;
	uint16_t lines; /* of all records */
	uint8_t n;
} store;

struct rec {
	uint32_t id;
	uint16_t len;
	uint16_t lines;
	uint8_t kind;
	const char *text;
};

/*
 * What the app sent, and the scratch of the drawing functions: a block of the kernel heap
 * from the app's OPEN (or its first session list) until the page has gone, as Terminal's
 * memory is the app's while it runs. Without it there are no sessions, agents or entries.
 */
static struct term_data {
	struct agent agents[AGENTS_MAX];
	struct session sessions[SESSIONS_MAX];
	uint32_t option_id[OPTIONS_MAX];
	char option[OPTIONS_MAX][OPT_KEEP];
	char question[ASK_KEEP];
	char asr[ASR_KEEP];
	char view[VIEW_CAP]; /* BLE work thread */
	uint8_t store[STORE_CAP];
} *td;

static void on_event(const struct hub_event *e);
static void enter_session(bool pick, uint32_t tick);
static void ev_list_show(void);
static void ev_query_show(bool refresh);

static bool page_up(void)
{
	return hub_owner() == SID_TERMINAL;
}

static struct session *find(uint32_t id)
{
	for (int i = 0; i < t.n_sessions; i++) {
		if (td->sessions[i].id == id) {
			return &td->sessions[i];
		}
	}
	return NULL;
}

static uint8_t state_of(uint32_t id)
{
	const struct session *s = find(id);

	/* the pending new session works once its prompt is in (0x61bcdc) */
	if (id == NEW_ID) {
		return t.pending && t.submitted ? ST_THINKING : 0;
	}
	return s != NULL ? s->state : 0;
}

static uint32_t now_s(void)
{
	return (uint32_t)(k_uptime_get() / 1000);
}

/* copies UTF-8 text of n bytes into a buffer of size bytes, cut at a character; a control
 * character becomes a blank, but for a line end where `lines` (the texts go into containers
 * that take the bytes 0x10..0x1f as grey levels) */
static uint16_t text_copy(char *out, size_t size, const char *s, uint32_t n, bool lines)
{
	if (n > size - 1) {
		n = size - 1;
		while (n > 0 && (s[n] & 0xc0) == 0x80) {
			n--;
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		out[i] = (uint8_t)s[i] < 0x20 && !(lines && s[i] == '\n') ? ' ' : s[i];
	}
	out[n] = '\0';
	return (uint16_t)n;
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

/* the app's answer to a switch or a new session is awaited (0x61e052) */
static void wait_op(uint8_t op)
{
	t.op = op;
	set_due(D_WAIT, op != OP_NONE ? WAIT_MS : 0);
}

/* ---- pushes: notifies with the magic of the last request plus one ---- */

/* {1 cmd, 2 magic, field: {1 a, 2 b, 3 c}}, the zeros left out */
static void push3(uint32_t cmd, uint32_t a, uint32_t b, uint32_t c)
{
	uint8_t buf[32];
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

/* TERMINAL_THINKING_WORD_SYNC {1 sessionId, 2 text}: the word the glasses picked (0x602b68) */
static void push_word(uint32_t id, const char *s)
{
	uint8_t buf[48];
	struct pb_writer w;
	size_t mark;

	if (!link_active()) {
		return;
	}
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

/* the session's screen and what lies over it (0x6028d6) */
static void push_active(uint8_t overlay)
{
	push3(T_DISPLAY_STATE, DS_ACTIVE, t.current, overlay);
}

/* ---- the entries ---- */

static uint16_t rec_get(uint16_t off, struct rec *r)
{
	const uint8_t *p = &td->store[off];

	memcpy(&r->id, p, 4);
	memcpy(&r->len, p + 4, 2);
	memcpy(&r->lines, p + 6, 2);
	r->kind = p[8];
	r->text = (const char *)p + REC_HDR;
	return off + REC_HDR + r->len;
}

static void store_clear(void)
{
	store.used = 0;
	store.lines = 0;
	store.n = 0;
	t.line = 0;
	t.follow = true;
}

/* the oldest entry goes; the view stays on what it shows */
static void store_drop(void)
{
	struct rec r;
	uint16_t next = rec_get(0, &r);

	memmove(td->store, &td->store[next], store.used - next);
	store.used -= next;
	store.lines -= r.lines;
	store.n--;
	t.line -= MIN(t.line, r.lines);
}

/*
 * CONTENT_UPSERT's entry: one with its contentId (the newest such) gets the kind and the text
 * in its place, another id is a new entry at the end (0x61a59e).
 */
static void store_put(uint32_t id, uint8_t kind, const char *s, uint32_t n)
{
	char text[CONTENT_MAX + 1];
	uint16_t len = text_copy(text, sizeof(text), s, n, true);
	uint16_t lines = hub_text_wrap(HUB_FONT_BG27, text, len, CON_W, 0, NULL, 0);
	uint16_t at = store.used, old = 0, old_lines = 0, off = 0;
	struct rec r;

	/* a row is as high as LVGL's label: a line more after a final line end, one at least */
	lines = MAX(lines + (len != 0 && text[len - 1] == '\n'), 1);
	for (int i = 0; i < store.n; i++) {
		uint16_t next = rec_get(off, &r);

		if (r.id == id) {
			at = off;
			old = next - off;
			old_lines = r.lines;
		}
		off = next;
	}
	while (store.n != 0 && ((old == 0 && store.n >= RECORDS_MAX) ||
				store.used - old + REC_HDR + len > STORE_CAP)) {
		uint16_t first = rec_get(0, &r);

		store_drop();
		if (old != 0 && at == 0) {
			/* the entry itself was the oldest: it comes anew, at the end */
			old = 0;
			old_lines = 0;
			at = store.used;
		} else {
			at -= first;
		}
	}
	memmove(&td->store[at + REC_HDR + len], &td->store[at + old], store.used - at - old);
	memcpy(&td->store[at], &id, 4);
	memcpy(&td->store[at + 4], &len, 2);
	memcpy(&td->store[at + 6], &lines, 2);
	td->store[at + 8] = kind;
	memcpy(&td->store[at + REC_HDR], text, len);
	store.used += REC_HDR + len - old;
	store.lines += lines - old_lines;
	store.n += old == 0;
}

/* ---- drawing ---- */

static void set_text(uint8_t id, const char *s)
{
	hub_set_text(SID_TERMINAL, id, s, strlen(s));
}

static void image(uint8_t id, uint16_t w, uint16_t h, const uint8_t *px)
{
	hub_image_begin(SID_TERMINAL, id, w, h);
	hub_image_data(SID_TERMINAL, id, 0, px, (w + 1) / 2 * h);
	hub_image_end(SID_TERMINAL, id);
}

/*
 * The "View options" of the glasses' menu over the session list (0x6191c4): all sessions or
 * one agent's, when the app named several; elsewhere the menu has its fixed rows only.
 */
static const char *filter_names[AGENTS_MAX + 1]; /* "All sessions" and every agent (up to ten) */
static struct sys_menu_item term_menu[] = {
	{.name = TXT_VIEW, .options = filter_names, .id = 1, .pending = SYS_MENU_NONE},
};

static void menu_pick(uint8_t id, int option)
{
	menu_want = (uint8_t)option;
	atomic_or(&asked, ASK_FILTER);
	link_kick();
}

/* agents with sessions to tell apart (0x6217a4) */
static bool several(void)
{
	if (t.n_agents < 2) {
		return false;
	}
	for (int i = 1; i < t.n_sessions; i++) {
		if (td->sessions[i].agent != td->sessions[0].agent) {
			return true;
		}
	}
	return t.n_sessions == 0;
}

static void menu_set(bool list)
{
	uint8_t n = MIN(t.n_agents, ARRAY_SIZE(filter_names) - 1);

	if (!list || !several()) {
		sys_menu_set_app_items(SID_TERMINAL, NULL, 0, 0, NULL);
		return;
	}
	filter_names[0] = TXT_ALL;
	term_menu[0].checked = 0;
	for (int i = 0; i < n; i++) {
		filter_names[i + 1] = td->agents[i].name;
		if (td->agents[i].id == t.filter) {
			term_menu[0].checked = i + 1;
		}
	}
	term_menu[0].option_count = n + 1;
	sys_menu_set_app_items(SID_TERMINAL, term_menu, 1, 0, menu_pick);
}

/* Terminal's containers: its page when none is up, else in the place of the ones that are */
static int page_put(uint8_t page, const struct hub_container_def *c, uint8_t n)
{
	int err = page_up() ? hub_rebuild(SID_TERMINAL, c, n)
			    : hub_open_containers(SID_TERMINAL, c, n, HUB_PF_SLIDES, on_event);

	if (err == 0) {
		t.page = page;
		t.over = 0;
		t.over_kind = OV_NONE;
		t.sicon = I_NONE;
		t.bar_y = BAR_NONE;
		t.timed = false;
	}
	return err;
}

/* "Connecting to host": a label as wide as the canvas in its middle, the text centred in it
 * (terminal_ui_action_menu_start 0x61b56c) */
static int text_page(const char *s)
{
	struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = C_TEXT,
		.flags = HUB_CF_CENTER,
		.w = HUB_CANVAS_W,
		.h = HUB_LINE_H,
		.text = {s, strlen(s)},
	};

	for (const char *nl = strchr(s, '\n'); nl != NULL; nl = strchr(nl + 1, '\n')) {
		c.h += HUB_LINE_H;
	}
	c.y = (HUB_CANVAS_H - c.h + 1) / 2;
	return page_put(P_TEXT, &c, 1);
}

/*
 * A mark of 16 x 16, drawn here: the prompt's stroke, the three bars of a recording, and the
 * working mark, whose six steps are a dot that grows to a dash and parts into two that leave
 * to the sides (the G2's animation of 100 ms a step, 0x61a814).
 */
static void icon_draw(uint8_t px[SICON / 2 * SICON], uint8_t icon, uint8_t step)
{
	static const uint8_t spin[][2] = {{7, 1}, {6, 2}, {4, 2}, {2, 2}, {0, 2}};

#define DOT(x, y) (px[(y) * (SICON / 2) + (x) / 2] |= (x) & 1 ? GREY_ICON : GREY_ICON << 4)
	memset(px, 0, SICON / 2 * SICON);
	switch (icon) {
	case I_SLASH:
		for (int y = 0; y < SICON; y++) {
			DOT(11 - y * 8 / SICON, y);
			DOT(12 - y * 8 / SICON, y);
		}
		break;
	case I_VOICE:
		for (int y = 1; y < SICON - 1; y++) {
			if (y >= 4 && y < 12) {
				DOT(3, y);
				DOT(4, y);
				DOT(11, y);
				DOT(12, y);
			}
			DOT(7, y);
			DOT(8, y);
		}
		break;
	case I_SPIN:
		for (int i = 0; step < ARRAY_SIZE(spin) && i < spin[step][1]; i++) {
			for (int y = 7; y < 9; y++) {
				DOT(spin[step][0] + i, y);
				DOT(SICON - 1 - spin[step][0] - i, y);
			}
		}
		break;
	default:
		break;
	}
#undef DOT
}

/* the status bar's mark */
static void status_icon(uint8_t icon)
{
	uint8_t px[SICON / 2 * SICON];

	if (icon == t.sicon && icon != I_SPIN) {
		return;
	}
	if (icon == I_SPIN && t.sicon != I_SPIN) {
		t.spin = 0;
	}
	t.sicon = icon;
	icon_draw(px, icon, t.spin);
	image(C_SICON, SICON, SICON, px);
	set_due(D_TICK, icon == I_SPIN || t.timed ? TICK_MS : 0);
}

/* the time since the session's prompt, "%lus" or "%lum%02lus", when it has one (0x61a90c) */
static void status_time(bool show)
{
	const struct session *s = find(t.current);
	uint32_t since = t.current == NEW_ID ? t.pend_since : s != NULL ? s->since : 0;
	uint32_t secs = now_s() - since;
	char text[16] = "";

	show = show && since != 0 && now_s() >= since;
	if (show == t.timed && (!show || secs == t.secs)) {
		return;
	}
	t.timed = show;
	t.secs = secs;
	if (show && secs < 60) {
		snprintf(text, sizeof(text), "%us", secs);
	} else if (show) {
		snprintf(text, sizeof(text), "%um%02us", secs / 60, secs % 60);
	}
	set_text(C_TIME, text);
	set_due(D_TICK, show || t.sicon == I_SPIN ? TICK_MS : 0);
}

/* the status bar: its mark, its text and its hint (NULL: as it is), and whether the time
 * since the prompt shows */
static void status(uint8_t icon, const char *text, const char *hint, bool time)
{
	if (t.page != P_CONSOLE) {
		return;
	}
	status_icon(icon);
	if (text != NULL) {
		set_text(C_STATUS, text);
	}
	if (hint != NULL) {
		set_text(C_HINT, hint);
	}
	status_time(time);
}

/* "Waiting input" (0x61b84c) */
static void status_idle(void)
{
	t.word = false;
	status(I_SLASH, TXT_WAITING, TXT_HOLD_INPUT, false);
}

/* the scroll bar, as LVGL sizes and places it for `lines` lines of which CON_ROWS show from
 * t.line on: grey 3, 4 px wide, its ends rounded */
static void bar_draw(void)
{
	uint16_t len = 0, y = BAR_NONE;
	uint32_t h = CON_ROWS * PITCH, max;

	if (store.lines > CON_ROWS && !t.hidden) {
		max = (store.lines - CON_ROWS) * PITCH;
		len = MAX(BAR_TRACK * h / (h + max), BAR_MIN);
		y = (BAR_TRACK - len) * t.line * PITCH / max;
	}
	if (y == t.bar_y && len == t.bar_len) {
		return;
	}
	t.bar_y = y;
	t.bar_len = len;
	memset(td->view, 0, BAR_TRACK * 2);
	if (len != 0) {
		memset(&td->view[y * 2], GREY_OFF << 4 | GREY_OFF, len * 2);
		td->view[y * 2] = GREY_OFF;
		td->view[y * 2 + 1] = GREY_OFF << 4;
		memcpy(&td->view[(y + len - 1) * 2], &td->view[y * 2], 2);
	}
	image(C_BAR, 4, BAR_TRACK / 2, (const uint8_t *)td->view);
	image(C_BAR2, 4, BAR_TRACK / 2, (const uint8_t *)&td->view[BAR_TRACK]);
}

/* the mark of an entry (0x62001a): the prompt's stroke before what the user said, ">" before
 * the agent's first answer to it and before its tools, "?" before a question */
static char rec_icon(uint8_t kind, uint8_t before)
{
	switch (kind) {
	case KIND_USER:
	case KIND_ANSWER:
		return '/';
	case KIND_AGENT:
		return before == KIND_USER || before == KIND_ANSWER ? '>' : 0;
	case KIND_TOOL:
		return '>';
	case KIND_QUERY:
		return '?';
	default:
		return 0;
	}
}

/*
 * The console's lines (0x620460: the rows bound to the records in view): the eight from
 * t.line on, or the last eight while it follows its end; an entry's lines wrapped as its
 * label's are, tool activity and questions at 0x333333.
 */
static void view(void)
{
	char icons[CON_ROWS * 3];
	uint16_t ends[CON_ROWS + 1];
	uint16_t off = 0, line = 0, max = store.lines > CON_ROWS ? store.lines - CON_ROWS : 0;
	size_t len = 0, ilen = 0;
	uint8_t rows = 0, before = KIND_NONE;
	struct rec r;

	if (t.page != P_CONSOLE) {
		return;
	}
	if (t.follow || t.line > max) {
		t.line = max;
	}
	for (int i = 0; i < store.n && rows < CON_ROWS && !t.hidden; i++, before = r.kind) {
		uint16_t first, want, got;
		bool dim;
		char icon;

		off = rec_get(off, &r);
		if (line + r.lines <= t.line) {
			line += r.lines;
			continue;
		}
		first = t.line > line ? t.line - line : 0;
		want = MIN(r.lines - first, CON_ROWS - rows);
		line += r.lines;
		dim = r.kind == KIND_TOOL || r.kind == KIND_QUERY;
		icon = rec_icon(r.kind, before);
		/* the line before the first one wanted ends where that one starts */
		got = hub_text_wrap(HUB_FONT_BG27, r.text, r.len, CON_W, first ? first - 1 : 0,
				    ends, want + (first != 0));
		got = MIN(got > (first ? first - 1 : 0) ? got - (first ? first - 1 : 0) : 0,
			  want + (first != 0));
		for (int k = 0; k < want; k++, rows++) {
			int at = k + (first != 0);
			uint16_t from = at == 0 ? 0 : at <= got ? ends[at - 1] : r.len;
			uint16_t to = at < got ? ends[at] : r.len;

			while (to > from && (r.text[to - 1] == '\n' || r.text[to - 1] == '\r')) {
				to--;
			}
			/* (room is left for the other rows; a line never needs that much) */
			while (to - from > sizeof(td->view) - len - 2 * (CON_ROWS - rows)) {
				do {
					to--;
				} while (to > from && (r.text[to] & 0xc0) == 0x80);
			}
			if (rows != 0) {
				td->view[len++] = '\n';
				icons[ilen++] = '\n';
			}
			td->view[len++] = LV(dim ? GREY_OFF : 15);
			memcpy(&td->view[len], &r.text[from], to - from);
			len += to - from;
			if (icon != 0 && first == 0 && k == 0) {
				icons[ilen++] = LV(dim ? MARK_DIM : GREY_ICON);
				icons[ilen++] = icon;
			}
		}
	}
	hub_set_text(SID_TERMINAL, C_BODY, td->view, len);
	hub_set_text(SID_TERMINAL, C_ICONS, icons, ilen);
	bar_draw();
}

/* the console's page, without anything over it; its lines and status bar are the caller's */
static int console(void)
{
	struct hub_container_def c[ARRAY_SIZE(con_c)];

	if (t.page == P_CONSOLE) {
		return 0;
	}
	memcpy(c, con_c, sizeof(c));
	/* the time's right edge is 8 px before the hint, which is the widest there is while
	 * a time shows */
	c[AT_TIME].w = HINT_R - 8 -
		       hub_text_width(HUB_FONT_BG27, TXT_HOLD_STOP, sizeof(TXT_HOLD_STOP) - 1) -
		       c[AT_TIME].x;
	return page_put(P_CONSOLE, c, ARRAY_SIZE(c));
}

/* ---- what lies over the console ---- */

/* the app hears that the box at the bottom has gone (0x623268, 0x6216ba, 0x6237a2) */
static void over_close(void)
{
	if (t.over != 0 && t.page == P_CONSOLE) {
		hub_trim(SID_TERMINAL, t.over);
	}
	t.over = 0;
	t.over_rows = 0;
	if (t.over_kind != OV_NONE) {
		t.over_kind = OV_NONE;
		push_active(OV_NONE);
	}
}

/* containers over the console, in the place of the ones that are; the app hears of a box at
 * the bottom that is new (0x6028d6 with the overlay's kind) */
static void over_put(uint8_t kind, const struct hub_container_def *c, uint8_t n)
{
	if (console() != 0) {
		return;
	}
	if (t.over != 0) {
		hub_trim(SID_TERMINAL, t.over);
		t.over = 0;
	}
	if (hub_append(SID_TERMINAL, c, n) == 0) {
		t.over = n;
	}
	if (t.over_kind != kind) {
		t.over_kind = kind;
		if (kind != OV_NONE) {
			push_active(kind);
		}
	}
}

/* wrapped lines of a text in the boxes' font, as high as LVGL's label of it */
static uint16_t fg_lines(const char *s, int width)
{
	size_t len = strlen(s);
	uint16_t n = hub_text_wrap(HUB_FONT_FG29, s, len, width, 0, NULL, 0);

	return MAX(n + (len != 0 && s[len - 1] == '\n'), 1);
}

/*
 * A box's two containers: its ground, black, the same on both lenses, with the console under
 * it at half its grey, and in it the outlined box, `inset` px from the ground's left edge on
 * the right lens and 16 more on the left.
 */
static void box_frame(struct hub_container_def *c, uint16_t x, uint16_t y, uint16_t ground_w,
		      uint16_t inset, uint16_t w, uint16_t h)
{
	c[0] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_GROUND,
		.flags = HUB_CF_OPAQUE | HUB_CF_DIM_UNDER,
		.x = x,
		.y = y,
		.w = ground_w,
		.h = h,
	};
	c[1] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_BOX,
		.border_width = 1,
		.border_color = 15,
		.border_radius = 6,
		.eye_dx = BOX_EYE,
		.x = x + inset,
		.y = y,
		.w = w,
		.h = h,
	};
}

/* a text of the boxes: the 29-px font, shifted with its box on the left lens */
static void box_text(struct hub_container_def *c, uint8_t id, uint16_t flags, uint16_t x,
		     uint16_t y, uint16_t w, uint16_t h, const char *s)
{
	*c = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = id,
		.flags = flags,
		.font = HUB_FONT_FG29,
		.eye_dx = BOX_EYE,
		.x = x,
		.y = y,
		.w = w,
		.h = h,
		.text = {s, strlen(s)},
	};
}

/* two options, the one in focus white; the arrow before it is the font's ">" in the place of
 * the G2's 16 x 16 icon */
static void two_options(char *out, size_t size, const char *first)
{
	snprintf(out, size, "%c%s\n%c%s", LV(t.sel == 0 ? 15 : GREY_OFF), first,
		 LV(t.sel == 1 ? 15 : GREY_OFF), "Cancel");
}

/*
 * A box at the bottom with a text and, under a line, a grey hint or two options (the voice
 * input 0x622cb6 and its Send / Cancel 0x622fd8, the stop question 0x623438). `rows` lines of
 * the text show, its end if it has more. `mark`: the recording's bars before the text's foot.
 */
static void over_box(uint8_t kind, const char *text, uint8_t rows, const char *hint,
		     const char *first, bool mark)
{
	/* the stop question keeps its title 6 px from the options and 8 px from the box's foot */
	bool ask = kind == OV_INTERRUPT;
	uint16_t text_h = rows * FG_H, under = hint != NULL ? 40 : OPTS_H;
	uint16_t h =
		MAX(1 + 8 + text_h + (ask ? 10 : 4) + under + (ask ? 8 : 0) + 1, ask ? 120 : 80);
	uint16_t y = BOX_BOTTOM - h, line_y = y + 9 + text_h + (ask ? 10 : 4);
	uint16_t x = BOX_X + BOX_IN;
	uint8_t px[SICON / 2 * SICON];
	char opts[48];
	struct hub_container_def box[6], *c = &box[1];

	box_frame(box, BOX_X, y, GROUND_W, 0, BOX_W, h);
	box_text(&c[1], C_OTEXT, HUB_CF_TAIL, x, y + 9, BOX_TEXT_W, text_h, text);
	c[1].cap = ASR_KEEP;
	/* the line: a box of one row that is all border */
	box_text(&c[2], C_OLINE, 0, x, line_y, BOX_TEXT_W, 1, "");
	c[2].border_width = 1;
	c[2].border_color = 15;
	if (hint != NULL) {
		snprintf(opts, sizeof(opts), "%c%s", LV(GREY_OFF), hint);
		box_text(&c[3], C_OPTS, HUB_CF_NOWRAP | HUB_CF_LEVELS, x, line_y + 6, BOX_TEXT_W,
			 FG_H, opts);
		icon_draw(px, mark ? I_VOICE : I_NONE, 0);
		c[4] = (struct hub_container_def){
			.kind = HUB_KIND_IMAGE,
			.id = C_ARROW,
			.eye_dx = BOX_EYE,
			.x = BOX_X + 9,
			.y = y + 9 + text_h - SICON - 2,
			.w = SICON,
			.h = SICON,
			.img_w = SICON,
			.img_h = SICON,
			.pixels = px,
		};
	} else {
		two_options(opts, sizeof(opts), first);
		box_text(&c[3], C_OPTS, HUB_CF_NOWRAP | HUB_CF_LEVELS, x, line_y + 9, BOX_TEXT_W,
			 OPT_PITCH + FG_H, opts);
		box_text(&c[4], C_ARROW, HUB_CF_NOWRAP, BOX_X + 9, line_y + 9, 20, OPT_PITCH + FG_H,
			 t.sel == 0 ? ">" : "\n>");
		c[3].line_space = OPT_PITCH - FG_H;
		c[4].line_space = OPT_PITCH - FG_H;
		c[4].cap = 4;
	}
	c[3].cap = sizeof(opts);
	over_put(kind, box, ARRAY_SIZE(box));
	t.over_rows = rows;
}

/* the focus moves between a box's two options: the app is told (0x623190, 0x62376e) */
static void over_select(uint8_t sel, const char *first)
{
	char opts[48];

	if (sel == t.sel || t.over == 0) {
		return;
	}
	t.sel = sel;
	two_options(opts, sizeof(opts), first);
	set_text(C_OPTS, opts);
	set_text(C_ARROW, sel == 0 ? ">" : "\n>");
	push3(T_OVERLAY_FOCUS, t.over_kind, sel, 0);
}

/* the voice input's box: what was recognised, "Listening..." before there is any, over the
 * hint of the recording or of the wait for its text, or over Send and Cancel */
enum {
	VB_RECORD,
	VB_WAIT,
	VB_ASK
};

static void voice_box(uint8_t mode)
{
	const char *text = t.asr_len != 0 ? td->asr : mode == VB_RECORD ? TXT_LISTENING : "";
	uint16_t rows = MIN(fg_lines(text, BOX_TEXT_W), mode == VB_ASK ? SEND_ROWS : VOICE_ROWS);

	if (t.over_kind == OV_VOICE && t.over != 0 && rows == t.over_rows && mode == t.over_mode) {
		/* the same box: its text */
		set_text(C_OTEXT, text);
		return;
	}
	t.sel = 0;
	over_box(OV_VOICE, text, rows,
		 mode == VB_RECORD ? TXT_RELEASE
		 : mode == VB_WAIT ? TXT_PROCESSING
				   : NULL,
		 "Send", mode == VB_RECORD);
	t.over_mode = mode;
}

#define ARROW_CAP (OPTIONS_MAX * 6 + 2) /* a line end for each line before the arrow */

/* a query's options, the one in focus white, and the arrow's column beside them: their lines,
 * and `top`, the first one in view when they are more than `fit` (the option in focus and the
 * line after it stay in view, 0x621134) */
static size_t query_options(char *arrow, uint16_t *rows, uint16_t fit, uint16_t *top)
{
	size_t len = 0, alen = 0;
	uint16_t end = 0;

	*rows = 0;
	for (int i = 0; i < t.n_options; i++) {
		uint16_t lines = fg_lines(td->option[i], BOX_TEXT_W);

		if (i == t.sel) {
			arrow[alen++] = '>';
			end = *rows + lines + (i + 1 < t.n_options);
		}
		for (int k = 0; k < lines && i < t.sel && alen < ARROW_CAP - 2; k++) {
			arrow[alen++] = '\n';
		}
		*rows += lines;
		len += snprintf(&td->view[len], sizeof(td->view) - len, "%s%c%s", i ? "\n" : "",
				LV(i == t.sel ? 15 : GREY_OFF), td->option[i]);
		len = MIN(len, sizeof(td->view) - 1);
	}
	arrow[alen] = '\0';
	*top = end > fit ? MIN(end, *rows) - fit : 0;
	return len;
}

/*
 * A query's panel (0x6213c2): the question from 9 px inside the box, 540 px wide, and its
 * options 20 px further in, 2 px apart, the one in focus white behind the arrow. At most
 * 266 px high: a G2 scrolls what is more; here the question gives way to the options, of
 * which those around the one in focus show.
 */
#define QUERY_FIT ((QUERY_MAX - 2 - 16 + 2) / (FG_H + 2))

/* the options' first line in view (a text that was set shows from its top) */
static void query_scroll(uint16_t top)
{
	if (top != 0) {
		hub_scroll(SID_TERMINAL, C_OPTS, top);
		hub_scroll(SID_TERMINAL, C_ARROW, top);
	}
}

static void query_box(void)
{
	char arrow[ARROW_CAP];
	uint16_t opt_rows, opt_h, top, ask_rows, h, y;
	size_t len = query_options(arrow, &opt_rows, QUERY_FIT, &top);
	struct hub_container_def c[5];
	uint8_t n = 2;

	opt_h = MIN(opt_rows, QUERY_FIT) * (FG_H + 2) - 2;
	ask_rows = MIN(fg_lines(td->question, BOX_TEXT_W + 20),
		       MAX(QUERY_MAX - 2 - 16 - 10 - (int)opt_h, 0) / FG_H);
	h = MAX(1 + 8 + (ask_rows ? ask_rows * FG_H + 10 : 0) + opt_h + 8 + 1, 120);
	y = BOX_BOTTOM - h;
	box_frame(c, BOX_X, y, GROUND_W, 0, BOX_W, h);
	y += 9;
	if (ask_rows != 0) {
		box_text(&c[n++], C_OTEXT, HUB_CF_TAIL, BOX_X + 9, y, BOX_TEXT_W + 20,
			 ask_rows * FG_H, td->question);
		y += ask_rows * FG_H + 10;
	}
	box_text(&c[n], C_OPTS, HUB_CF_LEVELS, BOX_X + BOX_IN, y, BOX_TEXT_W, opt_h, "");
	c[n].text = (struct hub_str){td->view, len};
	c[n].cap = OPTIONS_MAX * (OPT_KEEP + 2);
	c[n++].line_space = 2;
	box_text(&c[n], C_ARROW, HUB_CF_NOWRAP, BOX_X + 9, y, 20, opt_h, arrow);
	c[n].cap = sizeof(arrow);
	c[n++].line_space = 2;
	over_put(OV_QUERY, c, n);
	query_scroll(top);
}

/* the focus moves to another option of the query: the app is told (0x62168a) */
static void query_select(uint8_t sel)
{
	char arrow[ARROW_CAP];
	uint16_t rows, top;
	size_t len;

	t.sel = sel;
	len = query_options(arrow, &rows, QUERY_FIT, &top);
	hub_set_text(SID_TERMINAL, C_OPTS, td->view, len);
	set_text(C_ARROW, arrow);
	query_scroll(top);
	push3(T_OVERLAY_FOCUS, OV_QUERY, sel, 0);
}

/*
 * The notice of a session that awaits the user (0x623848): a box at the top, in the middle,
 * around "?" and the session's title over "Permission needed"; no display state of the app's.
 */
static void note_box(void)
{
	const struct session *s = find(t.note);
	uint8_t lines = s != NULL ? 2 : 1;
	int w = hub_text_width(HUB_FONT_FG29, TXT_PERMISSION, sizeof(TXT_PERMISSION) - 1);
	uint16_t h = MAX(lines * FG_H + 14, 68), x;
	char text[TITLE_KEEP + sizeof(TXT_PERMISSION) + 1];
	struct hub_container_def c[4];

	snprintf(text, sizeof(text), "%s%s" TXT_PERMISSION, s != NULL ? s->title : "",
		 s != NULL ? "\n" : "");
	if (s != NULL) {
		w = MAX(w, hub_text_width(HUB_FONT_FG29, s->title, strlen(s->title)));
	}
	w = MIN(w, 480);
	/* the ground, 84 px wider than the text, in the middle; the box, 54 px wider, 7 px
	 * into it on the right lens */
	x = (HUB_CANVAS_W - (w + 84)) / 2;
	box_frame(c, x, 0, w + 84, 15 - BOX_EYE / 2, w + 54, h);
	x += 15 - BOX_EYE / 2;
	box_text(&c[2], C_ARROW, HUB_CF_NOWRAP, x + 13, (h - FG_H) / 2, 20, FG_H, "?");
	box_text(&c[3], C_OTEXT, HUB_CF_NOWRAP, x + 13 + SICON + 12, (h - lines * FG_H) / 2, w,
		 lines * FG_H, text);
	over_put(OV_NONE, c, ARRAY_SIZE(c));
}

/* ---- the session list ---- */

/* the sessions the list shows: all, or the agent's the user chose among several (0x621808) */
static uint8_t shown(const struct session **row)
{
	uint32_t agent = several() ? t.filter : 0;
	uint8_t n = 0;

	for (int i = 0; i < t.n_sessions; i++) {
		if (agent == 0 || td->sessions[i].agent == agent) {
			row[n++] = &td->sessions[i];
		}
	}
	return n;
}

static const char *agent_name(uint32_t id)
{
	for (int i = 0; i < t.n_agents; i++) {
		if (td->agents[i].id == id) {
			return td->agents[i].name;
		}
	}
	return NULL;
}

/* the row the list starts on: the current session's, else the first, else "New session"
 * (0x621900) */
static int8_t focus_first(void)
{
	const struct session *row[SESSIONS_MAX];
	uint8_t n = shown(row);

	for (int i = 0; i < n; i++) {
		if (row[i]->id == t.current) {
			return i;
		}
	}
	return n != 0 ? 0 : -1;
}

/*
 * A session's row (0x621b50): its title, and " - " and its agent while all agents' sessions
 * are listed together; what is wider than 500 px loses the title's end to "...". Returns
 * its bytes, *width its px.
 */
static size_t row_text(char *out, size_t size, const struct session *s, int *width)
{
	const char *agent = several() && t.filter == 0 ? agent_name(s->agent) : NULL;
	size_t keep = strlen(s->title), n;

	for (;;) {
		n = snprintf(out, size, "%.*s%s%s%s", (int)keep, s->title,
			     keep < strlen(s->title) ? "..." : "", agent != NULL ? " - " : "",
			     agent != NULL ? agent : "");
		n = MIN(n, size - 1);
		*width = hub_text_width(HUB_FONT_BG27, out, n);
		if (*width <= NAME_W || keep == 0) {
			return n;
		}
		/* about as many characters less as the text is too wide, one at least */
		keep -= MIN(keep, MAX((size_t)(*width - NAME_W) / 14, 1));
		while (keep > 0 && (s->title[keep] & 0xc0) == 0x80) {
			keep--;
		}
	}
}

/* the list's page for its focus: built anew for every change, as the outline of the row in
 * focus moves and is as wide as its text */
static void list_draw(void)
{
	const struct session *row[SESSIONS_MAX];
	uint8_t n = shown(row), total = n + 1, k = 0;
	char marks[LIST_ROWS * 3], label[AGENT_KEEP + 4];
	const char *filter = t.filter != 0 ? agent_name(t.filter) : TXT_ALL;
	size_t len = 0, mlen = 0;
	int width = 0, at;
	struct hub_container_def c[4] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_NAMES,
		 .flags = HUB_CF_NOWRAP | HUB_CF_LEVELS,
		 .line_space = ROW_H - HUB_LINE_H,
		 .x = NAME_X,
		 .y = LABEL_Y,
		 .w = HUB_CANVAS_W - NAME_X,
		 .h = (LIST_ROWS - 1) * ROW_H + HUB_LINE_H},
		{.kind = HUB_KIND_TEXT,
		 .id = C_MARKS,
		 .flags = HUB_CF_NOWRAP | HUB_CF_LEVELS,
		 .line_space = ROW_H - HUB_LINE_H,
		 .x = MARK_X,
		 .y = LABEL_Y,
		 .w = 20,
		 .h = (LIST_ROWS - 1) * ROW_H + HUB_LINE_H},
		{.kind = HUB_KIND_TEXT,
		 .id = C_FOCUS,
		 .border_width = 1,
		 .border_color = 15,
		 .border_radius = 6,
		 .h = ROW_H},
		{.kind = HUB_KIND_TEXT,
		 .id = C_FILTER,
		 .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT,
		 .level = GREY_OFF,
		 .x = FILTER_R - NAME_W,
		 .y = LABEL_Y,
		 .w = NAME_W,
		 .h = HUB_LINE_H},
	};

	t.focus = CLAMP(t.focus, -1, n - 1);
	/* the row in focus keeps a neighbour in view where it has one (0x5b4772) */
	at = t.focus + 1;
	if (at - t.top < 2) {
		t.top = MIN(t.top, MAX(at - 1, 0));
	} else if (at - t.top >= LIST_ROWS - 2) {
		t.top = MAX(t.top, MIN(at + 1, total - 1) - (LIST_ROWS - 1));
	}
	t.top = MIN(t.top, MAX(total - LIST_ROWS, 0));
	for (int i = t.top; k < LIST_ROWS && i < total; i++, k++) {
		bool sel = i == at;
		uint8_t st = i == 0 ? 0 : row[i - 1]->state;

		if (k != 0) {
			td->view[len++] = '\n';
			marks[mlen++] = '\n';
		}
		td->view[len++] = LV(sel ? 15 : HUB_LEVEL_DIM);
		if (i == 0) {
			len += snprintf(&td->view[len], sizeof(td->view) - len, TXT_NEW);
			width = hub_text_width(HUB_FONT_BG27, TXT_NEW, sizeof(TXT_NEW) - 1);
		} else {
			len += row_text(&td->view[len], sizeof(td->view) - len, row[i - 1], &width);
		}
		/* the row's mark (0x621b0a): "+", the working mark's dash, "?" for a session
		 * that awaits the user, else the prompt's stroke */
		marks[mlen++] = LV(sel ? GREY_ICON : MARK_DIM);
		marks[mlen++] = i == 0                ? '+'
				: ST_WORKING(st)      ? '-'
				: st == ST_AWAIT_USER ? '?'
						      : '/';
		if (sel) {
			c[2].y = k * ROW_H;
			c[2].w = NAME_X + width + ROW_PAD + 1;
		}
	}
	c[0].text = (struct hub_str){td->view, len};
	c[1].text = (struct hub_str){marks, mlen};
	if (several() && t.top == 0 && filter != NULL) {
		c[3].text = (struct hub_str){label, snprintf(label, sizeof(label), "[%s]", filter)};
	}
	page_put(P_LIST, c, ARRAY_SIZE(c));
}

/* ---- the page comes and goes ---- */

/* the launch check of a G2 (SVC_Settings_AppLaunchCheck 0x46f402): nothing starts in silent
 * mode or during an update */
static bool may_start(void)
{
	return get_dashboard_state()->display_mode != DISPLAY_SILENT && !link_updating();
}

static void voice_off(void)
{
	mic_release(SID_TERMINAL);
	set_due(D_RECORD, 0);
	set_due(D_ASR, 0);
}

/* what the app sent is forgotten (the memset of 0x6199a8, 0x61a396) */
static void data_clear(void)
{
	memset(&t, 0, offsetof(struct term, ui));
	store_clear();
}

/* room for what the app sends; false: there is none */
static bool data_need(void)
{
	if (td == NULL) {
		td = k_malloc(sizeof(*td));
	}
	return td != NULL;
}

static void data_free(void)
{
	data_clear();
	k_free(td);
	td = NULL;
}

/* ... and what the page was at, with its deadlines (0x61d1d8) */
static void ui_clear(void)
{
	memset(&t.ui, 0, offsetof(struct term, magic) - offsetof(struct term, ui));
	for (int i = 0; i < D_COUNT; i++) {
		t.due[i] = 0;
	}
	arm();
}

/*
 * The page has gone, or goes now (the G2's display exit, 0x6199a8 event 5): the menu's
 * entries and the microphone are given back and the app is told (EXIT_NOTIFY) unless it
 * closed Terminal itself. Everything is forgotten.
 */
static void display_exit(void)
{
	bool tell = t.run;

	hub_close(SID_TERMINAL);
	sys_menu_clear_app_items(SID_TERMINAL);
	mic_release(SID_TERMINAL);
	data_free();
	ui_clear();
	if (tell) {
		push3(T_EXIT_NOTIFY, 0, 0, 0);
	}
}

/* An end notice (common_exit_prompt_show 0x5b5bb0): its text for `ms`, then the page goes.
 * Nothing but that leaves the CLOSING state. */
static void notice(const char *s, uint32_t ms)
{
	struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = C_TEXT,
		.flags = HUB_CF_CENTER | HUB_CF_NOWRAP,
		.text = {s, strlen(s)},
	};

	g2_text_centre(&c);
	voice_off();
	sys_menu_clear_app_items(SID_TERMINAL);
	if (page_put(P_TEXT, &c, 1) != 0) {
		display_exit();
		return;
	}
	t.ui = U_CLOSING;
	for (int i = 0; i < D_COUNT; i++) {
		t.due[i] = 0;
	}
	set_due(D_NOTICE, ms);
}

/* the app closed Terminal (0x61b322): "Terminal closed.", or for its reason the longer word */
static void ev_app_exit(uint32_t code)
{
	if (code == ERR_NO_HOST) {
		notice(TXT_WELCOME, NOTICE_LONG);
	} else if (code == ERR_HOST_OFFLINE) {
		notice(TXT_WORKSPACE, NOTICE_LONG);
	} else {
		notice(TXT_CLOSED, NOTICE_MS);
	}
}

/* the user ends Terminal, or the app has gone silent (0x61b384) */
static void ev_menu_exit(bool lost)
{
	if (IN(U_CLOSED, U_CLOSING)) {
		return;
	}
	notice(lost ? G2_TXT_LOST : TXT_CLOSED, lost ? NOTICE_LONG : NOTICE_MS);
}

/*
 * The page starts with the app's sessions (0x61b800): the session list, which is not reported
 * as a display state this once. False: nothing may start now.
 */
static bool app_start(void)
{
	if (!page_up() && !may_start()) {
		return false;
	}
	set_due(D_CONNECT, 0);
	t.first_list = true;
	t.focus = focus_first();
	t.top = 0;
	t.ui = U_LIST;
	ev_list_show();
	if (!page_up()) {
		/* no page (the hub has no room): the app's sessions stay, as with a start
		 * that was refused */
		ui_clear();
		return false;
	}
	return true;
}

/* ---- the page's actions (terminal_ui.c, terminal_session_list_ui.c) ---- */

/* the session list comes up (terminal_ui_action_session_list_show 0x622348), t.focus its row */
static void ev_list_show(void)
{
	uint8_t from = t.ui;

	for (int i = 0; i < t.n_sessions; i++) {
		if (td->sessions[i].state == ST_AWAIT_USER) {
			td->sessions[i].seen = true;
		}
	}
	if (from == U_PENDING && t.pending && !t.submitted) {
		/* "new session pending cancelled before selector reopen" */
		push3(T_NEW_SESSION_CANCEL, 0, 0, 0);
		t.pending = false;
		if (t.current == NEW_ID) {
			t.current = 0;
		}
	}
	voice_off();
	over_close();
	t.loading = false;
	t.hidden = false;
	t.ui = U_LIST;
	list_draw();
	menu_set(true);
	if (t.first_list) {
		t.first_list = false;
	} else {
		push3(T_DISPLAY_STATE, DS_LIST, 0, 0);
	}
	push3(T_LIST_FOCUS, t.focus + 1, 0, 0);
}

/* the list as the app's data now has it (terminal_ui_action_session_list_update 0x6224f0):
 * `keep` its row in focus, else the one a list starts on */
static void list_refresh(bool keep)
{
	if (!keep) {
		t.focus = focus_first();
	}
	if (t.ui == U_LIST && !t.loading) {
		list_draw();
		menu_set(true);
	}
}

/* the console waits for the app: empty, no hint (0x621db6) */
static void list_wait(uint8_t op)
{
	wait_op(op);
	t.loading = true;
	t.hidden = true;
	if (console() == 0) {
		view();
		status(I_SLASH, " ", "", false);
	}
}

/* the app refused or did not answer: the list again (0x622938, 0x622a80) */
static void list_back(void)
{
	wait_op(OP_NONE);
	if (t.ui == U_LIST && t.loading) {
		t.loading = false;
		t.hidden = false;
		list_draw();
	}
}

/* a click on the row in focus (0x622260, terminal_ui_action_session_list_select 0x6226fc) */
static void list_pick(void)
{
	const struct session *row[SESSIONS_MAX];
	uint8_t n = shown(row);

	if (!t.run || t.focus >= n) {
		return;
	}
	if (t.focus < 0) {
		/* NEW_SESSION_REQUEST {1 agentId}: the agent shown, none for all */
		push3(T_NEW_SESSION_REQUEST, several() ? t.filter : 0, 0, 0);
		list_wait(OP_NEW);
	} else if (row[t.focus]->id == t.current && t.bound == t.current && t.loaded) {
		/* the session whose content is here: back to it */
		push_active(OV_NONE);
		menu_set(false);
		t.loading = false;
		t.hidden = false;
		if (console() == 0) {
			view();
			enter_session(true, k_uptime_get_32());
		}
	} else {
		/* SESSION_SWITCH_REQUEST {1 sessionId, 2 fromNotification} */
		push3(T_SWITCH_REQUEST, row[t.focus]->id, 0, 0);
		list_wait(OP_SWITCH);
	}
}

/* the status bar of a session that works (0x61a9d0): the working mark, a thinking word, a
 * new one when the state is `fresh` and the last is 2 s old, and the app is told the word */
static void status_thinking(bool fresh, uint32_t tick)
{
	bool pick = !t.word || (fresh && tick - t.word_ms >= WORD_MS);

	if (pick) {
		/* 0x61ff72: a hash of the tick */
		uint32_t h = tick & 0x0fffffff;

		h = (h ^ h >> 16) * 0x7feb352d;
		h = (h ^ h >> 15) * 0x846ca68b;
		h = (h ^ h >> 16) % ARRAY_SIZE(words);
		if (t.word && h == t.word_i) {
			h = (h + 1) % ARRAY_SIZE(words);
		}
		t.word_i = h;
		t.word = true;
		t.word_ms = tick;
		if (t.current != 0) {
			push_word(t.current, words[h]);
		}
	}
	status(I_SPIN, words[t.word_i], TXT_HOLD_STOP, true);
}

/* ... of one that answers (0x61a92c): no mark, no word */
static void status_responding(void)
{
	status(I_NONE, "", NULL, true);
}

/* ... as a session is come to (0x61b8e2): the word that is up, a new one with `tick` */
static void status_working(bool pick, uint32_t tick)
{
	uint8_t st = state_of(t.current);

	if (st != ST_THINKING && st != ST_TOOL) {
		status_responding();
	} else if (pick) {
		status_thinking(false, tick);
	} else {
		status(I_SPIN, t.word ? words[t.word_i] : "", TXT_HOLD_STOP, true);
	}
}

/* the session's screen for what it is at (0x61b260): its query, else at work or idle */
static void enter_session(bool pick, uint32_t tick)
{
	uint8_t st = state_of(t.current);

	if (t.n_options != 0) {
		ev_query_show(false);
	} else if (ST_WORKING(st) || st == ST_AWAIT_USER) {
		status_working(pick, tick);
		t.ui = U_PROCESSING;
	} else {
		status_idle();
		t.ui = U_IDLE;
	}
}

/* the app made a session the current one (terminal_ui_action_session_id_changed 0x61b420):
 * its screen, whatever was up */
static void ev_session_id_changed(uint32_t id)
{
	bool noted = t.ui == U_NOTE && t.activated && t.note == id;

	if (!page_up() || IN(U_CLOSED, U_CONNECTING, U_CLOSING)) {
		return;
	}
	voice_off();
	menu_set(false);
	t.loading = false;
	t.hidden = false;
	t.word = false;
	t.deferred = false;
	if (console() != 0) {
		return;
	}
	over_close();
	view();
	push_active(OV_NONE);
	if (noted) {
		/* come to from its notice: at work, whatever it awaits */
		status_working(false, 0);
		t.ui = U_PROCESSING;
	} else {
		enter_session(false, 0);
	}
	t.note = 0;
	t.activated = false;
}

/* a new session waits for its first prompt (terminal_ui_action_new_session_start 0x6229f4) */
static void ev_new_session(void)
{
	if (!IN(U_LIST, U_IDLE, U_PROCESSING)) {
		return;
	}
	menu_set(false);
	push3(T_DISPLAY_STATE, DS_PENDING, 0, 0);
	t.loading = false;
	t.hidden = false;
	if (console() == 0) {
		view();
		status_idle();
	}
	t.ui = U_PENDING;
}

/* the dictation's box goes, the microphone with it */
static void voice_end(void)
{
	voice_off();
	over_close();
}

/* a long press where one may dictate (terminal_ui_action_voice_start 0x61b9ac) */
static void ev_voice_start(void)
{
	t.asr_len = 0;
	t.asr_done = 0;
	td->asr[0] = '\0';
	voice_box(VB_RECORD);
	set_due(D_RECORD, RECORD_MS);
	mic_acquire(SID_TERMINAL);
	status(I_VOICE, NULL, TXT_RELEASE, false);
	push_voice(V_START);
	t.ui = U_CAPTURING;
}

/* the dictation ends, by the user (STOP_MANUAL) or its time; the final result is awaited
 * (terminal_ui_action_voice_stop 0x61ba86) */
static void ev_voice_stop(bool manual)
{
	if (t.ui != U_CAPTURING) {
		return;
	}
	set_due(D_RECORD, 0);
	set_due(D_ASR, ASR_MS);
	if (manual) {
		push_voice(V_STOP_MANUAL);
	}
	mic_release(SID_TERMINAL);
	status(I_VOICE, NULL, "", false);
	voice_box(VB_WAIT);
	t.ui = U_ASR;
}

/* the final text: Send or Cancel (terminal_ui_action_asr_final 0x61bba8) */
static void ev_asr_final(void)
{
	if (!IN(U_CAPTURING, U_ASR)) {
		return;
	}
	voice_off();
	voice_box(VB_ASK);
	status(I_SLASH, TXT_CONFIRM, TXT_SWIPE, false);
	t.ui = U_FINAL;
}

/* back from a dictation that leads nowhere, with VOICE_CANCEL (0x61bd9c, 0x61bf18): to the
 * idle screen, or the new session's */
static void ev_voice_cancel(void)
{
	if (!IN(U_CAPTURING, U_ASR, U_FINAL)) {
		return;
	}
	voice_end();
	t.asr_len = 0;
	t.asr_done = 0;
	push_voice(V_CANCEL);
	status_idle();
	t.ui = t.pending ? U_PENDING : U_IDLE;
}

/* "Send" (terminal_ui_action_input_confirm 0x61bcdc): the session works from now on */
static void ev_input_confirm(void)
{
	struct session *s = find(t.current);

	if (s != NULL) {
		s->since = now_s();
		s->state = ST_THINKING;
		s->seen = false;
	} else if (t.current == NEW_ID) {
		t.pend_since = now_s();
	}
	voice_end();
	t.follow = true;
	view();
	push_voice(V_CONFIRM);
	if (t.pending) {
		t.submitted = true;
	}
	t.word = false;
	status_thinking(true, k_uptime_get_32());
	t.ui = t.pending ? U_PENDING : U_PROCESSING;
}

/* the current session is idle again (terminal_ui_action_agent_done 0x61c1b4) */
static void ev_agent_done(void)
{
	if (!IN(U_IDLE, U_CAPTURING, U_ASR, U_FINAL, U_PROCESSING, U_INTERRUPT, U_QUERY, U_NOTE)) {
		return;
	}
	voice_end();
	t.note = 0;
	t.activated = false;
	t.deferred = false;
	status_idle();
	t.ui = U_IDLE;
}

/* the current session's state, at work (terminal_ui_action_session_state_update 0x61c04c) */
static void ev_state(uint8_t st, bool fresh)
{
	uint32_t tick = k_uptime_get_32();

	if (t.ui == U_QUERY) {
		/* a query's panel stays, but for the agent thinking again */
		if (st != ST_THINKING) {
			return;
		}
		over_close();
		t.n_options = 0;
		status_thinking(fresh, tick);
		t.ui = U_PROCESSING;
		return;
	}
	if (!IN(U_IDLE, U_PROCESSING, U_INTERRUPT, U_NOTE)) {
		return;
	}
	if (st == ST_RESPONDING) {
		status_responding();
	} else if (st == ST_THINKING || st == ST_TOOL) {
		status_thinking(fresh, tick);
	}
	if (t.ui == U_IDLE) {
		t.ui = U_PROCESSING;
	}
}

/* a query's options over the console (terminal_ui_action_query_show 0x61c3d4) */
static void ev_query_show(bool refresh)
{
	over_close();
	t.note = 0;
	t.activated = false;
	if (console() != 0) {
		return;
	}
	if (refresh) {
		view();
	}
	if (t.n_options != 0) {
		t.sel = 0;
		query_box();
		push3(T_OVERLAY_FOCUS, OV_QUERY, 0, 0);
	}
	status(I_SLASH, TXT_SELECT, TXT_SWIPE_TAP, false);
	t.ui = U_QUERY;
}

/* the option in focus is the answer (terminal_ui_action_query_reply 0x61c914) */
static void ev_query_reply(void)
{
	t.follow = true;
	if (t.sel < t.n_options) {
		push3(T_QUERY_REPLY, t.query, td->option_id[t.sel], 0);
	}
	over_close();
	t.n_options = 0;
	view();
	status(I_SPIN, t.word ? words[t.word_i] : "", TXT_HOLD_STOP, true);
	t.ui = U_PROCESSING;
}

/* the stop question goes without a stop (terminal_ui_action_interrupt_confirm_cancel
 * 0x61cb28): the query that came meanwhile shows now */
static void ev_interrupt_cancel(void)
{
	bool query = t.deferred;

	over_close();
	t.deferred = false;
	t.target = 0;
	t.ui = U_PROCESSING;
	if (query) {
		ev_query_show(false);
	}
}

/* "Yes": the agent is stopped (terminal_ui_action_agent_interrupt 0x61cff4) */
static void ev_agent_interrupt(void)
{
	struct session *s = find(t.target);

	over_close();
	t.deferred = false;
	push3(T_AGENT_INTERRUPT, t.target, 0, 0);
	if (s != NULL) {
		s->since = 0;
		s->state = ST_IDLE;
		s->seen = false;
	}
	t.target = 0;
	t.asr_len = 0;
	status_idle();
	t.ui = U_IDLE;
}

/* the notice of session `id` over what is up (terminal_ui_action_query_notification_show
 * 0x61c518) */
static void ev_note_show(uint32_t id)
{
	t.note = id;
	t.ret = t.ui;
	t.activated = false;
	note_box();
	t.ui = U_NOTE;
}

/* the notice goes, the screen under it is the page again
 * (terminal_ui_restore_notification_return_state 0x61c5f4) */
static void note_restore(void)
{
	uint8_t ret = t.ret;

	if (t.over != 0 && page_up()) {
		hub_trim(SID_TERMINAL, t.over);
	}
	t.over = 0;
	t.note = 0;
	t.activated = false;
	if (ret != U_IDLE && ret != U_PROCESSING && ret != U_LIST && ret != U_PENDING) {
		status_idle();
		ret = U_IDLE;
	}
	t.ui = ret;
}

/* ... by the user (AWAIT_USER_DISMISS), or as its session awaits nothing any more (0x61c820) */
static void ev_note_dismiss(bool silent)
{
	struct session *s = find(t.note);

	if (t.ui != U_NOTE) {
		return;
	}
	if (!silent) {
		if (s != NULL) {
			s->seen = true;
		}
		push3(T_AWAIT_DISMISS, t.note, 0, 0);
	}
	note_restore();
}

/* a click on the notice: to its session (terminal_ui_action_query_notification_activate
 * 0x61c6c4) */
static void ev_note_activate(void)
{
	struct session *s = find(t.note);

	if (s == NULL) {
		note_restore();
		return;
	}
	s->seen = true;
	t.activated = true;
	push3(T_SWITCH_REQUEST, t.note, 1, 0);
	wait_op(OP_SWITCH);
}

/* the app's answer to a switch (0x622938, 0x61c850): a refusal brings back what was up */
static void ev_switch_result(bool ok)
{
	if (ok) {
		return;
	}
	if (t.ui == U_LIST) {
		list_back();
	} else if (t.ui == U_NOTE && t.activated) {
		wait_op(OP_NONE);
		note_restore();
	}
}

/* ---- the user (BLE work thread) ---- */

/* the console moves by a screen less a line for a slide (0x61ab80: by the slide's length on a
 * G2, to whole lines; the G1's bars sense none), and follows its end again once it is there */
static void console_slide(int step)
{
	uint16_t max = store.lines > CON_ROWS ? store.lines - CON_ROWS : 0;
	int line = CLAMP((int)t.line + step * (CON_ROWS - 1), 0, max);

	t.follow = line == max;
	if (line != t.line) {
		t.line = line;
		view();
	}
}

/* a slide in the list: the focus a row on, not beyond the ends (0x6221c6, 0x621a7c) */
static void list_slide(int step)
{
	const struct session *row[SESSIONS_MAX];
	int to = t.focus + step;

	if (!t.run || to < -1 || to >= shown(row)) {
		return;
	}
	t.focus = to;
	list_draw();
	push3(T_LIST_FOCUS, t.focus + 1, 0, 0);
}

/* terminal_input_event_handler (0x61d2ae); a slide forward is the G2's 0x44, which its page
 * takes as "down" (0x61964e swaps the two), `step` +1 */
static void input(const struct hub_event *e)
{
	bool click = e->type == HUB_EVT_CLICK;
	bool dbl = e->type == HUB_EVT_DOUBLE_CLICK;
	bool hold = e->type == HUB_EVT_LONG_PRESS;
	int step = e->type == HUB_EVT_SCROLL_BOTTOM ? 1 : e->type == HUB_EVT_SCROLL_TOP ? -1 : 0;

	if (t.blocked) {
		/* "ignore input during session switch content sync" */
		return;
	}
	switch (t.ui) {
	case U_CONNECTING:
		if (dbl) {
			hub_question_open(SID_TERMINAL);
		}
		break;
	case U_IDLE:
		if (hold && t.run) {
			ev_voice_start();
		} else if (step != 0) {
			console_slide(step);
		} else if (dbl) {
			t.focus = focus_first();
			t.top = 0;
			ev_list_show();
		}
		break;
	case U_CAPTURING:
		if (e->type == HUB_EVT_LONG_PRESS_RELEASE) {
			ev_voice_stop(true);
		}
		break;
	case U_ASR:
		if (dbl) {
			ev_voice_cancel();
		}
		break;
	case U_FINAL:
		if (dbl || (click && t.sel == 1)) {
			ev_voice_cancel();
		} else if (click) {
			ev_input_confirm();
		} else if (step != 0) {
			over_select(step > 0, "Send");
		}
		break;
	case U_PROCESSING:
		if (step != 0) {
			console_slide(step);
		} else if (hold) {
			/* "agent processing long pressed -> interrupt confirm" */
			t.sel = 0;
			t.deferred = false;
			t.target = t.current;
			over_box(OV_INTERRUPT, TXT_STOP, 1, NULL, "Yes", false);
			t.ui = U_INTERRUPT;
		} else if (dbl) {
			t.focus = focus_first();
			t.top = 0;
			ev_list_show();
		}
		break;
	case U_INTERRUPT:
		if (dbl || (click && t.sel == 1)) {
			ev_interrupt_cancel();
		} else if (click) {
			ev_agent_interrupt();
		} else if (step != 0) {
			over_select(step > 0, "Yes");
		}
		break;
	case U_QUERY:
		if (click && t.n_options != 0) {
			ev_query_reply();
		} else if (step != 0 && t.sel + step >= 0 && t.sel + step < t.n_options) {
			query_select(t.sel + step);
		}
		break;
	case U_NOTE:
		/* nothing to slide through here: the left bar's tap is a click too */
		if (click || step > 0) {
			ev_note_activate();
		} else if (dbl) {
			ev_note_dismiss(false);
		}
		break;
	case U_LIST:
		if (t.loading) {
			break;
		}
		if (step != 0) {
			list_slide(step);
		} else if (click) {
			list_pick();
		} else if (dbl) {
			hub_question_open(SID_TERMINAL);
		}
		break;
	case U_PENDING:
		if (hold && t.run && !t.submitted) {
			ev_voice_start();
		} else if (dbl) {
			t.focus = focus_first();
			t.top = 0;
			ev_list_show();
		}
		break;
	default:
		break;
	}
}

static void on_page_event(const struct hub_event *e)
{
	if (t.ui == U_CLOSED) {
		return;
	}
	switch (hub_question_event(SID_TERMINAL, e)) {
	case HUB_Q_YES:
		/* the question's fade; the menu's "Close" comes after its own */
		if (e->type == HUB_EVT_EXIT_NOTIFY) {
			ev_menu_exit(false);
		} else {
			set_due(D_YES, YES_MS);
		}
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
		display_exit();
		return;
	case HUB_EVT_FOREGROUND_EXIT:
		/* something covers the page: a dictation ends as by a release (0x61964e) */
		ev_voice_stop(true);
		return;
	default:
		input(e);
		break;
	}
}

/* page events (system work queue) -> term_tick() */
static void on_event(const struct hub_event *e)
{
	k_msgq_put(&term_evq, e, K_NO_WAIT);
	link_kick();
}

/* a content sync is complete, by its END or its time (0x61960a): input counts again and the
 * session's state shows */
static void sync_complete(uint32_t id)
{
	uint8_t st = state_of(id);

	t.syncing = false;
	t.synced = 0;
	t.loaded = true;
	t.blocked = false;
	set_due(D_SYNC, 0);
	if (st == ST_IDLE) {
		ev_agent_done();
	} else if (t.ui != U_LIST) {
		ev_state(st, false);
	}
}

/*
 * The Terminal entry of the glasses' menu or its shortcut (terminal_ui_action_menu_start
 * 0x61b56c): "Connecting to host" and START_REQUEST, which the app answers with OPEN; without
 * the phone the notice that the connection is lost.
 */
static void menu_start(void)
{
	if (t.ui != U_CLOSED || page_up() || !may_start()) {
		return;
	}
	if (!link_active()) {
		notice(G2_TXT_LOST, NOTICE_LONG);
		return;
	}
	if (text_page(TXT_CONNECTING) != 0) {
		return;
	}
	sys_menu_set_app_items(SID_TERMINAL, NULL, 0, 0, NULL);
	t.ui = U_CONNECTING;
	set_due(D_CONNECT, CONNECT_MS);
	set_due(D_WATCHDOG, WATCHDOG_MS);
	push3(T_START_REQUEST, 0, 0, 0);
}

/* the menu's "View options" (terminal_menu_agent_select 0x6190e4): the agent, the app told */
static void menu_filter(void)
{
	uint32_t agent = menu_want == 0            ? 0
			 : menu_want <= t.n_agents ? td->agents[menu_want - 1].id
						   : 0;

	if (t.ui != U_LIST || menu_want > t.n_agents) {
		return;
	}
	t.filter = agent;
	push3(T_AGENT_FILTER, agent, 0, 0);
	list_refresh(false);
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
	if (hit[D_NOTICE]) {
		display_exit();
		return;
	}
	if (hit[D_WATCHDOG]) {
		/* "terminal heartbeat timeout" */
		ev_menu_exit(true);
		return;
	}
	if (hit[D_YES]) {
		ev_menu_exit(false);
		return;
	}
	if (hit[D_CONNECT] && t.ui == U_CONNECTING) {
		/* "terminal connecting minimum display complete" */
		if (t.close_wait) {
			ev_app_exit(t.close_code);
			return;
		}
		if (t.run) {
			app_start();
		}
	}
	if (hit[D_SYNC] && t.syncing) {
		/* "terminal content sync timeout, force complete" */
		sync_complete(t.synced);
	}
	if (hit[D_WAIT]) {
		/* "terminal operation timeout": as a refusal */
		uint8_t op = t.op;

		t.op = OP_NONE;
		if (op != OP_NEW || t.ui == U_LIST) {
			ev_switch_result(false);
		}
	}
	if (hit[D_RECORD] && t.ui == U_CAPTURING) {
		/* "voice recording 60s timeout" */
		push_voice(V_STOP_TIMEOUT);
		ev_voice_stop(false);
	}
	if (hit[D_ASR]) {
		/* "asr result wait 20s timeout, back to idle" */
		ev_voice_cancel();
	}
	if (hit[D_TICK] && t.page == P_CONSOLE) {
		if (t.sicon == I_SPIN) {
			t.spin = (t.spin + 1) % 6;
			status_icon(I_SPIN);
		}
		/* the time counts while the agent works (0x61e0da) */
		if (t.timed && t.ui == U_PROCESSING) {
			status_time(true);
		}
		if (t.sicon == I_SPIN || t.timed) {
			set_due(D_TICK, TICK_MS);
		}
	}
}

static void term_tick(struct ble_context *ctx)
{
	atomic_val_t ask = atomic_clear(&asked);
	struct hub_event e;

	if (is_master() != 1) {
		return;
	}
	if (ask & ASK_START) {
		menu_start();
	}
	while (k_msgq_get(&term_evq, &e, K_NO_WAIT) == 0) {
		if (e.owner == SID_TERMINAL) {
			on_page_event(&e);
		}
	}
	if (ask & ASK_FILTER) {
		menu_filter();
	}
	deadlines();
	if (td != NULL && !page_up() && !link_active()) {
		/* the app has gone before it opened or closed Terminal */
		data_free();
	}
}

/* ---- the app's commands (terminal_pb_msg_handler.c) ---- */

/* TerminalSessionList {1 currentSessionId, 2 sessions [{1 id, 2 title, 3 agentId, 4 state}]}:
 * at most 10, none without a title (0x61a216, "session list rejected: empty title") */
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

/* the list is the app's; a session that stays at work keeps the time of its prompt, one that
 * still awaits the user that its notice was seen (0x61a296) */
static void take_list(const uint8_t *m, uint32_t len)
{
	struct {
		uint32_t id;
		uint32_t since;
		bool seen;
	} old[SESSIONS_MAX];
	uint8_t n_old = t.n_sessions;
	struct pb_reader r;
	struct pb_field f;
	const char *s;
	uint32_t n;

	for (int i = 0; i < n_old; i++) {
		old[i].id = td->sessions[i].id;
		old[i].since = td->sessions[i].since;
		old[i].seen = td->sessions[i].seen;
	}
	t.current = (uint32_t)pb_get_varint(m, len, 1, 0);
	t.n_sessions = 0;
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && t.n_sessions < SESSIONS_MAX) {
		struct session *x = &td->sessions[t.n_sessions];

		if (f.num != 2 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		memset(x, 0, sizeof(*x));
		x->id = (uint32_t)pb_get_varint(f.data, f.len, 1, 0);
		x->agent = (uint32_t)pb_get_varint(f.data, f.len, 3, 0);
		x->state = (uint8_t)pb_get_varint(f.data, f.len, 4, 0);
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		text_copy(x->title, sizeof(x->title), s, n, false);
		for (int i = 0; i < n_old; i++) {
			if (old[i].id == x->id && x->state >= ST_THINKING) {
				x->since = old[i].since;
				x->seen = x->state == ST_AWAIT_USER && old[i].seen;
			}
		}
		t.n_sessions++;
	}
}

/* a new session is pending: no session is the current one (0x61a08a) */
static void pending_set(bool on)
{
	t.submitted = false;
	t.pending = on;
	if (on) {
		t.current = NEW_ID;
		t.bound = NEW_ID;
		t.pend_since = 0;
		t.loaded = false;
		store_clear();
	} else if (t.current == NEW_ID) {
		t.current = 0;
	}
}

static void input_clear(void)
{
	t.asr_len = 0;
	t.asr_done = 0;
	t.n_options = 0;
}

/* session `id` is the current one (0x61e7b2), with its content `clear`ed for what the app
 * sends next: its screen, or without one the list */
static void bind(uint32_t id, bool clear)
{
	pending_set(false);
	t.current = id;
	t.blocked = false;
	t.syncing = false;
	set_due(D_SYNC, 0);
	if (clear) {
		store_clear();
		t.bound = id;
		t.loaded = false;
	}
	input_clear();
	if (id != 0) {
		ev_session_id_changed(id);
	} else if (t.ui == U_LIST) {
		list_refresh(true);
	} else if (IN(U_IDLE, U_PROCESSING, U_INTERRUPT, U_PENDING)) {
		t.focus = focus_first();
		t.top = 0;
		ev_list_show();
	}
}

/* OPEN {1 agents [{1 agentId, 2 displayName}], 2 sessionList}: the session list (0x61e8ec) */
static int term_open(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t n;
	const uint8_t *list = pb_get_bytes(m, len, 2, &n);
	const char *s;

	if (!valid_list(list, n) || !data_need()) {
		return ERR_FAIL;
	}
	data_clear();
	take_list(list, n);
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && t.n_agents < AGENTS_MAX) {
		if (f.num != 1 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		td->agents[t.n_agents].id = (uint32_t)pb_get_varint(f.data, f.len, 1, 0);
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		text_copy(td->agents[t.n_agents].name, AGENT_KEEP, s, n, false);
		t.n_agents++;
	}
	t.run = true;
	t.bound = t.current;
	t.blocked = false;
	if (t.ui == U_CONNECTING) {
		/* "terminal open received, keep connecting page until minimum display time" */
		if (t.due[D_CONNECT] == 0) {
			app_start();
		}
	} else if (IN(U_CLOSED, U_LIST)) {
		app_start();
	} else if (t.page == P_CONSOLE) {
		view();
	}
	return 0;
}

/* CLOSE {1 errCode} (0x61ea9a): Terminal ends without EXIT_NOTIFY, through its notice */
static void term_close(uint32_t code)
{
	t.run = false;
	if (!page_up()) {
		data_free();
	} else if (t.ui == U_CONNECTING && t.due[D_CONNECT] != 0) {
		/* "terminal close received, keep connecting page until minimum display time" */
		t.close_wait = true;
		t.close_code = (uint8_t)code;
	} else if (!IN(U_CLOSED, U_CLOSING)) {
		ev_app_exit(code);
	}
}

/*
 * ASR_RESULT {1 text, 2 sentenceFinal, 3 allFinal} (0x61eb3e, the text 0x61a17e): a text
 * stands after the sentences that are final and replaces what was there; allFinal ends the
 * dictation, with nothing recognised as a failure.
 */
static void asr(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const char *s = (const char *)pb_get_bytes(m, len, 1, &n);
	bool all = pb_get_varint(m, len, 3, 0) != 0;
	uint16_t base = MIN(t.asr_done, t.asr_len);

	if (td == NULL) {
		return;
	}
	if (!all || n != 0) {
		t.asr_len = base + text_copy(&td->asr[base], sizeof(td->asr) - base, s, n, true);
	}
	if (pb_get_varint(m, len, 2, 0) != 0) {
		t.asr_done = t.asr_len;
	}
	if (all && t.asr_len == 0) {
		ev_voice_cancel();
	} else if (all) {
		ev_asr_final();
	} else if (IN(U_CAPTURING, U_ASR)) {
		if (t.ui == U_ASR) {
			set_due(D_ASR, ASR_MS);
		}
		if (t.asr_len != 0) {
			voice_box(t.ui == U_ASR ? VB_WAIT : VB_RECORD);
		}
	}
}

/* a session comes to await the user (0x61e83c): its notice over the screens that take one */
static void await(struct session *s, bool fresh)
{
	if (!fresh) {
		list_refresh(true);
	} else if (t.ui == U_LIST) {
		s->seen = true;
		list_refresh(true);
	} else if ((s->id != t.current || t.ui != U_QUERY) && !s->seen) {
		if (IN(U_IDLE, U_PROCESSING, U_PENDING)) {
			ev_note_show(s->id);
		} else if (t.ui == U_CLOSED && !page_up()) {
			/* the page starts for it: the list, the session marked */
			app_start();
		} else {
			s->seen = true;
		}
	}
}

/* SESSION_STATE_UPDATE {1 sessionId, 2 state} (0x61ec7e) */
static int session_state(const uint8_t *m, uint32_t len)
{
	uint32_t id = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint8_t st = (uint8_t)pb_get_varint(m, len, 2, 0);
	struct session *s = find(id);
	uint8_t was;

	if (s == NULL) {
		return ERR_FAIL;
	}
	was = s->state;
	s->state = st;
	if (st == ST_AWAIT_USER) {
		await(s, was != ST_AWAIT_USER);
		return 0;
	}
	s->seen = false;
	if (t.ui == U_NOTE && t.note == id) {
		ev_note_dismiss(true);
	}
	if (id != t.current) {
		list_refresh(true);
		return 0;
	}
	if (st == ST_IDLE) {
		s->since = 0;
		input_clear();
	}
	if (t.ui == U_LIST) {
		list_refresh(true);
	} else if (st == ST_IDLE) {
		ev_agent_done();
	} else {
		ev_state(st, (st == ST_THINKING || st == ST_TOOL) && st != was);
	}
	return 0;
}

/* CONTENT_UPSERT {1 sessionId, 2 contentId, 3 kind, 4 text} (0x61ee60) */
static int content(const uint8_t *m, uint32_t len)
{
	uint32_t id = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t n;
	const char *s = (const char *)pb_get_bytes(m, len, 4, &n);

	/* "content upsert session mismatch" */
	if (td == NULL || id == 0 || id != t.current || id != t.bound ||
	    (t.syncing && id != t.synced)) {
		return ERR_FAIL;
	}
	store_put((uint32_t)pb_get_varint(m, len, 2, 0), (uint8_t)pb_get_varint(m, len, 3, 0), s,
		  n);
	if (t.syncing) {
		set_due(D_SYNC, SYNC_MS);
	} else {
		t.loaded = true;
	}
	/* the list does not show it; every other screen is the console's */
	if (t.ui != U_LIST) {
		view();
	}
	return 0;
}

/* QUERY {1 queryId, 2 question, 3 options {1 optionId, 2 optionText}, 4 sessionId}
 * (0x61f084) */
static int query(const uint8_t *m, uint32_t len)
{
	struct pb_reader r;
	struct pb_field f;
	const char *s;
	uint32_t n;
	uint32_t id = (uint32_t)pb_get_varint(m, len, 4, 0);

	if (td == NULL || id != t.current) {
		/* "query session mismatch" */
		return ERR_FAIL;
	}
	t.query = (uint32_t)pb_get_varint(m, len, 1, 0);
	s = (const char *)pb_get_bytes(m, len, 2, &n);
	text_copy(td->question, sizeof(td->question), s, n, true);
	t.n_options = 0;
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && t.n_options < OPTIONS_MAX) {
		if (f.num != 3 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		td->option_id[t.n_options] = (uint32_t)pb_get_varint(f.data, f.len, 1, 0);
		s = (const char *)pb_get_bytes(f.data, f.len, 2, &n);
		text_copy(td->option[t.n_options], OPT_KEEP, s, n, false);
		t.n_options++;
	}
	if (t.ui == U_LIST) {
		/* from the list: to the session, which shows it */
		if (t.bound != id) {
			store_clear();
			t.bound = id;
			t.loaded = false;
		}
		ev_session_id_changed(id);
	} else if (t.ui == U_PROCESSING) {
		ev_query_show(false);
	} else if (t.ui == U_INTERRUPT) {
		/* "defer query while interrupt confirm shown" */
		t.deferred = true;
	} else if (t.ui == U_CLOSED && !page_up() && t.run) {
		app_start();
	}
	return 0;
}

/* CONTENT_SYNC {1 sessionId, 2 phase} (0x61fa00): the session's content is sent anew between
 * BEGIN and END; no input meanwhile */
static int content_sync(const uint8_t *m, uint32_t len)
{
	uint32_t id = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t phase = (uint32_t)pb_get_varint(m, len, 2, 0);

	if (phase == PHASE_BEGIN) {
		if (id == 0 || t.syncing || id != t.current) {
			return ERR_FAIL;
		}
		store_clear();
		t.loaded = false;
		t.bound = id;
		t.syncing = true;
		t.synced = id;
		t.blocked = true;
		set_due(D_SYNC, SYNC_MS);
		if (t.ui != U_LIST) {
			view();
		}
		return 0;
	}
	if (phase == PHASE_END) {
		if (!t.syncing) {
			/* an END after a completed bracket is taken and ignored */
			return id == t.current ? 0 : ERR_FAIL;
		}
		if (id != t.synced) {
			return ERR_FAIL;
		}
		sync_complete(id);
		return 0;
	}
	return ERR_FAIL;
}

/* SESSION_LIST_UPDATE (0x61f41c): the sessions; another current one is come to, and is what
 * a pending new session has become */
static int session_list(const uint8_t *m, uint32_t len)
{
	uint32_t was = t.current;
	bool pend = t.pending, stay = pend && t.submitted && t.ui == U_LIST;
	struct session *s;

	if (!valid_list(m, len) || !data_need()) {
		return ERR_FAIL;
	}
	take_list(m, len);
	for (int i = 0; t.ui == U_LIST && i < t.n_sessions; i++) {
		if (td->sessions[i].state == ST_AWAIT_USER) {
			td->sessions[i].seen = true;
		}
	}
	if (t.ui == U_NOTE && state_of(t.note) != ST_AWAIT_USER) {
		ev_note_dismiss(true);
	}
	if (t.current == was) {
		list_refresh(true);
		return 0;
	}
	if (t.op == OP_CHANGE) {
		wait_op(OP_NONE);
	}
	if (!pend) {
		bind(t.current, true);
		return 0;
	}
	s = find(t.current);
	if (s != NULL) {
		s->since = t.pend_since;
		t.bound = t.current;
	}
	if (stay) {
		/* "new session bound after prompt submission, keep session list visible" */
		pending_set(false);
		t.blocked = false;
		t.syncing = false;
		input_clear();
		list_refresh(true);
	} else {
		bind(t.current, false);
	}
	return 0;
}

/* NEW_SESSION_START {1 agentId}: only on the list or a session's screen, nothing pending,
 * loading or syncing (0x61f744) */
static int new_session_start(uint32_t agent)
{
	if (!t.run || t.pending || t.loading || t.syncing || t.blocked ||
	    !IN(U_LIST, U_IDLE, U_PROCESSING)) {
		return ERR_FAIL;
	}
	t.filter = agent;
	t.blocked = false;
	input_clear();
	pending_set(true);
	ev_new_session();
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
		/* 0x61f358: whatever the error, a dictation under way has failed */
		t.asr_len = 0;
		t.asr_done = 0;
		ev_voice_cancel();
		return 0;
	case T_SESSION_LIST:
		return session_list(m, len);
	case T_SWITCH_RESULT:
		/* 0x61f5ac: a success is followed by SESSION_CHANGE, awaited in its turn */
		wait_op(v == RESULT_SUCCESS ? OP_CHANGE : OP_NONE);
		ev_switch_result(v == RESULT_SUCCESS);
		return 0;
	case T_NEW_SESSION_RESULT:
		/* 0x61f668 */
		wait_op(OP_NONE);
		if (v == RESULT_SUCCESS) {
			t.blocked = false;
			t.syncing = false;
			input_clear();
			pending_set(true);
			if (t.ui == U_LIST) {
				ev_new_session();
			}
		} else {
			pending_set(false);
			list_back();
		}
		return 0;
	case T_SESSION_CHANGE:
		/* 0x61f94c */
		if (t.op == OP_CHANGE) {
			wait_op(OP_NONE);
		}
		bind(v, true);
		return 0;
	case T_CONTENT_SYNC:
		return content_sync(m, len);
	case T_NEW_SESSION_START:
		return new_session_start(v);
	case T_AGENT_FILTER:
		/* 0x61fd00: the list shows the sessions of that agent, all for none */
		t.filter = v;
		list_refresh(false);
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
		if (err == 0 && page_up() && !IN(U_CLOSED, U_CLOSING)) {
			/* every accepted message keeps the page (0x6192ee) */
			set_due(D_WATCHDOG, WATCHDOG_MS);
		}
	}
	reply_result(msg, T_COMM_RESP, magic, 40, 1, err);
}

/* ui/sys_pages.c, ui/screen_task.c: the start is term_tick()'s (menu_start()) */
void terminal_menu_start(void)
{
	atomic_or(&asked, ASK_START);
	link_kick();
}

static void term_init(void)
{
	k_timer_init(&t.timer, timer_fn, NULL);
}

G2_SERVICE_DEFINE(terminal, .sid = SID_TERMINAL, .handle = handle_terminal, .tick = term_tick,
		  .init = term_init);
