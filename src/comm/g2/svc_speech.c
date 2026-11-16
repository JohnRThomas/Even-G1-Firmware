/*
 * Phone protocol: the live-speech apps Translate (0x05), Transcribe (0x0A) and Conversate
 * (0x0B), as a G2 serves them (firmware 2.3.0.24: translate.c, translate_fsm.c,
 * translate_ui.c; conversate.c, conversate_pb_msg_handler.c, conversate_ui*.c,
 * conversate_timer_mgr.c), on hub pages (ui/hub/hub.h).
 *
 * Every message is {1 commandId, 2 magicRandom, <field>: sub-message}, and every request is
 * answered with the module's command response (162, the request's magic, {1 errorCode}):
 *  - a request that does not fit the G2's message descriptor does not decode: refused;
 *  - the magic of the request before it, less than 3 s later: the app's repeat, answered
 *    with success and not carried out (APP_PbTranslateRxFrameDataProcess 0x5ec5c4, 0x5cd640);
 *  - else success or the refusal code of what the request did (Translate_common_data_handler
 *    0x60e0d2, Conversate_common_data_handler 0x5cb00e).
 * The app opens a session (command 1, control cmd 1) and may ask for the glasses' microphone
 * in it (useAudio); the page starts 500 ms later unless the glasses are in silent mode. The
 * app streams the speech line by line, keeps the session alive with any request (its
 * heartbeat, 255) and closes it (control cmd 2). A page that hears nothing for the service's
 * time-out shows a notice for 5 s and exits. Every exit of a page whose session the app has
 * not closed is reported with the status notice (161, {1: cmd 2 CLOSE}); the app's own open
 * and close are not. What the glasses send has the magic of the last request plus one.
 *
 * Translate (translate_data_recv_handler 0x60dd3e): a tap switches between the translation
 * alone and the source text above it and reports the mode (163); the lines are cleared 10 s
 * after the last result. Transcribe has no handler in the G2 firmware: it is served as the
 * app defines it, the way Translate is. Conversate (conversate_data_recv_handler 0x5cb500)
 * adds the prep-note list the session can be begun from, the loading page, the AI cues (a
 * list on the main page, each opened as a card by itself or by the user and reported with tag
 * tracking, 163, when the card closes) and the prepared note's page.
 *
 * A double click opens the G2's close question (ui/hub/hub_question.h, a system page over the
 * app's; its YES is EXIT_USER of begin_exit()). Not here yet: the glasses' menu over the app
 * (the start of an app from it, the language and interface switches, "End session").
 *
 * Runs on the master (services_mirrored()); the hub replicates the page to the left lens.
 * Requests come on the BLE work thread; the page's events and the time-outs are handed to
 * speech_tick() there, which is the only place that changes the state or sends.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/ble/report.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"

/* commandId values the three share, and Conversate's own */
enum speech_cmd {
	CMD_CTRL = 1,          /* TRANSLATE_CTRL, TRANSCRIBE_CTRL, CONVERSATE_CONTROL */
	CV_LIST_REQUEST = 2,   /* CONVERSATE_PREP_NOTE_LIST_REQUEST, the glasses' */
	CV_LIST = 3,           /* CONVERSATE_PREP_NOTE_LIST */
	CV_SELECT = 4,         /* CONVERSATE_PREP_NOTE_SELECT, the glasses' */
	CV_TAG = 5,            /* CONVERSATE_TAG_DATA */
	CV_NOTE_PACKET = 7,    /* CONVERSATE_PREP_NOTE_PACKET */
	CMD_NOTIFY = 161,      /* TRANSLATE_NOTIFY, TRANSCRIBE_NOTIFY, CONVERSATE_STATUS_NOTIFY */
	CMD_RESP = 162,        /* COMM_RESP, CONVERSATE_COMM_RESP */
	TR_MODE_SWITCH = 163,  /* TRANSLATE_MODE_SWITCH, the glasses' */
	CV_TAG_TRACKING = 163, /* CONVERSATE_TAG_TRACKING_DATA, the glasses' */
	/* TRANSLATE_APP_RESPONSE_LANG_SWITCH, CONVERSATE_APP_RESPONSE_INTERFACE_SWITCH */
	CMD_SWITCH_RSP = 165,
	CV_LANG_RSP = 167,     /* CONVERSATE_APP_RESPONSE_LANG_SWITCH */
	CMD_HEARTBEAT = 255,
};

/* TranslateCmd, TranscribeCmd, ConversateCtrlCmd */
enum ctrl_cmd {
	CTRL_OPEN = 1,
	CTRL_CLOSE = 2,
	CTRL_PAUSE = 3,
	CTRL_RESUME = 4,
	CTRL_CONFIG = 5,
};

#define F_CTRL     3 /* the package's control field in all three */
#define F_CTRL_ERR 4 /* TranslateControl.errorCode, ConversateControl.errCode */

/* Translate: TranslateControl {3 useAudio, 6 srcKey, 7 dstKey}, modeSwitch = 6 {1 mode} */
#define TR_F_AUDIO 3
#define TR_F_SRC   6
#define TR_F_DST   7
#define TR_F_MODE  6

/* Conversate: ConversateDataPackage and ConversateControl fields */
/* ConversateControl.settings {1 aiCue, 2 transcribe, 3 autoPopEn, 4 useAudio, 5 cueDuration} */
#define CV_F_SETTINGS 2
#define CV_F_NOTE     3  /* ConversateControl.noteInfo {1 title, 2 totalPackets} */
#define CV_F_LIST_REQ 4  /* prepNoteListRequest {} */
#define CV_F_LIST     5  /* prepNoteList {1 list [{1 id, 2 title}], 2 selectId} */
#define CV_F_SELECT   6  /* prepNoteSelect {1 isSkip, 2 selectId} */
#define CV_F_TAG      7  /* tagData {1 tagType, 2 tagText, 3 tagTextExtend, 4 tagId} */
#define CV_F_TRACKING 12 /* tagTrackingData {1 tagId, 2 openType, 3 closeType, 4 ms} */
#define CV_F_PACKET   13 /* prepNotePacket {1 packetIndex, 2 text} */

/* ---- what a G2 takes: the sizes of its nanopb message descriptors ---- */

enum limit_kind {
	LIM_BYTES, /* bytes of the field at the path, each time it occurs */
	LIM_COUNT, /* times the field at the path occurs in its message */
	LIM_U8,    /* every number of the message at the path */
};

struct pb_limit {
	uint8_t path[3]; /* field numbers from the package down; 0 ends it */
	uint8_t kind;
	uint16_t max;
};

/* TranslateDataPackage (descriptor 0x7b3e08) */
static const struct pb_limit tr_limits[] = {
	{{3, 2}, LIM_BYTES, 8},     /* ctrl.languagePair */
	{{3, 5}, LIM_COUNT, 20},    /* ctrl.langList */
	{{3, 5, 1}, LIM_BYTES, 8},  /* its key */
	{{3, 5, 2}, LIM_BYTES, 32}, /* its text */
	{{3, 6}, LIM_BYTES, 8},     /* ctrl.srcKey */
	{{3, 7}, LIM_BYTES, 8},     /* ctrl.dstKey */
	{{4, 1}, LIM_BYTES, 1024},  /* result.srcText */
	{{4, 2}, LIM_BYTES, 1024},  /* result.dstText */
	{{4, 5}, LIM_BYTES, 64},    /* result.speaker */
};

/* ConversateDataPackage (descriptor 0x7abbb8) */
static const struct pb_limit cv_limits[] = {
	{{3, 2}, LIM_U8, UINT8_MAX}, /* ctrl.settings: five bytes */
	{{3, 3, 1}, LIM_BYTES, 128}, /* ctrl.noteInfo.title */
	{{3, 5}, LIM_COUNT, 20},     /* ctrl.langList */
	{{3, 5, 1}, LIM_BYTES, 8},   /* its key */
	{{3, 5, 2}, LIM_BYTES, 32},  /* its text */
	{{3, 6}, LIM_BYTES, 8},      /* ctrl.curLangKey */
	{{5, 1}, LIM_COUNT, 20},     /* prepNoteList.list */
	{{5, 1, 2}, LIM_BYTES, 128}, /* its titles */
	{{7, 2}, LIM_BYTES, 128},    /* tagData.tagText */
	{{7, 3}, LIM_BYTES, 1024},   /* tagData.tagTextExtend */
	{{8, 1}, LIM_BYTES, 1024},   /* transcribeData.transcribeText */
	{{13, 2}, LIM_BYTES, 4000},  /* prepNotePacket.text */
};

