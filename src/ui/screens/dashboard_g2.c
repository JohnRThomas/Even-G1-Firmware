/*
 * The dashboard's main page as a G2 draws it, on the whole 576 x 288 canvas (firmware 2.3.0.24:
 * dashboard init 0x501444, its geometry 0x4ff5d6, watch face layouts 1 0x5d4a0c, 2 0x5d5f94
 * and 3 0x5d6f28, the widget tiles 0x5043b8, 0x505ba0, 0x5080d8, 0x510a20, 0x5138bc; the note
 * tile of firmware 2.3.2.14 0x57cd96; ai_helpers/fw2/g2fw/notes/pages_part_watchfaces.md,
 * pages_part_widgets.md and pages_note_2_3_2_14.md section 6):
 *
 *   the watch face, 200 px wide, on the side the layout says: the date, the glasses battery,
 *   the clock (hour above minute in big dot-matrix digits, or "HH:MM"), and the complications
 *   the layout picked (the Bluetooth-off icon instead while the phone is away); the tile dots;
 *   the widget of the tile in front in a frame of 352 x 288 (1 px, radius 6), laid out as the
 *   G2 lays out that widget's tile. A slide brings the next tile in front; a click opens the
 *   widget as a page of its own (dashboard_pages.c), drawn here in place of the main page.
 *
 * Drawn with the G1's own fonts and icons, at the G2's places: what still differs from a real G2
 * is listed in REAL-G2-DIFFERENCES.md. A pass draws only when something it shows has changed (a
 * signature of all of it): the screen task asks every display tick.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/sys/crc.h>
#include "main.h"
#include "comm/ble/ble_link.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "comm/g2/svc_lists.h"
#include "comm/g2/svc_note.h"
#include "drivers/display/jbd_panel_flush.h"
#include "drivers/display/panel_fb.h"
#include "services/notifications/notify.h"
#include "system/clock.h"
#include "ui/display_thread.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/screens/dashboard.h"
#include "ui/screens/dashboard_g2.h"
#include "ui/screens/ui_onboarding.h"
#include "util/date.h"

/* the G2's places (canvas pixels) */
#define FACE_W     200 /* the watch face */
#define TILE_W     352
#define BOX_Y      17  /* a widget's content: (tile + 21, 17), 315 x 256 */
#define BOX_W      315
#define BOX_H      256
#define DIGIT_X    42
#define HOUR_Y     70
#define MIN_Y      156
#define ROW_H      DG_ROW_H
#define PITCH      DG_PITCH
#define TDY        1 /* the G1's glyphs sit 1 px higher than the G2's */
#define DATE_Y     -4 /* the date of layout 1: its capitals from row 2 down, as the G2's */
#define CLOCK_FONT 2 /* the G1's 39-px clock digits */
#define SMALL_FONT 1 /* ... and its 32-px ones */
#define DIM        DG_DIM

/* dashboard_ts.news_mode (svc_dashboard.c): the list is in, there is no feed */
#define NEWS_SHOWN 2
#define NEWS_NONE  4

/* where the layout puts things (dashboard_layout_apply_geo 0x4ff5d6) */
static int face_x; /* the watch face */
static int tile_x; /* the tiles' frame */
static int box_x;  /* a widget's content */
static int dots_x; /* the tile dots */

/* ---- pixels, in canvas coordinates ---- */

static uint8_t **fb;
static int fb_x;             /* the canvas's column 0 in the frame buffer */
static int clip_y0, clip_y1; /* the rows drawn */
/* the part of the canvas a picture is drawn in: all of it, or the rectangle of a hub page that
 * is drawn again over the dashboard (dashboard_backdrop_draw()) */
static int win_x0, win_y0, win_x1, win_y1;
/* The picture is the dashboard under another app. A G2 then darkens every object of it
 * (darken_widget_colors_recursive 0x4ab90c, darken_tile_indicators 0x4ab78a): borders, white
 * text and the white tile dot get the colour 0x333333, its images a quarter of their opacity;
 * the grey tile dots stay as they are. */
static bool dimmed;
/* the opacity of what is drawn (dg_opacity()): 255 but in the onboarding's pictures */
static uint8_t opacity = 255;

/* the grey level a colour is drawn with */
static uint8_t ink(uint8_t g)
{
	if (opacity != 255) {
		return (uint8_t)((g * opacity + 127) / 255);
	}
	if (!dimmed) {
		return g;
	}
	/* white: 0x333333; the grey of the images' unlit parts (0x4b at opacity 0x40): level 1 */
	return g == DG_WHITE ? DG_UNDER : g == DG_DIM ? 1 : g;
}

/* a picture in the canvas rectangle x0..x1, y0..y1 */
static void begin(int x0, int y0, int x1, int y1)
{
	fb = get_dashboard_state()->panel.panel_buffer;
	fb_x = gui_screen_x_offset();
	win_x0 = MAX(x0, 0);
	win_y0 = MAX(y0, 0);
	win_x1 = MIN(x1, HUB_CANVAS_W - 1);
	win_y1 = MIN(y1, MIN(HUB_CANVAS_H, PANEL_FB_ROWS) - 1);
	clip_y0 = win_y0;
	clip_y1 = win_y1;
	opacity = 255;
}

void dg_opacity(uint8_t opa)
{
	opacity = opa;
}

void dg_begin(void)
{
	begin(0, 0, HUB_CANVAS_W - 1, HUB_CANVAS_H - 1);
	clean_fb_data(fb, 0, 0, 0, PANEL_WIDTH - 1, PANEL_FB_ROWS - 1);
}

void dg_clip(int y0, int y1)
{
	clip_y0 = MAX(y0, win_y0);
	clip_y1 = MIN(y1, win_y1);
}

static void px(int x, int y, uint8_t g)
{
	uint8_t *p;

	if (x < win_x0 || x > win_x1 || y < clip_y0 || y > clip_y1) {
		return;
	}
	x += fb_x;
	if (x < 0 || x >= PANEL_WIDTH) {
		return;
	}
	p = &fb[y][x >> 1];
	*p = x & 1 ? (*p & 0xf0) | g : (*p & 0x0f) | (g << 4);
}

void dg_fill(int x0, int y0, int x1, int y1, uint8_t g)
{
	g = ink(g);
	for (int y = MAX(y0, clip_y0); y <= MIN(y1, clip_y1); y++) {
		for (int x = MAX(x0, win_x0); x <= MIN(x1, win_x1); x++) {
			px(x, y, g);
		}
	}
}

