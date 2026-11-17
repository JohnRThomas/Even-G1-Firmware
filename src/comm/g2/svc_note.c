/*
 * Phone protocol: the notes (service 0x12, UI_NOTE_APP_ID), and the two apps of firmware
 * 2.3.2.14 that show them (ai_helpers/fw2/g2fw/notes/pages_note_2_3_2_14.md, "spec" below):
 *
 * - the Note app (the G2's app 0x113, note_background.c), started by the menu's "QuickNote"
 *   row and the NOTE shortcut: the app's notes in a list, a note's text asked of the app page
 *   by page, and a draft of several recordings that a question saves or discards;
 * - QuickNote (app 0x112, note_foreground.c), the QUICK_NOTE shortcut: one recording while
 *   the pad is held;
 * - the dashboard's Note tile (dashboard_note_widget_page.c, spec section 6): the tile shows the
 *   notes kept for it (ui/screens/dashboard_g2.c), and a click on it opens the same list and
 *   note pages on the dashboard, without the "Create new note" row.
 *
 * The app keeps a copy of its note list on the glasses (NOTE_LIST_ITEM) and acknowledges every
 * message of the other side with NOTE_COMM_RESP. Every message is NoteDataPackage {1 commandId,
 * 2 magicRandom, <field>: the command's message}; field numbers and values: the G2 app 2.4.0
 * definitions (tests/reg/ref_g2/note_*.ref). The pages are the master's: the notes run on the
 * right lens only. Hub events and the menu's picks arrive on the system work queue and are
 * handled on the BLE work thread (note_tick()), which alone changes the pages and sends.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_note.h"
#include "comm/g2/svc_settings.h"
#include "drivers/mic/dmic.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_question.h"
#include "ui/sys_menu.h"
#include "ui/sys_pages.h"

/* ---- commands and values (the app's names) ---- */

enum note_cmd {
	NOTE_LIST_ITEM = 1,
	NOTE_DETAIL_META = 2,
	NOTE_DETAIL_PAGE = 3,
	NOTE_CONTROL = 4,
	NOTE_DRAFT_ASR_RESULT = 5,
	NOTE_NETWORK_STATUS = 6,
	NOTE_STATUS_NOTIFY = 161,
	NOTE_LIST_REQUEST = 162,
	NOTE_DETAIL_REQUEST = 163,
	NOTE_DETAIL_PAGE_REQUEST = 164,
	NOTE_PAGE_LOAD_DONE = 165,
	NOTE_COMM_RESP = 166,
	NOTE_DRAFT_CONTROL = 167,
	NOTE_DRAFT_VOICE_CONTROL = 168,
};

#define NOTE_ID_LEN             16 /* bytes of a noteId */
#define NOTE_PAGE_LINES_MAX     9  /* NoteDetailPage.pageLineCount */
#define NOTE_CTRL_START         1  /* NoteCtrlCmd */
#define NOTE_CTRL_CLOSE         2
#define NOTE_CTRL_CLEAR_ALL     3
#define NOTE_CTRL_MAX           5  /* ... DETAIL_INVALID 5 */
#define NOTE_ERR_PB             5  /* eErrorCode PB_ERROR */
#define NOTE_ERR_LENGTH         11 /* eErrorCode INVALID_LENGTH */
#define NOTE_UPDATE_FULL        1  /* NoteUpdateType */
#define NOTE_UPDATE_MODIFY      2
#define NOTE_DIR_INIT           0  /* NoteBatchDir */
#define NOTE_DIR_MAX            2
#define NOTE_BATCH_OK           0  /* NoteBatchStatus: a batch, more may follow */
#define NOTE_BATCH_MAX          2
#define NOTE_DRAFT_CREATE       1 /* NoteDraftControlAction */
#define NOTE_DRAFT_UNDO         2
#define NOTE_DRAFT_SAVE         3
#define NOTE_DRAFT_DISCARD      4
#define NOTE_ENTRY_SHORTCUT     1 /* NoteEntry SHORTCUT_FOREGROUND */
#define NOTE_ENTRY_BACKGROUND   2
#define NOTE_VOICE_START        1 /* NoteDraftVoiceAction */
#define NOTE_VOICE_STOP_MANUAL  2
#define NOTE_VOICE_STOP_TIMEOUT 3

/* ---- sizes ---- */

/* notes kept: what one unasked list brings (at most 5 a message, a G2's widget cache; its
 * window holds 10 with the older ones it asks for); their texts' sizes: svc_note.h */
#define NOTE_WIN     NOTE_CARDS
/* the Note app's buffer, from the kernel heap while the app runs: the draft's text as its page
 * shows it (a G2's model 0x600a74 takes 60000 bytes of paragraphs and a live text of 1024), or
 * the open note's lines (a G2 caches pages around the view), or the list's texts while they
 * are built */
#define NOTE_BUF     2048
#define PARA_MAX     24
#define DETAIL_AHEAD 4    /* pages asked for ahead of the last one in */

/* ---- times (ms; spec 4.3) ---- */

#define REC_MAX_MS     60000 /* the recording's limit: STOP_TIMEOUT */
#define BAR_FROM_MS    50000 /* the countdown bar shows from here */
#define FINAL_WAIT_MS  10000 /* the final text is waited for (message 0xd) */
#define DETAIL_WAIT_MS 5000  /* no first page of a note: "Connection time out" */
#define PROMPT_MS      5500  /* an exit prompt: 250 in, 5000 held, 250 out */
#define EQ_MS          60    /* the equaliser: 13 frames, 780 ms */
#define DOTS_MS        100   /* the waiting dots: 9 frames, 900 ms */
#define LOADING_MS     400   /* "Loading": a dot more every 400 ms */
#define BAR_MS         500   /* the countdown bar's step */
#define PEER_RETRY_MS  200   /* the left lens's notes, when the lens bus had no room */

/* ---- the G2's texts (English) ---- */

#define TXT_NEW_NOTE   "New note"
#define TXT_LONG_PRESS "Long-press to input"
#define TXT_LISTENING  "Listening..."
#define TXT_CREATE     "Create new note"
#define TXT_ENTER_TEXT "Enter text"
#define TXT_LOADING    "Loading"
#define TXT_SAVED      "Note saved"
#define TXT_NOT_SAVED  "Something went wrong. Note not saved."
#define TXT_BT         "Bluetooth disconnected"
#define TXT_NET        "Network error"
#define TXT_SAVE_Q     "Save changes?"
#define TXT_ALREADY    "QuickNote already open"
#define TXT_TIMEOUT    "Connection time out"
#define TXT_TRY_AGAIN  "Please try again"
#define TXT_CONNECT    "Connect to the app to get data"
#define TXT_NO_NOTES   "No notes available"
#define TXT_ADD_NOTES  "Add notes from the app or your glasses"

/* ---- message helpers ---- */

/* fn(sub-message, arg) for each field `num` of m that is a sub-message */
static void each(const uint8_t *m, uint32_t len, uint32_t num,
		 void (*fn)(const uint8_t *m, uint32_t len, void *arg), void *arg)
{
	struct pb_reader r;
	struct pb_field f;

	pb_reader_init(&r, m, len);
	while (pb_next(&r, &f)) {
		if (f.num == num && f.wire == PB_WIRE_BYTES) {
			fn(f.data, f.len, arg);
		}
	}
}

/* bytes of s that fit in max without splitting a character */
static uint32_t utf8_fit(const uint8_t *s, uint32_t len, uint32_t max)
{
	if (len <= max) {
		return len;
	}
	while (max > 0 && (s[max] & 0xc0) == 0x80) {
		max--;
	}
	return max;
}

/* the text of bytes field `num` (up to a NUL); NULL, 0 without */
static const char *get_text(const uint8_t *m, uint32_t len, uint32_t num, uint32_t *out_len)
{
	const uint8_t *s = pb_get_bytes(m, len, num, out_len);
	const uint8_t *nul = s != NULL ? memchr(s, 0, *out_len) : NULL;

	if (nul != NULL) {
		*out_len = nul - s;
	}
	return (const char *)s;
}

/* the same into a line of `size` bytes, line ends as spaces (0x57e4a2 makes a list item's
 * title and summary one line; the pages' own control bytes cannot come from the app) */
static void get_line(const uint8_t *m, uint32_t len, uint32_t num, char *out, size_t size)
{
	uint32_t n;
	const char *s = get_text(m, len, num, &n);

	n = utf8_fit((const uint8_t *)s, n, size - 1);
	for (uint32_t i = 0; i < n; i++) {
		out[i] = (uint8_t)s[i] < 0x20 ? ' ' : s[i];
	}
	out[n] = '\0';
}

static void put_nonzero(struct pb_writer *w, uint32_t num, uint32_t v)
{
	if (v != 0) {
		pb_put_varint(w, num, v);
	}
}

/* {1 cmd, 2 magic, field: {1 a, 2 b}} (field 0: none), into the shared reply buffer */
static void build(struct pb_writer *w, uint32_t cmd, uint32_t magic, uint32_t field, uint32_t a,
		  uint32_t b)
{
	size_t mark;

	reply_begin(w, cmd, magic);
	if (field != 0) {
		mark = pb_sub_begin(w, field);
		put_nonzero(w, 1, a);
		put_nonzero(w, 2, b);
		pb_sub_end(w, mark);
	}
}

static void respond(struct link_msg *msg, uint32_t cmd, uint32_t magic, uint32_t field, uint32_t a,
		    uint32_t b)
{
	struct pb_writer w;

	build(&w, cmd, magic, field, a, b);
	reply_send(msg, &w);
}

/* the message of a command: field fields[cmd] of the package (none past the table) */
static const uint8_t *cmd_msg(const struct link_msg *msg, const uint8_t *fields, size_t n,
			      uint32_t cmd, uint32_t *len)
{
	return pb_get_bytes(msg->payload, msg->len, cmd < n ? fields[cmd] : 0, len);
}

/* a message of the glasses (BLE work thread only) */
static void push(uint8_t sid, uint32_t cmd, uint32_t field, uint32_t a, uint32_t b)
{
	struct pb_writer w;

	build(&w, cmd, link_next_seq(), field, a, b);
	link_notify(sid, w.buf, w.len);
}

/* {1 cmd, 2 magic, field: {1 noteId, then the varints vals[i] as fields 2 + i}}: the requests
 * of a note (163, 164, notifications) and a page's answer (165, a reply) */
static void send_id(struct link_msg *reply_to, uint32_t magic, uint32_t cmd, uint32_t field,
		    const uint8_t *id, const uint32_t *vals, int n)
{
	struct pb_writer w;
	size_t mark;

	reply_begin(&w, cmd, reply_to != NULL ? magic : link_next_seq());
	mark = pb_sub_begin(&w, field);
	pb_put_bytes(&w, 1, id, NOTE_ID_LEN);
	for (int i = 0; i < n; i++) {
		put_nonzero(&w, 2 + i, vals[i]);
	}
	pb_sub_end(&w, mark);
	if (reply_to != NULL) {
		reply_send(reply_to, &w);
	} else {
		link_notify(SID_NOTE, w.buf, w.len);
	}
}

/* ---- the notes the app keeps on the glasses (the G2's list window) ---- */

struct note {
	uint8_t id[NOTE_ID_LEN];
	bool pinned;
	char time[NOTE_TIME];
	char title[NOTE_TITLE];
	char summary[NOTE_SUMMARY];
};

static struct note notes[NOTE_WIN];
static uint8_t note_n;
static uint16_t req_seq;   /* the glasses' requestIds */
static uint16_t list_req;  /* the requestId of the refresh asked for (162) */
/* notes[] is changed by the BLE work thread (the right lens) or the lens bus thread (the left
 * one) and read by the display thread for the tile */
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MUTEX_DEFINE(note_lock);
static bool peer_owed; /* the right lens: the left one is to be given the notes again */

static struct note *note_find(const uint8_t *id)
{
	for (int i = 0; i < note_n; i++) {
		if (memcmp(notes[i].id, id, NOTE_ID_LEN) == 0) {
			return &notes[i];
		}
	}
	return NULL;
}

/* NoteItem {1 noteId, 2 displayTime, 3 isPinned, 4 title, 5 summary}; arg: true for a
 * modification, which replaces a note held and skips the others (note_data_replace_item
 * 0x515c94) */
static void note_item(const uint8_t *m, uint32_t len, void *arg)
{
	uint32_t id_len;
	const uint8_t *id = pb_get_bytes(m, len, 1, &id_len);
	struct note *n = note_find(id);

	if (n == NULL && *(bool *)arg) {
		return;
	}
	if (n == NULL) {
		if (note_n == NOTE_WIN) {
			return;
		}
		n = &notes[note_n++];
		memcpy(n->id, id, NOTE_ID_LEN);
	}
	n->pinned = pb_get_varint(m, len, 3, 0) != 0;
	get_line(m, len, 2, n->time, sizeof(n->time));
	get_line(m, len, 4, n->title, sizeof(n->title));
	get_line(m, len, 5, n->summary, sizeof(n->summary));
}

