/*
 * Phone protocol: the list-style apps.
 *
 *   0x03 menu       the apps the glasses offer: accepted (the G1 has no app menu)
 *   0x0C quicklist  the task list, kept here and drawn by the dashboard's quicklist widget
 *
 * Every message is {1 commandId, 2 magicRandom, <field>: the command's message}. What the
 * services share: the answer {1 cmd, 2 magic, field: {1 a, 2 b}} (respond()) and the pushes
 * of the same shape (push()). Field numbers and values: the G2 app 2.4.0 definitions
 * (tests/reg/ref_g2/menu_set.ref, quicklist_*.ref). Terminal (0x30) is svc_terminal.c, the
 * notes (0x12) svc_note.c.
 *
 * The quicklist is mirrored, as each lens draws its own dashboard from its own copy of the
 * tasks.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "main.h"
#include "comm/g2/pb_limit.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_lists.h"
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

/* ---- sizes ---- */

#define QL_MSG_MAX    20  /* the app sends at most 20 tasks a message (g2-python quicklist.py) */
#define QL_MAX        40  /* tasks the glasses keep (0x50d69a) */
/* bytes of a task's title with its NUL (a G2 keeps 200: the RAM is spared here) */
#define QL_TEXT       128
#define QL_REQUEST_MS 500 /* between two requests for more tasks (0x50e2f8) */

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

/* ---- menu (0x03) ---- */

/* MenuInfoSend.item {1 type, 2 icon, 3 name, 4 appId}: a built-in item (type 0) counts when
 * its app is one the menu has (the G2's table 0x6cbb64, in firmware 2.3.2.14 0x6ddbc0 with
 * its tenth row: notifications 4, conversate 11, teleprompt 6, translate 5, navigate 8,
 * Even AI 7, dashboard 1, silent mode 266, terminal 48, QuickNote 275); an item of another
 * type is the app's own */
/* the built-in items of the list being read, and of the list last taken (the glasses' menu,
 * ui/sys_pages.c) */
static uint16_t menu_new[MENU_ITEMS_MAX];
static uint16_t menu_apps[MENU_ITEMS_MAX];
static uint8_t menu_count;

static void menu_item(const uint8_t *m, uint32_t len, void *arg)
{
	static const uint16_t builtin[] = {4, 11, 6, 5, 8, 7, 1, 266, 48, 275};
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

/* a task: QuicklistItem {1 uid, 2 index, 3 isCompleted, 4 timestamp, 5 title, 7 tsType} */
struct ql_item {
	uint32_t uid;
	int64_t ts;      /* its due time (UTC s); 0: none */
	uint16_t order;  /* the app's index */
	uint8_t done;
	uint8_t app_done; /* ... as the app sent it: a tick of the glasses makes them differ */
	uint8_t ts_type; /* eQuicklistTsType: 0 date and time, 1 date, 2 time */
	char text[QL_TEXT];
};

static struct ql_item ql[QL_MAX];
static uint8_t ql_n;
/* what the BLE work thread owes the app: the ticks of the page that closed, a request */
static struct {
	uint32_t uid[QL_MAX];
	uint8_t done[QL_MAX];
	uint8_t n;
	atomic_t ready;   /* the ticks are complete */
	atomic_t request; /* eQuicklistEvent to send, 0 none */
	int64_t request_ms;
} ql_out;

static struct ql_item *ql_find(uint32_t uid)
{
	for (int i = 0; i < ql_n; i++) {
		if (ql[i].uid == uid) {
			return &ql[i];
		}
	}
	return NULL;
}

static void ql_del(struct ql_item *it)
{
	ql_n--;
	memmove(it, it + 1, (ql + ql_n - it) * sizeof(*it));
}

/* a task added or changed, or deleted */
static void quicklist_item(const uint8_t *m, uint32_t len, void *arg)
{
	uint32_t uid = pb_get_varint(m, len, 1, 0);
	struct ql_item *it = ql_find(uid);

	if (arg != NULL && *(uint32_t *)arg == QL_DELETE) {
		if (it != NULL) {
			ql_del(it);
		}
		return;
	}
	if (it == NULL && ql_n < QL_MAX) {
		it = &ql[ql_n++];
		it->uid = uid;
	}
	if (it != NULL) {
		it->order = pb_get_varint(m, len, 2, 0);
		it->done = pb_get_varint(m, len, 3, 0) != 0;
		it->app_done = it->done;
		it->ts = (int64_t)pb_get_varint(m, len, 4, 0);
		it->ts_type = (uint8_t)pb_get_varint(m, len, 7, 0);
		get_title(m, len, 5, it->text, sizeof(it->text));
	}
}

/* the tasks in the app's order */
static void quicklist_changed(void)
{
	for (int i = 1; i < ql_n; i++) {
		struct ql_item t = ql[i];
		int k = i;

		for (; k > 0 && ql[k - 1].order > t.order; k--) {
			ql[k] = ql[k - 1];
		}
		ql[k] = t;
	}
	dashboard_data_changed();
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
	static const struct pb_limit limits[] = {{{4, 3}, PB_LIM_COUNT, QL_MSG_MAX}};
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
			ql_n = 0;
		}
		each(m, len, 3, quicklist_item, &type);
		quicklist_changed();
		field = 4;
	}
	respond(msg, cmd, magic, field, type, total);
}

