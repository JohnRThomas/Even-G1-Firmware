/*
 * Hub: the page model's operations and their replication to the slave lens.
 *
 * Every change of a page is an operation (struct hub_op_hdr plus a data part). The master
 * applies it to its own page with hub_apply() and sends it, with a sequence number, through
 * the transport set by hub_sync_set_tx(); the slave applies what it receives with the same
 * hub_apply(). OPEN and CLOSE define the whole page and are taken whatever came before; the
 * other operations only right after the previous one (sequence number + 1). A gap, a failed
 * operation or a beacon that does not match (the master sends one every second while a page
 * is open, with its owner and next sequence number) makes the slave ask for a resync; so does
 * one that holds a page and has heard nothing for three seconds. The master answers with a
 * snapshot: OPEN (or CLOSE) and the content of every container. A message the master cannot
 * queue makes it send a snapshot at the next tick instead of further operations.
 *
 * Image data is not sent fragment by fragment: the master stores it locally and sends the
 * whole image with hub_image_end() (IMG_DATA chunks, then IMG_END).
 *
 * CONFIG_HUB_SYNC_SELFTEST: every operation the master sends (or would send) also feeds a
 * second page model through the slave's receive path, which is compared with the master's
 * after each operation, logging "hub selftest:" lines; CONFIG_HUB_SYNC_SELFTEST_DROP loses
 * every n-th operation on the way to it to exercise the resync.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "main.h"
#include "ui/hub/hub_internal.h"

#define BEACON_MS  1000
#define SILENCE_MS 3000 /* slave with a page and no message: ask for the page */
#define ASK_MS     1000 /* between two resync requests */

/* receive side: the slave's page, or the self-test's copy */
struct hub_rx {
	struct hub_page *page;
	uint16_t expect; /* sequence number of the next operation */
	bool synced;
	int64_t last_ms; /* last message */
	int64_t ask_ms;  /* last resync request */
	void (*ask)(void);
};

static struct {
	hub_sync_tx_t tx;
	uint16_t seq;  /* master: the next operation's sequence number */
	bool resync;   /* master: send a snapshot at the next tick */
	bool in_snapshot;
} sync;

static void slave_ask(void);
static struct hub_rx slave_rx = {.page = &hub_page, .ask = slave_ask};

static void tick_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tick_work, tick_fn);

static bool on_master(void)
{
	return get_dashboard_state()->is_master != 2;
}

/* ---- the model ---- */

struct hub_cont *hub_find(struct hub_page *p, uint8_t id)
{
	for (int i = 0; i < p->n; i++) {
		if (p->c[i].id == id) {
			return &p->c[i];
		}
	}
	return NULL;
}

void hub_page_free(struct hub_page *p)
{
	for (int i = 0; i < p->n; i++) {
		k_free(p->c[i].img);
	}
	k_free(p->c);
	p->c = NULL;
	p->n = 0;
	p->owner = HUB_OWNER_NONE;
	p->img_bytes = 0;
}

static size_t img_size(uint16_t w, uint16_t h)
{
	return (size_t)((w + 1) / 2) * h;
}

/* between IMG_BEGIN and IMG_END */
static bool img_loading(const struct hub_cont *c)
{
	return c->img_state == HUB_IMG_LOADING || c->img_state == HUB_IMG_RELOADING;
}

