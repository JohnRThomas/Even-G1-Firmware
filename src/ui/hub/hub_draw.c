/*
 * Hub: the renderer of the hub screen (display thread).
 *
 * The page is drawn into the frame buffer in batch mode and flushed once: the whole canvas
 * when the screen opens or the page was replaced, otherwise the rectangle of each changed
 * container (a container drawn over by a changed one is drawn again too). Text is word
 * wrapped (anywhere in CJK text, by character inside a word longer than a line), drawn line by
 * line with the built-in font functions of gui.c; the canvas transform is described in hub.h.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "drivers/display/panel.h"
#include "drivers/display/panel_fb.h"
#include "drivers/display/jbd_panel_flush.h"
#include "ui/display_thread.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub_internal.h"

#define MAX_ROWS    (HUB_SCREEN_H / HUB_LINE_H + 1)
#define ITEM_INDENT 6 /* text of a list item inside its selection outline */
#define ITEM_RADIUS 4
#define FB_LAST_X   (GUI_SCREEN_WIDTH - 1)
#define FB_LAST_Y   (GUI_FB_ROWS - 1)

static struct {
	bool entered; /* the page was drawn since the screen opened */
	bool blank;   /* the canvas was cleared after the page closed */
} draw;

/* ---- geometry ---- */

static int scale_y(int v)
{
	return v * HUB_SCREEN_H / HUB_CANVAS_H;
}

void hub_geometry(const struct hub_cont *c, struct hub_rect *o, struct hub_rect *in)
{
	int x0 = gui_screen_x_offset(), y0 = gui_screen_y_offset();
	int x = MIN(c->x, HUB_CANVAS_W), y = MIN(c->y, HUB_CANVAS_H);
	int w = MIN(c->w, HUB_CANVAS_W - x);
	int sy = scale_y(y);
	int vpad = c->bw + scale_y(c->pad);
	int sh;

	if (c->kind == HUB_KIND_IMAGE) {
		sh = c->h; /* images are not scaled */
	} else {
		sh = MAX(scale_y(MIN(c->h, HUB_CANVAS_H - y)), HUB_LINE_H + 2 * vpad);
	}
	sh = MIN(sh, HUB_SCREEN_H - sy);
	o->x0 = MIN(x0 + x, GUI_SCREEN_WIDTH);
	o->x1 = MIN(x0 + x + w, GUI_SCREEN_WIDTH);
	o->y0 = MIN(y0 + sy, GUI_FB_ROWS);
	o->y1 = MIN(y0 + sy + sh, GUI_FB_ROWS);
	in->x0 = o->x0 + c->bw + c->pad;
	in->x1 = MAX(o->x1 - c->bw - c->pad, in->x0);
	in->y0 = o->y0 + vpad;
	in->y1 = MAX(o->y1 - vpad, in->y0);
}

int hub_rows(const struct hub_rect *in)
{
	/* a line needs the glyph's 26 rows, the 27th is the gap to the next */
	return (in->y1 - in->y0 + 1) / HUB_LINE_H;
}

/* ---- text ---- */

/* next code point of UTF-8 text (outside the BMP: U+FFFD; a stray byte: '?') */
static uint16_t utf8_next(const char *s, uint16_t len, uint16_t *pos)
{
	uint8_t b = s[(*pos)++];
	uint32_t cp;
	int more;

	if (b < 0x80) {
		return b;
	}
	if ((b & 0xe0) == 0xc0) {
		cp = b & 0x1f;
		more = 1;
	} else if ((b & 0xf0) == 0xe0) {
		cp = b & 0x0f;
		more = 2;
	} else if ((b & 0xf8) == 0xf0) {
		cp = b & 0x07;
		more = 3;
	} else {
		return '?';
	}
	while (more-- > 0 && *pos < len && (s[*pos] & 0xc0) == 0x80) {
		cp = (cp << 6) | (s[(*pos)++] & 0x3f);
	}
	return cp > 0xffff ? 0xfffd : cp;
}

static uint16_t utf8_peek(const char *s, uint16_t len, uint16_t pos)
{
	return pos < len ? utf8_next(s, len, &pos) : 0;
}

static void put_line(struct hub_line *lines, int max, int first, int line, uint16_t start,
		     uint16_t end, uint16_t chars)
{
	struct hub_line *l = NULL;

	if (max <= 0) {
		return;
	}
	if (first < 0) {
		l = &lines[line % max];
	} else if (line >= first && line < first + max) {
		l = &lines[line - first];
	}
	if (l != NULL) {
		*l = (struct hub_line){.start = start, .end = end, .chars = chars};
	}
}

