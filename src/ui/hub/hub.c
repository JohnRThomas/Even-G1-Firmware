/*
 * Hub: the page API (hub.h), its events, the input mapping and the screen's bookkeeping.
 * The page model and its operations are in hub_sync.c, the renderer in hub_draw.c.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "main.h"
#include "system/monitor.h"
#include "ui/gui/gui.h"
#include "ui/screen_ids.h"
#include "ui/hub/hub_internal.h"
#include "ui/hub/hub_question.h"

K_MUTEX_DEFINE(hub_lock);
struct hub_page hub_guest_page;
struct hub_page hub_page = {.guest = &hub_guest_page};

static struct {
	hub_event_cb cb;  /* the open page's */
	int64_t alive_ms; /* last change or hub_keepalive() */
	bool shown;       /* the hub screen is on the panel */
	bool seen;        /* the open page has been on the panel */
} hub;

/* the system overlay over the page (hub_overlay_open()): its containers are the page's last
 * n, and its callback takes the input while it is there */
static struct {
	hub_event_cb cb;
	uint8_t n;
	/* HUB_OVL_QUIET: the definition, put over the page again when its owner replaces it */
	const struct hub_container_def *keep;
} ovl;

/* the guest over the page (hub_guest_open()): its model is hub_guest_page */
static struct {
	hub_event_cb cb;
	bool seen; /* it has been on the panel */
} gst;

#define LOCK()   k_mutex_lock(&hub_lock, K_FOREVER)
#define UNLOCK() k_mutex_unlock(&hub_lock)

static bool on_master(void)
{
	return get_dashboard_state()->is_master != 2;
}

/* ---- events: delivered on the system work queue, in order ---- */

struct hub_queued_event {
	hub_event_cb cb;
	struct hub_event e;
};

/* NOLINTNEXTLINE(misc-use-internal-linkage): kernel macro */
K_MSGQ_DEFINE(hub_evq, sizeof(struct hub_queued_event), 8, 4);

static void evq_fn(struct k_work *work)
{
	struct hub_queued_event q;

	while (k_msgq_get(&hub_evq, &q, K_NO_WAIT) == 0) {
		q.cb(&q.e);
	}
}

static K_WORK_DEFINE(evq_work, evq_fn);

static void post_event(hub_event_cb cb, uint8_t type, const struct hub_event *in)
{
	struct hub_queued_event q = {.cb = cb, .e = *in};

	if (cb == NULL) {
		return;
	}
	q.e.type = type;
	if (k_msgq_put(&hub_evq, &q, K_NO_WAIT) != 0) {
		G1_LOG_WRN("hub: event %d of 0x%02x dropped\n", type, in->owner);
	}
	k_work_submit(&evq_work);
}

/* an event of the page, not of an input */
static void post_page(hub_event_cb cb, uint8_t owner, uint8_t type, uint8_t reason)
{
	struct hub_event e = {.owner = owner, .index = -1, .kind = HUB_KIND_NONE, .reason = reason};

	post_event(cb, type, &e);
}

/* ---- text helpers ---- */

/* bytes of text that fit in n bytes, cut before a split character */
static size_t utf8_cut(const char *s, size_t len, size_t n)
{
	if (len <= n) {
		return len;
	}
	while (n > 0 && (s[n] & 0xc0) == 0x80) {
		n--;
	}
	return n;
}

/* byte i of s moved on to a character's first byte, at most to len */
static size_t utf8_fwd(const char *s, size_t i, size_t len)
{
	while (i < len && (s[i] & 0xc0) == 0x80) {
		i++;
	}
	return i;
}

/* the first byte of character `chars` of a text (its end when it has fewer) */
static size_t char_pos(const char *s, size_t len, size_t chars)
{
	size_t i = 0;

	for (; i < len; i++) {
		if ((s[i] & 0xc0) != 0x80 && chars-- == 0) {
			break;
		}
	}
	return i;
}

/* ---- opening ---- */

/* a string of a definition: pointer and length (gui_strings ids resolved) */
static const char *str_of(const struct hub_str *s, size_t *len)
{
	const char *p = s->s;

	if (s->len == HUB_LEN_SID) {
		p = get_string((uint8_t)(uintptr_t)s->s);
	}
	*len = p == NULL ? 0 : (s->len == 0 || s->len == HUB_LEN_SID) ? strlen(p) : s->len;
	return p;
}

/* an item of a list, cut to HUB_ITEM_MAX bytes */
static const char *item_of(const struct hub_str *item, size_t *len)
{
	const char *s = str_of(item, len);

	*len = utf8_cut(s, *len, HUB_ITEM_MAX);
	return s;
}

/* bytes a list's items take in its buffer (each with its NUL), or -EINVAL */
static int items_size(const struct hub_str *items, uint8_t count)
{
	int size = 0;
	size_t len;

	if (count > HUB_LIST_MAX_ITEMS || (count && items == NULL)) {
		return -EINVAL;
	}
	for (int i = 0; i < count; i++) {
		item_of(&items[i], &len);
		size += len + 1;
	}
	return size;
}