static bool limit_ok(const uint8_t *m, uint32_t len, const struct pb_limit *l, int depth)
{
	uint8_t num = depth < ARRAY_SIZE(l->path) ? l->path[depth] : 0;
	bool leaf = depth + 1 == ARRAY_SIZE(l->path) || l->path[depth + 1] == 0;
	struct pb_reader r;
	struct pb_field f;
	uint32_t count = 0;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (num == 0) {
			if (f.wire == PB_WIRE_VARINT && f.varint > l->max) {
				return false;
			}
		} else if (f.num != num || f.wire != PB_WIRE_BYTES) {
			continue;
		} else if (!leaf || l->kind == LIM_U8) {
			if (!limit_ok(f.data, f.len, l, depth + 1)) {
				return false;
			}
		} else if (l->kind == LIM_COUNT ? ++count > l->max : f.len > l->max) {
			return false;
		}
	}
	return true;
}

/* ---- the services ---- */

struct speech_svc {
	uint8_t sid;
	uint8_t result_cmd; /* the command carrying a line */
	uint8_t result_field; /* its sub-message's field */
	uint8_t text_field; /* the line's text in it */
	uint8_t aux_field; /* the text shown above the lines (0: none) */
	uint8_t end_field; /* endFlag: 1 on the line's last update */
	uint8_t notify_field; /* the status notice's field */
	uint8_t resp_field; /* COMM_RESP's field */
	uint8_t timeout_s; /* the page exits without a request taken for this long */
	uint8_t clear_s; /* the lines are cleared this long after the last one (0: kept) */
	uint8_t fail; /* errorCode of a request that is refused */
	uint8_t nlimits;
	const struct pb_limit *limits;
	const char *name;
	const char *saved; /* the end notice (NULL: the page closes without one) */
};

static const struct speech_svc svcs[] = {
	/* TRANSLATE_RESULT 2 {1 srcText, 2 dstText, 4 endFlag}; notify 5, resp 7; time-out
	 * 20 s (translate_heartbeat_check 0x60dca0), the text refresh time-out 10 s (0x60f4c0),
	 * TRANSLATE_ERR_FAIL 1 */
	{SID_TRANSLATE, 2, 4, 2, 1, 4, 5, 7, 20, 10, 1, ARRAY_SIZE(tr_limits), tr_limits,
	 "Translate", "Translation saved"},
	/* TRANSCRIBE_RESULT 2 {1 text, 3 endFlag, 4 speaker}; notify 5, resp 6; errors are
	 * eErrorCode (FAIL 7); the time-out is Translate's */
	{SID_TRANSCRIBE, 2, 4, 1, 4, 3, 5, 6, 20, 0, 7, 0, NULL, "Transcribe", NULL},
	/* CONVERSATE_TRANSCRIBE_DATA 6 {1 transcribeText, 2 transcribeEndFlag}; statusNotify 9,
	 * commResp 10; time-out 60 s (conversate_heartbeat_check 0x5caf70);
	 * CONVERSATE_ERR_FAIL 1 */
	{SID_CONVERSATE, 6, 8, 1, 0, 2, 9, 10, 60, 0, 1, ARRAY_SIZE(cv_limits), cv_limits,
	 "Conversate", "Conversation saved"},
};
#define SVC_TRANSLATE  (&svcs[0])
#define SVC_CONVERSATE (&svcs[2])

/* the G2's texts (English) */
#define TXT_LOST    "Connection lost. To continue please\nreconnect your glasses to the app."
#define TXT_NETWORK "Network error"
#define TXT_UNSUPPORTED                                                                            \
	"Unsupported language pair. To continue please\nchoose a supported language pair on App."
#define TXT_TR_WRONG    "Something went wrong, Translate closed."
#define TXT_CV_SWITCH   "Switch failed, Conversate closed."
#define TXT_CV_START    "Starting Conversate"
#define TXT_CV_NOTE     "\nPrep notes: "
#define TXT_PREP_NOTES  "Prep notes"
#define TXT_SELECT_NOTE "Select Prep notes:"
#define TXT_SKIP        "Skip & Start"
#define TXT_CLOSE_IN    "Close in %us"

/* the app's error code in its close (TranslateErrorCode, ConversateErrorCode) and the notice
 * it ends with instead of the service's own (translate APP_EXIT 0x60f9e4, conversate
 * 0x5cc87c) */
static const struct {
	uint8_t sid;
	uint8_t code;
	uint8_t hold_long; /* held 5000 ms, not 750 */
	const char *text;
} close_notice[] = {
	{SID_TRANSLATE, 2, 0, TXT_NETWORK},    {SID_TRANSLATE, 3, 1, TXT_UNSUPPORTED},
	{SID_TRANSLATE, 4, 0, TXT_TR_WRONG},   {SID_CONVERSATE, 2, 0, TXT_NETWORK},
	{SID_CONVERSATE, 3, 0, TXT_CV_SWITCH},
};

/* ---- times (ms) ---- */

#define REPEAT_MS    3000 /* the same magic within this: the app's repeat */
#define START_MS     500 /* AsyncRequestDisplayStartUp(app, 500) */
/* an end notice (common_exit_prompt_show 0x5a9e80): 250 ms in, held 750 or 5000, 250 ms
 * out; the app's close fades the page out first, 250 ms */
#define NOTICE_MS    1250
#define FADE_MS      250
#define NOTICE_LONG  5500
#define CV_LOAD_MS   2000 /* Conversate's loading page (0x5cf722) */
#define CV_SELECT_MS 5000 /* a selection without input (0x5cf7e8) */
#define CV_CUE_MS    1000 /* an auto-popped cue's countdown step (0x5cf8bc) */

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

/* ---- the pages ---- */

enum speech_container {
	C_TITLE = 1,
	C_AUX = 2,
	C_BODY = 3,
	C_LIST = 4,
	C_CARD = 5,
};

#define ROW_H      HUB_LINE_H /* a text line */
#define TEXT_CAP   512 /* bytes of lines kept and shown */
#define SRC_CAP    256 /* Translate: of the source text */
#define TITLE_CAP  128 /* a cue's tagText */
#define NOTICE_CAP 128
#define CARD_CAP   1024 /* a cue's tagTextExtend */
#define NOTE_CAP   4000 /* bytes of the prepared note kept (a G2: 14000) */
#define CV_ITEMS   HUB_LIST_MAX_ITEMS
#define CUE_POOL   2400 /* bytes of cues kept */

/*
 * Translate, Transcribe: the status (the name and the languages), a second text (Translate's
 * source text, Transcribe's speaker; dimmed) and the lines, newest at the bottom, each box
 * growing upward from its bottom edge with its text (translate_ui 0x60f43c; rendering_spec.md
 * part (c)). Mode 0, the translation alone: the status row above three lines at the bottom;
 * mode 1 (Translate's tap): the status at the top, the source in four lines, the translation
 * in four lines below it. Lines are 28 px apart (line space 1).
 */
static const struct hub_container_def lines_page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_NOWRAP,
	 .x = 36,
	 .y = 167,
	 .w = 400,
	 .h = ROW_H,
	 .cap = 64},
	{.kind = HUB_KIND_TEXT,
	 .id = C_AUX,
	 .flags = HUB_CF_TAIL | HUB_CF_DIM | HUB_CF_NOWRAP,
	 .y = 132,
	 .w = HUB_CANVAS_W,
	 .h = 28,
	 .cap = SRC_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_BODY,
	 .flags = HUB_CF_TAIL | HUB_CF_BOTTOM,
	 .line_space = 1,
	 .y = 204,
	 .w = HUB_CANVAS_W,
	 .h = 84,
	 .cap = TEXT_CAP},
};
static const struct hub_container_def lines_page_src[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_NOWRAP,
	 .x = 36,
	 .y = 1,
	 .w = 400,
	 .h = ROW_H,
	 .cap = 64},
	{.kind = HUB_KIND_TEXT,
	 .id = C_AUX,
	 .flags = HUB_CF_TAIL | HUB_CF_DIM | HUB_CF_BOTTOM,
	 .line_space = 1,
	 .y = 52,
	 .w = HUB_CANVAS_W,
	 .h = 112,
	 .cap = SRC_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_BODY,
	 .flags = HUB_CF_TAIL | HUB_CF_BOTTOM,
	 .line_space = 1,
	 .y = 176,
	 .w = HUB_CANVAS_W,
	 .h = 112,
	 .cap = TEXT_CAP},
};
BUILD_ASSERT(ARRAY_SIZE(lines_page) == ARRAY_SIZE(lines_page_src));

