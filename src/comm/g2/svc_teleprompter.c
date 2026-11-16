/*
 * Phone protocol: teleprompter (0x06), a script the app sends page by page, as a G2 serves
 * it (firmware 2.3.0.24: teleprompt.c, teleprompt_fsm.c, teleprompt_line_cache.c,
 * teleprompt_ui.c, teleprompt_timer_mgr.c), on a hub page (ui/hub/hub.h).
 *
 * Every message is a TelepromptDataPackage {1 commandId, 2 magicRandom, one sub-message}, and
 * every one the app sends is answered with TELEPROMPT_COMM_RESP (166) {12: {1 errCode}} and
 * its magic (Teleprompt_common_data_handler 0x5a7f50):
 *  - a message that does not fit the G2's message descriptor does not decode: errCode 1;
 *  - the magic of the message before it, less than 3 s later: the app's repeat, answered with
 *    success and not carried out (0x5a6e0c);
 *  - else success, or errCode 1 (TELEPROMPT_ERR_FAIL) when the command is unknown or refused.
 * The app starts a script (CONTROL 1 {3: {1 START, 2 TelepromptSetting}}); its page comes up
 * 500 ms later unless the glasses are in silent mode. A script is lines: a page of the app
 * is 10 of them, line = pageId * 10 + lineId everywhere. The glasses ask for the pages around
 * the first line shown (PAGE_DATA_REQUEST 164 {10: {1 pageId}}), all that are missing at
 * once, and the app answers each (PAGE_DATA 3 {5: {1 pageId, 2 pageLineCount, 3 pageText}},
 * lines ending in "\n"). The text is shown once the lines from 10 above the first to 9 below
 * the last shown are in; when every page of the view and the five pages before and after it
 * is in, the app is told (PAGE_LOAD_DONE 167 {14: {1 startPageId, 2 endPageId}}). The app
 * moves the view (PAGE_SCROLL_SYNC 165 {11: {1 pageId, 2 lineId}}; in AI mode PAGE_AI_SYNC 4
 * {6: {1 pageId, 2 lineId, 3 charId}}, what was read drawn dimmed), pauses, resumes and
 * closes the script (CONTROL 2, 3, 4) and keeps it alive with any message (its heartbeat,
 * 255, every 6 s). The glasses report every move of the view (165), a pause or resume by a
 * tap (STATUS_NOTIFY 161 {7: {1 cmd}}) and, with the same notice (cmd 4 CLOSE), every exit of
 * a script the app has not closed itself. What the glasses send has the magic of the last
 * message plus one.
 *
 * The script's page shows displayLines lines at the bottom of the canvas, one row a line (the
 * app wraps the script at displayWidth), a scroll bar at the right edge and a title bar above
 * them: the mode's mark, or the pause mark, and the time the script has run.
 *
 * Without the phone leading, the teleprompter starts from the glasses' menu or by the long
 * press of a pad that has it as its shortcut (ui/sys_pages.c, ui/screen_task.c): the file
 * list. The glasses ask the app for its scripts (FILE_LIST_REQUEST 162 {8: {}}), the app
 * answers (FILE_LIST 2 {4: {1 files [{1 fileId, 2 filename}], 2 menuConfig {1 mode}}}), a
 * click on a file names it to the app (FILE_SELECT 163 {9: {1 fileId}}), which starts it as
 * above. The mode shown in the list's menu is the app's (menuConfig, or GLOBAL_MODE 5 {18:
 * {1 mode}}, taken only while the list is up).
 *
 * A double click opens the G2's close question (ui/hub/hub_question.h, a system page over
 * the script or the list; its YES is EXIT_USER of begin_exit()). The glasses' menu
 * (ui/sys_menu.h) has "Scroll mode" (168, answered by 169) and, over a script, "End session"
 * (170 {17: {}}), which leads back to the file list.
 *
 * Runs on the master (the hub's pages are the master's). Requests come on the BLE work thread;
 * the page's events and the time-outs are handed to tp_tick() there, which is the only other
 * place that changes the state or sends.
 *
 * Addresses are firmware 2.3.0.24's; the ones written ".14 0x..." are firmware 2.3.2.14's,
 * which is followed where the two differ (the file list's empty and no-phone notices, the
 * global mode, the dictation notice).
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_teleprompter.h"
#include "drivers/mic/dmic.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"

enum tp_cmd { /* TelepromptCommandId */
	TP_CONTROL = 1,
	TP_FILE_LIST = 2,
	TP_PAGE_DATA = 3,
	TP_AI_SYNC = 4,
	TP_GLOBAL_MODE = 5,
	TP_STATUS_NOTIFY = 161,
	TP_FILE_LIST_REQ = 162,
	TP_FILE_SELECT = 163,
	TP_PAGE_REQUEST = 164,
	TP_SCROLL_SYNC = 165,
	TP_COMM_RESP = 166,
	TP_LOAD_DONE = 167,
	TP_MODE_SWITCH_REQ = 168,
	TP_MODE_SWITCH_RSP = 169,
	TP_END_SESSION = 170,
	TP_HEARTBEAT = 255,
};

enum tp_field { /* TelepromptDataPackage */
	F_CTRL = 3,
	F_FILE_LIST = 4, /* TelepromptFileList {1 files, 2 menuConfig} */
	F_PAGE = 5,
	F_AI_SYNC = 6,
	F_STATUS = 7,
	F_LIST_REQ = 8, /* TelepromptFileListRequest {} */
	F_SELECT = 9,   /* TelepromptFileSelect {1 fileId} */
	F_REQUEST = 10,
	F_SCROLL = 11,
	F_RESP = 12,
	F_LOAD_DONE = 14,
	F_MODE_REQ = 15, /* TelepromptModeSwitchRequest {1 mode} */
	F_MODE_RSP = 16, /* TelepromptModeSwitchResponse {1 errCode} */
	F_END = 17,      /* TelepromptEndSessionRequest {} */
	F_GLOBAL = 18,   /* TelepromptGlobalModeUpdate {1 mode} */
};

enum tp_ctrl { /* TelepromptCtrlCmd */
	CTRL_START = 1,
	CTRL_PAUSE = 2,
	CTRL_RESUME = 3,
	CTRL_CLOSE = 4,
};

enum tp_mode { /* TelepromptMode */
	MODE_AI = 0,
	MODE_MANUAL = 1,
	MODE_AUTO = 2,
};

#define SCROLL_PAGINATION 1 /* TelepromptScrollMode */
#define SCROLL_DISABLED   2
#define ERR_FAIL          1 /* TELEPROMPT_ERR_FAIL */
#define ERR_FALLBACK      5 /* TELEPROMPT_ERR_FALLBACK_FAIL, in the app's CLOSE */
#define ERR_DICTATION     6 /* ... and the error the dictation notice stands for */

#define FILES_MAX 20  /* files of a list (the descriptor's array) */
#define FILE_ID   64  /* bytes of a fileId */
#define FILE_NAME 128 /* bytes of a filename */

/* what a G2 takes (descriptor 0x7b3190) */
static const struct pb_limit tp_limits[] = {
	{{4, 1}, PB_LIM_COUNT, FILES_MAX},     /* fileList.files */
	{{4, 1, 1}, PB_LIM_BYTES, FILE_ID},    /* its fileId */
	{{4, 1, 2}, PB_LIM_BYTES, FILE_NAME},  /* its filename */
	{{5, 3}, PB_LIM_BYTES, 1024},          /* pageData.pageText */
	{{9, 1}, PB_LIM_BYTES, FILE_ID},       /* fileSelect.fileId */
};

/* ---- times (ms) ---- */

#define REPEAT_MS   3000  /* the same magic within this: the app's repeat */
#define START_MS    500   /* AsyncRequestDisplayStartUp(6, 500) */
#define BEAT_MS     20000 /* teleprompt_heartbeat_check 0x5a7bca */
/* an end notice (common_exit_prompt_show 0x5a9e80): 250 ms in, held 750, 3000 or 5000,
 * 250 ms out; the app's close and the empty list fade the page out first, 250 ms */
#define NOTICE_MS   1250
#define FADE_MS     250
#define NOTICE_MID  3500
#define NOTICE_LONG 5500
#define STEP_MIN    800   /* the shortest scrollIntervalMs */
/* teleprompt_line_cache.c: the same page is not asked for twice within 500 ms; one asked
 * for and not received is asked for again after 5 s, by a timer of 2.5 s */
#define DEBOUNCE_MS 500
#define RETRY_MS    5000
#define PRELOAD_MS  2500
#define SWITCH_MS   6600  /* "teleprompt mode switch timeout" (0x573112) */
#define CLOCK_MS    1000  /* the elapsed time counts seconds */

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

/* the G2's texts (English) */
#define TXT_PAUSE   "Pause"
#define TXT_ELAPSED "Elapsed"
#define TXT_SELECT  "Select file:"
#define TXT_CLOSED  "Teleprompt closed"
#define TXT_SWITCH  "Switch failed, Teleprompt closed."
#define TXT_LOST    "Connection lost. To continue please\nreconnect your glasses to the app."
#define TXT_NO_FILE "Create or upload a file in the app for\ndirect access on your glasses"
#define TXT_DICTATION                                                                              \
	"Failed to start Teleprompt\nPlease enable full dictation access to use AI mode"

