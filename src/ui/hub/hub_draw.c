/*
 * Hub: the renderer of the hub screen (display thread).
 *
 * The page is drawn into the frame buffer and flushed: the whole canvas when the screen opens
 * or the page was replaced, otherwise the box of each changed container, in which every
 * container that reaches into it is drawn again, in the page's order, and then the guest's
 * containers over them (hub_guest_open()). What a container looks
 * like is the G2's EvenHub renderer (hub.h); the functions here name the G2 firmware 2.3.0.24
 * function or the LVGL 9.3 rule they follow.
 */
#include <limits.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "system/logging.h"
#include "drivers/display/panel.h"
#include "drivers/display/panel_fb.h"
#include "drivers/display/jbd_panel_flush.h"
#include "ui/display_thread.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub_internal.h"
#include "ui/screens/dashboard_g2.h"

/* lines that reach into a box of the canvas's height, the cut ones at both ends included */
#define MAX_LINES   (HUB_CANVAS_H / HUB_LINE_H + 2)
#define GLYPH_H     26 /* rows of a cell of the G1 text font */
#define ITEM_PAD    12 /* the G2's list item: its text's distance from the item's sides */
#define ITEM_RADIUS 10 /* and the radius of its outline */
/* the G2's scroll bar: LVGL's default theme (6 px from the box, at least 8 long), 4 wide,
 * its grey 0x9e9e9e at 40 %: grey 3 on black (the emulator's frames of the legal page and of
 * the Even AI dialogs; the theme's brighter bar is for a scroll by a pointer only) */
#define SB_PAD      6
#define SB_W        4
#define SB_MIN      8
#define SB_LEVEL    9
#define SB_ALPHA    5
#define OPAQUE      15

struct hub_rect {
	int16_t x0, y0, x1, y1; /* frame-buffer pixels, x1 / y1 exclusive */
};

static struct {
	bool entered; /* the page was drawn since the screen opened */
	bool blank;   /* the canvas was cleared after the page closed */
	/* what is drawn lies under a HUB_CF_DIM_UNDER container: at half its grey levels */
	bool half;
	uint32_t backdrop; /* dashboard_backdrop_now() of the dashboard drawn behind the page */
	uint8_t **fb;
	struct hub_rect clip; /* the frame-buffer pixels that may change */
} draw;

/*
 * The G2's text styles: the line height, and the row of a line at which the cell of a G1 glyph
 * starts: its baseline is its row 21, a G2 line's is 22 (BG27) or 23 (FG29) below its top.
 */
static const struct {
	uint8_t line_h;
	uint8_t cell_y;
} fonts[] = {
	[HUB_FONT_BG27] = {27, 1},
	[HUB_FONT_FG29] = {29, 2},
};

/* the frame buffer's rows are the canvas's (hub.h) */
BUILD_ASSERT(HUB_CANVAS_H == PANEL_FB_ROWS);

/* ---- pixels ---- */

/* grey g with coverage a (0..OPAQUE) over a pixel */
static void px(int x, int y, unsigned int g, unsigned int a)
{
	unsigned int old;
	uint8_t *p;

	if (x < draw.clip.x0 || x >= draw.clip.x1 || y < draw.clip.y0 || y >= draw.clip.y1) {
		return;
	}
	if (draw.half) {
		g >>= 1;
	}
	p = &draw.fb[y][x >> 1];
	old = x & 1 ? *p & 0x0f : *p >> 4;
	g = (old * (OPAQUE - a) + g * a + 7) / 15;
	*p = x & 1 ? (*p & 0xf0) | g : (*p & 0x0f) | (g << 4);
}

static void intersect(struct hub_rect *r, const struct hub_rect *with)
{
	r->x0 = MAX(r->x0, with->x0);
	r->y0 = MAX(r->y0, with->y0);
	r->x1 = MAX(MIN(r->x1, with->x1), r->x0);
	r->y1 = MAX(MIN(r->y1, with->y1), r->y0);
}

static bool empty(const struct hub_rect *r)
{
	return r->x1 <= r->x0 || r->y1 <= r->y0;
}

/* blackens a rectangle of the canvas, to the pixel */
static void clear(const struct hub_rect *r)
{
	int x0 = (r->x0 + 1) & ~1, x1 = r->x1 & ~1;

	draw.clip = *r;
	for (int y = r->y0; y < r->y1; y++) {
		px(r->x0, y, 0, OPAQUE);
		px(r->x1 - 1, y, 0, OPAQUE);
		if (x1 > x0) {
			memset(&draw.fb[y][x0 / 2], 0, (x1 - x0) / 2);
		}
	}
}

