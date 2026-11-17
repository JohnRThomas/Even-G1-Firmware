/*
 * Phone protocol: Even AI (0x07), the assistant, as a G2 serves it (firmware 2.3.0.24:
 * APP_PbRxEvenAIFrameDataProcess 0x4fa3d0, the page logic 0x4f92b6, even_ai_timer.c
 * 0x4fa012..0x4fa3ce, EvenAI_ui_event_handler 0x4f9e2c, ui_even_ai.c 0x4fc6cc..0x4fe748;
 * ai_helpers/fw2/g2fw/notes/app_services_ai_tp.md and pages_part_ai.md), on a hub page
 * (ui/hub/hub.h).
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
 * A session: the Even AI entry of the glasses' menu opens the page with "Even AI listening"
 * and pushes CTRL WAKE_UP; the app answers CTRL ENTER (or opens a session with ENTER by
 * itself), from which on the microphone streams to the app. The page is the G2's dialog box:
 * a frame at the bottom of the canvas that grows upward with what it holds, up to five
 * dialogs of a question (ASK, grey) and its answer (REPLY, a SKILL's text, white), both typed
 * out character by character, and the glasses' notices (PROMPT) and skill results as entries
 * of their own. EVENT STREAM_COMPLETE is pushed when the answer has been typed out and its
 * last message said fTextEnd; EVENT SCROLL when the user slides.
 * The page exits on the app's EXIT, a double click, another app's page, and the G2's timers:
 * 10 s without a message of the app; 5 s after a wake-up without ENTER, then the "trouble
 * understanding" notice for 3 s (a wake-up without the phone: "Bluetooth disconnected" for
 * 3 s); 3 s after a PROMPT (10 s in duplex mode); 60 s after the last character of an answer,
 * unless the user has slid since. Every exit pushes CTRL EXIT, except after a skill that
 * hands over to Translate or the teleprompter.
 *
 * The page lies over what was up, as a G2's foreground-layer app does (ReStartCommandDataHandler
 * 0x443b42): over the dashboard (sys_page_open_over_dashboard()), and over an app's hub page as
 * that page's guest (hub_guest_open()): the app goes on under the box, dimmed above it, and its
 * page is in front again when the session ends. The menu, the notifications and the glasses'
 * own pages give their place to it (the menu's gesture over it ends the session: the hub's
 * overlay takes the guest's place).
 *
 * Runs on the master: the page is the hub's, replicated to the left lens by the hub. Requests
 * come on the BLE work thread; the page's events (system work queue) and the deadlines, the
 * typing and the animation (a timer) are handed to even_ai_tick() there, which is the only
 * place that sends a push.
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
#include "ui/sys_pages.h"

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
#define EV_SCROLL             1 /* eEvenAIEvent */
#define EV_STREAM_COMPLETE    2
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
#define NO_LINK_MS   3000  /* a wake-up without the phone: its notice */
#define TROUBLE_MS   3000  /* the "trouble understanding" notice, a PROMPT's (duplex: 10000) */
#define DUPLEX_MS    10000
#define ANSWER_MS    60000 /* after a question, an answer, and every character typed */
#define HEARTBEAT_MS 10000 /* without a message of the app */
#define WAKE_GAP_MS  300   /* "evenai wake up debounced" (0x4a5e1a) */
#define TYPE_MS      25    /* a character of a typed text, unless CONFIG streamSpeed says more */
#define TYPE_CHARS   3     /* typed in one step: each is a message to the left lens */
#define ANIM_MS      400   /* a frame of the phase animation: three messages to it */

#define STR_LISTENING 86 /* gui_strings: "Even AI listening..." */

/* ---- the page (pages_part_ai.md 1, 2: even_ai page init 0x4fe3c8) ---- */

enum {
	ID_FRAME = 1,
	ID_DIALOG = 2,
	ID_LISTEN = 3,
	ID_GREETING = 4,
	ID_SUGGESTIONS = 5,
	ID_ANIM = 6,
	ID_HOME_ROOT = 7,
	ID_ROOT = 8,
};

enum ai_layout {
	L_LISTEN, /* the frame of one line with "Even AI listening" */
	L_DIALOG, /* the dialogs */
	L_HOME,   /* app 2.4.0's home page */
	L_NONE = 0xff,
};

/* the frame and the texts of the left lens stand 16 px to the right (page init 0x4fe3c8) */
#define EYE_DX          16
#define LINE_H          29   /* of the G2's font here (HUB_FONT_FG29) */
#define VIEW_H          200  /* the dialogs' window: more is scrolled */
#define DIALOG_CAP      2048 /* bytes of the dialogs shown */
#define DIALOG_MAX      5    /* dialogs kept (the node pool, 0x4fdb46) */
#define WINDOW_BYTES    1024 /* of their texts: more drops the oldest dialogs (0x4fd2d4) */
#define TRIM_CHARS      256  /* dropped from the start of a single dialog that fills the page */
#define QUESTION_MAX    1023 /* bytes of a question put together from several ASKs */
#define STREAM_CAP      1536 /* bytes of a text waiting to be typed */
#define FILL_CAP        16
#define GREETING_CAP    96
#define MAX_SUGGESTIONS 8
#define SKILL_TEXT_MAX  320
/* codes of the dialog text: the grey level of what follows (HUB_CF_LEVELS: the question
 * 0x444444, the answer white) and the space below a line (HUB_CF_GAPS, 2 px a unit: 8 px
 * between a question and its answer, 16 px between two dialogs, relayout 0x4fda92) */
#define LEVEL_QUESTION  0x14
#define LEVEL_ANSWER    0x1f
#define GAP_ANSWER      4
#define GAP_DIALOG      8
/* where a G2's entry has its icon (32 px and 4 px of space): six spaces of its font */
#define ICON_SPACE      "      "
#define ICON_CHARS      (sizeof(ICON_SPACE) - 1)

static void on_event(const struct hub_event *e);

/*
 * The slot of the phase animation in the frame's bottom border: 36 x 20 px, black, with a
 * glyph of 5 x 5 blocks of 4 px in its middle (even_ai_animation.c 0x572226).
 */
#define ANIM_W 36
#define ANIM_H 20
#define ANIM_C                                                                                     \
	{.kind = HUB_KIND_IMAGE,                                                                   \
	 .id = ID_ANIM,                                                                            \
	 .eye_dx = EYE_DX,                                                                         \
	 .x = 262,                                                                                 \
	 .y = 261,                                                                                 \
	 .w = ANIM_W,                                                                              \
	 .h = ANIM_H}

/*
 * The page's root (page init 0x4fe3c8): black, the canvas's width, from 16 px above the frame
 * to the canvas's bottom; it darkens what lies behind the page above it, the dashboard or an
 * app's page (evenai_enter.png; an EvenHub page's in the emulator).
 */
