/*
 * The dashboard's main page as a G2 draws it, on the whole 576 x 288 canvas (firmware 2.3.0.24:
 * dashboard init 0x501444, watch face layout 1 0x5d4a0c, the widget tiles 0x5043b8, 0x505ba0,
 * 0x5080d8, 0x510a20, 0x5138bc; ai_helpers/fw2/g2fw/notes/pages_part_watchfaces.md and
 * pages_part_widgets.md):
 *
 *   the date at the top left, the glasses battery at the right end of the 200-px watch face; the
 *   clock, hour above minute, in big dot-matrix digits; the weather at the bottom left and the
 *   unread count at the bottom right (the Bluetooth-off icon instead while the phone is away);
 *   the tile dots; the widget of the tile in front on the right, in a frame of 352 x 288 (1 px,
 *   radius 6), laid out as the G2 lays out that widget's tile. Without a widget the watch face
 *   stands in the middle.
 *
 * Drawn with the G1's own fonts and icons, at the G2's places: what still differs from a real G2
 * is listed in REAL-G2-DIFFERENCES.md. A pass draws only when something it shows has changed (a
 * signature of all of it): the screen task asks every display tick.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/crc.h>
#include "main.h"
#include "comm/ble/ble_link.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "comm/g2/svc_lists.h"
#include "drivers/display/jbd_panel_flush.h"
#include "drivers/display/panel_fb.h"
#include "services/notifications/notify.h"
#include "system/clock.h"
#include "ui/display_thread.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/screens/dashboard.h"
#include "util/date.h"

/* the G2's places (canvas pixels) */
#define FACE_W    200 /* the watch face */
#define TILE_X0   224
#define TILE_W    352
#define BOX_X     (TILE_X0 + 21) /* a widget's content: (tile + 21, 17), 315 x 256 */
#define BOX_Y     17
#define BOX_W     315
#define BOX_H     256
#define DIGIT_X   42
#define HOUR_Y    70
#define MIN_Y     156
#define DOTS_X    208
#define ROW_H     27  /* a BG27 line */
#define PITCH     28  /* the G2's line pitch in wrapped text */
#define TDY       1   /* the G1's glyphs sit 1 px higher than the G2's */
#define CLOCK_FONT 2  /* the G1's 39-px clock digits */
#define DIM       4   /* about the G2's 25 % grey */

/* G1 bitmaps (resource type 4) */
#define BMP_BELL     0x3c
#define BMP_CALENDAR 0x39
#define BMP_BT_OFF   0x3e
#define BMP_STOCKS   0x43
#define BMP_UP       0x44
#define BMP_DOWN     0x45
#define BMP_FLAT     0x46
#define BMP_NEWS     0x47
#define BMP_PIN      0x48
#define BMP_NOTE     0x3b

/* dashboard_ts.news_mode (svc_dashboard.c): the list is in, there is no feed */
#define NEWS_SHOWN 2
#define NEWS_NONE  4
#define SCHED_NONE 2

/* ---- pixels, in canvas coordinates ---- */

static void px(int x, int y, uint8_t g)
{
	uint8_t **fb = get_dashboard_state()->panel.panel_buffer;
	uint8_t *p;

	x += gui_screen_x_offset();
	if (x < 0 || x >= PANEL_WIDTH || y < 0 || y >= PANEL_FB_ROWS) {
		return;
	}
	p = &fb[y][x >> 1];
	*p = x & 1 ? (*p & 0xf0) | g : (*p & 0x0f) | (g << 4);
}

static void fill(int x0, int y0, int x1, int y1, uint8_t g)
{
	for (int y = y0; y <= y1; y++) {
		for (int x = x0; x <= x1; x++) {
			px(x, y, g);
		}
	}
}

/* a 1-px frame, its corners rounded with radius 6 */
static void frame(int x0, int y0, int x1, int y1, uint8_t g)
{
	/* the quarter circle of radius 6: the inset of each row from the corner */
	static const uint8_t inset[] = {6, 3, 2, 1, 1, 0};
	const int r = 6;

	for (int x = x0 + r; x <= x1 - r; x++) {
		px(x, y0, g);
		px(x, y1, g);
	}
	for (int y = y0 + r; y <= y1 - r; y++) {
		px(x0, y, g);
		px(x1, y, g);
	}
	for (int i = 0; i < r; i++) {
		int d = inset[i];

		px(x0 + d, y0 + i, g);
		px(x1 - d, y0 + i, g);
		px(x0 + d, y1 - i, g);
		px(x1 - d, y1 - i, g);
		px(x0 + i, y0 + d, g);
		px(x1 - i, y0 + d, g);
		px(x0 + i, y1 - d, g);
		px(x1 - i, y1 - d, g);
	}
}