/* the containers of a definition as OPEN records; returns 0 or -EINVAL / -E2BIG */
static int make_recs(const struct hub_container_def *c, uint8_t n, struct hub_rec *r)
{
	size_t pool = 0, img = 0, len;
	int capture = 0;
	int size;

	if (n > HUB_MAX_CONTAINERS || (n && c == NULL)) {
		return -EINVAL;
	}
	for (int i = 0; i < n; i++) {
		const char *name = str_of(&c[i].name, &len);

		for (int j = 0; j < i; j++) {
			if (c[j].id == c[i].id) {
				return -EINVAL;
			}
		}
		capture += (c[i].flags & HUB_CF_CAPTURE) != 0;
		if (c[i].font > HUB_FONT_FG29) {
			return -EINVAL;
		}
		r[i] = (struct hub_rec){
			.kind = c[i].kind,
			.id = c[i].id,
			.flags = c[i].flags,
			.bw = c[i].border_width,
			.bc = MIN(c[i].border_color, 15),
			.br = c[i].border_radius,
			.pad = c[i].padding,
			.font = c[i].font,
			.line_space = c[i].line_space,
			.level = c[i].level ? MIN(c[i].level, 15) : 15,
			.item_h = c[i].item_h ? c[i].item_h : HUB_ITEM_H,
			.eye_dx = c[i].eye_dx,
			.item_w = c[i].item_w,
			.name_len = MIN(len, HUB_NAME_MAX),
			.x = c[i].x,
			.y = c[i].y,
			.w = c[i].w,
			.h = c[i].h,
		};
		memcpy(r[i].name, name, r[i].name_len);
		switch (c[i].kind) {
		case HUB_KIND_TEXT:
			str_of(&c[i].text, &len);
			r[i].cap = MAX(c[i].cap, MIN(len, HUB_TEXT_POOL_MAX));
			break;
		case HUB_KIND_LIST:
			size = items_size(c[i].items, c[i].item_count);
			if (size < 0) {
				return size;
			}
			r[i].cap = MAX(c[i].cap, size);
			break;
		case HUB_KIND_IMAGE:
			if (c[i].pixels != NULL) {
				if (c[i].img_w == 0 || c[i].img_h == 0 ||
				    c[i].img_w > HUB_IMAGE_MAX_W || c[i].img_h > HUB_IMAGE_MAX_H) {
					return -EINVAL;
				}
				img += (size_t)((c[i].img_w + 1) / 2) * c[i].img_h;
			}
			break;
		default:
			return -EINVAL;
		}
		pool += r[i].cap;
	}
	if (capture > 1) {
		return -EINVAL;
	}
	return pool > HUB_TEXT_POOL_MAX || img > HUB_IMAGE_POOL_MAX ? -E2BIG : 0;
}

/* writes a list's items, NUL-separated, into its buffer and sends them (hub_lock held) */
static int store_list(struct hub_cont *c, const struct hub_str *items, uint8_t count,
		      uint8_t selected)
{
	struct hub_op_hdr h = {
		.op = HUB_OP_LIST | hub_layer(c), .id = c->id, .a = count, .b = selected};
	int size = items_size(items, count);
	char *p = c->buf;
	size_t len;

	if (size < 0) {
		return size;
	}
	if (size > c->cap) {
		return -E2BIG;
	}
	for (int i = 0; i < count; i++) {
		const char *s = item_of(&items[i], &len);

		memcpy(p, s, len);
		p[len] = '\0';
		p += len + 1;
	}
	return hub_emit(&h, c->buf, size);
}

/* the image of a definition: begin, data, end (hub_lock held) */
static int store_image(struct hub_cont *c, const uint8_t *px, uint16_t w, uint16_t hgt)
{
	struct hub_op_hdr h = {
		.op = HUB_OP_IMG_BEGIN | hub_layer(c), .id = c->id, .a = w, .b = hgt};
	int err = hub_emit(&h, NULL, 0);

	if (err) {
		return err;
	}
	memcpy(c->img, px, (size_t)((w + 1) / 2) * hgt);
	h.op = HUB_OP_IMG_END | hub_layer(c);
	return hub_emit(&h, NULL, 0);
}

/* OPEN (or APPEND to the page's containers), then the content of every new container; op
 * with HUB_OP_GUEST: the guest's (hub_lock held) */
static int put_page(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint32_t flags,
		    uint8_t op)
{
	struct hub_rec recs[HUB_MAX_CONTAINERS];
	struct hub_op_hdr h = {.op = op, .id = owner, .a = flags & 0xffff, .b = flags >> 16};
	struct hub_page *p = hub_model(&hub_page, op);
	uint8_t layer = op & HUB_OP_GUEST;
	int keep = (op & ~HUB_OP_GUEST) == HUB_OP_APPEND ? p->n : 0;
	size_t len;
	int err;

	if (!on_master()) {
		return -EPERM;
	}
	if (owner == HUB_OWNER_NONE) {
		return -EINVAL;
	}
	err = make_recs(c, n, recs);
	if (err == 0) {
		err = hub_emit(&h, recs, n * sizeof(recs[0]));
	}
	if (err) {
		G1_LOG_ERR("hub: page of 0x%02x not opened (%d)\n", owner, err);
		return err;
	}
	for (int i = 0; i < n; i++) {
		struct hub_cont *cont = &p->c[keep + i];
		struct hub_op_hdr th = {.op = HUB_OP_TEXT_SET | layer, .id = cont->id};
		const char *s;

		switch (c[i].kind) {
		case HUB_KIND_TEXT:
			s = str_of(&c[i].text, &len);
			if (len) {
				hub_emit_text(&th, s, MIN(len, cont->cap));
			}
			break;
		case HUB_KIND_LIST:
			store_list(cont, c[i].items, c[i].item_count, c[i].selected);
			break;
		default:
			if (c[i].pixels != NULL &&
			    store_image(cont, c[i].pixels, c[i].img_w, c[i].img_h) != 0) {
				G1_LOG_ERR("hub: no memory for the image of container %d\n",
					   cont->id);
			}
			break;
		}
	}
	hub.alive_ms = k_uptime_get();
	hub_sync_kick();
	return 0;
}

