/*
 * Phone protocol: the notes (service 0x12, UI_NOTE_APP_ID).
 *
 * The app keeps a copy of its note list on the glasses (NOTE_LIST_ITEM) and acknowledges
 * every message of the other side with NOTE_COMM_RESP. QuickNote (the G2's app 0x112,
 * note_foreground.c) records a voice draft while the pad with its shortcut is held.
 *
 * Every message is NoteDataPackage {1 commandId, 2 magicRandom, <field>: the command's
 * message}; field numbers and values: the G2 app 2.4.0 definitions (tests/reg/ref_g2/
 * note_*.ref). The pages are the master's: the notes run on the right lens only.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_note.h"
#include "drivers/mic/dmic.h"
#include "ui/hub/hub.h"

/* ---- commands and values (the app's names) ---- */

enum note_cmd {
	NOTE_LIST_ITEM = 1,
	NOTE_DETAIL_META = 2,
	NOTE_DETAIL_PAGE = 3,
	NOTE_CONTROL = 4,
	NOTE_DRAFT_ASR_RESULT = 5,
	NOTE_NETWORK_STATUS = 6,
	NOTE_COMM_RESP = 166,
	NOTE_DRAFT_CONTROL = 167,
	NOTE_DRAFT_VOICE_CONTROL = 168,
};

#define NOTE_ID_LEN             16 /* bytes of a noteId */
#define NOTE_PAGE_LINES_MAX     9  /* NoteDetailPage.pageLineCount */
#define NOTE_CTRL_MAX           5  /* NoteCtrlCmd: START 1 ... DETAIL_INVALID 5 */
#define NOTE_ERR_PB             5  /* eErrorCode PB_ERROR */
#define NOTE_ERR_LENGTH         11 /* eErrorCode INVALID_LENGTH */
#define NOTE_UPDATE_FULL        1
#define NOTE_BATCH_OK           0 /* NoteBatchStatus: a batch, more may follow */
#define NOTE_CTRL_CLEAR_ALL     3
#define NOTE_DRAFT_CREATE       1 /* NoteDraftControlAction */
#define NOTE_DRAFT_SAVE         3
#define NOTE_DRAFT_DISCARD      4
#define NOTE_ENTRY_SHORTCUT     1 /* NoteEntry SHORTCUT_FOREGROUND */
#define NOTE_VOICE_START        1 /* NoteDraftVoiceAction */
#define NOTE_VOICE_STOP_MANUAL  2
#define NOTE_VOICE_STOP_TIMEOUT 3

/* gui_strings ids shown on the pages */
#define STR_RECORDING      68 /* "QuickNote recording..." */
#define STR_RELEASE        69 /* "Release to Finish Recording" */

/* ---- sizes ---- */

#define ITEM_TEXT     48  /* bytes of an item's title with its NUL */
#define NOTE_MAX      8
#define DRAFT_MAX     256 /* bytes of a voice draft shown */
#define DRAFT_TIMEOUT 30  /* s without a recognised word: the draft is kept and closed */

/* ---- one bounded store of keyed items ---- */

struct item {
	uint32_t key;   /* uid, sessionId, hash of the noteId */
	uint16_t order; /* the app's index */
	uint8_t flag;   /* completed, pinned */
	char text[ITEM_TEXT];
};

struct store {
	struct item *it;
	uint8_t n;
	uint8_t max;
};

static struct item note_items[NOTE_MAX];
static struct store notes = {note_items, 0, NOTE_MAX};

static struct item *store_find(struct store *s, uint32_t key)
{
	for (int i = 0; i < s->n; i++) {
		if (s->it[i].key == key) {
			return &s->it[i];
		}
	}
	return NULL;
}

/* the item of `key`, a new one at the end without one; NULL when full */
static struct item *store_put(struct store *s, uint32_t key)
{
	struct item *it = store_find(s, key);

	if (it == NULL && s->n < s->max) {
		it = &s->it[s->n++];
		memset(it, 0, sizeof(*it));
		it->key = key;
	}
	return it;
}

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