/* a G1 icon centred in the G2's 24 x 24 icon box at (x, y) */
static void icon(int id, int x, int y)
{
	const uint8_t *data;
	int w, h;

	if (resource_manger_get(4, id, &w, &h, &data, NULL) < 0) {
		return;
	}
	/* the frame buffer holds two pixels a byte: bitmaps start at an even column */
	gui_bmp_bitmap_draw(id, (gui_screen_x_offset() + x + (24 - w) / 2) & ~1, y + (24 - h) / 2, 0,
			    0, 0);
}

/* ---- the clock's digits ---- */

/* The G2's stacked digits are a grid of 18 x 21 dots of 2 x 2 px, 3 px apart (53 x 62 px). Ours:
 * the G1 clock font's digits sampled onto the same grid, every digit at the scale of an '8'. */
#define DOT_COLS   18
#define DOT_ROWS   21
#define DOT_PITCH  3
#define DIGIT_CELL 53
#define DIGIT_GAP  12

struct ink {
	int x0, y0, x1, y1;
};

static bool glyph_px(const uint8_t *data, int w, int x, int y)
{
	uint8_t b = data[y * (w / 2) + x / 2];

	return (x & 1 ? b & 0x0f : b >> 4) != 0;
}

static bool ink_box(const uint8_t *data, int w, int h, struct ink *b)
{
	b->x0 = w;
	b->y0 = h;
	b->x1 = -1;
	b->y1 = -1;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			if (glyph_px(data, w, x, y)) {
				b->x0 = MIN(b->x0, x);
				b->x1 = MAX(b->x1, x);
				b->y0 = MIN(b->y0, y);
				b->y1 = MAX(b->y1, y);
			}
		}
	}
	return b->x1 >= 0;
}

static void dot_digit(char c, int x, int y)
{
	const uint8_t *data, *d8;
	int w, h, w8, h8, sw, sh, cols, col0;
	struct ink b, b8;

	if (resource_manger_get(CLOCK_FONT, (uint8_t)c, &w, &h, &data, NULL) != 0 || !data ||
	    resource_manger_get(CLOCK_FONT, '8', &w8, &h8, &d8, NULL) != 0 || !d8 ||
	    !ink_box(data, w, h, &b) || !ink_box(d8, w8, h8, &b8)) {
		return;
	}
	sw = b8.x1 - b8.x0 + 1;
	sh = b8.y1 - b8.y0 + 1;
	/* a narrower digit ('1') takes fewer columns, centred in the cell */
	cols = CLAMP(((b.x1 - b.x0 + 1) * DOT_COLS + sw / 2) / sw, 1, DOT_COLS);
	col0 = (DOT_COLS - cols) / 2;
	for (int gy = 0; gy < DOT_ROWS; gy++) {
		int sy = b8.y0 + (2 * gy + 1) * sh / (2 * DOT_ROWS);

		if (sy >= h) {
			continue;
		}
		for (int gx = 0; gx < cols; gx++) {
			int sx = b.x0 + (2 * gx + 1) * (b.x1 - b.x0 + 1) / (2 * cols);

			if (glyph_px(data, w, sx, sy)) {
				int dx = x + (col0 + gx) * DOT_PITCH, dy = y + gy * DOT_PITCH;

				fill(dx, dy, dx + 1, dy + 1, 15);
			}
		}
	}
}

/* "%1d %1d": two digits in 53-px cells, 12 px apart */
static void clock_pair(const char *two, int x, int y)
{
	dot_digit(two[0], x, y);
	dot_digit(two[1], x + DIGIT_CELL + DIGIT_GAP, y);
}

/* The G2's glasses battery (31 x 10): a "G" and five bars, as many lit as the level reaches in
 * steps of 20 % (1..20: one), the others dim; the fifth bar is the shorter one. */
static void battery(int x, int y, int level)
{
	int lit = level <= 0 ? 0 : MIN((level + 19) / 20, 5);

	fill(x + 2, y, x + 6, y + 1, 15);
	fill(x, y + 2, x + 1, y + 7, 15);
	fill(x + 2, y + 8, x + 6, y + 9, 15);
	fill(x + 5, y + 4, x + 8, y + 5, 15);
	fill(x + 7, y + 6, x + 8, y + 7, 15);
	for (int i = 0; i < 5; i++) {
		int bx = x + 13 + 4 * i;

		fill(bx, i == 4 ? y + 2 : y, bx + 1, i == 4 ? y + 7 : y + 9, i < lit ? 15 : DIM);
	}
}

