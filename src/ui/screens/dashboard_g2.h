/*
 * The G2-style dashboard's drawing primitives (dashboard_g2.c), shared by its main page and the
 * widgets' pages (dashboard_pages.c). Everything is in canvas pixels (576 x 288) and goes to the
 * frame buffer only; a grey level is 0..15 (DG_WHITE: the G2's 0xFFFFFF).
 */
#ifndef G1_DASHBOARD_G2_H_
#define G1_DASHBOARD_G2_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DG_WHITE 15
#define DG_UNDER 3  /* white of the dashboard under another app (0x333333) */
#define DG_DIM   4  /* about the G2's 25 % grey (0x444444, bar masks) */
#define DG_LINE  2  /* separators, scroll bars (0x222222, 0x555555 at half opacity) */
#define DG_ROW_H 27 /* a line of the G2's 27-px font */
#define DG_PITCH 28 /* its line pitch in wrapped text (line_space 1) */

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

/* our own drawings for the icons the G1 has none of (16 px wide, in the G2's 24 x 24 box) */
enum dg_shape {
	SH_HEART,
	SH_STEPS,
	SH_FLAME,
	SH_DROP,
	SH_MOON,
	SH_SUNSET,
	SH_SUNRISE,
	SH_UMBRELLA,
	SH_CLOCK,
	SH_REFRESH,
	SH_SHEET,
	SH_PUSHPIN,
	SH_COUNT,
};
/* an icon of either kind in one byte: a G1 bitmap, or DG_SHAPE + a shape */
#define DG_SHAPE 0x80

/* Starts a picture: the frame buffer cleared, nothing clipped. */
void dg_begin(void);
/* Only the rows y0..y1 are drawn from now on (a scrolled page's window). */
void dg_clip(int y0, int y1);
void dg_fill(int x0, int y0, int x1, int y1, uint8_t g);
/* a 1-px frame, its corners rounded with radius 6 and anti-aliased as a G2's */
void dg_frame(int x0, int y0, int x1, int y1, uint8_t g);
/* an icon (a G1 bitmap id or DG_SHAPE + shape) centred in the 24 x 24 box at (x, y) */
void dg_icon(int id, int x, int y, uint8_t g);
int dg_text_w(const char *s);
/* One line of s in `width` px, LVGL's way; returns its bytes, *next: where the next starts. */
size_t dg_wrap(const char *s, int width, const char **next);
/* bytes s[0..len) on one line at (x, y) */
void dg_put(const char *s, size_t len, int x, int y, uint8_t g);
/* one line, cut with "..." when wider than the box (LVGL's DOT mode) */
void dg_label(const char *s, int x, int y, int width, uint8_t g);
void dg_label_right(const char *s, int x, int y, int width, uint8_t g);
void dg_label_centre(const char *s, size_t len, int x, int y, int width, uint8_t g);
/* Wrapped text, at most max_lines (the last cut with "..." when there is more), lines `pitch`
 * apart; draw false only counts. Returns the lines. */
int dg_para(const char *s, int x, int y, int width, int max_lines, int pitch, bool draw, uint8_t g);
/* the QuickList's check box in the 24 x 24 box at (x, y): a ring, or a check mark */
void dg_check_box(bool done, int x, int y, uint8_t g);
/* a task's due time (0x50d46a): "Today, 09:30", by its eQuicklistTsType */
void dg_due_text(char *out, size_t size, int64_t utc, uint8_t type);
/* the G2's progress bar: three rows of 2 x 2 px dots, 3 px apart; the part past `lit` dim */
void dg_dot_bar(int x, int y, int w, int lit);
/* the placeholder of an empty widget: [icon] line 1 in a row, line 2 centred below with `gap`,
 * the block in the middle of the box x, y, w, h */
void dg_placeholder(int icon, const char *l1, const char *l2, int gap, int x, int y, int w, int h);
/* "09:41", "09:41 AM" or, for a day before today, "11/14" (the widgets' time text, 0x5080d8)
 * of a UTC time in seconds */
void dg_time_text(char *out, size_t size, int64_t utc);

/* dashboard_pages.c: the widget's page that is open, drawn whole into the frame buffer */
void dashboard_page_draw(void);
/* ... and a value that changes with whatever it shows */
uint32_t dashboard_page_signature(void);
/* a gesture for the page that is open (the right lens, the display thread) */
void dashboard_page_gesture(uint8_t g);
/* a click on the main page: the widget of the tile in front opens */
void dashboard_page_enter(uint8_t widget);
/* the dashboard closes: so does the page */
void dashboard_page_leave(void);

/*
 * The dashboard behind a hub page that lies over it (HUB_PF_BACKDROP, ui/hub/hub.h): its main
 * page as it would show now, drawn into the frame buffer under the page's containers. Display
 * thread. dashboard_backdrop_now() reads what it shows (the clock, the tile in front, the
 * widget's data) and returns a value that changes with any of it; dashboard_backdrop_draw()
 * then draws what was read into the canvas rectangle x0..x1, y0..y1 (nothing is cleared or sent
 * to the panel), `dim`: darkened as a G2 darkens the dashboard under another app (white at
 * DG_UNDER).
 */
uint32_t dashboard_backdrop_now(void);
void dashboard_backdrop_draw(int x0, int y0, int x1, int y1, bool dim);

/*
 * The onboarding's page (ui_onboarding.c) is drawn as such a backdrop of its own: while it is
 * the hub's page, the two functions above draw the onboarding's picture instead.
 *
 * Its mock dashboard (a G2's 0x4bc27c): the main page as draw_main() draws it, with a demo's
 * content instead of the glasses' own: watch face 1 with the clock, the date, the battery,
 * the temperature and the unread count, the demo's widget on the tile (0 news, 1 stocks;
 * rows: news source, time, title / stock code, price, company, change). No tile dots: the
 * mock has its own. Every grey at opa / 255.
 */
struct dg_demo_row {
	const char *a, *b, *c, *d;
	uint8_t trend;
};
struct dg_demo {
	const char *date, *hour, *minute, *temp, *unread;
	uint8_t battery, weather, widget, n;
	const struct dg_demo_row *row;
};
void dashboard_demo_draw(const struct dg_demo *d, uint8_t opa);
/* What dg_* draws from now on until the next picture begins: every grey at opa / 255 (a
 * G2's object opacity over black). */
void dg_opacity(uint8_t opa);

#endif /* G1_DASHBOARD_G2_H_ */