/* ---- the pages ---- */

enum tp_container {
	/* the script (teleprompt_ui_action_main_page_create 0x5744bc) */
	C_MODE = 1, /* the title bar: the mode's letter, */
	C_MARK,     /* the AI mode's mark, or the pause mark while the close question is up, */
	C_TIME,     /* and the time the script has run */
	C_TEXT,     /* the lines shown */
	C_BAR,      /* the scroll bar */
	C_P_MARK,   /* the title bar of a paused script, at the canvas's bottom: the pause mark, */
	C_P_TEXT,   /* "Pause", */
	C_P_TIME,   /* and the time */
	/* an end notice */
	C_NOTICE,
	/* the file list (teleprompt_ui_action_file_list_update 0x5747b8) */
	C_HEAD,  /* "Select file:" */
	C_NAMES, /* the visible rows' names */
	C_FRAME, /* the outline of the row in focus */
	C_FILE,  /* and the four after it: the rows' file icons */
};

#define PAGE_LINES 10   /* lines of a page */
#define BAND_PAGES 5    /* pages kept loaded before and after the view */
#define TP_SLOTS   20   /* pages kept at once (slot = page % 20) */
#define VIEW_CAP   1024 /* bytes of the lines shown */

/*
 * The G2's script view (0x5744bc; pages_part_tp.md): the lines 28 px apart (line space 1) in
 * a window of displayWidth x 28 * displayLines at the canvas's bottom, 4 px left of the
 * middle; each line a label of its own, so one that is too long is cut, never wrapped. The
 * scroll bar, 2 px wide, beside it at the right edge (0x573b58). The title bar, 576 x 28,
 * 8 px above the window: the mode's mark at its left (0x572ef6), the elapsed time at its
 * right. A paused script folds its window away (0x575bd8): the title bar then stands at
 * y 252 with the pause mark and "Pause" 8 px after it (0x5751b4). The x, y, w and h left out
 * here follow the script's settings (main_open()).
 */
#define TP_PITCH   (HUB_LINE_H + 1)
#define TP_GAP     8   /* between the title bar and the lines */
#define TP_FOLDED  252 /* y of a paused script's title bar */
#define TP_BAR_W   2
#define TP_THUMB_H 20
#define TP_TIME_W  240 /* room for "Elapsed 0:00:00" (140 px on a G2), right aligned */
#define MARK_W     20  /* the marks are 20 x 20, 4 px into the title bar */
#define MARK_H     20
#define MARK_DY    4

enum tp_page_at { /* the containers of tp_page[] whose places follow the settings */
	AT_MODE,
	AT_MARK,
	AT_TIME,
	AT_TEXT,
	AT_BAR,
};

static const struct hub_container_def tp_page[] = {
	[AT_MODE] = {.kind = HUB_KIND_TEXT,
		     .id = C_MODE,
		     .flags = HUB_CF_NOWRAP,
		     .w = MARK_W + TP_GAP,
		     .h = TP_PITCH,
		     .cap = 4},
	[AT_MARK] = {.kind = HUB_KIND_IMAGE, .id = C_MARK, .w = MARK_W, .h = MARK_H},
	[AT_TIME] = {.kind = HUB_KIND_TEXT,
		     .id = C_TIME,
		     .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT,
		     .x = HUB_CANVAS_W - TP_TIME_W,
		     .w = TP_TIME_W,
		     .h = TP_PITCH,
		     .cap = 24},
	[AT_TEXT] = {.kind = HUB_KIND_TEXT,
		     .id = C_TEXT,
		     .flags = HUB_CF_NOWRAP,
		     .line_space = 1,
		     .cap = VIEW_CAP},
	[AT_BAR] = {.kind = HUB_KIND_IMAGE,
		    .id = C_BAR,
		    .x = HUB_CANVAS_W - TP_BAR_W,
		    .w = TP_BAR_W},
	{.kind = HUB_KIND_IMAGE,
	 .id = C_P_MARK,
	 .y = TP_FOLDED + MARK_DY,
	 .w = MARK_W,
	 .h = MARK_H},
	{.kind = HUB_KIND_TEXT,
	 .id = C_P_TEXT,
	 .flags = HUB_CF_NOWRAP,
	 .x = MARK_W + TP_GAP,
	 .y = TP_FOLDED + 1,
	 .w = 160,
	 .h = HUB_LINE_H,
	 .cap = 16},
	{.kind = HUB_KIND_TEXT,
	 .id = C_P_TIME,
	 .flags = HUB_CF_NOWRAP | HUB_CF_RIGHT,
	 .x = HUB_CANVAS_W - TP_TIME_W,
	 .y = TP_FOLDED,
	 .w = TP_TIME_W,
	 .h = TP_PITCH,
	 .cap = 24},
};

/*
 * The G2's file list (0x5747b8, 0x57415c): the heading at (12, 0); five rows of 40 px from
 * y 56, each a 24 x 24 file icon 12 px inside the row's border and the name 8 px after it, at
 * most 500 px wide and ending in "..." beyond that; the row in focus white and outlined (the
 * border: 1 px, radius 6) around the icon and the name with 12 px at both sides, the others
 * at 0x444444 with their icon at a fifth of its brightness. The icon is the G1's note sheet
 * (20 x 26), in the middle of the G2 icon's box.
 */
#define LIST_ROWS  5
#define LIST_Y     56
#define ROW_H      40
#define ROW_BORDER 1
#define ROW_PAD    12
#define ROW_GAP    8
#define ICON_BOX   24
#define ICON_X     (ROW_BORDER + ROW_PAD)
#define NAME_X     (ICON_X + ICON_BOX + ROW_GAP)
#define NAME_W     500
#define ICON_ID    0x3b /* resource_manger_get(4, ...): the G1's note icon */
#define ICON_BYTES 260  /* 20 x 26 at 4 bpp */
#define ICON_DIM   3    /* grey of an icon out of focus (opacity 0x33) */

/* ---- state (BLE work thread) ---- */

enum ui_state { /* the G2's teleprompt UI states (0x573212) */
	UI_NONE,
	UI_MENU, /* the file list */
	UI_MAIN, /* the script */
	UI_CLOSING,
};

/* why the page leaves (the UI events MENU_EXIT with its value, APP_EXIT) */
enum exit_reason {
	EXIT_USER,    /* the close question's YES */
	EXIT_TIMEOUT, /* nothing from the app for BEAT_MS */
	EXIT_APP,     /* the app's CLOSE, with its error code */
	EXIT_NO_FILE, /* the app has no script */
};

enum timer {
	T_START, /* the page comes up */
	T_BEAT,  /* the watchdog */
	T_EXIT,  /* the end notice is over */
	T_COUNT, /* the countdown is over */
	T_STEP,  /* the auto scroll's next line */
	T_LOAD,  /* the line cache's look at what is missing */
	T_SWITCH, /* the app did not answer the menu's scroll mode */
	T_CLOCK, /* the elapsed time's next second */
	T_TIMERS
};

enum slot_state {
	SLOT_EMPTY,
	SLOT_LOADING, /* asked for */
	SLOT_LOADED,
};

/* a page of the line cache */
struct tp_slot {
	char *text;      /* loaded: its text, from the kernel heap */
	uint32_t page;
	uint32_t req_ms; /* when it was asked for last, 0: never */
	uint16_t len;
	uint8_t state;   /* enum slot_state */
};

/* a script of the app's list */
struct tp_file {
	uint8_t id_len;
	uint8_t name_len;
	uint8_t id[FILE_ID];
	char name[FILE_NAME];
};

enum mark { /* what a mark's container shows */
	MARK_NONE,
	MARK_PAUSE,
	MARK_AI,
};

#define BAR_NONE UINT16_MAX /* tp.bar: no scroll bar drawn */

/* page events for tp_tick(); the G2's gestures on this hardware's touch bars (ui/hub/hub.h):
 * the right bar's tap is the click, the left bar's the slide forward, three taps the slide
 * back */
#define EV_CLICK   BIT(0)
#define EV_FWD     BIT(1)
#define EV_GONE    BIT(2) /* the page was closed by someone else */
#define EV_COVERED BIT(3) /* something else took the panel */
#define EV_BACK    BIT(4) /* the page is on the panel (again) */
#define EV_QUIT    BIT(5) /* the close question's YES */
#define EV_MODE    BIT(6) /* the glasses' menu: a scroll mode (tp_want) */
#define EV_REV     BIT(7) /* the slide back */
#define EV_END     BIT(8) /* the glasses' menu: "End session" */
#define EV_MENU    BIT(9) /* the launcher's entry or the shortcut: the file list */