static void note_id_len(const uint8_t *m, uint32_t len, void *arg)
{
	uint32_t n;

	pb_get_bytes(m, len, 1, &n);
	*(bool *)arg |= n != NOTE_ID_LEN;
}

static void list_changed(void);

/*
 * NoteListItem {1 sessionId, 2 updateType, 3 dir, 4 batchStatus, 7 items, 10 requestId}
 * (0x57f53e, note_parse_list_item_locked 0x57ef54): updateType FULL or MODIFY, dir and
 * batchStatus in their ranges (else NOT_SUPPORT), every noteId 16 bytes (else INVALID_LENGTH),
 * a batch with notes that was not asked for in dir INIT (else FAIL). A full batch in dir INIT
 * replaces the notes held (note_data_batch_begin 0x515e30), one in dir DOWN (an answer to the
 * glasses' request) adds older ones; the end and error marks of a list the glasses asked for
 * carry no notes that are read, and an answer to a request not made is dropped. A
 * modification changes the notes it names.
 */
static uint32_t note_list(const uint8_t *m, uint32_t len)
{
	uint32_t type = pb_get_varint(m, len, 2, 0);
	uint32_t dir = pb_get_varint(m, len, 3, 0);
	uint32_t status = pb_get_varint(m, len, 4, 0);
	uint32_t req = pb_get_varint(m, len, 10, 0);
	bool bad_id = false, modify = type == NOTE_UPDATE_MODIFY;
	struct pb_field f;

	if ((type != NOTE_UPDATE_FULL && !modify) || dir > NOTE_DIR_MAX ||
	    status > NOTE_BATCH_MAX) {
		return RESULT_NOT_SUPPORT;
	}
	each(m, len, 7, note_id_len, &bad_id);
	if (bad_id) {
		return NOTE_ERR_LENGTH;
	}
	if (req == 0 && dir != NOTE_DIR_INIT && pb_find(m, len, 7, &f)) {
		return RESULT_FAIL;
	}
	if (!modify) {
		if (status != NOTE_BATCH_OK || (req != 0 && req != list_req) || dir == 1) {
			return 0;
		}
	}
	k_mutex_lock(&note_lock, K_FOREVER);
	if (!modify && dir == NOTE_DIR_INIT) {
		note_n = 0;
	}
	each(m, len, 7, note_item, &modify);
	k_mutex_unlock(&note_lock);
	list_changed();
	return 0;
}

/* ---- the Note tile's notes on both lenses (NoteWidget_init_Reflash 0x57cd96) ---- */

int note_cards(struct note_card *out, int max)
{
	int n;

	k_mutex_lock(&note_lock, K_FOREVER);
	n = MIN(note_n, max);
	for (int i = 0; i < n; i++) {
		out[i].pinned = notes[i].pinned;
		memcpy(out[i].time, notes[i].time, sizeof(out[i].time));
		memcpy(out[i].title, notes[i].title, sizeof(out[i].title));
		memcpy(out[i].summary, notes[i].summary, sizeof(out[i].summary));
	}
	k_mutex_unlock(&note_lock);
	return n;
}

/* s and its NUL into p; returns the bytes */
static size_t put_str(uint8_t *p, const char *s)
{
	size_t n = strlen(s) + 1;

	memcpy(p, s, n);
	return n;
}

/*
 * The right lens gives the left one its notes, as a G2's lens gives the other one its list
 * ("sync clear to peer" of an empty one too, 0x57cfc6): one record [DASH_PEER_NOTES, count,
 * then each note's pinned byte, time, title and summary with their NULs], at each change and
 * when the dashboard with a Note tile opens (a left lens that was away catches up). A record
 * the lens bus has no room for now is sent again a little later.
 */
static __noinline void peer_send(void)
{
	uint8_t rec[2 + NOTE_WIN * (1 + NOTE_TIME + NOTE_TITLE + NOTE_SUMMARY)];
	size_t len = 2;

	rec[0] = DASH_PEER_NOTES;
	rec[1] = note_n;
	for (int i = 0; i < note_n; i++) {
		rec[len++] = notes[i].pinned;
		len += put_str(&rec[len], notes[i].time);
		len += put_str(&rec[len], notes[i].title);
		len += put_str(&rec[len], notes[i].summary);
	}
	peer_owed = dashboard_peer_send(rec, len) == -EAGAIN;
}

/* the next NUL-terminated text of a record into out (size bytes); false: the record ends */
static bool get_str(const uint8_t **p, const uint8_t *end, char *out, size_t size)
{
	const uint8_t *nul = memchr(*p, 0, end - *p);

	if (nul == NULL || (size_t)(nul - *p) >= size) {
		return false;
	}
	memcpy(out, *p, nul - *p + 1);
	*p = nul + 1;
	return true;
}

void note_peer_rx(const uint8_t *data, size_t len)
{
	const uint8_t *p = data + 1, *end = data + len;
	uint8_t n = 0;

	if (is_master() == 1 || len < 1 || data[0] > NOTE_WIN) {
		return;
	}
	k_mutex_lock(&note_lock, K_FOREVER);
	while (n < data[0] && p < end) {
		struct note *nt = &notes[n];

		nt->pinned = *p++ != 0;
		if (!get_str(&p, end, nt->time, sizeof(nt->time)) ||
		    !get_str(&p, end, nt->title, sizeof(nt->title)) ||
		    !get_str(&p, end, nt->summary, sizeof(nt->summary))) {
			break;
		}
		n++;
	}
	note_n = n;
	k_mutex_unlock(&note_lock);
	dashboard_data_changed();
}

/* ---- the Note app's state ---- */

enum ui {
	UI_NONE,
	UI_LIST,
	UI_DRAFT,
	UI_DETAIL,
	UI_PROMPT, /* an exit prompt: the app ends after it */
	UI_QUICK,  /* QuickNote's panel (app 0x112) */
};

/* the draft model's states (+0x418) */
enum dstate {
	D_IDLE = 1,
	D_REC = 2,  /* recording */
	D_WAIT = 3, /* waiting for the final text */
};

/* the time-outs of the BLE work thread */
enum timer {
	T_REC,    /* the recording's limit */
	T_FINAL,  /* the final text's wait */
	T_DETAIL, /* a note's first page */
	T_PROMPT, /* the exit prompt's end */
	T_ANIM,   /* the voice animation's next frame */
	T_BAR,    /* the countdown bar */
	T_LOAD,   /* "Loading" */
	T_COUNT,
};

/* what the system work queue and other threads leave for the BLE work thread */
#define EV_START BIT(0) /* the menu's row or the NOTE shortcut */
#define EV_UNDO  BIT(1) /* the feature menu's "Undo last input" */
#define EV_SAVE  BIT(2) /* ... "Save and exit" */
#define EV_DASH  BIT(3) /* a click on the dashboard's Note tile */

static struct {
	atomic_t ev;
	uint8_t ui;
	uint8_t dstate;
	bool dash;         /* the list and the note are the Note tile's page, on the dashboard */
	uint8_t focus;     /* the list's row in focus, 0: "Create new note" (not on the tile's) */
	int16_t top;       /* the list's scroll (px, row 0 at 0) */
	int16_t scroll;    /* the draft's or the note's scroll (px) */
	bool auto_draft;   /* the draft opened because the list was empty (ctx+0x2e) */
	bool created;      /* CREATE sent (ctx+0x32) */
	bool fault;        /* the draft failed: only Save or Discard (ctx+0x1a) */
	bool saved;        /* "Note saved" over the list that comes (ctx+0x2b) */
	bool dialog;       /* "Save changes?" lies over the draft */
	uint8_t sel;       /* ... its option in focus */
	bool net_down;     /* NoteNetworkStatus.disconnected */
	uint8_t frame;     /* the voice animation's frame */
	uint8_t anim_y;    /* where it stands (0: not shown) */
	uint32_t drawn; /* the draft page's layout last built (draft_draw()), 0: another page */
	int64_t rec_ms; /* the recording's start */
	uint32_t at[T_COUNT];
	uint8_t armed;
	struct k_timer timer;
} na;

/* QuickNote's panel (UI_QUICK) */
enum qstate {
	Q_ERROR = 1, /* "Bluetooth disconnected" / "Network error" */
	Q_DRAFT, /* recording, or waiting for the final text (na.dstate) */
	Q_DONE, /* SAVE or DISCARD sent: the panel goes */
	Q_HINT, /* the result's hint in the panel's place */
};

static struct {
	uint8_t state;
	bool over; /* the panel lies over the dashboard, which comes back after it */
	const char *hint;
} q;

/*
 * The draft (UI_DRAFT) as its page's text: the title, then each paragraph after a grey-level
 * byte and followed by an empty line, then the last part (`live`: its level byte, then the
 * live text, or the hint). The level bytes are set when it is drawn.
 */
struct draft_buf {
	uint16_t start[PARA_MAX]; /* each paragraph's level byte */
	uint8_t n;
	uint16_t live; /* the last part's level byte */
	uint16_t live_len; /* bytes of live text after it */
	char text[NOTE_BUF];
};

/* what a note's page may show in place of the note (note_detail_view.c) */
enum notice {
	NOTICE_NONE,
	NOTICE_TIMEOUT, /* no first page 5 s after the request (0x5b98fc) */
	NOTICE_BT,      /* the Note tile's: no phone (note_detail_load_content 0x5b920c) */
};

/* the note open in the detail view (UI_DETAIL) */
struct detail_buf {
	uint8_t id[NOTE_ID_LEN];
	uint16_t req; /* the requestId of 163 */
	bool meta; /* its head came */
	uint8_t notice; /* NOTICE_*: a notice in the note's place */
	uint8_t dots; /* "Loading" */
	uint16_t pages; /* totalPages */
	uint16_t next; /* the page that is to come next */
	uint16_t asked; /* pages asked for so far */
	uint16_t shown; /* lines in text[] */
	uint16_t len;
	char text[NOTE_BUF];
};

/* the list's texts while they are built (UI_LIST): its text containers' one after the other */
struct list_buf {
	char text[NOTE_BUF];
};

static union note_buf {
	struct draft_buf d;
	struct detail_buf t;
	struct list_buf l;
} *nb;
#define dm nb->d
#define nd nb->t

/* hub events waiting for the BLE work thread */
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(note_evq, sizeof(struct hub_event), 8, 2);

static void arm(enum timer t, uint32_t ms)
{
	na.at[t] = k_uptime_get_32() + ms;
	na.armed |= BIT(t);
}

static void disarm(enum timer t)
{
	na.armed &= ~BIT(t);
}

static void timer_fn(struct k_timer *t)
{
	link_kick();
}

/* hub events (system work queue) -> note_tick() */
static void on_event(const struct hub_event *e)
{
	k_msgq_put(&note_evq, e, K_NO_WAIT);
	link_kick();
}

/* ---- the pages' drawing ---- */

#define PITCH     28 /* BG27 with line space 1 (0x6001d8) */
#define LVL_HALF  7 /* white at text opa 127 */
#define LVL_THUMB 2 /* white at opa 0x20 */
#define LV(l)     ((char)(0x10 + (l)))
#define VIEW_Y    16 /* the draft's and the note's view: y 16 (17) .. 272, 256 high */
#define VIEW_H    256
#define TEXT_X    38 /* the draft's text column (0x600676) */
#define TEXT_W    520
#define ROW_W     562 /* the list's rows (0x5c3600: pad right 14) */
#define ROW_IN    538 /* ... their content */
#define ROW_GAP   12
#define CREATE_H  40
#define CLIP_TOP  6 /* the rows' children are drawn in y 6..285 (0x5c25da) */
#define CLIP_H    280

enum cid {
	C_FRAME = 1,
	/* the list */
	C_FOCUS,
	C_COLS, /* its texts: titles, summaries, times, and on the tile's page three more */
	C_LTHUMB = C_COLS + 6,
	C_ICON, /* and the rows' icons after it */
	/* the draft */
	C_BODY = 2,
	C_DOT,
	C_ANIM,
	C_BAR,
	C_DTHUMB,
	/* a note */
	C_NICON = 2,
	C_NTITLE,
	C_NTIME,
	C_LINES,
	C_NTHUMB,
	C_NOTICE,
	/* the exit prompt */
	C_PROMPT = 1,
	/* "Save changes?" */
	C_PANEL = 40,
	C_QTITLE,
	C_QOPTS,
};

/* a 1 px white frame of radius 6 round a box (the pages' frame, the row in focus) */
static struct hub_container_def frame(uint8_t id, uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
	return (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = id,
		.border_width = 1,
		.border_color = 15,
		.border_radius = 6,
		.x = x,
		.y = y,
		.w = w,
		.h = h,
	};
}

/* a bar of grey `level` (a thumb, a dot): a box of 1 px border that is all border */
static struct hub_container_def bar(uint8_t id, uint8_t level, uint16_t x, uint16_t y, uint16_t w,
				    uint16_t h)
{
	struct hub_container_def c = frame(id, x, y, w, h);

	c.border_color = level;
	c.border_radius = 0;
	return c;
}