#define ROOT_C(y_, h_, flags_, pad_)                                                               \
	{.kind = HUB_KIND_TEXT,                                                                    \
	 .id = ID_ROOT,                                                                            \
	 .flags = HUB_CF_OPAQUE | HUB_CF_DIM_UNDER | (flags_),                                     \
	 .padding = (pad_),                                                                        \
	 .font = HUB_FONT_FG29,                                                                    \
	 .y = (y_),                                                                                \
	 .w = HUB_CANVAS_W,                                                                        \
	 .h = (h_),                                                                                \
	 .cap = FILL_CAP}

/* listening: the frame of one line at the bottom, the text centred in it */
static const struct hub_container_def listen_c[] = {
	ROOT_C(200, HUB_CANVAS_H - 200, 0, 0),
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
	 .cap = 96},
	ANIM_C,
};

/*
 * The dialogs: a column of 523 px in a window of 540 x 200 px that is only as high as its
 * text and keeps the newest line at its bottom; the scroll bar is at the window's right
 * edge. The frame is 42 px higher than the text (1 + 16 above, 24 + 1 below) and at most 240,
 * the root 16 px higher than the frame: their containers hold as many empty lines, and as
 * much space between them, as the dialogs have, and so grow with them.
 */
static const struct hub_container_def dialog_c[] = {
	ROOT_C(HUB_CANVAS_H - 256, 256, HUB_CF_GAPS | HUB_CF_BOTTOM, 29),
	{.kind = HUB_KIND_TEXT,
	 .id = ID_FRAME,
	 .flags = HUB_CF_GAPS | HUB_CF_BOTTOM,
	 .border_width = 1,
	 .border_color = 15,
	 .border_radius = 6,
	 .padding = 20,
	 .font = HUB_FONT_FG29,
	 .eye_dx = EYE_DX,
	 .y = 32,
	 .w = 560,
	 .h = 240,
	 .cap = FILL_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = ID_DIALOG,
	 .flags = HUB_CF_LEVELS | HUB_CF_GAPS | HUB_CF_BOTTOM | HUB_CF_SCROLLBAR,
	 .font = HUB_FONT_FG29,
	 .eye_dx = EYE_DX,
	 .item_w = 523,
	 .x = 21,
	 .y = 47,
	 .w = 540,
	 .h = VIEW_H,
	 .cap = DIALOG_CAP},
	ANIM_C,
};

/* app 2.4.0's home page: the greeting on the first line, the suggestions below it; it covers
 * the whole display, also when the page lies over the dashboard */
static const struct hub_container_def home_c[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = ID_HOME_ROOT,
	 .flags = HUB_CF_OPAQUE,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H},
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
 * The notice of each eEvenAIPrompt (even_ai_ui_reflash 0x4fde3c): the G1's own text where it
 * has one (a gui_strings id: NETWORK_ERROR, BLUETOOTH_DISCONNECTED, HAVING_TROUBLE_
 * UNDERSTANDING), the G2's English text otherwise.
 */
static const struct {
	uint8_t id;
	const char *text;
} prompts[] = {
	{0, "Unknown Error"},
	{82, NULL},
	{95, NULL},
	{0, "Server error"},
	{96, NULL},
	{0, "Currently unsupported"},
	{0, "Audio Error"},
	{0, "ASR Server Error"},
	{0, "AI Server Error"},
	{0, "Command execution failed"},
};
#define PROMPT_NO_LINK 2
#define PROMPT_TROUBLE 4

/*
 * The phase animations, our own: a frame is five rows of five blocks, the left block the high
 * bit. Listening: three level bars; a question comes: two lines being written; analysing: an
 * arc going round; an answer comes: three dots one after the other.
 */
enum ai_phase {
	PH_LISTEN,
	PH_ASK,
	PH_ANALYSE,
	PH_REPLY,
	PH_HIDDEN, /* no slot: the frame's border goes through */
};

static const uint8_t anim_frames[][5] = {
	/* listen */
	{0x00, 0x04, 0x04, 0x15, 0x15},
	{0x01, 0x11, 0x11, 0x15, 0x15},
	{0x04, 0x04, 0x15, 0x15, 0x15},
	{0x10, 0x10, 0x14, 0x14, 0x15},
	/* ask */
	{0x00, 0x10, 0x00, 0x00, 0x00},
	{0x00, 0x1c, 0x00, 0x00, 0x00},
	{0x00, 0x1f, 0x00, 0x00, 0x00},
	{0x00, 0x1f, 0x00, 0x18, 0x00},
	{0x00, 0x1f, 0x00, 0x1e, 0x00},
	/* analyse */
	{0x1c, 0x00, 0x00, 0x00, 0x00},
	{0x07, 0x00, 0x00, 0x00, 0x00},
	{0x01, 0x01, 0x01, 0x00, 0x00},
	{0x00, 0x00, 0x01, 0x01, 0x01},
	{0x00, 0x00, 0x00, 0x00, 0x07},
	{0x00, 0x00, 0x00, 0x00, 0x1c},
	{0x00, 0x00, 0x10, 0x10, 0x10},
	{0x10, 0x10, 0x10, 0x00, 0x00},
	/* reply */
	{0x00, 0x00, 0x10, 0x00, 0x00},
	{0x00, 0x00, 0x14, 0x00, 0x00},
	{0x00, 0x00, 0x15, 0x00, 0x00},
	{0x00, 0x00, 0x00, 0x00, 0x00},
};
/* the first frame of each phase, and the end */
static const uint8_t anim_first[] = {0, 4, 9, 17, 21};

/* ---- state ---- */

/* what the page leaves for the BLE work thread */
#define P_PICK BIT(1) /* EVENT SUGGESTION_CONFIRM */
#define P_EXIT BIT(2) /* the page is gone: the session ends */
#define P_FWD  BIT(3) /* a slide forward */
#define P_BACK BIT(4) /* a slide back */

/* what the page logic did last (0x4f92b6: the command, with its status, skill or prompt) */
enum ai_mode {
	M_NONE = 0,
	M_CTRL = AI_CTRL,
	M_ASK = AI_ASK,
	M_ANALYSE = AI_ANALYSE,
	M_REPLY = AI_REPLY,
	M_SKILL = AI_SKILL,
	M_PROMPT = AI_PROMPT,
};

/* a dialog's parts in the text shown */
#define D_QUESTION BIT(0)
#define D_ANSWER   BIT(1)
#define D_NEXT     BIT(2) /* a dialog follows */
#define D_TRIMMED  BIT(3) /* the answer has lost its start, and its level code with it */
#define D_ICON     BIT(4) /* the answer is an entry with an icon: its text starts 36 px in */

