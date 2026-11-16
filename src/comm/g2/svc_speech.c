/*
 * Phone protocol: the live-speech apps Translate (0x05), Transcribe (0x0A) and Conversate
 * (0x0B), as a G2 serves and shows them (firmware 2.3.2.14: translate.c, translate_fsm.c,
 * translate_ui.c, translate_data.c; conversate.c, conversate_pb_msg_handler.c,
 * conversate_ui*.c, conversate_timer_mgr.c), on hub pages (ui/hub/hub.h). The addresses
 * below are that firmware's.
 *
 * Every message is {1 commandId, 2 magicRandom, <field>: sub-message}, and every request is
 * answered with the module's command response (162, the request's magic, {1 errorCode}):
 *  - a request that does not fit the G2's message descriptor does not decode: refused;
 *  - the magic of the request before it, less than 3 s later: the app's repeat, answered
 *    with success and not carried out (0x602d88, 0x5de094);
 *  - else success or the refusal code of what the request did (Translate_common_data_handler
 *    0x625848, Conversate_common_data_handler 0x5db8e6).
 * The app opens a session (command 1, control cmd 1) and may ask for the glasses' microphone
 * in it (useAudio); the page starts 500 ms later unless the glasses are in silent mode. The
 * app streams the speech line by line, keeps the session alive with any request (its
 * heartbeat, 255) and closes it (control cmd 2). A page that hears nothing for the service's
 * time-out shows a notice for 5 s and exits. Every exit of a page whose session the app has
 * not closed is reported with the status notice (161, {1: cmd 2 CLOSE}); the app's own open
 * and close are not. What the glasses send has the magic of the last request plus one.
 *
 * Translate (translate_data_recv_handler 0x62540a): the language pair beside the listening
 * mark, the translation's last lines at the bottom; a click adds the source text above it and
 * reports the mode (163); the lines are cleared 10 s after the last result. The glasses' menu
 * over it has "Translate from" with the app's languages (164, answered with 165). Transcribe
 * has no handler in the G2 firmware: it is served as the app defines it, on Translate's first
 * view. Conversate (conversate_data_recv_handler 0x5dbf50) adds the prep-note list the
 * session can be begun from, the loading page, the AI cues (buttons on the main page, each
 * opened as a card by itself or by the user and reported with tag tracking, 163, when the card
 * closes), the prepared note's page, and in the menu "Translation" (166 / 167), "Interface"
 * (164 / 165) and "End session" (168).
 *
 * A double click opens the G2's close question (ui/hub/hub_question.h, a system page over the
 * app's; its YES is EXIT_USER of begin_exit()). Started on the glasses (speech_menu_start():
 * the menu's entry, a pad's shortcut) the page asks the app for its session.
 *
 * Runs on the master (services_mirrored()); the hub replicates the page to the left lens.
 * Requests come on the BLE work thread; the page's events, the menu's picks and the time-outs
 * are handed to speech_tick() there, which is the only place that changes the state or sends.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "comm/g2/speech_art.h"
#include "comm/g2/svc_speech.h"
#include "drivers/mic/dmic.h"
#include "system/clock.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"
#include "util/date.h"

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
	/* TRANSLATE_OS_REQUEST_LANG_SWITCH, CONVERSATE_OS_REQUEST_INTERFACE_SWITCH, the glasses' */
	CMD_SWITCH_REQ = 164,
	/* TRANSLATE_APP_RESPONSE_LANG_SWITCH, CONVERSATE_APP_RESPONSE_INTERFACE_SWITCH */
	CMD_SWITCH_RSP = 165,
	CV_LANG_REQ = 166,     /* CONVERSATE_OS_REQUEST_LANG_SWITCH, the glasses' */
	CV_LANG_RSP = 167,     /* CONVERSATE_APP_RESPONSE_LANG_SWITCH */
	CV_END_REQ = 168,      /* CONVERSATE_OS_REQUEST_END_SESSION, the glasses' */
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

/* Translate: TranslateControl {3 useAudio, 5 langList, 6 srcKey, 7 dstKey}, modeSwitch = 6
 * {1 mode}, langSwitchReq = 9 {1 langKey}, langSwitchRsp = 10 {1 errorCode} */
#define TR_F_AUDIO    3
#define TR_F_SRC      6
#define TR_F_DST      7
#define TR_F_MODE     6
#define TR_F_LANG_REQ 9
#define TR_F_LANG_RSP 10

/* Conversate: ConversateDataPackage and ConversateControl fields */
/* ConversateControl.settings {1 aiCue, 2 transcribe, 3 autoPopEn, 4 useAudio, 5 cueDuration} */
#define CV_F_SETTINGS  2
#define CV_F_NOTE      3  /* ConversateControl.noteInfo {1 title, 2 totalPackets} */
#define CV_F_CUR_LANG  6  /* ConversateControl.curLangKey */
#define CV_F_LIST_REQ  4  /* prepNoteListRequest {} */
/* prepNoteList {1 list [{1 id, 2 title}], 2 selectId, 3 menuConfig {1 transcribe, 2 aiCue,
 * 3 langList, 4 curLangKey}} */
#define CV_F_LIST      5
#define CV_F_SELECT    6  /* prepNoteSelect {1 isSkip, 2 selectId} */
#define CV_F_TAG       7  /* tagData {1 tagType, 2 tagText, 3 tagTextExtend, 4 tagId} */
#define CV_F_TRACKING  12 /* tagTrackingData {1 tagId, 2 openType, 3 closeType, 4 ms} */
#define CV_F_PACKET    13 /* prepNotePacket {1 packetIndex, 2 text} */
#define CV_F_IFACE_REQ 14 /* interfaceSwitchReq {1 transcribe, 2 aiCue} */
#define CV_F_IFACE_RSP 15 /* interfaceSwitchRsp {1 errCode, 2 transcribe, 3 aiCue} */
#define CV_F_LANG_REQ  16 /* langSwitchReq {1 langKey} */
#define CV_F_LANG_RSP  17 /* langSwitchRsp {1 errCode} */
#define CV_F_END_REQ   18 /* endSessionReq {} */
#define F_LANG_LIST    5  /* TranslateControl.langList, ConversateControl.langList */

/* ---- what a G2 takes: the sizes of its nanopb message descriptors (pb_limit.h) ---- */

/* TranslateDataPackage (descriptor 0x7b3e08 in 2.3.0.24) */
static const struct pb_limit tr_limits[] = {
	{{3, 2}, PB_LIM_BYTES, 8},     /* ctrl.languagePair */
	{{3, 5}, PB_LIM_COUNT, 20},    /* ctrl.langList */
	{{3, 5, 1}, PB_LIM_BYTES, 8},  /* its key */
	{{3, 5, 2}, PB_LIM_BYTES, 32}, /* its text */
	{{3, 6}, PB_LIM_BYTES, 8},     /* ctrl.srcKey */
	{{3, 7}, PB_LIM_BYTES, 8},     /* ctrl.dstKey */
	{{4, 1}, PB_LIM_BYTES, 1024},  /* result.srcText */
	{{4, 2}, PB_LIM_BYTES, 1024},  /* result.dstText */
	{{4, 5}, PB_LIM_BYTES, 64},    /* result.speaker */
};

/* ConversateDataPackage (descriptor 0x7abbb8 in 2.3.0.24) */
static const struct pb_limit cv_limits[] = {
	{{3, 2}, PB_LIM_U8, UINT8_MAX}, /* ctrl.settings: five bytes */
	{{3, 3, 1}, PB_LIM_BYTES, 128}, /* ctrl.noteInfo.title */
	{{3, 5}, PB_LIM_COUNT, 20},     /* ctrl.langList */
	{{3, 5, 1}, PB_LIM_BYTES, 8},   /* its key */
	{{3, 5, 2}, PB_LIM_BYTES, 32},  /* its text */
	{{3, 6}, PB_LIM_BYTES, 8},      /* ctrl.curLangKey */
	{{5, 1}, PB_LIM_COUNT, 20},     /* prepNoteList.list */
	{{5, 1, 2}, PB_LIM_BYTES, 128}, /* its titles */
	{{7, 2}, PB_LIM_BYTES, 128},    /* tagData.tagText */
	{{7, 3}, PB_LIM_BYTES, 1024},   /* tagData.tagTextExtend */
	{{8, 1}, PB_LIM_BYTES, 1024},   /* transcribeData.transcribeText */
	{{13, 2}, PB_LIM_BYTES, 4000},  /* prepNotePacket.text */
};

/* ---- the services ---- */

struct speech_svc {
	uint8_t sid;
	uint8_t result_cmd; /* the command carrying a line */
	uint8_t result_field; /* its sub-message's field */
	uint8_t text_field; /* the line's text in it */
	uint8_t aux_field; /* Translate: the source text; Transcribe: the speaker (0: none) */
	uint8_t end_field; /* endFlag: 1 on the line's last update */
	uint8_t notify_field; /* the status notice's field */
	uint8_t resp_field; /* COMM_RESP's field */
	uint8_t timeout_s; /* the page exits without a request taken for this long */
	uint8_t clear_s; /* the lines are cleared this long after the last one (0: kept) */
	uint8_t fail; /* errorCode of a request that is refused */
	uint8_t nlimits;
	const struct pb_limit *limits;
	const char *saved; /* the end notice (NULL: the page closes without one) */
};

static const struct speech_svc svcs[] = {
	/* TRANSLATE_RESULT 2 {1 srcText, 2 dstText, 4 endFlag}; notify 5, resp 7; time-out
	 * 20 s (translate_heartbeat_check 0x62536c), the text refresh time-out 10 s (0x626c50),
	 * TRANSLATE_ERR_FAIL 1 */
	{SID_TRANSLATE, 2, 4, 2, 1, 4, 5, 7, 20, 10, 1, ARRAY_SIZE(tr_limits), tr_limits,
	 "Translation saved"},
	/* TRANSCRIBE_RESULT 2 {1 text, 3 endFlag, 4 speaker}; notify 5, resp 6; errors are
	 * eErrorCode (FAIL 7); the time-out is Translate's */
	{SID_TRANSCRIBE, 2, 4, 1, 4, 3, 5, 6, 20, 0, 7, 0, NULL, NULL},
	/* CONVERSATE_TRANSCRIBE_DATA 6 {1 transcribeText, 2 transcribeEndFlag}; statusNotify 9,
	 * commResp 10; time-out 60 s (conversate_heartbeat_check 0x5db848);
	 * CONVERSATE_ERR_FAIL 1 */
	{SID_CONVERSATE, 6, 8, 1, 0, 2, 9, 10, 60, 0, 1, ARRAY_SIZE(cv_limits), cv_limits,
	 "Conversation saved"},
};
#define SVC_TRANSLATE  (&svcs[0])
#define SVC_CONVERSATE (&svcs[2])

/* the G2's texts (English) */
#define TXT_LOST    "Connection lost. To continue please\nreconnect your glasses to the app."
#define TXT_NETWORK "Network error"
#define TXT_UNSUPPORTED                                                                            \
	"Unsupported language pair. To continue please\nchoose a supported language pair on App."
#define TXT_TR_WRONG    "Something went wrong, Translate closed."
#define TXT_TR_FROM     "Translate from"
#define TXT_CV_SWITCH   "Switch failed, Conversate closed."
#define TXT_CV_ENDED    "Session ended, \nclosing Conversate"
#define TXT_CV_START    "Starting Conversate"
#define TXT_CV_NOTE     "\nPrep notes: "
#define TXT_PREP_NOTES  "Prep notes"
#define TXT_SELECT_NOTE "Select Prep notes:"
#define TXT_SKIP        "Skip & Start"
#define TXT_CLOSE_IN    "Close in %us"