/* ---- text ---- */

static uint16_t utf8_cp(const char **p)
{
	const uint8_t *s = (const uint8_t *)*p;
	uint16_t c;

	if (s[0] < 0x80) {
		c = s[0];
		*p += 1;
	} else if ((s[0] & 0xe0) == 0xc0 && s[1]) {
		c = ((s[0] & 0x1f) << 6) | (s[1] & 0x3f);
		*p += 2;
	} else if ((s[0] & 0xf0) == 0xe0 && s[1] && s[2]) {
		c = ((s[0] & 0x0f) << 12) | ((s[1] & 0x3f) << 6) | (s[2] & 0x3f);
		*p += 3;
	} else {
		c = '?';
		*p += 1;
		while ((**p & 0xc0) == 0x80) {
			*p += 1;
		}
	}
	return c;
}

/* the advance of the code point at *p (moved past it) before the one after it */
static int advance(const char **p)
{
	uint16_t c = utf8_cp(p);
	const char *q = *p;

	return gui_glyph_advance(c, **p && **p != '\n' ? utf8_cp(&q) : 0);
}

static int text_w(const char *s)
{
	int w = 0;

	while (*s && *s != '\n') {
		w += advance(&s);
	}
	return w;
}

/* One line of s in `width` px, LVGL's way: up to the last space that fits (the space dropped),
 * or as many characters as fit when a word alone is wider; a '\n' ends a line. Returns its
 * length in bytes; *next: where the next line starts. */
static size_t wrap(const char *s, int width, const char **next)
{
	const char *p = s, *brk = NULL;
	int w = 0;

	while (*p && *p != '\n') {
		const char *q = p;
		int a = advance(&q);

		if (w + a > width && p != s) {
			if (*p == ' ') {
				*next = q;
				return p - s;
			}
			if (brk) {
				*next = brk + 1;
				return brk - s;
			}
			*next = p;
			return p - s;
		}
		if (*p == ' ') {
			brk = p;
		}
		w += a;
		p = q;
	}
	*next = *p == '\n' ? p + 1 : p;
	return p - s;
}

/* bytes s[0..len) on one line at (x, y) */
static void put(const char *s, size_t len, int x, int y, int width)
{
	char line[192];
	int ox = gui_screen_x_offset();

	len = MIN(len, sizeof(line) - 1);
	memcpy(line, s, len);
	line[len] = '\0';
	gui_utf_draw(0, line, 0, ox + x, y + TDY, ox + x + width + 2, y + TDY + ROW_H, 1, 0, 0,
		     NULL, 0);
}

/* LVGL's DOT mode on one line: cut with "..." when wider than the box */
static void label(const char *s, int x, int y, int width)
{
	int ox = gui_screen_x_offset();

	if (text_w(s) <= width) {
		put(s, strcspn(s, "\n"), x, y, width);
		return;
	}
	gui_utf_draw_truncate(0, s, 0, ox + x, y + TDY, ox + x + width, y + TDY + ROW_H, 1, 0, 0,
			      NULL, 0);
}

/* right-aligned in the box x .. x + width */
static void label_right(const char *s, int x, int y, int width)
{
	int w = text_w(s);

	put(s, strlen(s), x + MAX(width - w, 0), y, w);
}

static void label_centre(const char *s, size_t len, int x, int y, int width)
{
	char line[192];

	len = MIN(len, sizeof(line) - 1);
	memcpy(line, s, len);
	line[len] = '\0';
	put(line, len, x + MAX(width - text_w(line), 0) / 2, y, width);
}

/* Wrapped text, at most max_lines (the last cut with "..." when there is more), lines `pitch`
 * apart; draw false only counts. Returns the lines. */
static int para(const char *s, int x, int y, int width, int max_lines, int pitch, bool draw)
{
	int n = 0;

	while (*s && n < max_lines) {
		const char *next;
		size_t len = wrap(s, width, &next);

		if (draw) {
			if (n == max_lines - 1 && *next) {
				label(s, x, y + n * pitch, width);
			} else {
				put(s, len, x, y + n * pitch, width);
			}
		}
		n++;
		s = next;
	}
	return n;
}