void dg_frame(int x0, int y0, int x1, int y1, uint8_t g)
{
	/* The corner of a 1-px line of radius 6 as a G2 draws it (LVGL's anti-aliased arc): the
	 * grey levels of its 5 x 5 pixels, the straight edges begin after them. */
	static const uint8_t corner[5][5] = {
		{0, 0, 0, 5, 12},  {0, 1, 12, 11, 4}, {0, 12, 8, 0, 0},
		{5, 11, 0, 0, 0},  {12, 4, 0, 0, 0},
	};
	const int r = ARRAY_SIZE(corner);
	/* (the darkened colour's coverage is rounded down, as the G2's frames have it) */
	const int round = dimmed ? 0 : 7;

	g = ink(g);
	for (int x = x0 + r; x <= x1 - r; x++) {
		px(x, y0, g);
		px(x, y1, g);
	}
	for (int y = y0 + r; y <= y1 - r; y++) {
		px(x0, y, g);
		px(x1, y, g);
	}
	for (int i = 0; i < r; i++) {
		for (int k = 0; k < r; k++) {
			uint8_t v = (uint8_t)((corner[i][k] * g + round) / 15);

			if (v != 0) {
				px(x0 + k, y0 + i, v);
				px(x1 - k, y0 + i, v);
				px(x0 + k, y1 - i, v);
				px(x1 - k, y1 - i, v);
			}
		}
	}
}

/* a 4-bpp bitmap of the resource manager (two pixels a byte, the left one in the high
 * nibble) at (x, y), its ink at grey level g */
static void blit(const uint8_t *data, int w, int h, int x, int y, uint8_t g)
{
	/* a colour's coverage is rounded up (a thin grey stroke stays); the darkened white's
	 * down, as the G2's frames have it */
	const int round = g == DG_WHITE ? 0 : 14;

	g = ink(g);
	if (x > win_x1 || x + w <= win_x0) {
		return;
	}
	for (int r = MAX(0, clip_y0 - y); r < h && y + r <= clip_y1; r++) {
		const uint8_t *row = &data[r * (w / 2)];

		for (int c = 0; c < w; c++) {
			uint8_t v = c & 1 ? row[c / 2] & 0x0f : row[c / 2] >> 4;

			if (v != 0 && g != DG_WHITE) {
				v = (uint8_t)((v * g + round) / 15);
			}
			if (v != 0) {
				px(x + c, y + r, v);
			}
		}
	}
}

/* our own drawings: up to 15 rows of 16 pixels, the left one in bit 15 */
static const struct {
	uint8_t rows;
	uint16_t row[15];
} shapes[SH_COUNT] = {
	[SH_HEART] = {13,
		      {0x3838, 0x4444, 0x8282, 0x8102, 0x8002, 0x8002, 0x4004, 0x2008, 0x1010,
		       0x0820, 0x0440, 0x0280, 0x0100}},
	[SH_STEPS] = {12,
		      {0x0c00, 0x1e00, 0x1e0c, 0x1e1e, 0x1e1e, 0x0c1e, 0x001e, 0x0c0c, 0x1e00,
		       0x0c0c, 0x001e, 0x000c}},
	[SH_FLAME] = {14,
		      {0x0100, 0x0300, 0x0700, 0x0f20, 0x0fb0, 0x1ff0, 0x3ff8, 0x3df8, 0x78fc,
		       0x787c, 0x787c, 0x3cf8, 0x1ff0, 0x0fe0}},
	[SH_DROP] = {14,
		     {0x0100, 0x0280, 0x0280, 0x0440, 0x0820, 0x0820, 0x1010, 0x2008, 0x2008,
		      0x2008, 0x2008, 0x1010, 0x0c60, 0x0380}},
	[SH_MOON] = {13,
		     {0x0780, 0x1c00, 0x3800, 0x7000, 0x7000, 0xf000, 0xf000, 0xf800, 0x7c04,
		      0x7f1c, 0x3ff8, 0x1ff0, 0x07c0}},
	[SH_SUNSET] = {12,
		       {0x0100, 0x0100, 0x0540, 0x0380, 0x0100, 0x0000, 0x27c8, 0x1830, 0x1010,
			0x2008, 0x2008, 0xfffe}},
	[SH_SUNRISE] = {12,
			{0x0100, 0x0380, 0x0540, 0x0100, 0x0100, 0x0000, 0x27c8, 0x1830, 0x1010,
			 0x2008, 0x2008, 0xfffe}},
	[SH_UMBRELLA] = {14,
			 {0x0100, 0x0fe0, 0x3ff8, 0x7ffc, 0xfffe, 0x8922, 0x0100, 0x0100, 0x0100,
			  0x0100, 0x0100, 0x0900, 0x0900, 0x0600}},
	[SH_CLOCK] = {15,
		      {0x07c0, 0x1830, 0x2108, 0x4104, 0x4104, 0x8102, 0x8102, 0x81f2, 0x8002,
		       0x8002, 0x4004, 0x4004, 0x2008, 0x1830, 0x07c0}},
	[SH_REFRESH] = {13,
			{0x0100, 0x0100, 0x0100, 0x0100, 0x0100, 0x0100, 0x1110, 0x0920, 0x0540,
			 0x0380, 0x0100, 0x0000, 0x3ff8}},
	[SH_SHEET] = {12,
		      {0x7ffc, 0x4004, 0x5ff4, 0x4004, 0x5ff4, 0x4004, 0x5f84, 0x4004, 0x403c,
		       0x4028, 0x4030, 0x7fe0}},
	/* a pinned note's push-pin: a head over a collar, a plate, a needle (as svc_note.c's) */
	[SH_PUSHPIN] = {15,
			{0x07e0, 0x0ff0, 0x0ff0, 0x0ff0, 0x07e0, 0x07e0, 0x07e0, 0x7ffe, 0x7ffe,
			 0x0180, 0x0180, 0x0180, 0x0180, 0x0180, 0x0180}},
};