static struct {
	atomic_t ev;
	uint8_t magic;    /* of the last message that was not a repeat */
	uint8_t ui;       /* enum ui_state */
	uint16_t armed;   /* BIT(enum timer) */
	bool start;       /* the page is about to come up */
	bool session;     /* started by the app and not closed by it: the exit is reported */
	bool shown;       /* the text is up (the G2's LOADING_DONE) */
	bool paused;
	bool covered;     /* the watchdog rests */
	bool cache;       /* the line cache is set up */
	bool focused;     /* focus is valid */
	bool reported;    /* done_lo..done_hi was reported */
	bool hint;        /* the close question is over the script: the pause mark shows */
	bool clock;       /* the countdown is over: the elapsed time runs from clock_ms */
	bool has_gmode;   /* gmode is the app's (.14 0x5b16e4) */
	uint8_t gmode;    /* the mode of the scripts started from the list */
	uint8_t mark[2];  /* enum mark drawn in C_MARK, C_P_MARK */
	uint16_t bar;     /* y of the scroll bar's thumb as drawn */
	uint32_t magic_ms;
	uint32_t clock_ms;
	uint32_t at[T_TIMERS];
	struct { /* TelepromptSetting, as the G2 corrects it */
		uint8_t mode;
		uint8_t scroll_mode;
		uint8_t lines; /* displayLines */
		uint16_t width; /* displayWidth */
		uint32_t pages;
		uint32_t total; /* lines */
		uint32_t start; /* line */
		uint32_t step_ms;
		uint32_t countdown_ms;
	} set;
	uint32_t top;      /* first line shown */
	uint32_t focus;    /* the line the cache is loaded around */
	uint32_t ready_hi; /* last line of the band the text waits for (from start - 10) */
	uint32_t done_lo, done_hi;
	uint32_t ai[3];    /* the last TelepromptAISync: page, line, char */
	struct tp_slot slot[TP_SLOTS];
	/* the file list: the app's scripts (kernel heap, while the list shows them), the one in
	 * focus and the first visible row */
	struct tp_file *files;
	uint8_t file_n;
	uint8_t file_sel;
	uint8_t file_top;
} tp;

/* scratch of the BLE work thread: the lines shown, the list's names, a mark's or the scroll
 * bar's pixels, each copied by the hub before the next use */
static char view_buf[VIEW_CAP];

static void tp_event(const struct hub_event *e);

/*
 * The teleprompter's entries in the glasses' menu (ui/sys_menu.h; a G2's menu_set_custom
 * 0x572ff8, 0x573024): "Scroll mode" with the three modes, the one in force marked, and over
 * a script "End session", in the menu's fourth row (after "Brightness"). A mode picked is
 * asked of the app (OS_REQUEST_MODE_SWITCH 168, teleprompt_menu_cb 0x573148) and waits for
 * its answer (169) or SWITCH_MS. The file list's menu has the scroll mode only, and no
 * "Display off".
 */
static const char *const tp_modes[] = {"AI", "Manual", "Auto"};
static struct sys_menu_item tp_menu[] = {
	{.name = "Scroll mode",
	 .options = tp_modes,
	 .option_count = ARRAY_SIZE(tp_modes),
	 .id = 1,
	 .checked = SYS_MENU_NONE,
	 .pending = SYS_MENU_NONE},
	{.name = "End session", .id = 2, .pos = 4},
};
static uint8_t tp_want; /* the mode picked */

static void tp_menu_pick(uint8_t id, int option)
{
	if (id == 1) {
		tp_want = (uint8_t)option;
	}
	atomic_or(&tp.ev, id == 1 ? EV_MODE : EV_END);
	link_kick();
}

/* the mode the menu marks (.14 0x5b176e): the script's; over the list the app's global mode,
 * or without one the mode of the script before */
static uint8_t menu_mode(void)
{
	return tp.ui != UI_MAIN && tp.has_gmode ? tp.gmode : tp.set.mode;
}

/* the entry's marks: the mode in force and the one asked for */
static void tp_menu_mode(uint8_t pending)
{
	tp_menu[0].checked = menu_mode();
	tp_menu[0].pending = pending;
	sys_menu_update(SID_TELEPROMPTER);
}

/* the menu of the page that has come up */
static void tp_menu_set(void)
{
	bool list = tp.ui == UI_MENU;

	tp_menu_mode(SYS_MENU_NONE);
	sys_menu_set_app_items(SID_TELEPROMPTER, tp_menu, list ? 1 : ARRAY_SIZE(tp_menu),
			       list ? SYS_MENU_NO_DISPLAY_OFF : 0, tp_menu_pick);
}

static void timer_fn(struct k_timer *t)
{
	link_kick();
}
static K_TIMER_DEFINE(tp_timer, timer_fn, NULL);

static void arm(enum timer t, uint32_t ms)
{
	tp.at[t] = k_uptime_get_32() + ms;
	tp.armed |= BIT(t);
}

static bool due(enum timer t)
{
	if (!(tp.armed & BIT(t)) || (int32_t)(k_uptime_get_32() - tp.at[t]) < 0) {
		return false;
	}
	tp.armed &= ~BIT(t);
	return true;
}

/* the watchdog starts again: a message taken, an input, the page back on the panel */
static void beat(void)
{
	if ((tp.ui == UI_MAIN || tp.ui == UI_MENU) && !tp.covered) {
		arm(T_BEAT, BEAT_MS);
	}
}

/* ---- to the app ---- */

/* a push {1 cmd, 2 magic, field: {1 a, 2 b}}, zeros left out as the G2's nanopb writes them */
static void push(uint32_t cmd, uint32_t field, uint32_t a, uint32_t b)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, (uint8_t)(tp.magic + 1));
	mark = pb_sub_begin(&w, field);
	if (a != 0) {
		pb_put_varint(&w, 1, a);
	}
	if (b != 0) {
		pb_put_varint(&w, 2, b);
	}
	pb_sub_end(&w, mark);
	link_notify(SID_TELEPROMPTER, w.buf, w.len);
}

/* The teleprompter's containers: its page when none is up, else in the place of the ones
 * that are (the page's flags stay: it hears the slides). What lay over the old ones (the
 * glasses' menu, the close question) goes with them, without a word to the page. */
static int page_put(const struct hub_container_def *c, uint8_t n)
{
	int err = tp.ui == UI_NONE
			  ? hub_open_containers(SID_TELEPROMPTER, c, n, HUB_PF_SLIDES, tp_event)
			  : hub_rebuild(SID_TELEPROMPTER, c, n);

	if (err == 0) {
		tp.covered = false;
	}
	return err;
}

/* ---- the line cache (teleprompt_line_cache.c) ---- */

static struct tp_slot *slot_of(uint32_t page)
{
	return &tp.slot[page % TP_SLOTS];
}

static bool loaded(uint32_t page)
{
	const struct tp_slot *s = slot_of(page);

	return s->state == SLOT_LOADED && s->page == page;
}

static void cache_drop(void)
{
	for (int i = 0; i < TP_SLOTS; i++) {
		k_free(tp.slot[i].text);
	}
	memset(tp.slot, 0, sizeof(tp.slot));
	tp.cache = false;
	tp.focused = false;
	tp.reported = false;
	tp.armed &= ~BIT(T_LOAD);
}

/* a line's text in its page, without its "\n"; 0 while the page is not loaded */
static size_t line_get(uint32_t line, const char **text)
{
	const struct tp_slot *s = slot_of(line / PAGE_LINES);
	const char *p = s->text, *end, *nl;

	if (!loaded(line / PAGE_LINES)) {
		return 0;
	}
	end = p + s->len;
	for (uint32_t i = line % PAGE_LINES; i > 0 && p < end; i--) {
		nl = memchr(p, '\n', end - p);
		p = nl != NULL ? nl + 1 : end;
	}
	nl = memchr(p, '\n', end - p);
	*text = p;
	return (nl != NULL ? nl : end) - p;
}

/* the pages of the view [vlo, vhi] and the band kept loaded around it [lo, hi] (0x5aa7e8) */
static void ranges(uint32_t *lo, uint32_t *hi, uint32_t *vlo, uint32_t *vhi)
{
	uint32_t last = MIN(tp.focus + tp.set.lines - 1, tp.set.total - 1);

	*vlo = tp.focus / PAGE_LINES;
	*vhi = last / PAGE_LINES;
	*lo = *vlo > BAND_PAGES ? *vlo - BAND_PAGES : 0;
	*hi = MIN(*vhi + BAND_PAGES, tp.set.pages - 1);
}

/* asks for a page unless it is there, was asked for a moment ago, or is on its way
 * (request_page_data_locked 0x5aa84e) */
static void request(uint32_t page)
{
	struct tp_slot *s = slot_of(page);
	uint32_t now = k_uptime_get_32();
	bool same = s->page == page;

	if (page >= tp.set.pages || loaded(page)) {
		return;
	}
	if (same && s->req_ms != 0 &&
	    now - s->req_ms < (s->state == SLOT_LOADING ? RETRY_MS : DEBOUNCE_MS)) {
		return;
	}
	if (!same || s->state != SLOT_LOADING) {
		/* the slot is this page's now: another page it held is forgotten */
		k_free(s->text);
		s->text = NULL;
		s->state = SLOT_LOADING;
		s->page = page;
	}
	s->req_ms = now != 0 ? now : 1;
	push(TP_PAGE_REQUEST, F_REQUEST, page, 0);
}