/* centred lines of s in the box x .. x + width, from y */
static int para_centre(const char *s, int x, int y, int width, int pitch)
{
	int n = 0;

	while (*s && n < 3) {
		const char *next;
		size_t len = wrap(s, width, &next);

		label_centre(s, len, x, y + n * pitch, width);
		n++;
		s = next;
	}
	return n;
}

/* ---- what is shown ---- */

#define MAX_STOCKS 3
#define MAX_EVENTS 3
#define MAX_NEWS   3
#define MAX_TASKS  6

/* the tile's content when nothing is in */
enum tile_state {
	TILE_LIST = 0,
	TILE_EMPTY,
	TILE_WAITING, /* news: being fetched */
	TILE_NO_LINK, /* calendar: the phone is away */
	TILE_NO_EVENT,
};

struct tile_data {
	uint8_t state;
	uint8_t n;
	union {
		struct {
			uint8_t trend;
			char code[16];
			char price[16];
			char company[0x40];
			char change[16];
		} stock[MAX_STOCKS];
		struct {
			char title[0x41];
			char location[0x41];
			char time[0x21];
		} event[MAX_EVENTS];
		struct {
			char source[0x40];
			char title[0x90];
		} news[MAX_NEWS];
		struct {
			uint8_t done;
			char title[0x80];
		} task[MAX_TASKS];
	};
};

struct view {
	char date[24];
	char hour[8];
	char minute[8];
	uint8_t battery;
	uint8_t linked;
	uint8_t weather_icon; /* the G1 bitmap */
	char weather[12];
	char unread[8];
	uint8_t widget;
	uint8_t tile;
	uint8_t tiles;
	struct tile_data t; /* as of the last redraw the data asked for */
};

/* static: a widget's records do not belong on the drawing thread's stack */
static struct view view;
static struct tile_data drawn_tile;
static uint32_t drawn_sig; /* the signature of what is on the panel, 0: nothing */
/* the widget as it was last drawn: its content changes with a redraw the data asks for, not
 * with each pass (a set of quotes shows when the last of them is in, as on a G2) */
static uint8_t drawn_widget = DASH_NO_WIDGET;
static uint32_t drawn_health;

static void copy(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src);
}

static void tile_get(uint8_t widget, struct tile_data *t)
{
	struct dashboard_ts_context *ts = get_dashboard_state()->dashboard_ts;

	memset(t, 0, sizeof(*t));
	switch (widget) {
	case 0: /* news: the articles from the one in front; shown once the five are in */
		if (ts->news_mode != NEWS_SHOWN) {
			t->state = ts->news_mode == NEWS_NONE ? TILE_EMPTY : TILE_WAITING;
			break;
		}
		for (int i = 0; i < ARRAY_SIZE(news_items) && t->n < MAX_NEWS; i++) {
			const struct news_item *it = &news_items[i];

			if (it->valid) {
				copy(t->news[t->n].source, sizeof(t->news[0].source), it->source);
				snprintf(t->news[t->n].title, sizeof(t->news[0].title), "%.*s",
					 (int)strcspn(it->text, "\n"), it->text);
				t->n++;
			}
		}
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	case 1: /* stocks: the first three */
		for (int i = 0; i < ARRAY_SIZE(stock_items) && t->n < MAX_STOCKS; i++) {
			const struct stock_item *it = &stock_items[i];

			if (it->valid) {
				t->stock[t->n].trend = it->change_status;
				copy(t->stock[t->n].code, sizeof(t->stock[0].code), it->code);
				copy(t->stock[t->n].price, sizeof(t->stock[0].price), it->price);
				copy(t->stock[t->n].company, sizeof(t->stock[0].company), it->company);
				copy(t->stock[t->n].change, sizeof(t->stock[0].change), it->change_rate);
				t->n++;
			}
		}
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	case 2: /* calendar */
		for (int i = 0; i < ARRAY_SIZE(schedule_items) && t->n < MAX_EVENTS; i++) {
			const struct schedule_item *it = &schedule_items[i];

			if (it->valid) {
				copy(t->event[t->n].title, sizeof(t->event[0].title), it->title);
				copy(t->event[t->n].location, sizeof(t->event[0].location),
				     it->location);
				copy(t->event[t->n].time, sizeof(t->event[0].time), it->time);
				t->n++;
			}
		}
		t->state = t->n ? TILE_LIST
			   : !link_active() ? TILE_NO_LINK
			   : ts->sched_mode == SCHED_NONE ? TILE_NO_EVENT
							  : TILE_EMPTY;
		break;
	case 4: /* quicklist */
		for (uint8_t i = 0; i < quicklist_count() && t->n < MAX_TASKS; i++) {
			t->task[t->n].done = quicklist_done(i);
			copy(t->task[t->n].title, sizeof(t->task[0].title), quicklist_text(i));
			t->n++;
		}
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	default:
		break;
	}
}