/* a notice, Conversate's loading text: centred */
static const struct hub_container_def notice_page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_CENTER,
	 .y = 4 * ROW_H,
	 .w = HUB_CANVAS_W,
	 .h = 3 * ROW_H,
	 .cap = NOTICE_CAP},
};

/*
 * Conversate: a title row; below it the list (the prep notes to choose from; on the main
 * page, while something is selected, "Prep notes" and the cues, newest first) or a card (a
 * cue's text, the prepared note), which are never up together; the transcript's last three
 * lines at the bottom, growing upward. Right of the title, dimmed, the hint that there is a
 * note while nothing is selected, and an auto-popped cue's countdown (the G2's clock place;
 * rendering_spec.md part (c)).
 */
#define CV_CARD_AT 3 /* index of C_CARD: its capacity follows the note */
static const struct hub_container_def cv_page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_NOWRAP | HUB_CF_DOTS,
	 .y = 8,
	 .w = 392,
	 .h = ROW_H,
	 .cap = TITLE_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_AUX,
	 .flags = HUB_CF_DIM | HUB_CF_RIGHT | HUB_CF_NOWRAP,
	 .x = 400,
	 .y = 8,
	 .w = 164,
	 .h = ROW_H,
	 .cap = 32},
	{.kind = HUB_KIND_LIST,
	 .id = C_LIST,
	 .flags = HUB_CF_CAPTURE | HUB_CF_SEL_BORDER,
	 .y = 40,
	 .w = HUB_CANVAS_W,
	 .h = 160,
	 .cap = CV_ITEMS * (HUB_ITEM_MAX + 1)},
	{.kind = HUB_KIND_TEXT,
	 .id = C_CARD,
	 .flags = HUB_CF_SCROLLBAR,
	 .padding = 8,
	 .y = 40,
	 .w = HUB_CANVAS_W,
	 .h = 160,
	 .cap = CARD_CAP},
	{.kind = HUB_KIND_TEXT,
	 .id = C_BODY,
	 .flags = HUB_CF_TAIL | HUB_CF_BOTTOM,
	 .line_space = 1,
	 .y = 204,
	 .w = HUB_CANVAS_W,
	 .h = 84,
	 .cap = TEXT_CAP},
};

/* ---- state (BLE work thread) ---- */

/* the page of the service that is up: Conversate's states (conversate_ui_fsm_handler
 * 0x5cc3bc); Translate and Transcribe have CLOSED, MAIN ("RUNNING") and CLOSING */
enum ui_state {
	UI_CLOSED,
	UI_LOADING,
	UI_MAIN,
	UI_MENU, /* the prep-note list */
	UI_CUE, /* a cue's card */
	UI_NOTE, /* the prepared note */
	UI_CLOSING,
};

/* why a page leaves (the UI events MENU_EXIT with its value, APP_EXIT) */
enum exit_reason {
	EXIT_USER, /* the close question's YES */
	EXIT_TIMEOUT, /* nothing from the app for the service's time-out */
	EXIT_APP, /* the app's close, with its error code */
};

enum timer {
	T_START, /* the page of sp.start comes up */
	T_BEAT, /* the service's time-out */
	T_EXIT, /* the end notice is over */
	T_CLEAR, /* the lines' time is over */
	T_LOAD, /* Conversate: the loading page */
	T_SELECT, /* Conversate: the selection */
	T_CUE, /* Conversate: the countdown's next second */
	T_COUNT
};

/* speech as it is shown: the finished lines, each ending in "\n", then the line being
 * spoken, which each update replaces */
struct lines {
	char *buf;
	uint16_t cap;
	uint16_t len;
	uint16_t keep; /* bytes of the finished lines: the current line's start */
};

static char text_buf[TEXT_CAP];
static char src_buf[SRC_CAP];
static struct lines text = {text_buf, sizeof(text_buf)};
static struct lines src = {src_buf, sizeof(src_buf)}; /* Translate's source text */

struct svc_state {
	uint8_t magic; /* of the last request that was not a repeat */
	/* opened by the app and not closed by it: the page's exit is reported */
	bool session;
	uint32_t magic_ms;
};

static struct {
	const struct speech_svc *svc; /* the service whose page is up, NULL: none */
	const struct speech_svc *start; /* the service whose page is about to come up */
	void (*after)(void); /* what a request leads to once it is answered */
	uint8_t ui; /* enum ui_state of svc's page */
	uint8_t mode; /* Translate: 1 the source text is shown too */
	uint8_t armed; /* BIT(enum timer) */
	char pair[20]; /* Translate: "src>dst" */
	uint32_t at[T_COUNT];
	struct svc_state st[ARRAY_SIZE(svcs)];
} sp;

/* a cue in the pool: the headline, then the body */
struct cue {
	uint32_t id;
	uint16_t ext_len;
	uint8_t title_len;
	uint8_t type;
	char text[];
};

/* Conversate's session memory, from the kernel heap while there is one */
struct cv_store {
	uint32_t note_id[CV_ITEMS]; /* of the list's entries after "Skip & Start" */
	uint8_t cues[CUE_POOL]; /* struct cue, oldest first, each a multiple of 4 bytes */
	uint16_t cue_len; /* bytes of them */
	uint8_t title_len;
	char title[64]; /* the prepared note's */
};
BUILD_ASSERT(offsetof(struct cv_store, cues) % 4 == 0 && CUE_POOL % 4 == 0);

static struct {
	struct cv_store *store;
	char *note; /* NOTE_CAP bytes, while the session has a note */
	uint16_t note_len;
	uint16_t note_total; /* packets of the note, and how many came */
	uint16_t note_got;
	uint16_t card_cap; /* the page's room for a card */
	uint16_t card_top; /* first line of the card shown */
	bool tags; /* the cue store is set up (START to the page's exit) */
	bool ai_cue; /* ConversateSettings */
	bool transcribe;
	bool auto_pop; /* autoPopEn and aiCue */
	uint8_t cue_s; /* cueDuration, 0: by the cue's length */
	bool has_note; /* the main page has its "Prep notes" entry */
	bool selected; /* the main page's list is up, an entry selected */
	uint8_t sel; /* ... which */
	uint8_t ncues;
	int8_t auto_last; /* the last cue that popped up by itself, -1: none yet */
	uint8_t nnotes; /* entries of the prep-note list */
	bool pick_skip; /* what was chosen there */
	uint32_t pick_id;
	uint32_t card_id; /* the cue whose card is up */
	uint32_t card_at; /* ms when it opened */
	bool card_auto; /* it popped up by itself */
	uint8_t card_time; /* seconds of its countdown, and how many are left */
	uint8_t card_left;
} cv;

/* page events, in order, for speech_tick() */
K_MSGQ_DEFINE(sp_events, sizeof(struct hub_event), 4, 4);

static void timer_fn(struct k_timer *t)
{
	link_kick();
}
static K_TIMER_DEFINE(sp_timer, timer_fn, NULL);

static void arm(enum timer t, uint32_t ms)
{
	sp.at[t] = k_uptime_get_32() + ms;
	sp.armed |= BIT(t);
}

static void disarm(uint32_t timers)
{
	sp.armed &= ~timers;
}

static bool due(enum timer t)
{
	if (!(sp.armed & BIT(t)) || (int32_t)(k_uptime_get_32() - sp.at[t]) < 0) {
		return false;
	}
	disarm(BIT(t));
	return true;
}

static uint8_t ui_of(const struct speech_svc *d)
{
	return sp.svc == d ? sp.ui : UI_CLOSED;
}

static struct svc_state *state_of(const struct speech_svc *d)
{
	return &sp.st[d - svcs];
}

/* a push of `cmd` with {1: v[0], 2: v[1], ...} in `field` (zeros left out); its magic is the
 * last request's plus one */
static void push(const struct speech_svc *d, uint32_t cmd, uint32_t field, const uint32_t *v, int n)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, (uint8_t)(state_of(d)->magic + 1));
	mark = pb_sub_begin(&w, field);
	for (int i = 0; i < n; i++) {
		if (v[i] != 0) {
			pb_put_varint(&w, i + 1, v[i]);
		}
	}
	pb_sub_end(&w, mark);
	link_notify(d->sid, w.buf, w.len);
}

static void set_text(uint8_t id, const void *s, size_t n)
{
	hub_set_text(sp.svc->sid, id, s, n);
}

static void set_str(uint8_t id, const char *s)
{
	set_text(id, s, s != NULL ? strlen(s) : 0);
}

/* ---- lines ---- */

/*
 * The line being spoken becomes `s`; `final` ends it. As on a G2 (translate_data_update
 * 0x610714, conversate_transcribe_data_update 0x5cfff2: a ring of four) three finished lines
 * are kept before it; the oldest also go when the buffer is full. Returns true when lines
 * went from the start.
 */