/* the band is all there and was not reported as it is: PAGE_LOAD_DONE (0x5aac92, 0x5aacfe) */
static void report_range(void)
{
	uint32_t lo, hi, vlo, vhi;

	ranges(&lo, &hi, &vlo, &vhi);
	for (uint32_t p = lo; p <= hi; p++) {
		if (!loaded(p)) {
			return;
		}
	}
	if (!tp.reported || tp.done_lo != lo || tp.done_hi != hi) {
		tp.reported = true;
		tp.done_lo = lo;
		tp.done_hi = hi;
		push(TP_LOAD_DONE, F_LOAD_DONE, lo, hi);
	}
}

/* the first line shown is `line`: every page missing of the view, then of the band, is asked
 * for (teleprompt_line_cache_set_focus 0x5ab8d4) */
static void focus(uint32_t line)
{
	uint32_t lo, hi, vlo, vhi;

	if (!tp.cache) {
		return;
	}
	line = MIN(line, tp.set.total - 1);
	if (!tp.focused || tp.focus != line) {
		tp.focus = line;
		tp.focused = true;
		ranges(&lo, &hi, &vlo, &vhi);
		for (uint32_t p = vlo; p <= vhi; p++) {
			request(p);
		}
		for (uint32_t p = lo; p <= hi; p++) {
			if (p < vlo || p > vhi) {
				request(p);
			}
		}
		report_range();
	}
	arm(T_LOAD, PRELOAD_MS);
}

/* the timer: a page missing that is not on its way, or has been for RETRY_MS, is asked for,
 * one a turn, the view's first (line_cache_preload_timer_callback 0x5aae4c) */
static void preload(void)
{
	uint32_t lo, hi, vlo, vhi, p;
	uint32_t now = k_uptime_get_32();
	const struct tp_slot *s;

	if (!tp.cache || !tp.focused) {
		return;
	}
	ranges(&lo, &hi, &vlo, &vhi);
	for (int pass = 0; pass < 2; pass++) {
		for (p = pass ? lo : vlo; p <= (pass ? hi : vhi); p++) {
			s = slot_of(p);
			if (!loaded(p) && (s->state != SLOT_LOADING || s->page != p ||
					   now - s->req_ms >= RETRY_MS)) {
				request(p);
				arm(T_LOAD, PRELOAD_MS);
				return;
			}
		}
	}
	for (p = lo; p <= hi && loaded(p); p++) {
	}
	if (p <= hi) {
		arm(T_LOAD, PRELOAD_MS); /* all on their way */
	} else {
		report_range();
	}
}

/* ---- the view ---- */

/* the first line of the last screenful; a script that moves by screens (PAGINATION) counts
 * whole screens, the last one filled up with empty lines (teleprompt_line_view_set_total
 * 0x5a97a8) */
static uint32_t top_max(void)
{
	uint32_t n = tp.set.total;

	if (tp.set.scroll_mode == SCROLL_PAGINATION) {
		n = ROUND_UP(n, tp.set.lines);
	}
	return n > tp.set.lines ? n - tp.set.lines : 0;
}

/* the lines shown, or none while the script is paused (the G2 folds its text away); in AI
 * mode what the reader has said is dimmed: the lines before the AI sync's and that line's
 * first charId characters (tp_line_selection_apply 0x5a9554) */
static void draw(void)
{
	uint32_t ai_line = tp.ai[0] * PAGE_LINES + tp.ai[1];
	uint32_t dim = 0, chars;
	size_t n = 0, len;
	const char *s = NULL;

	if (!tp.shown) {
		return;
	}
	for (uint32_t l = tp.top; !tp.paused && l < tp.top + tp.set.lines && l < tp.set.total;
	     l++) {
		len = line_get(l, &s);
		if (l > tp.top && n < sizeof(view_buf)) {
			view_buf[n++] = '\n';
			dim += l <= ai_line;
		}
		if (len > sizeof(view_buf) - n) { /* cut at a character */
			len = sizeof(view_buf) - n;
			while (len > 0 && (s[len] & 0xc0) == 0x80) {
				len--;
			}
		}
		chars = 0;
		for (size_t i = 0; i < len; i++) {
			view_buf[n++] = s[i];
			chars += (s[i] & 0xc0) != 0x80;
		}
		dim += l < ai_line ? chars : l == ai_line ? MIN(chars, tp.ai[2]) : 0;
	}
	hub_set_text(SID_TELEPROMPTER, C_TEXT, view_buf, n);
	if (tp.set.mode == MODE_AI && dim > 0) {
		hub_set_dim(SID_TELEPROMPTER, C_TEXT, MIN(dim, UINT16_MAX));
	}
}

/*
 * The scroll bar (teleprompt_ui_scroll_bar_update 0x573c24): a track as high as the window,
 * 0x444444 at half opacity, and a white thumb of 20 px whose place in it is the first line's
 * in the script. It folds away with a paused script's lines.
 */
static void bar(void)
{
	uint32_t h = tp.set.lines * TP_PITCH;
	uint32_t span = tp.set.total > tp.set.lines ? tp.set.total - tp.set.lines : 0;
	uint32_t y = span != 0 ? MIN((h - TP_THUMB_H) * tp.top / span, h - TP_THUMB_H) : 0;
	bool on = tp.shown && !tp.paused;

	if (tp.bar == (on ? y : BAR_NONE)) {
		return;
	}
	tp.bar = on ? y : BAR_NONE;
	/* 2 px a row: one byte */
	memset(view_buf, on ? 0x22 : 0, h);
	if (on) {
		memset(&view_buf[y], 0xff, TP_THUMB_H);
	}
	hub_image_begin(SID_TELEPROMPTER, C_BAR, TP_BAR_W, h);
	hub_image_data(SID_TELEPROMPTER, C_BAR, 0, (const uint8_t *)view_buf, h);
	hub_image_end(SID_TELEPROMPTER, C_BAR);
}

/*
 * A mark of the title bar, 20 x 20, drawn here: the pause mark is a G2's (two bars of 4 px at
 * x 2 and 14, 0x5751b4); the AI mode's stands for the G2's animation of six frames (a dot in
 * the middle that spreads to the edges, 0x57cba4) and shows its shapes at once: a bar of 4 px
 * and a dot at either edge, in rows 9 and 10.
 */
static void mark(int at, enum mark kind)
{
	static const uint8_t rows[][MARK_W / 2] = {
		[MARK_PAUSE] = {0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00},
		[MARK_AI] = {0xff, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0xff},
	};
	uint8_t id = at == 0 ? C_MARK : C_P_MARK;
	int y0 = kind == MARK_AI ? 9 : 0, y1 = kind == MARK_AI ? 11 : MARK_H;

	if (tp.mark[at] == kind) {
		return;
	}
	tp.mark[at] = kind;
	memset(view_buf, 0, sizeof(rows[0]) * MARK_H);
	for (int y = y0; kind != MARK_NONE && y < y1; y++) {
		memcpy(&view_buf[y * sizeof(rows[0])], rows[kind], sizeof(rows[0]));
	}
	hub_image_begin(SID_TELEPROMPTER, id, MARK_W, MARK_H);
	hub_image_data(SID_TELEPROMPTER, id, 0, (const uint8_t *)view_buf,
		       sizeof(rows[0]) * MARK_H);
	hub_image_end(SID_TELEPROMPTER, id);
}

