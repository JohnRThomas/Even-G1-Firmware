/*
 * Phone protocol: teleprompter (0x06), a script the app sends page by page, shown on a hub
 * page (ui/hub/hub.h).
 *
 * Every message is a TelepromptDataPackage {1 commandId, 2 magicRandom, one sub-message}, and
 * every one the app sends is answered with TELEPROMPT_COMM_RESP (166) {12: {1 errCode}} and its
 * magic (TELEPROMPT_SUCCESS 0, left out; TELEPROMPT_ERR_FAIL 1). The app starts a script
 * (CONTROL 1 {3: {1 START, 2 TelepromptSetting}}), the glasses ask for its pages one at a time
 * (PAGE_DATA_REQUEST 164 {10: {1 pageId}}) and the app answers each (PAGE_DATA 3 {5: {1 pageId,
 * 3 pageText}}, lines ending in "\n"). The app moves the view (PAGE_SCROLL_SYNC 165 {11: {1
 * pageId, 2 lineId}}), marks how far the reader has spoken in AI mode (PAGE_AI_SYNC 4 {6: {1
 * pageId, 2 lineId, 3 charId}}, drawn dimmed), pauses, resumes and closes the script (CONTROL
 * 2, 3, 4) and sends a heartbeat (255) every 6 s. The glasses report the moves they make
 * themselves (165) and, with TELEPROMPT_STATUS_NOTIFY (161) {7: {1 cmd}}, a pause or resume by
 * a tap and the user leaving the script. Field numbers: the G2 app 2.4.0's teleprompt module
 * (tests/reg/ref_g2/teleprompt_*.ref); what the tests leave open follows the G2 firmware
 * (openCFW app/a-61-teleprompt, a-62-teleprompt, p-09-teleprompt, ui/a-53-teleprompt-ui).
 *
 * The text lives in the page's one text container as a window of consecutive pages: the page
 * in view and up to TP_AHEAD pages after it are asked for as the reader moves on, one request
 * at a time. When the container (or the table of held pages) is full, the pages before the one
 * in view are dropped from the text (the hub keeps the view on the same line); a move to a
 * page not held starts the window again at that page.
 *
 * Input on this hardware (no swipe): in MANUAL mode a tap on the right lens moves the view a
 * screen down, on the left lens a screen up; in AUTO and AI mode a tap pauses or resumes, as
 * the G2's click does; a double tap leaves the script.
 *
 * Runs on the master (the hub's pages are the master's). The hub's events arrive on the system
 * work queue and the auto scroll on a timer; both are handled on the BLE work thread
 * (tp_tick()), which also sends the page requests.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "comm/g2/service.h"
#include "ui/hub/hub.h"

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

#define ERR_FAIL 1 /* TELEPROMPT_ERR_FAIL */

#define TP_ID        1    /* the text container */
#define TP_TIMEOUT_S 20   /* the G2 closes a script after 20 s without a frame of the app */
#define TP_RETRY_MS  5000 /* a page not received this long after it was asked for */
#define TP_STEP_MIN  800  /* the G2's shortest scrollIntervalMs */
#define TP_PAGE_MAX  1024 /* bytes kept of a page, its final "\n" included */
#define TP_HELD      8    /* pages in the container at once */
#define TP_AHEAD     2    /* pages asked for beyond the one in view */
#define TP_LINES     16   /* lines of a page whose length is kept (the app sends 10) */
#define NO_PAGE      UINT16_MAX

/* what tp_event() and the scroll timer leave for tp_tick() */
/* the G2's gestures on the G1's bars (ui/input.h): the right bar's tap is the click, the left
 * bar's the slide forward */
#define EV_DOWN  BIT(0) /* a slide forward: a tap on the left lens */
#define EV_CLICK BIT(1) /* a click: a tap on the right lens */
#define EV_EXIT BIT(2) /* the user or the system closed the page */
#define EV_STEP BIT(3) /* the auto scroll's next row */

/* a page held in the container */
struct tp_page {
	uint16_t chars;        /* characters, its "\n"s included (what hub_set_dim() counts) */
	uint16_t rows;         /* lines the hub wrapped it into */
	uint16_t lines;        /* its "\n"-ended lines */
	uint8_t len[TP_LINES]; /* characters of each line */
};