/*
 * Sends rows of the frame buffer to the panel. reflash_fb_data_to_lcd() sends the bytes from
 * that of x_start up to, not including, that of x_end, and then one black pixel (the panel's
 * dummy clocks): the rows are sent up to the canvas's right edge, so that this pixel falls
 * beside the canvas and not on what is right of the rectangle.
 */
static void flush(const struct hub_rect *r)
{
	struct jbd_panel_context *p = &get_dashboard_state()->panel;

	reflash_fb_data_to_lcd(p->current_row, p->current_column, r->x0 & ~1, r->y0,
			       gui_screen_x_offset() + HUB_CANVAS_W + 1, r->y1 - 1);
}

/* the square root of v, rounded down */
static int isqrt(uint32_t v)
{
	uint32_t root = 0;

	for (uint32_t bit = 1u << 30; bit != 0; bit >>= 2) {
		if (v >= root + bit) {
			v -= root + bit;
			root = (root >> 1) + bit;
		} else {
			root >>= 1;
		}
	}
	return (int)root;
}

/*
 * One-pixel outline, quarter circles of radius r in the corners; x1 / y1 inclusive. The
 * corners are anti-aliased as a G2's (LVGL's arcs): a pixel of the corner's r x r square is
 * covered by as much of the ring between r - 1 and r around the corner's centre as its own
 * centre's distance says (the ring taken 1/16 px smaller, which fits best). Measured against
 * frames of the firmware 2.3.2.14 this is right to two grey levels for the radii its pages use
 * (4, 6 and 10).
 */
static void outline(int x0, int y0, int x1, int y1, uint8_t grey, int r)
{
	r = MIN(r, MIN(x1 - x0, y1 - y0) / 2);
	for (int i = x0 + r; i <= x1 - r; i++) {
		px(i, y0, grey, OPAQUE);
		px(i, y1, grey, OPAQUE);
	}
	for (int i = y0 + r; i <= y1 - r; i++) {
		px(x0, i, grey, OPAQUE);
		px(x1, i, grey, OPAQUE);
	}
	for (int i = 0; i < r; i++) {
		for (int k = 0; k < r; k++) {
			/* in 1/16 px */
			int dx = 16 * (r - k) - 8, dy = 16 * (r - i) - 8;
			int d = isqrt((uint32_t)(dx * dx + dy * dy));
			int a = CLAMP(16 * r + 7 - d, 0, 16) - CLAMP(16 * r - 9 - d, 0, 16);

			a = (a * OPAQUE + 8) / 16;
			if (a != 0) {
				px(x0 + k, y0 + i, grey, a);
				px(x1 - k, y0 + i, grey, a);
				px(x0 + k, y1 - i, grey, a);
				px(x1 - k, y1 - i, grey, a);
			}
		}
	}
}

/* ---- text layout ---- */

/* next code point of UTF-8 text (outside the BMP: 0, no glyph; a stray byte: '?') */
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
	return cp > 0xffff ? 0 : cp;
}

static uint16_t utf8_peek(const char *s, uint16_t len, uint16_t pos)
{
	return pos < len ? utf8_next(s, len, &pos) : 0;
}

/*
 * Pixels from a glyph to the next one: the G2 font's advance with its kerning, or the G1
 * glyph's own width where the G2 tables have none; 0: no glyph (nothing is drawn, as on a G2).
 * A tab is two spaces (LVGL's lv_font_get_glyph_dsc).
 */
static int advance(const struct hub_cont *c, uint16_t code, uint16_t next)
{
	int tab = code == '\t' ? hub_g2_advance(c->font, ' ', 0) : 0;
	int w;

	if (code == '\t') {
		code = ' ';
	}
	w = hub_g2_advance(c->font, code, next);
	return w >= 0 ? w + MAX(tab, 0) : gui_glyph_advance(code, next) * (tab ? 2 : 1);
}

/* LVGL's break characters (lv_text_is_break_char, 0x492ca4) */
static bool is_break(uint16_t c)
{
	return c != 0 && c < 0x80 && strchr(" ,.;:-_)]}", c) != NULL;
}