/* the overlay has gone with the page's containers, or goes now (hub_lock held) */
static void overlay_drop(uint8_t owner, uint8_t reason, bool trim)
{
	struct hub_op_hdr h = {.op = HUB_OP_TRIM, .a = ovl.n};

	if (ovl.n == 0) {
		return;
	}
	if (trim) {
		hub_emit(&h, NULL, 0);
	}
	post_page(ovl.cb, owner, HUB_EVT_SYSTEM_EXIT, reason);
	ovl.cb = NULL;
	ovl.n = 0;
	ovl.keep = NULL;
}

/* the guest of this owner has gone with the page, or goes now (emit: its containers are taken
 * away); its callback hears why (hub_lock held) */
static void guest_drop(uint8_t owner, uint8_t reason, bool emit)
{
	struct hub_op_hdr h = {.op = HUB_OP_CLOSE | HUB_OP_GUEST};

	if (owner == HUB_OWNER_NONE) {
		return;
	}
	if (emit) {
		hub_emit(&h, NULL, 0);
	}
	post_page(gst.cb, owner, HUB_EVT_SYSTEM_EXIT, reason);
	gst.cb = NULL;
}

/*
 * A page's containers (OPEN: all of them, a new page or the open one rebuilt; APPEND: more of
 * them), by its owner. The overlay is the page's last containers: it goes with the old ones,
 * except a HUB_OVL_QUIET one over a page whose owner only replaces it, which is put over the
 * new containers at once; and it goes before the owner adds containers, which would lie over
 * it (hub_lock held).
 */
static int open_page(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint32_t flags,
		     uint8_t op)
{
	bool same = owner == hub_page.owner;
	int err;

	if (op == HUB_OP_APPEND) {
		overlay_drop(owner, HUB_EXIT_REPLACED, true);
	}
	err = put_page(owner, c, n, flags, op);
	if (err || ovl.n == 0) {
		return err;
	}
	if (!same || ovl.keep == NULL ||
	    put_page(owner, ovl.keep, ovl.n, flags, HUB_OP_APPEND) != 0) {
		overlay_drop(owner, HUB_EXIT_REPLACED, false);
	}
	return 0;
}

int hub_open_containers(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint32_t flags,
			hub_event_cb on_event)
{
	uint8_t old_owner, guest;
	hub_event_cb old_cb;
	bool enter = false;
	int err;

	LOCK();
	old_owner = hub_page.owner;
	old_cb = hub.cb;
	guest = hub_guest_page.owner;
	err = open_page(owner, c, n, flags, HUB_OP_OPEN);
	if (err == 0) {
		hub.cb = on_event;
		hub.seen = hub.shown;
		/* on a hub screen that is up the page appears at once, unless the guest stays
		 * over it (its owner replaced its page) */
		enter = hub.seen && hub_guest_page.owner == HUB_OWNER_NONE;
		if (guest != HUB_OWNER_NONE && hub_guest_page.owner == HUB_OWNER_NONE) {
			/* another owner's page: the guest has gone with the old one (a G2 stops
			 * the foreground app for a new background one), unless it is the
			 * guest's own */
			if (guest == owner) {
				gst.cb = NULL;
			}
			guest_drop(guest, HUB_EXIT_REPLACED, false);
		}
	}
	UNLOCK();
	if (err == 0) {
		struct GlassesState *gs = get_dashboard_state();

		/* a dashboard that is up gives way to the page on both lenses
		 * (process_for_DASHBOARD_show); the page then comes up from idle */
		if (gs->dashboard_mode == SCREEN_DASHBOARD && gs->dashboard_ts->exit_pending == 0) {
			gs->dashboard_ts->exit_pending = 1;
		}
	}
	if (err == 0 && old_owner != HUB_OWNER_NONE && old_owner != owner) {
		post_page(old_cb, old_owner, HUB_EVT_SYSTEM_EXIT, HUB_EXIT_REPLACED);
	}
	if (enter) {
		post_page(on_event, owner, HUB_EVT_FOREGROUND_ENTER, HUB_ENTER_FIRST);
	}
	return err;
}

int hub_open(const struct hub_page_def *def)
{
	return hub_open_containers(def->owner, def->containers, def->count, def->flags,
				   def->on_event);
}