int hub_wrap(const char *s, uint16_t len, int width, int first, struct hub_line *lines, int max)
{
	int line = 0;
	uint16_t start = 0, start_chars = 0; /* the line being filled */
	uint16_t pos = 0, chars = 0;
	int x = 0;
	/* last place this line can be broken: where the next line starts, where this one ends */
	bool brk = false;
	uint16_t brk_next = 0, brk_end = 0, brk_chars = 0;
	int brk_x = 0;

	while (pos < len) {
		uint16_t at = pos, at_chars = chars;
		uint16_t c = utf8_next(s, len, &pos);
		int w;

		chars++;
		if (c == '\n') {
			put_line(lines, max, first, line++, start, at, start_chars);
			start = pos;
			start_chars = chars;
			x = 0;
			brk = false;
			continue;
		}
		w = gui_glyph_advance(c, utf8_peek(s, len, pos));
		if (c == ' ' && x + w > width && at > start) {
			/* a space that does not fit ends the line and is not drawn */
			put_line(lines, max, first, line++, start, at, start_chars);
			start = pos;
			start_chars = chars;
			x = 0;
			brk = false;
			continue;
		}
		while (x + w > width && at > start) {
			if (brk && brk_next > start) { /* at the last space */
				put_line(lines, max, first, line++, start, brk_end, start_chars);
				start = brk_next;
				start_chars = brk_chars;
				x -= brk_x;
			} else { /* inside a word */
				put_line(lines, max, first, line++, start, at, start_chars);
				start = at;
				start_chars = at_chars;
				x = 0;
			}
			brk = false;
		}
		x += w;
		if (c == ' ' || c == '-' || c >= 0x2e80) {
			brk = true;
			brk_next = pos;
			brk_end = c == ' ' ? at : pos;
			brk_chars = chars;
			brk_x = x;
		}
	}
	if (pos > start) {
		put_line(lines, max, first, line++, start, pos, start_chars);
	}
	return line;
}

/* width of a line without its trailing spaces */
static int line_width(const char *s, const struct hub_line *l)
{
	uint16_t pos = l->start, end = l->end;
	int w = 0;

	while (end > pos && (s[end - 1] == ' ' || s[end - 1] == '\r')) {
		end--;
	}
	while (pos < end) {
		uint16_t c = utf8_next(s, end, &pos);

		w += gui_glyph_advance(c, utf8_peek(s, end, pos));
	}
	return w;
}

/* one line of text from x to x1, its first `dim - chars` characters dimmed */
static void draw_line(const char *s, const struct hub_line *l, int x, int y, int x1, uint16_t dim)
{
	uint16_t pos = l->start, chars = l->chars;

	while (pos < l->end) {
		uint16_t c = utf8_next(s, l->end, &pos);

		if (c != '\r' && c != '\n') {
			x += gui_glyph_draw(c, utf8_peek(s, l->end, pos), x, y, x1,
					    chars < dim ? text_grey_level : 0xff);
		}
		chars++;
	}
}

static void draw_text(const struct hub_cont *c, const struct hub_rect *in)
{
	struct hub_line lines[MAX_ROWS];
	int rows = MIN(hub_rows(in), MAX_ROWS);
	int width = in->x1 - in->x0;
	bool tail = (c->flags & HUB_CF_TAIL) || c->scroll == HUB_SCROLL_END;
	uint16_t dim = c->flags & HUB_CF_DIM ? UINT16_MAX : c->dim;
	int total, top;

	if (rows <= 0 || c->len == 0) {
		return;
	}
	if (tail) {
		total = hub_wrap(c->buf, c->len, width, -1, lines, rows);
		top = MAX(0, total - rows);
	} else {
		top = c->scroll;
		total = hub_wrap(c->buf, c->len, width, top, lines, rows);
		if (top > MAX(0, total - rows)) { /* scrolled past the end: the last page */
			top = MAX(0, total - rows);
			hub_wrap(c->buf, c->len, width, top, lines, rows);
		}
	}
	for (int i = 0; i < rows && top + i < total; i++) {
		const struct hub_line *l = tail ? &lines[(top + i) % rows] : &lines[i];
		int x = in->x0;

		if (c->flags & HUB_CF_CENTER) {
			x += MAX(0, (width - line_width(c->buf, l)) / 2);
		}
		draw_line(c->buf, l, x, in->y0 + i * HUB_LINE_H, in->x1, dim);
	}
}

/* one item a line; the window follows the selection, which is outlined */
static void draw_list(struct hub_cont *c, const struct hub_rect *in)
{
	int rows = hub_rows(in);
	const char *item = c->buf;

	if (rows <= 0 || c->item_count == 0) {
		return;
	}
	if (c->selected < c->list_top) {
		c->list_top = c->selected;
	} else if (c->selected >= c->list_top + rows) {
		c->list_top = c->selected - rows + 1;
	}
	for (int i = 0; i < c->item_count; i++) {
		struct hub_line l = {.start = 0, .end = strlen(item)};
		int y = in->y0 + (i - c->list_top) * HUB_LINE_H;

		if (i >= c->list_top && i < c->list_top + rows) {
			draw_line(item, &l, in->x0 + ITEM_INDENT, y, in->x1 - ITEM_INDENT, 0);
			if (i == c->selected) {
				gui_rect_draw(in->x0, y, in->x1 - 1, y + HUB_LINE_H - 1, 1, 15,
					      ITEM_RADIUS);
			}
		}
		item += l.end + 1;
	}
}