/* characters that are each a word of their own: CJK (lv_text_is_a_word, 0x492cd0) */
static bool is_cjk(uint16_t c)
{
	static const uint16_t ranges[][2] = {
		{0x2e80, 0x2eff}, {0x3000, 0x30ff}, {0x31c0, 0x31ef}, {0x4e00, 0x9fff},
		{0xfe10, 0xfe1f}, {0xfe30, 0xfe4f}, {0xff01, 0xff5e},
	};

	for (int i = 0; i < ARRAY_SIZE(ranges); i++) {
		if (c >= ranges[i][0] && c <= ranges[i][1]) {
			return true;
		}
	}
	return false;
}

/*
 * The next word of a line that has max_w px left (lv_text_get_next_word, 0x492e98): the bytes
 * it takes, with its width in *word_w, or 0 when it does not fit. A word ends before a break
 * character or a line end, which is a word of its own, and fits only together with the
 * kerning towards it. `first`: the line's first word, which is cut at the character that does
 * not fit instead (LV_TEXT_FLAG_BREAK_ALL).
 */
static uint16_t next_word(const struct hub_cont *c, const char *s, uint16_t len, uint16_t pos,
			  int max_w, bool first, int *word_w)
{
	uint16_t i = pos, i_next = pos, brk = UINT16_MAX;
	uint16_t letter = 0, next = 0;
	int cur = 0, letters = 0;

	*word_w = 0;
	while (i < len) {
		i_next = i;
		letter = utf8_next(s, len, &i_next);
		next = utf8_peek(s, len, i_next);
		letters++;
		cur += advance(c, letter, next);
		if (brk == UINT16_MAX && cur > max_w) {
			brk = i;
			if (first) {
				break;
			}
		}
		if (letter == '\n' || letter == '\r' || is_break(letter)) {
			if (i == pos && brk == UINT16_MAX) {
				*word_w = cur;
			}
			letters--;
			break;
		}
		if (is_cjk(next) || is_cjk(letter)) {
			*word_w = cur;
			i = i_next;
			break;
		}
		if (brk == UINT16_MAX) {
			*word_w = cur;
		}
		i = i_next;
	}
	if (brk == UINT16_MAX) {
		if (letters == 0 || (letter == '\r' && next == '\n')) {
			i = i_next;
		}
		return i - pos;
	}
	if (first) {
		return brk - pos;
	}
	*word_w = 0;
	return 0;
}

/* where the line after the one at s[pos] starts (lv_text_get_next_line, 0x492ffc) */
static uint16_t next_line(const struct hub_cont *c, const char *s, uint16_t len, uint16_t pos,
			  int max_w, int *line_w)
{
	uint16_t i = pos, n;
	int w;

	*line_w = 0;
	if (c->flags & HUB_CF_NOWRAP) {
		max_w = INT_MAX;
	}
	while (i < len && max_w > 0) {
		n = next_word(c, s, len, i, max_w, i == pos, &w);
		max_w -= w;
		*line_w += w;
		if (n == 0) {
			break;
		}
		i += n;
		if (s[pos] == '\n' || s[pos] == '\r') {
			break;
		}
		if (i < len && (s[i] == '\n' || s[i] == '\r')) {
			i++;
			break;
		}
	}
	if (i == pos) { /* a line holds at least a character */
		*line_w = advance(c, utf8_next(s, len, &i), 0);
	}
	return i;
}

int hub_wrap_gap(const struct hub_cont *c, const char *s, uint16_t len, int width, int first,
		 struct hub_line *lines, int max, int *gap)
{
	uint16_t pos = 0, chars = 0;
	uint8_t level = c->level;
	int n = 0, above = 0, below = 0;

	while (pos < len) {
		struct hub_line *l = NULL;
		int w;
		uint16_t end = next_line(c, s, len, pos, width, &w);

		if (max > 0 && first < 0) {
			l = &lines[n % max];
		} else if (n >= first && n < first + max) {
			l = &lines[n - first];
		}
		if (l != NULL) {
			*l = (struct hub_line){.start = pos,
					       .end = end,
					       .chars = chars,
					       .width = w,
					       .gap = above,
					       .level = level};
		}
		below = 0;
		for (; pos < end; pos++) {
			uint8_t b = s[pos];

			chars += (b & 0xc0) != 0x80;
			if ((c->flags & HUB_CF_LEVELS) && b >= 0x10 && b < 0x20) {
				level = b - 0x10;
			}
			if ((c->flags & HUB_CF_GAPS) && b >= 1 && b <= 8) {
				below += 2 * b;
			}
		}
		/* the space below a line is above the next one */
		above += below;
		n++;
	}
	if (gap != NULL) {
		/* none below the last line, unless a line end makes it the last but one */
		*gap = len && (s[len - 1] == '\n' || s[len - 1] == '\r') ? above : above - below;
	}
	return n;
}