static bool lines_put(struct lines *l, const uint8_t *s, uint32_t n, bool final)
{
	bool dropped = false;
	uint16_t count = 0, cut;

	while (n > 0 && s[n - 1] == '\n') {
		n--;
	}
	if (n > l->cap - 1u) { /* longer than the buffer: its end, from a whole character */
		s += n - (l->cap - 1u);
		n = l->cap - 1u;
		while (n > 0 && (*s & 0xc0) == 0x80) {
			s++;
			n--;
		}
	}
	for (uint16_t i = 0; i < l->keep; i++) {
		count += l->buf[i] == '\n';
	}
	while (l->keep > 0 && (count > 3 || l->keep + n + 1 > l->cap)) {
		cut = (char *)memchr(l->buf, '\n', l->keep) - l->buf + 1;
		memmove(l->buf, l->buf + cut, l->keep - cut);
		l->keep -= cut;
		count--;
		dropped = true;
	}
	if (n > 0) {
		memcpy(l->buf + l->keep, s, n);
	}
	l->len = l->keep + n;
	if (final && n > 0) {
		l->buf[l->len++] = '\n';
		l->keep = l->len;
	}
	return dropped;
}

/* the bytes of the lines shown: a finished last line has no empty line under it (its "\n"
 * comes with the next line) */
static uint16_t lines_shown(const struct lines *l)
{
	return l->len > 0 && l->buf[l->len - 1] == '\n' ? l->len - 1 : l->len;
}

/* the same in a container that shows the lines: only what changed, from character `from` */
static void lines_show(uint8_t id, const struct lines *l, uint16_t from, bool all)
{
	uint16_t len = lines_shown(l);
	uint16_t chars = 0;

	if (all) {
		set_text(id, l->buf, len);
		return;
	}
	/* the "\n" the last line was shown without, and what follows it */
	if (from > 0 && l->buf[from - 1] == '\n') {
		from--;
	}
	from = MIN(from, len);
	for (uint16_t i = 0; i < from; i++) {
		chars += (l->buf[i] & 0xc0) != 0x80;
	}
	hub_put_text(sp.svc->sid, id, chars, l->buf + from, len - from);
}

/* ---- pages ---- */

static void on_event(const struct hub_event *e)
{
	if (e->type == HUB_EVT_CLICK || e->type == HUB_EVT_DOUBLE_CLICK ||
	    e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT ||
	    e->type == HUB_EVT_EXIT_NOTIFY) {
		k_msgq_put(&sp_events, e, K_NO_WAIT);
		link_kick();
	}
}

/* the service's page becomes these containers, empty */
static int page_show(const struct speech_svc *d, const struct hub_container_def *c, uint8_t n)
{
	if (hub_owner() == d->sid) {
		return hub_rebuild(d->sid, c, n);
	}
	/* the glasses' menu over the app: its fixed rows ("Close" comes as the close
	 * question's YES, ui/sys_menu.h); the app's own entries are not here yet */
	sys_menu_set_app_items(d->sid, NULL, 0, 0, NULL);
	return hub_open_containers(d->sid, c, n, 0, on_event);
}

static int notice_show(const struct speech_svc *d, const char *s, size_t n)
{
	int err = page_show(d, notice_page, ARRAY_SIZE(notice_page));

	if (err == 0) {
		hub_set_text(d->sid, C_TITLE, s, n);
	}
	return err;
}

static void cv_reset(void)
{
	k_free(cv.store);
	k_free(cv.note);
	memset(&cv, 0, sizeof(cv));
}

/*
 * The page of the service that is up has gone, or goes now (a G2's display exit: Translate
 * 0x60e21e, Conversate 0x5cb2de, event 5): the microphone is released and, when the app has
 * not closed the session itself, it is told.
 */
static void display_exit(void)
{
	const struct speech_svc *d = sp.svc;
	struct svc_state *st = state_of(d);
	uint32_t close = CTRL_CLOSE;

	hub_close(d->sid);
	mic_release(d->sid);
	if (st->session) {
		push(d, CMD_NOTIFY, d->notify_field, &close, 1);
	}
	st->session = false;
	if (d == SVC_CONVERSATE) {
		cv_reset();
	}
	sp.svc = NULL;
	sp.ui = UI_CLOSED;
	disarm(~BIT(T_START));
}

/* The page leaves through its notice; Conversate's note list leaves at once unless the app
 * closes it (0x5cc668, 0x5cc87c). */
static void begin_exit(enum exit_reason why, uint32_t code)
{
	const struct speech_svc *d = sp.svc;
	const char *s = d->saved;
	uint32_t ms = NOTICE_MS;

	/* no menu over the end notice */
	sys_menu_clear_app_items(d->sid);
	if (why == EXIT_TIMEOUT) {
		s = sp.ui == UI_MENU ? NULL : TXT_LOST;
		ms = NOTICE_LONG;
	} else if (why == EXIT_USER) {
		s = sp.ui == UI_MENU ? NULL : s;
	} else {
		ms += FADE_MS;
		for (int i = 0; i < ARRAY_SIZE(close_notice); i++) {
			if (close_notice[i].sid == d->sid && close_notice[i].code == code) {
				s = close_notice[i].text;
				ms = close_notice[i].hold_long ? NOTICE_LONG : ms;
			}
		}
	}
	if (s == NULL || notice_show(d, s, strlen(s)) != 0) {
		display_exit();
		return;
	}
	sp.ui = UI_CLOSING;
	disarm(~BIT(T_START));
	arm(T_EXIT, ms);
}

/* the page that was to come up does not: what its open took is given back */
static void start_cancel(void)
{
	const struct speech_svc *d = sp.start;

	if (d != NULL) {
		mic_release(d->sid);
		if (d == SVC_CONVERSATE) {
			cv_reset();
		}
		sp.start = NULL;
		disarm(BIT(T_START));
	}
}

/* The service's page is to come up START_MS from now. One that waited for another service
 * gives way, as that service's page would have: its app is told. */
static void start_request(const struct speech_svc *d)
{
	const struct speech_svc *other = sp.start;
	uint32_t close = CTRL_CLOSE;

	if (other != NULL && other != d) {
		start_cancel();
		if (state_of(other)->session) {
			state_of(other)->session = false;
			push(other, CMD_NOTIFY, other->notify_field, &close, 1);
		}
	}
	sp.start = d;
	arm(T_START, START_MS);
}

/* Translate, Transcribe: the lines' page in the layout of the mode, with what it holds */
static int lines_layout(const struct speech_svc *d)
{
	char title[40];
	int n = snprintf(title, sizeof(title), "%s%s%s", d->name, sp.pair[0] ? "  " : "", sp.pair);
	int err = page_show(d, sp.mode ? lines_page_src : lines_page, ARRAY_SIZE(lines_page));

	if (err == 0) {
		hub_set_text(d->sid, C_TITLE, title, MIN(n, (int)sizeof(title) - 1));
		hub_set_text(d->sid, C_BODY, text.buf, lines_shown(&text));
		if (d->sid == SID_TRANSLATE) {
			hub_set_text(d->sid, C_AUX, src.buf, sp.mode ? lines_shown(&src) : 0);
		}
	}
	return err;
}

/* Translate, Transcribe: the lines' page, empty */
static int lines_page_show(const struct speech_svc *d)
{
	text.len = text.keep = 0;
	src.len = src.keep = 0;
	return lines_layout(d);
}

static void lines_clear(void)
{
	text.len = text.keep = 0;
	src.len = src.keep = 0;
	set_text(C_BODY, NULL, 0);
	set_text(C_AUX, NULL, 0);
}

/* ---- Conversate: its pages ---- */

static struct cue *cue_at(uint8_t i)
{
	struct cue *q = (struct cue *)cv.store->cues;

	while (i-- > 0) {
		q = (struct cue *)((uint8_t *)q +
				   ROUND_UP(sizeof(*q) + q->title_len + q->ext_len, 4));
	}
	return q;
}