static void view_get(struct view *v)
{
	struct GlassesState *gs = get_dashboard_state();
	struct db_info *db = &gs->ui.db;
	bool is_24h = gs->dashboard_ts->time_disp_mode != 1;
	struct bp_date d = {0};
	int hour;

	memset(v, 0, offsetof(struct view, t));
	timestamp_to_date(get_date(), &d);
	snprintf(v->date, sizeof(v->date), "%s %d",
		 get_string(day_of_week(d.year, d.month, d.day) + 40), d.day);
	hour = d.hour;
	if (!is_24h) {
		hour = hour % 12 == 0 ? 12 : hour % 12;
	}
	snprintf(v->hour, sizeof(v->hour), "%02d", hour);
	snprintf(v->minute, sizeof(v->minute), "%02d", d.minute);
	v->battery = gs->battery_info[0];
	v->linked = link_active();
	/* without weather: the sunny icon and a dash, as on a G2 (16: sunny in the G1's numbering,
	 * which svc_dashboard.c stores) */
	v->weather_icon = weather_icon_to_bitmap(16);
	snprintf(v->weather, sizeof(v->weather), "-");
	if (db->weather_icon != 0 && db->weather_icon != 0xff) {
		int t = gs->dashboard_ts->temp_unit == 0 ? db->temperature
							  : db->temperature * 9 / 5 + 32;

		v->weather_icon = weather_icon_to_bitmap(db->weather_icon);
		snprintf(v->weather, sizeof(v->weather), "%d%s", t,
			 gs->dashboard_ts->temp_unit == 0 ? "\xc2\xb0" "C" : "\xc2\xb0" "F");
	}
	snprintf(v->unread, sizeof(v->unread), "%d", count_unread_messages());
	v->widget = dashboard_tile(&v->tile, &v->tiles);
}

/* ---- the widget tiles (pages_part_widgets.md, the folded tiles) ---- */

/* the placeholder of an empty tile: [icon] line 1 in a row, line 2 centred below, the block in
 * the middle of the box */
static void placeholder(int bmp, const char *l1, const char *l2, int gap)
{
	int w1 = text_w(l1);
	int n2 = l2 ? para(l2, 0, 0, BOX_W, 3, ROW_H, false) : 0;
	int h = ROW_H + (n2 ? gap + n2 * ROW_H : 0);
	int top = BOX_Y + (BOX_H - h) / 2;
	int ix = BOX_X + (BOX_W - (24 + 8 + w1)) / 2;

	icon(bmp, ix, top + (ROW_H - 24) / 2);
	put(l1, strlen(l1), ix + 32, top, w1);
	if (n2) {
		para_centre(l2, BOX_X, top + ROW_H + gap, BOX_W, ROW_H);
	}
}

/* stock (StockWidget_MainPage_init 0x5043b8): container at (tile + 21, 18), a stock each 96 px */
static void tile_stocks(const struct tile_data *t)
{
	const int x = BOX_X, y = 18;

	if (t->state != TILE_LIST) {
		placeholder(BMP_STOCKS, "No stocks", "Add your favorite stocks in the app", 4);
		return;
	}
	for (int s = 0; s < t->n; s++) {
		int y0 = y + 96 * s;
		int trend = t->stock[s].trend;

		icon(trend == 1 ? BMP_UP : trend == 2 ? BMP_DOWN : BMP_FLAT, x, y0 + 3);
		label(t->stock[s].code, x + 32, y0, 156);
		label_right(t->stock[s].price[0] ? t->stock[s].price : "-", x + 189, y0, 126);
		label(t->stock[s].company, x, y0 + 34, 194);
		label_right(t->stock[s].change[0] ? t->stock[s].change : "-", x + 235, y0 + 34, 80);
	}
	/* the grey lines between them */
	if (t->n >= 2) {
		fill(x, y + 79, x + 311, y + 79, 2);
	}
	if (t->n >= 3) {
		fill(x, y + 175, x + 311, y + 175, 2);
	}
}