/* "Elapsed h:mm:ss" (0x575c9c): the time since the countdown ended, 0 before */
static size_t clock_text(char *out, size_t size)
{
	uint32_t s = tp.clock ? (k_uptime_get_32() - tp.clock_ms) / 1000 : 0;

	return snprintf(out, size, TXT_ELAPSED " %u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
}

/* the elapsed time, in the title bar that shows (teleprompt_ui_elapsed_time_update 0x5737b4;
 * it runs on while the script is paused) */
static void clock_draw(void)
{
	char t[32];
	size_t n = clock_text(t, sizeof(t));

	if (tp.shown) {
		hub_set_text(SID_TELEPROMPTER, tp.paused ? C_P_TIME : C_TIME, t, n);
	}
}

/*
 * The title bar (tp_title_pause_show 0x575278). Above the lines: the mode's mark ("M", "A",
 * the AI mark) and the time; while the close question lies over the script the pause mark in
 * the mode's place (0x575340). A paused script: the bar at the bottom with the pause mark,
 * "Pause" and the time. Nothing before the text is up.
 */
static void title(void)
{
	static const char *const letter[] = {
		[MODE_AI] = "", [MODE_MANUAL] = "M", [MODE_AUTO] = "A"};
	bool folded = tp.shown && tp.paused;
	bool up = tp.shown && !tp.paused;
	bool hint = up && tp.hint;
	const char *m = up && !hint ? letter[tp.set.mode] : "";
	char t[32];
	size_t n = clock_text(t, sizeof(t));

	hub_set_text(SID_TELEPROMPTER, C_MODE, m, strlen(m));
	mark(0, hint ? MARK_PAUSE : up && tp.set.mode == MODE_AI ? MARK_AI : MARK_NONE);
	hub_set_text(SID_TELEPROMPTER, C_TIME, t, up ? n : 0);
	mark(1, folded ? MARK_PAUSE : MARK_NONE);
	hub_set_text(SID_TELEPROMPTER, C_P_TEXT, TXT_PAUSE, folded ? strlen(TXT_PAUSE) : 0);
	hub_set_text(SID_TELEPROMPTER, C_P_TIME, t, folded ? n : 0);
}

/*
 * The view goes to a line, not beyond the last screenful. Every move is reported to the app,
 * the ones it asked for too (the text's scroll-end callback 0x574118 -> 0x57407c); a move of
 * no line is none. The cache follows the view. `redraw`: the lines are drawn without a move
 * as well.
 */
static void view(uint32_t line, bool redraw)
{
	bool moved;

	line = MIN(line, top_max());
	moved = line != tp.top;
	tp.top = line;
	if (moved || redraw) {
		draw();
		bar();
	}
	if (moved) {
		focus(line);
		push(TP_SCROLL_SYNC, F_SCROLL, line / PAGE_LINES, line % PAGE_LINES);
	}
}

static void set_paused(bool paused)
{
	if (tp.ui != UI_MAIN || tp.paused == paused) {
		return;
	}
	tp.paused = paused;
	title();
	draw();
	bar();
}

/* ---- the file list ---- */

static void files_drop(void)
{
	k_free(tp.files);
	tp.files = NULL;
	tp.file_n = 0;
}

/*
 * A file's name as its row shows it: what fits NAME_W, ending in "..." when it is cut (the
 * label's LV_LABEL_LONG_DOT); a control character is a blank (the names' text takes the bytes
 * 0x10..0x1f as grey levels). Returns its bytes, *width its px.
 */
static size_t name_put(char *out, const struct tp_file *f, int *width)
{
	size_t n = f->name_len;

	for (size_t i = 0; i < n; i++) {
		out[i] = (uint8_t)f->name[i] < 0x20 ? ' ' : f->name[i];
	}
	*width = hub_text_width(HUB_FONT_BG27, out, n);
	while (*width > NAME_W && n > 0) {
		do {
			n--;
		} while (n > 0 && (out[n] & 0xc0) == 0x80);
		memcpy(&out[n], "...", 3);
		*width = hub_text_width(HUB_FONT_BG27, out, n + 3);
		if (*width <= NAME_W) {
			n += 3;
		}
	}
	return n;
}

/*
 * The list's page as it is now: empty while the app has not sent its list (a G2 draws nothing
 * then: "Menu page created with loading state") and after a file was picked; else the heading
 * and the rows from file_top on. Built anew for every change: the outline of the row in focus
 * moves and follows its name's width.
 */
static int list_show(void)
{
	/* the icon out of focus: the G1's, at ICON_DIM */
	static uint8_t dim[ICON_BYTES];
	struct hub_container_def c[3 + LIST_ROWS] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_HEAD,
		 .flags = HUB_CF_NOWRAP,
		 .x = ROW_PAD,
		 .w = HUB_CANVAS_W - ROW_PAD,
		 .h = HUB_LINE_H,
		 .text = {tp.file_n != 0 ? TXT_SELECT : NULL}},
		{.kind = HUB_KIND_TEXT,
		 .id = C_NAMES,
		 .flags = HUB_CF_NOWRAP | HUB_CF_LEVELS,
		 .line_space = ROW_H - HUB_LINE_H,
		 .x = NAME_X,
		 .y = LIST_Y + (ROW_H - HUB_LINE_H + 1) / 2,
		 .w = NAME_W,
		 .h = (LIST_ROWS - 1) * ROW_H + HUB_LINE_H},
		{.kind = HUB_KIND_TEXT,
		 .id = C_FRAME,
		 .border_width = ROW_BORDER,
		 .border_color = 15,
		 .border_radius = 6,
		 .h = ROW_H},
	};
	const uint8_t *icon = NULL;
	int iw = 0, ih = 0, width;
	size_t len = 0;
	uint8_t n = 3;

	if (tp.file_n == 0) {
		return page_put(c, 1);
	}
	if (resource_manger_get(4, ICON_ID, &iw, &ih, &icon, NULL) != 0 ||
	    (iw + 1) / 2 * ih != ICON_BYTES) {
		icon = NULL;
	}
	for (int i = 0; icon != NULL && i < ICON_BYTES; i++) {
		dim[i] = (icon[i] >> 4) * ICON_DIM / 15 << 4 | (icon[i] & 0x0f) * ICON_DIM / 15;
	}
	for (int k = 0, i = tp.file_top; k < LIST_ROWS && i < tp.file_n; k++, i++) {
		bool sel = i == tp.file_sel;

		if (k != 0) {
			view_buf[len++] = '\n';
		}
		view_buf[len++] = (char)(0x10 + (sel ? 15 : HUB_LEVEL_DIM));
		len += name_put(&view_buf[len], &tp.files[i], &width);
		if (sel) {
			c[2].y = LIST_Y + k * ROW_H;
			c[2].w = NAME_X + width + ROW_PAD + ROW_BORDER;
		}
		if (icon != NULL) {
			c[n++] = (struct hub_container_def){
				.kind = HUB_KIND_IMAGE,
				.id = C_FILE + k,
				.x = ICON_X + (ICON_BOX - iw) / 2,
				.y = LIST_Y + k * ROW_H + (ROW_H - ih) / 2,
				.w = iw,
				.h = ih,
				.img_w = iw,
				.img_h = ih,
				.pixels = sel ? icon : dim,
			};
		}
	}
	c[1].text = (struct hub_str){view_buf, len};
	return page_put(c, n);
}

/*
 * A slide moves the focus by a row, not beyond the list's ends (where a G2's list bounces),
 * and the window follows so that a row before and after the one in focus stays in view where
 * the list has one (teleprompt_ui_action_menu_scroll_up / _down 0x574bb0 / 0x574cf0, the
 * list animation's scroll .14 0x5b4772).
 */
static void list_move(int step)
{
	int to = tp.file_sel + step;
	int rel = to - tp.file_top;

	if (to < 0 || to >= tp.file_n) {
		return;
	}
	tp.file_sel = to;
	if (rel < 2) {
		tp.file_top = MIN(tp.file_top, MAX(to - 1, 0));
	} else if (rel >= LIST_ROWS - 2) {
		tp.file_top = MAX(tp.file_top, MIN(to + 1, tp.file_n - 1) - (LIST_ROWS - 1));
	}
	list_show();
}

/* TelepromptFileInfo {1 fileId, 2 filename} */
static void file_put(struct tp_file *f, const uint8_t *m, uint32_t len)
{
	uint32_t n;
	const uint8_t *s = pb_get_bytes(m, len, 1, &n);

	f->id_len = MIN(n, FILE_ID);
	memcpy(f->id, s, f->id_len);
	s = pb_get_bytes(m, len, 2, &n);
	f->name_len = MIN(n, FILE_NAME);
	memcpy(f->name, s, f->name_len);
}

/*
 * A click names the file in focus to the app (teleprompt_ui_action_file_select 0x574acc):
 * FILE_SELECT {9: {1 fileId}}. The list is cleaned and forgotten; the app's START brings the
 * script.
 */
static void file_pick(void)
{
	const struct tp_file *f;
	struct pb_writer w;
	size_t sub;

	if (tp.file_n == 0) {
		return;
	}
	f = &tp.files[tp.file_sel];
	reply_begin(&w, TP_FILE_SELECT, (uint8_t)(tp.magic + 1));
	sub = pb_sub_begin(&w, F_SELECT);
	pb_put_bytes(&w, 1, f->id, f->id_len);
	pb_sub_end(&w, sub);
	link_notify(SID_TELEPROMPTER, w.buf, w.len);
	files_drop();
	list_show();
}

/* ---- the page comes and goes ---- */

static void tp_event(const struct hub_event *e)
{
	atomic_val_t bit;

	switch (hub_question_event(SID_TELEPROMPTER, e)) {
	case HUB_Q_YES:
		atomic_or(&tp.ev, EV_QUIT);
		link_kick();
		return;
	case HUB_Q_NO:
		/* the title bar's mark follows the question (tp_tick()) */
		link_kick();
		return;
	case HUB_Q_TAKEN:
		return;
	default:
		break;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		bit = EV_CLICK;
		break;
	case HUB_EVT_SCROLL_BOTTOM:
		bit = EV_FWD;
		break;
	case HUB_EVT_SCROLL_TOP:
		bit = EV_REV;
		break;
	case HUB_EVT_DOUBLE_CLICK:
		/* the close question, over the script and over the list (0x573e66 ->
		 * 0x4eee94(1, 6), .14 0x579314): nothing is sent */
		if (tp.ui == UI_MAIN || tp.ui == UI_MENU) {
			hub_question_open(SID_TELEPROMPTER);
			link_kick();
		}
		return;
	case HUB_EVT_ABNORMAL_EXIT:
	case HUB_EVT_SYSTEM_EXIT:
		bit = EV_GONE;
		break;
	case HUB_EVT_FOREGROUND_EXIT:
		bit = EV_COVERED;
		break;
	case HUB_EVT_FOREGROUND_ENTER:
		bit = EV_BACK;
		break;
	default:
		/* a long press does nothing */
		return;
	}
	atomic_or(&tp.ev, bit);
	link_kick();
}