/* the app's error code in its close (TranslateErrorCode, ConversateErrorCode) and the notice
 * it ends with instead of the service's own (translate APP_EXIT 0x627174, conversate
 * 0x5dd2c8) */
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
/* an end notice (common_exit_prompt_show 0x5b5bb0): 250 ms in, held 750 or 5000, 250 ms
 * out; the app's close fades the page out first, 250 ms */
#define NOTICE_MS    1250
#define FADE_MS      250
#define NOTICE_LONG  5500
#define CV_LOAD_MS   2000 /* Conversate's loading page (0x5e0c7c) */
#define CV_SELECT_MS 5000 /* a selection without input */
#define CV_CUE_MS    1000 /* an auto-popped cue's countdown step (0x5e0f2c) */
#define MENU_MS      6600 /* a switch asked of the app in the menu: given up (0x626710, 0x5dd888) */

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

/* ---- the pages ---- */

enum speech_container {
	C_MARK = 1,  /* the listening / pause mark */
	C_TITLE,     /* Translate: the language pair; a notice; Conversate: a heading */
	C_AUX,       /* Translate: the source text; Conversate: the clock, a card's countdown */
	C_BODY,      /* the lines */
	C_CARD,      /* Conversate: the text of a cue's card or of the prepared note */
	C_FRAME,     /* ... the outline of the button in focus or of the card */
	C_THUMB,     /* ... the card's scroll bar */
	/* ... the buttons' labels: the top one ("Prep notes", "Skip & Start"), then the rows of
	 * the list that show; each one's icon is C_ICON_OF further */
	C_TOP,
	C_ROW,
};
#define C_ICON_OF 5

#define ROW_H      HUB_LINE_H /* a text line */
#define PITCH      28 /* lines of the speech and of the cards: line space 1 */
#define TEXT_CAP   512 /* bytes of lines kept and shown */
#define SRC_CAP    384 /* Translate: of the source text */
#define NOTICE_CAP 160
#define CARD_CAP   1024 /* a cue's tagTextExtend */
#define NOTE_CAP   4000 /* bytes of the prepared note kept (a G2: 14000) */
#define CUE_POOL   2400 /* bytes of cues kept */
#define CUES_MAX   20 /* cue buttons a G2 keeps (conversate_ui_tag_data_delete 0x5dcade) */
#define NOTES_MAX  20 /* prepNoteList.list */
#define NOTE_NAME  63 /* bytes of a title kept */
#define LANG_MAX   20 /* langList */

/* Translate's page (translate_ui_action_display_main_page 0x626bcc) */
#define TR_ROW_Y    166 /* the status row while the translation shows alone; 0 with the source */
#define TR_PAIR_X   36  /* the pair's label: 16 px right of the mark */
#define TR_GAP      12  /* between the source's box and the translation's */
#define TR_LINES    3   /* lines of the translation alone (its box: 84 px), */
#define TR_LINES_2  4   /* and of either text with the source shown (112 px) */

/* Conversate's pages (conversate_ui_main_page.c, _menu_page.c, _tag_page.c, _prep_note_page.c) */
#define CV_ROWS      4   /* rows of the cue list and of the note list */
#define CV_ROW_H     40  /* a button */
#define CV_ICON_X    13  /* its icon: border 1 and pad 12, */
#define CV_ICON_DY   8
#define CV_LABEL_X   45  /* its label 8 px right of the icon, */
#define CV_LABEL_DY  7
#define CV_LABEL_W   390 /* at most this wide: longer ends in dots */
#define CV_RADIUS    6   /* of a button's and a card's outline */
#define CV_ICON_DIM  3   /* an icon out of focus: image opacity 0x33 */
#define CV_STATUS_R  564 /* the status row's right edge (TOP_RIGHT -12, +8) */
#define CV_CARD_X    45  /* a cue card's title and body */
#define CV_CARD_Y    44  /* its body */
#define CV_CARD_W    510
#define CV_CARD_REST 51  /* the card's height less its body's */
#define CV_NOTE_X    13  /* the prepared note's body: 544 x 224 at (13, 51), 8 lines */
#define CV_NOTE_Y    51
#define CV_NOTE_W    544
#define CV_NOTE_H    224
#define CV_LIST_Y    100 /* the note list's rows; "Skip & Start" at y 60 */
#define CV_SKIP_Y    60

/* ---- state (BLE work thread) ---- */

/* the page of the service that is up: Conversate's states (conversate_ui_fsm_handler
 * 0x5dce08); Translate and Transcribe have CLOSED, MAIN ("RUNNING") and CLOSING */
enum ui_state {
	UI_CLOSED,
	UI_LOADING,
	UI_MAIN,
	UI_MENU, /* the prep-note list */
	UI_CUE, /* a cue's card */
	UI_NOTE, /* the prepared note */
	UI_CLOSING,
	UI_WAIT, /* Translate started on the glasses: black until the app opens it */
};

/* why a page leaves (the UI events MENU_EXIT with its value, APP_EXIT) */
enum exit_reason {
	EXIT_USER, /* the close question's YES */
	EXIT_TIMEOUT, /* nothing from the app for the service's time-out */
	EXIT_APP, /* the app's close, with its error code */
	EXIT_NO_PHONE, /* started on the glasses without the phone */
	EXIT_ENDED, /* Conversate: "End session" and the app has no note to offer */
};

enum timer {
	T_START, /* the page of sp.start comes up */
	T_BEAT, /* the service's time-out */
	T_EXIT, /* the end notice is over */
	T_CLEAR, /* the lines' time is over */
	T_LOAD, /* Conversate: the loading page */
	T_SELECT, /* Conversate: the selection */
	T_CUE, /* Conversate: the countdown's next second */
	T_MENU, /* a switch asked of the app in the menu */
	T_CLOCK, /* Conversate: the minute is over */
	T_COUNT
};

/* speech as it is shown: the finished lines, each ending in "\n", then the line being
 * spoken, which each update replaces */
struct lines {
	char *buf;
	uint16_t cap;
	uint16_t len;
	uint16_t keep; /* bytes of the finished lines: the current line's start */
	/* the last update ended its line. A G2 keeps this through a clear and from one session
	 * to the next (0x200786f9, 0x2007860c): the first line after them stands under an
	 * empty one */
	bool final;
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
	uint8_t mode; /* Translate: 1 the source text is shown too (the mode the app hears) */
	bool wide; /* ... and the page is laid out for it */
	uint8_t dlines; /* ... with a translation of this many lines (1..5) */
	bool paused; /* the app's PAUSE: the pause mark */
	bool covered; /* the glasses' menu or a notification lies over the page */
	bool stale; /* the page's containers wait for what covers them to go */
	uint16_t armed; /* BIT(enum timer) */
	char key[2][9]; /* Translate: srcKey, dstKey */
	uint32_t at[T_COUNT];
	struct svc_state st[ARRAY_SIZE(svcs)];
} sp;

/* the languages the app offers (translate_ui_lang_list_load 0x6264ee,
 * conversate_ui_lang_items_load 0x5dd3f2): the options of the menu's language entry */
static struct {
	uint8_t n;
	char key[LANG_MAX][9];
	char text[LANG_MAX][32];
	const char *names[LANG_MAX];
} langs;

/* the entries of the glasses' menu (ui/sys_menu.h) */
enum {
	ITEM_LANG = 1, /* "Translate from", "Translation": the languages */
	ITEM_IFACE,    /* Conversate's "Interface": two switches */
	ITEM_END,      /* ... "End session" */
};
enum {
	IFACE_TRANSCRIBE,
	IFACE_CUES,
};
static const char *const iface_names[] = {"Transcription", "AI cues"};
/* Translate (0x626ed0): the table at 0x200072ec */
static struct sys_menu_item tr_menu[] = {
	{.name = TXT_TR_FROM,
	 .options = langs.names,
	 .id = ITEM_LANG,
	 .checked = SYS_MENU_NONE,
	 .pending = SYS_MENU_NONE},
};
/* Conversate (0x5dd618): the table at 0x20000658, "End session" in the fifth row (+0x1d) */
static struct sys_menu_item cv_menu[] = {
	{.name = "Translation",
	 .options = langs.names,
	 .id = ITEM_LANG,
	 .checked = SYS_MENU_NONE,
	 .pending = SYS_MENU_NONE},
	{.name = "Interface",
	 .options = iface_names,
	 .option_count = ARRAY_SIZE(iface_names),
	 .id = ITEM_IFACE,
	 .pending = SYS_MENU_NONE,
	 .multi = 1},
	{.name = "End session", .id = ITEM_END, .pos = 5},
};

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
	uint32_t note_id[NOTES_MAX]; /* of the note list's entries, */
	char note_name[NOTES_MAX][NOTE_NAME + 1]; /* and their titles as far as a row shows */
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
	bool tags; /* the cue store is set up (START to the page's exit) */
	bool ai_cue; /* ConversateSettings */
	bool transcribe;
	bool auto_en; /* autoPopEn */
	bool auto_pop; /* ... and aiCue: a new cue's card comes up by itself */
	uint8_t cue_s; /* cueDuration, 0: by the cue's length */
	bool has_note; /* the main page has its "Prep notes" button */
	bool selected; /* a button of the main page is in focus */
	uint8_t view; /* rows of its cue list that show: 0, 1, CV_ROWS (0x5dc5bc) */
	int8_t cur; /* the button in focus: -1 the top one, else a row of the list */
	uint8_t top; /* the list's first row shown */
	uint8_t ncues;
	int8_t auto_last; /* the last cue that popped up by itself, -1: none yet */
	uint8_t nnotes; /* entries of the prep-note list */
	bool listed; /* the app's note list is in: its page shows */
	bool list_menu; /* ... and came with a menuConfig */
	bool ending; /* "End session" was picked: an empty list ends Conversate */
	bool pick_skip; /* what was chosen on the note list */
	uint32_t pick_id;
	uint8_t pick_row;
	uint32_t card_id; /* the cue whose card is up */
	uint32_t card_at; /* ms when it opened */
	uint8_t card_cue; /* its place in the pool */
	bool card_auto; /* it popped up by itself */
	uint8_t card_time; /* seconds of its countdown, and how many are left */
	uint8_t card_left;
	uint16_t card_top; /* first line of the card shown */
	uint16_t card_lines; /* lines of its text, and how many show */
	uint16_t card_rows;
	uint16_t clock_w; /* px of the clock as it was laid out */
} cv;

/* page events, in order, for speech_tick() */
K_MSGQ_DEFINE(sp_events, sizeof(struct hub_event), 8, 4);

/* what other threads ask of speech_tick(): starts on the glasses, a pick of the menu */
#define REQ_START(d) BIT((d) - svcs)
#define REQ_PICK     BIT(7)
static atomic_t sp_req;
static struct {
	uint8_t id;
	int8_t option;
} menu_picked;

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

/* a push of `cmd` with {1: v[0], 2: v[1], ...} in `field` (zeros left out), or with {1: key}
 * when there is one; its magic is the last request's plus one */