static struct {
	atomic_t ev;
	struct k_timer step;
	struct { /* the script; cleared when it starts and ends */
		bool on;    /* started and not closed */
		bool shown; /* its hub page was opened */
		bool paused;
		uint8_t mode;
		uint8_t n;         /* pages held from `first` on; 0: the window is (re)loading */
		uint8_t rows;      /* rows the container shows at once */
		uint8_t jump_line; /* where the view goes in `first` once it is in */
		uint16_t total; /* TelepromptSetting.totalPages */
		uint16_t first;
		uint16_t want;  /* page asked for (or to ask for), NO_PAGE */
		uint16_t bytes; /* text in the container */
		uint16_t top;   /* first row shown */
		uint32_t start_ms; /* countdownSeconds and a step: the first auto scroll */
		uint32_t step_ms;  /* scrollIntervalMs */
		uint32_t want_ms;  /* when it was asked for */
		uint32_t ai[4];    /* the last TelepromptAISync: [1] page, [2] line, [3] char */
		struct tp_page held[TP_HELD];
	} s;
} tp;

/* ---- the page ---- */

static void tp_event(const struct hub_event *e);

/* the script over the whole canvas, left aligned like the G2's */
static const struct hub_container_def tp_text[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = TP_ID,
	 .w = HUB_CANVAS_W,
	 .h = HUB_CANVAS_H / HUB_LINE_H * HUB_LINE_H, /* whole lines: the box cuts a line */
	 .cap = HUB_TEXT_POOL_MAX},
};

/* only the app's frames keep the page up (hub_keepalive()), not the auto scroll */
static const struct hub_page_def tp_def = {
	.owner = SID_TELEPROMPTER,
	.count = ARRAY_SIZE(tp_text),
	.flags = HUB_PF_TIMEOUT(TP_TIMEOUT_S) | HUB_PF_WATCHDOG,
	.containers = tp_text,
	.on_event = tp_event,
};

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

/* ---- to the app (BLE work thread) ---- */

/* {1 cmd, 2 seq, field: {1 a, 2 b}}, zeros left out as the app writes them */
static void push(uint32_t cmd, uint32_t field, uint32_t a, uint32_t b)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, link_next_seq());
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

static void end(void)
{
	k_timer_stop(&tp.step);
	memset(&tp.s, 0, sizeof(tp.s));
}

/* ---- the window of pages ---- */

static uint16_t rows_before(int i)
{
	uint16_t r = 0;

	for (int k = 0; k < i; k++) {
		r += tp.s.held[k].rows;
	}
	return r;
}

/*
 * Row of a line of held page i: the line itself while the page's lines fit the container's
 * width (the app wraps them at displayWidth), spread over the page's rows otherwise.
 */
static uint16_t line_row(int i, uint32_t line)
{
	const struct tp_page *pg = &tp.s.held[i];
	uint32_t r = 0;

	if (pg->lines > 0) {
		r = MIN(line, pg->lines - 1u) * pg->rows / pg->lines;
	}
	return rows_before(i) + r;
}

/* the held page a row is in (the last one past the end) and its line there; n > 0 */
static int page_at(uint16_t row, uint32_t *line)
{
	const struct tp_page *pg = tp.s.held;
	int i = 0;

	while (i < tp.s.n - 1 && row >= pg->rows) {
		row -= pg->rows;
		pg++;
		i++;
	}
	*line = pg->rows > 0 ? MIN(row, pg->rows - 1u) * pg->lines / pg->rows : 0;
	return i;
}

/* asks for a page: tp_tick() sends the request */
static void ask(uint16_t page)
{
	tp.s.want = page;
	tp.s.want_ms = k_uptime_get_32() - TP_RETRY_MS;
}

/* starts the window again at a page; the view goes to its line `line` */
static void reload(uint16_t page, uint32_t line)
{
	tp.s.first = page;
	tp.s.n = 0;
	tp.s.jump_line = MIN(line, UINT8_MAX);
	ask(page);
}

static bool room(void)
{
	return tp.s.n < TP_HELD && tp.s.bytes + TP_PAGE_MAX <= HUB_TEXT_POOL_MAX;
}