/*
 * The page has gone, or goes now (the G2's display exit, 0x5a809c event 5): the microphone is
 * released and, when the app has not closed the script itself, it is told. What the
 * teleprompter knew is forgotten, the app's global mode too.
 */
static void display_exit(void)
{
	hub_close(SID_TELEPROMPTER);
	sys_menu_clear_app_items(SID_TELEPROMPTER);
	mic_release(SID_TELEPROMPTER);
	if (tp.session) {
		push(TP_STATUS_NOTIFY, F_STATUS, CTRL_CLOSE, 0);
	}
	cache_drop();
	files_drop();
	memset(&tp.set, 0, sizeof(tp.set));
	tp.session = false;
	tp.shown = false;
	tp.paused = false;
	tp.covered = false;
	tp.has_gmode = false;
	tp.ui = UI_NONE;
	tp.armed &= BIT(T_START);
}

/* An end notice (common_exit_prompt_show 0x5a9e80): its text in the middle of the canvas for
 * `ms`, then the page goes. Nothing but the notice's end leaves the CLOSING state. */
static void notice(const char *s, uint32_t ms)
{
	struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = C_NOTICE,
		.flags = HUB_CF_CENTER,
		.w = HUB_CANVAS_W,
		.h = HUB_LINE_H,
		.text = {s, strlen(s)},
	};

	for (const char *nl = strchr(s, '\n'); nl != NULL; nl = strchr(nl + 1, '\n')) {
		c.h += HUB_LINE_H;
	}
	c.y = (HUB_CANVAS_H - c.h) / 2;
	sys_menu_clear_app_items(SID_TELEPROMPTER);
	cache_drop();
	files_drop();
	tp.shown = false;
	if (page_put(&c, 1) != 0) {
		if (tp.ui != UI_NONE) {
			display_exit();
		}
		return;
	}
	tp.ui = UI_CLOSING;
	tp.armed &= BIT(T_START);
	arm(T_EXIT, ms);
}

/*
 * The page leaves (teleprompt UI events MENU_EXIT .14 0x57a8e8, APP_EXIT .14 0x57a9e4): a
 * script through its notice, the file list at once, unless the app closes it or has no
 * script to list.
 */
static void begin_exit(enum exit_reason why, uint32_t code)
{
	switch (why) {
	case EXIT_APP:
		if (code == ERR_DICTATION) {
			notice(TXT_DICTATION, NOTICE_MID + FADE_MS);
		} else {
			notice(code == ERR_FALLBACK ? TXT_SWITCH : TXT_CLOSED, NOTICE_MS + FADE_MS);
		}
		break;
	case EXIT_NO_FILE:
		notice(TXT_NO_FILE, NOTICE_MID + FADE_MS);
		break;
	default:
		if (tp.ui == UI_MENU) {
			display_exit();
		} else if (why == EXIT_TIMEOUT) {
			notice(TXT_LOST, NOTICE_LONG);
		} else {
			notice(TXT_CLOSED, NOTICE_MS);
		}
		break;
	}
}

/* the launch check of a G2 (SVC_Settings_AppLaunchCheck 0x46f402): nothing starts in silent
 * mode or during an update */
static bool may_start(void)
{
	return get_dashboard_state()->display_mode != DISPLAY_SILENT && !link_updating();
}

/*
 * The script's page, empty until its lines are in (teleprompt_ui_action_main_page_create
 * 0x5744bc): START_MS after the START, or at once in the place of the file list. The
 * countdown starts here; the cache is loaded around the start line.
 */
static void main_start(void)
{
	struct hub_container_def c[ARRAY_SIZE(tp_page)];
	uint16_t h = tp.set.lines * TP_PITCH;
	uint16_t top = HUB_CANVAS_H - h;
	uint16_t head = top - TP_GAP - TP_PITCH;
	int x = MAX((HUB_CANVAS_W - (int)tp.set.width) / 2 - 4, 0);

	memcpy(c, tp_page, sizeof(c));
	c[AT_MODE].y = head;
	c[AT_MARK].y = head + MARK_DY;
	c[AT_TIME].y = head;
	c[AT_TEXT].x = x;
	c[AT_TEXT].y = top;
	c[AT_TEXT].w = MIN(tp.set.width, HUB_CANVAS_W - x);
	c[AT_TEXT].h = h;
	c[AT_BAR].y = top;
	c[AT_BAR].h = h;
	if ((tp.ui == UI_NONE && !may_start()) || page_put(c, ARRAY_SIZE(c)) != 0) {
		mic_release(SID_TELEPROMPTER);
		if (tp.ui != UI_NONE) {
			display_exit();
		}
		return;
	}
	files_drop();
	atomic_clear(&tp.ev);
	tp.ui = UI_MAIN;
	tp.top = 0;
	tp.shown = false;
	tp.paused = false;
	tp.hint = false;
	tp.clock = false;
	tp.bar = BAR_NONE;
	memset(tp.mark, MARK_NONE, sizeof(tp.mark));
	memset(tp.ai, 0, sizeof(tp.ai));
	tp.armed &= BIT(T_BEAT);
	/* the glasses' menu over the script ("Close" comes as the close question's YES) */
	tp_menu_set();
	beat();
	arm(T_COUNT, tp.set.countdown_ms);
	cache_drop();
	if (tp.set.pages > 0 && tp.set.total > 0) {
		tp.cache = true;
		tp.ready_hi = MIN(tp.set.start + tp.set.lines + 9, tp.set.total - 1);
		focus(tp.set.start);
	}
}

/* the file list, empty, and the request for the app's scripts ("Request file list") */
static void list_start(void)
{
	files_drop();
	if (list_show() != 0) {
		if (tp.ui != UI_NONE) {
			display_exit();
		}
		return;
	}
	tp.ui = UI_MENU;
	tp_menu_set();
	beat();
	push(TP_FILE_LIST_REQ, F_LIST_REQ, 0, 0);
}

/*
 * The teleprompter started on the glasses, with no script of the app
 * (teleprompt_ui_action_display_menu_page 0x57432c): the file list, or without the phone the
 * notice that the connection is lost ("BLE disconnected, show exit prompt").
 */
static void menu_start(void)
{
	mic_release(SID_TELEPROMPTER);
	if (!may_start()) {
		return;
	}
	atomic_clear(&tp.ev);
	if (!link_active()) {
		notice(TXT_LOST, NOTICE_LONG);
		return;
	}
	list_start();
}

/*
 * "End session" (teleprompt_menu_cb 0x573148, teleprompt_ui_action_end_session 0x575534): the
 * app is told, the script is given up without a notice and is the app's no more, and the
 * file list comes back, asking for the scripts again.
 */
static void end_session(void)
{
	push(TP_END_SESSION, F_END, 0, 0);
	cache_drop();
	mic_release(SID_TELEPROMPTER);
	tp.session = false;
	tp.shown = false;
	tp.paused = false;
	tp.armed &= BIT(T_START) | BIT(T_BEAT);
	list_start();
}

/* ---- commands (teleprompt_fsm.c) ---- */

/* the number fields 1..n-1 of a message into v[1..n-1], 0 when absent as protobuf leaves zeros */
static void nums(const uint8_t *m, uint32_t len, uint32_t *v, uint32_t n)
{
	struct pb_reader r;
	struct pb_field f;

	memset(v, 0, n * sizeof(*v));
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num < n && f.wire == PB_WIRE_VARINT) {
			v[f.num] = f.varint;
		}
	}
}

/*
 * START (teleprompt_action_app_start 0x5abd9a): the script is the app's from now on. Without
 * a page its page is asked for; over the file list it takes the list's place at once; with
 * a script up nothing changes, the settings neither. TelepromptSetting {1 mode,
 * 2 startPageId, 3 startLineId, 4 totalPages, 5 totalLines, 6 displayWidth,
 * 7 scrollIntervalMs, 8 countdownSeconds, 9 displayLines, 10 scrollMode}, corrected as the G2
 * does. AI mode takes the microphone.
 */