static void push(const struct speech_svc *d, uint32_t cmd, uint32_t field, const uint32_t *v, int n,
		 const char *key)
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
	if (key != NULL) {
		pb_put_bytes(&w, 1, key, strlen(key));
	}
	pb_sub_end(&w, mark);
	link_notify(d->sid, w.buf, w.len);
}

static void set_text(uint8_t id, const void *s, size_t n)
{
	hub_set_text(sp.svc->sid, id, s, n);
}

/* something lies over the page that its new containers would take away: the glasses' menu, a
 * notification, the close question. A G2 goes on drawing under them. */
static bool page_covered(void)
{
	return sp.covered || hub_question_up(sp.svc->sid);
}

/* ---- lines ---- */

/* no lines: a session's start, Translate's clear (0x6281b6, 0x5df0a4) */
static void lines_reset(struct lines *l)
{
	l->buf[0] = '\n';
	l->len = l->keep = l->final ? 1 : 0;
}

/*
 * The line being spoken becomes `s`; `final` ends it. As on a G2 (translate_data_update
 * 0x627ea4, conversate_transcribe_data_update 0x5def54: a ring of four) three finished lines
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
	l->final = final && n > 0;
	if (l->final) {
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

/* ---- the languages and the glasses' menu ---- */

/* the app's list (field `field` of m: {1 key, 2 text}), a text cut to 31 bytes; returns the
 * entry whose key is `cur`, SYS_MENU_NONE without one */
static uint8_t langs_load(const uint8_t *m, uint32_t len, uint32_t field, const char *cur)
{
	uint8_t at = SYS_MENU_NONE;
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *t;
	uint32_t tn, n;

	langs.n = 0;
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && langs.n < LANG_MAX) {
		if (f.num != field || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		pb_get_string(f.data, f.len, 1, langs.key[langs.n], sizeof(langs.key[0]));
		t = pb_get_bytes(f.data, f.len, 2, &tn);
		n = MIN(tn, sizeof(langs.text[0]) - 1);
		while (n > 0 && n < tn && (t[n] & 0xc0) == 0x80) {
			n--; /* not half a character */
		}
		memcpy(langs.text[langs.n], t, n);
		langs.text[langs.n][n] = '\0';
		langs.names[langs.n] = langs.text[langs.n];
		if (cur[0] != '\0' && strcmp(langs.key[langs.n], cur) == 0 && at == SYS_MENU_NONE) {
			at = langs.n;
		}
		langs.n++;
	}
	return at;
}

/* a pick of the menu (system work queue): speech_tick() carries it out */
static void menu_pick(uint8_t id, int option)
{
	menu_picked.id = id;
	menu_picked.option = (int8_t)option;
	atomic_or(&sp_req, REQ_PICK);
	link_kick();
}

/* no switch is asked of the app any more */
static void menu_settled(struct sys_menu_item *items, int n)
{
	for (int i = 0; i < n; i++) {
		items[i].pending = SYS_MENU_NONE;
	}
	disarm(BIT(T_MENU));
}

/* ---- pages ---- */

static void on_event(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
	case HUB_EVT_DOUBLE_CLICK:
	case HUB_EVT_SCROLL_TOP:
	case HUB_EVT_SCROLL_BOTTOM:
	case HUB_EVT_FOREGROUND_ENTER:
	case HUB_EVT_FOREGROUND_EXIT:
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
	case HUB_EVT_EXIT_NOTIFY:
		k_msgq_put(&sp_events, e, K_NO_WAIT);
		link_kick();
		break;
	default:
		break;
	}
}

/* The service's page becomes these containers; what lay over the old ones goes with them.
 * Conversate moves a focus of its own through its buttons and scrolls its cards: the slides
 * are its page's. */
static int page_show(const struct speech_svc *d, const struct hub_container_def *c, uint8_t n)
{
	sp.stale = false;
	if (hub_owner() == d->sid) {
		return hub_rebuild(d->sid, c, n);
	}
	sp.covered = false;
	return hub_open_containers(d->sid, c, n, d == SVC_CONVERSATE ? HUB_PF_SLIDES : 0,
				   on_event);
}

/* the service's entries in the glasses' menu, from now on (menu_set_custom 0x45e2ae) */
static void menu_set(const struct speech_svc *d, struct sys_menu_item *items, uint8_t n,
		     uint8_t flags)
{
	menu_settled(tr_menu, ARRAY_SIZE(tr_menu));
	menu_settled(cv_menu, ARRAY_SIZE(cv_menu));
	sys_menu_set_app_items(d->sid, n ? items : NULL, n, flags, n ? menu_pick : NULL);
}

/* a black page: Translate before the app opens it, Conversate before its note list is in */
static int blank_show(const struct speech_svc *d)
{
	static const struct hub_container_def c = {
		.kind = HUB_KIND_TEXT, .id = C_TITLE, .w = HUB_CANVAS_W, .h = ROW_H};

	return page_show(d, &c, 1);
}

/*
 * A text alone in the middle of the canvas: an end notice (common_exit_prompt_show 0x5b5bb0),
 * a label as wide as its longest line, or with `wrap` Conversate's loading text (0x5e0568),
 * one as wide as the canvas that wraps. LVGL puts the label's middle on the canvas's (half
 * the canvas less half the label, each rounded down) and each line in the label's middle.
 */
static int notice_show(const struct speech_svc *d, const char *s, size_t len, bool wrap)
{
	struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = C_TITLE,
		.flags = HUB_CF_CENTER | (wrap ? 0 : HUB_CF_NOWRAP),
		.w = HUB_CANVAS_W,
		.text = {s, len},
	};
	const char *p = s, *end = s + len, *nl;
	uint16_t lines = 1, rows;
	int width = 0, err;

	for (; p < end; p = nl + 1) {
		nl = memchr(p, '\n', end - p);
		width = MAX(width, hub_text_width(HUB_FONT_BG27, p, (nl ? nl : end) - p));
		if (nl == NULL) {
			break;
		}
		lines++;
	}
	if (!wrap && width < HUB_CANVAS_W) {
		c.x = HUB_CANVAS_W / 2 - width / 2;
		c.w = width;
	}
	for (int pass = 0;; pass++) {
		c.h = lines * HUB_LINE_H;
		c.y = HUB_CANVAS_H / 2 - c.h / 2;
		err = page_show(d, &c, 1);
		/* a label that wraps is as high as the lines it came to */
		if (err != 0 || !wrap || pass != 0 ||
		    hub_text_info(d->sid, C_TITLE, &lines, &rows) != 0 || lines == rows) {
			return err;
		}
		lines = MIN(lines, HUB_CANVAS_H / HUB_LINE_H);
	}
}

/* the listening or pause mark as a container at (x, y); px: SPEECH_MARK_LEN bytes for it */
static struct hub_container_def mark_def(uint8_t *px, uint16_t x, uint16_t y, uint8_t level,
					 bool paused)
{
	speech_art_mark(px, paused, level);
	return (struct hub_container_def){
		.kind = HUB_KIND_IMAGE,
		.id = C_MARK,
		.x = x,
		.y = y,
		.w = SPEECH_MARK_W,
		.h = SPEECH_MARK_W,
		.img_w = SPEECH_MARK_W,
		.img_h = SPEECH_MARK_W,
		.pixels = px,
	};
}

static struct hub_str str_of(const char *s, size_t len)
{
	return (struct hub_str){len ? s : NULL, len};
}

static void cv_reset(void)
{
	k_free(cv.store);
	k_free(cv.note);
	memset(&cv, 0, sizeof(cv));
}

/*
 * The page of the service that is up has gone, or goes now (a G2's display exit: Translate
 * 0x6259b4, Conversate 0x5dbc72, event 5): the microphone is released and, when the app has
 * not closed the session itself, it is told.
 */
static void display_exit(void)
{
	const struct speech_svc *d = sp.svc;
	struct svc_state *st = state_of(d);
	uint32_t close = CTRL_CLOSE;

	hub_close(d->sid);
	sys_menu_clear_app_items(d->sid);
	mic_release(d->sid);
	if (st->session) {
		push(d, CMD_NOTIFY, d->notify_field, &close, 1, NULL);
	}
	st->session = false;
	if (d == SVC_CONVERSATE) {
		cv_reset();
	}
	sp.svc = NULL;
	sp.ui = UI_CLOSED;
	sp.covered = false;
	disarm(~BIT(T_START));
}

/* The page leaves through its notice; Conversate's note list leaves at once unless the app
 * closes it (0x5dd0b4, 0x5dd2c8). */
static void begin_exit(enum exit_reason why, uint32_t code)
{
	const struct speech_svc *d = sp.svc;
	const char *s = d->saved;
	uint32_t ms = NOTICE_MS;

	/* no menu over the end notice */
	sys_menu_clear_app_items(d->sid);
	if (why == EXIT_TIMEOUT || why == EXIT_NO_PHONE) {
		s = sp.ui == UI_MENU ? NULL : TXT_LOST;
		ms = NOTICE_LONG;
	} else if (why == EXIT_ENDED) {
		s = TXT_CV_ENDED;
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
	if (s == NULL || notice_show(d, s, strlen(s), false) != 0) {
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
			push(other, CMD_NOTIFY, other->notify_field, &close, 1, NULL);
		}
	}
	sp.start = d;
	arm(T_START, START_MS);
}

/* ---- Translate, Transcribe: the lines' page ---- */

/*
 * The page as the state has it (0x626bcc; its boxes 0x625d10, 0x625e1c, 0x625fc6): the
 * status row, the listening mark (the pause mark after the app's PAUSE) and 16 px right of it
 * the language pair "src>dst" (Transcribe: the speaker), and the translation's last lines in a
 * box at the bottom that is as high as its text. Alone the box has three lines (84 px) under
 * the status row at y 166. With the source text (a click, 0x6272d4) it has four (112 px), the
 * status row is at the top and the source stands dimmed in a box of its own of up to four
 * lines that ends 12 px above the translation's box, wherever that begins: the page is laid
 * out anew when the translation's line count changes. Lines are 28 px apart (line space 1).
 * The pair's label is in the G1's font here (a G2: a font of 19 px), on the G2's base line
 * under the status row at y 166, as near to it as the canvas allows at the top.
 */