/* a cue is kept, the oldest going when there is no room (the list holds CV_ITEMS entries) */
static bool cue_add(const uint8_t *m, uint32_t len)
{
	struct cv_store *s = cv.store;
	uint32_t tn, en;
	const uint8_t *title = pb_get_bytes(m, len, 2, &tn);
	const uint8_t *ext = pb_get_bytes(m, len, 3, &en);
	uint16_t need = ROUND_UP(sizeof(struct cue) + tn + en, 4), cut;
	struct cue *q;

	if (s == NULL || !cv.tags || need > sizeof(s->cues)) {
		return false;
	}
	while (cv.ncues >= CV_ITEMS - 1 || s->cue_len + need > sizeof(s->cues)) {
		cut = (uint8_t *)cue_at(1) - s->cues;
		memmove(s->cues, s->cues + cut, s->cue_len - cut);
		s->cue_len -= cut;
		cv.ncues--;
		cv.auto_last = MAX(cv.auto_last - 1, -1);
	}
	q = (struct cue *)(s->cues + s->cue_len);
	q->id = pb_get_varint(m, len, 4, 0);
	q->type = pb_get_varint(m, len, 1, 0);
	q->title_len = tn;
	q->ext_len = en;
	memcpy(q->text, title, tn);
	memcpy(q->text + tn, ext, en);
	s->cue_len += need;
	cv.ncues++;
	return true;
}

/* the page's containers, with room for a card of `card_cap` bytes */
static int cv_page_show(uint16_t card_cap)
{
	struct hub_container_def c[ARRAY_SIZE(cv_page)];

	memcpy(c, cv_page, sizeof(c));
	c[CV_CARD_AT].cap = card_cap;
	cv.card_cap = card_cap;
	return page_show(SVC_CONVERSATE, c, ARRAY_SIZE(c));
}

/* the main page's list: "Prep notes" and the cues, newest first, entry `sel` selected; none
 * while nothing is selected */
static void cv_list_show(void)
{
	struct hub_str items[CV_ITEMS];
	uint8_t n = 0;

	if (cv.selected) {
		if (cv.has_note) {
			items[n++] = (struct hub_str)HUB_S(TXT_PREP_NOTES);
		}
		for (int i = cv.ncues - 1; cv.ai_cue && i >= 0 && n < CV_ITEMS; i--) {
			const struct cue *q = cue_at(i);

			items[n++] = (struct hub_str){q->text, q->title_len};
		}
		cv.sel = MIN(cv.sel, MAX(n, 1) - 1);
	}
	hub_set_list(SID_CONVERSATE, C_LIST, items, n, cv.selected ? cv.sel : 0);
}

/* the main page as the state has it */
static void cv_main_show(void)
{
	sp.ui = UI_MAIN;
	disarm(BIT(T_CUE) | BIT(T_SELECT) | BIT(T_LOAD));
	set_str(C_TITLE, SVC_CONVERSATE->name);
	set_str(C_AUX, !cv.selected && cv.has_note ? TXT_PREP_NOTES : NULL);
	set_text(C_CARD, NULL, 0);
	cv_list_show();
	set_text(C_BODY, text.buf, cv.transcribe ? text.len : 0);
	if (cv.selected) {
		arm(T_SELECT, CV_SELECT_MS);
	}
}

/* the countdown of a card that popped up by itself */
static void cv_countdown_show(void)
{
	char s[24];
	int n = cv.card_auto ? snprintf(s, sizeof(s), TXT_CLOSE_IN, cv.card_left) : 0;

	set_text(C_AUX, s, n);
}

/*
 * A cue's card (0x5d2df0): headline and body over the transcript. One that pops up by itself
 * stays cueDuration seconds or, without one, 3 s for a body of one line, 2 s more for each
 * further line, at most 11 s (conversate_calculate_auto_duration_by_label 0x5d2c0a).
 */
static void cv_cue_show(uint8_t i, bool automatic)
{
	const struct cue *q = cue_at(i);
	uint16_t rows, body = 1;

	sp.ui = UI_CUE;
	disarm(BIT(T_SELECT));
	hub_set_list(SID_CONVERSATE, C_LIST, NULL, 0, 0);
	set_text(C_TITLE, q->text, q->title_len);
	set_text(C_CARD, q->text + q->title_len, q->ext_len);
	cv.card_id = q->id;
	cv.card_at = k_uptime_get_32();
	cv.card_auto = automatic;
	cv.card_top = 0;
	if (automatic) {
		cv.card_time = cv.cue_s;
		if (cv.card_time == 0) {
			hub_text_info(SID_CONVERSATE, C_CARD, &body, &rows);
			cv.card_time = 1 + 2 * CLAMP(body, 1, 5);
		}
		cv.card_left = cv.card_time;
		arm(T_CUE, CV_CUE_MS);
	}
	cv_countdown_show();
}

/* the next cue that waits to pop up, if the main page is at rest (conversate_tag_auto_pop_check
 * 0x5d0f9c, conversate_tag_get_data_by_auto_disp_node_prev 0x5d1110) */
static void cv_auto_pop(void)
{
	if (sp.ui == UI_MAIN && !cv.selected && cv.auto_pop && cv.ncues > 0 &&
	    cv.auto_last != cv.ncues - 1) {
		cv.auto_last = cv.auto_last < 0 ? cv.ncues - 1 : cv.auto_last + 1;
		cv_cue_show(cv.auto_last, true);
	}
}

/*
 * The card closes (conversate_ui_action_tag_to_main_page 0x5d3534) and the app hears how the
 * cue was seen: openType 1 it popped up by itself, closeType 1 its time was over. A double
 * click also drops the cues that wait to pop up.
 */
static void cv_cue_close(bool timed, bool dropped)
{
	uint32_t v[4] = {cv.card_id, cv.card_auto, timed, k_uptime_get_32() - cv.card_at};

	if (dropped) {
		cv.auto_last = cv.ncues - 1;
	}
	push(SVC_CONVERSATE, CV_TAG_TRACKING, CV_F_TRACKING, v, ARRAY_SIZE(v));
	cv_main_show();
	cv_auto_pop();
}

/* the prepared note's page (0x5d3fe4); the transcript is not shown under it */
static void cv_note_show(void)
{
	if (cv.note_len > cv.card_cap && cv_page_show(cv.note_len) != 0) {
		return;
	}
	sp.ui = UI_NOTE;
	disarm(BIT(T_SELECT));
	cv.card_top = 0;
	hub_set_list(SID_CONVERSATE, C_LIST, NULL, 0, 0);
	set_str(C_TITLE, TXT_PREP_NOTES);
	set_text(C_AUX, NULL, 0);
	set_text(C_CARD, cv.note, cv.note_len);
	set_text(C_BODY, NULL, 0);
}

/* a card's next lines, the first ones again after the last (this hardware's stand-in for
 * the slide that scrolls a G2's card) */
static void cv_card_page(void)
{
	uint16_t lines = 0, rows = 1;

	hub_text_info(SID_CONVERSATE, C_CARD, &lines, &rows);
	cv.card_top = cv.card_top + rows < lines ? cv.card_top + rows : 0;
	hub_scroll(SID_CONVERSATE, C_CARD, cv.card_top);
}

/* the selection is dropped, and with it the cues that wait to pop up (0x5cea94) */
static void cv_unselect(void)
{
	cv.selected = false;
	cv.auto_last = cv.ncues - 1;
	cv_main_show();
}

/* the loading page (0x5ceef8): "Starting Conversate" and the note's name */
static int cv_loading_show(const char *note, size_t n)
{
	char s[NOTICE_CAP];
	int len = snprintf(s, sizeof(s), "%s%s%.*s", TXT_CV_START, n ? TXT_CV_NOTE : "", (int)n,
			   n ? note : "");
	int err = notice_show(SVC_CONVERSATE, s, MIN(len, (int)sizeof(s) - 1));

	if (err == 0) {
		sp.ui = UI_LOADING;
		arm(T_LOAD, CV_LOAD_MS);
	}
	return err;
}

/* the main page after the loading page (conversate_ui_action_display_main_page 0x5ceb90) */
static void cv_main_enter(void)
{
	cv.has_note = cv.store != NULL && cv.store->title_len != 0 && cv.note_total != 0;
	cv.selected = false;
	if (cv_page_show(MAX(CARD_CAP, cv.note_len)) == 0) {
		cv_main_show();
	}
}

/* what was chosen on the note list goes to the app (conversate_ui_send_start_request
 * 0x5d259c), again every CV_LOAD_MS until the app starts the session */
static void cv_pick_send(void)
{
	uint32_t v[2] = {cv.pick_skip, cv.pick_skip ? 0 : cv.pick_id};

	push(SVC_CONVERSATE, CV_SELECT, CV_F_SELECT, v, ARRAY_SIZE(v));
}

/* the note list's entry `i` is taken (0, or no list: "Skip & Start"); the loading page */
static void cv_pick(int i)
{
	char name[HUB_ITEM_MAX + 1];
	int n = 0;

	cv.pick_skip = i <= 0 || i > cv.nnotes || cv.store == NULL;
	if (!cv.pick_skip) {
		cv.pick_id = cv.store->note_id[i - 1];
		n = hub_get_item(SID_CONVERSATE, C_LIST, i, name, sizeof(name));
	}
	cv_pick_send();
	cv_loading_show(name, MAX(n, 0));
}