static struct hub_container_def text(uint8_t id, uint16_t flags, uint16_t x, uint16_t y, uint16_t w,
				     uint16_t h, const char *s, size_t len)
{
	return (struct hub_container_def){
		.kind = HUB_KIND_TEXT,
		.id = id,
		.flags = flags,
		.line_space = PITCH - HUB_LINE_H,
		.x = x,
		.y = y,
		.w = w,
		.h = h,
		.text = {s, (uint16_t)len},
	};
}

static struct hub_container_def image(uint8_t id, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
				      const uint8_t *px)
{
	return (struct hub_container_def){
		.kind = HUB_KIND_IMAGE,
		.id = id,
		.x = x,
		.y = y,
		.w = w,
		.h = h,
		.img_w = w,
		.img_h = h,
		.pixels = px,
	};
}

/* the page in place of the open one, or the Note app's first; the Note tile's over the
 * dashboard, whose screen makes way for it and comes back after it */
static int page_put(const struct hub_container_def *c, uint8_t n, uint32_t flags)
{
	na.drawn = 0;
	if (hub_owner() == SID_NOTE) {
		return hub_rebuild(SID_NOTE, c, n);
	}
	if (na.dash) {
		return sys_page_open_over_dashboard(SID_NOTE, c, n, flags, on_event);
	}
	return hub_open_containers(SID_NOTE, c, n, flags, on_event);
}

/* s cut so that it and "..." fit `width` px (LVGL's LONG_DOT), into out (size bytes) */
static size_t fit_dots(char *out, size_t size, const char *s, size_t len, int width)
{
	size_t n = MIN(len, size - 4);

	if (hub_text_width(HUB_FONT_BG27, s, len) <= width && len < size) {
		memcpy(out, s, len);
		return len;
	}
	n = utf8_fit((const uint8_t *)s, n, n);
	memcpy(out, s, n);
	while (n > 0) {
		memcpy(out + n, "...", 3);
		if (hub_text_width(HUB_FONT_BG27, out, n + 3) <= width) {
			break;
		}
		do {
			n--;
		} while (n > 0 && (s[n] & 0xc0) == 0x80);
	}
	memcpy(out + n, "...", 3);
	return n + 3;
}

/* lines of s wrapped at `width`; ends[] the byte at which lines 1.. start */
static int wrap(const char *s, size_t len, int width, uint16_t *ends, int max)
{
	return len == 0 ? 1 : hub_text_wrap(HUB_FONT_BG27, s, len, width, 0, ends, max);
}

/* ---- the list (0x5c3600; spec 2.2) ---- */

/* a 24 x 24 icon of our own, 4 bpp: the create row's "+" (2 px strokes, arms 3..20, the middle
 * 2 x 2 left out) or the pinned note's pin (a head over a collar, a needle 2 wide below) */
#define ICON 24

static void icon_px(uint8_t *img, int stride, int x, int y)
{
	img[y * stride + x / 2] |= x & 1 ? 0x0f : 0xf0;
}

static void icon_build(uint8_t *img, bool pin)
{
	static const uint8_t pin_w[ICON] = {0,  0,  0, 6, 8, 8, 8, 8, 6, 6, 6, 6,
					    14, 14, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0};

	memset(img, 0, ICON * ICON / 2);
	for (int i = 3; i <= 20 && !pin; i++) {
		for (int t = 11; t <= 12 && (i < 11 || i > 12); t++) {
			icon_px(img, ICON / 2, i, t);
			icon_px(img, ICON / 2, t, i);
		}
	}
	for (int y = 0; y < ICON && pin; y++) {
		for (int x = 12 - pin_w[y] / 2; x < 12 + pin_w[y] / 2; x++) {
			icon_px(img, ICON / 2, x, y);
		}
	}
}

/* a note's icon at (x, y) of its 24 x 24 place: the pin (img) or the G1's note sheet */
static struct hub_container_def note_icon(uint8_t id, int x, int y, bool pinned, uint8_t *img)
{
	const uint8_t *sheet;
	int w, h;

	if (pinned || resource_manger_get(4, 0x3b, &w, &h, &sheet, NULL) != 0) {
		icon_build(img, true);
		return image(id, x, y, ICON, ICON, img);
	}
	/* 20 x 26, its drawing in rows 4..21: in the middle of the place */
	return image(id, x + 2, y - 1, w, h, sheet);
}

/*
 * The list's geometry: the Note app's (0x5c3600, with its host's "Create new note" row) and the
 * same browser as the Note tile's page (the list's left padding 8, rows 10 apart, a note's head
 * 30 high (0x5c278e), its children drawn in x 20..549 (0x5c25da), no create row).
 */
struct list_geo {
	uint8_t x;      /* a row's left edge */
	uint16_t w;     /* its width */
	uint16_t in_w;  /* its content's (a border of 1 px and 11 of padding at either side) */
	uint8_t gap;    /* between two rows */
	uint8_t sum_dy; /* the summary under the row's content top */
	uint8_t first;  /* the row of the first note */
};

static const struct list_geo geos[2] = {
	{.x = 0, .w = ROW_W, .in_w = ROW_IN, .gap = ROW_GAP, .sum_dy = 32, .first = 1},
	{.x = 8, .w = 554, .in_w = 530, .gap = 10, .sum_dy = 33, .first = 0},
};

#define GEO (&geos[na.dash])

/* the rows of the list, the create row included */
static int list_rows(void)
{
	return note_n + GEO->first;
}

/* the summary's lines into out (at most 2, the second ending in "..." if more follow) */
static int summary_lines(const struct note *n, char *out, size_t size, size_t *len)
{
	const char *s = n->summary[0] ? n->summary : TXT_ENTER_TEXT;
	size_t sl = strlen(s);
	uint16_t ends[3];
	int lines = wrap(s, sl, GEO->in_w, ends, 3);

	if (lines == 1) {
		*len = MIN(sl, size);
		if (out != NULL) {
			memcpy(out, s, *len);
		}
		return 1;
	}
	if (out != NULL) {
		memcpy(out, s, ends[0]);
		out[ends[0]] = '\n';
		*len = ends[0] + 1;
		if (lines == 2) {
			memcpy(out + *len, s + ends[0], sl - ends[0]);
			*len += sl - ends[0];
		} else {
			*len += fit_dots(out + *len, size - *len, s + ends[0], sl - ends[0],
					 GEO->in_w);
		}
	}
	return 2;
}

/* row k's height: the create row 40; a note its head, the summary's lines (each 28) under it
 * and the border and padding (72 / 100 in the app, 73 / 101 on the tile's page) */
static int row_h(int k)
{
	size_t len;

	if (k < GEO->first) {
		return CREATE_H;
	}
	return GEO->sum_dy + 12 + PITCH * summary_lines(&notes[k - GEO->first], NULL, 0, &len);
}

static int row_y(int k)
{
	int y = 0;

	for (int i = 0; i < k; i++) {
		y += row_h(i) + GEO->gap;
	}
	return y;
}

/* the list scrolls just enough to show the row in focus whole (0x5c2c32) */
static void list_follow(void)
{
	int last = list_rows() - 1;
	int y = row_y(na.focus), h = row_h(na.focus);
	int most = MAX(row_y(last) + row_h(last) - HUB_CANVAS_H, 0);

	na.top = CLAMP(na.top, 0, most);
	if (y < na.top) {
		na.top = y;
	} else if (y + h > na.top + HUB_CANVAS_H) {
		na.top = MIN(y + h - HUB_CANVAS_H, y);
	}
}

/*
 * A text container that holds one kind of line of every row (the titles, the summaries or the
 * times), each line at the y given: lines 28 px apart and the gaps of HUB_CF_GAPS (2 px each)
 * between them. A line is 0 or at least 28 px under the one before, an even number of px.
 */
struct col {
	char *s;
	size_t len, size;
	int y; /* the top of the last line, in the list */
};

static void col_line(struct col *c, int y, const char *s, size_t n)
{
	int d = y - c->y;

	if (d > 0 && c->len + d / PITCH + 2 + n <= c->size) {
		for (int gap = d % PITCH / 2; gap > 0; gap -= MIN(gap, 8)) {
			c->s[c->len++] = MIN(gap, 8);
		}
		for (int i = d / PITCH; i > 0; i--) {
			c->s[c->len++] = '\n';
		}
	}
	n = MIN(n, c->size - c->len);
	memcpy(c->s + c->len, s, n);
	c->len += n;
	c->y = y;
	for (size_t i = 0; i < n; i++) {
		c->y += s[i] == '\n' ? PITCH : 0;
	}
}

enum col_kind {
	COL_TITLES,
	COL_SUMS,
	COL_TIMES,
};

/* the lines of `kind` of row k at top y (in the list) whose y is of parity `odd` */
static void col_row(struct col *c, enum col_kind kind, int k, int y, bool odd)
{
	const struct note *nt;
	char line[NOTE_SUMMARY + 8];
	size_t len, time_len;
	int tw;

	y += CLIP_TOP;
	if (kind == COL_SUMS) {
		y += GEO->sum_dy;
	}
	if ((y & 1) != odd) {
		return;
	}
	if (k < GEO->first) {
		if (kind == COL_TITLES) {
			col_line(c, y, TXT_CREATE, sizeof(TXT_CREATE) - 1);
		}
		return;
	}
	nt = &notes[k - GEO->first];
	time_len = strlen(nt->time);
	switch (kind) {
	case COL_TITLES:
		tw = time_len ? hub_text_width(HUB_FONT_BG27, nt->time, time_len) : 60;
		len = fit_dots(line, sizeof(line), nt->title, strlen(nt->title),
			       GEO->in_w - tw - 44);
		break;
	case COL_SUMS:
		summary_lines(nt, line, sizeof(line), &len);
		break;
	default:
		memcpy(line, nt->time, time_len);
		len = time_len;
		break;
	}
	col_line(c, y, line, len);
}

/*
 * A notice in the middle of a page (0x5bafc8): an icon of 24 px, 8 px and line 1 in a row, line
 * 2 centred 8 px under it. The icon is a note's: its pin (img) or the note sheet.
 */
static int notice(struct hub_container_def *c, const char *l1, const char *l2, bool pinned,
		  uint8_t *img)
{
	int w1 = hub_text_width(HUB_FONT_BG27, l1, strlen(l1)) + 32;
	int x = (HUB_CANVAS_W - w1) / 2;

	c[0] = text(C_NOTICE, HUB_CF_NOWRAP, x + 32, 112, w1 - 32, PITCH, l1, strlen(l1));
	c[1] = text(C_NOTICE + 1, HUB_CF_CENTER, 0, 112 + PITCH + 8, HUB_CANVAS_W, PITCH, l2,
		    strlen(l2));
	/* in the middle of the row's 27 px */
	c[2] = note_icon(C_NOTICE + 2, x, 114, pinned, img);
	return 3;
}

/*
 * The Note tile's page without notes (0x5c35ce -> 0x5bb12a): the page's frame (1 px white,
 * radius 6) and in its middle the note sheet with "No notes available", "Add notes from the app
 * or your glasses" under them; without the phone "Bluetooth disconnected" and "Connect to the
 * app to get data".
 */
static void list_empty(void)
{
	struct hub_container_def c[4];
	uint8_t img[ICON * ICON / 2];
	bool linked = link_active();

	c[0] = frame(C_FRAME, 0, 0, HUB_CANVAS_W, HUB_CANVAS_H);
	c[0].flags = HUB_CF_OPAQUE;
	notice(&c[1], linked ? TXT_NO_NOTES : TXT_BT, linked ? TXT_ADD_NOTES : TXT_CONNECT, false,
	       img);
	page_put(c, ARRAY_SIZE(c), HUB_PF_SLIDES);
}

/*
 * The list page: rows of 562 px from the top, 12 px apart, the one in focus framed (1 px
 * white, radius 6). Row 0 is "Create new note" (40 high, a "+" before it); a note's row has
 * its icon (a pin when pinned, else a note sheet), its title (cut with "...") and its time on
 * the right in its first line, its summary (or "Enter text") in two lines at most 32 px under
 * it. The texts of all rows are three containers that scroll with the list (titles, summaries,
 * times), each row's icon a container of its own while it is whole on the screen; a thumb of
 * 2 px at x 568 when the list is longer than the screen. The rows' children are drawn in y
 * 6..285 only.
 * The Note tile's page has no create row; its rows are 554 px wide from x 8, 10 px apart, a
 * note's summary 33 px under its head's top; LVGL's scroll bar instead of the thumb; it is
 * black and hides the dashboard under it. Its rows are an odd number of px high: the lines of
 * every other row stand in containers of their own that start 1 px lower (y 7).
 */