static int lines_layout(const struct speech_svc *d)
{
	uint8_t px[SPEECH_MARK_LEN];
	char pair[sizeof(sp.key) + 2];
	uint16_t lines = 0, rows, room = (sp.wide ? TR_LINES_2 : TR_LINES) * PITCH;
	uint16_t row_y = sp.wide ? 0 : TR_ROW_Y;
	int n = snprintf(pair, sizeof(pair), "%s>%s", sp.key[0], sp.key[1]);
	int err;

	if (sp.svc == d && page_covered()) {
		sp.stale = true;
		return 0;
	}
	for (;;) {
		/* the translation's box begins here: as high as its lines, at most its room */
		uint16_t top = HUB_CANVAS_H - MIN(sp.dlines * PITCH - 1, room);
		struct hub_container_def c[] = {
			mark_def(px, 0, row_y, 15, sp.paused),
			{.kind = HUB_KIND_TEXT,
			 .id = C_TITLE,
			 .flags = HUB_CF_NOWRAP,
			 .x = TR_PAIR_X,
			 .y = sp.wide ? 0 : TR_ROW_Y - 5,
			 .w = HUB_CANVAS_W - TR_PAIR_X,
			 .h = ROW_H,
			 .cap = 64,
			 .text = d == SVC_TRANSLATE ? str_of(pair, n) : str_of(src.buf, src.len)},
			{.kind = HUB_KIND_TEXT,
			 .id = C_BODY,
			 .flags = HUB_CF_TAIL | HUB_CF_BOTTOM,
			 .line_space = PITCH - HUB_LINE_H,
			 .y = HUB_CANVAS_H - room,
			 .w = HUB_CANVAS_W,
			 .h = room,
			 .cap = TEXT_CAP,
			 .text = str_of(text.buf, lines_shown(&text))},
			{.kind = HUB_KIND_TEXT,
			 .id = C_AUX,
			 .flags = HUB_CF_TAIL | HUB_CF_BOTTOM | HUB_CF_DIM,
			 .line_space = PITCH - HUB_LINE_H,
			 .y = top - TR_GAP - room,
			 .w = HUB_CANVAS_W,
			 .h = room,
			 .cap = SRC_CAP,
			 .text = str_of(src.buf, lines_shown(&src))},
		};

		err = page_show(d, c, sp.wide ? ARRAY_SIZE(c) : ARRAY_SIZE(c) - 1);
		if (err != 0 || !sp.wide || hub_text_info(d->sid, C_BODY, &lines, &rows) != 0 ||
		    CLAMP(lines, 1, TR_LINES_2 + 1) == sp.dlines) {
			return err;
		}
		sp.dlines = CLAMP(lines, 1, TR_LINES_2 + 1);
	}
}

/* the page is laid out for another count of the translation's lines when it has one */
static void lines_reflow(const struct speech_svc *d)
{
	uint16_t lines = 0, rows;

	if (sp.wide && hub_text_info(d->sid, C_BODY, &lines, &rows) == 0 &&
	    CLAMP(lines, 1, TR_LINES_2 + 1) != sp.dlines) {
		lines_layout(d);
	}
}

/* the lines' page of a session that begins: no lines (translate_action_app_open 0x627932
 * clears them), the translation alone, whatever the mode was */
static int lines_page_show(const struct speech_svc *d)
{
	lines_reset(&text);
	lines_reset(&src);
	if (d != SVC_TRANSLATE) {
		src.len = 0;
	}
	sp.wide = false;
	sp.paused = false;
	sp.dlines = 1;
	/* "Translate from", when the app named its languages (0x626ed0) */
	tr_menu[0].option_count = langs.n;
	menu_set(d, tr_menu, d == SVC_TRANSLATE && langs.n != 0 ? ARRAY_SIZE(tr_menu) : 0, 0);
	return lines_layout(d);
}

static void lines_clear(void)
{
	lines_reset(&text);
	lines_reset(&src);
	set_text(C_BODY, NULL, 0);
	set_text(C_AUX, NULL, 0);
	lines_reflow(sp.svc);
}

/* the app's PAUSE and RESUME (0x627514, 0x6275d0): the pause mark in the listening mark's
 * place */
static void mark_update(bool paused)
{
	uint8_t px[SPEECH_MARK_LEN];
	uint8_t sid = sp.svc->sid;

	sp.paused = paused;
	speech_art_mark(px, paused, 15);
	if (hub_image_begin(sid, C_MARK, SPEECH_MARK_W, SPEECH_MARK_W) == 0) {
		hub_image_data(sid, C_MARK, 0, px, sizeof(px));
		hub_image_end(sid, C_MARK);
	}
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

/* a cue is kept, the oldest going when there is no room (a G2 keeps CUES_MAX buttons) */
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
	while (cv.ncues >= CUES_MAX || s->cue_len + need > sizeof(s->cues)) {
		cut = (uint8_t *)cue_at(1) - s->cues;
		memmove(s->cues, s->cues + cut, s->cue_len - cut);
		s->cue_len -= cut;
		cv.ncues--;
		cv.auto_last = MAX(cv.auto_last - 1, -1);
		cv.card_cue = MAX(cv.card_cue, 1) - 1;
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

/* "%02d:%02d", with " AM" / " PM" after an hour of 1..12 in the 12-hour setting (0x5df796) */
static size_t clock_text(char *out, size_t size)
{
	struct bp_date d = {0};

	timestamp_to_date(get_date(), &d);
	arm(T_CLOCK, (60 - d.second % 60) * 1000);
	if (get_dashboard_state()->dashboard_ts->time_disp_mode != 1) {
		return snprintf(out, size, "%02d:%02d", d.hour, d.minute);
	}
	return snprintf(out, size, "%02d:%02d %s", d.hour % 12 == 0 ? 12 : d.hour % 12, d.minute,
			d.hour < 12 ? "AM" : "PM");
}

/* a page of Conversate while it is put together */
#define CV_PAGE_ICONS (1 + CV_ROWS)
#define CV_PAGE_TEXT  (CV_PAGE_ICONS * (128 + 4)) /* the buttons' labels: a title and its dots */
struct cv_page {
	/* the main page has most: the mark, the clock, five buttons, an outline, the lines */
	struct hub_container_def c[2 + 2 * CV_PAGE_ICONS + 2];
	uint8_t n;
	uint8_t icons;
	uint16_t text; /* bytes of the labels' texts so far */
	/* the icons' pixels, after them the mark's and the labels' texts, from the kernel heap;
	 * NULL: no picture is drawn and a label is the hub's to cut */
	uint8_t *px;
};
#define CV_PAGE_MARK (CV_PAGE_ICONS * SPEECH_ICON_LEN)
#define CV_PAGE_TXT  (CV_PAGE_MARK + SPEECH_MARK_LEN)

static void cv_page_begin(struct cv_page *p)
{
	p->n = 0;
	p->icons = 0;
	p->text = 0;
	p->px = k_malloc(CV_PAGE_TXT + CV_PAGE_TEXT);
}

static int cv_page_end(struct cv_page *p)
{
	int err = page_show(SVC_CONVERSATE, p->c, p->n);

	k_free(p->px);
	return err;
}

/*
 * A label of one line that is at most `max` px wide and ends in dots when its text is wider
 * (LVGL's LV_LABEL_LONG_DOT on a label with a largest width: a button's label, a card's
 * headline). A control character is a blank. A text wider than max is the first line of the
 * text wrapped at max (after a break character, or where it is full), with "..." from the
 * letter on that line that the dots' room at the label's end starts in, or in the place of the
 * line's last letter when it ends before that (so the G2's "...far too long for it..."). The
 * label goes to the page as container `id` at (x, y), one with dots a pixel higher; returns
 * its width in px: of that line as it was before the dots.
 */
static int label_put(struct cv_page *p, uint8_t id, uint16_t x, uint16_t y, int max, uint8_t level,
		     const char *s, size_t n)
{
	size_t line = 0, full = 0, cut = 0, next, len = n;
	char *out;
	int width = MIN(hub_text_width(HUB_FONT_BG27, s, n), max), room;

	p->c[p->n] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = id,
		.flags = HUB_CF_DOTS,
		.level = level,
		.x = x,
		.y = y,
		.w = max,
		.h = ROW_H,
		.text = str_of(s, n),
	};
	if (p->px == NULL || p->text + n + 3 > CV_PAGE_TEXT) {
		p->n++;
		return width;
	}
	out = (char *)p->px + CV_PAGE_TXT + p->text;
	for (size_t i = 0; i < n; i++) {
		out[i] = (uint8_t)s[i] < 0x20 ? ' ' : s[i];
	}
	if (hub_text_width(HUB_FONT_BG27, out, n) > max) {
		room = max - hub_text_width(HUB_FONT_BG27, "...", 3);
		for (size_t i = 0; i < n; i = next) {
			for (next = i + 1; next < n && (out[next] & 0xc0) == 0x80; next++) {
			}
			if (hub_text_width(HUB_FONT_BG27, out, next) > max) {
				break;
			}
			full = next;
			/* LVGL's break characters (lv_text_is_break_char) */
			if (strchr(" ,.;:-_)]}", out[i]) != NULL) {
				line = next;
			}
			/* the last letter that begins before the dots' room, a blank at the
			 * line's end apart */
			if (out[i] != ' ' && hub_text_width(HUB_FONT_BG27, out, i) <= room) {
				cut = i;
			}
		}
		line = line != 0 ? line : full;
		width = hub_text_width(HUB_FONT_BG27, out, line);
		while (cut >= line && cut > 0) {
			/* a letter of the next line: back to this line's last */
			do {
				cut--;
			} while (cut > 0 && ((out[cut] & 0xc0) == 0x80 || out[cut] == ' '));
		}
		memcpy(&out[cut], "...", 3);
		len = cut + 3;
		/* such a label is a pixel higher (28, its largest height) and stands in the
		 * middle of its row as that: a pixel further up */
		p->c[p->n].y--;
	}
	p->c[p->n].flags = HUB_CF_NOWRAP;
	p->c[p->n++].text = str_of(out, len);
	p->text += len;
	return width;
}

static void icon_put(struct cv_page *p, uint8_t id, uint16_t x, uint16_t y, enum speech_icon icon,
		     uint8_t level)
{
	uint8_t *px;

	if (p->px == NULL || p->icons >= CV_PAGE_ICONS) {
		return;
	}
	px = p->px + p->icons++ * SPEECH_ICON_LEN;
	speech_art_icon(px, icon, level);
	p->c[p->n++] = (struct hub_container_def){
		.kind = HUB_KIND_IMAGE,
		.id = id,
		.x = x,
		.y = y,
		.w = SPEECH_ICON_W,
		.h = SPEECH_ICON_W,
		.img_w = SPEECH_ICON_W,
		.img_h = SPEECH_ICON_W,
		.pixels = px,
	};
}

/*
 * A button (conversate_ui_button_create 0x5dc830): a row of 40 px with its icon and, 8 px
 * right of it, its label, which ends in dots when it is wider than 390 px. Out of focus the
 * label is at 0x444444 and the icon at a fifth; in focus both are white inside an outline of
 * 1 px that is as wide as the label asks (radius 6).
 */
static void button_put(struct cv_page *p, uint8_t id, uint16_t y, enum speech_icon icon,
		       const char *s, size_t len, bool focus)
{
	int w;

	icon_put(p, id + C_ICON_OF, CV_ICON_X, y + CV_ICON_DY, icon, focus ? 15 : CV_ICON_DIM);
	w = label_put(p, id, CV_LABEL_X, y + CV_LABEL_DY, CV_LABEL_W, focus ? 15 : HUB_LEVEL_DIM, s,
		      len);
	if (focus) {
		p->c[p->n++] = (struct hub_container_def){
			.kind = HUB_KIND_TEXT,
			.id = C_FRAME,
			.border_width = 1,
			.border_color = 15,
			.border_radius = CV_RADIUS,
			.y = y,
			.w = CV_LABEL_X + w + CV_ICON_X,
			.h = CV_ROW_H,
		};
	}
}

/* the transcript's last three lines at the bottom, in a box as high as its text (0x5e0200),
 * while the transcription shows */
static void transcript_put(struct cv_page *p)
{
	if (!cv.transcribe) {
		return;
	}
	p->c[p->n++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_BODY,
		.flags = HUB_CF_TAIL | HUB_CF_BOTTOM,
		.line_space = PITCH - HUB_LINE_H,
		.y = HUB_CANVAS_H - TR_LINES * PITCH,
		.w = HUB_CANVAS_W,
		.h = TR_LINES * PITCH,
		.cap = TEXT_CAP,
		.text = str_of(text.buf, lines_shown(&text)),
	};
}

/* a list's window follows the focus so that the row before and the row after it stay in view
 * where the list has them (list_anim's scroll, 0x5b4...: rows of 40 px, four in view) */
static void list_follow(int to, int n)
{
	if (to < 0) {
		return;
	}
	if (to - cv.top < 2) {
		cv.top = MIN(cv.top, MAX(to - 1, 0));
	} else {
		cv.top = MAX(cv.top, MIN(to + 1, n - 1) - (CV_ROWS - 1));
	}
}

/*
 * The main page (conversate_ui_action_display_main_page 0x5e0200): at the top right the
 * status row, the listening mark at a fifth and the clock at 0x444444; at the top left the
 * "Prep notes" button of a session with a note; under it the cue list, newest first, of which
 * no row shows at rest, one for a new cue and four while the user moves through the buttons
 * (conversate_ui_list_view_mode_set 0x5dc5bc); the transcript at the bottom.
 */
static int cv_main_draw(void)
{
	struct cv_page p;
	char clock[12];
	size_t n = clock_text(clock, sizeof(clock));
	uint16_t y = 0;
	int rows = cv.ai_cue ? MIN(cv.view, cv.ncues - cv.top) : 0;

	cv_page_begin(&p);
	cv.clock_w = hub_text_width(HUB_FONT_BG27, clock, n);
	if (p.px != NULL) {
		p.c[p.n++] = mark_def(p.px + CV_PAGE_MARK,
				      CV_STATUS_R - cv.clock_w - 28, 12, CV_ICON_DIM, false);
	}
	p.c[p.n++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_AUX,
		.flags = HUB_CF_NOWRAP,
		.level = HUB_LEVEL_DIM,
		.x = CV_STATUS_R - cv.clock_w,
		.y = 9,
		.w = cv.clock_w,
		.h = ROW_H,
		.cap = sizeof(clock),
		.text = str_of(clock, n),
	};
	if (cv.has_note) {
		button_put(&p, C_TOP, 0, SPEECH_ICON_NOTE, TXT_PREP_NOTES, strlen(TXT_PREP_NOTES),
			   cv.selected && cv.cur < 0);
		y = CV_ROW_H;
	}
	for (int k = 0; k < rows; k++) {
		const struct cue *q = cue_at(cv.ncues - 1 - (cv.top + k));

		button_put(&p, C_ROW + k, y + k * CV_ROW_H, SPEECH_ICON_CUE + q->type - 1, q->text,
			   q->title_len, cv.selected && cv.cur == cv.top + k);
	}
	transcript_put(&p);
	return cv_page_end(&p);
}

/*
 * The prep-note list (0x5e3494): its heading, "Skip & Start" and four rows of the app's
 * notes, the button in focus outlined. Black until the app's list is in.
 */
static int cv_menu_draw(void)
{
	struct cv_page p;

	if (!cv.listed || cv.store == NULL) {
		return blank_show(SVC_CONVERSATE);
	}
	cv_page_begin(&p);
	p.c[p.n++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_TITLE,
		.flags = HUB_CF_NOWRAP,
		.x = 12,
		.w = HUB_CANVAS_W - 12,
		.h = ROW_H,
		.text = HUB_S(TXT_SELECT_NOTE),
	};
	button_put(&p, C_TOP, CV_SKIP_Y, SPEECH_ICON_SKIP, TXT_SKIP, strlen(TXT_SKIP), cv.cur < 0);
	for (int k = 0; k < MIN(CV_ROWS, cv.nnotes - cv.top); k++) {
		const char *name = cv.store->note_name[cv.top + k];

		button_put(&p, C_ROW + k, CV_LIST_Y + k * CV_ROW_H, SPEECH_ICON_NOTE, name,
			   strlen(name), cv.cur == cv.top + k);
	}
	return cv_page_end(&p);
}

/* a card's outline and, for a text higher than its box, the scroll bar: put over the page
 * once the text's lines are known, and anew when it scrolls */
static void card_extras(bool again)
{
	bool note = sp.ui == UI_NOTE;
	int box = cv.card_rows * PITCH, all = cv.card_lines * PITCH, len, at;
	struct hub_container_def c[2] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_FRAME,
		 .border_width = 1,
		 .border_color = 15,
		 .border_radius = CV_RADIUS,
		 .w = HUB_CANVAS_W,
		 .h = note ? HUB_CANVAS_H
			   : CV_CARD_REST + MIN(MAX(cv.card_lines, 1) * PITCH - 1, box)},
	};
	bool bar = cv.card_lines > cv.card_rows;

	if (again && hub_trim(SVC_CONVERSATE->sid, 1 + bar) != 0) {
		return;
	}
	if (bar && note) {
		/* the note's thumb (0x5e4834): 2 px of white at x 565, as long as the box's
		 * share of the text, at least a line */
		len = CLAMP(box * box / all, PITCH, box);
		at = (box - len) * cv.card_top / (cv.card_lines - cv.card_rows);
		c[1] = (struct hub_container_def){
			.kind = HUB_KIND_TEXT,
			.id = C_THUMB,
			.border_width = 1,
			.border_color = 15,
			.x = 565,
			.y = CV_NOTE_Y + at,
			.w = 2,
			.h = len,
		};
	} else if (bar) {
		/* a cue's body has LVGL's own scroll bar: 4 px at a fifth, 6 px inside the
		 * body's right, top and bottom edges, as long as the box's share of the text */
		len = MAX((box - 12) * box / (all - 1), 10);
		at = (box - 12 - len) * cv.card_top / (cv.card_lines - cv.card_rows);
		c[1] = (struct hub_container_def){
			.kind = HUB_KIND_TEXT,
			.id = C_THUMB,
			.border_width = 2,
			.border_color = CV_ICON_DIM,
			.border_radius = 2,
			.x = CV_CARD_X + 522 - 6 - 4,
			.y = CV_CARD_Y + 6 + at,
			.w = 4,
			.h = len,
		};
	}
	hub_append(SVC_CONVERSATE->sid, c, 1 + bar);
}