static void start(const uint8_t *m, uint32_t len)
{
	const uint8_t *set;
	uint32_t set_len;
	uint32_t v[11];

	if (tp.ui == UI_MAIN) {
		return;
	}
	tp.session = true;
	set = pb_get_bytes(m, len, 2, &set_len);
	if (set != NULL || tp.set.lines == 0) {
		nums(set, set_len, v, ARRAY_SIZE(v));
		tp.set.mode = v[1] <= MODE_AUTO ? v[1] : MODE_MANUAL;
		tp.set.pages = v[4];
		tp.set.total = v[5] == 0 || v[5] > v[4] * PAGE_LINES ? v[4] * PAGE_LINES : v[5];
		tp.set.total = MIN(tp.set.total, UINT16_MAX);
		tp.set.start = (v[2] < v[4] ? v[2] : 0) * PAGE_LINES + (v[3] <= 9 ? v[3] : 0);
		if (tp.set.start >= tp.set.total) {
			tp.set.start = 0;
		}
		tp.set.width = v[6] != 0 ? MIN(v[6], UINT16_MAX) : 567;
		tp.set.step_ms = MAX(v[7], STEP_MIN);
		tp.set.countdown_ms = MIN(v[8], 3600) * 1000;
		tp.set.lines = v[9] >= 5 && v[9] <= 9 ? v[9] : 5;
		tp.set.scroll_mode = v[10] <= SCROLL_DISABLED ? v[10] : 0;
	}
	if (tp.set.mode == MODE_AI) {
		mic_acquire(SID_TELEPROMPTER);
	} else {
		mic_release(SID_TELEPROMPTER);
	}
	if (tp.ui == UI_MENU) {
		main_start();
	} else if (!tp.start) {
		tp.start = true;
		arm(T_START, START_MS);
	}
}

/* TelepromptControl {1 cmd, 2 startSettings, 3 errCode} */
static void control(const uint8_t *m, uint32_t len)
{
	switch (pb_get_varint(m, len, 1, 0)) {
	case CTRL_START:
		start(m, len);
		break;
	case CTRL_PAUSE:
		set_paused(true);
		break;
	case CTRL_RESUME:
		set_paused(false);
		break;
	default: /* CTRL_CLOSE */
		/* the session is the app's no more: no STATUS_NOTIFY at the exit (0x5ac32e); the
		 * script and the file list both leave through the notice; the settings and the
		 * global mode are forgotten in every state */
		tp.session = false;
		if (tp.ui == UI_MAIN || tp.ui == UI_MENU) {
			begin_exit(EXIT_APP, pb_get_varint(m, len, 3, 0));
		}
		memset(&tp.set, 0, sizeof(tp.set));
		tp.has_gmode = false;
		break;
	}
}

/*
 * TelepromptPageData {1 pageId, 2 pageLineCount, 3 pageText}: any page of the script that is
 * not there is kept, asked for or not (teleprompt_line_cache_on_page_data 0x5ab3dc). The text
 * comes up when the lines around the start line are in, with the view at the start line.
 */
static void page_data(const uint8_t *m, uint32_t len)
{
	uint32_t page = pb_get_varint(m, len, 1, 0);
	struct tp_slot *s = slot_of(page);
	uint32_t n = 0;
	const uint8_t *text = pb_get_bytes(m, len, 3, &n);
	char *copy;
	uint32_t p;

	if (!tp.cache || page >= tp.set.pages || loaded(page)) {
		return;
	}
	copy = k_malloc(MAX(n, 1));
	if (copy == NULL) {
		return;
	}
	if (n > 0) {
		memcpy(copy, text, n);
	}
	k_free(s->text);
	s->text = copy;
	s->len = n;
	s->page = page;
	s->state = SLOT_LOADED;
	if (!tp.shown) {
		p = (tp.set.start > 10 ? tp.set.start - 10 : 0) / PAGE_LINES;
		while (p <= tp.ready_hi / PAGE_LINES && p < tp.set.pages && loaded(p)) {
			p++;
		}
		if (p > tp.ready_hi / PAGE_LINES || p >= tp.set.pages) {
			tp.shown = true;
			title();
			report_range();
			view(tp.set.start, true);
			return;
		}
	} else if (page * PAGE_LINES < tp.top + tp.set.lines &&
		   page * PAGE_LINES + PAGE_LINES > tp.top) {
		draw();
	}
	report_range();
}

/*
 * TelepromptFileList {1 files, 2 menuConfig {1 mode}} (teleprompt_action_file_list 0x5ac3bc,
 * .14 0x5b1fc8). Its mode, if it is one, is the global mode from now on. The files are for
 * the file list alone, while no script is the app's: they replace the ones shown, the first
 * in focus; a list without a file ends the teleprompter with its notice. In every other
 * state the list is not kept: the file list asks for it when it opens. (A list that comes
 * while the teleprompter is closed was refused, taken(); it gets here for its mode.)
 */
static void file_list(const uint8_t *m, uint32_t len)
{
	uint32_t cfg_len;
	const uint8_t *cfg = pb_get_bytes(m, len, 2, &cfg_len);
	uint32_t mode = pb_get_varint(cfg, cfg_len, 1, 0);
	struct pb_reader r;
	struct pb_field f;
	uint8_t n = 0;

	if (cfg != NULL && mode <= MODE_AUTO) {
		tp.gmode = mode;
		tp.has_gmode = true;
	}
	if (tp.ui != UI_MENU || tp.session) {
		return;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		n += f.num == 1 && f.wire == PB_WIRE_BYTES;
	}
	if (n == 0) {
		begin_exit(EXIT_NO_FILE, 0);
		return;
	}
	files_drop();
	tp.files = k_malloc(n * sizeof(*tp.files));
	if (tp.files == NULL) {
		return;
	}
	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f) && tp.file_n < n) {
		if (f.num == 1 && f.wire == PB_WIRE_BYTES) {
			file_put(&tp.files[tp.file_n++], f.data, f.len);
		}
	}
	tp.file_sel = 0;
	tp.file_top = 0;
	tp_menu_mode(tp_menu[0].pending);
	list_show();
}

/*
 * Whether the G2 takes the command (teleprompt_data_recv_handler 0x5a7c74, .14 0x5b3770): the
 * ones it knows; a START not while a page leaves; the heartbeat only with a page that stays
 * (teleprompt_action_heartbeat 0x5ac82c); the global mode (command 5, firmware 2.3.2.14) only
 * over the file list with no script of the app, and only a mode there is
 * (teleprompt_action_global_mode_update .14 0x5b2700, teleprompt_global_mode_set .14 0x5b16e4);
 * the file list only while the teleprompter is up or about to be.
 * `v`: field 1 of the command's message.
 */
static bool taken(uint32_t cmd, uint32_t v)
{
	switch (cmd) {
	case TP_CONTROL:
		return v == CTRL_START ? tp.ui != UI_CLOSING : v >= CTRL_PAUSE && v <= CTRL_CLOSE;
	case TP_HEARTBEAT:
		return tp.ui == UI_MENU || tp.ui == UI_MAIN;
	case TP_GLOBAL_MODE:
		return tp.ui == UI_MENU && !tp.session && v <= MODE_AUTO;
	case TP_FILE_LIST:
		/* the G2 has a place for the list from the app's START or its page's start to
		 * the page's exit (teleprompt_file_list_alloc .14 0x5b5754 in 0x5b193c and
		 * 0x5b3c94, freed at "Teleprompt display exit"); without it the list is
		 * refused (teleprompt_file_list_update .14 0x5b57e0, "file list unavailable") */
		return tp.ui != UI_NONE || tp.start || tp.session;
	case TP_PAGE_DATA:
	case TP_AI_SYNC:
	case TP_SCROLL_SYNC:
	case TP_MODE_SWITCH_RSP:
		return true;
	default:
		return false;
	}
}

/*
 * The app's answer to the menu's scroll mode; without a request it is ignored. errCode 0:
 * the mode is in force, else it stays as it was (0x5758ac). A script
 * (teleprompt_ui_action_mode_applied 0x5756a8): the microphone for AI only, the auto scroll
 * for AUTO only, the AI position forgotten, the title bar's mark changed. The file list
 * (.14 0x57aea4): the mode is the global one.
 */
static void mode_answer(uint32_t err)
{
	uint8_t mode = tp_menu[0].pending;

	if (mode == SYS_MENU_NONE) {
		return;
	}
	tp.armed &= ~BIT(T_SWITCH);
	if (err == 0 && tp.ui == UI_MENU) {
		tp.gmode = mode;
		tp.has_gmode = true;
	} else if (err == 0 && tp.ui == UI_MAIN) {
		tp.set.mode = mode;
		if (mode == MODE_AI) {
			mic_acquire(SID_TELEPROMPTER);
		} else {
			mic_release(SID_TELEPROMPTER);
		}
		tp.armed &= ~BIT(T_STEP);
		if (mode == MODE_AUTO && !(tp.armed & BIT(T_COUNT))) {
			arm(T_STEP, tp.set.step_ms);
		}
		memset(tp.ai, 0, sizeof(tp.ai));
		title();
		draw();
	}
	tp_menu_mode(SYS_MENU_NONE);
}