/* asks for the next page the reader needs, if none is on its way */
static void fill(void)
{
	uint16_t next = tp.s.first + tp.s.n;
	uint16_t chars = 0;
	uint32_t line;
	int i, dropped;

	if (tp.s.n == 0 || tp.s.want != NO_PAGE || next >= tp.s.total) {
		return;
	}
	i = page_at(tp.s.top, &line);
	if (next > tp.s.first + i + TP_AHEAD) {
		return;
	}
	if (!room() && i > 0) {
		/* full: the pages before the one in view go; the hub moves the view (and the
		 * dimmed part) back by their rows (and characters) */
		for (int k = 0; k < i; k++) {
			chars += tp.s.held[k].chars;
		}
		dropped = hub_drop_text(SID_TELEPROMPTER, TP_ID, chars);
		if (dropped < 0) {
			return;
		}
		tp.s.bytes -= dropped;
		tp.s.top -= rows_before(i);
		tp.s.first += i;
		tp.s.n -= i;
		memmove(tp.s.held, &tp.s.held[i], tp.s.n * sizeof(tp.s.held[0]));
	}
	if (room()) {
		ask(next);
	}
}

/* shows from a row on; a move the glasses make themselves is reported to the app */
static void view(uint16_t row, bool report)
{
	uint32_t line;
	int i;

	if (row != tp.s.top) {
		tp.s.top = row;
		hub_scroll(SID_TELEPROMPTER, TP_ID, MIN(row, INT16_MAX));
		if (report) {
			i = page_at(row, &line);
			push(TP_SCROLL_SYNC, F_SCROLL, tp.s.first + i, line);
		}
	}
	fill();
}

/*
 * Moves the view by rows within the text held (the glasses' own move). Like the app's scroll
 * sync, and like a G2, it can put any line at the top: the last line too, so a script that
 * fits the canvas moves as well.
 */
static void move(int delta)
{
	int last = rows_before(tp.s.n) - 1;

	if (tp.s.n > 0) {
		view(CLAMP(MIN(tp.s.top, last) + delta, 0, MAX(last, 0)), true);
	}
}

/* the view to a line of a page (the app moved it); a page not held starts the window again */
static void go_to(uint32_t page, uint32_t line)
{
	if (!tp.s.on || page >= tp.s.total) {
		return;
	}
	if (tp.s.n > 0 && page >= tp.s.first && page < tp.s.first + tp.s.n) {
		view(line_row(page - tp.s.first, line), false);
	} else {
		reload(page, line);
	}
}

/* AI mode: what the reader has said, the held text before the last AI sync, dimmed */
static void dim(void)
{
	uint32_t chars = 0;

	for (int i = 0; i < tp.s.n; i++) {
		const struct tp_page *pg = &tp.s.held[i];
		uint32_t page = tp.s.first + i;

		if (page < tp.s.ai[1]) {
			chars += pg->chars;
			continue;
		}
		if (page == tp.s.ai[1]) {
			for (uint32_t l = 0; l < MIN(tp.s.ai[2], MIN(pg->lines, TP_LINES)); l++) {
				chars += pg->len[l];
			}
			chars += tp.s.ai[3];
		}
		break;
	}
	hub_set_dim(SID_TELEPROMPTER, TP_ID, MIN(chars, UINT16_MAX));
}

/* ---- commands ---- */

/* TelepromptControl {1 cmd, 2 startSettings} */
static uint32_t control(const uint8_t *m, uint32_t len, uint32_t cmd)
{
	const uint8_t *set;
	uint32_t set_len;
	uint32_t v[9];

	switch (cmd) {
	case CTRL_START:
		/* a script is up already: the G2 keeps it (teleprompt_action_app_start); one
		 * whose text never came is replaced */
		if (tp.s.shown) {
			break;
		}
		end();
		atomic_clear(&tp.ev);
		/*
		 * TelepromptSetting {1 mode, 2 startPageId, 3 startLineId, 4 totalPages,
		 * 7 scrollIntervalMs, 8 countdownSeconds}, checked as the G2 does; totalLines,
		 * displayWidth, displayLines and scrollMode are the app's layout of the G2's panel
		 */
		set = pb_get_bytes(m, len, 2, &set_len);
		nums(set, set_len, v, ARRAY_SIZE(v));
		tp.s.on = true;
		tp.s.mode = v[1] <= MODE_AUTO ? v[1] : MODE_MANUAL;
		tp.s.total = MIN(v[4], NO_PAGE);
		tp.s.step_ms = MAX(v[7], TP_STEP_MIN);
		tp.s.start_ms = MIN(v[8], 3600) * 1000 + tp.s.step_ms;
		tp.s.want = NO_PAGE;
		if (tp.s.total > 0) {
			reload(v[2] < tp.s.total ? v[2] : 0, v[3] <= 30 ? v[3] : 0);
		}
		break;
	case CTRL_PAUSE:
		tp.s.paused = true;
		break;
	case CTRL_RESUME:
		tp.s.paused = false;
		break;
	case CTRL_CLOSE:
		/* the app ends it: no STATUS_NOTIFY (the capture has none) */
		hub_close(SID_TELEPROMPTER);
		end();
		break;
	default:
		return ERR_FAIL;
	}
	return 0;
}