/* a card's page is up: its text's lines, the view at its first one, the outline */
static int card_end(struct cv_page *p)
{
	int err = cv_page_end(p);

	cv.card_lines = 0;
	cv.card_rows = 1;
	if (err == 0) {
		hub_text_info(SVC_CONVERSATE->sid, C_CARD, &cv.card_lines, &cv.card_rows);
		cv.card_top = MIN(cv.card_top, MAX(cv.card_lines, cv.card_rows) - cv.card_rows);
		hub_scroll(SVC_CONVERSATE->sid, C_CARD, cv.card_top);
		card_extras(false);
	}
	return err;
}

/*
 * A cue's card (0x5e3aa8): an outline over the whole width from the top, as high as its text
 * asks; in it the cue's icon, its headline (dots after 510 px, after 400 beside a countdown),
 * right of it "Close in Ns" while a card that popped up by itself counts down, and from y 44
 * the body in lines of 510 px: five of them above the transcript, eight when the
 * transcription is off. The transcript goes on under the card.
 */
static int cv_cue_draw(void)
{
	const struct cue *q = cue_at(cv.card_cue);
	struct cv_page p;
	char count[24];
	int n = snprintf(count, sizeof(count), TXT_CLOSE_IN, cv.card_left);

	cv_page_begin(&p);
	icon_put(&p, C_TOP + C_ICON_OF, CV_ICON_X, 9, SPEECH_ICON_CUE + q->type - 1, 15);
	label_put(&p, C_TITLE, CV_CARD_X, 7, cv.card_auto ? 400 : CV_CARD_W, 15, q->text,
		  q->title_len);
	if (cv.card_auto) {
		p.c[p.n++] = (struct hub_container_def){
			.kind = HUB_KIND_TEXT,
			.id = C_AUX,
			.flags = HUB_CF_RIGHT | HUB_CF_NOWRAP,
			.x = 555 - 110,
			.y = 7,
			.w = 110,
			.h = ROW_H,
			.cap = sizeof(count),
			.text = str_of(count, n),
		};
	}
	p.c[p.n++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_CARD,
		.line_space = PITCH - HUB_LINE_H,
		.x = CV_CARD_X,
		.y = CV_CARD_Y,
		.w = CV_CARD_W,
		.h = (cv.transcribe ? 5 : 8) * PITCH,
		.text = str_of(q->text + q->title_len, q->ext_len),
	};
	transcript_put(&p);
	return card_end(&p);
}

/*
 * The prepared note's page (0x5e4c9c): an outline round the whole canvas, the note's icon and
 * "Prep notes" at its top, the text in eight lines of 544 px from y 51 and its thumb at the
 * right. The text shows once all its packets are in; the transcript is not shown under it.
 */
static int cv_note_draw(void)
{
	struct cv_page p;
	bool whole = cv.note != NULL && cv.note_got >= cv.note_total;

	cv_page_begin(&p);
	icon_put(&p, C_TOP + C_ICON_OF, CV_ICON_X, 9, SPEECH_ICON_NOTE, 15);
	p.c[p.n++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_TITLE,
		.flags = HUB_CF_DOTS,
		.x = CV_CARD_X,
		.y = 7,
		.w = 486,
		.h = ROW_H,
		.text = HUB_S(TXT_PREP_NOTES),
	};
	p.c[p.n++] = (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = C_CARD,
		.line_space = PITCH - HUB_LINE_H,
		.x = CV_NOTE_X,
		.y = CV_NOTE_Y,
		.w = CV_NOTE_W,
		.h = CV_NOTE_H,
		.text = str_of(cv.note, whole ? cv.note_len : 0),
	};
	return card_end(&p);
}

/* Conversate's page as the state has it. Under the glasses' menu, a notification or the
 * close question it waits: its new containers would take them away. */
static void cv_draw(void)
{
	if (page_covered()) {
		sp.stale = true;
		return;
	}
	switch (sp.ui) {
	case UI_MENU:
		cv_menu_draw();
		break;
	case UI_MAIN:
		cv_main_draw();
		break;
	case UI_CUE:
		cv_cue_draw();
		break;
	case UI_NOTE:
		cv_note_draw();
		break;
	default:
		break;
	}
}

/* the main page at rest: no button in focus, no row of the cue list shows (0x5e0104) */
static void cv_rest(void)
{
	cv.selected = false;
	cv.view = 0;
	cv.top = 0;
	cv.cur = cv.has_note ? -1 : 0;
	disarm(BIT(T_SELECT));
}

/* the main page as the state has it; a focus lasts CV_SELECT_MS without input */
static void cv_main_show(void)
{
	sp.ui = UI_MAIN;
	disarm(BIT(T_CUE) | BIT(T_LOAD));
	cv_draw();
	if (cv.selected) {
		arm(T_SELECT, CV_SELECT_MS);
	}
}

/* the countdown of a card that popped up by itself */
static void cv_countdown_show(void)
{
	char s[24];
	int n = snprintf(s, sizeof(s), TXT_CLOSE_IN, cv.card_left);

	/* not into the containers of a page that waits to be replaced */
	if (!sp.stale) {
		set_text(C_AUX, s, n);
	}
}

/*
 * A cue's card comes up. One that pops up by itself stays cueDuration seconds or, without
 * one, 3 s for a body of one line, 2 s more for each further line, at most 11 s
 * (conversate_calculate_auto_duration_by_label 0x5e38c2).
 */