uint8_t quicklist_count(void)
{
	return ql_n;
}

uint32_t quicklist_uid(uint8_t i)
{
	return i < ql_n ? ql[i].uid : 0;
}

bool quicklist_done(uint8_t i)
{
	return i < ql_n && ql[i].done != 0;
}

void quicklist_set_done(uint8_t i, bool done)
{
	if (i < ql_n) {
		ql[i].done = done;
	}
}

const char *quicklist_text(uint8_t i)
{
	return i < ql_n ? ql[i].text : "";
}

int64_t quicklist_time(uint8_t i, uint8_t *type)
{
	*type = i < ql_n ? ql[i].ts_type : 0;
	return i < ql_n ? ql[i].ts : 0;
}

void quicklist_report(uint8_t *mask)
{
	if (atomic_get(&ql_out.ready)) {
		/* the last report has not gone yet */
		return;
	}
	for (int i = 0; i < ql_n; i++) {
		if (ql[i].done == ql[i].app_done) {
			continue;
		}
		ql_out.uid[ql_out.n] = ql[i].uid;
		ql_out.done[ql_out.n++] = ql[i].done;
		if (ql[i].done) {
			mask[i / 8] |= BIT(i % 8);
		} else {
			ql[i].app_done = 0;
		}
	}
	if (ql_out.n > 0) {
		atomic_set(&ql_out.ready, 1);
		link_kick();
	}
}

void quicklist_remove(const uint8_t *mask)
{
	for (int i = ql_n - 1; i >= 0; i--) {
		if (mask[i / 8] & BIT(i % 8)) {
			ql_del(&ql[i]);
		}
	}
	dashboard_data_changed();
}

void quicklist_request(uint8_t event)
{
	int64_t now = k_uptime_get();

	/* "Request too frequent" (quicklist_can_send_data_request 0x50e2f8) */
	if (ql_n == 0 || now - ql_out.request_ms < QL_REQUEST_MS) {
		return;
	}
	ql_out.request_ms = now;
	atomic_set(&ql_out.request, event);
	link_kick();
}

/*
 * What the quicklist page left for the app (the BLE work thread):
 * - the tasks ticked on the glasses when the page closed (quicklist_send_completed_uids
 *   0x50e42c): {1 MULT_ITEMS, 2 magic, 4 {1 MODIFY, 2 totalCount, 3 items [{1 uid,
 *   3 isCompleted}]}}, at most ten tasks a message;
 * - the request for the tasks before the first or after the last one
 *   (quicklist_send_data_request_event 0x50e0d4): {1 EVENT, 2 magic, 5 {1 event
 *   1 UPDATE_DATA_UP / 2 UPDATE_DATA_DOWN, 2 the uid of the top / bottom task}}.
 */
void quicklist_push_pending(void)
{
	uint8_t event = (uint8_t)atomic_clear(&ql_out.request);
	uint8_t buf[16 + 10 * 12];
	struct pb_writer w;
	size_t m4, mi;

	if (event != 0 && ql_n > 0) {
		push(SID_QUICKLIST, QL_EVENT, 5, event, ql[event == 1 ? 0 : ql_n - 1].uid);
	}
	if (!atomic_get(&ql_out.ready)) {
		return;
	}
	for (uint8_t at = 0; at < ql_out.n; at += 10) {
		uint8_t n = MIN(ql_out.n - at, 10);

		pb_writer_init(&w, buf, sizeof(buf));
		pb_put_varint(&w, 1, QL_MULT_ITEMS);
		pb_put_varint(&w, 2, link_next_seq());
		m4 = pb_sub_begin(&w, 4);
		pb_put_varint(&w, 1, QL_MODIFY);
		pb_put_varint(&w, 2, n);
		for (uint8_t k = at; k < at + n; k++) {
			mi = pb_sub_begin(&w, 3);
			pb_put_varint(&w, 1, ql_out.uid[k]);
			put_nonzero(&w, 3, ql_out.done[k]);
			pb_sub_end(&w, mi);
		}
		pb_sub_end(&w, m4);
		if (!w.err) {
			link_notify(SID_QUICKLIST, w.buf, w.len);
		}
	}
	ql_out.n = 0;
	atomic_clear(&ql_out.ready);
}

G2_SERVICE_DEFINE(menu_service, .sid = SID_MENU, .handle = handle_menu);
G2_SERVICE_DEFINE(quicklist_service, .sid = SID_QUICKLIST, .handle = handle_quicklist);