static int apply_open(struct hub_page *p, const struct hub_op_hdr *h, const uint8_t *data,
		      size_t len)
{
	const struct hub_rec *r = (const struct hub_rec *)data;
	size_t n = len / sizeof(*r);
	size_t pool = 0;
	struct hub_cont *blk;
	char *buf;

	if (h->id == HUB_OWNER_NONE || n > HUB_MAX_CONTAINERS || n * sizeof(*r) != len) {
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i++) {
		pool += r[i].cap;
		/* what the renderer divides by and indexes with */
		if (r[i].font > HUB_FONT_FG29 || r[i].item_h == 0) {
			return -EINVAL;
		}
	}
	if (pool > HUB_TEXT_POOL_MAX) {
		return -E2BIG;
	}
	blk = k_malloc(n * sizeof(*blk) + pool + 1);
	if (blk == NULL) {
		return -ENOMEM;
	}
	memset(blk, 0, n * sizeof(*blk));
	buf = (char *)&blk[n];
	for (size_t i = 0; i < n; i++) {
		struct hub_cont *c = &blk[i];

		c->kind = r[i].kind;
		c->id = r[i].id;
		c->flags = r[i].flags;
		c->bw = r[i].bw;
		c->bc = r[i].bc;
		c->br = r[i].br;
		c->pad = r[i].pad;
		c->font = r[i].font;
		c->line_space = r[i].line_space;
		c->level = r[i].level;
		c->item_h = r[i].item_h;
		c->eye_dx = r[i].eye_dx;
		c->item_w = r[i].item_w;
		c->name_len = MIN(r[i].name_len, HUB_NAME_MAX);
		memcpy(c->name, r[i].name, c->name_len);
		c->x = r[i].x;
		c->y = r[i].y;
		c->w = r[i].w;
		c->h = r[i].h;
		c->cap = r[i].cap;
		c->buf = buf;
		buf += c->cap;
	}
	hub_page_free(p);
	p->c = blk;
	p->n = n;
	p->owner = h->id;
	p->flags = h->a | ((uint32_t)h->b << 16);
	p->dirty = HUB_DIRTY_ALL;
	p->changes++;
	return 0;
}

static int apply_img_begin(struct hub_page *p, struct hub_cont *c, uint16_t w, uint16_t h)
{
	size_t size = img_size(w, h);
	size_t old = c->img ? img_size(c->img_w, c->img_h) : 0;

	if (c->kind != HUB_KIND_IMAGE || w == 0 || h == 0 || w > HUB_IMAGE_MAX_W ||
	    h > HUB_IMAGE_MAX_H) {
		return -EINVAL;
	}
	if (c->img_state >= HUB_IMG_READY && w == c->img_w && h == c->img_h) {
		/* the image shown stays while the new one is written over it */
		c->img_state = HUB_IMG_RELOADING;
		return 0;
	}
	if (p->img_bytes - old + size > HUB_IMAGE_POOL_MAX) {
		return -E2BIG;
	}
	if (size != old) {
		uint8_t *img = k_malloc(size);

		if (img == NULL) {
			return -ENOMEM;
		}
		k_free(c->img);
		c->img = img;
		p->img_bytes = p->img_bytes - old + size;
	}
	memset(c->img, 0, size);
	c->img_w = w;
	c->img_h = h;
	c->img_state = HUB_IMG_LOADING;
	return 0;
}

uint16_t hub_chars(const char *s, size_t n)
{
	uint16_t chars = 0;

	while (n-- > 0) {
		chars += (s[n] & 0xc0) != 0x80;
	}
	return chars;
}

/*
 * Drops n bytes from the start of a text; the dimmed characters and the scroll position move
 * back with them (a line cut in two stays).
 */
static void drop_start(struct hub_cont *c, uint16_t n)
{
	int lines;

	if (n == 0) {
		return;
	}
	c->dim -= MIN(c->dim, hub_chars(c->buf, n));
	if (c->scroll > 0) {
		lines = hub_wrap(c, c->buf, n, hub_wrap_width(c), 0, NULL, 0) -
			(c->buf[n - 1] != '\n');
		c->scroll = MAX(c->scroll - lines * hub_pitch(c), 0);
	}
	c->len -= n;
	memmove(c->buf, c->buf + n, c->len);
}

/*
 * Moves a list's selection to item `to` in single steps, the window following as a G2's
 * (common_list_inject_event 0x4f40c8): with more items than rows, a step down from the second
 * row from the bottom, or up from the second row, moves the window by a row while it can,
 * and the content is then scrolled so that the selected item is on the third row (0x4f2c24).
 */
static void list_select(struct hub_cont *c, int to)
{
	int rows = MAX((c->h - 2 * c->pad) / c->item_h, 1);
	int spare = c->item_count - rows;

	while (c->selected != to) {
		int pos = c->selected - c->list_top;
		int dir = c->selected < to ? 1 : -1;

		c->selected += dir;
		if (spare > 0 && (dir > 0 ? pos == rows - 2 && c->list_top < spare
					  : pos == 1 && c->list_top > 0)) {
			c->list_top += dir;
			c->scroll = MAX((c->selected - 2) * c->item_h, 0);
		}
	}
}

