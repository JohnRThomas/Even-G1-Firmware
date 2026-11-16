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
 * The page shows displayLines lines at the bottom of the canvas, one row a line (the app wraps
 * the script at displayWidth), and a title row above them.
 *
 * A double click opens the G2's close question (ui/hub/hub_question.h, a system page over
 * the script; its YES is EXIT_USER of begin_exit()). The glasses' menu over the script has
 * the scroll mode (168, answered by 169). Not here yet: its "End session" (170) and the file
 * list a script is started from on the glasses (162, 163).
 *
 * Runs on the master (the hub's pages are the master's). Requests come on the BLE work thread;
 * the page's events and the time-outs are handed to tp_tick() there, which is the only other
 * place that changes the state or sends.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "drivers/mic/dmic.h"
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
	TP_PAGE_REQUEST = 164,
	TP_SCROLL_SYNC = 165,
	TP_COMM_RESP = 166,
	TP_LOAD_DONE = 167,
	TP_MODE_SWITCH_REQ = 168,
	TP_MODE_SWITCH_RSP = 169,
	TP_HEARTBEAT = 255,
};

enum tp_field { /* TelepromptDataPackage */
	F_CTRL = 3,
	F_PAGE = 5,
	F_AI_SYNC = 6,
	F_STATUS = 7,
	F_REQUEST = 10,
	F_SCROLL = 11,
	F_RESP = 12,
	F_LOAD_DONE = 14,
	F_MODE_REQ = 15, /* TelepromptModeSwitchRequest {1 mode} */
	F_MODE_RSP = 16, /* TelepromptModeSwitchResponse {1 errCode} */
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

#define SCROLL_DISABLED 2 /* TelepromptScrollMode */
#define ERR_FAIL        1 /* TELEPROMPT_ERR_FAIL */
#define ERR_FALLBACK    5 /* TELEPROMPT_ERR_FALLBACK_FAIL, in the app's CLOSE */

/* what a G2 takes (descriptor 0x7b3190) */
static const struct pb_limit tp_limits[] = {
	{{4, 1}, PB_LIM_COUNT, 20},     /* fileList.files */
	{{4, 1, 1}, PB_LIM_BYTES, 64},  /* its fileId */
	{{4, 1, 2}, PB_LIM_BYTES, 128}, /* its filename */
	{{5, 3}, PB_LIM_BYTES, 1024},   /* pageData.pageText */
	{{9, 1}, PB_LIM_BYTES, 64},     /* fileSelect.fileId */
};

/* ---- times (ms) ---- */

#define REPEAT_MS   3000  /* the same magic within this: the app's repeat */
#define START_MS    500   /* AsyncRequestDisplayStartUp(6, 500) */
#define BEAT_MS     20000 /* teleprompt_heartbeat_check 0x5a7bca */
/* an end notice (common_exit_prompt_show 0x5a9e80): 250 ms in, held 750 or 5000, 250 ms
 * out; the app's close fades the script out first, 250 ms */
#define NOTICE_MS   1250
#define FADE_MS     250
#define NOTICE_LONG 5500
#define STEP_MIN    800   /* the shortest scrollIntervalMs */
/* teleprompt_line_cache.c: the same page is not asked for twice within 500 ms; one asked
 * for and not received is asked for again after 5 s, by a timer of 2.5 s */
#define DEBOUNCE_MS 500
#define RETRY_MS    5000
#define PRELOAD_MS  2500
#define SWITCH_MS   6600  /* "teleprompt mode switch timeout" (0x573112) */

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

/* the G2's texts (English) */
#define TXT_PAUSE  "Pause"
#define TXT_CLOSED "Teleprompt closed"
#define TXT_SWITCH "Switch failed, Teleprompt closed."
#define TXT_LOST   "Connection lost. To continue please\nreconnect your glasses to the app."

/* ---- the page ---- */

enum tp_container {
	C_TITLE = 1, /* the title row: the pause mark */
	C_TEXT = 2,  /* the lines shown */
};

#define PAGE_LINES 10   /* lines of a page */
#define BAND_PAGES 5    /* pages kept loaded before and after the view */
#define TP_SLOTS   20   /* pages kept at once (slot = page % 20) */
#define VIEW_CAP   1024 /* bytes of the lines shown */

/* the script's lines at the bottom of the canvas (y and h follow displayLines), the title
 * row 8 px above them as on a G2 */
#define TP_TEXT_AT 1
/* the G2's script view (0x5744bc; rendering_spec.md part (c)): the lines 28 px apart (line
 * space 1) at the bottom, short of the scroll track at the right edge; the status row 8 px
 * above them */
#define TP_PITCH (HUB_LINE_H + 1)
static const struct hub_container_def tp_page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_NOWRAP,
	 .w = HUB_CANVAS_W,
	 .h = TP_PITCH,
	 .cap = 16},
	{.kind = HUB_KIND_TEXT,
	 .id = C_TEXT,
	 .line_space = 1,
	 .w = 567,
	 .cap = VIEW_CAP},
};