static void cv_cue_show(uint8_t i, bool automatic)
{
	const struct cue *q = cue_at(i);

	sp.ui = UI_CUE;
	disarm(BIT(T_SELECT));
	cv.card_cue = i;
	cv.card_id = q->id;
	cv.card_at = k_uptime_get_32();
	cv.card_auto = automatic;
	cv.card_top = 0;
	cv.card_left = cv.card_time = cv.cue_s;
	cv_cue_draw();
	if (automatic) {
		if (cv.card_time == 0) {
			cv.card_time = 1 + 2 * CLAMP(cv.card_lines, 1, 5);
		}
		cv.card_left = cv.card_time;
		cv_countdown_show();
		arm(T_CUE, CV_CUE_MS);
	}
}

/* the next cue that waits to pop up, if the main page is at rest (conversate_tag_auto_pop_check
 * 0x5e1c30, conversate_tag_get_data_by_auto_disp_node_prev 0x5e1da4) */
static void cv_auto_pop(void)
{
	if (sp.ui == UI_MAIN && !cv.selected && cv.auto_pop && cv.ncues > 0 &&
	    cv.auto_last != cv.ncues - 1 && !page_covered()) {
		cv.auto_last = cv.auto_last < 0 ? cv.ncues - 1 : cv.auto_last + 1;
		cv_cue_show(cv.auto_last, true);
	}
}

/*
 * The card closes (conversate_ui_action_tag_to_main_page 0x5e41ec) and the app hears how the
 * cue was seen: openType 1 it popped up by itself, closeType 1 its time was over. A double
 * click also drops the cues that wait to pop up.
 */
static void cv_cue_close(bool timed, bool dropped)
{
	uint32_t v[4] = {cv.card_id, cv.card_auto, timed, k_uptime_get_32() - cv.card_at};

	if (dropped) {
		cv.auto_last = cv.ncues - 1;
	}
	push(SVC_CONVERSATE, CV_TAG_TRACKING, CV_F_TRACKING, v, ARRAY_SIZE(v), NULL);
	cv_main_show();
	cv_auto_pop();
}

/* the prepared note's page */
static void cv_note_show(void)
{
	sp.ui = UI_NOTE;
	disarm(BIT(T_SELECT));
	cv.card_top = 0;
	cv_draw();
}

/* A slide on a card: its text moves by a box less one line, not beyond its ends (a G2 moves
 * it by the slide's length, to whole lines: 0x5e3948, 0x5e4af2). */
static void cv_card_slide(int step)
{
	int last = MAX(cv.card_lines, cv.card_rows) - cv.card_rows;
	int to = CLAMP(cv.card_top + step * MAX(cv.card_rows - 1, 1), 0, last);

	if (to != cv.card_top && !page_covered()) {
		cv.card_top = to;
		hub_scroll(SVC_CONVERSATE->sid, C_CARD, to);
		if (last > 0) {
			card_extras(true);
		}
	}
}

/* the focus is dropped, and with it the cues that wait to pop up (0x5e0104) */
static void cv_unselect(void)
{
	cv_rest();
	cv.auto_last = cv.ncues - 1;
	cv_main_show();
}

/* the loading page (0x5e0568): "Starting Conversate" and the note's name */
static int cv_loading_show(const char *note, size_t n)
{
	char s[NOTICE_CAP];
	int len = snprintf(s, sizeof(s), "%s%s%.*s", TXT_CV_START, n ? TXT_CV_NOTE : "", (int)n,
			   n ? note : "");
	int err = notice_show(SVC_CONVERSATE, s, MIN(len, (int)sizeof(s) - 1), true);

	if (err == 0) {
		sp.ui = UI_LOADING;
		arm(T_LOAD, CV_LOAD_MS);
	}
	return err;
}

/* the main page's entries in the glasses' menu, the switches as the settings are */
static void cv_menu_set(bool session)
{
	cv_menu[0].option_count = langs.n;
	cv_menu[1].checked = (cv.transcribe ? BIT(IFACE_TRANSCRIBE) : 0) |
			     (cv.ai_cue ? BIT(IFACE_CUES) : 0);
	if (session) {
		/* the three of them (0x5dd698) */
		menu_set(SVC_CONVERSATE, cv_menu, ARRAY_SIZE(cv_menu), 0);
	} else {
		/* the note list: without "End session" and "Display off", and none at all when
		 * the list came without a menu configuration (0x5dd6a2) */
		menu_set(SVC_CONVERSATE, cv_menu, cv.list_menu ? ARRAY_SIZE(cv_menu) - 1 : 0,
			 SYS_MENU_NO_DISPLAY_OFF);
	}
}

/* the main page after the loading page (0x5e0200) */
static void cv_main_enter(void)
{
	cv.has_note = cv.store != NULL && cv.store->title_len != 0 && cv.note_total != 0;
	cv_rest();
	cv_menu_set(true);
	cv_main_show();
}

/* what was chosen on the note list goes to the app (conversate_ui_send_start_request
 * 0x5e323c), again every CV_LOAD_MS until the app starts the session */
static void cv_pick_send(void)
{
	uint32_t v[2] = {cv.pick_skip, cv.pick_skip ? 0 : cv.pick_id};

	push(SVC_CONVERSATE, CV_SELECT, CV_F_SELECT, v, ARRAY_SIZE(v), NULL);
}

/* the note list's entry `i` is taken (-1, or no list: "Skip & Start"); the loading page */
static void cv_pick(int i)
{
	const char *name = "";

	cv.pick_skip = i < 0 || i >= cv.nnotes || cv.store == NULL;
	if (!cv.pick_skip) {
		cv.pick_id = cv.store->note_id[i];
		name = cv.store->note_name[i];
	}
	cv_pick_send();
	cv_loading_show(name, strlen(name));
}

static void cv_skip(void)
{
	cv_pick(-1);
}

/* the note list's page, empty, and the app is asked for its notes (0x5e3378) */
static int cv_list_request(void)
{
	int err;

	cv.listed = false;
	cv.list_menu = false;
	sp.ui = UI_MENU;
	err = blank_show(SVC_CONVERSATE);
	if (err == 0) {
		cv_menu_set(false);
		push(SVC_CONVERSATE, CV_LIST_REQUEST, CV_F_LIST_REQ, NULL, 0, NULL);
	}
	return err;
}

/* ---- the page comes up ---- */

/*
 * START_MS after the request (AsyncRequestDisplayStartUp): the launch check of a G2
 * (SVC_Settings_AppLaunchCheck 0x46f402: nothing starts in silent mode or during an update),
 * then the page; another speech app's page exits for it. A session of the app: Translate and
 * Transcribe start on their lines, Conversate on its loading page. Without one (started on
 * the glasses): Translate asks the app to open it, TRANSLATE_NOTIFY {cmd OPEN}, and stays
 * black until it does (translate_ui_action_display_loading_page 0x627434); Conversate asks for
 * its note list (0x5e3378); and without the phone both show the notice that the connection is
 * lost for 5 s.
 */
static void display_start(void)
{
	const struct speech_svc *d = sp.start;
	struct GlassesState *gs = get_dashboard_state();
	bool session = state_of(d)->session;
	uint32_t open = CTRL_OPEN;
	int err = -EACCES;

	if (sp.svc != NULL) {
		display_exit();
	}
	sp.start = NULL;
	if (gs->display_mode == DISPLAY_SILENT || link_updating()) {
		sp.start = d;
		start_cancel();
		return;
	}
	sp.svc = d;
	sp.mode = 0;
	sp.covered = false;
	if (!session && !link_active()) {
		sp.ui = UI_WAIT;
		begin_exit(EXIT_NO_PHONE, 0);
		return;
	}
	if (d != SVC_CONVERSATE) {
		if (session) {
			sp.ui = UI_MAIN;
			err = lines_page_show(d);
		} else {
			sp.ui = UI_WAIT;
			err = blank_show(d);
			menu_set(d, NULL, 0, 0);
		}
	} else if (session) {
		/* no entries in the menu before the main page (0x5dbc72) */
		menu_set(d, NULL, 0, 0);
		err = cv_loading_show(cv.store != NULL ? cv.store->title : NULL,
				      cv.store != NULL ? cv.store->title_len : 0);
	} else {
		err = cv_list_request();
	}
	if (err != 0) {
		sp.svc = NULL;
		sp.ui = UI_CLOSED;
		sp.start = d;
		start_cancel();
		return;
	}
	arm(T_BEAT, d->timeout_s * 1000);
	if (d == SVC_TRANSLATE && !session) {
		push(d, CMD_NOTIFY, d->notify_field, &open, 1, NULL);
	}
}

/* ---- requests: Translate, Transcribe ---- */

/* the control's OPEN (translate_action_app_open 0x627932) */
static bool lines_open(const struct speech_svc *d, const uint8_t *m, uint32_t len)
{
	uint8_t ui = ui_of(d);

	if (ui == UI_CLOSING) {
		return false;
	}
	sp.key[0][0] = sp.key[1][0] = '\0';
	langs.n = 0;
	tr_menu[0].checked = SYS_MENU_NONE;
	if (d->sid == SID_TRANSLATE) {
		pb_get_string(m, len, TR_F_SRC, sp.key[0], sizeof(sp.key[0]));
		pb_get_string(m, len, TR_F_DST, sp.key[1], sizeof(sp.key[1]));
		tr_menu[0].checked = langs_load(m, len, F_LANG_LIST, sp.key[0]);
	}
	state_of(d)->session = true;
	if (ui == UI_CLOSED) {
		start_request(d);
	} else if (d->sid == SID_TRANSLATE && pb_get_varint(m, len, F_CTRL_ERR, 0) == 3) {
		/* TRANSLATE_ERR_NOT_SUPPORT in an open: the reminder, and the page leaves */
		begin_exit(EXIT_APP, 3);
	} else {
		/* the open of a page that waits for it, or the running session's new setting:
		 * the page anew, its lines cleared */
		sp.ui = UI_MAIN;
		sp.stale = false;
		sp.covered = false;
		hub_question_close(d->sid);
		lines_page_show(d);
		disarm(BIT(T_CLEAR));
	}
	if (d->sid == SID_TRANSLATE && pb_get_varint(m, len, TR_F_AUDIO, 0) != 0) {
		mic_acquire(d->sid);
	}
	return true;
}

/* a result: the line being spoken, shown while the page is up (translate_action_result
 * 0x627c70, translate_ui_action_text_update 0x626ce8); Translate's source text is kept beside
 * it for the view that shows it */
static void lines_result(const struct speech_svc *d, const uint8_t *m, uint32_t len)
{
	bool final = pb_get_varint(m, len, d->end_field, 0) != 0;
	uint16_t from = text.keep, sfrom = src.keep;
	const uint8_t *s;
	uint32_t n;
	bool dropped;

	if (ui_of(d) != UI_MAIN) {
		return;
	}
	s = pb_get_bytes(m, len, d->aux_field, &n);
	if (d->sid == SID_TRANSLATE) {
		dropped = lines_put(&src, s, n, final);
		lines_show(C_AUX, &src, sfrom, dropped);
	} else if (s != NULL) {
		/* Transcribe's speaker, in the pair's place */
		src.len = MIN(n, 63u);
		memcpy(src.buf, s, src.len);
		set_text(C_TITLE, src.buf, src.len);
	}
	s = pb_get_bytes(m, len, d->text_field, &n);
	dropped = lines_put(&text, s, n, final);
	lines_show(C_BODY, &text, from, dropped);
	lines_reflow(d);
	if (d->clear_s != 0) {
		arm(T_CLEAR, d->clear_s * 1000);
	}
}