int hub_apply(struct hub_page *p, const struct hub_op_hdr *h, const uint8_t *data, size_t len)
{
	struct hub_cont *c;
	int err = 0;

	if (h->op == HUB_OP_OPEN) {
		return apply_open(p, h, data, len);
	}
	if (h->op == HUB_OP_CLOSE) {
		hub_page_free(p);
		p->dirty = HUB_DIRTY_ALL;
		p->changes++;
		return 0;
	}
	c = hub_find(p, h->id);
	if (c == NULL) {
		return -ENOENT;
	}
	switch (h->op) {
	case HUB_OP_TEXT_SET:
	case HUB_OP_TEXT_APPEND:
		if (c->kind != HUB_KIND_TEXT) {
			return -EINVAL;
		}
		if (h->op == HUB_OP_TEXT_SET) {
			c->len = 0;
			c->dim = 0;
			c->scroll = 0;
		} else {
			c->len -= MIN(h->b, c->len);
			drop_start(c, MIN(h->a, c->len));
		}
		len = MIN(len, (size_t)(c->cap - c->len));
		memcpy(c->buf + c->len, data, len);
		c->len += len;
		break;
	case HUB_OP_DIM:
	case HUB_OP_LEVEL:
		if (c->kind != HUB_KIND_TEXT) {
			return -EINVAL;
		}
		if (h->op == HUB_OP_DIM) {
			c->dim = h->a;
		} else {
			c->level = MIN(h->a, 15);
		}
		break;
	case HUB_OP_SCROLL:
		if (c->kind == HUB_KIND_TEXT) {
			c->scroll = (int32_t)(h->a | (uint32_t)h->b << 16);
		} else if (c->kind == HUB_KIND_LIST && h->b <= c->item_count) {
			c->scroll = h->a;
			c->list_top = h->b;
		} else {
			return -EINVAL;
		}
		break;
	case HUB_OP_LIST:
		if (c->kind != HUB_KIND_LIST || h->a > HUB_LIST_MAX_ITEMS || len > c->cap) {
			return -EINVAL;
		}
		memmove(c->buf, data, len);
		c->len = len;
		c->item_count = h->a;
		c->selected = 0;
		c->list_top = 0;
		c->scroll = 0;
		list_select(c, h->b < h->a ? h->b : 0);
		break;
	case HUB_OP_SELECT:
		if (c->kind != HUB_KIND_LIST || h->a >= c->item_count) {
			return -EINVAL;
		}
		list_select(c, h->a);
		break;
	case HUB_OP_IMG_BEGIN:
		err = apply_img_begin(p, c, h->a, h->b);
		if (c->img_state == HUB_IMG_RELOADING) {
			return err; /* nothing changes on the panel */
		}
		break;
	case HUB_OP_IMG_DATA:
		if (!img_loading(c) || h->a + len > img_size(c->img_w, c->img_h)) {
			return -EINVAL;
		}
		memmove(c->img + h->a, data, len);
		return 0; /* nothing to show before IMG_END */
	case HUB_OP_IMG_END:
		if (!img_loading(c)) {
			return -EINVAL;
		}
		c->img_state = HUB_IMG_READY;
		break;
	default:
		return -EINVAL;
	}
	if (err == 0) {
		p->dirty |= BIT(c - p->c);
		p->changes++;
	}
	return err;
}

/* ---- master: sending ---- */

#ifdef CONFIG_HUB_SYNC_SELFTEST
static int selftest_tx(const void *hdr, size_t hdr_len, const void *data, size_t len);
static void selftest_compare(const char *when, bool report);
static uint32_t st_resyncs;
#endif

/* Sends an operation with the next sequence number (sequenced ones) without applying it. */
static int send_op(struct hub_op_hdr *h, const void *data, size_t len)
{
	int err;

	if (h->op < HUB_OP_BEACON) {
		h->seq = sync.seq++;
	}
#ifdef CONFIG_HUB_SYNC_SELFTEST
	/* the second model hears every operation, besides the slave */
	selftest_tx(h, sizeof(*h), data, len);
#endif
	if (sync.tx == NULL || (sync.resync && !sync.in_snapshot)) {
		return 0;
	}
	err = sync.tx(h, sizeof(*h), data, len);
	if (err != 0) {
		G1_LOG_WRN("hub sync: op %d not sent (%d)\n", h->op, err);
		sync.resync = true;
		hub_sync_kick();
	}
	return err;
}

int hub_emit(struct hub_op_hdr *h, const void *data, size_t len)
{
	int err = hub_apply(&hub_page, h, data, len);

	if (err == 0) {
		send_op(h, data, len);
	}
	return err;
}

