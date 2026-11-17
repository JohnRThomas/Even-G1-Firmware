/*
 * Hub internals shared by hub.c (pages, API, events, input, screen), hub_sync.c (operations,
 * lens sync) and hub_draw.c (renderer).
 */
#ifndef G1_UI_HUB_HUB_INTERNAL_H_
#define G1_UI_HUB_HUB_INTERNAL_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include "ui/hub/hub.h"

/* image state of a container */
enum hub_img_state {
	HUB_IMG_NONE = 0,
	HUB_IMG_LOADING = 1, /* between hub_image_begin() and hub_image_end(): not drawn */
	HUB_IMG_READY = 2,
	HUB_IMG_RELOADING = 3, /* the same, over a shown image of the same size: drawn */
};

/* one container of a page model */
struct hub_cont {
	uint8_t kind;
	uint8_t id;
	uint16_t flags;
	uint8_t bw; /* border width, colour, radius, padding */
	uint8_t bc;
	uint8_t br;
	uint8_t pad;
	uint8_t item_count;
	uint8_t selected;
	uint8_t list_top; /* list: the G2's scroll_offset, rows the window has moved down */
	uint8_t font;
	uint8_t line_space;
	uint8_t level;  /* text / selected item: grey 1..15 */
	uint8_t item_h; /* list: height of a row */
	int8_t eye_dx;
	uint8_t img_state; /* enum hub_img_state */
	uint8_t name_len;
	char name[HUB_NAME_MAX];
	uint16_t item_w;
	uint16_t img_w;
	uint16_t img_h;
	uint16_t x, y, w, h;
	uint16_t cap; /* bytes of buf */
	uint16_t len; /* bytes used: text, or the items with their NUL separators */
	uint16_t dim; /* text: dimmed characters */
	/* px the content is scrolled up by; a text's may be HUB_SCROLL_END (its end at the box's
	 * bottom) and is limited when drawn */
	int32_t scroll;
	char *buf;    /* in the page block */
	uint8_t *img; /* separate allocation, (img_w + 1) / 2 * img_h bytes */
};

/*
 * A page model: the lens's own page, or the self-test's copy. A page model has a second one
 * for its guest (hub.h, hub_guest_open()): the page of another owner that lies over it, with
 * containers, ids, pools and images of its own; the guest model's own guest is NULL.
 */
struct hub_page {
	uint8_t owner; /* HUB_OWNER_NONE: no page */
	uint8_t n;
	uint32_t flags;
	struct hub_cont *c; /* n containers followed by their buffers: one heap block */
	uint32_t img_bytes;
	uint32_t dirty;   /* bit i: container i changed; HUB_DIRTY_ALL: the whole page */
	uint32_t changes; /* counts applied operations */
	struct hub_page *guest;
};
#define HUB_DIRTY_ALL BIT(31)

/* ---- operations (hub_sync.c) ---- */
enum hub_op {
	/* reset points: accepted whatever came before, they define the whole page */
	HUB_OP_OPEN = 1,  /* id owner, a / b flags low / high; data: n struct hub_rec */
	HUB_OP_CLOSE = 2, /* no page */
	/* sequenced: applied only right after the previous operation */
	HUB_OP_TEXT_SET = 3,    /* data: the text; dim and scroll back to 0 */
	/* b: bytes cut from the end, then a: bytes dropped from the start (dim and scroll move
	 * back with them); data: appended */
	HUB_OP_TEXT_APPEND = 4,
	HUB_OP_DIM = 5,         /* a: characters */
	/* text: a / b the low / high half of the px (int32, or HUB_SCROLL_END); list (snapshots):
	 * a the px, b the rows the window has moved */
	HUB_OP_SCROLL = 6,
	/* a: item count, b: selected; data: NUL-separated items. The window as after single
	 * steps from the first item to the selected one */
	HUB_OP_LIST = 7,
	HUB_OP_SELECT = 8,      /* a: index; the window follows as for single steps to it */
	/* an image: the master's while it loads, sent to the slave when it is complete */
	HUB_OP_IMG_BEGIN = 9,   /* a: width, b: height */
	HUB_OP_IMG_DATA = 10,   /* a: byte offset; data: 4 bpp bytes */
	HUB_OP_IMG_END = 11,
	HUB_OP_LEVEL = 12, /* a: grey level of a text */
	HUB_OP_APPEND = 13, /* data: n struct hub_rec, added after the page's containers */
	HUB_OP_TRIM = 14,   /* a: containers removed from the page's end */
	/*
	 * Or'ed to an operation: it is the guest's, applied to the guest model (OPEN: the
	 * guest's containers, CLOSE: no guest, the others on its containers). Sequenced, also
	 * OPEN and CLOSE. Of the page's own reset points, CLOSE takes the guest away, and OPEN
	 * does when the owner is another one.
	 */
	HUB_OP_GUEST = 0x20,
	/* not sequenced */
	HUB_OP_BEACON = 0x40, /* master, every second with a page: id owner, seq the next one */
	HUB_OP_RESYNC = 0x41, /* slave: please send the whole page */
};

struct hub_op_hdr {
	uint8_t op;
	uint8_t id; /* container id (owner for OPEN and BEACON) */
	uint16_t seq;
	uint16_t a;
	uint16_t b;
} __packed;