/* an end notice: centred */
static const struct hub_container_def notice_page[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_TITLE,
	 .flags = HUB_CF_CENTER,
	 .y = 4 * HUB_LINE_H,
	 .w = HUB_CANVAS_W,
	 .h = 3 * HUB_LINE_H,
	 .cap = 80},
};

/* ---- state (BLE work thread) ---- */

enum ui_state { /* the G2's teleprompt UI states (0x573212) */
	UI_NONE,
	UI_MENU, /* the file list: not on this hardware yet */
	UI_MAIN, /* the script */
	UI_CLOSING,
};

/* why the script leaves (the UI events MENU_EXIT with its value, APP_EXIT) */
enum exit_reason {
	EXIT_USER,    /* the close question's YES */
	EXIT_TIMEOUT, /* nothing from the app for BEAT_MS */
	EXIT_APP,     /* the app's CLOSE, with its error code */
};

enum timer {
	T_START, /* the page comes up */
	T_BEAT,  /* the watchdog */
	T_EXIT,  /* the end notice is over */
	T_COUNT, /* the countdown is over */
	T_STEP,  /* the auto scroll's next line */
	T_LOAD,  /* the line cache's look at what is missing */
	T_SWITCH, /* the app did not answer the menu's scroll mode */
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

/* page events for tp_tick(); the G2's gestures on this hardware's touch bars: the right
 * bar's tap is the click, the left bar's the slide forward (there is none back) */
#define EV_CLICK   BIT(0)
#define EV_SLIDE   BIT(1)
#define EV_GONE    BIT(2) /* the page was closed by someone else */
#define EV_COVERED BIT(3) /* something else took the panel */
#define EV_BACK    BIT(4) /* the page is on the panel (again) */
#define EV_QUIT    BIT(5) /* the close question's YES */
#define EV_MODE    BIT(6) /* the glasses' menu: a scroll mode (tp_want) */

static struct {
	atomic_t ev;
	uint8_t magic;    /* of the last message that was not a repeat */
	uint8_t ui;       /* enum ui_state */
	uint8_t armed;    /* BIT(enum timer) */
	bool start;       /* the page is about to come up */
	bool session;     /* started by the app and not closed by it: the exit is reported */
	bool shown;       /* the text is up (the G2's LOADING_DONE) */
	bool paused;
	bool covered;     /* the watchdog rests */
	bool cache;       /* the line cache is set up */
	bool focused;     /* focus is valid */
	bool reported;    /* done_lo..done_hi was reported */
	uint32_t magic_ms;
	uint32_t at[T_TIMERS];
	struct { /* TelepromptSetting, as the G2 corrects it */
		uint8_t mode;
		uint8_t scroll_mode;
		uint8_t lines; /* displayLines */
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
} tp;

static char view_buf[VIEW_CAP];

/*
 * The script's entry in the glasses' menu (ui/sys_menu.h; a G2's menu_set_custom 0x572ff8):
 * "Scroll mode" with the three modes, the one in force marked. A mode picked is asked of the
 * app (OS_REQUEST_MODE_SWITCH 168, teleprompt_menu_cb 0x573148) and waits for its answer (169)
 * or SWITCH_MS. A G2's second entry, "End session", leads to its file list, which is not
 * here.
 */
static const char *const tp_modes[] = {"AI", "Manual", "Auto"};
static struct sys_menu_item tp_menu[] = {
	{.name = "Scroll mode",
	 .options = tp_modes,
	 .option_count = ARRAY_SIZE(tp_modes),
	 .id = 1,
	 .checked = SYS_MENU_NONE,
	 .pending = SYS_MENU_NONE},
};
static uint8_t tp_want; /* the mode picked */

static void tp_menu_pick(uint8_t id, int option)
{
	tp_want = (uint8_t)option;
	atomic_or(&tp.ev, EV_MODE);
	link_kick();
}

/* the entry's marks: the mode in force and the one asked for */
static void tp_menu_mode(uint8_t pending)
{
	tp_menu[0].checked = tp.set.mode;
	tp_menu[0].pending = pending;
	sys_menu_update(SID_TELEPROMPTER);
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
	if (tp.ui == UI_MAIN && !tp.covered) {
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

static uint32_t top_max(void)
{
	return tp.set.total > tp.set.lines ? tp.set.total - tp.set.lines : 0;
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
	hub_set_text(SID_TELEPROMPTER, C_TITLE, TXT_PAUSE, paused ? strlen(TXT_PAUSE) : 0);
	draw();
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
	case HUB_Q_TAKEN:
		return;
	default:
		break;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		bit = e->lens == HUB_LENS_LEFT ? EV_SLIDE : EV_CLICK;
		break;
	case HUB_EVT_DOUBLE_CLICK:
		/* the close question (0x573e66 -> 0x4eee94(1, 6)): nothing is sent */
		if (tp.ui == UI_MAIN) {
			hub_question_open(SID_TELEPROMPTER);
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
 * released and, when the app has not closed the script itself, it is told.
 */
static void display_exit(void)
{
	hub_close(SID_TELEPROMPTER);
	mic_release(SID_TELEPROMPTER);
	if (tp.session) {
		push(TP_STATUS_NOTIFY, F_STATUS, CTRL_CLOSE, 0);
	}
	cache_drop();
	tp.session = false;
	tp.shown = false;
	tp.paused = false;
	tp.covered = false;
	tp.ui = UI_NONE;
	tp.armed &= BIT(T_START);
}

/* The script leaves through its notice (teleprompt UI events MENU_EXIT 0x5753f4, APP_EXIT
 * 0x5754bc); nothing but the notice's end leaves the CLOSING state. */
static void begin_exit(enum exit_reason why, uint32_t code)
{
	const char *s = TXT_CLOSED;
	uint32_t ms = NOTICE_MS;

	if (why == EXIT_TIMEOUT) {
		s = TXT_LOST;
		ms = NOTICE_LONG;
	} else if (why == EXIT_APP) {
		s = code == ERR_FALLBACK ? TXT_SWITCH : s;
		ms += FADE_MS;
	}
	cache_drop();
	tp.shown = false;
	if (hub_rebuild(SID_TELEPROMPTER, notice_page, ARRAY_SIZE(notice_page)) != 0) {
		display_exit();
		return;
	}
	hub_set_text(SID_TELEPROMPTER, C_TITLE, s, strlen(s));
	tp.ui = UI_CLOSING;
	tp.armed &= BIT(T_START);
	arm(T_EXIT, ms);
}

/*
 * START_MS after the START: the launch check of a G2 (SVC_Settings_AppLaunchCheck 0x46f402:
 * nothing starts in silent mode or during an update), then the script's page, empty until
 * its lines are in (teleprompt_ui_action_main_page_create 0x5744bc). The countdown starts
 * here; the cache is loaded around the start line.
 */
static void display_start(void)
{
	struct hub_container_def c[ARRAY_SIZE(tp_page)];
	struct GlassesState *gs = get_dashboard_state();
	uint16_t h = tp.set.lines * TP_PITCH;

	tp.start = false;
	/* a script closed again before its page came up would be the G2's file list */
	if (!tp.session) {
		mic_release(SID_TELEPROMPTER);
		return;
	}
	memcpy(c, tp_page, sizeof(c));
	c[TP_TEXT_AT].h = h;
	c[TP_TEXT_AT].y = HUB_CANVAS_H - h;
	c[0].y = c[TP_TEXT_AT].y - TP_PITCH - 8;
	if (gs->display_mode == DISPLAY_SILENT || link_updating() ||
	    hub_open_containers(SID_TELEPROMPTER, c, ARRAY_SIZE(c), 0, tp_event) != 0) {
		mic_release(SID_TELEPROMPTER);
		return;
	}
	/* the glasses' menu over the script ("Close" comes as the close question's YES) */
	tp_menu_mode(SYS_MENU_NONE);
	sys_menu_set_app_items(SID_TELEPROMPTER, tp_menu, ARRAY_SIZE(tp_menu), 0, tp_menu_pick);
	atomic_clear(&tp.ev);
	tp.ui = UI_MAIN;
	tp.top = 0;
	memset(tp.ai, 0, sizeof(tp.ai));
	beat();
	arm(T_COUNT, tp.set.countdown_ms);
	cache_drop();
	if (tp.set.pages > 0 && tp.set.total > 0) {
		tp.cache = true;
		tp.ready_hi = MIN(tp.set.start + tp.set.lines + 9, tp.set.total - 1);
		focus(tp.set.start);
	}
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
 * START (teleprompt_action_app_start 0x5abd9a) without a page: the script is the app's from
 * now on and its page is asked for; with the script up nothing changes, the settings
 * neither. TelepromptSetting {1 mode, 2 startPageId, 3 startLineId, 4 totalPages,
 * 5 totalLines, 6 displayWidth, 7 scrollIntervalMs, 8 countdownSeconds, 9 displayLines,
 * 10 scrollMode}, corrected as the G2 does. AI mode takes the microphone.
 */
static void start(const uint8_t *m, uint32_t len)
{
	const uint8_t *set;
	uint32_t set_len;
	uint32_t v[11];

	if (tp.ui != UI_NONE) {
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
	if (!tp.start) {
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
		/* the session is the app's no more: no STATUS_NOTIFY at the exit (0x5ac32e) */
		tp.session = false;
		if (tp.ui == UI_MAIN) {
			begin_exit(EXIT_APP, pb_get_varint(m, len, 3, 0));
		}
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
 * Whether the G2 takes the command (teleprompt_data_recv_handler 0x5a7c74): the ones it
 * knows; a START not while a script leaves; the heartbeat only with a page that stays
 * (teleprompt_action_heartbeat 0x5ac82c). Command 5 is the app 2.4.0's: firmware 2.3.0.24
 * does not know it (errCode 1); it is taken as the app defines it.
 */
static bool taken(uint32_t cmd, uint32_t ctrl)
{
	switch (cmd) {
	case TP_CONTROL:
		return ctrl == CTRL_START ? tp.ui != UI_CLOSING
					  : ctrl >= CTRL_PAUSE && ctrl <= CTRL_CLOSE;
	case TP_HEARTBEAT:
		return tp.ui == UI_MENU || tp.ui == UI_MAIN;
	case TP_FILE_LIST:
	case TP_PAGE_DATA:
	case TP_AI_SYNC:
	case TP_GLOBAL_MODE:
	case TP_SCROLL_SYNC:
	case TP_MODE_SWITCH_RSP:
		return true;
	default:
		return false;
	}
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
	case TP_SCROLL_SYNC:
		/* a line past the script's end is ignored (0x575004) */
		if (tp.ui == UI_MAIN && line < tp.set.total) {
			view(line, false);
		}
		break;
	case TP_MODE_SWITCH_RSP:
		/* the answer to the menu's scroll mode; without a request it is ignored. errCode
		 * 0: the mode is in force (teleprompt_ui_action_mode_applied 0x5756a8: the
		 * microphone for AI only, the auto scroll for AUTO only, the AI position
		 * forgotten); else it stays as it was (0x5758ac) */
		if (tp_menu[0].pending == SYS_MENU_NONE) {
			break;
		}
		tp.armed &= ~BIT(T_SWITCH);
		if (v[1] == 0) {
			tp.set.mode = tp_menu[0].pending;
			if (tp.set.mode == MODE_AI) {
				mic_acquire(SID_TELEPROMPTER);
			} else {
				mic_release(SID_TELEPROMPTER);
			}
			tp.armed &= ~BIT(T_STEP);
			if (tp.set.mode == MODE_AUTO && !(tp.armed & BIT(T_COUNT))) {
				arm(T_STEP, tp.set.step_ms);
			}
			memset(tp.ai, 0, sizeof(tp.ai));
		}
		tp_menu_mode(SYS_MENU_NONE);
		break;
	default:
		/* the file list is for the G2's file list, which this firmware does not have
		 * yet: not kept */
		break;
	}
}

static void handle_teleprompter(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				uint32_t magic)
{
	static const uint8_t fields[] = {0, F_CTRL, 0, F_PAGE, F_AI_SYNC};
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
	if (ok) {
		act(cmd, m, len);
		beat(); /* every message taken restarts the watchdog (0x5a7bb4) */
	}
}

/* ---- the BLE work thread's turn ---- */

static void timers(void)
{
	if (due(T_START)) {
		display_start();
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
	/* teleprompt_timer_mgr_process_auto_reflash 0x5a883e: after the countdown, in AUTO
	 * mode, a line every scrollIntervalMs unless the script is paused */
	if (due(T_COUNT) && tp.set.mode == MODE_AUTO) {
		arm(T_STEP, tp.set.step_ms);
	}
	if (due(T_STEP)) {
		arm(T_STEP, tp.set.step_ms);
		if (!tp.paused && tp.set.scroll_mode != SCROLL_DISABLED) {
			view(tp.top + 1, false);
		}
	}
}

/*
 * The page's events and the time-outs. A page that went without us (replaced by another
 * app's, closed by the system) and one that silent mode hides (SilentMode_SetStatusFromApp
 * 0x46e724 stops the display) is the display's exit. A click pauses or resumes, in every
 * mode, and the app is told (0x573e66, teleprompt_ui_pause_notify_send 0x573266). A slide
 * moves the view unless the script is paused or its scroll mode is DISABLED: a screen in
 * PAGINATION mode, else (the G2 goes by the slide's length) a screen less the line that stays
 * in view. While something else covers the page the watchdog rests (0x5a7dc6, events 0x42 /
 * 0x43).
 */
static void tp_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&tp.ev);
	uint32_t now, next = UINT32_MAX;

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
		if ((ev & EV_QUIT) && tp.ui == UI_MAIN) {
			begin_exit(EXIT_USER, 0);
			ev = 0;
		}
		if ((ev & (EV_CLICK | EV_SLIDE)) && tp.ui == UI_MAIN) {
			beat();
		}
		if ((ev & EV_MODE) && tp.ui == UI_MAIN && tp_menu[0].pending == SYS_MENU_NONE) {
			tp_menu_mode(tp_want);
			push(TP_MODE_SWITCH_REQ, F_MODE_REQ, tp_want, 0);
			arm(T_SWITCH, SWITCH_MS);
		}
		if ((ev & EV_CLICK) && tp.ui == UI_MAIN) {
			set_paused(!tp.paused);
			push(TP_STATUS_NOTIFY, F_STATUS, tp.paused ? CTRL_PAUSE : CTRL_RESUME, 0);
		} else if ((ev & EV_SLIDE) && tp.ui == UI_MAIN && !tp.paused &&
			   tp.set.scroll_mode != SCROLL_DISABLED) {
			view(tp.top + tp.set.lines - (tp.set.scroll_mode == 0), false);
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

G2_SERVICE_DEFINE(teleprompter, .sid = SID_TELEPROMPTER, .handle = handle_teleprompter,
		  .tick = tp_tick);