/* h's text in chunks of at most HUB_OP_DATA_MAX, the further ones plain APPENDs; `apply` on
 * the master's page */
static int text_ops(struct hub_op_hdr *h, const char *text, size_t len, bool apply)
{
	int err;

	do {
		size_t n = MIN(len, HUB_OP_DATA_MAX);

		err = apply ? hub_emit(h, text, n) : send_op(h, text, n);
		if (err) {
			return err;
		}
		text += n;
		len -= n;
		*h = (struct hub_op_hdr){.op = HUB_OP_TEXT_APPEND, .id = h->id};
	} while (len > 0);
	return 0;
}

int hub_emit_text(struct hub_op_hdr *h, const char *text, size_t len)
{
	return text_ops(h, text, len, true);
}

static int image_ops(const struct hub_cont *c)
{
	size_t size = img_size(c->img_w, c->img_h);
	struct hub_op_hdr h = {.op = HUB_OP_IMG_DATA, .id = c->id};
	int err = 0;

	for (size_t off = 0; off < size && err == 0; off += HUB_OP_DATA_MAX) {
		h.a = off;
		err = send_op(&h, c->img + off, MIN(size - off, HUB_OP_DATA_MAX));
	}
	return err;
}

void hub_sync_send_image(const struct hub_cont *c)
{
	image_ops(c);
}

static void rec_of(const struct hub_cont *c, struct hub_rec *r)
{
	*r = (struct hub_rec){
		.kind = c->kind,
		.id = c->id,
		.flags = c->flags,
		.bw = c->bw,
		.bc = c->bc,
		.br = c->br,
		.pad = c->pad,
		.font = c->font,
		.line_space = c->line_space,
		.level = c->level,
		.item_h = c->item_h,
		.eye_dx = c->eye_dx,
		.name_len = c->name_len,
		.item_w = c->item_w,
		.x = c->x,
		.y = c->y,
		.w = c->w,
		.h = c->h,
		.cap = c->cap,
	};
	memcpy(r->name, c->name, c->name_len);
}

/* the whole page, as operations, for a slave that lost track (hub_lock held) */
static void send_snapshot(void)
{
	struct hub_rec recs[HUB_MAX_CONTAINERS];
	struct hub_op_hdr h = {.op = HUB_OP_CLOSE};
	int err;

	sync.resync = false;
	sync.in_snapshot = true;
	if (hub_page.owner == HUB_OWNER_NONE) {
		err = send_op(&h, NULL, 0);
		goto out;
	}
	for (int i = 0; i < hub_page.n; i++) {
		rec_of(&hub_page.c[i], &recs[i]);
	}
	h = (struct hub_op_hdr){.op = HUB_OP_OPEN,
				.id = hub_page.owner,
				.a = hub_page.flags & 0xffff,
				.b = hub_page.flags >> 16};
	err = send_op(&h, recs, hub_page.n * sizeof(recs[0]));
	for (int i = 0; i < hub_page.n && err == 0; i++) {
		const struct hub_cont *c = &hub_page.c[i];

		h = (struct hub_op_hdr){.id = c->id};
		switch (c->kind) {
		case HUB_KIND_TEXT:
			if (c->len) {
				h.op = HUB_OP_TEXT_SET;
				err = text_ops(&h, c->buf, c->len, false);
			}
			if (err == 0 && c->dim) {
				h.op = HUB_OP_DIM;
				h.a = c->dim;
				err = send_op(&h, NULL, 0);
			}
			if (err == 0 && c->scroll) {
				h.op = HUB_OP_SCROLL;
				h.a = (uint32_t)c->scroll & 0xffff;
				h.b = (uint32_t)c->scroll >> 16;
				err = send_op(&h, NULL, 0);
			}
			break;
		case HUB_KIND_LIST:
			h.op = HUB_OP_LIST;
			h.a = c->item_count;
			h.b = c->selected;
			err = send_op(&h, c->buf, c->len);
			/* the window as the steps so far have left it */
			if (err == 0) {
				h.op = HUB_OP_SCROLL;
				h.a = c->scroll;
				h.b = c->list_top;
				err = send_op(&h, NULL, 0);
			}
			break;
		default:
			if (c->img_state == HUB_IMG_NONE) {
				break;
			}
			h.op = HUB_OP_IMG_BEGIN;
			h.a = c->img_w;
			h.b = c->img_h;
			err = send_op(&h, NULL, 0);
			/* a loading image gets its data with its IMG_END; one loading over a shown
			 * image is shown as it is and begun again */
			if (err == 0 && c->img_state >= HUB_IMG_READY) {
				err = image_ops(c);
				h.op = HUB_OP_IMG_END;
				if (err == 0) {
					err = send_op(&h, NULL, 0);
				}
				h.op = HUB_OP_IMG_BEGIN;
				if (err == 0 && c->img_state == HUB_IMG_RELOADING) {
					err = send_op(&h, NULL, 0);
				}
			}
			break;
		}
	}
out:
	sync.in_snapshot = false;
	if (err) {
		sync.resync = true;
	}
#ifdef CONFIG_HUB_SYNC_SELFTEST
	st_resyncs++;
	selftest_compare("snapshot", true);
#endif
}