/* calendar (0x505ba0): an event is its title, its place when it has one, its time */
static void tile_calendar(const struct tile_data *t)
{
	int y = 0;

	if (t->state == TILE_NO_LINK) {
		placeholder(BMP_CALENDAR, "Bluetooth disconnected", "Connect to the app to get data", 8);
		return;
	}
	if (t->state == TILE_NO_EVENT) {
		placeholder(BMP_CALENDAR, "No upcoming events", NULL, 8);
		return;
	}
	if (t->state != TILE_LIST) {
		placeholder(BMP_CALENDAR, "No calendar", "Please link you calendar in the app", 8);
		return;
	}
	for (int e = 0; e < t->n; e++) {
		/* the first event at the top; the others 50 px below the one before */
		int top = e == 0 ? 0 : y + 50;
		bool loc = t->event[e].location[0] != '\0';
		/* the G2 puts the time of the later events at x 28 */
		int tx = e == 0 ? 32 : 28;

		if (top >= BOX_H) {
			break;
		}
		icon(BMP_CALENDAR, BOX_X, BOX_Y + top + 2);
		label(t->event[e].title, BOX_X + 32, BOX_Y + top, 280);
		if (loc && top + 32 < BOX_H) {
			icon(BMP_PIN, BOX_X, BOX_Y + top + 34);
			label(t->event[e].location, BOX_X + 32, BOX_Y + top + 32, 283);
		}
		if (top + (loc ? 60 : 32) < BOX_H) {
			label(t->event[e].time, BOX_X + tx, BOX_Y + top + (loc ? 60 : 32), 287);
		}
		y = top + (loc ? 62 : 32);
	}
}

/* news (News_Widget_init_Reflash 0x5080d8): an article is its source and its headline in up to
 * three lines, 25 px to the next */
static void tile_news(const struct tile_data *t)
{
	int y = 0;

	if (t->state == TILE_WAITING) {
		label_centre("Loading...", 10, BOX_X, BOX_Y + 114, BOX_W);
		return;
	}
	if (t->state != TILE_LIST) {
		int w1 = text_w("No news available");
		int ix = BOX_X + (BOX_W - (24 + 8 + w1)) / 2;

		icon(BMP_NEWS, ix, BOX_Y + 100 + 2);
		put("No news available", 17, ix + 32, BOX_Y + 100, w1);
		label_centre("Add new sources in the app", 26, BOX_X, BOX_Y + 130, BOX_W);
		return;
	}
	for (int i = 0; i < t->n && y <= 250; i++) {
		int lines = 0;

		icon(BMP_NEWS, BOX_X, BOX_Y + y + 2);
		label(t->news[i].source, BOX_X + 32, BOX_Y + y, 271);
		if (y + 32 < 250) {
			lines = para(t->news[i].title, BOX_X, BOX_Y + y + 32, BOX_W, 3, PITCH, true);
		}
		y += 32 + (lines ? lines * PITCH - 1 : 0) + 25;
	}
}

/* the QuickList's check box: a ring, or a check mark when the task is done */
static void check_box(bool done, int x, int y)
{
	if (done) {
		static const int8_t mark[][2] = {{6, 12}, {7, 13}, {8, 14}, {9, 15}, {10, 14},
						 {11, 13}, {12, 12}, {13, 11}, {14, 10}, {15, 9},
						 {16, 8}, {17, 7}};

		for (int i = 0; i < ARRAY_SIZE(mark); i++) {
			fill(x + mark[i][0], y + mark[i][1], x + mark[i][0] + 1, y + mark[i][1] + 1,
			     15);
		}
		return;
	}
	/* a 10-px ring in the middle of the box */
	frame(x + 7, y + 7, x + 16, y + 16, 15);
}

/* QuickList (QuicklistWidget_MainPage_init 0x510a20): tasks of up to two lines, 20 px apart */
static void tile_quicklist(const struct tile_data *t)
{
	int y = 0;

	if (t->state != TILE_LIST) {
		placeholder(BMP_NOTE, "No tasks", "You can ask Even AI to remind\nyou of any tasks", 4);
		return;
	}
	for (int i = 0; i < t->n; i++) {
		int lines = para(t->task[i].title, 0, 0, 283, 2, ROW_H, false);
		int th = ROW_H * MAX(lines, 1);

		if (y + th + 20 > BOX_H) {
			if (BOX_H - y >= PITCH) {
				check_box(t->task[i].done, BOX_X, BOX_Y + y + 2);
				label(t->task[i].title, BOX_X + 32, BOX_Y + y, 283);
			}
			break;
		}
		check_box(t->task[i].done, BOX_X, BOX_Y + y + 2);
		para(t->task[i].title, BOX_X + 32, BOX_Y + y, 283, 2, ROW_H, true);
		y += th + 20;
	}
}