static void cv_skip(void)
{
	cv_pick(0);
}

/* ---- the page comes up ---- */

/*
 * START_MS after the request (AsyncRequestDisplayStartUp): the launch check of a G2
 * (SVC_Settings_AppLaunchCheck 0x46f402: nothing starts in silent mode or during an update),
 * then the page; another speech app's page exits for it. Translate and Transcribe start on
 * their lines; Conversate on the loading page when the app started the session, else on its
 * note list, which it asks the app for (0x5d26d8).
 */
static void display_start(void)
{
	const struct speech_svc *d = sp.start;
	struct GlassesState *gs = get_dashboard_state();
	int err = -EACCES;

	if (sp.svc != NULL) {
		display_exit();
	}
	if (gs->display_mode != DISPLAY_SILENT && !link_updating()) {
		if (d != SVC_CONVERSATE) {
			err = lines_page_show(d);
		} else if (state_of(d)->session) {
			err = cv_loading_show(cv.store != NULL ? cv.store->title : NULL,
					      cv.store != NULL ? cv.store->title_len : 0);
		} else {
			err = cv_page_show(CARD_CAP);
		}
	}
	if (err != 0) {
		start_cancel();
		return;
	}
	sp.start = NULL;
	sp.svc = d;
	sp.mode = 0;
	arm(T_BEAT, d->timeout_s * 1000);
	if (d == SVC_TRANSLATE && !state_of(d)->session) {
		/* started from the glasses' menu (translate_ui_action_display_loading_page
		 * 0x60fca4): the app is asked to start it, TRANSLATE_NOTIFY {cmd OPEN}, and
		 * opens it as it would by itself */
		uint32_t open = CTRL_OPEN;

		push(d, CMD_NOTIFY, d->notify_field, &open, 1);
	}
	if (d == SVC_CONVERSATE && !state_of(d)->session) {
		sp.ui = UI_MENU;
		push(d, CV_LIST_REQUEST, CV_F_LIST_REQ, NULL, 0);
	} else if (d != SVC_CONVERSATE) {
		sp.ui = UI_MAIN;
	}
}

/* ---- requests: Translate, Transcribe ---- */

/* the control's OPEN (translate_action_app_open 0x6101a2) */
static bool lines_open(const struct speech_svc *d, const uint8_t *m, uint32_t len)
{
	uint8_t ui = ui_of(d);
	char key[2][9];

	if (ui == UI_CLOSING) {
		return false;
	}
	sp.pair[0] = '\0';
	if (d->sid == SID_TRANSLATE) {
		pb_get_string(m, len, TR_F_SRC, key[0], sizeof(key[0]));
		pb_get_string(m, len, TR_F_DST, key[1], sizeof(key[1]));
		if (key[0][0] != '\0' || key[1][0] != '\0') {
			snprintf(sp.pair, sizeof(sp.pair), "%s>%s", key[0], key[1]);
		}
	}
	state_of(d)->session = true;
	if (ui == UI_CLOSED) {
		start_request(d);
	} else if (d->sid == SID_TRANSLATE && pb_get_varint(m, len, F_CTRL_ERR, 0) == 3) {
		/* TRANSLATE_ERR_NOT_SUPPORT in an open: the reminder, and the page leaves */
		begin_exit(EXIT_APP, 3);
	} else {
		/* the running session's new setting: the page again, its lines cleared */
		lines_page_show(d);
		disarm(BIT(T_CLEAR));
	}
	if (d->sid == SID_TRANSLATE && pb_get_varint(m, len, TR_F_AUDIO, 0) != 0) {
		mic_acquire(d->sid);
	}
	return true;
}

/* a result: the line being spoken, shown while the page is up (translate_action_result
 * 0x6104e0); Translate's source text is kept beside it for the mode that shows it */
static void lines_result(const struct speech_svc *d, const uint8_t *m, uint32_t len)
{
	bool final = pb_get_varint(m, len, d->end_field, 0) != 0;
	uint16_t from = text.keep;
	const uint8_t *s;
	uint32_t n;

	if (ui_of(d) != UI_MAIN) {
		return;
	}
	s = pb_get_bytes(m, len, d->aux_field, &n);
	if (d->sid == SID_TRANSLATE) {
		lines_put(&src, s, n, final);
		if (sp.mode != 0) {
			set_text(C_AUX, src.buf, lines_shown(&src));
		}
	} else if (s != NULL) {
		set_text(C_AUX, s, n);
	}
	s = pb_get_bytes(m, len, d->text_field, &n);
	lines_show(C_BODY, &text, from, lines_put(&text, s, n, final));
	if (d->clear_s != 0) {
		arm(T_CLEAR, d->clear_s * 1000);
	}
}

/* translate_data_recv_handler (0x60dd3e) */
static bool lines_handle(const struct speech_svc *d, uint32_t cmd, const uint8_t *p, uint32_t plen)
{
	uint8_t ui = ui_of(d);
	const uint8_t *m;
	uint32_t len, ctrl;

	if (cmd == CMD_CTRL) {
		m = pb_get_bytes(p, plen, F_CTRL, &len);
		ctrl = pb_get_varint(m, len, 1, 0);
		if (ctrl == CTRL_OPEN) {
			return lines_open(d, m, len);
		}
		if (ctrl == CTRL_CLOSE) {
			/* the session is the app's no more: its end is not reported
			 * (translate_action_app_close 0x610462) */
			state_of(d)->session = false;
			if (sp.start == d) {
				start_cancel();
			}
			if (ui != UI_CLOSED && ui != UI_CLOSING) {
				begin_exit(EXIT_APP, pb_get_varint(m, len, F_CTRL_ERR, 0));
			}
			return true;
		}
		/* PAUSE, RESUME: the listening animation of a G2, nothing here; Transcribe
		 * has CONFIG as well */
		return ctrl >= CTRL_PAUSE &&
		       ctrl <= (d->sid == SID_TRANSLATE ? CTRL_RESUME : CTRL_CONFIG);
	}
	if (cmd == d->result_cmd) {
		m = pb_get_bytes(p, plen, d->result_field, &len);
		lines_result(d, m, len);
		return true;
	}
	if (cmd == CMD_HEARTBEAT) {
		return ui != UI_CLOSED && ui != UI_CLOSING;
	}
	/* the app's answer to a language switch: none is asked for without the menu */
	return cmd == CMD_SWITCH_RSP && d->sid == SID_TRANSLATE;
}

/* ---- requests: Conversate ---- */

static void cv_settings(const uint8_t *s, uint32_t n)
{
	cv.ai_cue = pb_get_varint(s, n, 1, 0) != 0;
	cv.transcribe = pb_get_varint(s, n, 2, 0) != 0;
	/* conversate_ui_settings_update (0x5cbfd0): auto-pop needs the cues on */
	cv.auto_pop = cv.ai_cue && pb_get_varint(s, n, 3, 0) != 0;
	cv.cue_s = pb_get_varint(s, n, 5, 0);
}

static struct cv_store *cv_store_get(void)
{
	if (cv.store == NULL) {
		cv.store = k_malloc(sizeof(*cv.store));
		if (cv.store != NULL) {
			cv.store->cue_len = 0;
			cv.store->title_len = 0;
		}
	}
	return cv.store;
}

/* the control's START (0x5d14a2): taken while the page is closed, loading or on the note list */
static bool cv_start(const uint8_t *m, uint32_t len)
{
	const struct speech_svc *d = SVC_CONVERSATE;
	uint8_t ui = ui_of(d);
	struct cv_store *s;
	const uint8_t *sub, *title;
	uint32_t n, tn;

	if (ui != UI_CLOSED && ui != UI_LOADING && ui != UI_MENU) {
		return false;
	}
	state_of(d)->session = true;
	s = cv_store_get();
	sub = pb_get_bytes(m, len, CV_F_SETTINGS, &n);
	if (sub != NULL) {
		cv_settings(sub, n);
		if (pb_get_varint(sub, n, 4, 0) != 0) {
			mic_acquire(d->sid);
		}
	}
	sub = pb_get_bytes(m, len, CV_F_NOTE, &n);
	if (sub != NULL) {
		/* conversate_prep_note_data_update (0x5d0222): a new note, no text yet */
		title = pb_get_bytes(sub, n, 1, &tn);
		cv.note_total = pb_get_varint(sub, n, 2, 0);
		cv.note_got = 0;
		cv.note_len = 0;
		if (s != NULL) {
			s->title_len = MIN(tn, sizeof(s->title));
			memcpy(s->title, title, s->title_len);
		}
		if (cv.note == NULL && cv.note_total != 0) {
			cv.note = k_malloc(NOTE_CAP);
		}
	}
	if (!cv.tags) {
		cv.tags = s != NULL;
		cv.ncues = 0;
		cv.auto_last = -1;
	}
	if (ui == UI_CLOSED) {
		start_request(d);
	} else if (ui == UI_LOADING) {
		cv_main_enter();
	} else {
		cv_loading_show(s != NULL ? s->title : NULL, s != NULL ? s->title_len : 0);
	}
	return true;
}