/*
 * TelepromptPageData {1 pageId, 2 pageLineCount, 3 pageText}: the page asked for goes into the
 * container (any other is not kept); the first one opens the page.
 */
static uint32_t page_data(const uint8_t *m, uint32_t len, uint32_t page)
{
	uint32_t tn;
	const char *text = (const char *)pb_get_bytes(m, len, 3, &tn);
	struct tp_page *pg = &tp.s.held[tp.s.n];
	uint16_t lines, rows;
	bool nl;
	int err;

	if (!tp.s.on || tp.s.want == NO_PAGE || page != tp.s.want) {
		return 0;
	}
	if (tn >= TP_PAGE_MAX) { /* cut at a character, room left for a "\n" */
		tn = TP_PAGE_MAX - 1;
		while (tn > 0 && (text[tn] & 0xc0) == 0x80) {
			tn--;
		}
	}
	/* each page starts on a line of its own */
	nl = tn == 0 || text[tn - 1] != '\n';
	if (tp.s.n == 0) {
		if (!tp.s.shown && hub_open(&tp_def) == 0) {
			tp.s.shown = true;
			if (tp.s.mode == MODE_AUTO) {
				/* the countdown, then a row every scrollIntervalMs */
				k_timer_start(&tp.step, K_MSEC(tp.s.start_ms),
					      K_MSEC(tp.s.step_ms));
			}
		}
		/* the text replaced, the hub shows it from the top */
		err = hub_set_text(SID_TELEPROMPTER, TP_ID, text, tn);
		tp.s.bytes = 0;
		tp.s.top = 0;
	} else {
		err = hub_append_text(SID_TELEPROMPTER, TP_ID, text, tn);
	}
	if (err == 0 && nl) {
		err = hub_append_text(SID_TELEPROMPTER, TP_ID, "\n", 1);
	}
	/* the page is gone (closed or replaced): tp_tick() ends the script */
	if (err != 0 || hub_text_info(SID_TELEPROMPTER, TP_ID, &lines, &rows) != 0) {
		return ERR_FAIL;
	}
	memset(pg, 0, sizeof(*pg));
	for (uint32_t k = 0; k < tn + nl; k++) {
		char c = k < tn ? text[k] : '\n';

		if ((c & 0xc0) != 0x80) {
			pg->chars++;
			if (pg->lines < TP_LINES && pg->len[pg->lines] < UINT8_MAX) {
				pg->len[pg->lines]++;
			}
		}
		pg->lines += c == '\n';
	}
	pg->rows = lines - rows_before(tp.s.n);
	tp.s.rows = rows;
	tp.s.bytes += tn + nl;
	tp.s.want = NO_PAGE;
	if (tp.s.n++ > 0) {
		fill();
		return 0;
	}
	/* (re)loaded: the view goes where it was sent */
	view(line_row(0, tp.s.jump_line), false);
	if (tp.s.mode == MODE_AI) {
		dim();
	}
	return 0;
}