/* ---- slave: receiving ---- */

/* loses the sequence and asks for the page, at most once every ASK_MS */
static void ask(struct hub_rx *st)
{
	int64_t t = k_uptime_get();

	st->synced = false;
	if (t - st->ask_ms >= ASK_MS) {
		st->ask_ms = t;
		st->ask();
	}
}

static void rx_apply(struct hub_rx *st, const uint8_t *data, size_t len)
{
	struct hub_op_hdr h;

	if (len < sizeof(h)) {
		return;
	}
	memcpy(&h, data, sizeof(h));
	data += sizeof(h);
	len -= sizeof(h);
	st->last_ms = k_uptime_get();
	switch (h.op) {
	case HUB_OP_BEACON:
		if (!st->synced || h.seq != st->expect || h.id != st->page->owner) {
			ask(st);
		}
		return;
	case HUB_OP_OPEN:
	case HUB_OP_CLOSE:
		if (hub_apply(st->page, &h, data, len) == 0) {
			st->synced = true;
			st->expect = h.seq + 1;
		} else {
			ask(st);
		}
		return;
	default:
		if (!st->synced || h.seq != st->expect) {
			ask(st);
			return;
		}
		st->expect++;
		if (hub_apply(st->page, &h, data, len) != 0) {
			ask(st);
		}
		return;
	}
}

static void slave_ask(void)
{
	struct hub_op_hdr h = {.op = HUB_OP_RESYNC};

	if (sync.tx != NULL) {
		sync.tx(&h, sizeof(h), NULL, 0);
	}
}

/* a slave asked for the page */
static void master_resync(void)
{
	sync.resync = true;
	k_work_reschedule(&tick_work, K_NO_WAIT);
}

void hub_sync_rx(const uint8_t *data, size_t len)
{
	if (len < sizeof(struct hub_op_hdr)) {
		return;
	}
	k_mutex_lock(&hub_lock, K_FOREVER);
	if (on_master()) {
		if (data[0] == HUB_OP_RESYNC) {
			master_resync();
		}
	} else {
		rx_apply(&slave_rx, data, len);
		hub_sync_kick();
	}
	k_mutex_unlock(&hub_lock);
}

void hub_sync_set_tx(hub_sync_tx_t tx)
{
	k_mutex_lock(&hub_lock, K_FOREVER);
	sync.tx = tx;
	sync.resync = tx != NULL && on_master();
	k_mutex_unlock(&hub_lock);
	hub_sync_kick();
}

/* ---- once a second: beacon / snapshot, time-out (master); silence check (slave) ---- */

void hub_sync_kick(void)
{
	k_work_schedule(&tick_work, K_MSEC(BEACON_MS));
}

static void tick_fn(struct k_work *work)
{
	bool again;

	k_mutex_lock(&hub_lock, K_FOREVER);
	if (on_master()) {
		hub_check_timeout();
		if (sync.resync) {
			send_snapshot();
		} else if (hub_page.owner != HUB_OWNER_NONE) {
			struct hub_op_hdr h = {.op = HUB_OP_BEACON, .id = hub_page.owner};

			h.seq = sync.seq;
			send_op(&h, NULL, 0);
		}
		again = hub_page.owner != HUB_OWNER_NONE || sync.resync;
	} else {
		again = sync.tx != NULL && (hub_page.owner != HUB_OWNER_NONE || !slave_rx.synced);
		if (again && (!slave_rx.synced || k_uptime_get() - slave_rx.last_ms > SILENCE_MS)) {
			ask(&slave_rx);
		}
	}
	k_mutex_unlock(&hub_lock);
	if (again) {
		k_work_reschedule(&tick_work, K_MSEC(BEACON_MS));
	}
}

