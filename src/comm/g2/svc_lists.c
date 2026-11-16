/*
 * Phone protocol: the list-style apps.
 *
 *   0x03 menu       the apps the glasses offer: accepted (the G1 has no app menu)
 *   0x0C quicklist  the task list, kept here and drawn in the dashboard's widget pane
 *   0x12 note       the note list, kept here; a voice draft on a hub page
 *
 * Every message is {1 commandId, 2 magicRandom, <field>: the command's message}. What the
 * services share: the answer {1 cmd, 2 magic, field: {1 a, 2 b}} (respond()) and the pushes
 * of the same shape (push()), one bounded store of keyed items (struct store) for the lists
 * the app keeps on the glasses, and the hub's events of the two pages, which arrive on the
 * system work queue and are answered from the BLE work thread (lists_tick()). Field numbers
 * and values: the G2 app 2.4.0 definitions (tests/reg/ref_g2/menu_set.ref, quicklist_*.ref,
 * note_*.ref). Terminal (0x30) is svc_terminal.c.
 *
 * The pages are the master's: notes run on the right lens only. The quicklist is
 * mirrored, as each lens draws its own dashboard from its own copy of the tasks.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "main.h"
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_lists.h"
#include "drivers/mic/dmic.h"
#include "ui/display_thread.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"
#include "ui/screens/dashboard.h"

/* ---- commands and values (the app's names) ---- */

enum menu_cmd {
	MENU_SEND = 0,     /* APP_SEND_MENU_INFO */
	MENU_RESPONSE = 1, /* OS_RESPONSE_MENU_INFO */
};


enum quicklist_cmd {
	QL_ITEM = 1,
	QL_MULT_ITEMS = 2,
	QL_EVENT = 3,
};

enum quicklist_data_type {
	QL_FULL_UPDATE = 1,
	QL_MODIFY = 3,
	QL_DELETE = 4,
};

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
#define QL_MAX        20  /* the app sends at most 20 tasks a message (g2-python quicklist.py) */
#define NOTE_MAX      8
#define PANE_LINES    4   /* lines of the dashboard pane under its title line */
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

static struct item quicklist_items[QL_MAX];
static struct item note_items[NOTE_MAX];
static struct store quicklist = {quicklist_items, 0, QL_MAX};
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