/* CONFIG (conversate_action_app_config 0x5d17e6, the UI's DISPLAY_CONFIG 0x5cf1c8): the
 * settings anew; a card that is up goes without a report, nothing is selected */
static void cv_config(const uint8_t *m, uint32_t len)
{
	uint8_t ui = ui_of(SVC_CONVERSATE);
	uint32_t n;
	const uint8_t *s = pb_get_bytes(m, len, CV_F_SETTINGS, &n);

	if (s != NULL) {
		cv_settings(s, n);
	}
	if (ui == UI_MAIN || ui == UI_CUE || ui == UI_NOTE) {
		cv.selected = false;
		cv_main_show();
	}
}

static bool cv_control(const uint8_t *m, uint32_t len)
{
	const struct speech_svc *d = SVC_CONVERSATE;
	uint8_t ui = ui_of(d);
	uint32_t n;
	const uint8_t *s;

	switch (pb_get_varint(m, len, 1, 0)) {
	case CTRL_OPEN:
		return cv_start(m, len);
	case CTRL_CLOSE: /* 0x5d18c0: the session is the app's no more, the page leaves */
		state_of(d)->session = false;
		if (sp.start == d) {
			start_cancel();
		}
		if (ui != UI_CLOSED && ui != UI_CLOSING) {
			begin_exit(EXIT_APP, pb_get_varint(m, len, F_CTRL_ERR, 0));
		}
		return true;
	case CTRL_PAUSE: /* the app's own state (conversate_action_app_pause 0x5d16f4) */
		return true;
	case CTRL_RESUME: /* 0x5d173c: the microphone as this message's settings have it */
		s = pb_get_bytes(m, len, CV_F_SETTINGS, &n);
		if (pb_get_varint(s, n, 4, 0) != 0) {
			mic_acquire(d->sid);
		} else {
			mic_release(d->sid);
		}
		return true;
	case CTRL_CONFIG:
		cv_config(m, len);
		return true;
	default:
		return false;
	}
}

/*
 * The prep-note list (conversate_action_prep_note_list_update 0x5d1b94). With the page closed
 * it starts Conversate on its note list (which asks for the list again); on the note list it
 * is shown, the note of selectId in focus, after "Skip & Start"; an empty one is skipped
 * without the user.
 */