/* the same into a title of `size` bytes */
static void get_title(const uint8_t *m, uint32_t len, uint32_t num, char *out, size_t size)
{
	uint32_t n;
	const char *s = get_text(m, len, num, &n);

	n = utf8_fit((const uint8_t *)s, n, size - 1);
	memcpy(out, s, n);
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

/* ---- pages ---- */

enum container_id {
	C_HEAD = 1,
	C_BODY = 2,
	C_LIST = 3,
};

#define LINES      (HUB_CANVAS_H / HUB_LINE_H)  /* text lines of the canvas: 10 */
#define HEAD_H     HUB_LINE_H                   /* one line */
#define BODY_H     ((LINES - 1) * HUB_LINE_H)   /* the nine lines below it */

static void on_event(const struct hub_event *e);

/* the voice draft: what it is, and the recognised text (the G1 QuickNote's strings) */
static const struct hub_container_def draft_containers[] = {
	{.kind = HUB_KIND_TEXT,
	 .id = C_HEAD,
	 .flags = HUB_CF_CENTER,
	 .w = HUB_CANVAS_W,
	 .h = HEAD_H,
	 .text = HUB_SID(STR_RECORDING)},
	{.kind = HUB_KIND_TEXT,
	 .id = C_BODY,
	 .flags = HUB_CF_TAIL,
	 .y = HEAD_H,
	 .w = HUB_CANVAS_W,
	 .h = BODY_H,
	 .cap = DRAFT_MAX,
	 .text = HUB_SID(STR_RELEASE)},
};

static const struct hub_page_def draft_page = {
	.owner = SID_NOTE,
	.count = ARRAY_SIZE(draft_containers),
	.flags = HUB_PF_TIMEOUT(DRAFT_TIMEOUT),
	.containers = draft_containers,
	.on_event = on_event,
};

/* ---- state ---- */

#define KEY_DOWN BIT(0)
#define KEY_UP   BIT(1)

/* hub events waiting for the BLE work thread */
/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(note_evq, sizeof(struct hub_event), 8, 2);

static atomic_t draft_key; /* KEY_DOWN / KEY_UP from the touch thread */

static bool note_batches; /* a full note list continues in the next batch */

static struct {
	bool open;  /* CREATE sent, SAVE or DISCARD not yet */
	bool voice; /* START sent, STOP not yet */
	bool heard; /* a result replaced the "release" notice */
	uint16_t dropped; /* characters of the text the full page no longer holds */
} draft;

/* hub events (system work queue) -> note_tick() */
static void on_event(const struct hub_event *e)
{
	k_msgq_put(&note_evq, e, K_NO_WAIT);
	link_kick();
}

/* ---- note (0x12) ---- */

/* FNV-1a: the 16 bytes of a noteId as the store's key */
static uint32_t id_key(const uint8_t *d, uint32_t len)
{
	uint32_t h = 2166136261u;

	while (len--) {
		h = (h ^ *d++) * 16777619u;
	}
	return h;
}

/* NoteItem {1 noteId, 3 isPinned, 4 title} */
static void note_item(const uint8_t *m, uint32_t len, void *arg)
{
	uint32_t id_len;
	const uint8_t *id = pb_get_bytes(m, len, 1, &id_len);
	struct item *it = store_put(&notes, id_key(id, id_len));

	if (it != NULL) {
		it->flag = pb_get_varint(m, len, 3, 0) != 0;
		get_title(m, len, 4, it->text, sizeof(it->text));
	}
}

/*
 * NoteListItem {2 updateType, 4 batchStatus, 7 items}: a full list replaces the notes held
 * (its batches add up until one says there is no more), a modification changes its notes.
 */
static void note_list(const uint8_t *m, uint32_t len)
{
	if (pb_get_varint(m, len, 2, 0) == NOTE_UPDATE_FULL) {
		if (!note_batches) {
			notes.n = 0;
		}
		note_batches = pb_get_varint(m, len, 4, 0) == NOTE_BATCH_OK;
	}
	each(m, len, 7, note_item, NULL);
}

/*
 * NoteDraftAsrResult {1 replaceFrom, 2 text}: the text from character replaceFrom on, in the
 * page's text (which drops its oldest characters when full: they are counted off).
 */
static void draft_text(const uint8_t *m, uint32_t len)
{
	uint32_t from = pb_get_varint(m, len, 1, 0);
	uint32_t n;
	const char *s = get_text(m, len, 2, &n);
	uint32_t at = draft.heard ? MIN(from - MIN(from, draft.dropped), HUB_TEXT_END - 1) : 0;
	int start = hub_put_text(SID_NOTE, C_BODY, at, s, n);

	if (start >= 0) {
		draft.dropped += at - start;
	}
	draft.heard = true;
}

/*
 * The right touch bar held: the draft page opens (over the dashboard, if it is up: the hub
 * asks it to give way).
 */
static void draft_start(void)
{
	if (draft.open || !link_authenticated() || hub_open(&draft_page) != 0) {
		return;
	}
	draft.open = true;
	draft.voice = true;
	draft.heard = false;
	draft.dropped = 0;
	mic_acquire(SID_NOTE);
	push(SID_NOTE, NOTE_DRAFT_CONTROL, 14, NOTE_DRAFT_CREATE, NOTE_ENTRY_SHORTCUT);
	push(SID_NOTE, NOTE_DRAFT_VOICE_CONTROL, 15, NOTE_VOICE_START, 0);
}

/* the voice input stops (NoteDraftVoiceControl) and the draft is kept or dropped */
static void draft_end(uint32_t stop, uint32_t action)
{
	if (!draft.open) {
		return;
	}
	if (draft.voice) {
		draft.voice = false;
		mic_release(SID_NOTE);
		push(SID_NOTE, NOTE_DRAFT_VOICE_CONTROL, 15, stop, 0);
	}
	draft.open = false;
	push(SID_NOTE, NOTE_DRAFT_CONTROL, 14, action, 0);
	hub_close(SID_NOTE);
}

/* the release keeps the note (the G1 saves on release), a double tap drops it */
static void draft_event(const struct hub_event *e)
{
	bool timeout = e->reason == HUB_EXIT_TIMEOUT;

	switch (e->type) {
	case HUB_EVT_LONG_PRESS_RELEASE:
		draft_end(NOTE_VOICE_STOP_MANUAL, NOTE_DRAFT_SAVE);
		break;
	case HUB_EVT_DOUBLE_CLICK:
		draft_end(NOTE_VOICE_STOP_MANUAL, NOTE_DRAFT_DISCARD);
		break;
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		if (hub_owner() != SID_NOTE) {
			draft_end(timeout ? NOTE_VOICE_STOP_TIMEOUT : NOTE_VOICE_STOP_MANUAL,
				  timeout ? NOTE_DRAFT_SAVE : NOTE_DRAFT_DISCARD);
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

/*
 * A note's head (command 2, NoteDetailMeta {1 noteId, 5 totalPages, 6 totalLines, 7 errorCode,
 * 8 requestId}) or one of its pages (command 3, NoteDetailPage {1 noteId, 2 pageId,
 * 3 pageLineCount, 4 pageText, 7 errorCode}). A G2 takes them only for the note that is open
 * in its Note app's detail view: the one it asked for, or that note pushed again. These
 * glasses have no Note app, so no note is ever open and each is refused as a G2 refuses one
 * for another note: FAIL (note_parse_detail_meta 0x57f5ca -> note_data_detail_begin 0x5170b0
 * "note detail meta ignored: not the open note"; note_parse_detail_page 0x57f760 ->
 * note_detail_page_belongs 0x517430 "note detail page dropped"; 0x57e21c makes the refusal
 * FAIL). The checks a G2 makes before that, in its order: a noteId of 16 bytes
 * (INVALID_LENGTH), the app's own errorCode (acknowledged with that code), at most 9 lines a
 * page (INVALID_LENGTH).
 */
static uint32_t note_detail(uint32_t cmd, const uint8_t *m, uint32_t len)
{
	uint32_t app_err = pb_get_varint(m, len, 7, 0) & 0xff;
	uint32_t id_len;

	pb_get_bytes(m, len, 1, &id_len);
	if (id_len != NOTE_ID_LEN) {
		return NOTE_ERR_LENGTH;
	}
	if (app_err != 0) {
		return app_err;
	}
	if (cmd == NOTE_DETAIL_PAGE && pb_get_varint(m, len, 3, 0) > NOTE_PAGE_LINES_MAX) {
		return NOTE_ERR_LENGTH;
	}
	return RESULT_FAIL;
}

/*
 * NoteControl {1 cmd, 2 entry, 4 noteId} (note_parse_control 0x57f8e4): CLEAR_ALL empties the
 * list; REFRESH only waits for the app's next list; DETAIL_INVALID closes the detail of its
 * note if that one is open, which none is here, and wants a noteId of 16 bytes; a command the
 * G2 does not know is NOT_SUPPORT.
 */
static uint32_t note_control(const uint8_t *m, uint32_t len)
{
	uint32_t ctrl = pb_get_varint(m, len, 1, 0);
	uint32_t id_len;

	if (ctrl == 0 || ctrl > NOTE_CTRL_MAX) {
		return RESULT_NOT_SUPPORT;
	}
	if (ctrl == NOTE_CTRL_CLEAR_ALL) {
		notes.n = 0;
	}
	pb_get_bytes(m, len, 4, &id_len);
	return ctrl == NOTE_CTRL_MAX && id_len != NOTE_ID_LEN ? NOTE_ERR_LENGTH : 0;
}

/*
 * NoteDataPackage: each command of the app (list 3, detail meta 4 and page 5, control 6,
 * draft ASR result 13, network status 16) is acknowledged with NOTE_COMM_RESP, field 12
 * NoteCommResp {1 ackedCommand, 2 errorCode} (note_parse_rx_package 0x57fc68,
 * note_complete_rx_package 0x57e172): NOT_SUPPORT for a command the G2 does not know,
 * PB_ERROR for one that comes without its own message. The app's own NOTE_COMM_RESP and a
 * message whose command or magic does not fit 8 bits get no answer (0x57fbbc).
 */
static void handle_note(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	static const uint8_t fields[] = {0, 3, 4, 5, 6, 13, 16};
	uint32_t err = 0;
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
			note_list(m, len);
			break;
		case NOTE_DETAIL_META:
		case NOTE_DETAIL_PAGE:
			err = note_detail(cmd, m, len);
			break;
		case NOTE_CONTROL:
			err = note_control(m, len);
			break;
		case NOTE_DRAFT_ASR_RESULT:
			if (draft.open) {
				draft_text(m, len);
			} else {
				err = RESULT_FAIL;
			}
			break;
		default: /* NOTE_NETWORK_STATUS: nothing here shows it */
			break;
		}
	}
	respond(msg, NOTE_COMM_RESP, magic, 12, cmd, err);
}

/* ---- BLE work thread ---- */

static void note_tick(struct ble_context *ctx)
{
	struct hub_event e;
	atomic_val_t key;

	if (is_master() != 1) {
		return;
	}
	key = atomic_clear(&draft_key);
	if (key & KEY_DOWN) {
		draft_start();
	}
	if (key & KEY_UP) {
		draft_end(NOTE_VOICE_STOP_MANUAL, NOTE_DRAFT_SAVE);
	}
	while (k_msgq_get(&note_evq, &e, K_NO_WAIT) == 0) {
		if (e.owner == SID_NOTE) {
			draft_event(&e);
		}
	}
	/* without the phone the pages have nothing to show */
	if (!link_authenticated()) {
		draft_end(NOTE_VOICE_STOP_MANUAL, NOTE_DRAFT_DISCARD);
	}
}

G2_SERVICE_DEFINE(note_service, .sid = SID_NOTE, .handle = handle_note, .tick = note_tick);