int hub_wrap(const struct hub_cont *c, const char *s, uint16_t len, int width, int first,
	     struct hub_line *lines, int max)
{
	return hub_wrap_gap(c, s, len, width, first, lines, max, NULL);
}

int hub_pitch(const struct hub_cont *c)
{
	return fonts[c->font].line_h + c->line_space;
}

int hub_wrap_width(const struct hub_cont *c)
{
	if (c->kind == HUB_KIND_TEXT && c->item_w != 0) {
		return c->item_w;
	}
	return MAX(c->w - 2 * c->pad, 1);
}

int hub_rows(const struct hub_cont *c)
{
	return MAX((c->h - 2 * (c->bw + c->pad) + c->line_space) / hub_pitch(c), 1);
}

/*
 * Height of a text of `lines` lines as an LVGL label has it (lv_text_get_size): a line more
 * after a final line end, one line for an empty text, no line space after the last.
 */
static int text_height(const struct hub_cont *c, int lines, int gap)
{
	if (c->len && (c->buf[c->len - 1] == '\n' || c->buf[c->len - 1] == '\r')) {
		lines++;
	}
	return MAX(lines, 1) * hub_pitch(c) - c->line_space + gap;
}

/* px a text of `lines` lines can be scrolled: until its end is at the box's inner bottom */
static int max_scroll(const struct hub_cont *c, int lines, int gap)
{
	return MAX(text_height(c, lines, gap) - (c->h - 2 * (c->bw + c->pad)), 0);
}

int hub_text_lines(const struct hub_cont *c, int *scroll_max)
{
	int gap;
	int lines = hub_wrap_gap(c, c->buf, c->len, hub_wrap_width(c), 0, NULL, 0, &gap);

	if (scroll_max != NULL) {
		*scroll_max = max_scroll(c, lines, gap);
	}
	return lines;
}

/* ---- containers ---- */

/*
 * The box of a container in frame-buffer pixels; text_h: the height of its text, which a
 * HUB_CF_BOTTOM container shrinks to, its bottom edge staying.
 */
static void box_of(const struct hub_cont *c, int text_h, struct hub_rect *b)
{
	int h = c->h;

	if (c->flags & HUB_CF_BOTTOM) {
		h = MIN(h, text_h + 2 * (c->bw + c->pad));
	}
	b->x0 = gui_screen_x_offset() + c->x;
	if (get_dashboard_state()->is_master == 2) {
		b->x0 += c->eye_dx;
	}
	b->x1 = b->x0 + c->w;
	b->y1 = c->y + c->h;
	b->y0 = b->y1 - h;
}

/*
 * The G1 glyph of a code point that advances by adv px. A Latin glyph starts at the pen, as a
 * G2's; a CJK cell is centred in its advance, and one that is wider than the G2's advance (a
 * Hangul syllable: 24 px for 18) is drawn at 3 / 4 of its size, which is the G2 glyph's: of 4
 * columns one is left out (its vertical strokes are 2 px wide), of 4 rows two are merged (the
 * horizontal ones are 1 px high).
 */
static void draw_glyph(uint16_t code, int x, int y, uint8_t level, int adv)
{
	const uint8_t *data;
	int w = 0, h = 0;
	int num = 4;

	if (resource_manger_get(0, code, &w, &h, &data, NULL) < 0) {
		return;
	}
	if (code >= 0x2e80) {
		if (w > adv) {
			num = 3;
			y += 4;
		}
		x += (adv - w * num / 4) / 2;
	}
	for (int r = 0; r < GLYPH_H; r++) {
		for (int i = 0; i < w * num / 4; i++) {
			int col = i * 4 / num;
			uint8_t b = data[r * (w / 2) + col / 2];

			b = col & 1 ? b & 0x0f : b >> 4;
			if (b) {
				px(x + i, y + r * num / 4, level, b);
			}
		}
	}
}

