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
 * one that holds a page and has heard nothing for three seconds. The master answers with
 * the whole page: OPEN (or CLOSE) and the content of every container.
 *
 * The transport takes a few messages at a time (the lens bus queues about two of the largest):
 * an operation it does not take is not sent later as it is. The master notes instead which
 * container's content the slave is behind with (or that it needs the page from its OPEN on)
 * and sends that content, as operations made from the page (content_op()), as fast as the
 * transport takes them; operations on such a container are not sent meanwhile, the content
 * that follows has their effect. An image always goes this way, when it is complete: the
 * master stores the fragments locally and the slave gets BEGIN, the data and END after
 * hub_image_end().
 *
 * The guest (hub_guest_open()) is a model of its own beside the page's: its operations carry
 * HUB_OP_GUEST and are sequenced with the page's. Its containers are the bits from GUEST_BIT
 * on of what the slave is behind with; a slave that needs the page from its OPEN on also gets
 * the guest from its OPEN (or CLOSE) on after it.
 *
 * CONFIG_HUB_SYNC_SELFTEST: every operation the master sends also feeds a second page model
 * through the slave's receive path, which is compared with the master's whenever the slave
 * is behind with nothing, logging "hub selftest:" lines; CONFIG_HUB_SYNC_SELFTEST_DROP loses
 * every n-th operation on the way to it to exercise the resync.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "main.h"
#include "ui/hub/hub_internal.h"

#define BEACON_MS  1000
#define SEND_MS    30   /* master: between two tries to send what the transport did not take */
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

/* bits of sync.resend: the page's container i is bit i, the guest's GUEST_BIT + i */
#define GUEST_BIT  16
#define PAGE_BITS  BIT_MASK(GUEST_BIT)
#define GUEST_BITS (~PAGE_BITS)
BUILD_ASSERT(HUB_MAX_CONTAINERS <= GUEST_BIT && GUEST_BIT + HUB_MAX_CONTAINERS <= 32);

static struct {
	hub_sync_tx_t tx;
	/* master */
	uint16_t seq;    /* the next operation's sequence number */
	bool reopen;     /* the slave needs the page from its OPEN (or its CLOSE) on */
	bool reguest;    /* the slave needs the guest from its OPEN (or its CLOSE) on */
	uint8_t at;      /* the container whose content is being sent (a bit of resend), */
	uint16_t step;   /* and how many operations of it have gone */
	uint32_t resend; /* bit i: the slave needs the content of that container (again) */
	int64_t beacon_ms;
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

struct hub_page *hub_model(struct hub_page *p, uint8_t op)
{
	return op & HUB_OP_GUEST ? p->guest : p;
}

uint8_t hub_layer(const struct hub_cont *c)
{
	uintptr_t at = (uintptr_t)c, first = (uintptr_t)hub_guest_page.c;

	return at >= first && at < (uintptr_t)(hub_guest_page.c + hub_guest_page.n) ? HUB_OP_GUEST
										    : 0;
}

struct hub_cont *hub_nth(int i)
{
	return i < hub_page.n ? &hub_page.c[i] : &hub_guest_page.c[i - hub_page.n];
}

/* the guest goes with the page under it */
static void drop_guest(struct hub_page *p)
{
	if (p->guest != NULL && p->guest->owner != HUB_OWNER_NONE) {
		hub_page_free(p->guest);
		p->guest->dirty = HUB_DIRTY_ALL;
		p->guest->changes++;
	}
}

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
	/* APPEND: the page's containers stay, in a new block with the added ones */
	size_t keep = h->op == HUB_OP_APPEND ? p->n : 0;
	size_t n = len / sizeof(*r);
	size_t pool = 0;
	struct hub_cont *blk;
	char *buf;