static void list_draw(void)
{
	static const uint16_t col_flags[] = {
		[COL_TITLES] = HUB_CF_NOWRAP | HUB_CF_GAPS,
		[COL_SUMS] = HUB_CF_NOWRAP | HUB_CF_GAPS,
		[COL_TIMES] = HUB_CF_NOWRAP | HUB_CF_GAPS | HUB_CF_RIGHT,
	};
	const struct list_geo *g = GEO;
	struct list_buf *l = &nb->l;
	struct hub_container_def c[C_ICON + NOTE_WIN + 1];
	uint8_t icons[NOTE_WIN + 1][ICON * ICON / 2];
	int rows = list_rows(), in_x = g->x + 12;
	size_t used = 0;
	uint8_t n = 0;
	int last, y;

	if (rows == 0) {
		list_empty();
		return;
	}
	list_follow();
	if (na.dash) {
		/* the browser's page (0x5c3566): black over the whole dashboard */
		c[n] = frame(C_FRAME, 0, 0, HUB_CANVAS_W, HUB_CANVAS_H);
		c[n].border_width = 0;
		c[n++].flags = HUB_CF_OPAQUE;
	}
	y = row_y(na.focus) - na.top;
	c[n++] = frame(C_FOCUS, g->x, MAX(y, 0), g->w, row_h(na.focus));
	for (int i = 0; i < 3 * (1 + na.dash); i++) {
		enum col_kind kind = i % 3;
		bool odd = i >= 3;
		struct col col = {.s = l->text + used, .size = sizeof(l->text) - used};
		int x = kind == COL_TITLES ? in_x + 32 : in_x;

		col.y = CLIP_TOP + odd;
		for (int k = 0, ky = 0; k < rows; ky += row_h(k) + g->gap, k++) {
			col_row(&col, kind, k, ky, odd);
		}
		if (col.len == 0) {
			continue;
		}
		/* blank lines under the last one: the text scrolls as far as the list */
		y = MAX(col.y + PITCH, CLIP_TOP + odd + na.top + CLIP_H + PITCH);
		col_line(&col, y + ((y - col.y) & 1), "", 0);
		c[n++] = text(C_COLS + i, col_flags[kind], x, CLIP_TOP + odd,
			      g->in_w - (x - in_x), CLIP_H - odd, col.s, col.len);
		used += col.len;
	}
	last = row_y(rows - 1) + row_h(rows - 1);
	if (note_n >= 3 && na.dash) {
		/* the list's own scroll bar (LVGL's, mode AUTO; 0x5c3600: 1 px of white at
		 * opa 127), 6 px in from the right edge and from either end; the list's
		 * content runs from its top slot, 52 px above the first row, to its bottom slot
		 * (28 high) 24 px under the last row and not above the screen's bottom */
		int end = MAX(last + 24, HUB_CANVAS_H) + 28, content = end + 52;
		int len = (HUB_CANVAS_H - 12) * HUB_CANVAS_H / content;
		int rem = HUB_CANVAS_H - 12 - len;

		y = rem - rem * (end - na.top - HUB_CANVAS_H) / (content - HUB_CANVAS_H);
		c[n++] = bar(C_LTHUMB, LVL_HALF, HUB_CANVAS_W - 7, 6 + y, 1, len);
	} else if (note_n >= 3 && last > HUB_CANVAS_H) {
		/* the thumb (0x5c2a6a): not on a short list (fewer than 3 notes) */
		int len = CLAMP(280 * VIEW_H / MAX(last - 12, 1), 10, VIEW_H);

		c[n++] = bar(C_LTHUMB, LVL_THUMB, 568,
			     VIEW_Y + (VIEW_H - len) * na.top / (last - HUB_CANVAS_H), 2, len);
	}
	for (int k = 0; k < rows; k++) {
		int iy = row_y(k) - na.top + (k < g->first ? 8 : 9);

		if (iy < CLIP_TOP || iy + ICON > CLIP_TOP + CLIP_H) {
			continue;
		}
		if (k < g->first) {
			icon_build(icons[0], false);
			c[n++] = image(C_ICON, in_x, iy, ICON, ICON, icons[0]);
		} else {
			c[n++] = note_icon(C_ICON + 1 + k - g->first, in_x, iy,
					   notes[k - g->first].pinned, icons[k]);
		}
	}
	if (page_put(c, n, HUB_PF_SLIDES) != 0) {
		return;
	}
	/* the texts scroll with the list */
	for (int i = 0; i < 6 && na.top > 0; i++) {
		hub_scroll_by(SID_NOTE, C_COLS + i, na.top);
	}
}

/* ---- the draft (0x6002fc, 0x600676; spec 2.1) ---- */

#define HEAD_LEN (1 + sizeof(TXT_NEW_NOTE) - 1 + 2) /* the title, its gap and line end */

static bool recording(void)
{
	return na.dstate == D_REC || na.dstate == D_WAIT;
}

/* the paragraph i's text (without its level byte and the empty line after it) */
static const char *para(int i, size_t *len)
{
	uint16_t end = i + 1 < dm.n ? dm.start[i + 1] : dm.live;

	*len = end - dm.start[i] - 3;
	return dm.text + dm.start[i] + 1;
}

/* the draft's text made ready to be drawn: the levels set (the title and the paragraphs at
 * half white while recording), the last part the live text, "Listening..." or the hint;
 * returns its length and in *lines its wrapped lines */
static size_t draft_view(int *lines)
{
	bool rec = recording();
	const char *last = rec ? TXT_LISTENING : TXT_LONG_PRESS;
	size_t len = dm.live + 1, pl;

	dm.text[0] = LV(rec ? LVL_HALF : 15);
	*lines = 0;
	for (int i = 0; i < dm.n; i++) {
		dm.text[dm.start[i]] = dm.text[0];
		*lines += wrap(para(i, &pl), pl, TEXT_W, NULL, 0) + 1;
	}
	dm.text[dm.live] = LV(rec ? 15 : LVL_HALF);
	if (dm.live_len > 0) {
		len += dm.live_len;
	} else {
		memcpy(dm.text + len, last, strlen(last));
		len += strlen(last);
	}
	*lines += wrap(dm.text + dm.live + 1, len - dm.live - 1, TEXT_W, NULL, 0);
	return len;
}

/* the equaliser's bar heights (side, middle) of its 13 frames, and the dots' 9 */
static const uint8_t eq_frames[13][2] = {{6, 12}, {4, 8}, {2, 6}, {2, 4}, {4, 6},  {6, 10}, {8, 12},
					 {6, 10}, {4, 8}, {2, 6}, {4, 8}, {6, 10}, {8, 12}};
static const uint8_t dot_frames[9] = {0, 0, 0, 1, 7, 4, 0, 0, 0};

#define ANIM_W 12 /* the animation's three bars: x 6..17 of its 24 x 24 place */
#define ANIM_H 12

/* the voice animation's frame (0x6005e8): three 2 px bars, or the waiting dots */
static void anim_draw(void)
{
	uint8_t img[ANIM_W * ANIM_H / 2];

	memset(img, 0, sizeof(img));
	for (int b = 0; b < 3; b++) {
		int h = na.dstate == D_REC ? eq_frames[na.frame % 13][b == 1]
					   : (dot_frames[na.frame % 9] & BIT(b) ? 2 : 0);

		for (int y = (ANIM_H - h) / 2; y < (ANIM_H + h) / 2; y++) {
			icon_px(img, ANIM_W / 2, b * 5, y);
			icon_px(img, ANIM_W / 2, b * 5 + 1, y);
		}
	}
	if (hub_image_begin(SID_NOTE, C_ANIM, ANIM_W, ANIM_H) == 0) {
		hub_image_data(SID_NOTE, C_ANIM, 0, img, sizeof(img));
		hub_image_end(SID_NOTE, C_ANIM);
	}
}

/* the countdown bar (0x600182): 20 x 2, its white part what is left of the last 10 s */
static void bar_draw(void)
{
	uint8_t img[20];
	int left = REC_MAX_MS - (int)(k_uptime_get() - na.rec_ms);
	int w = CLAMP(left * 20 / (REC_MAX_MS - BAR_FROM_MS), 0, 20);

	for (int x = 0; x < 20; x += 2) {
		img[x / 2] = (x < w ? 0xf0 : 0x10) | (x + 1 < w ? 0x0f : 0x01);
	}
	memcpy(img + 10, img, 10);
	if (hub_image_begin(SID_NOTE, C_BAR, 20, 2) == 0) {
		hub_image_data(SID_NOTE, C_BAR, 0, img, sizeof(img));
		hub_image_end(SID_NOTE, C_BAR);
	}
}

/*
 * Only the draft's last part anew (the live text growing), when nothing else of the page
 * changed since `key` was built: the lens bus carries the live text, not the whole page.
 */
static bool draw_live(uint32_t key, size_t len)
{
	uint16_t chars = 0;

	if (key != na.drawn || hub_owner() != SID_NOTE) {
		return false;
	}
	for (uint16_t i = 0; i < dm.live; i++) {
		chars += (dm.text[i] & 0xc0) != 0x80;
	}
	return hub_put_text(SID_NOTE, C_BODY, chars, dm.text + dm.live, len - dm.live) >= 0;
}

/*
 * The draft page (0x600676): the frame; in a 576 x 256 view at y 16 the text column at x 38,
 * 520 wide, lines 28 px apart: "New note", 4 px below it the paragraphs with an empty line
 * after each, then "Long-press to input" at half white with a 2 x 2 dot at x 20, or while
 * recording the live text ("Listening..." while it is empty) with the voice animation at the
 * left of its last line, everything above it at half white. A thumb of 2 px at x 566 while the
 * text is longer than the view. `bottom`: the view goes to the text's end (every change of
 * the text, 0x600676's to_bottom).
 */
static void draft_draw(bool bottom)
{
	struct hub_container_def c[6];
	bool rec = recording();
	bool bar_on = na.dstate == D_REC && k_uptime_get() - na.rec_ms >= BAR_FROM_MS;
	int lines, content, most, end, n = 0;
	size_t len = draft_view(&lines);
	uint32_t key;

	/* the title 32, the paragraphs and their empty lines, the last part */
	content = 32 + PITCH * lines;
	most = MAX(content - VIEW_H, 0);
	na.scroll = bottom ? most : CLAMP(na.scroll, 0, most);
	key = na.dstate | (uint32_t)dm.n << 3 | (uint32_t)lines << 8 | (uint32_t)na.scroll << 16 |
	      (uint32_t)bar_on << 31;
	if (draw_live(key, len)) {
		return;
	}
	c[n++] = frame(C_FRAME, 0, 0, HUB_CANVAS_W, HUB_CANVAS_H);
	c[n] = text(C_BODY, HUB_CF_LEVELS | HUB_CF_GAPS, TEXT_X, VIEW_Y, TEXT_W, VIEW_H, dm.text,
		    len);
	c[n++].cap = NOTE_BUF;
	/* where the last part ends on the screen */
	end = VIEW_Y + content - na.scroll;
	na.anim_y = 0;
	if (!rec) {
		int line = end - PITCH;

		if (line + 13 >= VIEW_Y && line + 15 <= VIEW_Y + VIEW_H) {
			c[n++] = bar(C_DOT, 15, 20, line + 13, 2, 2);
		}
	} else if (end - 26 >= VIEW_Y) {
		na.anim_y = end - 26;
		c[n++] = image(C_ANIM, 8 + 6, na.anim_y + 6, ANIM_W, ANIM_H, NULL);
		if (bar_on) {
			c[n++] = image(C_BAR, 10, na.anim_y + 24, 20, 2, NULL);
		}
	}
	if (most > 0) {
		int h = MAX(16, VIEW_H * VIEW_H / content);

		c[n++] = bar(C_DTHUMB, LVL_THUMB, 566, VIEW_Y + (VIEW_H - h) * na.scroll / most, 2,
			     h);
	}
	if (page_put(c, n, HUB_PF_SLIDES) != 0) {
		return;
	}
	na.drawn = key;
	if (na.scroll > 0) {
		hub_scroll_by(SID_NOTE, C_BODY, na.scroll);
	}
	if (na.anim_y) {
		anim_draw();
		if (bar_on) {
			bar_draw();
		}
	}
}

/* ---- a note (note_detail_page_open 0x5ba30c, note_detail_load_content 0x5b920c) ---- */

/*
 * The note's page: the frame; in a view of x 20..558, y 17..272 its head (the icon at (20,
 * 20), the title at x 52, the time at the right), 58 px under the head's top its lines, 28 px
 * apart, each cut at the view's edge; a thumb of 2 px at x 566 when the text is higher than
 * the view. While its first lines are on the way the title says "Loading" with its dots; when
 * they do not come, "Connection time out" stands in the middle with the note's icon (0x5b98fc),
 * and on the Note tile's page without the phone "Bluetooth disconnected" (0x5b920c).
 */
