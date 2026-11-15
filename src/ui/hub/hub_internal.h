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
};

/* one container of a page model */
struct hub_cont {
	uint8_t kind;
	uint8_t id;
	uint8_t flags;
	uint8_t bw; /* border width, colour, radius, padding */
	uint8_t bc;
	uint8_t br;
	uint8_t pad;
	uint8_t item_count;
	uint8_t selected;
	uint8_t list_top; /* renderer: first item in the window */
	uint8_t img_w;
	uint8_t img_h;
	uint8_t img_state; /* enum hub_img_state */
	uint8_t name_len;
	char name[HUB_NAME_MAX];
	uint16_t x, y, w, h;
	uint16_t cap; /* bytes of buf */
	uint16_t len; /* bytes used: text, or the items with their NUL separators */
	uint16_t dim; /* text: dimmed characters */
	int16_t scroll; /* text: first line shown or HUB_SCROLL_END */
	char *buf;      /* in the page block */
	uint8_t *img;   /* separate allocation, (img_w + 1) / 2 * img_h bytes */
};

/* a page model: the lens's own page, or the self-test's copy */
struct hub_page {
	uint8_t owner; /* HUB_OWNER_NONE: no page */
	uint8_t n;
	uint32_t flags;
	struct hub_cont *c; /* n containers followed by their buffers: one heap block */
	uint32_t img_bytes;
	uint32_t dirty;   /* bit i: container i changed; HUB_DIRTY_ALL: the whole page */
	uint32_t changes; /* counts applied operations */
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
	HUB_OP_SCROLL = 6,      /* a: line (int16) */
	HUB_OP_LIST = 7,        /* a: item count, b: selected; data: NUL-separated items */
	HUB_OP_SELECT = 8,      /* a: index */
	HUB_OP_IMG_BEGIN = 9,   /* a: width, b: height */
	HUB_OP_IMG_DATA = 10,   /* a: byte offset; data: 4 bpp bytes */
	HUB_OP_IMG_END = 11,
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

/* a container as OPEN carries it (geometry and capacities, no content) */
struct hub_rec {
	uint8_t kind;
	uint8_t id;
	uint8_t flags;
	uint8_t bw;
	uint8_t bc;
	uint8_t br;
	uint8_t pad;
	uint8_t item_count;
	uint8_t selected;
	uint8_t name_len;
	uint16_t x, y, w, h;
	uint16_t cap;
	char name[HUB_NAME_MAX];
} __packed;

/* largest data part of one operation (the lens bus carries up to 4400 bytes a message) */
#define HUB_OP_DATA_MAX 4096

extern struct hub_page hub_page; /* this lens's page (hub.c) */
extern struct k_mutex hub_lock;

/* Applies one operation to a page model; 0 or -errno (the model is unchanged on error). */
int hub_apply(struct hub_page *p, const struct hub_op_hdr *h, const uint8_t *data, size_t len);
/* Frees a model's block and images. */
void hub_page_free(struct hub_page *p);
/* Container of a model by id, or NULL. */
struct hub_cont *hub_find(struct hub_page *p, uint8_t id);
/*
 * Master: applies an operation to the lens's page and sends it to the slave (with the next
 * sequence number). Called with hub_lock held. Returns hub_apply()'s result; nothing is sent
 * when it fails.
 */
int hub_emit(struct hub_op_hdr *h, const void *data, size_t len);
/*
 * Master: a text operation (TEXT_SET or TEXT_APPEND, with its a / b) whose text is sent in
 * chunks of HUB_OP_DATA_MAX, the further ones as plain appends.
 */
int hub_emit_text(struct hub_op_hdr *h, const char *text, size_t len);
void hub_sync_send_image(const struct hub_cont *c);
/* Characters (UTF-8 lead bytes) in n bytes of text. */
uint16_t hub_chars(const char *s, size_t n);
/* (Re)starts the once-a-second sync / time-out work. */
void hub_sync_kick(void);
/* the time-out check of the tick (hub.c), called with hub_lock held */
void hub_check_timeout(void);

/* ---- renderer (hub_draw.c) ---- */
struct hub_rect {
	int16_t x0, y0, x1, y1; /* frame-buffer pixels, x1 / y1 exclusive */
};
/* Frame-buffer rectangle of a container and its content area (inside border and padding). */
void hub_geometry(const struct hub_cont *c, struct hub_rect *outer, struct hub_rect *inner);
/* Lines a text container shows at once. */
int hub_rows(const struct hub_rect *inner);
/*
 * Wraps text into lines of at most `width` pixels. Fills `lines` (up to `max`) with the
 * lines from `first` on, or with the last `max` lines when first < 0. Returns the number of
 * lines of the whole text.
 */
struct hub_line {
	uint16_t start; /* bytes of the text */
	uint16_t end;
	uint16_t chars; /* characters before start (for the dimmed part) */
};
int hub_wrap(const char *s, uint16_t len, int width, int first, struct hub_line *lines, int max);
/* Forgets what the renderer has drawn (the screen closed). */
void hub_draw_reset(void);

#endif /* G1_UI_HUB_HUB_INTERNAL_H_ */