static void handle_teleprompter(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
				uint32_t magic)
{
	uint32_t field = 0;
	uint32_t err = 0;
	const uint8_t *sub;
	uint32_t len;
	uint32_t v[4];

	/* every frame of the app keeps the script up */
	hub_keepalive(SID_TELEPROMPTER);
	switch (cmd) {
	case TP_CONTROL:
		field = F_CTRL;
		break;
	case TP_PAGE_DATA:
		field = F_PAGE;
		break;
	case TP_AI_SYNC:
		field = F_AI_SYNC;
		break;
	case TP_SCROLL_SYNC:
		field = F_SCROLL;
		break;
	default:
		break;
	}
	sub = pb_get_bytes(msg->payload, msg->len, field, &len);
	nums(sub, len, v, ARRAY_SIZE(v));
	switch (cmd) {
	case TP_CONTROL: /* {1 cmd, 2 startSettings} */
		err = control(sub, len, v[1]);
		break;
	case TP_PAGE_DATA: /* {1 pageId, ...} */
		err = page_data(sub, len, v[1]);
		break;
	case TP_AI_SYNC: /* TelepromptAISync {1 pageId, 2 lineId, 3 charId}: AI mode only */
		if (tp.s.on && tp.s.mode == MODE_AI) {
			memcpy(tp.s.ai, v, sizeof(tp.s.ai));
			go_to(v[1], v[2]);
			if (tp.s.n > 0) {
				dim();
			}
		}
		break;
	case TP_SCROLL_SYNC: /* TelepromptScrollSync {1 pageId, 2 lineId} */
		go_to(v[1], v[2]);
		break;
	case TP_HEARTBEAT:
		/* without a script the G2 refuses it (teleprompt_action_heartbeat) */
		err = tp.s.on ? 0 : ERR_FAIL;
		break;
	case TP_FILE_LIST:
	case TP_GLOBAL_MODE:
	case TP_MODE_SWITCH_RSP:
		/* for scripts started from the G2's own teleprompter menu, which this firmware
		 * does not have: taken, not kept */
		break;
	default:
		err = ERR_FAIL;
		break;
	}
	reply_result(msg, TP_COMM_RESP, magic, F_RESP, 1, err);
}

/* ---- events (system work queue, timer) -> tp_tick() (BLE work thread) ---- */

static void tp_event(const struct hub_event *e)
{
	atomic_val_t bit;

	switch (e->type) {
	case HUB_EVT_CLICK:
		bit = e->lens == HUB_LENS_LEFT ? EV_DOWN : EV_CLICK;
		break;
	case HUB_EVT_DOUBLE_CLICK:
	case HUB_EVT_ABNORMAL_EXIT:
	case HUB_EVT_SYSTEM_EXIT:
		bit = EV_EXIT;
		break;
	default:
		return;
	}
	atomic_or(&tp.ev, bit);
	link_kick();
}

static void step_fn(struct k_timer *t)
{
	atomic_or(&tp.ev, EV_STEP);
	link_kick();
}

static void tp_tick(struct ble_context *ctx)
{
	atomic_val_t ev = atomic_clear(&tp.ev);
	uint32_t now = k_uptime_get_32();
	int rows = MAX(tp.s.rows - 1, 1);

	if (!tp.s.on) {
		return;
	}
	if (ev & EV_EXIT) {
		/* the user left (the G2's double click) or the page was closed: the app is told */
		hub_close(SID_TELEPROMPTER);
		push(TP_STATUS_NOTIFY, F_STATUS, CTRL_CLOSE, 0);
		end();
		return;
	}
	if (ev & EV_CLICK) {
		/* the G2's click, in every mode (the script's input handler 0x573e66): pause
		 * or resume, and the app is told */
		tp.s.paused = !tp.s.paused;
		push(TP_STATUS_NOTIFY, F_STATUS, tp.s.paused ? CTRL_PAUSE : CTRL_RESUME, 0);
	} else if ((ev & EV_DOWN) && !tp.s.paused) {
		/* the G2's slide: a screen down, its last row staying in view */
		move(rows);
	}
	if ((ev & EV_STEP) && !tp.s.paused) {
		move(1);
	}
	if (tp.s.want != NO_PAGE && now - tp.s.want_ms >= TP_RETRY_MS) {
		tp.s.want_ms = now;
		push(TP_PAGE_REQUEST, F_REQUEST, tp.s.want, 0);
	}
}

static void tp_init(void)
{
	k_timer_init(&tp.step, step_fn, NULL);
}

G2_SERVICE_DEFINE(teleprompter, .sid = SID_TELEPROMPTER, .handle = handle_teleprompter,
		  .tick = tp_tick, .init = tp_init);