static void detail_draw(void)
{
	char head[NOTE_TITLE + 8];
	struct note *nt = note_find(nd.id);
	struct hub_container_def c[7];
	int n = 0, content = 58 + PITCH * nd.shown, most = MAX(content - VIEW_H, 0);
	uint8_t pin[ICON * ICON / 2];
	size_t tl;

	na.scroll = CLAMP(na.scroll, 0, most);
	c[n] = frame(C_FRAME, 0, 0, HUB_CANVAS_W, HUB_CANVAS_H);
	/* the Note tile's page hides the dashboard under it */
	c[n++].flags = na.dash ? HUB_CF_OPAQUE : 0;
	if (nd.notice != NOTICE_NONE) {
		n += notice(&c[n], nd.notice == NOTICE_BT ? TXT_BT : TXT_TIMEOUT,
			    nd.notice == NOTICE_BT ? TXT_CONNECT : TXT_TRY_AGAIN,
			    nt != NULL && nt->pinned, pin);
	} else {
		if (na.scroll == 0 && nt != NULL) {
			size_t time_len = strlen(nt->time);
			int tw = time_len ? hub_text_width(HUB_FONT_BG27, nt->time, time_len) : 60;

			if (nd.shown == 0) {
				memcpy(head, TXT_LOADING "...", sizeof(TXT_LOADING) - 1 + nd.dots);
				tl = sizeof(TXT_LOADING) - 1 + nd.dots;
			} else {
				tl = fit_dots(head, sizeof(head), nt->title, strlen(nt->title),
					      ROW_IN - tw - 44);
			}
			c[n++] =
				text(C_NTITLE, HUB_CF_NOWRAP, 52, 17, ROW_IN - 32, PITCH, head, tl);
			c[n++] = text(C_NTIME, HUB_CF_NOWRAP | HUB_CF_RIGHT, 20, 17, ROW_IN, PITCH,
				      nt->time, time_len);
			c[n++] = note_icon(C_NICON, 20, 20, nt->pinned, pin);
		}
		/* the head's 58 px: an empty line and 30 px under it */
		c[n++] = text(C_LINES, HUB_CF_NOWRAP | HUB_CF_GAPS, 20, VIEW_Y + 1, ROW_IN, VIEW_H,
			      nd.text, nd.len);
		if (most > 0) {
			int h = MAX(16, 65536 / content);

			c[n++] = bar(C_NTHUMB, LVL_THUMB, 566,
				     VIEW_Y + (VIEW_H - h) * na.scroll / most, 2, h);
		}
	}
	if (page_put(c, n, HUB_PF_SLIDES) == 0 && na.scroll > 0 && nd.notice == NOTICE_NONE) {
		hub_scroll_by(SID_NOTE, C_LINES, na.scroll);
	}
}

/* ---- the exit prompt (common_exit_prompt_show 0x5b5bb0) ---- */

/* its text in the middle of a black screen for 5 s, then the app ends */
static void prompt(const char *s)
{
	struct hub_container_def c =
		text(C_PROMPT, HUB_CF_CENTER, 0, 0, HUB_CANVAS_W, PITCH, s, strlen(s));

	for (const char *nl = strchr(s, '\n'); nl != NULL; nl = strchr(nl + 1, '\n')) {
		c.h += PITCH;
	}
	c.y = (HUB_CANVAS_H - c.h) / 2;
	sys_menu_clear_app_items(SID_NOTE);
	if (page_put(&c, 1, 0) != 0) {
		hub_close(SID_NOTE);
		na.ui = UI_NONE;
		return;
	}
	na.ui = UI_PROMPT;
	na.armed = 0;
	arm(T_PROMPT, PROMPT_MS);
}

/* ---- "Save changes?" (app 0x119, 0x600d82; spec 2.4) ---- */

static size_t dialog_opts(char *out)
{
	static const char *const names[] = {"Save", "Discard", "Cancel"};
	char *p = out;

	for (int i = 0; i < 3; i++) {
		size_t len = strlen(names[i]);

		*p++ = LV(i == na.sel ? 15 : 0);
		*p++ = '>';
		*p++ = ' ';
		*p++ = LV(i == na.sel ? 15 : LVL_HALF);
		memcpy(p, names[i], len);
		p += len;
		*p++ = LV(0);
		*p++ = ' ';
		*p++ = '>';
		if (i < 2) {
			*p++ = '\n';
		}
	}
	return p - out;
}

/*
 * The dialog over the draft (0x600d82): a box of 206 x 196 at (177, 46), 1 px white, radius 6,
 * the title 16 px under its top and "Save", "Discard", "Cancel" 42 px apart under it, FG29;
 * the option in focus white with a ">" before it, the others at half white. 16 px further
 * right on the left lens. What is under it is darkened.
 */
static void dialog_open(void)
{
	char opts[48];
	struct hub_container_def c[3] = {
		{.kind = HUB_KIND_TEXT,
		 .id = C_PANEL,
		 .flags = HUB_CF_CENTER | HUB_CF_OPAQUE | HUB_CF_DIM_UNDER,
		 .border_width = 1,
		 .border_color = 15,
		 .border_radius = 6,
		 .padding = 15,
		 .font = HUB_FONT_FG29,
		 .eye_dx = 16,
		 .x = 177,
		 .y = 46,
		 .w = 206,
		 .h = 196,
		 .text = HUB_S(TXT_SAVE_Q)},
		{.kind = HUB_KIND_TEXT,
		 .id = C_QOPTS,
		 .flags = HUB_CF_CAPTURE | HUB_CF_SLIDES | HUB_CF_CENTER | HUB_CF_LEVELS |
			  HUB_CF_NOWRAP,
		 .font = HUB_FONT_FG29,
		 .line_space = 42 - 29,
		 .eye_dx = 16,
		 .x = 178,
		 .y = 46 + 1 + 66,
		 .w = 204,
		 .h = 3 * 29 + 2 * 13,
		 .cap = sizeof(opts)},
	};

	na.sel = 0;
	c[1].text = (struct hub_str){opts, (uint16_t)dialog_opts(opts)};
	if (hub_append(SID_NOTE, c, 2) == 0) {
		na.dialog = true;
	}
}

static void dialog_close(void)
{
	if (na.dialog) {
		na.dialog = false;
		hub_trim(SID_NOTE, 2);
	}
}

/* ---- the Note app's flow (note_handle_event 0x5fd484; spec 4.2, 4.3) ---- */

static void draft_push(uint32_t action, uint32_t entry)
{
	push(SID_NOTE, NOTE_DRAFT_CONTROL, 14, action, entry);
}

static void voice_push(uint32_t action)
{
	push(SID_NOTE, NOTE_DRAFT_VOICE_CONTROL, 15, action, 0);
}

/* an empty draft: the title, and the last part after it */
static void draft_reset(void)
{
	memcpy(dm.text, " " TXT_NEW_NOTE "\x02\n", HEAD_LEN);
	dm.n = 0;
	dm.live = HEAD_LEN;
	dm.live_len = 0;
	na.dstate = 0;
	na.fault = false;
	na.created = false;
	na.auto_draft = false;
	na.anim_y = 0;
	disarm(T_REC);
	disarm(T_FINAL);
	disarm(T_ANIM);
	disarm(T_BAR);
}

static bool draft_has_text(void)
{
	return dm.n > 0 || dm.live_len > 0;
}

/* the feature menu's entries (0x5fc9ca): "Undo last input" and "Save and exit" while the
 * draft has a paragraph, none else (only the menu's own rows) */
static void menu_pick(uint8_t id, int option)
{
	atomic_or(&na.ev, id);
	link_kick();
}

static struct sys_menu_item draft_menu[] = {
	{.name = "Undo last input", .id = EV_UNDO, .pos = 3},
	{.name = "Save and exit", .id = EV_SAVE, .pos = 4},
};

static void draft_menu_set(void)
{
	sys_menu_set_app_items(SID_NOTE, draft_menu, dm.n > 0 ? ARRAY_SIZE(draft_menu) : 0, 0,
			       menu_pick);
}

/* the live text as the last paragraph (0x600b0c final), an empty line after it */
static void commit_live(void)
{
	if (na.ui == UI_DRAFT && dm.live_len > 0) {
		dm.start[dm.n++] = dm.live;
		dm.live += 1 + dm.live_len;
		dm.text[dm.live++] = '\n';
		dm.text[dm.live++] = '\n';
	}
	dm.live_len = 0;
	na.dstate = D_IDLE;
	disarm(T_FINAL);
	disarm(T_ANIM);
	disarm(T_BAR);
}

/*
 * The list (0x5fcc6a): the app's menu entries cleared; unless it is the one the app starts
 * with, the app is asked for the notes again (162 dir INIT, fromNoteId zeros), and the focus
 * is on "Create new note"; after a Save, "Note saved" over it. Back from a note the focus
 * stays on that note. The Note tile's list is not asked for (0x57cb12): the app is told that
 * it shows (page state 7, the browser's page-state hook 0x57ca86).
 */
static void list_open(bool refresh)
{
	static const uint8_t zero[NOTE_ID_LEN];

	if (na.ui != UI_DETAIL) {
		na.focus = 0;
		na.top = 0;
	}
	na.ui = UI_LIST;
	sys_menu_clear_app_items(SID_NOTE);
	list_draw();
	if (na.dash && hub_owner() == SID_NOTE) {
		dashboard_note_page(false);
	}
	if (refresh) {
		/* NoteListRequest {1 dir, 2 fromNoteId, 3 requestId} (0x57e2dc) */
		struct pb_writer w;
		size_t mark;

		reply_begin(&w, NOTE_LIST_REQUEST, link_next_seq());
		mark = pb_sub_begin(&w, 7);
		pb_put_bytes(&w, 2, zero, NOTE_ID_LEN);
		list_req = ++req_seq;
		pb_put_varint(&w, 3, list_req);
		pb_sub_end(&w, mark);
		link_notify(SID_NOTE, w.buf, w.len);
	}
	if (na.saved) {
		na.saved = false;
		sys_menu_hint(TXT_SAVED);
	}
}

/* begin_draft (0x5fca5c): the draft page; from the list the app is told of it at once
 * (CREATE, entry BACKGROUND), the draft the app starts with only at its first recording */
static void draft_open(bool from_list)
{
	draft_reset();
	na.dstate = D_IDLE;
	na.auto_draft = !from_list;
	na.ui = UI_DRAFT;
	na.scroll = 0;
	draft_draw(true);
	draft_menu_set();
	if (from_list) {
		draft_push(NOTE_DRAFT_CREATE, NOTE_ENTRY_BACKGROUND);
		na.created = true;
	}
}

/* capture_start (0x5fc59e): the draft records */
static void capture_start(void)
{
	if (na.dstate != D_IDLE || na.fault || na.dialog) {
		return;
	}
	if (!na.created) {
		draft_push(NOTE_DRAFT_CREATE, NOTE_ENTRY_BACKGROUND);
		na.created = true;
	}
	mic_acquire(SID_NOTE);
	voice_push(NOTE_VOICE_START);
	na.dstate = D_REC;
	dm.live_len = 0;
	na.rec_ms = k_uptime_get();
	na.frame = 0;
	arm(T_REC, REC_MAX_MS);
	arm(T_ANIM, EQ_MS);
	arm(T_BAR, BAR_FROM_MS);
	draft_draw(true);
}

/* capture_stop (0x5fc794): the recording ends, the final text is waited for */
static void capture_stop(bool timeout)
{
	if (na.dstate != D_REC) {
		return;
	}
	mic_release(SID_NOTE);
	voice_push(timeout ? NOTE_VOICE_STOP_TIMEOUT : NOTE_VOICE_STOP_MANUAL);
	na.dstate = D_WAIT;
	na.frame = 0;
	disarm(T_REC);
	disarm(T_BAR);
	arm(T_FINAL, FINAL_WAIT_MS);
	arm(T_ANIM, DOTS_MS);
	draft_draw(true);
}

/* message 0xb: the draft failed; it only takes Save or Discard now */
static void draft_fault(void)
{
	if (na.dstate == D_REC) {
		mic_release(SID_NOTE);
		voice_push(NOTE_VOICE_STOP_MANUAL);
	}
	commit_live();
	na.fault = true;
	draft_draw(true);
	sys_menu_hint(TXT_NOT_SAVED);
}

/* 0x5fc906: SAVE or DISCARD, then back to the list (the frame shrinks into the create row) */
static void draft_finish(bool save)
{
	dialog_close();
	if (na.created) {
		draft_push(save ? NOTE_DRAFT_SAVE : NOTE_DRAFT_DISCARD, 0);
	}
	draft_reset();
	na.saved = save;
	list_open(true);
}

/* show_draft_close (0x5fce5a): a double tap or the menu's "Close" on the draft */
static void draft_close_asked(void)
{
	if (na.dstate == D_REC || na.dstate == D_WAIT || na.dialog) {
		return;
	}
	if (!draft_has_text() && !na.fault) {
		if (na.auto_draft) {
			/* the draft the app started with: the system's close question */
			hub_question_open(SID_NOTE);
		} else {
			draft_finish(false);
		}
		return;
	}
	dialog_open();
}