/*
 * One line of text from x on, its first `dim - chars` characters dimmed. dots_x >= 0: the
 * line is the last one shown of a text that goes on: three dots replace it from the character
 * on that reaches into their width before dots_x, or its last character (LVGL's
 * LV_LABEL_LONG_DOT, lv_label_refr_text).
 */
static void draw_line(const struct hub_cont *c, const char *s, const struct hub_line *l, int x,
		      int y, uint16_t dim, int dots_x)
{
	uint16_t pos = l->start, chars = l->chars;
	uint8_t level = l->level;
	int dot_w = advance(c, '.', '.');

	while (pos < l->end) {
		uint16_t code = utf8_next(s, l->end, &pos);
		int w = advance(c, code, utf8_peek(s, l->end, pos));

		if ((c->flags & HUB_CF_LEVELS) && code >= 0x10 && code < 0x20) {
			level = code - 0x10;
		}
		if (dots_x >= 0 && (x + w > dots_x - 3 * dot_w || pos == l->end)) {
			for (int i = 0; i < 3; i++) {
				draw_glyph('.', x + i * dot_w, y, level, dot_w);
			}
			return;
		}
		if (w > 0 && code >= 0x20) {
			draw_glyph(code, x, y, chars < dim ? HUB_LEVEL_DIM : level, w);
		}
		x += w;
		chars++;
	}
}

/*
 * The scroll bar of a box whose content is scrolled by `scroll` of `max` px, as LVGL places it
 * (lv_obj_get_scrollbar_area); its ends are rounded.
 */
static void draw_scrollbar(const struct hub_rect *b, int scroll, int max)
{
	int h = b->y1 - b->y0;
	int track = h - 2 * SB_PAD;
	int len = MAX(track * h / (h + max), SB_MIN);
	int rem = track - len;
	int y = b->y0 + SB_PAD + rem - rem * (max - MIN(scroll, max)) / max;
	int x = b->x1 - SB_PAD - SB_W;

	for (int r = 0; r < len; r++) {
		int end = r == 0 || r == len - 1;

		for (int i = end; i < SB_W - end; i++) {
			px(x + i, y + r, SB_LEVEL, SB_ALPHA);
		}
	}
}

/* a text container (common_text_create, 0x4f4c0a); *box becomes the box it takes */
static void draw_text(const struct hub_cont *c, struct hub_rect *box)
{
	struct hub_line lines[MAX_LINES] = {0};
	int pitch = hub_pitch(c), inset = c->bw + c->pad, width = hub_wrap_width(c);
	bool tail = (c->flags & HUB_CF_TAIL) || c->scroll == HUB_SCROLL_END;
	uint16_t dim = c->flags & HUB_CF_DIM ? UINT16_MAX : c->dim;
	int scroll = tail ? 0 : c->scroll;
	int rows = c->flags & HUB_CF_DOTS ? hub_rows(c) : INT_MAX;
	int total, limit, first, most, gap = 0;

	if (c->flags & HUB_CF_GAPS) {
		/* lines stand lower by the space above them: the first one shown is at most
		 * that much earlier */
		hub_wrap_gap(c, c->buf, c->len, width, 0, NULL, 0, &gap);
	}
	for (;;) {
		first = tail ? -1 : MAX(scroll - inset - gap, 0) / pitch;
		total = hub_wrap_gap(c, c->buf, c->len, width, first, lines, MAX_LINES, &gap);
		most = max_scroll(c, total, gap);
		/* hub_scroll() may put any line at the top, the last one at most */
		limit = MAX(most, (total - 1) * pitch);
		if (tail || scroll <= limit) {
			break;
		}
		scroll = limit;
	}
	if (tail) {
		scroll = most;
		first = MAX(total - MAX_LINES, 0);
	}
	box_of(c, text_height(c, total, gap), box);
	draw.clip.y0 = MAX(draw.clip.y0, box->y0);
	for (int i = first; i < MIN(MIN(total, rows), first + MAX_LINES); i++) {
		const struct hub_line *l = &lines[tail ? i % MAX_LINES : i - first];
		int y = box->y0 + inset - scroll + i * pitch + l->gap;
		int x = box->x0 + inset;

		if (c->flags & HUB_CF_CENTER) {
			x += (width - l->width) / 2;
		} else if (c->flags & HUB_CF_RIGHT) {
			x += width - l->width;
		}
		if (y + pitch <= draw.clip.y0 || y >= draw.clip.y1) {
			continue;
		}
		if (i == rows - 1 && total > rows) {
			/* the last line shown of a text that goes on: LVGL fills it with the
			 * characters that follow, past the word it was wrapped at, up to the
			 * dots ("... lazy dog. The qui...") */
			struct hub_line last = *l;

			while (last.end > last.start && last.end < c->len &&
			       c->buf[last.end] != '\n' && c->buf[last.end - 1] != '\n') {
				last.end++;
			}
			draw_line(c, c->buf, &last, x, y + fonts[c->font].cell_y, dim,
				  box->x0 + inset + width);
		} else {
			draw_line(c, c->buf, l, x, y + fonts[c->font].cell_y, dim, -1);
		}
	}
	if ((c->flags & HUB_CF_SCROLLBAR) && most > 0) {
		draw_scrollbar(box, scroll, most);
	}
}