/* the G2's progress bar: three rows of 2 x 2 px dots, 3 px apart; the part past the value dim */
static void dot_bar(int x, int y, int w, int lit)
{
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c + 1 < w; c += DOT_PITCH) {
			fill(x + c, y + r * DOT_PITCH, x + c + 1, y + r * DOT_PITCH + 1,
			     c < lit ? 15 : DIM);
		}
	}
}

static int shown(enum health_type type)
{
	float v = health_metric(type)->value;

	return v > 0.0f ? (int)v : 0;
}

static void health_goal(const char *name, enum health_type type, uint32_t dflt_goal, int y)
{
	uint32_t goal = health_metric(type)->goal ? health_metric(type)->goal : dflt_goal;
	int v = shown(type);
	char buf[24];
	int lit;

	if (v) {
		snprintf(buf, sizeof(buf), "%s %d", name, v);
	} else {
		snprintf(buf, sizeof(buf), "%s -", name);
	}
	/* no step / calorie icons among the G1's: the label takes the icon's place */
	label(buf, BOX_X, BOX_Y + y, BOX_W);
	lit = (int)(((int64_t)MIN((uint32_t)v, goal) * 312 / goal + 1) / 3 * 3);
	dot_bar(BOX_X, BOX_Y + y + 36, 312, lit);
}

/* health (0x5138bc): the productivity score; steps and calories with their bars; sleep, heart
 * rate, blood oxygen in three columns */
static void tile_health(void)
{
	const struct health_metric *score = health_metric(HEALTH_PRODUCTIVITY);
	int trend = score->trend == 1 ? BMP_UP : score->trend == 3 ? BMP_DOWN : BMP_FLAT;
	char buf[16];
	int v;

	icon(trend, BOX_X, BOX_Y + 2);
	label("Productivity score", BOX_X + 32, BOX_Y, 220);
	v = shown(HEALTH_PRODUCTIVITY);
	snprintf(buf, sizeof(buf), v ? "%d" : "-", v);
	label_right(buf, BOX_X, BOX_Y, BOX_W);

	health_goal("Steps", HEALTH_STEPS, 10000, 53);
	health_goal("Calories", HEALTH_CALORIES, 2000, 115);

	/* the G2's icons for these are not among the G1's: their names instead */
	label("Sleep", BOX_X, BOX_Y + 188, 130);
	label("Heart", BOX_X + 131, BOX_Y + 188, 123);
	label("SpO2", BOX_X + 262, BOX_Y + 188, 53);
	v = shown(HEALTH_SLEEP);
	snprintf(buf, sizeof(buf), v ? "%d" : "-", v);
	label(buf, BOX_X, BOX_Y + 218, 130);
	v = shown(HEALTH_HEART_RATE);
	snprintf(buf, sizeof(buf), v ? "%dbpm" : "-bpm", v);
	label(buf, BOX_X + 131, BOX_Y + 218, 123);
	v = MIN(shown(HEALTH_BLOOD_OXYGEN), 100);
	snprintf(buf, sizeof(buf), v ? "%d%%" : "-%%", v);
	label(buf, BOX_X + 262, BOX_Y + 218, 53);
}

/* ---- drawing ---- */