/* a container as OPEN carries it (geometry, style and capacities, no content) */
struct hub_rec {
	uint8_t kind;
	uint8_t id;
	uint16_t flags;
	uint8_t bw;
	uint8_t bc;
	uint8_t br;
	uint8_t pad;
	uint8_t font;
	uint8_t line_space;
	uint8_t level;
	uint8_t item_h;
	int8_t eye_dx;
	uint8_t name_len;
	uint16_t item_w;
	uint16_t x, y, w, h;
	uint16_t cap;
	char name[HUB_NAME_MAX];
} __packed;

/* largest data part of one operation (the lens bus carries up to 4400 bytes a message) */
#define HUB_OP_DATA_MAX 4096

extern struct hub_page hub_page; /* this lens's page (hub.c) */
extern struct hub_page hub_guest_page; /* and its guest */
extern struct k_mutex hub_lock;

/* Applies one operation to a page model (HUB_OP_GUEST: to its guest model); 0 or -errno (the
 * model is unchanged on error). */
int hub_apply(struct hub_page *p, const struct hub_op_hdr *h, const uint8_t *data, size_t len);
/* Frees a model's block and images. */
void hub_page_free(struct hub_page *p);
/* Container of a model by id, or NULL. */
struct hub_cont *hub_find(struct hub_page *p, uint8_t id);
/* The model an operation is applied to: the page's, or for HUB_OP_GUEST its guest's. */
struct hub_page *hub_model(struct hub_page *p, uint8_t op);
/* HUB_OP_GUEST if c is a container of this lens's guest, else 0: what its operations carry. */
uint8_t hub_layer(const struct hub_cont *c);
/* Containers drawn on this lens, the page's and then the guest's, by their place in that order
 * (n: hub_page.n + hub_guest_page.n); called with hub_lock held. */
struct hub_cont *hub_nth(int i);
/*
 * Master: applies an operation to the lens's page and has the slave follow: the operation is
 * sent, or what it changed is noted and sent later (hub_sync.c). Called with hub_lock held.
 * Returns hub_apply()'s result.
 */
int hub_emit(struct hub_op_hdr *h, const void *data, size_t len);
/*
 * Master: a text operation (TEXT_SET or TEXT_APPEND, with its a / b) whose text goes in
 * chunks of HUB_OP_DATA_MAX, the further ones as plain appends.
 */
int hub_emit_text(struct hub_op_hdr *h, const char *text, size_t len);
/* Characters (UTF-8 lead bytes) in n bytes of text. */
uint16_t hub_chars(const char *s, size_t n);
/* (Re)starts the once-a-second sync / time-out work. */
void hub_sync_kick(void);
/* the time-out check of the tick (hub.c), called with hub_lock held */
void hub_check_timeout(void);

/* ---- renderer (hub_draw.c) ---- */
/* Line pitch of a text container: its font's line height and its line space. */
int hub_pitch(const struct hub_cont *c);
/* Whole lines a text container shows at once. */
int hub_rows(const struct hub_cont *c);
/*
 * Wraps the len bytes at s, in the style of text container c, into lines of at most `width`
 * pixels (c's own width: hub_wrap_width()). Fills `lines` (up to `max`) with the lines from
 * `first` on, or with the last `max` lines when first < 0 (line n in lines[n % max]). Returns
 * the number of lines of the whole text.
 */
struct hub_line {
	uint16_t start; /* bytes of the text */
	uint16_t end;   /* where the next line starts */
	uint16_t chars; /* characters before start (for the dimmed part) */
	uint16_t width; /* px */
	uint16_t gap;   /* HUB_CF_GAPS: px of space above the line, of all lines before it */
	uint8_t level;  /* HUB_CF_LEVELS: grey level at start */
};
int hub_wrap(const struct hub_cont *c, const char *s, uint16_t len, int width, int first,
	     struct hub_line *lines, int max);
/* The same; *gap gets the px of HUB_CF_GAPS space in the text's height (0 without the flag). */
int hub_wrap_gap(const struct hub_cont *c, const char *s, uint16_t len, int width, int first,
		 struct hub_line *lines, int max, int *gap);
int hub_wrap_width(const struct hub_cont *c);
/* Lines of a text container's text and, scroll_max, the px it can scroll at most (G2 rule). */
int hub_text_lines(const struct hub_cont *c, int *scroll_max);
/* Forgets what the renderer has drawn (the screen closed). */
void hub_draw_reset(void);

/* ---- G2 font metrics (hub_g2_metrics.c) ---- */
/*
 * Advance in px of `code` when `next` follows it (0: nothing) in font `font` (enum hub_font)
 * of a G2, kerning included; 0: a G2 has no glyph for it; -1: not in the tables (the caller
 * uses the G1 font's own width).
 */
#ifdef CONFIG_HUB_G2_METRICS
int hub_g2_advance(uint8_t font, uint16_t code, uint16_t next);
#else
static inline int hub_g2_advance(uint8_t font, uint16_t code, uint16_t next)
{
	return -1;
}
#endif

#endif /* G1_UI_HUB_HUB_INTERNAL_H_ */