/* a list container (common_list_create 0x4f3284; styles of the items 0x4f2b32) */
static void draw_list(const struct hub_cont *c, const struct hub_rect *box)
{
	int n = c->item_count, vh = c->h - 2 * c->pad;
	int max_w = MAX((c->item_w ? c->item_w : c->w) - 2 * ITEM_PAD, 1);
	int x = box->x0 + c->bw + c->pad;
	/* all items fit: they are centred in the height (0x4f2a7e) */
	int y = box->y0 + c->bw + c->pad - c->scroll + MAX(vh - n * c->item_h, 0) / 2;
	const char *item = c->buf;

	for (int i = 0; i < n; i++, y += c->item_h) {
		struct hub_line l = {0};
		uint16_t len = strlen(item);
		bool sel = i == c->selected;
		int lines, w;

		if (y + c->item_h > draw.clip.y0 && y < draw.clip.y1) {
			lines = hub_wrap(c, item, len, max_w, 0, &l, 1);
			l.level = sel ? c->level : HUB_LEVEL_DIM;
			draw_line(c, item, &l, x + ITEM_PAD,
				  y + (c->item_h - fonts[c->font].line_h) / 2 +
					  fonts[c->font].cell_y,
				  0, lines > 1 ? x + ITEM_PAD + max_w : -1);
			if (sel && (c->flags & HUB_CF_SEL_BORDER)) {
				w = c->item_w ? c->item_w
					      : (lines > 1 ? max_w : l.width) + 2 * ITEM_PAD;
				outline(x, y, x + w - 1, y + c->item_h - 1, 15, ITEM_RADIUS);
			}
		}
		item += len + 1;
	}
}

static void draw_image(const struct hub_cont *c, const struct hub_rect *box)
{
	int stride = (c->img_w + 1) / 2;
	int x = box->x0 + c->bw + c->pad, y = box->y0 + c->bw + c->pad;

	for (int r = 0; r < c->img_h; r++) {
		for (int i = 0; i < c->img_w; i++) {
			uint8_t b = c->img[r * stride + i / 2];

			px(x + i, y + r, i & 1 ? b & 0x0f : b >> 4, OPAQUE);
		}
	}
}

/* draws what of a container is inside `region` */
/*
 * The box an opaque container hides what is under it with: the box it is drawn in, which for a
 * text that grows from the bottom (HUB_CF_BOTTOM) is only as high as its text, so that what is
 * behind the page shows above it (Even AI's dialog box over the dashboard).
 */
static void opaque_box(const struct hub_cont *c, struct hub_rect *b)
{
	int lines, gap = 0;

	if (c->kind != HUB_KIND_TEXT || !(c->flags & HUB_CF_BOTTOM)) {
		box_of(c, INT16_MAX, b);
		return;
	}
	lines = hub_wrap_gap(c, c->buf, c->len, hub_wrap_width(c), 0, NULL, 0, &gap);
	box_of(c, text_height(c, lines, gap), b);
}

static void draw_container(const struct hub_cont *c, const struct hub_rect *region)
{
	struct hub_rect box;

	box_of(c, INT16_MAX, &box);
	draw.clip = box;
	intersect(&draw.clip, region);
	if (empty(&draw.clip)) {
		return;
	}
	if (c->flags & HUB_CF_OPAQUE) {
		struct hub_rect hide;

		opaque_box(c, &hide);
		intersect(&hide, &draw.clip);
		if (!empty(&hide)) {
			clear(&hide);
		}
	}
	switch (c->kind) {
	case HUB_KIND_TEXT:
		draw_text(c, &box);
		break;
	case HUB_KIND_LIST:
		draw_list(c, &box);
		break;
	default:
		if (c->img_state >= HUB_IMG_READY) {
			draw_image(c, &box);
		}
		break;
	}
	/* the border is inside the box, over the content (LVGL: border_post) */
	for (int t = 0; t < c->bw; t++) {
		outline(box.x0 + t, box.y0 + t, box.x1 - 1 - t, box.y1 - 1 - t, c->bc,
			MAX(c->br - t, 0));
	}
}