static void draw(const struct view *v)
{
	bool tile = v->widget != DASH_NO_WIDGET;
	/* without a widget the watch face stands in the middle of the canvas */
	int dx = tile ? 0 : (HUB_CANVAS_W - FACE_W) / 2;

	/* the frame buffer only: the panel gets the page whole afterwards */
	clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0, 0, 0, PANEL_WIDTH - 1,
		      PANEL_FB_ROWS - 1);

	/* watch face layout 1 */
	put(v->date, strlen(v->date), dx, 0, 120);
	battery(dx + 169, 5, v->battery);
	clock_pair(v->hour, dx + DIGIT_X, HOUR_Y);
	clock_pair(v->minute, dx + DIGIT_X, MIN_Y);
	if (v->linked) {
		int w = text_w(v->unread);

		icon(v->weather_icon, dx, 262);
		put(v->weather, strlen(v->weather), dx + 32, 259, 100);
		put(v->unread, strlen(v->unread), dx + FACE_W - w, 259, w);
		icon(BMP_BELL, dx + FACE_W - w - 32, 262);
	} else {
		icon(BMP_BT_OFF, dx, 262);
	}
	if (!tile) {
		return;
	}

	/* the tile dots, centred on the canvas's middle, the one in front white */
	for (int i = 0; i < v->tiles && v->tiles > 1; i++) {
		int y = 142 + 16 * i - 8 * (v->tiles - 1);

		fill(DOTS_X, y, DOTS_X + 3, y + 3, i == v->tile ? 15 : 1);
	}
	frame(TILE_X0, 0, TILE_X0 + TILE_W - 1, HUB_CANVAS_H - 1, 15);
	switch (v->widget) {
	case 0:
		tile_news(&v->t);
		break;
	case 1:
		tile_stocks(&v->t);
		break;
	case 2:
		tile_calendar(&v->t);
		break;
	case 3:
		tile_health();
		break;
	case 4:
		tile_quicklist(&v->t);
		break;
	default:
		break;
	}
}

void dashboard_g2_draw(bool force)
{
	struct view *v = &view;
	uint32_t sig;

	view_get(v);
	if (force || drawn_sig == 0 || v->widget != drawn_widget) {
		tile_get(v->widget, &drawn_tile);
		drawn_widget = v->widget;
	}
	memcpy(&v->t, &drawn_tile, sizeof(v->t));
	sig = crc32_ieee((const uint8_t *)v, sizeof(*v));
	if (v->widget == 3) {
		/* the health widget's numbers, as of the last redraw the data asked for */
		if (force || drawn_sig == 0) {
			drawn_health = 0;
			for (int t = HEALTH_STEPS; t <= HEALTH_PRODUCTIVITY; t++) {
				drawn_health = crc32_ieee_update(drawn_health,
								 (const uint8_t *)health_metric(t),
								 sizeof(struct health_metric));
			}
		}
		sig ^= drawn_health;
	}
	sig |= 1; /* 0 is "nothing drawn" */
	if (!force && sig == drawn_sig) {
		return;
	}
	drawn_sig = sig;
	/* drawn whole into the frame buffer, then sent at once */
	clear_showing_notification_on_gui();
	draw(v);
	set_showing_notification_on_gui();
	reflash_fb_data_to_lcd(get_dashboard_state()->panel.current_row,
			       get_dashboard_state()->panel.current_column, 0, 0, PANEL_WIDTH - 1,
			       PANEL_FB_ROWS - 1);
}

static char gesture_buf[8];
static struct k_msgq gesture_q = Z_MSGQ_INITIALIZER(gesture_q, gesture_buf, 1, sizeof(gesture_buf));

/* the dashboard opens: nothing is on the panel, no gesture waits */
void dashboard_g2_forget(void)
{
	drawn_sig = 0;
	k_msgq_purge(&gesture_q);
}

/* ---- gestures (the right lens) ---- */


void dashboard_gesture(enum dash_gesture g)
{
	uint8_t b = g;

	if (k_msgq_put(&gesture_q, &b, K_NO_WAIT) == 0) {
		display_inputEvent(0, 1);
	}
}

bool dashboard_page_open(void)
{
	return false;
}

/*
 * The main page (Dashboard_InputEventWarp 0x500bf8): a slide brings the next or the previous
 * tile in front (virtual_scroll_tileview 0x4ffd20) and the app is told of the tile and its
 * widget (update_tile_indicators 0x4ff72c); a click opens the widget in front as a page. A G2
 * stops at the last tile; here a slide past it comes back to the first one, the G1 having no
 * quick way back.
 */
static void main_gesture(uint8_t g)
{
	struct dash_view *v = dashboard_view();
	uint8_t tile, tiles;

	dashboard_tile(&tile, &tiles);
	if (g == DASH_G_CLICK) {
		dashboard_widget_open();
	} else if (g == DASH_G_NEXT && tiles > 1) {
		v->tile = (tile + 1) % tiles;
		dashboard_view_commit(DASH_PUSH_MAIN);
	} else if (g == DASH_G_PREV && tile > 0) {
		v->tile = tile - 1;
		dashboard_view_commit(DASH_PUSH_MAIN);
	}
}

void dashboard_g2_input(void)
{
	uint8_t g;

	while (k_msgq_get(&gesture_q, &g, K_NO_WAIT) == 0) {
		if (is_master() == 1) {
			main_gesture(g);
		}
	}
}