struct dialog {
	uint8_t parts;
	uint16_t q_bytes, q_chars; /* the question's text */
	uint16_t a_bytes, a_chars; /* the answer's */
};

/* the text that is being typed (text_stream_service.c 0x571908, the state 0x20076bf8) */
enum {
	K_NONE,
	K_QUESTION,
	K_ANSWER,
};
enum {
	RUN_IDLE,
	RUN_TYPING,
	RUN_DRAINED, /* an answer is out: STREAM_COMPLETE once its end was announced */
};

static struct {
	atomic_t pending; /* P_* */
	bool open;        /* a session: the page, the microphone */
	uint8_t mode;     /* enum ai_mode */
	uint8_t sub;      /* its status, skill or prompt (the last one named) */
	uint8_t layout;   /* enum ai_layout */
	bool over;        /* the page lies over the dashboard, which comes back after it */
	bool asked;       /* a question was asked: its answer may be shown */
	bool text_end;    /* the last part of the answer said fTextEnd */
	bool grayed;      /* the newest question is done with (even_ai_gray_question) */
	bool fresh;       /* the next typed characters replace the newest answer's text */
	bool scrolled;    /* the user moved the window: scroll_y px from the top */
	bool ends_nl;     /* the dialog text ends in a line end */
	bool magic_valid; /* last_magic holds the previous message's */
	uint8_t last_magic;
	uint8_t counter;  /* the glasses' own messages (0x200784af): the first has none */
	uint8_t cfg_speed; /* CONFIG streamSpeed and duplexMode */
	uint8_t cfg_duplex;
	uint8_t speed;  /* ms a character of this session, 0: TYPE_MS */
	uint8_t duplex; /* of this session */
	uint8_t phase;  /* enum ai_phase */
	uint8_t frame;
	bool anim_set; /* the slot holds a picture */
	bool anim_new; /* the phase's first picture is due */
	uint8_t dialogs;
	uint8_t fill_lines; /* what the frame holds now */
	uint8_t fill_gaps;
	uint16_t text_bytes;  /* of the dialog text */
	uint16_t content_h;   /* px of the dialogs */
	uint16_t scroll_y;
	uint16_t prefix_len;  /* bytes of the question that earlier ASKs left */
	struct dialog d[DIALOG_MAX];
	uint8_t suggestions;
	uint32_t suggestion_id[MAX_SUGGESTIONS]; /* of each item of the home page */
	uint32_t picked;
	int64_t step_due; /* uptime of the common timer's end, 0: stopped */
	int64_t hb_due;   /* of the heartbeat's */
	int64_t anim_due; /* of the next frame */
	int64_t woken;    /* of the last wake-up */
	struct k_timer timer;
} ai;

static struct {
	uint8_t kind; /* K_* */
	uint8_t run;  /* RUN_* */
	uint16_t len; /* bytes of the text */
	uint16_t pos; /* of them shown */
	int64_t due;  /* the next characters */
	int64_t last; /* the last ones */
	char buf[STREAM_CAP];
} st;

/* the page is up: a page of its own, or the guest over an app's page */
static bool page_up(void)
{
	return hub_owner() == SID_EVEN_AI || hub_guest() == SID_EVEN_AI;
}

static bool in_session(void)
{
	return ai.open && page_up();
}

/* ---- deadlines (the timer only wakes the BLE work thread) ---- */