/* a new set of containers for the owner's page, or more of them */
static int reopen(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint8_t op)
{
	int err = -ENOENT;

	LOCK();
	if (hub_page.owner == owner && owner != HUB_OWNER_NONE) {
		err = open_page(owner, c, n, hub_page.flags, op);
	} else if (hub_guest_page.owner == owner && owner != HUB_OWNER_NONE) {
		err = put_page(owner, c, n, hub_guest_page.flags, op | HUB_OP_GUEST);
	}
	UNLOCK();
	return err;
}

int hub_rebuild(uint8_t owner, const struct hub_container_def *c, uint8_t n)
{
	return reopen(owner, c, n, HUB_OP_OPEN);
}

int hub_append(uint8_t owner, const struct hub_container_def *c, uint8_t n)
{
	return reopen(owner, c, n, HUB_OP_APPEND);
}

int hub_trim(uint8_t owner, uint8_t n)
{
	struct hub_op_hdr h = {.op = HUB_OP_TRIM, .a = n};
	int err = -ENOENT;

	LOCK();
	if (hub_page.owner == owner && owner != HUB_OWNER_NONE) {
		/* the owner's last containers are under the overlay's */
		overlay_drop(owner, HUB_EXIT_REPLACED, true);
		err = hub_emit(&h, NULL, 0);
	} else if (hub_guest_page.owner == owner && owner != HUB_OWNER_NONE) {
		h.op |= HUB_OP_GUEST;
		err = hub_emit(&h, NULL, 0);
	}
	UNLOCK();
	return err;
}

static void close_page(void)
{
	struct hub_op_hdr h = {.op = HUB_OP_CLOSE};

	overlay_drop(hub_page.owner, HUB_EXIT_SYSTEM, false);
	/* (the CLOSE takes the guest's containers with the page's) */
	guest_drop(hub_guest_page.owner, HUB_EXIT_SYSTEM, false);
	hub_emit(&h, NULL, 0);
	hub.cb = NULL;
}

int hub_overlay_open(const struct hub_container_def *c, uint8_t n, hub_event_cb cb, uint8_t flags)
{
	uint8_t owner;
	int err;

	LOCK();
	owner = hub_page.owner;
	if (owner == HUB_OWNER_NONE || ovl.n != 0) {
		UNLOCK();
		return owner == HUB_OWNER_NONE ? -ENOENT : -EBUSY;
	}
	err = put_page(owner, c, n, hub_page.flags, HUB_OP_APPEND);
	if (err == 0) {
		bool covered = hub_guest_page.owner != HUB_OWNER_NONE;

		ovl.cb = cb;
		ovl.n = n;
		ovl.keep = flags & HUB_OVL_QUIET ? c : NULL;
		/* the guest gives way (a G2's foreground layer holds one app: the menu takes
		 * Even AI's place, 0x4447f0 input 0x11) */
		guest_drop(hub_guest_page.owner, HUB_EXIT_REPLACED, true);
		if (ovl.keep == NULL && !covered) {
			/* the page is covered */
			post_page(hub.cb, owner, HUB_EVT_FOREGROUND_EXIT, 0);
		} else if (ovl.keep != NULL && covered) {
			/* the guest has gone, and this overlay is not told to the page */
			post_page(hub.cb, owner, HUB_EVT_FOREGROUND_ENTER, 0);
		}
	}
	UNLOCK();
	return err;
}

int hub_overlay_close(void)
{
	struct hub_op_hdr h = {.op = HUB_OP_TRIM};
	uint8_t owner;

	LOCK();
	owner = hub_page.owner;
	if (ovl.n == 0) {
		UNLOCK();
		return -ENOENT;
	}
	h.a = ovl.n;
	hub_emit(&h, NULL, 0);
	if (ovl.keep == NULL) {
		/* the page is in front again */
		post_page(hub.cb, owner, HUB_EVT_FOREGROUND_ENTER, 0);
	}
	ovl.cb = NULL;
	ovl.n = 0;
	ovl.keep = NULL;
	UNLOCK();
	return 0;
}

int hub_overlay_replace(const struct hub_container_def *c, uint8_t n)
{
	struct hub_op_hdr h = {.op = HUB_OP_TRIM};
	uint8_t owner;
	int err;

	LOCK();
	owner = hub_page.owner;
	if (ovl.n == 0 || owner == HUB_OWNER_NONE) {
		UNLOCK();
		return -ENOENT;
	}
	h.a = ovl.n;
	hub_emit(&h, NULL, 0);
	err = put_page(owner, c, n, hub_page.flags, HUB_OP_APPEND);
	if (err == 0) {
		ovl.n = n;
		ovl.keep = ovl.keep != NULL ? c : NULL;
	} else {
		/* no room for the new ones: the overlay has gone */
		if (ovl.keep == NULL) {
			post_page(hub.cb, owner, HUB_EVT_FOREGROUND_ENTER, 0);
		}
		ovl.cb = NULL;
		ovl.n = 0;
		ovl.keep = NULL;
	}
	UNLOCK();
	return err;
}

bool hub_overlay_up(void)
{
	return ovl.n != 0;
}