static void store_del(struct store *s, uint32_t key)
{
	struct item *it = store_find(s, key);

	if (it != NULL) {
		s->n--;
		memmove(it, it + 1, (s->it + s->n - it) * sizeof(*it));
	}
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

/* the text of bytes field `num` (up to a NUL: the quicklist writes one); NULL, 0 without */
static const char *get_text(const uint8_t *m, uint32_t len, uint32_t num, uint32_t *out_len)
{
	const uint8_t *s = pb_get_bytes(m, len, num, out_len);
	const uint8_t *nul = s != NULL ? memchr(s, 0, *out_len) : NULL;

	if (nul != NULL) {
		*out_len = nul - s;
	}
	return (const char *)s;
}

/* the same into an item's title */
static void get_title(const uint8_t *m, uint32_t len, uint32_t num, struct item *it)
{
	uint32_t n;
	const char *s = get_text(m, len, num, &n);

	n = utf8_fit((const uint8_t *)s, n, sizeof(it->text) - 1);
	memcpy(it->text, s, n);
	it->text[n] = '\0';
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
K_MSGQ_DEFINE(lists_evq, sizeof(struct hub_event), 8, 2);

static atomic_t draft_key; /* KEY_DOWN / KEY_UP from the touch thread */

static bool note_batches; /* a full note list continues in the next batch */

static struct {
	bool open;  /* CREATE sent, SAVE or DISCARD not yet */
	bool voice; /* START sent, STOP not yet */
	bool heard; /* a result replaced the "release" notice */
	uint16_t dropped; /* characters of the text the full page no longer holds */
} draft;

/* hub events (system work queue) -> lists_tick() */
static void on_event(const struct hub_event *e)
{
	k_msgq_put(&lists_evq, e, K_NO_WAIT);
	link_kick();
}

/* ---- menu (0x03) ---- */

/* MenuInfoSend.item {1 type, 2 icon, 3 name, 4 appId}: a built-in item (type 0) counts when
 * its app is one the menu has (the G2's table 0x6cbb64: notifications 4, conversate 11,
 * teleprompt 6, translate 5, navigate 8, Even AI 7, dashboard 1, silent mode 266, terminal
 * 48); an item of another type is the app's own */
/* the built-in items of the list being read, and of the list last taken (the glasses' menu,
 * ui/sys_pages.c) */
static uint16_t menu_new[MENU_ITEMS_MAX];
static uint16_t menu_apps[MENU_ITEMS_MAX];
static uint8_t menu_count;

static void menu_item(const uint8_t *m, uint32_t len, void *arg)
{
	static const uint16_t builtin[] = {4, 11, 6, 5, 8, 7, 1, 266, 48};
	uint16_t *n = arg; /* items, valid items, built-in items */
	uint32_t app = pb_get_varint(m, len, 4, 0);
	bool valid = pb_get_varint(m, len, 1, 0) != 0;

	for (size_t i = 0; i < ARRAY_SIZE(builtin); i++) {
		if (builtin[i] == app && !valid) {
			valid = true;
			if (n[2] < MENU_ITEMS_MAX) {
				menu_new[n[2]++] = (uint16_t)app;
			}
		}
	}
	n[0]++;
	n[1] += valid;
}

uint8_t menu_app_list(const uint16_t **apps)
{
	*apps = menu_apps;
	return menu_count;
}

/*
 * meun_main_msg_ctx {1 Cmd, 2 MagicRandom, 3 MenuInfoSend {1 count, 2 items}}: the app list
 * (command 0) is answered with OS_RESPONSE_MENU_INFO {4 {1 respValue}}, 0 (left out) for a
 * list taken and 1 for one refused: without the list, with a count that is not the number of
 * items, with no item or with none that counts (the G2's menu data handler 0x45f9f4). More
 * than its 20 items fail the G2's decode, and so does a magic over 8 bits: no answer, as to
 * any other command.
 */
static void handle_menu(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	uint16_t n[3] = {0, 0, 0};
	uint32_t len;
	const uint8_t *m = pb_get_bytes(msg->payload, msg->len, 3, &len);
	bool refused;

	if (cmd != MENU_SEND || !g2_header_fits(cmd, magic)) {
		return;
	}
	if (m != NULL) {
		each(m, len, 2, menu_item, n);
	}
	if (n[0] > MENU_ITEMS_MAX) {
		return;
	}
	refused = m == NULL || n[1] == 0 || pb_get_varint(m, len, 1, 0) != n[0];
	if (!refused) {
		/* the menu shows the list's built-in apps, in the app's order */
		memcpy(menu_apps, menu_new, sizeof(menu_apps));
		menu_count = (uint8_t)n[2];
	}
	respond(msg, MENU_RESPONSE, magic, 4, refused, 0);
}

/* ---- quicklist (0x0C) ---- */

/* QuicklistItem {1 uid, 2 index, 3 isCompleted, 5 title}: added or changed, or deleted */
static void quicklist_item(const uint8_t *m, uint32_t len, void *arg)
{
	uint32_t uid = pb_get_varint(m, len, 1, 0);
	struct item *it;

	if (arg != NULL && *(uint32_t *)arg == QL_DELETE) {
		store_del(&quicklist, uid);
		return;
	}
	it = store_put(&quicklist, uid);
	if (it != NULL) {
		it->order = pb_get_varint(m, len, 2, 0);
		it->flag = pb_get_varint(m, len, 3, 0) != 0;
		get_title(m, len, 5, it);
	}
}

/* the tasks in the app's order, shown from the first one */
static void quicklist_changed(void)
{
	for (int i = 1; i < quicklist.n; i++) {
		struct item t = quicklist.it[i];
		int k = i;

		for (; k > 0 && quicklist.it[k - 1].order > t.order; k--) {
			quicklist.it[k] = quicklist.it[k - 1];
		}
		quicklist.it[k] = t;
	}
	cleanNotesIndex();
	if (get_dashboard_state()->dashboard_mode == SCREEN_DASHBOARD) {
		display_reflash_screen(SCREEN_DASHBOARD);
	}
}

/*
 * QuicklistDataPackage: ITEM (field 3, one task) is answered with the command and the magic;
 * MULT_ITEMS (field 4 QuicklistMultItems {1 dataType, 2 totalCount, 3 tasks}) with field 4
 * {1 dataType, 2 totalCount} as captured. FULL_UPDATE replaces the list, ADD and MODIFY add
 * or change the tasks of their uid, DELETE removes them.
 */
static void handle_quicklist(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	static const uint8_t fields[] = {0, 3, 4};
	static const struct pb_limit limits[] = {{{4, 3}, PB_LIM_COUNT, QL_MAX}};
	uint32_t type = 0, total = 0, field = 0;
	uint32_t len;
	const uint8_t *m = cmd_msg(msg, fields, sizeof(fields), cmd, &len);

	/* a command other than ITEM, MULT_ITEMS and EVENT, or a message that does not decode
	 * (more than 20 tasks): no answer (APP_PbRxQuicklistFrameDataProcess 0x577374) */
	if (cmd < QL_ITEM || cmd > QL_EVENT ||
	    !pb_limits_ok(msg->payload, msg->len, limits, ARRAY_SIZE(limits))) {
		return;
	}
	if (cmd == QL_ITEM) {
		struct pb_writer w;
		size_t mark;

		/* the answer first, {3 {1 uid, 2 index, 3 isCompleted}} (0x5777c6), then the
		 * task */
		reply_begin(&w, cmd, magic);
		mark = pb_sub_begin(&w, 3);
		for (uint32_t f = 1; f <= 3; f++) {
			put_nonzero(&w, f, (uint32_t)pb_get_varint(m, len, f, 0));
		}
		pb_sub_end(&w, mark);
		reply_send(msg, &w);
		if (m != NULL) {
			quicklist_item(m, len, NULL);
		}
		quicklist_changed();
		return;
	} else if (cmd == QL_MULT_ITEMS) {
		type = pb_get_varint(m, len, 1, 0);
		total = pb_get_varint(m, len, 2, 0);
		if (type == QL_FULL_UPDATE) {
			quicklist.n = 0;
		}
		each(m, len, 3, quicklist_item, &type);
		quicklist_changed();
		field = 4;
	}
	respond(msg, cmd, magic, field, type, total);
}

#define MARK_OPEN "\xe2\x98\x90 " /* U+2610 ballot box */
#define MARK_DONE "\xe2\x9c\x93 " /* U+2713 check mark */
#define MARK_LEN  (sizeof(MARK_OPEN) - 1)

static char pane_line[MARK_LEN + ITEM_TEXT];
static char pane_after[PANE_LINES * (MARK_LEN + ITEM_TEXT)];

static size_t put_task(char *out, uint8_t i)
{
	const struct item *it = &quicklist.it[i];
	size_t n = strlen(it->text);

	memcpy(out, it->flag ? MARK_DONE : MARK_OPEN, MARK_LEN);
	memcpy(out + MARK_LEN, it->text, n);
	return MARK_LEN + n;
}

uint8_t quicklist_count(void)
{
	return quicklist.n;
}

uint32_t quicklist_uid(uint8_t i)
{
	return i < quicklist.n ? quicklist.it[i].key : 0;
}

bool quicklist_done(uint8_t i)
{
	return i < quicklist.n && quicklist.it[i].flag != 0;
}

void quicklist_set_done(uint8_t i, bool done)
{
	if (i < quicklist.n) {
		quicklist.it[i].flag = done;
	}
}

/* QuicklistDataPackage {1 MULT_ITEMS, 2 magic, 4 {1 MODIFY, 2 totalCount, 3 items [{1 uid,
 * 3 isCompleted}]}}: the tasks the user ticked on the glasses (the quicklist page's exit,
 * 0x5130a0) */
void quicklist_push_changes(const uint8_t *idx, uint8_t n)
{
	uint8_t buf[16 + QL_MAX * 12];
	struct pb_writer w;
	size_t m4, mi;

	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, QL_MULT_ITEMS);
	pb_put_varint(&w, 2, link_next_seq());
	m4 = pb_sub_begin(&w, 4);
	pb_put_varint(&w, 1, QL_MODIFY);
	pb_put_varint(&w, 2, n);
	for (uint8_t k = 0; k < n; k++) {
		mi = pb_sub_begin(&w, 3);
		pb_put_varint(&w, 1, quicklist_uid(idx[k]));
		put_nonzero(&w, 3, quicklist_done(idx[k]));
		pb_sub_end(&w, mi);
	}
	pb_sub_end(&w, m4);
	if (!w.err) {
		link_notify(SID_QUICKLIST, w.buf, w.len);
	}
}

const char *quicklist_text(uint8_t i)
{
	return i < quicklist.n ? quicklist.it[i].text : "";
}

const char *quicklist_line(uint8_t i)
{
	pane_line[i < quicklist.n ? put_task(pane_line, i) : 0] = '\0';
	return pane_line;
}

const char *quicklist_after(uint8_t i)
{
	size_t n = 0;

	for (int k = i + 1; k < quicklist.n && k <= i + PANE_LINES; k++) {
		if (n != 0) {
			pane_after[n++] = '\n';
		}
		n += put_task(&pane_after[n], k);
	}
	pane_after[n] = '\0';
	return pane_after;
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
		get_title(m, len, 4, it);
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
 * NoteDataPackage: each command of the app (list 3, detail meta 4 and page 5, control 6,
 * draft ASR result 13, network status 16) is acknowledged with NOTE_COMM_RESP, field 12
 * NoteCommResp {1 ackedCommand, 2 errorCode}. A note's detail is taken and not shown: the
 * glasses ask for one from their note pages, which this hardware has no way to.
 */
static void handle_note(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd, uint32_t magic)
{
	static const uint8_t fields[] = {0, 3, 4, 5, 6, 13, 16};
	uint32_t err = 0;
	uint32_t len;
	const uint8_t *m = cmd_msg(msg, fields, sizeof(fields), cmd, &len);

	switch (cmd) {
	case NOTE_LIST_ITEM:
		note_list(m, len);
		break;
	case NOTE_CONTROL:
		if (pb_get_varint(m, len, 1, 0) == NOTE_CTRL_CLEAR_ALL) {
			notes.n = 0;
		}
		break;
	case NOTE_DRAFT_ASR_RESULT:
		if (draft.open) {
			draft_text(m, len);
		} else {
			err = RESULT_FAIL;
		}
		break;
	case NOTE_DETAIL_META:
	case NOTE_DETAIL_PAGE:
	case NOTE_NETWORK_STATUS:
		break;
	default:
		err = RESULT_NOT_SUPPORT;
		break;
	}
	respond(msg, NOTE_COMM_RESP, magic, 12, cmd, err);
}

/* ---- BLE work thread ---- */

static void lists_tick(struct ble_context *ctx)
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
	while (k_msgq_get(&lists_evq, &e, K_NO_WAIT) == 0) {
		if (e.owner == SID_NOTE) {
			draft_event(&e);
		}
	}
	/* without the phone the pages have nothing to show */
	if (!link_authenticated()) {
		draft_end(NOTE_VOICE_STOP_MANUAL, NOTE_DRAFT_DISCARD);
	}
}

G2_SERVICE_DEFINE(menu_service, .sid = SID_MENU, .handle = handle_menu);
G2_SERVICE_DEFINE(quicklist_service, .sid = SID_QUICKLIST, .handle = handle_quicklist);
G2_SERVICE_DEFINE(note_service, .sid = SID_NOTE, .handle = handle_note, .tick = lists_tick);