static void draw_container(struct hub_cont *c, const struct hub_rect *o, const struct hub_rect *in)
{
	switch (c->kind) {
	case HUB_KIND_TEXT:
		draw_text(c, in);
		break;
	case HUB_KIND_LIST:
		draw_list(c, in);
		break;
	default:
		if (c->img_state == HUB_IMG_READY) {
			gui_4bpp_blit(in->x0, in->y0, c->img_w, c->img_h, c->img, in->x1 - 1,
				      in->y1 - 1);
		}
		break;
	}
	/* last: a glyph's bytes may reach into the border's column */
	if (c->bw) {
		gui_rect_draw(o->x0, o->y0, o->x1 - 1, o->y1 - 1, c->bw, c->bc, c->br);
	}
}

static bool overlap(const struct hub_rect *a, const struct hub_rect *b)
{
	return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

static void clear(const struct hub_rect *r)
{
	if (r->x1 > r->x0 && r->y1 > r->y0) {
		clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0, r->x0, r->y0, r->x1 - 1,
			      r->y1 - 1);
	}
}

static void flush(const struct hub_rect *r)
{
	struct jbd_panel_context *p = &get_dashboard_state()->panel;

	if (r->x1 > r->x0 && r->y1 > r->y0) {
		reflash_fb_data_to_lcd(p->current_row, p->current_column, r->x0, r->y0, r->x1 - 1,
				       r->y1 - 1);
	}
}

static void hub_draw(bool full)
{
	static const struct hub_rect screen = {0, 0, GUI_SCREEN_WIDTH, GUI_FB_ROWS};
	struct hub_rect o[HUB_MAX_CONTAINERS], in[HUB_MAX_CONTAINERS];
	bool immediate = gui_flags_get() & GUI_FLAG_NOTIFICATION_SHOWING;
	uint32_t dirty, redraw = 0;
	int n;

	k_mutex_lock(&hub_lock, K_FOREVER);
	dirty = hub_page.dirty;
	hub_page.dirty = 0;
	if (!draw.entered || full) {
		dirty |= HUB_DIRTY_ALL;
	}
	if (hub_page.owner == HUB_OWNER_NONE) {
		/* closed while on the panel: blank until the screen goes */
		if (!draw.blank) {
			clear(&screen);
			flush(&screen);
			draw.blank = true;
		}
		k_mutex_unlock(&hub_lock);
		return;
	}
	n = hub_page.n;
	if (dirty == 0) {
		k_mutex_unlock(&hub_lock);
		return;
	}
	clear_showing_notification_on_gui();
	for (int i = 0; i < n; i++) {
		hub_geometry(&hub_page.c[i], &o[i], &in[i]);
	}
	if (dirty & HUB_DIRTY_ALL) {
		clear(&screen);
		redraw = BIT_MASK(n);
	} else {
		for (int i = 0; i < n; i++) {
			if (!(dirty & BIT(i))) {
				continue;
			}
			clear(&o[i]);
			for (int j = 0; j < n; j++) {
				if (overlap(&o[i], &o[j])) {
					redraw |= BIT(j);
				}
			}
		}
	}
	for (int i = 0; i < n; i++) {
		if (redraw & BIT(i)) {
			draw_container(&hub_page.c[i], &o[i], &in[i]);
		}
	}
	if (dirty & HUB_DIRTY_ALL) {
		flush(&screen);
	} else {
		for (int i = 0; i < n; i++) {
			if (dirty & BIT(i)) {
				flush(&o[i]);
			}
		}
	}
	draw.entered = true;
	draw.blank = false;
	if (immediate) {
		set_showing_notification_on_gui();
	}
	k_mutex_unlock(&hub_lock);
}

bool hub_draw_pending(void)
{
	return hub_page.owner != HUB_OWNER_NONE && !draw.entered;
}

void hub_draw_reset(void)
{
	draw.entered = false;
	draw.blank = false;
}

int ui_hub_task(void *panel, void *ctx, int event)
{
	struct jbd_panel_context *p = panel;

	set_frame_buffer(p->panel_buffer);
	switch (event) {
	case DISP_UI_ENTER:
	case DISP_UI_REFRESH:
		hub_draw(false);
		break;
	case DISP_UI_POWER_ON:
		hub_draw(true);
		break;
	case DISP_UI_EXIT:
		hub_draw_reset();
		gui_screen_clear();
		break;
	default:
		break;
	}
	return 0;
}