/* what a command that was taken does; `m` is its sub-message */
static void act(uint32_t cmd, const uint8_t *m, uint32_t len)
{
	uint32_t v[4];
	uint32_t line;

	nums(m, len, v, ARRAY_SIZE(v));
	line = v[1] * PAGE_LINES + v[2];
	switch (cmd) {
	case TP_CONTROL:
		control(m, len);
		break;
	case TP_FILE_LIST:
		file_list(m, len);
		break;
	case TP_PAGE_DATA:
		page_data(m, len);
		break;
	case TP_AI_SYNC:
		/* only in AI mode with the script up (teleprompt_action_ai_sync 0x5ac5d4); the
		 * line before the reader's is the first shown (0x574f20) */
		if (tp.set.mode == MODE_AI && tp.ui == UI_MAIN) {
			memcpy(tp.ai, &v[1], sizeof(tp.ai));
			if (tp.set.total > 0) {
				view(line > 0 ? line - 1 : 0, true);
			}
		}
		break;
	case TP_GLOBAL_MODE:
		/* "app global mode update applied": the list's menu shows it
		 * (teleprompt_ui_action_global_mode_update .14 0x57b09c) */
		tp.gmode = v[1];
		tp.has_gmode = true;
		tp_menu_mode(tp_menu[0].pending);
		break;
	case TP_SCROLL_SYNC:
		/* a line past the script's end is ignored (0x575004) */
		if (tp.ui == UI_MAIN && line < tp.set.total) {
			view(line, false);
		}
		break;
	case TP_MODE_SWITCH_RSP:
		mode_answer(v[1]);
		break;
	default:
		break;
	}
}

static void handle_teleprompter(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				uint32_t magic)
{
	static const uint8_t fields[] = {0, F_CTRL, F_FILE_LIST, F_PAGE, F_AI_SYNC, F_GLOBAL};
	uint32_t now = k_uptime_get_32();
	uint32_t field = cmd < ARRAY_SIZE(fields)     ? fields[cmd]
			 : cmd == TP_MODE_SWITCH_RSP ? F_MODE_RSP
						     : F_SCROLL;
	const uint8_t *m;
	uint32_t len = 0;
	bool ok;

	if (!g2_header_fits(cmd, magic) ||
	    !pb_limits_ok(msg->payload, msg->len, tp_limits, ARRAY_SIZE(tp_limits))) {
		/* it does not decode: refused, with the magic read before the decoder gave up */
		reply_result(msg, TP_COMM_RESP, g2_header_fits(cmd, magic) ? magic : 0, F_RESP, 1,
			     ERR_FAIL);
		return;
	}
	if (magic == tp.magic && now - tp.magic_ms < REPEAT_MS) {
		reply_result(msg, TP_COMM_RESP, magic, F_RESP, 1, 0);
		return;
	}
	tp.magic = magic;
	tp.magic_ms = now;
	m = pb_get_bytes(msg->payload, msg->len, field, &len);
	ok = taken(cmd, pb_get_varint(m, len, 1, 0));
	/* answered first: what the command leads to is pushed after it, as the G2's page
	 * does it */
	reply_result(msg, TP_COMM_RESP, magic, F_RESP, 1, ok ? 0 : ERR_FAIL);
	if (ok || cmd == TP_FILE_LIST) {
		/* a refused list still leaves its mode (teleprompt_action_file_list sets it
		 * before it looks for the list's place) */
		act(cmd, m, len);
	}
	if (ok) {
		beat(); /* every message taken restarts the watchdog (0x5a7bb4) */
	}
}

/* ---- the BLE work thread's turn ---- */

static void timers(void)
{
	if (due(T_START)) {
		/* the page that comes up is the script's while the script is the app's, else
		 * (a START that its CLOSE followed at once) the file list's (the G2's display
		 * startup 0x5a809c event 2: APP_START or MENU_START) */
		tp.start = false;
		if (tp.session) {
			main_start();
		} else {
			menu_start();
		}
	}
	if (tp.ui == UI_NONE) {
		return;
	}
	if (due(T_EXIT)) {
		display_exit();
		return;
	}
	if (due(T_BEAT)) {
		begin_exit(EXIT_TIMEOUT, 0);
	}
	if (due(T_LOAD)) {
		preload();
	}
	if (due(T_SWITCH)) {
		tp_menu_mode(SYS_MENU_NONE);
	}
	/* teleprompt_timer_mgr_process_auto_reflash 0x5a883e: when the countdown is over the
	 * elapsed time starts, and in AUTO mode a line every scrollIntervalMs unless the script
	 * is paused */
	if (due(T_COUNT)) {
		tp.clock = true;
		tp.clock_ms = k_uptime_get_32();
		arm(T_CLOCK, CLOCK_MS);
		if (tp.set.mode == MODE_AUTO) {
			arm(T_STEP, tp.set.step_ms);
		}
	}
	if (due(T_CLOCK)) {
		arm(T_CLOCK, CLOCK_MS);
		clock_draw();
	}
	if (due(T_STEP)) {
		arm(T_STEP, tp.set.step_ms);
		if (!tp.paused && tp.set.scroll_mode != SCROLL_DISABLED) {
			view(tp.top + 1, false);
		}
	}
}

/*
 * A click or a slide on the page. The script (0x573e66): a click pauses or resumes, in every
 * mode, and the app is told (teleprompt_ui_pause_notify_send 0x573266); a slide moves the
 * view, forward or back, unless the script is paused or its scroll mode is DISABLED: a screen
 * in PAGINATION mode, else (the G2 goes by the slide's length) a screen less the line that
 * stays in view. The file list (.14 0x579314): a click picks the file in focus, a slide moves
 * the focus.
 */
static void input(atomic_val_t ev)
{
	uint32_t step = tp.set.lines - (tp.set.scroll_mode != SCROLL_PAGINATION);

	beat();
	if (tp.ui == UI_MENU) {
		if (ev & EV_CLICK) {
			file_pick();
		} else {
			list_move(ev & EV_FWD ? 1 : -1);
		}
	} else if (ev & EV_CLICK) {
		set_paused(!tp.paused);
		push(TP_STATUS_NOTIFY, F_STATUS, tp.paused ? CTRL_PAUSE : CTRL_RESUME, 0);
	} else if (!tp.paused && tp.set.scroll_mode != SCROLL_DISABLED) {
		view(ev & EV_FWD ? tp.top + step : tp.top - MIN(tp.top, step), false);
	}
}

/*
 * The page's events and the time-outs. A page that went without us (replaced by another
 * app's, closed by the system) and one that silent mode hides (SilentMode_SetStatusFromApp
 * 0x46e724 stops the display) is the display's exit. While something else covers the page
 * the watchdog rests (0x5a7dc6, events 0x42 / 0x43).
 */
static void tp_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&tp.ev);
	uint32_t now, next = UINT32_MAX;
	bool ask;

	if ((ev & EV_MENU) && tp.ui == UI_NONE && !tp.start) {
		menu_start();
		ev = 0;
	}
	if (tp.ui != UI_NONE) {
		if ((ev & EV_GONE) ||
		    ((ev & EV_COVERED) && get_dashboard_state()->display_mode == DISPLAY_SILENT)) {
			display_exit();
			ev = 0;
		}
		if (ev & EV_COVERED) {
			tp.covered = true;
			tp.armed &= ~BIT(T_BEAT);
		}
		if (ev & EV_BACK) {
			tp.covered = false;
			beat();
		}
		if ((ev & EV_QUIT) && (tp.ui == UI_MAIN || tp.ui == UI_MENU)) {
			begin_exit(EXIT_USER, 0);
			ev = 0;
		}
		if ((ev & EV_END) && tp.ui == UI_MAIN) {
			end_session();
			ev = 0;
		}
		/* the pause mark stands in the mode's place while the close question lies over
		 * the script (0x575340, 0x57536e) */
		ask = tp.ui == UI_MAIN && hub_question_up(SID_TELEPROMPTER);
		if (tp.ui == UI_MAIN && ask != tp.hint) {
			tp.hint = ask;
			title();
		}
		/* a mode other than the one in force is asked of the app (0x573148) */
		if ((ev & EV_MODE) && (tp.ui == UI_MAIN || tp.ui == UI_MENU) &&
		    tp_menu[0].pending == SYS_MENU_NONE && tp_want != menu_mode()) {
			tp_menu_mode(tp_want);
			push(TP_MODE_SWITCH_REQ, F_MODE_REQ, tp_want, 0);
			arm(T_SWITCH, SWITCH_MS);
		}
		if ((ev & (EV_CLICK | EV_FWD | EV_REV)) && (tp.ui == UI_MAIN || tp.ui == UI_MENU)) {
			input(ev);
		}
	}
	timers();
	now = k_uptime_get_32();
	for (int t = 0; t < T_TIMERS; t++) {
		if (tp.armed & BIT(t)) {
			next = MIN(next, (uint32_t)MAX((int32_t)(tp.at[t] - now), 1));
		}
	}
	if (next != UINT32_MAX) {
		k_timer_start(&tp_timer, K_MSEC(next), K_NO_WAIT);
	}
}

/* ui/sys_pages.c, ui/screen_task.c: the start is tp_tick()'s (menu_start()) */
void teleprompter_menu_start(void)
{
	atomic_or(&tp.ev, EV_MENU);
	link_kick();
}

G2_SERVICE_DEFINE(teleprompter, .sid = SID_TELEPROMPTER, .handle = handle_teleprompter,
		  .tick = tp_tick);