/* ---- self-test ---- */

#ifdef CONFIG_HUB_SYNC_SELFTEST
static struct hub_page shadow;
static struct hub_rx shadow_rx = {.page = &shadow, .ask = master_resync};
static uint8_t st_buf[sizeof(struct hub_op_hdr) + HUB_OP_DATA_MAX];
static uint32_t st_ops, st_lost, st_checks, st_bad;

#define ST_DIFF(field)                                                                             \
	do {                                                                                       \
		if (a->field != b->field) {                                                        \
			what = #field;                                                             \
			goto bad;                                                                  \
		}                                                                                  \
	} while (0)

/*
 * The master's page and the copy built from its operations hold the same thing. `report`:
 * log the counts (page opened or closed, resync done).
 */
static void selftest_compare(const char *when, bool report)
{
	const char *what = NULL;
	int i = -1;

	if (!shadow_rx.synced || shadow_rx.expect != sync.seq || sync.in_snapshot) {
		return;
	}
	st_checks++;
	if (hub_page.owner != shadow.owner || hub_page.n != shadow.n ||
	    hub_page.flags != shadow.flags) {
		what = "page";
		goto bad;
	}
	for (i = 0; i < hub_page.n; i++) {
		const struct hub_cont *a = &hub_page.c[i], *b = &shadow.c[i];

		ST_DIFF(kind);
		ST_DIFF(id);
		ST_DIFF(flags);
		ST_DIFF(bw);
		ST_DIFF(bc);
		ST_DIFF(br);
		ST_DIFF(pad);
		ST_DIFF(item_count);
		ST_DIFF(selected);
		ST_DIFF(list_top);
		ST_DIFF(font);
		ST_DIFF(line_space);
		ST_DIFF(level);
		ST_DIFF(item_h);
		ST_DIFF(eye_dx);
		ST_DIFF(item_w);
		ST_DIFF(name_len);
		ST_DIFF(x);
		ST_DIFF(y);
		ST_DIFF(w);
		ST_DIFF(h);
		ST_DIFF(cap);
		ST_DIFF(len);
		ST_DIFF(dim);
		ST_DIFF(scroll);
		ST_DIFF(img_state);
		ST_DIFF(img_w);
		ST_DIFF(img_h);
		if (memcmp(a->name, b->name, a->name_len) || memcmp(a->buf, b->buf, a->len)) {
			what = "content";
			goto bad;
		}
		if (a->img_state >= HUB_IMG_READY &&
		    memcmp(a->img, b->img, img_size(a->img_w, a->img_h))) {
			what = "image";
			goto bad;
		}
	}
	if (report) {
		G1_LOG_WRN("hub selftest: %u ops, %u lost, %u resyncs, %u checks, %u differences\n",
			   st_ops, st_lost, st_resyncs, st_checks, st_bad);
	}
	return;
bad:
	st_bad++;
	G1_LOG_ERR("hub selftest: after %s seq %u: container %d differs in %s (%u differences)\n",
		   when, sync.seq, i, what, st_bad);
}

static int selftest_tx(const void *hdr, size_t hdr_len, const void *data, size_t len)
{
	const struct hub_op_hdr *h = hdr;

	if (hdr_len + len > sizeof(st_buf)) {
		G1_LOG_ERR("hub selftest: op %d of %d bytes\n", h->op, (int)(hdr_len + len));
		st_bad++;
		return -EMSGSIZE;
	}
	if (h->op == HUB_OP_RESYNC) {
		return 0;
	}
	st_ops++;
#if CONFIG_HUB_SYNC_SELFTEST_DROP > 0
	if (h->op < HUB_OP_BEACON && st_ops % CONFIG_HUB_SYNC_SELFTEST_DROP == 0) {
		st_lost++; /* lost on the way */
		return 0;
	}
#endif
	memcpy(st_buf, hdr, hdr_len);
	memcpy(st_buf + hdr_len, data, len);
	rx_apply(&shadow_rx, st_buf, hdr_len + len);
	selftest_compare(h->op == HUB_OP_BEACON ? "beacon" : "op",
			 h->op == HUB_OP_OPEN || h->op == HUB_OP_CLOSE);
	return 0;
}
#endif /* CONFIG_HUB_SYNC_SELFTEST */