void dg_icon(int id, int x, int y, uint8_t g)
{
	const uint8_t *data;
	int w, h;

	if (id >= DG_SHAPE) {
		const uint16_t *row = shapes[id - DG_SHAPE].row;
		int rows = shapes[id - DG_SHAPE].rows;

		g = ink(g);
		for (int r = 0; r < rows; r++) {
			for (int c = 0; c < 16; c++) {
				if (row[r] & BIT(15 - c)) {
					px(x + 4 + c, y + (24 - rows) / 2 + r, g);
				}
			}
		}
	} else if (resource_manger_get(4, id, &w, &h, &data, NULL) >= 0) {
		blit(data, w, h, x + (24 - w) / 2, y + (24 - h) / 2, g);
	}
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
	/* a narrower digit ('1') takes fewer columns, a column left of the cell's middle: the
	 * G2's '1' stands in columns 5 to 10 */
	cols = CLAMP(((b.x1 - b.x0 + 1) * DOT_COLS + sw / 2) / sw, 1, DOT_COLS);
	col0 = MAX((DOT_COLS - cols) / 2 - 1, 0);
	for (int gy = 0; gy < DOT_ROWS; gy++) {
		int sy = b8.y0 + (2 * gy + 1) * sh / (2 * DOT_ROWS);

		if (sy >= h) {
			continue;
		}
		for (int gx = 0; gx < cols; gx++) {
			int sx = b.x0 + (2 * gx + 1) * (b.x1 - b.x0 + 1) / (2 * cols);

			if (glyph_px(data, w, sx, sy)) {
				int dx = x + (col0 + gx) * DOT_PITCH, dy = y + gy * DOT_PITCH;

				dg_fill(dx, dy, dx + 1, dy + 1, DG_WHITE);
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

/* A text in the G1's 32-px digits ("HH", "MM"; the G2's 30 / 32-px clock fonts) at (x, y);
 * draw false only measures. Returns its width. */
static int small_digits(const char *s, int x, int y, bool draw)
{
	const uint8_t *data;
	int w, h, x0 = x;

	for (; *s; s++) {
		if (resource_manger_get(SMALL_FONT, (uint8_t)*s, &w, &h, &data, NULL) != 0 ||
		    !data) {
			continue;
		}
		if (draw) {
			blit(data, w, h, x, y, DG_WHITE);
		}
		x += w + 2;
	}
	return x > x0 ? x - x0 - 2 : 0;
}

/* "HH:MM" in those digits: the colon two dots, 6 px from the digits on either side (layout 1,
 * clock type 1: 0x5d4a0c). Returns its width. */
#define COLON_W 16
static int small_clock(const char *hour, const char *minute, int x, int y, bool draw)
{
	int w = small_digits(hour, x, y, draw);

	if (draw) {
		dg_fill(x + w + 6, y + 9, x + w + 9, y + 12, DG_WHITE);
		dg_fill(x + w + 6, y + 21, x + w + 9, y + 24, DG_WHITE);
	}
	return w + COLON_W + small_digits(minute, x + w + COLON_W, y, draw);
}

/* The G2's glasses battery (31 x 10): a "G" and five bars, as many lit as the level reaches in
 * steps of 20 % (1..20: one), the others dim; the fifth bar is the shorter one. */
static void battery(int x, int y, int level)
{
	int lit = level <= 0 ? 0 : MIN((level + 19) / 20, 5);

	dg_fill(x + 2, y, x + 6, y + 1, DG_WHITE);
	dg_fill(x, y + 2, x + 1, y + 7, DG_WHITE);
	dg_fill(x + 2, y + 8, x + 6, y + 9, DG_WHITE);
	dg_fill(x + 5, y + 4, x + 8, y + 5, DG_WHITE);
	dg_fill(x + 7, y + 6, x + 8, y + 7, DG_WHITE);
	for (int i = 0; i < 5; i++) {
		int bx = x + 13 + 4 * i;

		dg_fill(bx, i == 4 ? y + 2 : y, bx + 1, i == 4 ? y + 7 : y + 9,
			i < lit ? DG_WHITE : DIM);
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

int dg_text_w(const char *s)
{
	int w = 0;

	while (*s && *s != '\n') {
		w += advance(&s);
	}
	return w;
}

size_t dg_wrap(const char *s, int width, const char **next)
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

void dg_put(const char *s, size_t len, int x, int y, uint8_t g)
{
	const char *end = s + len;
	const uint8_t *data;
	int w, h;

	y += TDY;
	if (y > clip_y1 || y + ROW_H < clip_y0) {
		return;
	}
	while (s < end && *s) {
		const char *q = s;
		uint16_t c = utf8_cp(&q);
		int a = advance(&s);

		/* what has no advance is not printable */
		if (a != 0 && c != ' ' && resource_manger_get(0, c, &w, &h, &data, NULL) >= 0 &&
		    data != NULL) {
			blit(data, w, h, x, y, g);
		}
		x += a;
	}
}

void dg_label(const char *s, int x, int y, int width, uint8_t g)
{
	const char *p = s;
	int dots = 3 * gui_glyph_advance('.', '.');
	int w = 0;

	if (dg_text_w(s) <= width) {
		dg_put(s, strcspn(s, "\n"), x, y, g);
		return;
	}
	/* as many characters as leave room for the three dots */
	while (*p && *p != '\n') {
		const char *q = p;
		int a = advance(&q);

		if (w + a + dots > width) {
			break;
		}
		w += a;
		p = q;
	}
	dg_put(s, p - s, x, y, g);
	dg_put("...", 3, x + w, y, g);
}

void dg_label_right(const char *s, int x, int y, int width, uint8_t g)
{
	dg_put(s, strlen(s), x + MAX(width - dg_text_w(s), 0), y, g);
}

void dg_label_centre(const char *s, size_t len, int x, int y, int width, uint8_t g)
{
	char line[192];

	len = MIN(len, sizeof(line) - 1);
	memcpy(line, s, len);
	line[len] = '\0';
	dg_put(line, len, x + MAX(width - dg_text_w(line), 0) / 2, y, g);
}

int dg_para(const char *s, int x, int y, int width, int max_lines, int pitch, bool draw, uint8_t g)
{
	int n = 0;

	while (*s && n < max_lines) {
		const char *next;
		size_t len = dg_wrap(s, width, &next);

		if (draw) {
			if (n == max_lines - 1 && *next) {
				dg_label(s, x, y + n * pitch, width, g);
			} else {
				dg_put(s, len, x, y + n * pitch, g);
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
		size_t len = dg_wrap(s, width, &next);

		dg_label_centre(s, len, x, y + n * pitch, width, DG_WHITE);
		n++;
		s = next;
	}
	return n;
}

void dg_placeholder(int icon, const char *l1, const char *l2, int gap, int x, int y, int w, int h)
{
	/* a second line that fits the box in the G2's font and is up to this much too wide in the
	 * G1's stays one line, as on a G2 ("Add your favorite stocks in the app" in the tile) */
	const int slack = 24;
	int w1 = dg_text_w(l1);
	int over = l2 && !strchr(l2, '\n') ? dg_text_w(l2) - w : 0;
	int x2 = over > 0 && over <= slack ? x - (over + 1) / 2 : x;
	int w2 = over > 0 && over <= slack ? w + over + 1 : w;
	int n2 = l2 ? dg_para(l2, 0, 0, w2, 3, ROW_H, false, 0) : 0;
	int bh = ROW_H + (n2 ? gap + n2 * ROW_H : 0);
	/* LVGL's middle: half the box less half the block, each rounded down */
	int top = y + h / 2 - bh / 2;
	int ix = x + (w - (24 + 8 + w1)) / 2;

	dg_icon(icon, ix, top + (ROW_H - 24) / 2, DG_WHITE);
	dg_put(l1, strlen(l1), ix + 32, top, DG_WHITE);
	if (n2) {
		para_centre(l2, x2, top + ROW_H + gap, w2, ROW_H);
	}
}

void dg_dot_bar(int x, int y, int w, int lit)
{
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c + 1 < w; c += DOT_PITCH) {
			dg_fill(x + c, y + r * DOT_PITCH, x + c + 1, y + r * DOT_PITCH + 1,
				c < lit ? DG_WHITE : DIM);
		}
	}
}

/* "%02d:%02d", with AM / PM in the 12-hour format */
static void clock_text(char *out, size_t size, const struct bp_date *d)
{
	if (get_dashboard_state()->dashboard_ts->time_disp_mode == 1) {
		snprintf(out, size, "%02d:%02d %s", d->hour % 12 == 0 ? 12 : d->hour % 12,
			 d->minute, d->hour < 12 ? "AM" : "PM");
	} else {
		snprintf(out, size, "%02d:%02d", d->hour, d->minute);
	}
}

/* month and day in the order of the date format (0 year first and 1: month / day) */
static void day_text(char *out, size_t size, const struct bp_date *d)
{
	bool month_first = get_dashboard_state()->dashboard_ts->date_format <= 1;

	snprintf(out, size, "%02d/%02d", month_first ? d->month : d->day,
		 month_first ? d->day : d->month);
}

void dg_time_text(char *out, size_t size, int64_t utc)
{
	uint32_t now = get_date();
	uint32_t local = (uint32_t)(utc + dashboard_zone_s());
	struct bp_date d = {0};

	timestamp_to_date(local, &d);
	if (local / 86400 < now / 86400) {
		day_text(out, size, &d);
	} else {
		clock_text(out, size, &d);
	}
}

/* A task's due time (0x50d46a): "Today, 09:30", the date alone or the time alone by its
 * eQuicklistTsType; the date "Today", "Tomorrow", month and day within the year, or the whole
 * date in the order of the date format. */
void dg_due_text(char *out, size_t size, int64_t utc, uint8_t type)
{
	uint8_t fmt = get_dashboard_state()->dashboard_ts->date_format;
	uint32_t now = get_date();
	uint32_t local = (uint32_t)(utc + dashboard_zone_s());
	struct bp_date d = {0}, today = {0};
	char date[24] = "", time[12] = "";

	timestamp_to_date(local, &d);
	timestamp_to_date(now, &today);
	if (type != 2) {
		if (local / 86400 == now / 86400) {
			snprintf(date, sizeof(date), "Today");
		} else if (local / 86400 == now / 86400 + 1) {
			snprintf(date, sizeof(date), "Tomorrow");
		} else if (d.year == today.year) {
			day_text(date, sizeof(date), &d);
		} else if (fmt == 0) {
			snprintf(date, sizeof(date), "%04d/%02d/%02d", d.year, d.month, d.day);
		} else {
			snprintf(date, sizeof(date), "%02d/%02d/%04d", fmt == 1 ? d.month : d.day,
				 fmt == 1 ? d.day : d.month, d.year);
		}
	}
	if (type != 1) {
		clock_text(time, sizeof(time), &d);
	}
	snprintf(out, size, "%s%s%s", date, date[0] && time[0] ? ", " : "", time);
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
			char time[12];
			char title[0x80];
		} news[MAX_NEWS];
		struct {
			uint8_t done;
			char title[0x80];
			char time[0x28];
		} task[MAX_TASKS];
		struct note_card note[NOTE_CARDS];
	};
};

/* a complication of the watch face: its icon (a G1 bitmap or DG_SHAPE + shape) and text */
struct comp {
	uint8_t icon;
	char text[32];
};

struct view {
	char date[24];
	char hour[8];
	char minute[8];
	uint8_t battery;
	uint8_t linked;
	struct dash_layout layout;
	struct comp comp[3];
	char line[48]; /* watch face 3: the weather line */
	uint8_t widget;
	uint8_t tile;
	uint8_t tiles;
	struct tile_data t; /* as of the last redraw the data asked for */
};

/* static: a widget's records do not belong on the drawing thread's stack */
static struct view view;
static struct tile_data drawn_tile;
static uint32_t drawn_sig; /* the signature of what is on the panel, 0: nothing */
static bool tile_stale = true; /* drawn_tile is to be read anew whatever the data's count says */
/* the widget as it was last drawn: its content changes with a redraw the data asks for, not
 * with each pass (a set of quotes shows when the last of them is in, as on a G2) */
static uint8_t drawn_widget = DASH_NO_WIDGET;
static uint32_t drawn_gen;
static uint8_t drawn_page;

/* what is read is for the picture behind a hub page (dashboard_backdrop_now()) */
static bool behind;

static void copy(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src);
}

static void tile_get(uint8_t widget, struct tile_data *t)
{
	struct dashboard_ts_context *ts = get_dashboard_state()->dashboard_ts;

	memset(t, 0, sizeof(*t));
	switch (widget) {
	case 0: /* news: the articles in their order; shown once the five are in */
		if (ts->news_mode != NEWS_SHOWN) {
			t->state = ts->news_mode == NEWS_NONE ? TILE_EMPTY : TILE_WAITING;
			break;
		}
		for (int i = 0; i < ARRAY_SIZE(news_items) && t->n < MAX_NEWS; i++) {
			const struct news_item *it = &news_items[i];

			if (it->valid) {
				copy(t->news[t->n].source, sizeof(t->news[0].source), it->source);
				copy(t->news[t->n].title, sizeof(t->news[0].title), it->title);
				dg_time_text(t->news[t->n].time, sizeof(t->news[0].time),
					     it->time_ms / 1000);
				t->n++;
			}
		}
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	case 1: { /* stocks: the three of the page the stock page was left on */
		int first = 3 * dashboard_view()->stock_page;

		if (first >= ARRAY_SIZE(stock_items) || !stock_items[first].valid) {
			first = 0;
		}
		for (int i = first; i < ARRAY_SIZE(stock_items) && t->n < MAX_STOCKS; i++) {
			const struct stock_item *it = &stock_items[i];

			if (it->valid) {
				t->stock[t->n].trend = it->change_status;
				copy(t->stock[t->n].code, sizeof(t->stock[0].code), it->code);
				copy(t->stock[t->n].price, sizeof(t->stock[0].price), it->price);
				copy(t->stock[t->n].company, sizeof(t->stock[0].company),
				     it->company);
				copy(t->stock[t->n].change, sizeof(t->stock[0].change),
				     it->change_rate);
				t->n++;
			}
		}
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	}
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
		/* without events: the phone away, no events (the app may read the calendar:
		 * scheduleAuthority 1), or no calendar */
		t->state = t->n                           ? TILE_LIST
			   : !link_active()               ? TILE_NO_LINK
			   : dashboard_calendar_allowed() ? TILE_NO_EVENT
							  : TILE_EMPTY;
		break;
	case 4: /* quicklist */
		for (uint8_t i = 0; i < quicklist_count() && t->n < MAX_TASKS; i++) {
			uint8_t type;
			int64_t due = quicklist_time(i, &type);

			t->task[t->n].done = quicklist_done(i);
			copy(t->task[t->n].title, sizeof(t->task[0].title), quicklist_text(i));
			if (due > 0) {
				dg_due_text(t->task[t->n].time, sizeof(t->task[0].time), due, type);
			}
			t->n++;
		}
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	case DASH_WIDGET_NOTE: /* the notes kept for the tile (comm/g2/svc_note.c) */
		t->n = note_cards(t->note, NOTE_CARDS);
		t->state = t->n ? TILE_LIST : TILE_EMPTY;
		break;
	default:
		break;
	}
}

/* steps and calories (0x5d5948): "-", the number below 1000, "1.2k" below 10000, "12k" */
static void kilo_text(char *out, size_t size, float v)
{
	if (v <= 0.0f) {
		snprintf(out, size, "-");
	} else if (v < 1000.0f) {
		snprintf(out, size, "%d", (int)v);
	} else if (v < 10000.0f) {
		snprintf(out, size, "%d.%dk", (int)(v / 1000.0f), (int)(v / 100.0f) % 10);
	} else {
		snprintf(out, size, "%dk", (int)(v / 1000.0f));
	}
}

/* A complication by its code (watchfaceComponentList): the icon (0x5d589c) and the text
 * (0x5d5a74, the health values 0x5d5948). */
static void comp_get(uint8_t code, struct comp *c)
{
	struct GlassesState *gs = get_dashboard_state();
	const struct dash_weather *wx = dashboard_weather();
	/* The weather: the dashboard's screen shows the copy its sync round carries (the same on
	 * both lenses); behind a hub page there is no such round: what this lens has stored. */
	uint8_t icon = behind ? gs->dashboard_ts->weather_icon : gs->ui.db.weather_icon;
	int8_t temp = behind ? (int8_t)gs->dashboard_ts->temperature : gs->ui.db.temperature;
	bool weather = icon != 0 && icon != 0xff;
	float v;

	c->icon = 0;
	snprintf(c->text, sizeof(c->text), "-");
	switch (code) {
	case 1: /* temperature: without weather the sunny icon and a dash (16: sunny in the
		 * G1's numbering, which svc_dashboard.c stores) */
		c->icon = weather_icon_to_bitmap(weather ? icon : 16);
		if (weather) {
			bool celsius = gs->dashboard_ts->temp_unit == 0;
			int t = celsius ? temp : temp * 9 / 5 + 32;

			snprintf(c->text, sizeof(c->text), "%d%s", t,
				 celsius ? "\xc2\xb0"
					   "C"
					 : "\xc2\xb0"
					   "F");
		}
		break;
	case 2: /* sunset, or the sunrise that comes first */
		c->icon = DG_SHAPE + (wx->sunset ? SH_SUNSET : SH_SUNRISE);
		if (weather && wx->sun[0]) {
			copy(c->text, sizeof(c->text), wx->sun);
		}
		break;
	case 3: /* next rain: the rain cloud (the G1's heavy-rain icon, as the G2 uses its
		 * own), or the umbrella */
		c->icon = wx->rain_icon == 1 ? weather_icon_to_bitmap(6) : DG_SHAPE + SH_UMBRELLA;
		if (weather && wx->rain[0]) {
			copy(c->text, sizeof(c->text), wx->rain);
		}
		break;
	case 4: /* unread notifications */
		c->icon = BMP_BELL;
		snprintf(c->text, sizeof(c->text), "%d", count_unread_messages());
		break;
	case 5:
		c->icon = DG_SHAPE + SH_HEART;
		v = health_metric(HEALTH_HEART_RATE)->value;
		if (v > 0.0f) {
			snprintf(c->text, sizeof(c->text), "%d", (int)v);
		}
		break;
	case 6:
		c->icon = DG_SHAPE + SH_STEPS;
		kilo_text(c->text, sizeof(c->text), health_metric(HEALTH_STEPS)->value);
		break;
	case 7:
		c->icon = DG_SHAPE + SH_FLAME;
		kilo_text(c->text, sizeof(c->text), health_metric(HEALTH_CALORIES)->value);
		break;
	case 8:
		c->icon = DG_SHAPE + SH_DROP;
		v = health_metric(HEALTH_BLOOD_OXYGEN)->value;
		if (v > 0.0f) {
			snprintf(c->text, sizeof(c->text), "%d%%", MIN((int)v, 100));
		}
		break;
	case 9: { /* sleep: hours and tenths of the duration */
		uint32_t s = health_metric(HEALTH_SLEEP)->duration;

		c->icon = DG_SHAPE + SH_MOON;
		if (s != 0) {
			snprintf(c->text, sizeof(c->text), "%u.%uh", s / 3600, s % 3600 / 360);
		}
		break;
	}
	default: /* none */
		c->text[0] = '\0';
		break;
	}
}

static void view_get(struct view *v)
{
	struct GlassesState *gs = get_dashboard_state();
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
	v->layout = *dashboard_layout();
	/* the watch faces drawn are 1 to 3: the world clocks (4) show as the built-in face */
	if (v->layout.face < 1 || v->layout.face > 3) {
		v->layout.face = 1;
		v->layout.clock = 0;
		v->layout.n_comp = 2;
		v->layout.comp[0] = 1;
		v->layout.comp[1] = 4;
	}
	for (int i = 0; i < MIN(v->layout.n_comp, ARRAY_SIZE(v->comp)); i++) {
		comp_get(v->layout.comp[i], &v->comp[i]);
	}
	if (v->layout.face == 3 && v->layout.temp) {
		/* its weather line (0x5d6e04): "Cloudy 22°C", a dash without the text */
		struct comp c;

		comp_get(1, &c);
		snprintf(v->line, sizeof(v->line), "-");
		if (dashboard_weather()->status[0] && c.text[0] != '-') {
			snprintf(v->line, sizeof(v->line), "%s %.15s", dashboard_weather()->status,
				 c.text);
		}
	}
	v->widget = dashboard_tile(&v->tile, &v->tiles);
}

/* ---- the widget tiles (pages_part_widgets.md, the folded tiles) ---- */

static void put(const char *s, size_t len, int x, int y)
{
	dg_put(s, len, x, y, DG_WHITE);
}

static void label(const char *s, int x, int y, int width)
{
	dg_label(s, x, y, width, DG_WHITE);
}

static void label_right(const char *s, int x, int y, int width)
{
	dg_label_right(s, x, y, width, DG_WHITE);
}

static void icon(int id, int x, int y)
{
	dg_icon(id, x, y, DG_WHITE);
}

static void placeholder(int bmp, const char *l1, const char *l2, int gap)
{
	dg_placeholder(bmp, l1, l2, gap, box_x, BOX_Y, BOX_W, BOX_H);
}

/* stock (StockWidget_MainPage_init 0x5043b8): container at (tile + 21, 18), a stock each 96 px */
static void tile_stocks(const struct tile_data *t)
{
	const int x = box_x, y = 18;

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
	/* (The G2's code makes a grey line of 312 x 1 between two stocks, at y + 79 and y + 175;
	 * firmware 2.3.2.14 does not draw them: neither its pictures nor its GPU command lists
	 * have them, on the tile or on the page.) */
}

/* calendar (0x505ba0): an event is its title, its place when it has one, its time */
static void tile_calendar(const struct tile_data *t)
{
	int y = 0;

	if (t->state == TILE_NO_LINK) {
		placeholder(BMP_CALENDAR, "Bluetooth disconnected",
			    "Connect to the app to get data", 8);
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
		/* the G2 puts the time of a later event at x 28, and under a place 4 px lower
		 * than the first event's (y + 0x72 against 60) */
		int ty = top + (!loc ? 32 : e == 0 ? 60 : 64);
		int tx = e == 0 ? 32 : 28;

		if (top >= BOX_H) {
			break;
		}
		icon(BMP_CALENDAR, box_x, BOX_Y + top + 2);
		label(t->event[e].title, box_x + 32, BOX_Y + top, 280);
		if (loc) {
			icon(BMP_PIN, box_x, BOX_Y + top + 34);
			label(t->event[e].location, box_x + 32, BOX_Y + top + 32, 283);
		}
		icon(DG_SHAPE + SH_CLOCK, box_x, BOX_Y + ty + 2);
		label(t->event[e].time, box_x + tx, BOX_Y + ty, 287);
		/* what the next event counts from: 32 or 62 after the first event, the time's
		 * icon (2 px under its text) after a later one */
		y = e == 0 ? (loc ? 62 : 32) : ty + 2;
	}
}

/* news (News_Widget_init_Reflash 0x5080d8): an article is its source with its time at the
 * right end, and its headline in up to three lines, 25 px to the next */
static void tile_news(const struct tile_data *t)
{
	int y = 0;

	if (t->state == TILE_WAITING) {
		dg_label_centre("Loading...", 10, box_x, BOX_Y + 114, BOX_W, DG_WHITE);
		return;
	}
	if (t->state != TILE_LIST) {
		int w1 = dg_text_w("No news available");
		int ix = box_x + (BOX_W - (24 + 8 + w1)) / 2;

		icon(BMP_NEWS, ix, BOX_Y + 100 + 2);
		put("No news available", 17, ix + 32, BOX_Y + 100);
		dg_label_centre("Add new sources in the app", 26, box_x, BOX_Y + 130, BOX_W,
				DG_WHITE);
		return;
	}
	for (int i = 0; i < t->n && y <= 250; i++) {
		int tw = dg_text_w(t->news[i].time);
		int lines = 0;

		icon(BMP_NEWS, box_x, BOX_Y + y + 2);
		label_right(t->news[i].time, box_x, BOX_Y + y, BOX_W);
		label(t->news[i].source, box_x + 32, BOX_Y + y, 271 - tw);
		if (y + 32 < 250) {
			lines = dg_para(t->news[i].title, box_x, BOX_Y + y + 32, BOX_W, 3, PITCH,
					true, DG_WHITE);
		}
		y += 32 + (lines ? lines * PITCH - 1 : 0) + 25;
	}
}

/* the QuickList's check box: a ring, or a check mark when the task is done */
void dg_check_box(bool done, int x, int y, uint8_t g)
{
	if (done) {
		static const int8_t mark[][2] = {{6, 12},  {7, 13},  {8, 14},  {9, 15},
						 {10, 14}, {11, 13}, {12, 12}, {13, 11},
						 {14, 10}, {15, 9},  {16, 8},  {17, 7}};

		for (int i = 0; i < ARRAY_SIZE(mark); i++) {
			dg_fill(x + mark[i][0], y + mark[i][1], x + mark[i][0] + 1,
				y + mark[i][1] + 1, g);
		}
		return;
	}
	/* a 10-px ring in the middle of the box */
	dg_frame(x + 7, y + 7, x + 16, y + 16, g);
}

/* QuickList (QuicklistWidget_MainPage_init 0x510a20): tasks of up to two lines and, with a
 * due time, a line for it; 20 px apart */
static void tile_quicklist(const struct tile_data *t)
{
	int y = 0;

	if (t->state != TILE_LIST) {
		placeholder(BMP_NOTE, "No tasks", "You can ask Even AI to remind\nyou of any tasks",
			    4);
		return;
	}
	for (int i = 0; i < t->n; i++) {
		int lines = dg_para(t->task[i].title, 0, 0, 283, 2, ROW_H, false, 0);
		int th = ROW_H * MAX(lines, 1);
		bool due = t->task[i].time[0] != '\0';

		if (y + th + (due ? 28 : 0) + 20 > BOX_H) {
			if (BOX_H - y >= PITCH) {
				dg_check_box(t->task[i].done, box_x, BOX_Y + y + 2, DG_WHITE);
				label(t->task[i].title, box_x + 32, BOX_Y + y, 283);
			}
			break;
		}
		dg_check_box(t->task[i].done, box_x, BOX_Y + y + 2, DG_WHITE);
		dg_para(t->task[i].title, box_x + 32, BOX_Y + y, 283, 2, ROW_H, true, DG_WHITE);
		if (due) {
			label(t->task[i].time, box_x + 32, BOX_Y + y + th, 283);
		}
		y += th + (due ? 28 : 0) + 20;
	}
}

/*
 * note (firmware 2.3.2.14: NoteWidget_init_Reflash 0x57cd96, its column of 315 x 258 at the
 * box): a note is its icon (the push-pin or the note sheet) with its title (cut with "...")
 * and its time at the right end in one line, its summary (or "Enter text") 32 px under that
 * in as many lines as the room below allows, two at most (0x57ccd8); 24 px to the next note,
 * which comes only while a line's room is left. Without notes the note sheet and "No notes
 * available", or without the phone "Bluetooth disconnected" (0x5bb12a).
 */
#define NOTE_COL_H 258
static void tile_note(const struct tile_data *t, bool linked)
{
	int y = 0;

	if (t->state != TILE_LIST) {
		dg_placeholder(BMP_NOTE, linked ? "No notes available" : "Bluetooth disconnected",
			       linked ? "Add notes from the app or your glasses"
				      : "Connect to the app to get data",
			       8, box_x, BOX_Y, BOX_W, NOTE_COL_H);
		return;
	}
	dg_clip(BOX_Y, BOX_Y + NOTE_COL_H - 1);
	for (int i = 0; i < t->n && NOTE_COL_H - y >= PITCH; i++) {
		const struct note_card *nt = &t->note[i];
		const char *sum = nt->summary[0] ? nt->summary : "Enter text";
		int tw = nt->time[0] ? dg_text_w(nt->time) : 60;
		int room = MIN((NOTE_COL_H - y - PITCH - 4) / PITCH, 2);
		int lines = dg_para(sum, 0, 0, BOX_W, 99, PITCH, false, 0);
		int h = PITCH;

		icon(nt->pinned ? DG_SHAPE + SH_PUSHPIN : BMP_NOTE, box_x, BOX_Y + y + 3);
		label_right(nt->time, box_x, BOX_Y + y, BOX_W);
		label(nt->title, box_x + 32, BOX_Y + y, MAX(BOX_W - tw - 44, 0));
		if (room > 0) {
			dg_para(sum, box_x, BOX_Y + y + 32, BOX_W, room, PITCH, true, DG_WHITE);
			/* the summary's label: its lines, or the room's whole when cut */
			h = 32 + (lines > room ? PITCH * room : PITCH * lines - 1);
		}
		y += h + 24;
	}
}

static int shown(enum health_type type)
{
	float v = health_metric(type)->value;

	return v > 0.0f ? (int)v : 0;
}

static void health_goal(int shape, const char *name, enum health_type type, uint32_t dflt_goal,
			int y)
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
	icon(DG_SHAPE + shape, box_x, BOX_Y + y + 2);
	label(buf, box_x + 32, BOX_Y + y, BOX_W - 32);
	lit = (int)(((int64_t)MIN((uint32_t)v, goal) * 312 / goal + 1) / 3 * 3);
	dg_dot_bar(box_x, BOX_Y + y + 36, 312, lit);
}

/* health (0x5138bc): the productivity score; steps and calories with their bars; sleep, heart
 * rate, blood oxygen in three columns */
static void tile_health(void)
{
	const struct health_metric *score = health_metric(HEALTH_PRODUCTIVITY);
	int trend = score->trend == 1 ? BMP_UP : score->trend == 3 ? BMP_DOWN : BMP_FLAT;
	char buf[16];
	int v;

	icon(trend, box_x, BOX_Y + 2);
	label("Productivity score", box_x + 32, BOX_Y, 220);
	v = shown(HEALTH_PRODUCTIVITY);
	snprintf(buf, sizeof(buf), v ? "%d" : "-", v);
	label_right(buf, box_x, BOX_Y, BOX_W);

	health_goal(SH_STEPS, "Steps", HEALTH_STEPS, 10000, 53);
	health_goal(SH_FLAME, "Calories", HEALTH_CALORIES, 2000, 115);

	icon(DG_SHAPE + SH_MOON, box_x, BOX_Y + 188);
	icon(DG_SHAPE + SH_HEART, box_x + 131, BOX_Y + 188);
	icon(DG_SHAPE + SH_DROP, box_x + 262, BOX_Y + 188);
	v = shown(HEALTH_SLEEP);
	snprintf(buf, sizeof(buf), v ? "%d" : "-", v);
	label(buf, box_x, BOX_Y + 218, 130);
	v = shown(HEALTH_HEART_RATE);
	snprintf(buf, sizeof(buf), v ? "%dbpm" : "-bpm", v);
	label(buf, box_x + 131, BOX_Y + 218, 123);
	v = MIN(shown(HEALTH_BLOOD_OXYGEN), 100);
	snprintf(buf, sizeof(buf), v ? "%d%%" : "-%%", v);
	label(buf, box_x + 262, BOX_Y + 218, 53);
}

/* ---- the watch face ---- */

/* x of something w wide in the 200-px face by the layout's alignment (0x5d5cc6) */
static int placed(int align, int w)
{
	return face_x + (align == 0 ? 0 : align == 1 ? FACE_W / 2 - w / 2 : FACE_W - w);
}

/* layout 1 (0x5d4a0c): the date, the battery, the clock in the middle, a complication at
 * each bottom corner */
static void face_1(const struct view *v)
{
	int room = FACE_W - 32; /* what the left complication's text may take */

	put(v->date, strlen(v->date), face_x, DATE_Y);
	battery(face_x + 169, 5, v->battery);
	if (v->layout.clock == 0) {
		clock_pair(v->hour, face_x + DIGIT_X, HOUR_Y);
		clock_pair(v->minute, face_x + DIGIT_X, MIN_Y);
	} else {
		/* clock type 1: "HH:MM" on one line */
		small_clock(v->hour, v->minute, face_x + 44, 116, true);
	}
	if (!v->linked) {
		icon(BMP_BT_OFF, face_x, 262);
		return;
	}
	if (v->layout.comp[1] != 0) {
		int w = dg_text_w(v->comp[1].text);

		put(v->comp[1].text, strlen(v->comp[1].text), face_x + FACE_W - w, 259);
		icon(v->comp[1].icon, face_x + FACE_W - w - 32, 262);
		room -= w + 32 + 8;
	}
	if (v->layout.comp[0] != 0) {
		/* (the G1's wider font: a long text of the app's is cut before it runs into
		 * the right complication) */
		icon(v->comp[0].icon, face_x, 262);
		label(v->comp[0].text, face_x + 32, 259, MAX(room, 0));
	}
}

/* layout 2 (0x5d5f94): the time, the date, the battery and up to three complication rows at
 * the bottom, all on the side its alignment says */
static void face_2(const struct view *v)
{
	int align = v->layout.align;
	int n = MIN(v->layout.n_comp, 3);
	int w = small_clock(v->hour, v->minute, 0, 0, false);

	small_clock(v->hour, v->minute, placed(align, w), 6, true);
	if (v->layout.date) {
		put(v->date, strlen(v->date), placed(align, dg_text_w(v->date)), 42);
	}
	battery(placed(align, 31), v->layout.date ? 72 : 42, v->battery);
	if (!v->linked) {
		icon(BMP_BT_OFF, placed(align, 24), 262);
		return;
	}
	for (int i = 0; i < n; i++) {
		int y = 206 + 28 * (i + 3 - n);
		int x;

		if (v->layout.comp[i] == 0) {
			continue;
		}
		x = placed(align, 32 + dg_text_w(v->comp[i].text));
		icon(v->comp[i].icon, x, y);
		put(v->comp[i].text, strlen(v->comp[i].text), x + 32, y - 1);
	}
}

/* A dot-matrix clock face 26 x 26 at (x, y), our own drawing of what the G2 has as icons:
 * twelve dim dots around, and white dots from the middle out to position `at` (0: twelve
 * o'clock, clockwise). */
static void hand_icon(int x, int y, int at)
{
	/* the twelve positions, 11 px from the middle */
	static const int8_t rim[12][2] = {{0, -11}, {6, -10}, {10, -6}, {11, 0},  {10, 6},  {6, 10},
					  {0, 11},  {-6, 10}, {-10, 6}, {-11, 0}, {-10, -6}, {-6, -10}};

	for (int i = 0; i < 12; i++) {
		dg_fill(x + 12 + rim[i][0], y + 12 + rim[i][1], x + 13 + rim[i][0],
			y + 13 + rim[i][1], DIM);
	}
	for (int k = 0; k <= 3; k++) {
		int dx = rim[at][0] * k / 3, dy = rim[at][1] * k / 3;

		dg_fill(x + 12 + dx, y + 12 + dy, x + 13 + dx, y + 13 + dy, DG_WHITE);
	}
}

/* layout 3 (0x5d6f28): two dot-matrix faces with the hour and the minute hand, the time in
 * text, at the bottom the date and the weather in grey and the battery */
static void face_3(const struct view *v)
{
	const uint8_t grey = 5; /* 0x555555 */
	int align = v->layout.align;
	bool weather = v->layout.temp && v->linked;
	char time[sizeof(v->hour) + sizeof(v->minute)];
	int x = placed(align, 58);

	hand_icon(x, 6, atoi(v->hour) % 12);
	hand_icon(x + 32, 6, atoi(v->minute) / 5);
	snprintf(time, sizeof(time), "%s:%s", v->hour, v->minute);
	put(time, strlen(time), placed(align, dg_text_w(time)), 40);
	if (!v->linked) {
		icon(BMP_BT_OFF, placed(align, 24), 64);
	}
	if (v->layout.date) {
		/* at 226 above the weather line, 246 without it (220 here: the G1's font is
		 * taller than the G2's 19 px) */
		dg_put(v->date, strlen(v->date), placed(align, dg_text_w(v->date)),
		       weather ? 220 : 246, grey);
	}
	if (weather) {
		dg_put(v->line, strlen(v->line), placed(align, dg_text_w(v->line)), 246, grey);
	}
	battery(placed(align, 31), 276, v->battery);
}

/* ---- drawing ---- */

/* dashboard_layout_apply_geo (0x4ff5d6): with widgets the watch face stands on the left and
 * the tiles on the right, or the other way round for RIGHT; alone it stands where the layout
 * says, left, middle or right */
static void geometry(const struct view *v)
{
	bool right = v->layout.pos == 2;

	if (v->widget == DASH_NO_WIDGET) {
		face_x = v->layout.pos * (HUB_CANVAS_W - FACE_W) / 2;
		return;
	}
	face_x = right ? HUB_CANVAS_W - FACE_W : 0;
	tile_x = right ? 0 : HUB_CANVAS_W - TILE_W;
	dots_x = right ? TILE_W + 12 : tile_x - 16;
	box_x = tile_x + 21;
}

/* the main page, into the part of the canvas that begin() set */
static void draw_main(const struct view *v)
{
	geometry(v);
	if (face_x <= win_x1 && face_x + FACE_W > win_x0) {
		if (v->layout.face == 3) {
			face_3(v);
		} else if (v->layout.face == 2) {
			face_2(v);
		} else {
			face_1(v);
		}
	}
	if (v->widget == DASH_NO_WIDGET) {
		return;
	}

	/* the tile dots, centred on the canvas's middle, the one in front white */
	for (int i = 0; i < v->tiles && v->tiles > 1; i++) {
		int y = 142 + 16 * i - 8 * (v->tiles - 1);

		dg_fill(dots_x, y, dots_x + 3, y + 3, i == v->tile ? DG_WHITE : 1);
	}
	dg_frame(tile_x, 0, tile_x + TILE_W - 1, HUB_CANVAS_H - 1, DG_WHITE);
	if (tile_x > win_x1 || tile_x + TILE_W <= win_x0) {
		return;
	}
	/* a widget's box clips what does not fit in its 256 rows */
	dg_clip(BOX_Y, BOX_Y + BOX_H - 1);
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
	case DASH_WIDGET_NOTE:
		tile_note(&v->t, v->linked);
		break;
	default:
		break;
	}
}

/* What the main page shows now, into `view`; `fresh`: with the widget's content read anew.
 * Returns a signature of all of it, never 0. */
static uint32_t view_now(bool fresh)
{
	struct view *v = &view;
	uint32_t gen = dashboard_data_gen();
	uint32_t sig;

	view_get(v);
	/* the widgets' content as of the last change of their data, or of the page shown (a
	 * tile is built again when its page closes) */
	if (fresh || tile_stale || v->widget != drawn_widget || gen != drawn_gen ||
	    dashboard_view()->page != drawn_page) {
		tile_get(v->widget, &drawn_tile);
		tile_stale = false;
		drawn_widget = v->widget;
		drawn_gen = gen;
		drawn_page = dashboard_view()->page;
	}
	memcpy(&v->t, &drawn_tile, sizeof(v->t));
	sig = crc32_ieee((const uint8_t *)v, sizeof(*v));
	sig = crc32_ieee_update(sig, (const uint8_t *)&gen, sizeof(gen));
	return sig | 1;
}

void dashboard_g2_draw(bool force)
{
	uint32_t sig = view_now(force);

	if (dashboard_view()->page != DASH_PAGE_MAIN) {
		sig = (sig ^ dashboard_page_signature()) | 1; /* 0 is "nothing drawn" */
	}
	if (!force && sig == drawn_sig) {
		return;
	}
	drawn_sig = sig;
	/* drawn whole into the frame buffer (the panel gets the page whole afterwards), then
	 * sent at once */
	clear_showing_notification_on_gui();
	dg_begin();
	if (dashboard_view()->page != DASH_PAGE_MAIN) {
		dashboard_page_draw();
	} else {
		draw_main(&view);
	}
	set_showing_notification_on_gui();
	reflash_fb_data_to_lcd(get_dashboard_state()->panel.current_row,
			       get_dashboard_state()->panel.current_column, 0, 0, PANEL_WIDTH - 1,
			       PANEL_FB_ROWS - 1);
}

/* ---- the dashboard behind a page that lies over it (ui/hub/hub_draw.c) ---- */

uint32_t dashboard_backdrop_now(void)
{
	uint32_t sig;

	if (hub_owner() == SID_ONBOARDING) {
		return onboarding_picture_now();
	}
	behind = true;
	sig = view_now(false);
	behind = false;
	return sig;
}

void dashboard_backdrop_draw(int x0, int y0, int x1, int y1, bool dim)
{
	begin(x0, y0, x1, y1);
	if (hub_owner() == SID_ONBOARDING) {
		onboarding_picture_draw();
		return;
	}
	dimmed = dim;
	draw_main(&view);
	dimmed = false;
}

void dashboard_demo_draw(const struct dg_demo *d, uint8_t opa)
{
	struct view *v = &view;
	int n = MIN(d->n, MAX_STOCKS);

	/* (view is the real dashboard's, which reads it anew before it draws) */
	memset(v, 0, sizeof(*v));
	copy(v->date, sizeof(v->date), d->date);
	copy(v->hour, sizeof(v->hour), d->hour);
	copy(v->minute, sizeof(v->minute), d->minute);
	v->battery = d->battery;
	v->linked = 1;
	v->layout.face = 1;
	v->layout.n_comp = 2;
	v->layout.comp[0] = 1;
	v->layout.comp[1] = 4;
	v->comp[0].icon = weather_icon_to_bitmap(d->weather);
	copy(v->comp[0].text, sizeof(v->comp[0].text), d->temp);
	v->comp[1].icon = BMP_BELL;
	copy(v->comp[1].text, sizeof(v->comp[1].text), d->unread);
	v->widget = d->widget;
	v->tiles = 1;
	v->t.n = n;
	for (int i = 0; i < n; i++) {
		const struct dg_demo_row *r = &d->row[i];

		if (d->widget == 0) {
			copy(v->t.news[i].source, sizeof(v->t.news[i].source), r->a);
			copy(v->t.news[i].time, sizeof(v->t.news[i].time), r->b);
			copy(v->t.news[i].title, sizeof(v->t.news[i].title), r->c);
		} else {
			v->t.stock[i].trend = r->trend;
			copy(v->t.stock[i].code, sizeof(v->t.stock[i].code), r->a);
			copy(v->t.stock[i].price, sizeof(v->t.stock[i].price), r->b);
			copy(v->t.stock[i].company, sizeof(v->t.stock[i].company), r->c);
			copy(v->t.stock[i].change, sizeof(v->t.stock[i].change), r->d);
		}
	}
	opacity = opa;
	draw_main(v);
	clip_y0 = win_y0;
	clip_y1 = win_y1;
}

/* ---- gestures (the right lens) ---- */

static char gesture_buf[8];
static struct k_msgq gesture_q = Z_MSGQ_INITIALIZER(gesture_q, gesture_buf, 1, sizeof(gesture_buf));

/* the dashboard opens or closes: nothing is on the panel, no gesture waits, and it is the
 * main page that shows next */
void dashboard_g2_forget(void)
{
	drawn_sig = 0;
	tile_stale = true;
	k_msgq_purge(&gesture_q);
	dashboard_page_leave();
}

void dashboard_gesture(enum dash_gesture g)
{
	uint8_t b = g;

	if (k_msgq_put(&gesture_q, &b, K_NO_WAIT) == 0) {
		display_inputEvent(0, 1);
	}
}

bool dashboard_page_open(void)
{
	return dashboard_view()->page != DASH_PAGE_MAIN;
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
	uint8_t widget = dashboard_tile(&tile, &tiles);

	if (g == DASH_G_CLICK) {
		dashboard_page_enter(widget);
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
		if (is_master() != 1) {
			continue;
		}
		if (dashboard_page_open()) {
			dashboard_page_gesture(g);
		} else {
			main_gesture(g);
		}
	}
}