int hub_guest_open(uint8_t owner, const struct hub_container_def *c, uint8_t n, uint32_t flags,
		   hub_event_cb cb)
{
	uint8_t page, was;
	bool covered;
	int err;

	if (!on_master()) {
		return -EPERM;
	}
	LOCK();
	page = hub_page.owner;
	was = hub_guest_page.owner;
	err = page == HUB_OWNER_NONE                     ? -ENOENT
	      : owner == HUB_OWNER_NONE || owner == page ? -EINVAL
	      : was != HUB_OWNER_NONE && was != owner    ? -EBUSY
							 : 0;
	if (err) {
		UNLOCK();
		return err;
	}
	/* the page owner already hears of a cover: an overlay that it was told of */
	covered = was != HUB_OWNER_NONE || (ovl.n != 0 && ovl.keep == NULL);
	err = put_page(owner, c, n, flags, HUB_OP_OPEN | HUB_OP_GUEST);
	if (err == 0) {
		gst.cb = cb;
		if (was == HUB_OWNER_NONE) {
			/* the system overlay gives way: a G2's foreground layer holds one app,
			 * and Even AI takes the menu's or a notification's place
			 * (ReStartCommandDataHandler 0x443b42) */
			overlay_drop(page, HUB_EXIT_SYSTEM, true);
			if (!covered) {
				post_page(hub.cb, page, HUB_EVT_FOREGROUND_EXIT, 0);
			}
			gst.seen = hub.shown;
			if (gst.seen) {
				post_page(cb, owner, HUB_EVT_FOREGROUND_ENTER, HUB_ENTER_FIRST);
			}
		}
	}
	UNLOCK();
	return err;
}

uint8_t hub_guest(void)
{
	return hub_guest_page.owner;
}

int hub_close(uint8_t owner)
{
	hub_event_cb cb;
	uint8_t was;

	if (!on_master()) {
		return -EPERM;
	}
	LOCK();
	was = hub_page.owner;
	cb = hub.cb;
	if (owner != HUB_OWNER_NONE && owner == hub_guest_page.owner) {
		struct hub_op_hdr h = {.op = HUB_OP_CLOSE | HUB_OP_GUEST};

		/* the guest closes: the page under it is in front again */
		hub_emit(&h, NULL, 0);
		gst.cb = NULL;
		post_page(cb, was, HUB_EVT_FOREGROUND_ENTER, 0);
		UNLOCK();
		return 0;
	}
	if (was == HUB_OWNER_NONE || (owner != HUB_OWNER_NONE && owner != was)) {
		UNLOCK();
		return -ENOENT;
	}
	close_page();
	UNLOCK();
	if (owner == HUB_OWNER_NONE) {
		post_page(cb, was, HUB_EVT_SYSTEM_EXIT, HUB_EXIT_SYSTEM);
	}
	return 0;
}

int hub_exit_notify(uint8_t owner)
{
	hub_event_cb cb = NULL;

	LOCK();
	if (owner != HUB_OWNER_NONE && hub_page.owner == owner) {
		cb = hub.cb;
	}
	UNLOCK();
	post_page(cb, owner, HUB_EVT_EXIT_NOTIFY, 0);
	return cb != NULL ? 0 : -ENOENT;
}

uint8_t hub_owner(void)
{
	return hub_page.owner;
}

int hub_keepalive(uint8_t owner)
{
	if (owner == HUB_OWNER_NONE || hub_page.owner != owner) {
		return -ENOENT;
	}
	hub.alive_ms = k_uptime_get();
	return 0;
}

void hub_check_timeout(void)
{
	uint32_t timeout_s = hub_page.flags >> 16;
	uint8_t owner = hub_page.owner;
	hub_event_cb cb = hub.cb;

	if (owner == HUB_OWNER_NONE || timeout_s == 0 ||
	    k_uptime_get() - hub.alive_ms < (int64_t)timeout_s * 1000) {
		return;
	}
	G1_LOG_WRN("hub: page of 0x%02x timed out\n", owner);
	close_page();
	post_page(cb, owner, HUB_EVT_SYSTEM_EXIT, HUB_EXIT_TIMEOUT);
}

/* ---- containers ---- */

/*
 * The owner's container `id` of the given kind (-1: any), with hub_lock held; NULL and
 * *err set otherwise. `change`: a change, refused on the slave.
 */
static struct hub_cont *get(uint8_t owner, uint8_t id, int kind, bool change, int *err)
{
	struct hub_cont *c;

	if (change && !on_master()) {
		*err = -EPERM;
		return NULL;
	}
	if (owner == HUB_OWNER_NONE) {
		c = NULL;
	} else if (hub_page.owner == owner) {
		c = hub_find(&hub_page, id);
	} else {
		c = hub_guest_page.owner == owner ? hub_find(&hub_guest_page, id) : NULL;
	}
	if (c == NULL) {
		*err = -ENOENT;
	} else if (kind >= 0 && c->kind != kind) {
		*err = -EINVAL;
		c = NULL;
	}
	return c;
}

/* end of a change: the page is alive (unless only hub_keepalive() keeps it) */
static int changed(int err)
{
	if ((err >= 0 || err == -E2BIG) && !(hub_page.flags & HUB_PF_WATCHDOG)) {
		hub.alive_ms = k_uptime_get();
	}
	UNLOCK();
	return err;
}

/*
 * One operation on a text: it is cut back to character `at` (0: TEXT_SET), `drop` characters
 * go from its start, `text` is appended. Returns the character at which `text` starts or,
 * `bytes`, the bytes dropped from the start.
 */