/* the app ends (event 5, 0x5fe3c8): a draft that the app was told of is dropped */
static void app_end(bool close)
{
	if (na.dstate == D_REC) {
		mic_release(SID_NOTE);
		voice_push(NOTE_VOICE_STOP_MANUAL);
	}
	if (na.created && link_active()) {
		draft_push(NOTE_DRAFT_DISCARD, 0);
	}
	na.dialog = false;
	na.ui = UI_NONE;
	na.dash = false;
	na.armed = 0;
	na.dstate = 0;
	na.created = false;
	sys_menu_clear_app_items(SID_NOTE);
	if (close) {
		hub_close(SID_NOTE);
	}
	k_free(nb);
	nb = NULL;
}

/* stop_for_link_loss (0x5fd234): the phone or its network has gone; a recording's text is
 * kept as the last paragraph, and the app ends with its prompt */
static void link_lost(bool network, bool saved)
{
	if (na.dstate == D_REC) {
		mic_release(SID_NOTE);
	}
	commit_live();
	draft_reset();
	na.dialog = false;
	if (network) {
		prompt(saved ? TXT_NET ".\n" TXT_SAVED "." : TXT_NET);
	} else {
		prompt(saved ? TXT_BT "\n" TXT_SAVED : TXT_BT);
	}
}

/* ---- a note asked of the app (note_data_store.c) ---- */

static void detail_ask_pages(void)
{
	while (nd.asked < nd.pages && nd.asked < nd.next + DETAIL_AHEAD) {
		uint32_t vals[] = {nd.asked, nd.req};

		/* NoteDetailPageRequest {1 noteId, 2 pageId, 3 requestId} */
		send_id(NULL, 0, NOTE_DETAIL_PAGE_REQUEST, 9, nd.id, vals, 2);
		nd.asked++;
	}
}

/* note_detail_page_open (0x5ba30c): a note's page; without the phone it says so and the app is
 * not asked (0x5b920c); on the Note tile's page the app is told of it (page state 8) */
static void detail_open(const struct note *nt)
{
	uint32_t vals[1];

	memset(&nd, 0, sizeof(nd));
	memcpy(nd.id, nt->id, NOTE_ID_LEN);
	/* the head's 58 px before the first line: an empty line and 30 px */
	memcpy(nd.text, "\x08\x07\n", 3);
	nd.len = 3;
	nd.req = ++req_seq;
	vals[0] = nd.req;
	na.ui = UI_DETAIL;
	na.scroll = 0;
	disarm(T_DETAIL);
	disarm(T_LOAD);
	if (na.dash) {
		dashboard_note_page(true);
	}
	if (!link_active()) {
		nd.notice = NOTICE_BT;
	} else if (nt->summary[0] == '\0') {
		/* an empty note is not asked for: "Enter text" */
		memcpy(nd.text + nd.len, TXT_ENTER_TEXT, sizeof(TXT_ENTER_TEXT) - 1);
		nd.len += sizeof(TXT_ENTER_TEXT) - 1;
		nd.shown = 1;
		nd.meta = true;
	} else {
		/* NoteDetailRequest {1 noteId, 2 requestId} */
		send_id(NULL, 0, NOTE_DETAIL_REQUEST, 8, nd.id, vals, 1);
		arm(T_DETAIL, DETAIL_WAIT_MS);
		arm(T_LOAD, LOADING_MS);
	}
	detail_draw();
}

/* ---- the gestures (input 0x5fcf60, 0x5fdfa4; spec 3.1) ---- */

static void dash_close(void);

/* the list's gestures; the Note tile's (0x57cb36 -> the browser's input 0x5b83b2): a tap opens
 * the note in focus, phone or not, a double tap closes the page */
static void list_input(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
		if (na.dash) {
			if (note_n > 0) {
				detail_open(&notes[na.focus]);
			}
		} else if (!link_active()) {
			sys_menu_hint(TXT_BT);
		} else if (na.net_down) {
			na.net_down = false;
			sys_menu_hint(TXT_NET);
		} else if (na.focus == 0) {
			draft_open(true);
		} else {
			detail_open(&notes[na.focus - 1]);
		}
		break;
	case HUB_EVT_SCROLL_BOTTOM:
	case HUB_EVT_SCROLL_TOP: {
		int to = na.focus + (e->type == HUB_EVT_SCROLL_BOTTOM ? 1 : -1);

		if (to >= 0 && to < list_rows()) {
			na.focus = to;
			list_draw();
		}
		break;
	}
	case HUB_EVT_DOUBLE_CLICK:
		if (na.dash) {
			dash_close();
		} else {
			hub_question_open(SID_NOTE);
		}
		break;
	default:
		break;
	}
}

static void draft_input(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_LONG_PRESS:
		if (na.net_down && !na.fault) {
			na.net_down = false;
			sys_menu_hint(TXT_NET);
		} else {
			capture_start();
		}
		break;
	case HUB_EVT_LONG_PRESS_RELEASE:
		capture_stop(false);
		break;
	case HUB_EVT_DOUBLE_CLICK:
		draft_close_asked();
		break;
	case HUB_EVT_SCROLL_BOTTOM:
	case HUB_EVT_SCROLL_TOP:
		/* 28 px a slide, while nothing is recorded (0x600926) */
		if (na.dstate == D_IDLE && !na.fault) {
			na.scroll += e->type == HUB_EVT_SCROLL_BOTTOM ? PITCH : -PITCH;
			draft_draw(false);
		}
		break;
	default:
		break;
	}
}

/* the dialog's input (0x601038): the slides move the focus without wrapping, a tap picks,
 * a double tap is Cancel */
static void dialog_input(const struct hub_event *e)
{
	char opts[48];
	int sel = na.sel;

	switch (e->type) {
	case HUB_EVT_SCROLL_BOTTOM:
	case HUB_EVT_SCROLL_TOP:
		na.sel = CLAMP(sel + (e->type == HUB_EVT_SCROLL_BOTTOM ? 1 : -1), 0, 2);
		if (na.sel != sel) {
			hub_set_text(SID_NOTE, C_QOPTS, opts, dialog_opts(opts));
		}
		break;
	case HUB_EVT_CLICK:
		if (sel == 2) {
			dialog_close();
		} else {
			draft_finish(sel == 0);
		}
		break;
	case HUB_EVT_DOUBLE_CLICK:
		dialog_close();
		break;
	default:
		break;
	}
}

static void app_event(const struct hub_event *e)
{
	switch (hub_question_event(SID_NOTE, e)) {
	case HUB_Q_YES:
		/* "Close this feature?" Yes, or the menu's "Close" (SYSTEM_EXIT 0x4f) */
		if (na.dash) {
			dash_close();
		} else if (na.ui == UI_DRAFT && e->type == HUB_EVT_EXIT_NOTIFY &&
		    !(na.auto_draft && na.dstate == D_IDLE && dm.n == 0)) {
			/* on a draft that has something: as a double tap (0x5fcf60, 0x4f) */
			draft_close_asked();
		} else {
			app_end(true);
		}
		return;
	case HUB_Q_NO:
	case HUB_Q_TAKEN:
		return;
	case HUB_Q_NONE:
		break;
	}
	switch (e->type) {
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		/* another page took the place, or the system closed it */
		if (hub_owner() != SID_NOTE) {
			app_end(false);
		}
		return;
	case HUB_EVT_FOREGROUND_EXIT:
		/* something lies over the page: a recording stops (message 0x19) */
		capture_stop(false);
		return;
	default:
		break;
	}
	if (na.dialog && e->id == C_QOPTS) {
		dialog_input(e);
	} else if (na.ui == UI_LIST) {
		list_input(e);
	} else if (na.ui == UI_DRAFT) {
		draft_input(e);
	} else if (na.ui == UI_DETAIL) {
		if (e->type == HUB_EVT_DOUBLE_CLICK) {
			disarm(T_DETAIL);
			disarm(T_LOAD);
			list_open(false);
		} else if ((e->type == HUB_EVT_SCROLL_BOTTOM || e->type == HUB_EVT_SCROLL_TOP) &&
			   nd.notice == NOTICE_NONE) {
			na.scroll += e->type == HUB_EVT_SCROLL_BOTTOM ? PITCH : -PITCH;
			detail_draw();
		}
	}
}

/* the first look of the app (0x5fc28c's first tick): the phone away, the list, or a draft */
static void app_start(void)
{
	if (na.ui != UI_NONE || get_dashboard_state()->display_mode == 12 || link_updating()) {
		return;
	}
	k_msgq_purge(&note_evq);
	na.saved = false;
	na.dialog = false;
	nb = k_malloc(sizeof(*nb));
	if (nb == NULL) {
		return;
	}
	if (!link_active()) {
		prompt(TXT_BT);
	} else if (note_n > 0) {
		list_open(false);
	} else {
		draft_open(false);
	}
	if (hub_owner() != SID_NOTE) {
		app_end(false);
	}
}

/*
 * A click on the Note tile (0x501a14 -> 0x57cb12): the list of the notes kept for the tile,
 * the Note app's browser without its create row, over the dashboard (whose screen makes way
 * for it); the focus on the first note. Its buffer is the Note app's, from the kernel heap
 * while the page is open.
 */
static void dash_open(void)
{
	if (na.ui != UI_NONE) {
		return;
	}
	nb = k_malloc(sizeof(*nb));
	if (nb == NULL) {
		return;
	}
	k_msgq_purge(&note_evq);
	na.saved = false;
	na.dialog = false;
	na.dash = true;
	list_open(false);
	if (hub_owner() != SID_NOTE) {
		app_end(false);
	}
}

/* A double tap on the tile's list (note_browser_close 0x5b8200 -> 0x57ca9c): the dashboard
 * comes back with the tile in front, and the app is told so (page_state_sync_dashboard_main
 * with the note widget, 6). */
static void dash_close(void)
{
	app_end(true);
	sys_page_closed_back();
	dashboard_view_commit(DASH_PUSH_MAIN);
}

/* The Note tile's note and the phone (0x5b920c "ble offline, show disconnect notice"): the
 * notice while the phone is away; when it is back the note is asked for again. */
static void dash_detail_link(void)
{
	const struct note *nt = note_find(nd.id);
	bool away = !link_active();

	if (away == (nd.notice == NOTICE_BT)) {
		return;
	}
	if (away) {
		nd.notice = NOTICE_BT;
		disarm(T_DETAIL);
		disarm(T_LOAD);
		detail_draw();
	} else if (nt != NULL) {
		detail_open(nt);
	} else {
		list_open(false);
	}
}

static void quick_stop(bool timeout);
static void quick_finish(void);
static void quick_close(const char *hint);
static void quick_draw(const char *error);

/* the time-outs that are due */
static void timers(void)
{
	uint32_t now = k_uptime_get_32();

	for (int t = 0; t < T_COUNT; t++) {
		if (!(na.armed & BIT(t)) || (int32_t)(na.at[t] - now) > 0) {
			continue;
		}
		na.armed &= ~BIT(t);
		switch (t) {
		case T_REC:
			if (na.ui == UI_QUICK) {
				quick_stop(true);
			} else {
				capture_stop(true);
			}
			break;
		case T_FINAL:
			/* "ASR final timeout after 10000ms; completing current text" */
			if (na.ui == UI_QUICK) {
				quick_finish();
				break;
			}
			commit_live();
			draft_menu_set();
			draft_draw(true);
			break;
		case T_DETAIL:
			if (nd.shown == 0 && na.ui == UI_DETAIL) {
				nd.notice = NOTICE_TIMEOUT;
				disarm(T_LOAD);
				detail_draw();
			}
			break;
		case T_PROMPT:
			if (na.ui == UI_QUICK) {
				quick_close(q.state == Q_DONE ? q.hint : NULL);
			} else {
				app_end(true);
			}
			break;
		case T_ANIM:
			if (na.anim_y && (na.dstate == D_REC || na.dstate == D_WAIT)) {
				na.frame++;
				anim_draw();
				arm(T_ANIM, na.dstate == D_REC ? EQ_MS : DOTS_MS);
			}
			break;
		case T_BAR:
			if (na.dstate == D_REC) {
				char name[1];

				if (hub_get_name(SID_NOTE, C_BAR, name, sizeof(name)) < 0) {
					if (na.ui == UI_QUICK) {
						quick_draw(NULL);
					} else {
						draft_draw(true);
					}
				} else {
					bar_draw();
				}
				arm(T_BAR, BAR_MS);
			}
			break;
		case T_LOAD:
			if (na.ui == UI_DETAIL && nd.shown == 0 && nd.notice == NOTICE_NONE) {
				nd.dots = (nd.dots + 1) % 4;
				hub_set_text(SID_NOTE, C_NTITLE, TXT_LOADING "...",
					     sizeof(TXT_LOADING) - 1 + nd.dots);
				arm(T_LOAD, LOADING_MS);
			}
			break;
		default:
			break;
		}
	}
}

/* ---- QuickNote (app 0x112, note_foreground.c; spec 2.5, 4.4) ---- */

#define Q_PANEL_W   560
#define Q_PANEL_MAX 244 /* the panel's height at most: from 7 lines on the text scrolls */
#define Q_CLOSE_MS                                                                                 \
	1000 /* SAVE: the panel goes 1000 ms later, "Note saved" over what was under it */