/* a region that an opaque container covers whole shows nothing of what is under the page */
static bool covered(const struct hub_rect *region, int n)
{
	struct hub_rect box;

	for (int j = 0; j < n; j++) {
		if (hub_nth(j)->flags & HUB_CF_OPAQUE) {
			opaque_box(hub_nth(j), &box);
			if (box.x0 <= region->x0 && box.y0 <= region->y0 && box.x1 >= region->x1 &&
			    box.y1 >= region->y1) {
				return true;
			}
		}
	}
	return false;
}

/* the open page lies over the dashboard, which shows behind it */
static bool has_backdrop(void)
{
	return hub_page.owner != HUB_OWNER_NONE && hub_over_dashboard();
}

static void hub_draw(bool full)
{
	struct hub_rect canvas = {.y1 = HUB_CANVAS_H};
	struct hub_rect region;
	bool immediate = gui_flags_get() & GUI_FLAG_NOTIFICATION_SHOWING;
	bool backdrop;
	uint32_t dirty, guest, now = 0;
	int veil = -1, n;

	canvas.x0 = gui_screen_x_offset();
	canvas.x1 = MIN(canvas.x0 + HUB_CANVAS_W, GUI_SCREEN_WIDTH);
	do {
		/* what the dashboard behind the page shows now is read without the hub's lock:
		 * the widgets' data have locks of their own */
		backdrop = has_backdrop();
		if (backdrop) {
			now = dashboard_backdrop_now();
		}
		k_mutex_lock(&hub_lock, K_FOREVER);
		if (backdrop == has_backdrop()) {
			break;
		}
		k_mutex_unlock(&hub_lock);
	} while (true);
	draw.fb = get_dashboard_state()->panel.panel_buffer;
	dirty = hub_page.dirty;
	guest = hub_guest_page.dirty;
	hub_page.dirty = 0;
	hub_guest_page.dirty = 0;
	if (!draw.entered || full || (backdrop && now != draw.backdrop) ||
	    (guest & HUB_DIRTY_ALL)) {
		/* (the dashboard behind the page changed: the minute, its data; the guest came,
		 * went or was rebuilt) */
		dirty |= HUB_DIRTY_ALL;
	}
	if (hub_page.owner == HUB_OWNER_NONE) {
		/* closed while on the panel: blank until the screen goes */
		if (!draw.blank) {
			clear(&canvas);
			flush(&canvas);
			draw.blank = true;
		}
		k_mutex_unlock(&hub_lock);
		return;
	}
	if (dirty == 0 && guest == 0) {
		k_mutex_unlock(&hub_lock);
		return;
	}
	clear_showing_notification_on_gui();
	/* the page's containers and then the guest's: hub_nth() */
	n = hub_page.n + hub_guest_page.n;
	for (int j = 0; j < n; j++) {
		if (hub_nth(j)->flags & HUB_CF_DIM_UNDER) {
			veil = j;
		}
	}
	/* the canvas, or the box of each changed container: cleared, then everything in it */
	for (int i = dirty & HUB_DIRTY_ALL ? -1 : 0; i < n; i++) {
		region = canvas;
		if (i >= 0) {
			if (dirty & HUB_DIRTY_ALL ||
			    !(i < hub_page.n ? dirty & BIT(i) : guest & BIT(i - hub_page.n))) {
				continue;
			}
			box_of(hub_nth(i), INT16_MAX, &region);
			intersect(&region, &canvas);
		}
		if (empty(&region)) {
			continue;
		}
		clear(&region);
		if (backdrop && !covered(&region, n)) {
			dashboard_backdrop_draw(region.x0 - canvas.x0, region.y0,
						region.x1 - 1 - canvas.x0, region.y1 - 1,
						veil >= 0);
		}
		for (int j = 0; j < n; j++) {
			draw.half = j < veil;
			draw_container(hub_nth(j), &region);
		}
		draw.half = false;
		flush(&region);
	}
	draw.backdrop = now;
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