static int edit_text(uint8_t owner, uint8_t id, uint16_t drop, uint16_t at, const char *text,
		     size_t len, bool bytes)
{
	struct hub_op_hdr h = {.op = at ? HUB_OP_TEXT_APPEND : HUB_OP_TEXT_SET, .id = id};
	struct hub_cont *c;
	size_t keep, d, skip;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_TEXT, true, &err);
	if (c == NULL) {
		return changed(err);
	}
	h.op |= hub_layer(c);
	keep = char_pos(c->buf, c->len, at);
	d = char_pos(c->buf, keep, drop);
	if (len > c->cap - (keep - d)) {
		if (!(c->flags & HUB_CF_TAIL)) {
			err = -E2BIG;
			len = utf8_cut(text, len, c->cap - (keep - d));
		} else {
			/* the end is kept: whole characters go from the start, of the text first */
			if (len > c->cap) {
				skip = utf8_fwd(text, len - c->cap, len);
				text += skip;
				len -= skip;
			}
			if (keep + len > c->cap) {
				d = utf8_fwd(c->buf, MAX(d, keep + len - c->cap), keep);
			}
		}
	}
	h.a = d;
	h.b = c->len - keep;
	at = bytes ? d : hub_chars(c->buf + d, keep - d);
	hub_emit_text(&h, text, len);
	return changed(err ? err : at);
}

int hub_put_text(uint8_t owner, uint8_t id, uint16_t at, const char *text, size_t len)
{
	return edit_text(owner, id, 0, at, text, len, false);
}

int hub_drop_text(uint8_t owner, uint8_t id, uint16_t chars)
{
	return edit_text(owner, id, chars, HUB_TEXT_END, NULL, 0, true);
}

/* one operation without data on a container of the owner's page, of the given kind */
static int emit_op(uint8_t owner, uint8_t id, int kind, uint8_t op, uint16_t a, uint16_t b)
{
	struct hub_op_hdr h = {.op = op, .id = id, .a = a, .b = b};
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, kind, true, &err);
	if (c != NULL) {
		h.op |= hub_layer(c);
		err = hub_emit(&h, NULL, 0);
	}
	return changed(err);
}

int hub_set_dim(uint8_t owner, uint8_t id, uint16_t chars)
{
	return emit_op(owner, id, HUB_KIND_TEXT, HUB_OP_DIM, chars, 0);
}

/* scrolls a text to px (hub_lock held) */
static int scroll_to(struct hub_cont *c, int32_t px)
{
	struct hub_op_hdr h = {.op = HUB_OP_SCROLL | hub_layer(c),
			       .id = c->id,
			       .a = (uint32_t)px & 0xffff,
			       .b = (uint32_t)px >> 16};

	return hub_emit(&h, NULL, 0);
}

int hub_scroll(uint8_t owner, uint8_t id, int line)
{
	struct hub_cont *c;
	int err = 0;

	if (line < HUB_SCROLL_END || line > INT16_MAX) {
		return -EINVAL;
	}
	LOCK();
	c = get(owner, id, HUB_KIND_TEXT, true, &err);
	if (c != NULL) {
		err = scroll_to(c, line < 0 ? HUB_SCROLL_END : line * hub_pitch(c));
	}
	return changed(err);
}

/*
 * The G2's scroll of a text for a swipe (common_text_inject_event 0x4f620c, the state of
 * common_text_update_scroll_state 0x4f5728): px further, not beyond the top or the text's end;
 * within 3 px of that end already, or with nothing to scroll, the event of the end instead.
 * Returns 0 or the event, a negative error (hub_lock held).
 */
static int scroll_by(struct hub_cont *c, int px)
{
	int max, at;

	hub_text_lines(c, &max);
	at = (c->flags & HUB_CF_TAIL) || c->scroll == HUB_SCROLL_END ? max : MIN(c->scroll, max);
	if (px > 0 ? max - at < 3 : at < 3) {
		return px > 0 ? HUB_EVT_SCROLL_BOTTOM : HUB_EVT_SCROLL_TOP;
	}
	return scroll_to(c, CLAMP(at + px, 0, max));
}

int hub_scroll_by(uint8_t owner, uint8_t id, int px)
{
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_TEXT, true, &err);
	if (c != NULL) {
		err = scroll_by(c, px);
	}
	return changed(err);
}

int hub_set_level(uint8_t owner, uint8_t id, uint8_t level)
{
	return emit_op(owner, id, HUB_KIND_TEXT, HUB_OP_LEVEL, level, 0);
}

int hub_text_info(uint8_t owner, uint8_t id, uint16_t *lines, uint16_t *rows)
{
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_TEXT, false, &err);
	if (c != NULL) {
		*rows = hub_rows(c);
		*lines = hub_text_lines(c, NULL);
	}
	UNLOCK();
	return err;
}

int hub_text_width(uint8_t font, const char *text, size_t len)
{
	struct hub_cont c = {.font = MIN(font, HUB_FONT_FG29), .flags = HUB_CF_NOWRAP, .level = 15};
	struct hub_line l = {0};

	hub_wrap(&c, text, MIN(len, UINT16_MAX), INT16_MAX, 0, &l, 1);
	return l.width;
}