/* the app's answer to the language asked for in the menu (translate_action_lang_switch_rsp
 * 0x627d44; applied 0x626f58, failed 0x6270f8): with errorCode 0 it is the source language,
 * in the pair and in the menu. An answer nobody waits for changes nothing. */
static void tr_lang_answer(uint32_t err)
{
	char pair[sizeof(sp.key) + 2];
	uint8_t want = tr_menu[0].pending;
	int n;

	if (want == SYS_MENU_NONE) {
		return;
	}
	menu_settled(tr_menu, ARRAY_SIZE(tr_menu));
	if (err == 0 && want < langs.n) {
		tr_menu[0].checked = want;
		strcpy(sp.key[0], langs.key[want]);
		n = snprintf(pair, sizeof(pair), "%s>%s", sp.key[0], sp.key[1]);
		if (ui_of(SVC_TRANSLATE) == UI_MAIN) {
			set_text(C_TITLE, pair, n);
		}
	}
	sys_menu_update(SID_TRANSLATE);
}

/* translate_data_recv_handler (0x62540a) */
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
			 * (translate_action_app_close 0x627bf2) */
			state_of(d)->session = false;
			if (sp.start == d) {
				start_cancel();
			}
			if (ui != UI_CLOSED && ui != UI_CLOSING) {
				begin_exit(EXIT_APP, pb_get_varint(m, len, F_CTRL_ERR, 0));
			}
			return true;
		}
		/* PAUSE, RESUME: the mark; Transcribe has CONFIG as well */
		if (ui == UI_MAIN && (ctrl == CTRL_PAUSE || ctrl == CTRL_RESUME)) {
			mark_update(ctrl == CTRL_PAUSE);
		}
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
	if (cmd == CMD_SWITCH_RSP && d->sid == SID_TRANSLATE) {
		m = pb_get_bytes(p, plen, TR_F_LANG_RSP, &len);
		tr_lang_answer(pb_get_varint(m, len, 1, 0));
		return true;
	}
	return false;
}

/* ---- requests: Conversate ---- */

static void cv_settings(const uint8_t *s, uint32_t n)
{
	cv.ai_cue = pb_get_varint(s, n, 1, 0) != 0;
	cv.transcribe = pb_get_varint(s, n, 2, 0) != 0;
	/* conversate_ui_settings_update (0x5dca1c): auto-pop needs the cues on */
	cv.auto_en = pb_get_varint(s, n, 3, 0) != 0;
	cv.auto_pop = cv.ai_cue && cv.auto_en;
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

/* the app's languages for "Translation", the one in force ticked */
static void cv_langs(const uint8_t *m, uint32_t len, uint32_t list_field, uint32_t key_field)
{
	char key[9];

	pb_get_string(m, len, key_field, key, sizeof(key));
	cv_menu[0].checked = langs_load(m, len, list_field, key);
}

/* the control's START (0x5e2132): taken while the page is closed, loading or on the note list */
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
		/* conversate_prep_note_data_update (0x5df188): a new note, no text yet */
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
	cv_langs(m, len, F_LANG_LIST, CV_F_CUR_LANG);
	cv.ending = false;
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

/* the settings anew (the UI's DISPLAY_CONFIG 0x5e0838): a card that is up goes without a
 * report, the main page is at rest */
static void cv_reconfigured(void)
{
	uint8_t ui = ui_of(SVC_CONVERSATE);

	cv_menu[1].checked = (cv.transcribe ? BIT(IFACE_TRANSCRIBE) : 0) |
			     (cv.ai_cue ? BIT(IFACE_CUES) : 0);
	if (ui == UI_MAIN || ui == UI_CUE || ui == UI_NOTE) {
		cv_rest();
		cv_main_show();
	}
}

/* CONFIG (conversate_action_app_config 0x5e2484) */
static void cv_config(const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const uint8_t *s = pb_get_bytes(m, len, CV_F_SETTINGS, &n);

	if (s != NULL) {
		cv_settings(s, n);
	}
	cv_reconfigured();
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
	case CTRL_CLOSE: /* 0x5e255e: the session is the app's no more, the page leaves */
		state_of(d)->session = false;
		if (sp.start == d) {
			start_cancel();
		}
		if (ui != UI_CLOSED && ui != UI_CLOSING) {
			begin_exit(EXIT_APP, pb_get_varint(m, len, F_CTRL_ERR, 0));
		}
		return true;
	case CTRL_PAUSE: /* the app's own state (conversate_action_app_pause 0x5e2392) */
		return true;
	case CTRL_RESUME: /* 0x5e23da: the microphone as this message's settings have it */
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
 * The prep-note list (conversate_action_prep_note_list_update 0x5e2838). With the page closed
 * it starts Conversate on its note list (which asks for the list again); on the note list it
 * is shown, the note of selectId in focus, else "Skip & Start"; an empty one is skipped
 * without the user, or ends Conversate when it answers "End session". While no session runs
 * its menuConfig {1 transcribe, 2 aiCue, 3 langList, 4 curLangKey} sets the switches and the
 * languages of the menu.
 */
static void cv_list(const uint8_t *m, uint32_t len)
{
	uint32_t select = pb_get_varint(m, len, 2, 0);
	struct cv_store *s = cv_store_get();
	uint8_t ui = ui_of(SVC_CONVERSATE), n = 0;
	bool ending = cv.ending;
	struct pb_reader r;
	struct pb_field f;
	const uint8_t *t;
	uint32_t tn, cut;

	cv.ending = false;
	if (!state_of(SVC_CONVERSATE)->session) {
		t = pb_get_bytes(m, len, 3, &tn);
		cv.list_menu = t != NULL;
		langs.n = 0;
		cv_menu[0].checked = SYS_MENU_NONE;
		if (t != NULL) {
			cv.transcribe = pb_get_varint(t, tn, 1, 0) != 0;
			cv.ai_cue = pb_get_varint(t, tn, 2, 0) != 0;
			cv_langs(t, tn, 3, 4);
		}
	}
	if (ui == UI_CLOSED) {
		start_request(SVC_CONVERSATE);
		return;
	}
	if (ui != UI_MENU || s == NULL) {
		return;
	}
	cv.cur = -1;
	cv.top = 0;
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && n < NOTES_MAX) {
		if (f.num != 1 || f.wire != PB_WIRE_BYTES) {
			continue;
		}
		t = pb_get_bytes(f.data, f.len, 2, &tn);
		s->note_id[n] = pb_get_varint(f.data, f.len, 1, 0);
		if (s->note_id[n] == select) {
			cv.cur = n;
		}
		cut = MIN(tn, NOTE_NAME);
		while (cut > 0 && cut < tn && (t[cut] & 0xc0) == 0x80) {
			cut--; /* not half a character */
		}
		memcpy(s->note_name[n], t, cut);
		s->note_name[n][cut] = '\0';
		n++;
	}
	cv.nnotes = n;
	if (n == 0) {
		if (ending) {
			begin_exit(EXIT_ENDED, 0);
		} else {
			sp.after = cv_skip;
		}
		return;
	}
	cv.listed = true;
	cv.top = MAX(cv.cur - (CV_ROWS - 1), 0);
	cv_menu_set(false);
	cv_draw();
}

/* a cue (conversate_action_tag_data 0x5e2634, conversate_ui_action_tag_update 0x5e3f8a) */
static bool cv_tag(const uint8_t *m, uint32_t len)
{
	uint32_t type = pb_get_varint(m, len, 1, 0), tn, en;
	uint8_t ui = ui_of(SVC_CONVERSATE);
	bool was = cv.selected;

	pb_get_bytes(m, len, 2, &tn);
	pb_get_bytes(m, len, 3, &en);
	/* the firmware knows the types KNOWLEDGE .. COMPREHENSION, and wants both texts */
	if (type == 0 || type > 4 || tn == 0 || en == 0 || !cue_add(m, len)) {
		return false;
	}
	if (!cv.ai_cue || (ui != UI_MAIN && ui != UI_CUE && ui != UI_NOTE)) {
		return true; /* kept, not shown */
	}
	if (cv.selected && cv.view != 1) {
		/* the focus stays on its button, and that on its row (0x5e3f38) */
		if (cv.cur >= 0) {
			cv.cur++;
			cv.top++;
		}
	} else if (cv.auto_pop && !cv.selected) {
		cv.view = 0;
		cv_auto_pop();
		return true;
	} else if (!cv.auto_pop) {
		/* "tag update single highlight": the new cue's button alone, in focus: a click
		 * opens it. The focus's time is not begun again by a further cue. */
		cv.selected = true;
		cv.view = 1;
		cv.cur = 0;
		cv.top = 0;
	}
	if (ui == UI_MAIN) {
		cv_draw();
		if (cv.selected && !was) {
			arm(T_SELECT, CV_SELECT_MS);
		}
	}
	return true;
}

/* a packet of the prepared note: in order from 0, below totalPackets
 * (conversate_prep_note_packet_update 0x5df280); with the last one the note's page, if it is
 * up, gets its text */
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
	if (++cv.note_got == cv.note_total && ui_of(SVC_CONVERSATE) == UI_NOTE) {
		cv_draw();
	}
	return true;
}

/* the app's answer to a switch asked for in the menu's "Interface"
 * (conversate_action_interface_switch_rsp 0x5e2fcc; applied 0x5ddbd4, failed 0x5dd97c): with
 * errCode 0 the transcript and the cues show as it says */
static void cv_iface_answer(const uint8_t *m, uint32_t len)
{
	if (cv_menu[1].pending == SYS_MENU_NONE) {
		return;
	}
	cv_menu[1].pending = SYS_MENU_NONE;
	disarm(BIT(T_MENU));
	if (pb_get_varint(m, len, 1, 0) == 0) {
		cv.transcribe = pb_get_varint(m, len, 2, 0) != 0;
		cv.ai_cue = pb_get_varint(m, len, 3, 0) != 0;
		cv.auto_pop = cv.ai_cue && cv.auto_en;
		cv_reconfigured();
	}
	sys_menu_update(SID_CONVERSATE);
}

/* ... and to a language asked for in "Translation" (conversate_action_lang_switch_rsp
 * 0x5e2f08; applied 0x5dda30, failed 0x5dd8e4) */
static void cv_lang_answer(uint32_t err)
{
	uint8_t want = cv_menu[0].pending;

	if (want == SYS_MENU_NONE) {
		return;
	}
	cv_menu[0].pending = SYS_MENU_NONE;
	disarm(BIT(T_MENU));
	if (err == 0) {
		cv_menu[0].checked = want;
	}
	sys_menu_update(SID_CONVERSATE);
}

/* conversate_data_recv_handler (0x5dbf50) */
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
	case CMD_SWITCH_RSP:
		m = pb_get_bytes(p, plen, CV_F_IFACE_RSP, &len);
		cv_iface_answer(m, len);
		return true;
	case CV_LANG_RSP:
		m = pb_get_bytes(p, plen, CV_F_LANG_RSP, &len);
		cv_lang_answer(pb_get_varint(m, len, 1, 0));
		return true;
	case CMD_HEARTBEAT: /* conversate_action_heartbeat (0x5e2e88) */
		return ui != UI_CLOSED && ui != UI_CLOSING;
	default:
		break;
	}
	if (cmd != d->result_cmd || !state_of(d)->session || ui == UI_CLOSED || ui == UI_CLOSING) {
		return false;
	}
	/* the transcript (conversate_action_transcribe_data 0x5e2cd8): kept in every state of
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
	if (!ok || !pb_limits_ok(msg->payload, msg->len, d->limits, d->nlimits)) {
		/* it does not decode: refused, with the magic read before the decoder gave up */
		reply_result(msg, CMD_RESP, ok ? magic : 0, d->resp_field, 1, d->fail);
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
	/* every request taken restarts the page's time-out (0x625356, 0x5db832) */
	if (ok && sp.svc == d && sp.ui != UI_CLOSING) {
		arm(T_BEAT, d->timeout_s * 1000);
	}
	if (sp.after != NULL) {
		sp.after();
	}
}