#define Q_ERROR_MS 4000 /* the error panel's time */
#define HINT_MS    4000 /* the system hint's (system_hint.c) */

#define KEY_DOWN BIT(0)
#define KEY_UP   BIT(1)

static atomic_t draft_key; /* KEY_DOWN / KEY_UP from the touch thread */

/* QuickNote's page in place of the open one, or over the dashboard if that is up (its
 * root is transparent: the page under it stays, a G2's dashboard darkened) */
static int quick_put(const struct hub_container_def *c, uint8_t n)
{
	int err;

	na.drawn = 0;
	if (hub_owner() == SID_NOTE) {
		return hub_rebuild(SID_NOTE, c, n);
	}
	err = sys_page_open_over_dashboard(SID_NOTE, c, n, 0, on_event);
	q.over = err == 0;
	if (err == -EBUSY) {
		err = hub_open_containers(SID_NOTE, c, n, 0, on_event);
	}
	return err;
}

/*
 * The panel (0x6012d8, 0x60144c): 560 wide at the bottom of the screen (16 px further right on
 * the left lens), as high as its text and 50 px more, 244 at most; black, 1 px white, radius 6.
 * In it from (41, top + 9) "New note" at half white, 4 px below it the live text
 * ("Listening..." while it is empty) whose end stays in view; the voice animation at (11, 253)
 * beside its last line. The error panel: "New note", the error and its icon at (11, 253).
 */
static void quick_draw(const char *error)
{
	struct hub_container_def c[5];
	uint8_t err_icon[ICON * ICON / 2];
	bool bar_on = na.dstate == D_REC && k_uptime_get() - na.rec_ms >= BAR_FROM_MS;
	int lines, h, y, n = 0;
	size_t len = draft_view(&lines);
	/* the panel's height follows the lines: the same lines, the same panel */
	uint32_t key = BIT(30) | (uint32_t)lines << 8 | na.dstate << 1 | bar_on;

	if (error == NULL && draw_live(key, len)) {
		return;
	}
	if (error != NULL) {
		len = HEAD_LEN;
		dm.text[0] = LV(LVL_HALF);
		dm.text[len++] = LV(15);
		memcpy(dm.text + len, error, strlen(error));
		len += strlen(error);
		lines = 1;
	}
	h = MIN(PITCH * lines + 50, Q_PANEL_MAX);
	y = HUB_CANVAS_H - h;
	c[n] = frame(C_FRAME, 0, y, Q_PANEL_W, h);
	c[n].flags = HUB_CF_OPAQUE | HUB_CF_DIM_UNDER;
	c[n++].eye_dx = 16;
	c[n] = text(C_BODY, HUB_CF_LEVELS | HUB_CF_GAPS | HUB_CF_TAIL, 41, y + 9, 510, h - 18,
		    dm.text, len);
	c[n].eye_dx = 16;
	c[n++].cap = NOTE_BUF;
	if (error != NULL) {
		const uint8_t *bt;
		int w, ih;

		if (error[0] == 'B' && resource_manger_get(4, 0x3e, &w, &ih, &bt, NULL) == 0) {
			c[n++] = image(C_DOT, 13, 252, w, ih, bt);
		} else {
			/* a boxed "!" of our own */
			memset(err_icon, 0, sizeof(err_icon));
			for (int i = 2; i < 22; i++) {
				icon_px(err_icon, ICON / 2, i, 2);
				icon_px(err_icon, ICON / 2, i, 21);
				icon_px(err_icon, ICON / 2, 2, i);
				icon_px(err_icon, ICON / 2, 21, i);
			}
			for (int i = 6; i < 18; i++) {
				if (i < 14 || i > 15) {
					icon_px(err_icon, ICON / 2, 11, i);
					icon_px(err_icon, ICON / 2, 12, i);
				}
			}
			c[n++] = image(C_DOT, 11, 253, ICON, ICON, err_icon);
		}
		c[n - 1].eye_dx = 16;
	} else {
		na.anim_y = 253;
		c[n] = image(C_ANIM, 11 + 6, 253 + 6, ANIM_W, ANIM_H, NULL);
		c[n++].eye_dx = 16;
		if (bar_on) {
			c[n] = image(C_BAR, 13, 253 + 24, 20, 2, NULL);
			c[n++].eye_dx = 16;
		}
	}
	if (quick_put(c, n) == 0 && error == NULL) {
		na.drawn = key;
		anim_draw();
		if (bar_on) {
			bar_draw();
		}
	}
}

/* the panel goes; with a result, its hint comes in its place (system_hint_show 0x500950) */
static void quick_close(const char *hint)
{
	struct hub_container_def c[3];

	na.armed = 0;
	na.dstate = 0;
	na.drawn = 0;
	if (hint != NULL && hub_rebuild(SID_NOTE, c, sys_menu_hint_build(hint, c, 1, false)) == 0) {
		q.state = Q_HINT;
		arm(T_PROMPT, HINT_MS);
		return;
	}
	app_end(true);
	if (q.over) {
		q.over = false;
		sys_page_closed_back();
	}
}

/* 0x5ff2c0: SAVE when something was heard, DISCARD when not; the panel goes, after a SAVE
 * 1000 ms later with "Note saved" */
static void quick_finish(void)
{
	bool save = dm.live_len > 0;

	if (na.dstate == D_REC) {
		mic_release(SID_NOTE);
	}
	na.dstate = 0;
	draft_push(save ? NOTE_DRAFT_SAVE : NOTE_DRAFT_DISCARD, 0);
	na.created = false;
	if (!save) {
		quick_close(NULL);
		return;
	}
	q.state = Q_DONE;
	q.hint = TXT_SAVED;
	na.armed = 0;
	arm(T_PROMPT, Q_CLOSE_MS);
}

/* the pad's long press with the QUICK_NOTE shortcut (0x5ff470, message 9): without the phone
 * or its network the error panel, else the draft records at once */
static void quick_start(void)
{
	if (na.ui != UI_NONE) {
		return;
	}
	nb = k_malloc(sizeof(*nb));
	if (nb == NULL) {
		return;
	}
	k_msgq_purge(&note_evq);
	na.ui = UI_QUICK;
	draft_reset();
	if (!link_authenticated() || na.net_down) {
		q.state = Q_ERROR;
		quick_draw(link_authenticated() ? TXT_NET : TXT_BT);
		na.net_down = false;
		arm(T_PROMPT, Q_ERROR_MS);
	} else {
		q.state = Q_DRAFT;
		na.dstate = D_REC;
		na.rec_ms = k_uptime_get();
		draft_push(NOTE_DRAFT_CREATE, NOTE_ENTRY_SHORTCUT);
		na.created = true;
		mic_acquire(SID_NOTE);
		voice_push(NOTE_VOICE_START);
		arm(T_REC, REC_MAX_MS);
		arm(T_ANIM, EQ_MS);
		arm(T_BAR, BAR_FROM_MS);
		quick_draw(NULL);
	}
	if (hub_owner() != SID_NOTE) {
		app_end(false);
	}
}

/*
 * The release (or a double tap, or something coming over the panel; capture_stop 0x5ff134): the
 * voice input stops (STOP_MANUAL; STOP_TIMEOUT after 60 s) and the final text is waited for
 * 10 s. Nothing heard: the draft is dropped at once. Only while it records: after a final text
 * the note is kept already, and the release finds nothing to stop ("STOP ignored").
 */
static void quick_stop(bool timeout)
{
	if (na.ui != UI_QUICK || q.state != Q_DRAFT || na.dstate != D_REC) {
		return;
	}
	mic_release(SID_NOTE);
	voice_push(timeout ? NOTE_VOICE_STOP_TIMEOUT : NOTE_VOICE_STOP_MANUAL);
	na.dstate = D_WAIT;
	disarm(T_REC);
	disarm(T_BAR);
	if (dm.live_len == 0) {
		quick_finish();
		return;
	}
	na.frame = 0;
	arm(T_FINAL, FINAL_WAIT_MS);
	arm(T_ANIM, DOTS_MS);
	quick_draw(NULL);
}

/* the app's text for the panel (message 2): the live text, the whole note */
static void quick_asr(const uint8_t *m, uint32_t len)
{
	uint32_t from = pb_get_varint(m, len, 1, 0);
	uint32_t lines = pb_get_varint(m, len, 3, 0);
	uint32_t n;
	const char *s = get_text(m, len, 2, &n);
	char *live = dm.text + HEAD_LEN + 1;

	if (q.state != Q_DRAFT) {
		return;
	}
	if (from > dm.live_len || (from < dm.live_len && (live[from] & 0xc0) == 0x80) ||
	    lines > UINT16_MAX || (lines == 0 && n != 0) || HEAD_LEN + 1 + from + n > NOTE_BUF) {
		/* message 4: "Something went wrong. Note not saved." */
		if (na.dstate == D_REC) {
			mic_release(SID_NOTE);
		}
		draft_push(NOTE_DRAFT_DISCARD, 0);
		na.created = false;
		quick_close(TXT_NOT_SAVED);
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		live[from + i] = s[i] != '\n' && (uint8_t)s[i] < 0x20 ? ' ' : s[i];
	}
	dm.live_len = from + n;
	if (pb_get_varint(m, len, 4, 0) != 0) {
		/* a final text is the note, whether the pad is still held or not: the microphone
		 * goes and the note is kept at once, no STOP sent (0x5ff696 -> 0x5ff34c ->
		 * 0x5ff2c0) */
		quick_finish();
		return;
	}
	quick_draw(NULL);
}

static void quick_event(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_LONG_PRESS_RELEASE:
	case HUB_EVT_DOUBLE_CLICK:
	case HUB_EVT_FOREGROUND_EXIT:
		/* a double tap, and a page that comes over the panel, are the release */
		quick_stop(false);
		if (q.state == Q_HINT && e->type == HUB_EVT_DOUBLE_CLICK) {
			quick_close(NULL);
		}
		break;
	case HUB_EVT_CLICK:
	case HUB_EVT_SCROLL_TOP:
	case HUB_EVT_SCROLL_BOTTOM:
		/* a tap closes the error panel; any click or slide the hint */
		if (q.state == Q_ERROR || q.state == Q_HINT) {
			quick_close(NULL);
		}
		break;
	case HUB_EVT_EXIT_NOTIFY:
		/* SYSTEM_EXIT: abort, the draft dropped, no hint */
		if (na.created) {
			if (na.dstate == D_REC) {
				mic_release(SID_NOTE);
			}
			draft_push(NOTE_DRAFT_DISCARD, 0);
			na.created = false;
		}
		quick_close(NULL);
		break;
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		if (hub_owner() != SID_NOTE) {
			q.over = false;
			app_end(false);
		}
		break;
	default:
		break;
	}
}

void note_draft_key(bool down)
{
	atomic_or(&draft_key, down ? KEY_DOWN : KEY_UP);
	link_kick();
}

/* ---- the app's messages ---- */

/*
 * NoteDraftAsrResult {1 replaceFrom, 2 text, 3 lineCount, 4 isFinal} for the Note app's draft
 * (0x5fd484 message 3, 0x600b0c): taken while it records or waits for the final text, the
 * text from byte replaceFrom on; a final one becomes the last paragraph. A range that does not
 * fit, cuts a character or would overflow the draft is the draft's failure (message 0xb).
 */
static void app_asr(const uint8_t *m, uint32_t len)
{
	uint32_t from = pb_get_varint(m, len, 1, 0);
	uint32_t lines = pb_get_varint(m, len, 3, 0);
	bool final = pb_get_varint(m, len, 4, 0) != 0;
	uint32_t n;
	const char *s = get_text(m, len, 2, &n);
	char *live = dm.text + dm.live + 1;

	if (na.ui != UI_DRAFT || !recording() || na.fault) {
		return;
	}
	/* room for the text, the empty line after it and the hint that follows a commit */
	if (from > dm.live_len || (from < dm.live_len && (live[from] & 0xc0) == 0x80) ||
	    lines > UINT16_MAX || (lines == 0 && n != 0) || dm.n == PARA_MAX ||
	    dm.live + 1 + from + n + 2 + sizeof(TXT_LONG_PRESS) > NOTE_BUF) {
		draft_fault();
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		live[from + i] = s[i] != '\n' && (uint8_t)s[i] < 0x20 ? ' ' : s[i];
	}
	dm.live_len = from + n;
	if (final) {
		/* the paragraph is done; a recording ends with it, without a STOP of its own
		 * (the release that follows finds the draft idle: "STOP ignored") */
		if (na.dstate == D_REC) {
			mic_release(SID_NOTE);
			disarm(T_REC);
		}
		commit_live();
		draft_menu_set();
	}
	draft_draw(true);
}