int hub_text_wrap(uint8_t font, const char *text, size_t len, int width, int first, uint16_t *ends,
		  int max)
{
	struct hub_cont c = {.font = MIN(font, HUB_FONT_FG29), .level = 15};
	struct hub_line l[8];
	int n = 0, total;

	do {
		total = hub_wrap(&c, text, MIN(len, UINT16_MAX), width, first + n, l,
				 ARRAY_SIZE(l));
		for (int i = 0; i < ARRAY_SIZE(l) && n < max && first + n < total; i++) {
			ends[n++] = l[i].end;
		}
	} while (n < max && first + n < total);
	return total;
}

int hub_set_list(uint8_t owner, uint8_t id, const struct hub_str *items, uint8_t count,
		 uint8_t selected)
{
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_LIST, true, &err);
	if (c != NULL) {
		err = store_list(c, items, count, selected);
	}
	return changed(err);
}

int hub_select(uint8_t owner, uint8_t id, int index)
{
	if (index < 0 || index >= HUB_LIST_MAX_ITEMS) {
		return -EINVAL;
	}
	return emit_op(owner, id, HUB_KIND_LIST, HUB_OP_SELECT, index, 0);
}

int hub_selected(uint8_t owner, uint8_t id)
{
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_LIST, false, &err);
	if (c != NULL) {
		err = c->selected;
	}
	UNLOCK();
	return err;
}

static int copy_out(const char *s, size_t len, char *out, size_t size)
{
	len = MIN(len, size - 1);
	memcpy(out, s, len);
	out[len] = '\0';
	return len;
}

int hub_get_item(uint8_t owner, uint8_t id, int index, char *out, size_t size)
{
	struct hub_cont *c;
	const char *p;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_LIST, false, &err);
	if (c != NULL) {
		err = -EINVAL;
		if (index >= 0 && index < c->item_count && size > 0) {
			p = c->buf;
			for (int i = 0; i < index; i++) {
				p += strlen(p) + 1;
			}
			err = copy_out(p, strlen(p), out, size);
		}
	}
	UNLOCK();
	return err;
}

int hub_get_name(uint8_t owner, uint8_t id, char *out, size_t size)
{
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, -1, false, &err);
	if (c != NULL) {
		err = size > 0 ? copy_out(c->name, c->name_len, out, size) : -EINVAL;
	}
	UNLOCK();
	return err;
}

int hub_image_begin(uint8_t owner, uint8_t id, uint16_t w, uint16_t h)
{
	return emit_op(owner, id, HUB_KIND_IMAGE, HUB_OP_IMG_BEGIN, w, h);
}

int hub_image_data(uint8_t owner, uint8_t id, uint16_t offset, const uint8_t *data, size_t len)
{
	struct hub_cont *c;
	int err = 0;

	LOCK();
	c = get(owner, id, HUB_KIND_IMAGE, true, &err);
	if (c != NULL) {
		/* kept here; the slave gets the whole image with hub_image_end() */
		if ((c->img_state != HUB_IMG_LOADING && c->img_state != HUB_IMG_RELOADING) ||
		    offset + len > (size_t)((c->img_w + 1) / 2) * c->img_h) {
			err = -EINVAL;
		} else {
			memcpy(c->img + offset, data, len);
		}
	}
	return changed(err);
}

int hub_image_end(uint8_t owner, uint8_t id)
{
	/* -EINVAL without a hub_image_begin() */
	return emit_op(owner, id, HUB_KIND_IMAGE, HUB_OP_IMG_END, 0, 0);
}

/* ---- input ---- */

/*
 * The left bar's tap on the container that takes the input is the G2's slide forward when the
 * container has something to slide through: a list's items, a text that is longer than its
 * box, and a container that asks for the slides (HUB_CF_SLIDES).
 */
static bool slides(const struct hub_cont *c)
{
	int max = 0;

	if (c->flags & HUB_CF_SLIDES) {
		return true;
	}
	if (c->kind == HUB_KIND_TEXT) {
		hub_text_lines(c, &max);
	}
	return c->kind == HUB_KIND_LIST ? c->item_count != 0 : max > 0;
}