static void arm(void)
{
	const int64_t due[] = {ai.step_due, ai.hb_due, st.run == RUN_TYPING ? st.due : 0,
			       ai.anim_due};
	int64_t next = 0;

	for (int i = 0; i < ARRAY_SIZE(due); i++) {
		if (due[i] != 0 && (next == 0 || due[i] < next)) {
			next = due[i];
		}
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

/* the common timer alone (0x4fa064); 0 stops it */
static void step_timer(uint32_t ms)
{
	ai.step_due = ms ? k_uptime_get() + ms : 0;
	arm();
}

/* the common timer, and the heartbeat timer with it (0x4fa3a4) */
static void timers(uint32_t ms)
{
	ai.hb_due = k_uptime_get() + HEARTBEAT_MS;
	step_timer(ms);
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

/* ---- the phase animation ---- */

/* the slot's picture: a frame's blocks, or (NULL) black with the frame's border through it */
static void anim_draw(const uint8_t *rows)
{
	uint8_t strip[4 * ANIM_W / 2]; /* the four pixel rows of a row of blocks */

	if (hub_image_begin(SID_EVEN_AI, ID_ANIM, ANIM_W, ANIM_H) != 0) {
		return;
	}
	for (int r = 0; r < 5; r++) {
		memset(strip, 0, sizeof(strip));
		for (int c = 0; rows != NULL && c < 5; c++) {
			if (!(rows[r] & BIT(4 - c))) {
				continue;
			}
			for (int y = 0; y < 4; y++) {
				/* the glyph starts 8 px into the slot: a block is two bytes */
				memset(&strip[y * (ANIM_W / 2) + 4 + 2 * c], 0xff, 2);
			}
		}
		if (rows == NULL && r == 2) {
			/* the border is the slot's row 10 (y 271) */
			memset(&strip[2 * (ANIM_W / 2)], 0xff, ANIM_W / 2);
		}
		hub_image_data(SID_EVEN_AI, ID_ANIM, r * sizeof(strip), strip, sizeof(strip));
	}
	hub_image_end(SID_EVEN_AI, ID_ANIM);
	ai.anim_set = true;
}

/* the phase from its first frame (even_ai_animation_show_phase 0x5725a4), or the slot gone
 * (0x572672); drawn by the tick */
static void anim_show(uint8_t phase)
{
	ai.phase = phase;
	ai.frame = 0;
	ai.anim_new = true;
	ai.anim_due = k_uptime_get();
	arm();
}

/* an answer or a notice is out: listening again in duplex mode, else no animation */
static void anim_idle(void)
{
	anim_show(ai.duplex == 1 ? PH_LISTEN : PH_HIDDEN);
}

static void anim_step(int64_t now)
{
	if (ai.anim_due == 0 || now < ai.anim_due) {
		return;
	}
	ai.anim_due = 0;
	if (ai.layout == L_HOME || ai.layout == L_NONE) {
		return;
	}
	if (ai.phase == PH_HIDDEN) {
		/* nothing to take away from a slot that was never drawn */
		if (ai.anim_set && ai.anim_new) {
			anim_draw(NULL);
		}
	} else {
		anim_draw(anim_frames[anim_first[ai.phase] + ai.frame]);
		ai.frame = (ai.frame + 1) % (anim_first[ai.phase + 1] - anim_first[ai.phase]);
		ai.anim_due = now + ANIM_MS;
	}
	ai.anim_new = false;
}

/* ---- the text that is typed ---- */

/* a byte of the app's text as the dialog text takes it: no code of ours, no control */
static char clean(char c)
{
	return (uint8_t)c < 0x20 && c != '\n' && c != '\t' ? ' ' : c;
}

static void clean_copy(char *to, const char *s, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		to[i] = clean(s[i]);
	}
}

/* the app's n bytes at s are what the n clean bytes at b came from */
static bool same(const char *s, const char *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (clean(s[i]) != b[i]) {
			return false;
		}
	}
	return true;
}

static uint16_t chars_of(const char *s, uint32_t n)
{
	uint16_t chars = 0;

	for (uint32_t i = 0; i < n; i++) {
		chars += (s[i] & 0xc0) != 0x80;
	}
	return chars;
}

/* bytes of the first `chars` characters of the n bytes at s */
static uint32_t bytes_of(const char *s, uint32_t n, uint32_t chars)
{
	uint32_t i = 0;

	while (i < n && chars > 0) {
		i++;
		while (i < n && (s[i] & 0xc0) == 0x80) {
			i++;
		}
		chars--;
	}
	return i;
}

/* nothing waits and nothing shows: 0x571ae8, with the stepping state */
static void stream_reset(void)
{
	st.kind = K_NONE;
	st.run = RUN_IDLE;
	st.len = 0;
	st.pos = 0;
	st.due = 0;
	ai.prefix_len = 0;
}

/* the typing starts or goes on with the next tick (even_ai_stream_init_from_service
 * 0x4fc87c) */
static void stream_run(uint8_t kind)
{
	st.kind = kind;
	if (st.run != RUN_TYPING) {
		st.run = RUN_TYPING;
		st.last = k_uptime_get();
		st.due = st.last;
	}
	arm();
}

/* ---- the dialogs ---- */

/* characters a dialog takes of the text shown, its codes included */
static uint16_t span(const struct dialog *d)
{
	uint16_t codes = 0;

	if (d->parts & D_QUESTION) {
		codes += 1 + (d->parts & D_ANSWER ? 2 : 0);
	}
	if (d->parts & D_ANSWER) {
		codes += !(d->parts & D_TRIMMED);
	}
	if (d->parts & D_NEXT) {
		codes += 2;
	}
	return codes + d->q_chars + d->a_chars;
}

/* the frame follows the dialogs' height; the window goes back to the newest line */
static void relayout(void)
{
	char fill[FILL_CAP];
	uint16_t lines = 0, rows = 0;
	int gaps = 0, n = 0;

	if (hub_text_info(SID_EVEN_AI, ID_DIALOG, &lines, &rows) != 0) {
		return;
	}
	lines = MAX(lines + ai.ends_nl, 1);
	for (int i = 0; i < ai.dialogs; i++) {
		gaps += (ai.d[i].parts & (D_QUESTION | D_ANSWER)) == (D_QUESTION | D_ANSWER)
				? 2 * GAP_ANSWER
				: 0;
		gaps += ai.d[i].parts & D_NEXT ? 2 * GAP_DIALOG : 0;
	}
	ai.content_h = lines * LINE_H + gaps;
	if (ai.scrolled) {
		/* 0x4fda92: a new line takes the window to the end */
		ai.scrolled = false;
		hub_scroll(SID_EVEN_AI, ID_DIALOG, HUB_SCROLL_END);
	}
	/* more lines than fill the frame's 240 px change nothing */
	lines = MIN(lines, FILL_CAP / 2);
	if (lines == ai.fill_lines && gaps == ai.fill_gaps) {
		return;
	}
	ai.fill_lines = lines;
	ai.fill_gaps = gaps;
	for (; gaps > 0 && n < FILL_CAP / 2; gaps -= 2 * GAP_DIALOG) {
		fill[n++] = MIN(gaps / 2, GAP_DIALOG);
	}
	while (--lines > 0) {
		fill[n++] = '\n';
	}
	hub_set_text(SID_EVEN_AI, ID_FRAME, fill, n);
	hub_set_text(SID_EVEN_AI, ID_ROOT, fill, n);
}

/* the oldest dialog goes (0x4fdc70) */
static void drop_oldest(void)
{
	int bytes = hub_drop_text(SID_EVEN_AI, ID_DIALOG, span(&ai.d[0]));

	ai.text_bytes -= MIN(MAX(bytes, 0), ai.text_bytes);
	ai.dialogs--;
	memmove(&ai.d[0], &ai.d[1], ai.dialogs * sizeof(ai.d[0]));
}

/*
 * A single dialog that fills the page loses its question, then its answer's start (a G2
 * keeps it all: its labels are not limited). False: nothing left to drop.
 */
static bool trim(void)
{
	struct dialog *d = &ai.d[0];
	uint16_t code = !(d->parts & D_TRIMMED);
	uint16_t chars;
	int bytes;

	if ((d->parts & (D_QUESTION | D_ANSWER)) == (D_QUESTION | D_ANSWER)) {
		bytes = hub_drop_text(SID_EVEN_AI, ID_DIALOG, 1 + d->q_chars + 2);
		d->parts &= ~D_QUESTION;
		d->q_bytes = 0;
		d->q_chars = 0;
	} else if ((d->parts & D_ANSWER) && d->a_chars > 0) {
		chars = MIN(d->a_chars, TRIM_CHARS);
		bytes = hub_drop_text(SID_EVEN_AI, ID_DIALOG, code + chars);
		d->parts |= D_TRIMMED;
		d->a_chars -= chars;
		d->a_bytes -= MIN(MAX(bytes - code, 0), d->a_bytes);
	} else {
		return false;
	}
	ai.text_bytes -= MIN(MAX(bytes, 0), ai.text_bytes);
	return true;
}

/* a new dialog after the ones shown, the sixth in place of the oldest (0x4fdb46) */
static void new_dialog(void)
{
	static const char next[] = {GAP_DIALOG, '\n'};

	if (ai.dialogs == DIALOG_MAX) {
		drop_oldest();
	}
	if (ai.dialogs > 0) {
		hub_append_text(SID_EVEN_AI, ID_DIALOG, next, sizeof(next));
		ai.d[ai.dialogs - 1].parts |= D_NEXT;
		ai.text_bytes += sizeof(next);
	}
	ai.d[ai.dialogs++] = (struct dialog){0};
	ai.fresh = false;
}

/*
 * Text for the newest dialog's question or answer, which begins with it if the dialog has
 * none: appended, or (replace) in place of the part's text. Then the limits (the oldest
 * dialogs go while the texts of all are over WINDOW_BYTES, even_ai_manage_char_window
 * 0x4fd2d4) and the layout.
 */
static void put(bool answer, bool replace, const char *s, uint32_t n)
{
	struct dialog *d;
	uint16_t *bytes, *chars;
	uint16_t at = 0, total = 0;
	char head[3];
	int h = 0;

	if (ai.dialogs == 0) {
		return;
	}
	while (ai.text_bytes + n + sizeof(head) > DIALOG_CAP) {
		if (ai.dialogs > 1) {
			drop_oldest();
		} else if (!trim()) {
			break;
		}
	}
	d = &ai.d[ai.dialogs - 1];
	bytes = answer ? &d->a_bytes : &d->q_bytes;
	chars = answer ? &d->a_chars : &d->q_chars;
	if (!(d->parts & (answer ? D_ANSWER : D_QUESTION))) {
		if (answer && (d->parts & D_QUESTION)) {
			head[h++] = GAP_ANSWER;
			head[h++] = '\n';
		}
		head[h++] = answer ? LEVEL_ANSWER : LEVEL_QUESTION;
		hub_append_text(SID_EVEN_AI, ID_DIALOG, head, h);
		d->parts |= answer ? D_ANSWER : D_QUESTION;
		ai.text_bytes += h;
		ai.ends_nl = false;
		replace = false;
	}
	if (replace) {
		/* the part is the text's end: from its first character on */
		for (int i = 0; i < ai.dialogs; i++) {
			at += span(&ai.d[i]);
		}
		/* (an entry's text stays where its icon puts it) */
		h = d->parts & D_ICON ? MIN(ICON_CHARS, *chars) : 0;
		at -= *chars - h;
		/* (from character 0 the window would go to the top: relayout() sees to it) */
		ai.scrolled |= at == 0;
		hub_put_text(SID_EVEN_AI, ID_DIALOG, at, s, n);
		ai.text_bytes -= *bytes - h;
		*bytes = h;
		*chars = h;
		ai.ends_nl = false;
	} else if (n > 0) {
		hub_append_text(SID_EVEN_AI, ID_DIALOG, s, n);
	}
	if (n > 0) {
		*bytes += n;
		*chars += chars_of(s, n);
		ai.text_bytes += n;
		ai.ends_nl = s[n - 1] == '\n';
	}
	for (;;) {
		total = 0;
		for (int i = 0; i < ai.dialogs; i++) {
			total += ai.d[i].q_bytes + ai.d[i].a_bytes;
		}
		if (total <= WINDOW_BYTES || ai.dialogs < 2) {
			break;
		}
		drop_oldest();
	}
	relayout();
}

/* ---- the page ---- */

static int show_layout(uint8_t layout)
{
	static const struct {
		const struct hub_container_def *c;
		uint8_t n;
	} layouts[] = {
		[L_LISTEN] = {listen_c, ARRAY_SIZE(listen_c)},
		[L_DIALOG] = {dialog_c, ARRAY_SIZE(dialog_c)},
		[L_HOME] = {home_c, ARRAY_SIZE(home_c)},
	};
	uint8_t owner = hub_owner();
	int err;

	if (page_up()) {
		if (ai.layout == layout) {
			return 0;
		}
		err = hub_rebuild(SID_EVEN_AI, layouts[layout].c, layouts[layout].n);
	} else {
		/* no hub time-out: the page lives on the service's own deadlines. The slides
		 * come as events: the service moves the dialogs itself. Even AI is an app of a
		 * G2's foreground layer: over the dashboard, the dashboard stays behind it,
		 * darkened (evenai_enter.png) */
		err = sys_page_open_over_dashboard(SID_EVEN_AI, layouts[layout].c,
						   layouts[layout].n, HUB_PF_SLIDES, on_event);
		ai.over = err == 0;
		/* over the page of an app of the background layer (not the menu, a notification
		 * or the onboarding, nor a page of the glasses' own) it is the page's guest: the
		 * app goes on under it (ReStartCommandDataHandler 0x443b42, page event 0x42 to
		 * the app) and is in front again after it (0x43) */
		if (err == -EBUSY && owner != HUB_OWNER_NONE && owner < HUB_OWNER_APP_FIRST &&
		    owner != SID_MENU && owner != SID_NOTIFICATION && owner != SID_ONBOARDING &&
		    hub_guest_open(SID_EVEN_AI, layouts[layout].c, layouts[layout].n,
				   HUB_PF_SLIDES, on_event) == 0) {
			err = 0;
		}
		if (err == -EBUSY) {
			/* the others give their place to it (and an app's page that has no room
			 * for it under the box) */
			err = hub_open_containers(SID_EVEN_AI, layouts[layout].c, layouts[layout].n,
						  HUB_PF_SLIDES, on_event);
		}
	}
	if (err != 0) {
		return err;
	}
	/* the containers are new: no dialog, no picture in the slot */
	ai.layout = layout;
	ai.dialogs = 0;
	ai.text_bytes = 0;
	ai.content_h = 0;
	ai.fill_lines = 0;
	ai.fill_gaps = 0;
	ai.scrolled = false;
	ai.ends_nl = false;
	ai.fresh = false;
	ai.anim_set = false;
	if (layout == L_DIALOG) {
		hub_scroll(SID_EVEN_AI, ID_DIALOG, HUB_SCROLL_END);
	}
	if (layout != L_HOME && ai.phase != PH_HIDDEN) {
		anim_show(ai.phase);
	}
	return 0;
}

/* the page opens, unless the G2's launch check refuses it (silent mode, an update) */
static int open_page(void)
{
	if (get_dashboard_state()->display_mode == 12 || link_updating()) {
		return -EPERM;
	}
	if (page_up()) {
		return 0;
	}
	ai.layout = L_NONE;
	ai.phase = PH_HIDDEN;
	ai.hb_due = k_uptime_get() + HEARTBEAT_MS;
	return show_layout(L_LISTEN);
}

/*
 * A wake-up or an ENTER shows "Even AI listening" only while there is no dialog (0x4fde3c,
 * state 1); the animation listens. The G1's text ends in dots, a G2's does not.
 */
static void listening(void)
{
	const char *s = get_string(STR_LISTENING);
	size_t n = strlen(s);

	if (ai.dialogs == 0 && show_layout(L_LISTEN) == 0) {
		while (n > 0 && s[n - 1] == '.') {
			n--;
		}
		hub_set_text(SID_EVEN_AI, ID_LISTEN, s, n);
	}
	anim_show(PH_LISTEN);
}

/* characters of the text that waits go to the dialog: all that is left (n 0), or n */
static void type_out(uint32_t n)
{
	uint32_t bytes = n ? bytes_of(&st.buf[st.pos], st.len - st.pos, n) : st.len - st.pos;

	if (bytes == 0 || ai.layout != L_DIALOG || ai.dialogs == 0) {
		st.pos = st.len;
		return;
	}
	put(st.kind == K_ANSWER, ai.fresh, &st.buf[st.pos], bytes);
	ai.fresh = false;
	st.pos += bytes;
}

/* the text is out (0x4fc91e): after an answer the animation rests */
static void drained(void)
{
	st.due = 0;
	if (st.kind == K_ANSWER) {
		st.run = RUN_DRAINED;
		anim_idle();
	} else {
		st.run = RUN_IDLE;
	}
}

/* what is still being typed is shown at once: an entry of its own comes after it */
static void flush(void)
{
	if (st.run == RUN_TYPING) {
		type_out(0);
		drained();
	}
}

/*
 * An entry that is shown at once, a notice or a skill's result (even_ai_add_answer 0x4fd748
 * with new_dialog): the answer of the newest dialog if that has none, else a dialog of its
 * own. `icon`: a G2 shows it with an icon, the text beside it.
 */
static void entry(const char *s, uint32_t n, bool icon)
{
	flush();
	if (show_layout(L_DIALOG) != 0) {
		return;
	}
	if (ai.dialogs == 0 || (ai.d[ai.dialogs - 1].parts & D_ANSWER)) {
		new_dialog();
	}
	if (icon) {
		put(true, false, ICON_SPACE, ICON_CHARS);
		ai.d[ai.dialogs - 1].parts |= D_ICON;
	}
	put(true, false, s, n);
}

/* the notice of a prompt as an entry; the animation rests (0x4fde3c, state 7) */
static void prompt_entry(uint32_t type)
{
	uint32_t i = type < ARRAY_SIZE(prompts) ? type : 0;
	const char *s = prompts[i].id ? get_string(prompts[i].id) : prompts[i].text;

	anim_idle();
	entry(s, strlen(s), type != PROMPT_TROUBLE);
}

/*
 * The session ends: the page goes (if it is still up), the microphone is released, the
 * deadlines stop, and the app is told with CTRL EXIT, unless the last thing done was a skill
 * that hands over to another app (the page's UI_EVENT_TYPE_EXIT, 0x4f9eba). BLE work thread.
 */
static void end_session(void)
{
	bool tell = ai.open && !(ai.mode == M_SKILL &&
				 (ai.sub == SKILL_TRANSLATE || ai.sub == SKILL_TELEPROMPT));

	if (hub_close(SID_EVEN_AI) == 0 && ai.over) {
		/* the dashboard it lay over is there again */
		sys_page_closed_back();
	}
	ai.over = false;
	mic_release(SID_EVEN_AI);
	stream_reset();
	ai.open = false;
	ai.mode = M_NONE;
	ai.sub = 0;
	ai.asked = false;
	ai.speed = 0;
	ai.layout = L_NONE;
	ai.dialogs = 0;
	ai.step_due = 0;
	ai.hb_due = 0;
	ai.anim_due = 0;
	arm();
	if (tell) {
		push(AI_CTRL, F_CTRL, ST_EXIT, 0, 0);
	}
}

/*
 * The user asks for Even AI on the glasses (SVC_EvenAICtrl(1) 0x4a6362, the page logic's
 * WAKE_UP 0x4f935a): refused in silent mode and during an update; else CTRL WAKE_UP is
 * pushed and the page comes up or stays. With the phone the microphone goes on and the app
 * has 5 s to answer with ENTER; without it the "Bluetooth disconnected" notice shows for
 * 3 s. A wake-up in a session keeps its dialogs.
 */
static void wake(void)
{
	int64_t now = k_uptime_get();

	if ((ai.woken != 0 && now - ai.woken < WAKE_GAP_MS) || open_page() != 0) {
		return;
	}
	ai.woken = now;
	if (ai.mode == M_ASK || ai.mode == M_ANALYSE) {
		/* the question typed so far stays the start of the next one */
		st.run = RUN_IDLE;
		st.due = 0;
	} else {
		stream_reset();
	}
	ai.open = true;
	ai.asked = false;
	ai.speed = ai.cfg_speed & 0xf0;
	ai.duplex = ai.cfg_duplex;
	if (link_authenticated()) {
		mic_acquire(SID_EVEN_AI);
		ai.mode = M_CTRL;
		ai.sub = ST_WAKE_UP;
		timers(WAKE_MS);
		listening();
	} else {
		ai.mode = M_PROMPT;
		ai.sub = PROMPT_NO_LINK;
		timers(NO_LINK_MS);
		prompt_entry(PROMPT_NO_LINK);
	}
	push(AI_CTRL, F_CTRL, ST_WAKE_UP, F_TRIGGER, TRIGGER_MENU);
}

/* a deadline has passed (BLE work thread) */
static void deadline(int64_t now)
{
	if (ai.hb_due != 0 && now >= ai.hb_due) {
		/* 0x4fa2e2: no message of the app for 10 s */
		end_session();
		return;
	}
	if (ai.step_due == 0 || now < ai.step_due) {
		return;
	}
	ai.step_due = 0;
	/* 0x4fa100: by what the page logic did last */
	switch (ai.mode) {
	case M_CTRL:
		if (ai.sub == ST_WAKE_UP) {
			/* the wake-up was not answered */
			ai.mode = M_PROMPT;
			ai.sub = PROMPT_TROUBLE;
			timers(notice_ms());
			prompt_entry(PROMPT_TROUBLE);
		}
		break;
	case M_REPLY:
	case M_SKILL:
	case M_PROMPT:
		end_session();
		break;
	default: /* a question without an answer: only the heartbeat's end closes it */
		break;
	}
}

/*
 * The typing (even_ai_stream_on_auto_reflash 0x4fc91e): a character every TYPE_MS (CONFIG
 * streamSpeed's upper bits as ms), TYPE_CHARS at a time, into the newest dialog, each step
 * restarting the 60 s of the common timer; an answer that is out is reported with EVENT
 * STREAM_COMPLETE once its last part has said fTextEnd.
 */
static void stream_step(int64_t now)
{
	uint32_t ms = ai.speed ? ai.speed : TYPE_MS;

	if (st.run == RUN_TYPING && now >= st.due) {
		if (st.pos < st.len) {
			/* what the time since the last step covers, should the thread be late */
			type_out(CLAMP((now - st.last) / ms, 1, 4 * TYPE_CHARS));
			st.last = now;
			ai.step_due = now + ANSWER_MS;
		}
		if (st.pos < st.len) {
			st.due = now + TYPE_CHARS * ms;
		} else {
			drained();
		}
	}
	if (st.run == RUN_DRAINED && ai.text_end) {
		st.run = RUN_IDLE;
		push(AI_EVENT, F_EVENT, EV_STREAM_COMPLETE, 0, 0);
	}
}

/*
 * A slide (0x4fcff0), unless a text is being typed: EVENT SCROLL, the common timer stops,
 * and dialogs higher than their window move by a step, to a multiple of it
 * (common_ui_get_scroll_y 0x5737ec). The G1's slide forward is its left bar's tap, which is
 * a tap, of no effect here, while there is nothing to move.
 */
static void slide(int dir)
{
	int max = ai.layout == L_DIALOG ? MAX(ai.content_h - VIEW_H, 0) : 0;
	int at = ai.scrolled ? MIN(ai.scroll_y, max) : max;
	int to;

	if (!in_session() || st.run == RUN_TYPING || st.pos < st.len || (dir > 0 && max == 0)) {
		return;
	}
	push(AI_EVENT, F_EVENT, EV_SCROLL, 0, 0);
	step_timer(0);
	to = dir > 0 ? (at + 2 * HUB_SCROLL_STEP - 1) / HUB_SCROLL_STEP : at / HUB_SCROLL_STEP - 1;
	to = CLAMP(to * HUB_SCROLL_STEP, 0, max);
	if (to != at && hub_scroll_by(SID_EVEN_AI, ID_DIALOG, to - at) == 0) {
		ai.scroll_y = to;
		ai.scrolled = true;
	}
}

static void even_ai_tick(struct ble_context *ctx)
{
	atomic_val_t p = atomic_clear(&ai.pending);
	int64_t now;

	if (p & P_PICK) {
		push(AI_EVENT, F_EVENT, EV_SUGGESTION_CONFIRM, F_SUGGESTION, ai.picked);
	}
	if (p & P_EXIT) {
		end_session();
	}
	if (!ai.open) {
		return;
	}
	if (p & (P_FWD | P_BACK)) {
		slide(p & P_FWD ? 1 : -1);
	}
	now = k_uptime_get();
	deadline(now);
	if (ai.open) {
		stream_step(now);
		anim_step(now);
		arm();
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
	case HUB_EVT_SCROLL_BOTTOM: /* the slides (page events 0x44, 0x45) */
		p = P_FWD;
		break;
	case HUB_EVT_SCROLL_TOP:
		p = P_BACK;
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
	case ST_ENTER:
		if (open_page() != 0) {
			break;
		}
		ai.open = true;
		step_timer(0);
		if (ai.sub == ST_WAKE_UP) {
			/* the answer to a wake-up: its timer stops, the page stays (0x4f9456;
			 * the G2 tells by the status alone, so a skill 1 or a prompt 1 counts) */
			ai.mode = M_CTRL;
			ai.sub = ST_ENTER;
			break;
		}
		/* the app opens a session itself, or anew */
		if (ai.mode == M_ASK || ai.mode == M_ANALYSE) {
			st.run = RUN_IDLE;
			st.due = 0;
		} else {
			stream_reset();
		}
		mic_acquire(SID_EVEN_AI);
		ai.mode = M_CTRL;
		ai.sub = ST_ENTER;
		ai.duplex = ai.cfg_duplex;
		ai.asked = false;
		listening();
		break;
	case ST_EXIT:
		/* answered first; the page's exit pushes the glasses' own EXIT after it */
		if (ai.open) {
			ai.mode = M_CTRL;
			ai.sub = ST_EXIT;
			atomic_or(&ai.pending, P_EXIT);
			link_kick();
		}
		break;
	default: /* WAKE_UP is the glasses' own word: answered, nothing kept (0x4a5ed6) */
		break;
	}
}

/*
 * EvenAIAskInfo {4 text}: the question as recognised so far, typed out in grey. A new text
 * takes the place of what is shown, as far as that went, and is typed on from there. After an
 * ANALYSE or an ENTER a text that does not repeat the question so far is put behind it. The
 * question is the newest dialog's until that has an answer, then the next dialog's. It is
 * shown whenever the page is up, also before the ENTER that answers a wake-up; the 60 s it
 * starts close nothing (deadline()).
 */
static void ask(const uint8_t *m, uint32_t len)
{
	uint32_t n, plen = 0;
	const char *q = (const char *)pb_get_bytes(m, len, 4, &n);
	uint16_t shown = st.pos;
	bool reuse, on;

	if (!in_session()) {
		return;
	}
	timers(ANSWER_MS);
	if (st.kind != K_QUESTION ||
	    (ai.mode != M_CTRL && ai.mode != M_ANALYSE && ai.mode != M_ASK)) {
		stream_reset();
		shown = 0;
	} else if (ai.mode == M_ASK) {
		plen = ai.prefix_len;
	} else {
		plen = MIN(st.len, QUESTION_MAX);
		if (n >= plen && same(q, st.buf, plen)) {
			plen = 0;
		}
	}
	if (plen + n >= QUESTION_MAX) {
		plen = 0;
	}
	ai.prefix_len = plen;
	ai.mode = M_ASK;
	ai.asked = true;
	/* what is shown stays when the new text goes on from it; of another text as much is
	 * shown at once (0x571bc8, 0x571cec) */
	on = shown <= plen || (shown - plen <= n && same(q, &st.buf[plen], shown - plen));
	clean_copy(&st.buf[plen], q, n);
	st.len = plen + n;
	st.kind = K_QUESTION;
	st.pos = MAX(MIN(shown, st.len), plen);
	while (st.pos < st.len && (st.buf[st.pos] & 0xc0) == 0x80) {
		st.pos++;
	}
	if (st.len == 0 || show_layout(L_DIALOG) != 0) {
		return;
	}
	reuse = ai.dialogs > 0 && ai.d[ai.dialogs - 1].parts == D_QUESTION;
	if (!reuse) {
		new_dialog();
	}
	if (!reuse || ai.grayed) {
		ai.grayed = false;
		anim_show(PH_ASK);
	}
	if (!reuse || st.pos != shown || !on) {
		put(false, true, st.buf, st.pos);
	}
	stream_run(K_QUESTION);
}

/*
 * A part of an answer (a REPLY's text, a skill's): typed out in white after what waits. The
 * first part ends the typing of the question, which stays as far as it got ("stop current
 * streaming, avoid text confusion", 0x4f92b6). It is the newest dialog's answer; where that
 * has one already which is not this stream's (a notice, a skill's result), the typed text
 * takes its place (even_ai_add_answer without new_dialog, 0x4fd748).
 */
static void answer(uint8_t mode, uint8_t sub, const char *s, uint32_t n, bool end)
{
	uint32_t over;

	timers(ANSWER_MS);
	if (ai.mode != mode) {
		stream_reset();
	}
	ai.mode = mode;
	ai.sub = sub;
	ai.text_end = end;
	if (n == 0 || show_layout(L_DIALOG) != 0) {
		return;
	}
	if (st.kind != K_ANSWER) {
		/* a new stream */
		st.len = 0;
		st.pos = 0;
		ai.fresh = ai.dialogs > 0 && (ai.d[ai.dialogs - 1].parts & D_ANSWER);
		if (ai.dialogs == 0) {
			new_dialog();
		}
		st.kind = K_ANSWER;
		st.run = RUN_IDLE;
	}
	if (st.len + n > STREAM_CAP) {
		/* what is shown is not needed again; what still does not fit is shown at once */
		memmove(st.buf, &st.buf[st.pos], st.len - st.pos);
		st.len -= st.pos;
		st.pos = 0;
		over = st.len + n > STREAM_CAP ? st.len + n - STREAM_CAP : 0;
		if (over > 0) {
			type_out(chars_of(st.buf, MIN(over, st.len)));
			memmove(st.buf, &st.buf[st.pos], st.len - st.pos);
			st.len -= st.pos;
			st.pos = 0;
		}
		n = MIN(n, STREAM_CAP - st.len);
	}
	clean_copy(&st.buf[st.len], s, n);
	st.len += n;
	if (ai.phase != PH_REPLY) {
		anim_show(PH_REPLY);
	}
	ai.grayed = true;
	stream_run(K_ANSWER);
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
	clean_copy(&t->s[t->n], s, n);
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
 * by skill (0x4f92b6, 0x4fde3c): BRIGHTNESS and AUTO_BRIGHTNESS show the text as an entry and
 * are complete at once; NOTIFICATION with param 1 ends Even AI for the list of the
 * notifications, with another one shows the text and is complete; NAVIGATE, CONVERSATE and
 * QUICKLIST with param 0 type the text as an answer; TRANSLATE_CTRL and TELEPROMPT show
 * nothing and hand over to that app (no EXIT); the others show nothing. Returns true when the
 * stream is complete now (EVENT STREAM_COMPLETE).
 */
static bool skill(const uint8_t *m, uint32_t len)
{
	uint32_t id = pb_get_varint(m, len, 2, 0);
	uint32_t param = pb_get_varint(m, len, 3, 0);
	bool end = pb_get_varint(m, len, 6, 0) != 0;
	bool plain = pb_get_bytes(m, len, 4, &(uint32_t){0}) != NULL;
	struct text t = {.n = 0};

	if (!ai.asked) {
		/* "not asked, not allow to show skills text" */
		return false;
	}
	cat_field(&t, "", m, len, 4);
	if (t.n == 0) {
		/* app 2.4.0 puts the result in a skill UI, which a 2.3.0.24 message never has */
		skill_ui_text(&t, m, len);
	}
	switch (id) {
	case SKILL_NAVIGATE:
	case SKILL_CONVERSATE:
	case SKILL_QUICKLIST:
		answer(M_SKILL, id, t.s, param == 0 ? t.n : 0, end);
		return false;
	case SKILL_BRIGHTNESS:
	case SKILL_AUTO_BRIGHTNESS:
	case SKILL_NOTIFICATION:
	case SKILL_TRANSLATE:
	case SKILL_TELEPROMPT:
		break;
	default:
		/* a G2 2.3.0.24 shows nothing; app 2.4.0's skill UIs are typed as an answer */
		answer(M_SKILL, id, t.s, plain ? 0 : t.n, end);
		return false;
	}
	/* the skills that are not typed end what is (0x4f92b6: the stream is reset) */
	timers(ANSWER_MS);
	if (ai.mode != M_SKILL) {
		stream_reset();
	}
	ai.mode = M_SKILL;
	ai.sub = id;
	ai.text_end = end;
	if (id == SKILL_TRANSLATE || id == SKILL_TELEPROMPT) {
		return false;
	}
	if (id == SKILL_NOTIFICATION && param == 1) {
		atomic_or(&ai.pending, P_EXIT);
		link_kick();
		notification_list_open();
		return false;
	}
	anim_idle();
	/* the brightness result has its text below the icon and a level bar */
	entry(t.s, t.n, id != SKILL_BRIGHTNESS);
	return true;
}

/* EvenAIPromptInfo {1 promptType}: one of the glasses' notices as an entry; the session ends
 * 3 s later (10 s in duplex mode) unless something else comes */
static void prompt(uint32_t type)
{
	if (!in_session()) {
		return;
	}
	timers(notice_ms());
	ai.mode = M_PROMPT;
	ai.sub = type;
	ai.prefix_len = 0;
	prompt_entry(type);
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

	if (!in_session()) {
		return;
	}
	stream_reset();
	if (show_layout(L_HOME) != 0) {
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
		ask(m, len);
		break;
	case AI_ANALYSE:
		/* the question is complete: its answer may come; the animation thinks */
		if (in_session()) {
			ai.mode = M_ANALYSE;
			ai.asked = true;
			ai.grayed = true;
			anim_show(PH_ANALYSE);
		}
		break;
	case AI_REPLY: { /* EvenAIReplyInfo {4 text, 6 fTextEnd}: a part of the answer */
		const char *s = (const char *)pb_get_bytes(m, len, 4, &n);

		/* "not asked, not allow to show reply" */
		if (in_session() && ai.asked) {
			answer(M_REPLY, ai.sub, s, n, pb_get_varint(m, len, 6, 0) != 0);
		}
		break;
	}
	case AI_SKILL:
		complete = in_session() && skill(m, len);
		break;
	case AI_PROMPT:
		prompt(v);
		break;
	case AI_HEARTBEAT:
		/* NOT_SUPPORT unless Even AI is the app on the display (0x4fc134) */
		err = in_session() ? 0 : RESULT_NOT_SUPPORT;
		break;
	case AI_CONFIG: /* EvenAIConfig {1 voiceSwitch, 2 streamSpeed, 4 duplexMode}: kept for
			 * the next session (the page logic reads them at a wake-up) */
		ai.cfg_speed = (uint8_t)pb_get_varint(m, len, 2, 0);
		ai.cfg_duplex = (uint8_t)pb_get_varint(m, len, 4, 0);
		break;
	case AI_HOME:
		home(m, len);
		break;
	default: /* VAD_INFO, EVENT, HISTORY: answered only */
		break;
	}
	reply_answer(msg, cmd, magic, m, len, err);
	/* a skill's result that is shown at once: EVENT STREAM_COMPLETE */
	if (complete) {
		push(AI_EVENT, F_EVENT, EV_STREAM_COMPLETE, 0, 0);
	}
	/* what the message started (typing, a picture) goes on after the answer */
	link_kick();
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