static void cv_list(const uint8_t *m, uint32_t len)
{
	struct hub_str items[CV_ITEMS] = {HUB_S(TXT_SKIP)};
	uint32_t select = pb_get_varint(m, len, 2, 0);
	struct cv_store *s = cv_store_get();
	uint8_t ui = ui_of(SVC_CONVERSATE), n = 1, sel = 0;
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *t;
	uint32_t tn;

	if (ui == UI_CLOSED) {
		start_request(SVC_CONVERSATE);
		return;
	}
	if (ui != UI_MENU || s == NULL) {
		return;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && n < CV_ITEMS) {
		if (f.num != 1 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		t = pb_get_bytes(f.data, f.len, 2, &tn);
		s->note_id[n - 1] = pb_get_varint(f.data, f.len, 1, 0);
		if (s->note_id[n - 1] == select) {
			sel = n;
		}
		items[n++] = (struct hub_str){tn ? (const char *)t : "", tn};
	}
	cv.nnotes = n - 1;
	if (cv.nnotes == 0) {
		sp.after = cv_skip;
		return;
	}
	set_str(C_TITLE, TXT_SELECT_NOTE);
	hub_set_list(SID_CONVERSATE, C_LIST, items, n, sel);
}

/* a cue (conversate_action_tag_data 0x5d1996, conversate_ui_action_tag_update 0x5d32d2) */
static bool cv_tag(const uint8_t *m, uint32_t len)
{
	uint32_t type = pb_get_varint(m, len, 1, 0), tn, en;
	uint8_t ui = ui_of(SVC_CONVERSATE);

	pb_get_bytes(m, len, 2, &tn);
	pb_get_bytes(m, len, 3, &en);
	/* the firmware knows the types KNOWLEDGE .. COMPREHENSION, and wants both texts */
	if (type == 0 || type > 4 || tn == 0 || en == 0 || !cue_add(m, len)) {
		return false;
	}
	if (!cv.ai_cue || (ui != UI_MAIN && ui != UI_CUE && ui != UI_NOTE)) {
		return true; /* kept, not shown */
	}
	if (cv.selected) {
		/* the selection stays on its entry */
		if (ui == UI_MAIN) {
			cv.sel = MAX(hub_selected(SID_CONVERSATE, C_LIST), 0);
		}
		cv.sel += cv.sel >= cv.has_note;
		if (ui == UI_MAIN) {
			cv_list_show();
		}
	} else if (cv.auto_pop) {
		cv_auto_pop();
	} else if (ui == UI_MAIN) {
		/* listed, highlighted and selected: a click opens it */
		cv.selected = true;
		cv.sel = cv.has_note;
		cv_main_show();
	}
	return true;
}

/* a packet of the prepared note: in order from 0, below totalPackets
 * (conversate_prep_note_packet_update 0x5d030c) */
static bool cv_note_packet(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const uint8_t *s = pb_get_bytes(m, len, 2, &n);

	if (cv.note_total == 0 || pb_get_varint(m, len, 1, 0) != cv.note_got ||
	    cv.note_got >= cv.note_total) {
		return false;
	}
	n = cv.note != NULL ? MIN(n, (uint32_t)NOTE_CAP - cv.note_len) : 0;
	if (n > 0) {
		memcpy(cv.note + cv.note_len, s, n);
		cv.note_len += n;
	}
	cv.note_got++;
	return true;
}

/* conversate_data_recv_handler (0x5cb500) */
static bool cv_handle(uint32_t cmd, const uint8_t *p, uint32_t plen)
{
	const struct speech_svc *d = SVC_CONVERSATE;
	uint8_t ui = ui_of(d);
	uint16_t from = text.keep;
	const uint8_t *m, *s;
	uint32_t len, n;
	bool dropped;

	switch (cmd) {
	case CMD_CTRL:
		m = pb_get_bytes(p, plen, F_CTRL, &len);
		return cv_control(m, len);
	case CV_LIST:
		m = pb_get_bytes(p, plen, CV_F_LIST, &len);
		cv_list(m, len);
		return true;
	case CV_TAG:
		m = pb_get_bytes(p, plen, CV_F_TAG, &len);
		return cv_tag(m, len);
	case CV_NOTE_PACKET:
		m = pb_get_bytes(p, plen, CV_F_PACKET, &len);
		return cv_note_packet(m, len);
	case CMD_SWITCH_RSP: /* answers to the menu's requests: none is pending without it */
	case CV_LANG_RSP:
		return true;
	case CMD_HEARTBEAT: /* conversate_action_heartbeat (0x5d21e8) */
		return ui != UI_CLOSED && ui != UI_CLOSING;
	default:
		break;
	}
	if (cmd != d->result_cmd || !state_of(d)->session || ui == UI_CLOSED || ui == UI_CLOSING) {
		return false;
	}
	/* the transcript (conversate_action_transcribe_data 0x5d2038): kept in every state of
	 * the page, shown on the main page and under a cue's card */
	m = pb_get_bytes(p, plen, d->result_field, &len);
	s = pb_get_bytes(m, len, d->text_field, &n);
	dropped = lines_put(&text, s, n, pb_get_varint(m, len, d->end_field, 0) != 0);
	if (cv.transcribe && (ui == UI_MAIN || ui == UI_CUE)) {
		lines_show(C_BODY, &text, from, dropped);
	}
	return true;
}

static void handle_speech(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			  uint32_t magic)
{
	const struct speech_svc *d = svcs;
	struct svc_state *st;
	uint32_t now = k_uptime_get_32();
	bool ok = g2_header_fits(cmd, magic);

	while (d->sid != msg->sid) {
		d++;
	}
	st = state_of(d);
	for (int i = 0; ok && i < d->nlimits; i++) {
		ok = limit_ok(msg->payload, msg->len, &d->limits[i], 0);
	}
	if (!ok) {
		/* it does not decode: refused, with the magic read before the decoder gave up */
		reply_result(msg, CMD_RESP, g2_header_fits(cmd, magic) ? magic : 0, d->resp_field,
			     1, d->fail);
		return;
	}
	if (magic == st->magic && now - st->magic_ms < REPEAT_MS) {
		reply_result(msg, CMD_RESP, magic, d->resp_field, 1, 0);
		return;
	}
	st->magic = magic;
	st->magic_ms = now;
	sp.after = NULL;
	ok = d == SVC_CONVERSATE ? cv_handle(cmd, msg->payload, msg->len)
				 : lines_handle(d, cmd, msg->payload, msg->len);
	reply_result(msg, CMD_RESP, magic, d->resp_field, 1, ok ? 0 : d->fail);
	/* every request taken restarts the page's time-out (0x60dc8a, 0x5caf5a) */
	if (ok && sp.svc == d && sp.ui != UI_CLOSING) {
		arm(T_BEAT, d->timeout_s * 1000);
	}
	if (sp.after != NULL) {
		sp.after();
	}
}

/* ---- the page's input ---- */

/*
 * Conversate. The note list (0x5d2676): a click takes the entry in focus. The main page
 * (conversate_main_page_input_event_handler 0x5ce47e): at rest a click selects the first
 * entry, if there is one to select; with a selection a click opens it and a double click
 * drops it. A cue's card (0x5d2c90): a click closes one that popped up by itself, a double
 * click any. The note's page (0x5d3f0c): a double click goes back. The left touch bar's tap
 * moves the list's selection (the hub's) and turns a card's page.
 */
static void cv_input(const struct hub_event *e)
{
	bool twice = e->type == HUB_EVT_DOUBLE_CLICK;
	int cue = e->index - cv.has_note;

	switch (sp.ui) {
	case UI_MENU:
		if (!twice) {
			cv_pick(e->index);
		}
		break;
	case UI_MAIN:
		if (!cv.selected) {
			if (!twice && (cv.has_note || (cv.ai_cue && cv.ncues > 0))) {
				cv.selected = true;
				cv.sel = 0;
				cv_main_show();
			}
		} else if (twice) {
			cv_unselect();
		} else if (cv.has_note && e->index == 0) {
			cv_note_show();
		} else if (cv.ai_cue && cue >= 0 && cue < cv.ncues) {
			cv.sel = e->index;
			cv_cue_show(cv.ncues - 1 - cue, false);
		}
		break;
	case UI_CUE:
		if (twice || (cv.card_auto && e->lens == HUB_LENS_RIGHT)) {
			cv_cue_close(false, twice);
		} else if (e->lens == HUB_LENS_LEFT) {
			cv_card_page();
			/* input that does not close it: the countdown starts again (0x5cfa5e) */
			if (cv.card_auto) {
				cv.card_left = cv.card_time;
				arm(T_CUE, CV_CUE_MS);
				cv_countdown_show();
			}
		}
		break;
	case UI_NOTE:
		if (twice) {
			cv_main_show();
		} else if (e->lens == HUB_LENS_LEFT) {
			cv_card_page();
		}
		break;
	default:
		break;
	}
}

/*
 * Translate's page (0x60eba8): a click switches between the translation alone (mode 0, how
 * the page starts) and the source text above it (mode 1), and the app is told. A double
 * click asks whether to close on a G2: nothing is sent, and nothing closes here.
 */
static void input(const struct hub_event *e)
{
	uint32_t mode;

	/* a double click asks whether to end the app (0x4eee94) on Translate's page and on
	 * Conversate's main page at rest and its note list; elsewhere it is the page's */
	if (e->type == HUB_EVT_DOUBLE_CLICK &&
	    ((sp.svc != SVC_CONVERSATE && sp.ui == UI_MAIN) ||
	     (sp.svc == SVC_CONVERSATE &&
	      (sp.ui == UI_MENU || (sp.ui == UI_MAIN && !cv.selected))))) {
		hub_question_open(sp.svc->sid);
		return;
	}
	if (sp.svc == SVC_CONVERSATE) {
		cv_input(e);
	} else if (sp.svc->sid == SID_TRANSLATE && sp.ui == UI_MAIN && e->type == HUB_EVT_CLICK) {
		mode = sp.mode ^= 1;
		lines_layout(sp.svc);
		push(sp.svc, TR_MODE_SWITCH, TR_F_MODE, &mode, 1);
	}
}

/* ---- the BLE work thread's turn ---- */

static void timers(void)
{
	int sel;

	if (due(T_START)) {
		display_start();
	}
	if (sp.svc == NULL) {
		return;
	}
	if (due(T_BEAT)) {
		begin_exit(EXIT_TIMEOUT, 0);
	}
	if (due(T_EXIT)) {
		display_exit();
		return;
	}
	if (due(T_CLEAR) && sp.ui == UI_MAIN) {
		lines_clear();
	}
	if (due(T_LOAD) && sp.ui == UI_LOADING) {
		/* 0x5cf722: the main page, or the choice again while the app has not started */
		if (state_of(sp.svc)->session) {
			cv_main_enter();
		} else {
			cv_pick_send();
			arm(T_LOAD, CV_LOAD_MS);
		}
	}
	if (due(T_SELECT) && sp.ui == UI_MAIN && cv.selected) {
		/* the left touch bar moved the selection: its time starts again */
		sel = hub_selected(SID_CONVERSATE, C_LIST);
		if (sel >= 0 && sel != cv.sel) {
			cv.sel = sel;
			arm(T_SELECT, CV_SELECT_MS);
		} else {
			cv_unselect();
		}
	}
	if (due(T_CUE) && sp.ui == UI_CUE) {
		if (--cv.card_left == 0) {
			cv_cue_close(true, false);
		} else {
			cv_countdown_show();
			arm(T_CUE, CV_CUE_MS);
		}
	}
}

/*
 * The page's events and the time-outs. A page that went without us (replaced by another
 * app's, closed by the system) is the display's exit. The timer is set for the next time-out.
 */
static void speech_tick(struct ble_context *ctx)
{
	uint32_t now, next = UINT32_MAX;
	struct hub_event e;

	while (k_msgq_get(&sp_events, &e, K_NO_WAIT) == 0) {
		if (sp.svc == NULL || e.owner != sp.svc->sid) {
			continue;
		}
		switch (hub_question_event(e.owner, &e)) {
		case HUB_Q_YES:
			begin_exit(EXIT_USER, 0);
			continue;
		case HUB_Q_NO:
		case HUB_Q_TAKEN:
			continue;
		default:
			break;
		}
		if (e.type == HUB_EVT_CLICK || e.type == HUB_EVT_DOUBLE_CLICK) {
			input(&e);
		} else {
			display_exit();
		}
	}
	timers();
	now = k_uptime_get_32();
	for (int t = 0; t < T_COUNT; t++) {
		if (sp.armed & BIT(t)) {
			next = MIN(next, (uint32_t)MAX((int32_t)(sp.at[t] - now), 1));
		}
	}
	if (next != UINT32_MAX) {
		k_timer_start(&sp_timer, K_MSEC(next), K_NO_WAIT);
	}
}

/* The Translate or Conversate entry of the glasses' menu, or a long-press shortcut
 * (ui/sys_pages.c, ui/screen_task.c; menu_inject_event 0x460698: AsyncRequestDisplayStartUp
 * (5, 500), "Translate is already running" when it is): the page comes up without a session,
 * and asks the app for one. Without the phone nothing starts. */
static void speech_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	const struct speech_svc *d = NULL;

	if (len >= 2 && pkt[1] == (REPORT_EVENT_MENU_START | SID_TRANSLATE)) {
		d = SVC_TRANSLATE;
	} else if (len >= 2 && pkt[1] == (REPORT_EVENT_MENU_START | SID_CONVERSATE)) {
		/* Conversate's menu page, the app asked for its prep notes (0x5e3378) */
		d = SVC_CONVERSATE;
	}
	if (d != NULL && link_active() && ui_of(d) == UI_CLOSED && sp.start == NULL) {
		start_request(d);
	}
}

G2_SERVICE_DEFINE(translate, .sid = SID_TRANSLATE, .handle = handle_speech, .event = speech_event,
		  .tick = speech_tick);
G2_SERVICE_DEFINE(transcribe, .sid = SID_TRANSCRIBE, .handle = handle_speech);
G2_SERVICE_DEFINE(conversate, .sid = SID_CONVERSATE, .handle = handle_speech,
		  .event = speech_event);