bool hub_input(enum hub_key key, enum hub_lens lens)
{
	static const int8_t types[] = {
		[HUB_KEY_TAP] = HUB_EVT_CLICK,
		[HUB_KEY_DOUBLE_TAP] = HUB_EVT_DOUBLE_CLICK,
		[HUB_KEY_LONG_PRESS] = HUB_EVT_LONG_PRESS,
		[HUB_KEY_LONG_RELEASE] = HUB_EVT_LONG_PRESS_RELEASE,
		[HUB_KEY_DOWN] = -1, /* no event of their own */
		[HUB_KEY_UP] = -1,
	};
	struct hub_event e = {.index = -1, .kind = HUB_KIND_NONE, .lens = lens};
	struct hub_page *gp = NULL;
	struct hub_cont *c = NULL;
	uint32_t flags;
	hub_event_cb cb;
	int type, step;

	if (!on_master() || !hub.shown || key >= ARRAY_SIZE(types)) {
		return false;
	}
	/* glasses that are not on a head (wear detection on) or lie in their case: a G2 drops
	 * the gesture before any page sees it (SVC_Settings_InputEventCheck 0x46f178) */
	if (!get_wearing_state()) {
		return true;
	}
	LOCK();
	if (hub_page.owner == HUB_OWNER_NONE) {
		UNLOCK();
		return false;
	}
	if (hub_guest_page.owner != HUB_OWNER_NONE) {
		/* the guest takes the input while it is there (the G2's page manager gives the
		 * page events to the foreground page, 0x45d3da) */
		gp = &hub_guest_page;
		for (int i = 0; i < gp->n; i++) {
			if (gp->c[i].flags & HUB_CF_CAPTURE) {
				c = &gp->c[i];
			}
		}
		flags = gp->flags;
	} else {
		/* under an overlay the page's own containers take no input */
		for (int i = ovl.n ? hub_page.n - ovl.n : 0; i < hub_page.n; i++) {
			if (hub_page.c[i].flags & HUB_CF_CAPTURE) {
				c = &hub_page.c[i];
			}
		}
		flags = ovl.n == 0 ? hub_page.flags : 0;
	}
	if (key == HUB_KEY_TAP && lens == HUB_LENS_LEFT &&
	    (c != NULL ? slides(c) : (flags & HUB_PF_SLIDES))) {
		key = HUB_KEY_DOWN;
	}
	type = types[key];
	step = key == HUB_KEY_DOWN ? 1 : key == HUB_KEY_UP ? -1 : 0;
	if (c == NULL && step && (flags & HUB_PF_SLIDES)) {
		/* a page that moves through its content itself */
		type = step > 0 ? HUB_EVT_SCROLL_BOTTOM : HUB_EVT_SCROLL_TOP;
	}
	if (c != NULL) {
		e.id = c->id;
		e.kind = c->kind;
		if (c->kind == HUB_KIND_LIST) {
			struct hub_op_hdr h = {.op = HUB_OP_SELECT | hub_layer(c), .id = c->id};
			int to = c->selected + step;

			/* the focus moves, without an event and not beyond the list's ends
			 * (common_list_inject_event 0x4f40c8) */
			e.index = c->selected;
			if (step && to >= 0 && to < c->item_count) {
				h.a = to;
				hub_emit(&h, NULL, 0);
			}
		} else if (c->kind == HUB_KIND_TEXT && step) {
			/* the text moves; at its end, or with nothing to move, the owner hears
			 * of the end instead: SCROLL_TOP / SCROLL_BOTTOM (0x4f620c) */
			type = scroll_by(c, step * HUB_SCROLL_STEP);
			type = type > 0 ? type : -1;
		}
	}
	e.owner = gp != NULL ? gp->owner : hub_page.owner;
	/* the guest's or the overlay's input, while it is there */
	cb = gp != NULL ? gst.cb : ovl.n != 0 ? ovl.cb : hub.cb;
	UNLOCK();
	if (step && gp == NULL && e.id == HUB_QUESTION_OPTS_ID) {
		/* the close question moves its focus itself (hub_question.h) */
		hub_question_slide(e.owner, step);
		return true;
	}
	if (type >= 0) {
		post_event(cb, type, &e);
	}
	return true;
}

/* ---- screen ---- */

bool hub_screen_wanted(void)
{
	return hub_page.owner != HUB_OWNER_NONE && !hub.shown;
}

bool hub_shown(void)
{
	return hub.shown;
}

bool hub_over_dashboard(void)
{
	/* (a closed page's flags stay until the next one opens) */
	return hub_page.flags & HUB_PF_BACKDROP;
}

bool hub_interruptible(void)
{
	return !(hub_page.flags & HUB_PF_NO_INTERRUPT);
}

/* the screen comes (FOREGROUND_ENTER) or goes (FOREGROUND_EXIT) with a page open */
static void screen_shown(bool shown)
{
	hub_event_cb cb = NULL, gcb = NULL;
	struct hub_event e = {.index = -1, .kind = HUB_KIND_NONE}, g = e;

	LOCK();
	hub.shown = shown;
	if (hub_guest_page.owner != HUB_OWNER_NONE && on_master()) {
		gcb = gst.cb;
		g.owner = hub_guest_page.owner;
		g.reason = shown && !gst.seen ? HUB_ENTER_FIRST : 0;
		gst.seen |= shown;
	}
	/* the page under a guest hears the screen go (silent mode ends its app), not come: it
	 * stays covered */
	if (hub_page.owner != HUB_OWNER_NONE && on_master() && (!shown || gcb == NULL)) {
		cb = hub.cb;
		e.owner = hub_page.owner;
		e.reason = shown && !hub.seen ? HUB_ENTER_FIRST : 0;
		hub.seen |= shown;
	}
	UNLOCK();
	post_event(cb, shown ? HUB_EVT_FOREGROUND_ENTER : HUB_EVT_FOREGROUND_EXIT, &e);
	post_event(gcb, shown ? HUB_EVT_FOREGROUND_ENTER : HUB_EVT_FOREGROUND_EXIT, &g);
}

void hub_screen_enter(void)
{
	screen_shown(true);
}

void hub_screen_leave(void)
{
	screen_shown(false);
}

uint32_t hub_change_count(void)
{
	return hub_page.changes + hub_guest_page.changes;
}