/*
 * A note's head (command 2, NoteDetailMeta {1 noteId, 5 totalPages, 6 totalLines, 7 errorCode,
 * 8 requestId}) or one of its pages (command 3, NoteDetailPage {1 noteId, 2 pageId,
 * 3 pageLineCount, 4 pageText, 7 errorCode}). A G2 takes them only for the note that is open
 * in its Note app's detail view: the one it asked for, or that note pushed again; another is
 * refused with FAIL (note_parse_detail_meta 0x57f5ca -> note_data_detail_begin 0x5170b0
 * "note detail meta ignored: not the open note"; note_parse_detail_page 0x57f760 ->
 * note_detail_page_belongs 0x517430 "note detail page dropped"; 0x57e21c makes the refusal
 * FAIL). The checks a G2 makes before that, in its order: a noteId of 16 bytes
 * (INVALID_LENGTH), the app's own errorCode (acknowledged with that code), at most 9 lines a
 * page (INVALID_LENGTH); a head with totalPages and totalLines not both zero or both set is
 * refused ("note detail meta inconsistent").
 */
static uint32_t note_detail(uint32_t cmd, const uint8_t *m, uint32_t len)
{
	uint32_t app_err = pb_get_varint(m, len, 7, 0) & 0xff;
	uint32_t id_len, req;
	const uint8_t *id = pb_get_bytes(m, len, 1, &id_len);
	uint32_t pages = pb_get_varint(m, len, 5, 0), lines = pb_get_varint(m, len, 6, 0);

	if (id_len != NOTE_ID_LEN) {
		return NOTE_ERR_LENGTH;
	}
	if (app_err != 0) {
		if (na.ui == UI_DETAIL && cmd == NOTE_DETAIL_META && nd.shown == 0 &&
		    memcmp(id, nd.id, NOTE_ID_LEN) == 0) {
			/* a head that failed: "Connection time out" */
			arm(T_DETAIL, 0);
			link_kick();
		}
		return app_err;
	}
	if (cmd == NOTE_DETAIL_PAGE && pb_get_varint(m, len, 3, 0) > NOTE_PAGE_LINES_MAX) {
		return NOTE_ERR_LENGTH;
	}
	if (na.ui != UI_DETAIL || memcmp(id, nd.id, NOTE_ID_LEN) != 0 ||
	    nd.notice != NOTICE_NONE) {
		return RESULT_FAIL;
	}
	if (cmd == NOTE_DETAIL_META) {
		req = pb_get_varint(m, len, 8, 0);
		if ((pages == 0) != (lines == 0) || (req != 0 && req != nd.req)) {
			return RESULT_FAIL;
		}
		nd.meta = true;
		nd.pages = pages;
		detail_ask_pages();
		return 0;
	}
	return nd.meta ? 0 : RESULT_FAIL;
}

/* an accepted page of the open note (note_data_detail_on_page 0x5176c8): its lines are kept
 * when it is the one that is to come next and they fit; 165 NotePageLoadDone {1 noteId,
 * 2 startPageId, 3 endPageId} answers it */
static void detail_page(struct link_msg *msg, uint32_t magic, const uint8_t *m, uint32_t len)
{
	uint32_t page = pb_get_varint(m, len, 2, 0);
	uint32_t n;
	const char *s = get_text(m, len, 4, &n);
	uint32_t vals[] = {page, page};

	if (page == nd.next && nd.len + n + 2 <= NOTE_BUF) {
		for (uint32_t i = 0; i < n; i++) {
			nd.text[nd.len++] = s[i] != '\n' && (uint8_t)s[i] < 0x20 ? ' ' : s[i];
		}
		if (n > 0 && s[n - 1] != '\n') {
			nd.text[nd.len++] = '\n';
		}
		nd.shown += pb_get_varint(m, len, 3, 0);
		nd.next++;
		disarm(T_DETAIL);
		disarm(T_LOAD);
		detail_ask_pages();
		detail_draw();
	}
	send_id(msg, magic, NOTE_PAGE_LOAD_DONE, 10, nd.id, vals, 2);
}

/*
 * NoteControl {1 cmd, 2 entry, 4 noteId} (note_parse_control 0x57f8e4): CLEAR_ALL empties the
 * list; REFRESH only waits for the app's next list; DETAIL_INVALID closes the detail of its
 * note if that one is open and wants a noteId of 16 bytes; START and CLOSE open and close
 * nothing; a command the G2 does not know is NOT_SUPPORT.
 */
static uint32_t note_control(const uint8_t *m, uint32_t len)
{
	uint32_t ctrl = pb_get_varint(m, len, 1, 0);
	uint32_t id_len;
	const uint8_t *id;

	if (ctrl == 0 || ctrl > NOTE_CTRL_MAX) {
		return RESULT_NOT_SUPPORT;
	}
	if (ctrl == NOTE_CTRL_CLEAR_ALL) {
		k_mutex_lock(&note_lock, K_FOREVER);
		note_n = 0;
		k_mutex_unlock(&note_lock);
		list_changed();
	}
	id = pb_get_bytes(m, len, 4, &id_len);
	if (ctrl == NOTE_CTRL_MAX) {
		if (id_len != NOTE_ID_LEN) {
			return NOTE_ERR_LENGTH;
		}
		if (na.ui == UI_DETAIL && memcmp(id, nd.id, NOTE_ID_LEN) == 0) {
			/* "note detail invalidated by app": back to the list */
			list_open(false);
		}
	}
	return 0;
}

/* The notes changed (a list, a modification, CLEAR_ALL): the tile shows them, on both lenses
 * (the tile's refresh hook 0x57cac0 -> NoteWidget_init_Reflash 0x57cd96); a list that is shown
 * is drawn anew, the focus on the same note. */
static void list_changed(void)
{
	if (is_master() == 1) {
		peer_send();
	}
	dashboard_data_changed();
	if (na.ui == UI_LIST) {
		na.focus = MIN(na.focus, MAX(list_rows() - 1, 0));
		list_draw();
	}
}

/*
 * NoteDataPackage: each command of the app (list 3, detail meta 4 and page 5, control 6,
 * draft ASR result 13, network status 16) is acknowledged with NOTE_COMM_RESP, field 12
 * NoteCommResp {1 ackedCommand, 2 errorCode} (note_parse_rx_package 0x57fc68,
 * note_complete_rx_package 0x57e172): NOT_SUPPORT for a command the G2 does not know,
 * PB_ERROR for one that comes without its own message. The app's own NOTE_COMM_RESP and a
 * message whose command or magic does not fit 8 bits get no answer (0x57fbbc). The ASR text
 * and the network state are acknowledged with SUCCESS when an app that takes them runs, FAIL
 * otherwise (0x601812). START and CLOSE are reported back (161 NOTE_STATUS_NOTIFY {1 cmd,
 * 2 entry}, 0x57e3d6), an accepted page with 165.
 */
static void handle_note(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	static const uint8_t fields[] = {0, 3, 4, 5, 6, 13, 16};
	uint32_t err = 0, ctrl = 0, entry = 0;
	uint32_t len;
	const uint8_t *m = cmd_msg(msg, fields, sizeof(fields), cmd, &len);

	if (cmd == NOTE_COMM_RESP || !g2_header_fits(cmd, magic)) {
		return;
	}
	if (cmd == 0 || cmd >= sizeof(fields)) {
		err = RESULT_NOT_SUPPORT;
	} else if (m == NULL) {
		err = NOTE_ERR_PB;
	} else {
		switch (cmd) {
		case NOTE_LIST_ITEM:
			err = note_list(m, len);
			break;
		case NOTE_DETAIL_META:
		case NOTE_DETAIL_PAGE:
			err = note_detail(cmd, m, len);
			break;
		case NOTE_CONTROL:
			err = note_control(m, len);
			ctrl = pb_get_varint(m, len, 1, 0);
			entry = pb_get_varint(m, len, 2, 0);
			break;
		case NOTE_DRAFT_ASR_RESULT:
			if (na.ui == UI_QUICK) {
				quick_asr(m, len);
			} else if (na.ui != UI_NONE) {
				app_asr(m, len);
			} else {
				err = RESULT_FAIL;
			}
			break;
		default: /* NOTE_NETWORK_STATUS */
			na.net_down = pb_get_varint(m, len, 1, 0) != 0;
			if (na.net_down && na.ui == UI_QUICK && q.state == Q_DRAFT) {
				/* message 8: the voice input stops, the draft is kept or dropped
				 * and the panel goes with "Network error[. Note saved]" */
				bool text = dm.live_len > 0;

				if (na.dstate == D_REC) {
					mic_release(SID_NOTE);
					voice_push(NOTE_VOICE_STOP_MANUAL);
				}
				draft_push(text ? NOTE_DRAFT_SAVE : NOTE_DRAFT_DISCARD, 0);
				na.created = false;
				na.net_down = false;
				quick_close(text ? TXT_NET ". " TXT_SAVED : TXT_NET);
			} else if (na.net_down && na.ui == UI_DRAFT) {
				/* message 0x14: a draft with text is kept (SAVE), an empty one
				 * dropped, and the app ends with "Network error" */
				bool text = draft_has_text();

				capture_stop(false);
				if (na.created) {
					draft_push(text ? NOTE_DRAFT_SAVE : NOTE_DRAFT_DISCARD, 0);
				}
				na.created = false;
				link_lost(true, text);
			}
			break;
		}
	}
	respond(msg, NOTE_COMM_RESP, magic, 12, cmd, err);
	if (cmd == NOTE_CONTROL && err == 0 &&
	    (ctrl == NOTE_CTRL_START || ctrl == NOTE_CTRL_CLOSE)) {
		respond(msg, NOTE_STATUS_NOTIFY, magic, 11, ctrl, entry);
	}
	if (cmd == NOTE_DETAIL_PAGE && err == 0) {
		detail_page(msg, magic, m, len);
	}
}

/* ---- BLE work thread ---- */

static void note_tick(struct ble_context *ctx)
{
	struct hub_event e;
	atomic_val_t key, ev;
	uint32_t now, next = UINT32_MAX;

	if (is_master() != 1) {
		return;
	}
	key = atomic_clear(&draft_key);
	if (key & KEY_DOWN) {
		quick_start();
	}
	if (key & KEY_UP) {
		quick_stop(false);
	}
	ev = atomic_clear(&na.ev);
	if (ev & EV_START) {
		app_start();
	}
	if (ev & EV_DASH) {
		dash_open();
	}
	if ((ev & EV_UNDO) && na.ui == UI_DRAFT && na.dstate == D_IDLE && dm.n > 0) {
		/* message 5: the last paragraph goes, the app is told */
		draft_push(NOTE_DRAFT_UNDO, 0);
		dm.live = dm.start[--dm.n];
		draft_menu_set();
		draft_draw(true);
	}
	if ((ev & EV_SAVE) && na.ui == UI_DRAFT && na.dstate == D_IDLE) {
		draft_finish(true);
	}
	while (k_msgq_get(&note_evq, &e, K_NO_WAIT) == 0) {
		if (e.owner != SID_NOTE) {
			continue;
		}
		if (na.ui == UI_QUICK) {
			quick_event(&e);
		} else if (na.ui != UI_NONE) {
			app_event(&e);
		}
	}
	/* without the phone QuickNote's panel goes with its hint (message 10); the Note app's
	 * draft and note end with the prompt (0x5fbeca), its list stays */
	if (!link_authenticated() && na.ui == UI_QUICK && q.state == Q_DRAFT) {
		bool text = dm.live_len > 0;

		if (na.dstate == D_REC) {
			mic_release(SID_NOTE);
		}
		na.created = false;
		quick_close(text ? TXT_BT ". " TXT_SAVED : TXT_BT);
	}
	if (!link_active() && (na.ui == UI_DRAFT || (na.ui == UI_DETAIL && !na.dash))) {
		na.created = false;
		link_lost(false, na.ui == UI_DRAFT && draft_has_text());
	}
	if (na.dash && na.ui == UI_DETAIL) {
		dash_detail_link();
	}
	if (peer_owed) {
		peer_send();
	}
	timers();
	now = k_uptime_get_32();
	for (int t = 0; t < T_COUNT; t++) {
		if (na.armed & BIT(t)) {
			next = MIN(next, (uint32_t)MAX((int32_t)(na.at[t] - now), 1));
		}
	}
	if (peer_owed) {
		next = MIN(next, PEER_RETRY_MS);
	}
	if (next != UINT32_MAX) {
		k_timer_start(&na.timer, K_MSEC(next), K_NO_WAIT);
	}
}

static void note_init(void)
{
	k_timer_init(&na.timer, timer_fn, NULL);
}

/* ui/sys_pages.c, ui/screen_task.c: the start is note_tick()'s (app_start()) */
void note_menu_start(void)
{
	atomic_or(&na.ev, EV_START);
	link_kick();
}

void note_peer_sync(void)
{
	peer_owed = true;
	link_kick();
}

/* ui/screens/dashboard_pages.c (the display thread): the page is note_tick()'s (dash_open()) */
void note_dashboard_open(void)
{
	atomic_or(&na.ev, EV_DASH);
	link_kick();
}

G2_SERVICE_DEFINE(note_service, .sid = SID_NOTE, .handle = handle_note, .tick = note_tick,
		  .init = note_init);