	if ((h->id == HUB_OWNER_NONE && !keep) || keep + n > HUB_MAX_CONTAINERS ||
	    n * sizeof(*r) != len) {
		return -EINVAL;
	}
	for (size_t i = 0; i < keep; i++) {
		pool += p->c[i].cap;
	}
	for (size_t i = 0; i < n; i++) {
		pool += r[i].cap;
		/* what the renderer divides by and indexes with; an id the page has */
		if (r[i].font > HUB_FONT_FG29 || r[i].item_h == 0 ||
		    (keep && hub_find(p, r[i].id) != NULL)) {
			return -EINVAL;
		}
	}
	if (pool > HUB_TEXT_POOL_MAX) {
		return -E2BIG;
	}
	blk = k_malloc((keep + n) * sizeof(*blk) + pool + 1);
	if (blk == NULL) {
		return -ENOMEM;
	}
	memset(&blk[keep], 0, n * sizeof(*blk));
	buf = (char *)&blk[keep + n];
	for (size_t i = 0; i < keep; i++) {
		blk[i] = p->c[i];
		blk[i].buf = memcpy(buf, p->c[i].buf, blk[i].cap);
		buf += blk[i].cap;
	}
	for (size_t i = 0; i < n; i++) {
		struct hub_cont *c = &blk[keep + i];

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
	if (keep) {
		k_free(p->c);
	} else {
		hub_page_free(p);
		p->owner = h->id;
		p->flags = h->a | ((uint32_t)h->b << 16);
	}
	p->c = blk;
	p->n = keep + n;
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
	uint8_t owner = p->owner;
	int err = 0;

	if (h->op & HUB_OP_GUEST) {
		struct hub_op_hdr g = *h;

		g.op &= ~HUB_OP_GUEST;
		/* a guest lies over a page: without one there is none to take away */
		if (p->guest == NULL || owner == HUB_OWNER_NONE) {
			return g.op == HUB_OP_CLOSE && p->guest != NULL ? 0 : -EINVAL;
		}
		return hub_apply(p->guest, &g, data, len);
	}
	if (h->op == HUB_OP_OPEN || (h->op == HUB_OP_APPEND && owner != HUB_OWNER_NONE)) {
		err = apply_open(p, h, data, len);
		if (err == 0 && h->op == HUB_OP_OPEN && h->id != owner) {
			/* another owner's page: the guest of the old one goes with it */
			drop_guest(p);
		}
		return err;
	}
	if (h->op == HUB_OP_CLOSE || h->op == HUB_OP_TRIM) {
		if (h->op == HUB_OP_CLOSE) {
			drop_guest(p);
			hub_page_free(p);
		}
		for (int i = MIN(h->a, p->n); i > 0; i--) {
			c = &p->c[--p->n];
			if (c->img != NULL) {
				p->img_bytes -= img_size(c->img_w, c->img_h);
				k_free(c->img);
			}
		}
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

/*
 * Sends an operation, a sequenced one with the next sequence number, without applying it.
 * -errno: the transport does not take it now, and the number stays the next operation's.
 */
static int send_op(struct hub_op_hdr *h, const void *data, size_t len)
{
	int err = 0;

	h->seq = sync.seq;
	if (sync.tx != NULL) {
		err = sync.tx(h, sizeof(*h), data, len);
	}
	if (err != 0) {
		return err;
	}
	sync.seq += h->op < HUB_OP_BEACON;
#ifdef CONFIG_HUB_SYNC_SELFTEST
	/* the second model hears every operation, besides the slave */
	selftest_tx(h, sizeof(*h), data, len);
#endif
	return 0;
}

static void kick_send(void)
{
	k_work_reschedule(&tick_work, K_MSEC(SEND_MS));
}

/* only the containers there are can be behind */
static void resend_mask(void)
{
	sync.resend &= BIT_MASK(hub_page.n) | (BIT_MASK(hub_guest_page.n) << GUEST_BIT);
}

int hub_emit(struct hub_op_hdr *h, const void *data, size_t len)
{
	bool guest = h->op & HUB_OP_GUEST;
	uint8_t op = h->op & ~HUB_OP_GUEST;
	int err = hub_apply(&hub_page, h, data, len);
	struct hub_page *p = hub_model(&hub_page, h->op);
	const struct hub_cont *c = hub_find(p, h->id);
	uint8_t at;

	if (err != 0) {
		return err;
	}
	if (op == HUB_OP_OPEN || op == HUB_OP_CLOSE || op == HUB_OP_APPEND || op == HUB_OP_TRIM) {
		/* the containers are others: a new page starts clean, an old one that the
		 * slave has not got yet goes whole, with what was done to it */
		if (op <= HUB_OP_CLOSE && guest) {
			sync.reguest = false;
			sync.resend &= PAGE_BITS;
		} else if (op <= HUB_OP_CLOSE) {
			/* a guest that stays over the page goes again to a slave that was
			 * behind with the page */
			sync.reguest |= sync.reopen;
			sync.reopen = false;
			sync.resend &= GUEST_BITS;
		}
		resend_mask();
		sync.step = 0;
		if (!sync.reopen && !(guest && sync.reguest) && send_op(h, data, len) != 0) {
			if (guest) {
				sync.reguest = true;
			} else {
				sync.reopen = true;
			}
			kick_send();
		}
		return 0;
	}
	/* an image goes to the slave whole, when it is complete */
	if (sync.reopen || (guest && sync.reguest) || op == HUB_OP_IMG_BEGIN) {
		return 0;
	}
	at = (c - p->c) + (guest ? GUEST_BIT : 0);
	if ((sync.resend & BIT(at)) || op == HUB_OP_IMG_END || send_op(h, data, len) != 0) {
		/* the content will be sent, from its start if it is on its way */
		sync.resend |= BIT(at);
		if (sync.at == at) {
			sync.step = 0;
		}
		kick_send();
	}
	return 0;
}

/* h's text in chunks of at most HUB_OP_DATA_MAX, the further ones plain APPENDs */
int hub_emit_text(struct hub_op_hdr *h, const char *text, size_t len)
{
	int err;

	do {
		size_t n = MIN(len, HUB_OP_DATA_MAX);

		err = hub_emit(h, text, n);
		if (err) {
			return err;
		}
		text += n;
		len -= n;
		*h = (struct hub_op_hdr){.op = HUB_OP_TEXT_APPEND | (h->op & HUB_OP_GUEST),
					 .id = h->id};
	} while (len > 0);
	return 0;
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

/*
 * Operation `step` of those that give a slave the content of a container: a text's
 * TEXT_SET and APPENDs, DIM, SCROLL and LEVEL; a list's LIST and SCROLL; an image's BEGIN,
 * and for one that is complete its data and END (one that is loading over a shown image is
 * shown as it is and begun again). False: there is none, the content is complete.
 */
static bool content_op(const struct hub_cont *c, uint32_t step, struct hub_op_hdr *h,
		       const void **data, size_t *len)
{
	size_t size = c->kind == HUB_KIND_TEXT        ? MAX(c->len, 1)
		      : c->img_state >= HUB_IMG_READY ? img_size(c->img_w, c->img_h)
						      : 0;
	uint32_t chunks = DIV_ROUND_UP(size, HUB_OP_DATA_MAX);
	size_t off = step * HUB_OP_DATA_MAX;

	*h = (struct hub_op_hdr){.id = c->id};
	*data = NULL;
	*len = 0;
	switch (c->kind) {
	case HUB_KIND_TEXT:
		if (step < chunks) {
			h->op = step ? HUB_OP_TEXT_APPEND : HUB_OP_TEXT_SET;
			*data = c->buf + off;
			*len = MIN(c->len - off, HUB_OP_DATA_MAX);
		} else if (step == chunks) {
			h->op = HUB_OP_DIM;
			h->a = c->dim;
		} else if (step == chunks + 1) {
			h->op = HUB_OP_SCROLL;
			h->a = (uint32_t)c->scroll & 0xffff;
			h->b = (uint32_t)c->scroll >> 16;
		} else {
			h->op = HUB_OP_LEVEL;
			h->a = c->level;
		}
		return step < chunks + 3;
	case HUB_KIND_LIST:
		h->op = step ? HUB_OP_SCROLL : HUB_OP_LIST;
		h->a = step ? c->scroll : c->item_count;
		h->b = step ? c->list_top : c->selected;
		if (step == 0) {
			*data = c->buf;
			*len = c->len;
		}
		return step < 2;
	default:
		h->op = HUB_OP_IMG_BEGIN;
		h->a = c->img_w;
		h->b = c->img_h;
		if (step >= 1 && step <= chunks) {
			h->op = HUB_OP_IMG_DATA;
			h->a = off - HUB_OP_DATA_MAX;
			*data = c->img + h->a;
			*len = MIN(size - h->a, HUB_OP_DATA_MAX);
		} else if (step == chunks + 1) {
			h->op = HUB_OP_IMG_END;
		}
		return c->img_state != HUB_IMG_NONE &&
		       step < (chunks ? chunks + 2 + (c->img_state == HUB_IMG_RELOADING) : 1);
	}
}

/* a model's OPEN with all its containers, or its CLOSE (layer: HUB_OP_GUEST or 0) */
static int send_model(const struct hub_page *p, uint8_t layer)
{
	struct hub_rec recs[HUB_MAX_CONTAINERS];
	struct hub_op_hdr h = {.op = HUB_OP_CLOSE | layer};

	if (p->owner != HUB_OWNER_NONE) {
		h = (struct hub_op_hdr){.op = HUB_OP_OPEN | layer,
					.id = p->owner,
					.a = p->flags & 0xffff,
					.b = p->flags >> 16};
	}
	for (int i = 0; i < p->n; i++) {
		rec_of(&p->c[i], &recs[i]);
	}
	return send_op(&h, recs, p->n * sizeof(recs[0]));
}

/*
 * Sends what the slave is behind with, as far as the transport takes it now: the page from
 * its OPEN on, the guest from its OPEN on, then the content of each container noted (hub_lock
 * held). True: there is more.
 */
static bool send_pending(void)
{
	struct hub_op_hdr h;
	const void *data;
	size_t len;

	if (sync.reopen) {
		if (send_model(&hub_page, 0) != 0) {
			return true;
		}
		sync.reopen = false;
		sync.reguest = true;
		sync.resend = BIT_MASK(hub_page.n);
		sync.step = 0;
#ifdef CONFIG_HUB_SYNC_SELFTEST
		st_resyncs++;
#endif
	}
	if (sync.reguest) {
		/* (without a page the slave's CLOSE has taken its guest away) */
		if (hub_page.owner != HUB_OWNER_NONE &&
		    send_model(&hub_guest_page, HUB_OP_GUEST) != 0) {
			return true;
		}
		sync.reguest = false;
		sync.resend = (sync.resend & PAGE_BITS) | (BIT_MASK(hub_guest_page.n) << GUEST_BIT);
		sync.step = 0;
	}
	while (sync.resend != 0) {
		uint8_t i = __builtin_ctz(sync.resend);
		uint8_t layer = i >= GUEST_BIT ? HUB_OP_GUEST : 0;
		const struct hub_cont *c =
			layer ? &hub_guest_page.c[i - GUEST_BIT] : &hub_page.c[i];

		if (i != sync.at) {
			sync.at = i;
			sync.step = 0;
		}
		if (!content_op(c, sync.step, &h, &data, &len)) {
			sync.resend &= ~BIT(i);
			sync.step = 0;
			continue;
		}
		h.op |= layer;
		if (send_op(&h, data, len) != 0) {
			return true;
		}
		sync.step++;
	}
#ifdef CONFIG_HUB_SYNC_SELFTEST
	selftest_compare("send", false);
#endif
	return false;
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
	sync.reopen = true;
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
	sync.reopen = tx != NULL && on_master();
	k_mutex_unlock(&hub_lock);
	hub_sync_kick();
}

/* ---- the tick: sending, beacon, time-out (master); silence check (slave) ---- */

void hub_sync_kick(void)
{
	k_work_schedule(&tick_work, K_MSEC(BEACON_MS));
}

static void tick_fn(struct k_work *work)
{
	int64_t now = k_uptime_get();
	bool more = false, again;

	k_mutex_lock(&hub_lock, K_FOREVER);
	if (on_master()) {
		hub_check_timeout();
		more = send_pending();
		if (!more && hub_page.owner != HUB_OWNER_NONE &&
		    now - sync.beacon_ms >= BEACON_MS) {
			struct hub_op_hdr h = {.op = HUB_OP_BEACON, .id = hub_page.owner};

			sync.beacon_ms = now;
			send_op(&h, NULL, 0);
		}
		again = hub_page.owner != HUB_OWNER_NONE || more;
	} else {
		again = sync.tx != NULL && (hub_page.owner != HUB_OWNER_NONE || !slave_rx.synced);
		if (again && (!slave_rx.synced || now - slave_rx.last_ms > SILENCE_MS)) {
			ask(&slave_rx);
		}
	}
	k_mutex_unlock(&hub_lock);
	if (again) {
		k_work_reschedule(&tick_work, K_MSEC(more ? SEND_MS : BEACON_MS));
	}
}

/* ---- self-test ---- */

#ifdef CONFIG_HUB_SYNC_SELFTEST
static struct hub_page shadow_guest;
static struct hub_page shadow = {.guest = &shadow_guest};
static struct hub_rx shadow_rx = {.page = &shadow, .ask = master_resync};
static uint8_t st_buf[sizeof(struct hub_op_hdr) + HUB_OP_DATA_MAX];
static uint32_t st_ops, st_lost, st_checks, st_bad;

#define ST_DIFF(field)                                                                             \
	do {                                                                                       \
		if (a->field != b->field) {                                                        \
			return #field;                                                             \
		}                                                                                  \
	} while (0)

/* what differs between two models (*i: the container, -1: the page), NULL: nothing */
static const char *compare_model(const struct hub_page *pa, const struct hub_page *pb, int *i)
{
	*i = -1;
	if (pa->owner != pb->owner || pa->n != pb->n || pa->flags != pb->flags) {
		return "page";
	}
	for (*i = 0; *i < pa->n; (*i)++) {
		const struct hub_cont *a = &pa->c[*i], *b = &pb->c[*i];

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
		if (memcmp(a->name, b->name, a->name_len) || memcmp(a->buf, b->buf, a->len)) {
			return "content";
		}
		/* an image that is loading is the master's alone */
		if (a->img_state == HUB_IMG_READY &&
		    (b->img_state != HUB_IMG_READY || a->img_w != b->img_w ||
		     a->img_h != b->img_h ||
		     memcmp(a->img, b->img, img_size(a->img_w, a->img_h)))) {
			return "image";
		}
	}
	return NULL;
}

/*
 * The master's page and guest and the copies built from its operations hold the same thing.
 * `report`: log the counts (page opened or closed, resync done).
 */
static void selftest_compare(const char *when, bool report)
{
	const char *what;
	int i;

	if (!shadow_rx.synced || shadow_rx.expect != sync.seq || sync.reopen || sync.reguest ||
	    sync.resend) {
		return;
	}
	st_checks++;
	what = compare_model(&hub_page, &shadow, &i);
	if (what == NULL) {
		what = compare_model(&hub_guest_page, &shadow_guest, &i);
		i += i >= 0 ? GUEST_BIT : 0;
	}
	if (what != NULL) {
		goto bad;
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