/* ---- the page's input ---- */

/* the focus of the main page moves by a button, not beyond the ends; all four rows of the
 * cue list show (0x5dfe58, 0x5dff00) */
static void cv_main_move(int step)
{
	int n = cv.ai_cue ? cv.ncues : 0;
	int to = cv.cur + step;

	if (to < (cv.has_note ? -1 : 0) || to >= n) {
		return;
	}
	cv.cur = to;
	cv.view = CV_ROWS;
	list_follow(to, n);
	cv_draw();
}

/*
 * Conversate. The note list (0x5e3316): a click takes the button in focus, the slides move
 * the focus. The main page (conversate_main_page_input_event_handler 0x5dfaee): at rest any
 * input but a double click puts the first button in focus, if there is one, and shows the
 * cue list; with a focus a click opens its card, the slides move it and a double click drops
 * it. A cue's card (0x5e3948): the slides move its text, a click closes one that popped up by
 * itself, a double click any. The note's page (0x5e4bc4): the slides move its text, a double
 * click goes back.
 */
static void cv_input(const struct hub_event *e)
{
	bool twice = e->type == HUB_EVT_DOUBLE_CLICK;
	bool click = e->type == HUB_EVT_CLICK;
	int step = e->type == HUB_EVT_SCROLL_BOTTOM ? 1 : -1;
	int to;

	switch (sp.ui) {
	case UI_MENU:
		if (!cv.listed) {
			break;
		}
		if (click) {
			cv_pick(cv.cur);
		} else if (!twice) {
			to = cv.cur + step;
			if (to >= -1 && to < cv.nnotes) {
				cv.cur = to;
				list_follow(to, cv.nnotes);
				cv_draw();
			}
		}
		break;
	case UI_MAIN:
		if (!cv.selected) {
			if (!twice && (cv.has_note || (cv.ai_cue && cv.ncues > 0))) {
				/* conversate_ui_action_main_page_selected (0x5e0010) */
				cv.selected = true;
				cv.cur = cv.has_note ? -1 : 0;
				cv.top = 0;
				cv.view = CV_ROWS;
				cv_main_show();
			}
			break;
		}
		arm(T_SELECT, CV_SELECT_MS);
		if (twice) {
			cv_unselect();
		} else if (!click) {
			cv_main_move(step);
		} else if (cv.cur < 0) {
			cv_note_show();
		} else if (cv.ai_cue && cv.cur < cv.ncues) {
			cv_cue_show(cv.ncues - 1 - cv.cur, false);
		}
		break;
	case UI_CUE:
		if (twice || (click && cv.card_auto)) {
			cv_cue_close(false, twice);
		} else if (!click) {
			cv_card_slide(step);
			/* a slide starts the countdown again (0x5e11a8) */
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
		} else if (!click) {
			cv_card_slide(step);
		}
		break;
	default:
		break;
	}
}

/*
 * Translate's page (0x626338): a click switches between the translation alone (how the page
 * starts) and the source text above it, and the app is told the mode; the slides do nothing.
 * A double click asks whether to close.
 */
static void input(const struct hub_event *e)
{
	uint32_t mode;

	/* a double click asks whether to end the app (0x4effc0) on Translate's page and on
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
		sp.wide = mode != 0;
		lines_layout(sp.svc);
		push(sp.svc, TR_MODE_SWITCH, TR_F_MODE, &mode, 1, NULL);
	}
}

/*
 * A pick of the glasses' menu over the page. A language (0x62674c, 0x5dd7... "request lang
 * switch"): the app is asked for it and the option waits, MENU_MS at most. A switch of
 * "Interface" (conversate_interface_menu_cb 0x5ddeda): the app is asked for both as they
 * would be. "End session" (0x5ddeb8, conversate_ui_action_end_session 0x5dd170): the app is
 * told, the session is over and the note list comes back, asked of the app anew; nothing
 * without the phone.
 */
static void menu_picks(void)
{
	const struct speech_svc *d = sp.svc;
	struct sys_menu_item *lang = d == SVC_CONVERSATE ? &cv_menu[0] : &tr_menu[0];
	int option = menu_picked.option;
	uint32_t v[2];

	if (d == NULL || sp.ui == UI_CLOSING || sp.ui == UI_CLOSED) {
		return;
	}
	switch (menu_picked.id) {
	case ITEM_LANG:
		if (option < 0 || option >= langs.n || option == lang->checked ||
		    lang->pending != SYS_MENU_NONE) {
			break;
		}
		lang->pending = option;
		arm(T_MENU, MENU_MS);
		if (d == SVC_CONVERSATE) {
			push(d, CV_LANG_REQ, CV_F_LANG_REQ, NULL, 0, langs.key[option]);
		} else {
			push(d, CMD_SWITCH_REQ, TR_F_LANG_REQ, NULL, 0, langs.key[option]);
		}
		sys_menu_update(d->sid);
		break;
	case ITEM_IFACE:
		if (d != SVC_CONVERSATE || option < 0 || cv_menu[1].pending != SYS_MENU_NONE) {
			break;
		}
		v[0] = cv.transcribe ^ (option == IFACE_TRANSCRIBE);
		v[1] = cv.ai_cue ^ (option == IFACE_CUES);
		cv_menu[1].pending = option;
		arm(T_MENU, MENU_MS);
		push(d, CMD_SWITCH_REQ, CV_F_IFACE_REQ, v, ARRAY_SIZE(v), NULL);
		sys_menu_update(d->sid);
		break;
	case ITEM_END:
		if (d != SVC_CONVERSATE || !link_active()) {
			break;
		}
		push(d, CV_END_REQ, CV_F_END_REQ, NULL, 0, NULL);
		mic_release(d->sid);
		state_of(d)->session = false;
		cv_reset();
		langs.n = 0;
		cv.ending = true;
		lines_reset(&text);
		disarm(BIT(T_LOAD) | BIT(T_SELECT) | BIT(T_CUE) | BIT(T_CLOCK) | BIT(T_MENU));
		sp.covered = false;
		hub_question_close(d->sid);
		cv_list_request();
		break;
	default:
		break;
	}
}

/* ---- the BLE work thread's turn ---- */

static void timers(void)
{
	char clock[12];
	size_t n;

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
	if (due(T_MENU)) {
		/* "lang switch timeout", "menu loading timeout": the option waits no more */
		menu_settled(tr_menu, ARRAY_SIZE(tr_menu));
		menu_settled(cv_menu, ARRAY_SIZE(cv_menu));
		sys_menu_update(sp.svc->sid);
	}
	if (sp.svc != SVC_CONVERSATE) {
		return;
	}
	if (due(T_LOAD) && sp.ui == UI_LOADING) {
		/* 0x5e0c7c: the main page, or the choice again while the app has not started */
		if (state_of(sp.svc)->session) {
			cv_main_enter();
		} else {
			cv_pick_send();
			arm(T_LOAD, CV_LOAD_MS);
		}
	}
	if (due(T_SELECT) && sp.ui == UI_MAIN && cv.selected) {
		cv_unselect();
	}
	if (due(T_CUE) && sp.ui == UI_CUE) {
		if (--cv.card_left == 0) {
			cv_cue_close(true, false);
		} else {
			cv_countdown_show();
			arm(T_CUE, CV_CUE_MS);
		}
	}
	if (due(T_CLOCK) && sp.ui == UI_MAIN) {
		/* conversate_ui_update_real_time_label (0x5df796); a clock of another width
		 * moves the status row */
		n = clock_text(clock, sizeof(clock));
		if (hub_text_width(HUB_FONT_BG27, clock, n) != cv.clock_w) {
			cv_draw();
		} else if (!sp.stale) {
			set_text(C_AUX, clock, n);
		}
	}
}

/* what covered the page has gone: its containers as the state has them now, and a cue that
 * waited to pop up */
static void uncovered(void)
{
	if (page_covered() || sp.ui == UI_CLOSING) {
		return;
	}
	if (sp.svc == SVC_CONVERSATE) {
		if (sp.stale) {
			cv_draw();
		}
		cv_auto_pop();
	} else if (sp.stale && sp.ui == UI_MAIN) {
		lines_layout(sp.svc);
	}
}

/*
 * The starts on the glasses, the menu's picks, the page's events and the time-outs. A page
 * that went without us (replaced by another app's, closed by the system) is the display's
 * exit. The timer is set for the next time-out.
 */
static void speech_tick(struct ble_context *ctx)
{
	atomic_val_t req = atomic_clear(&sp_req);
	uint32_t now, next = UINT32_MAX;
	struct hub_event e;

	for (const struct speech_svc *d = svcs; d < svcs + ARRAY_SIZE(svcs); d++) {
		/* menu_inject_event (0x45fbc4): AsyncRequestDisplayStartUp(app, 500), "%s is
		 * already running" when it is */
		if ((req & REQ_START(d)) && ui_of(d) == UI_CLOSED && sp.start == NULL) {
			start_request(d);
		}
	}
	if (req & REQ_PICK) {
		menu_picks();
	}
	while (k_msgq_get(&sp_events, &e, K_NO_WAIT) == 0) {
		if (sp.svc == NULL || e.owner != sp.svc->sid) {
			continue;
		}
		if (e.type == HUB_EVT_FOREGROUND_EXIT || e.type == HUB_EVT_FOREGROUND_ENTER) {
			sp.covered = e.type == HUB_EVT_FOREGROUND_EXIT;
			uncovered();
			continue;
		}
		switch (hub_question_event(e.owner, &e)) {
		case HUB_Q_YES:
			begin_exit(EXIT_USER, 0);
			continue;
		case HUB_Q_NO:
			uncovered();
			continue;
		case HUB_Q_TAKEN:
			continue;
		default:
			break;
		}
		if (e.type == HUB_EVT_CLICK || e.type == HUB_EVT_DOUBLE_CLICK ||
		    e.type == HUB_EVT_SCROLL_TOP || e.type == HUB_EVT_SCROLL_BOTTOM) {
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

/* ui/sys_pages.c, ui/screen_task.c: the start is speech_tick()'s */
void speech_menu_start(uint8_t sid)
{
	for (const struct speech_svc *d = svcs; d < svcs + ARRAY_SIZE(svcs); d++) {
		if (d->sid == sid && d->sid != SID_TRANSCRIBE) {
			atomic_or(&sp_req, REQ_START(d));
			link_kick();
		}
	}
}

G2_SERVICE_DEFINE(translate, .sid = SID_TRANSLATE, .handle = handle_speech, .tick = speech_tick);
G2_SERVICE_DEFINE(transcribe, .sid = SID_TRANSCRIBE, .handle = handle_speech);
G2_SERVICE_DEFINE(conversate, .sid = SID_CONVERSATE, .handle = handle_speech);
