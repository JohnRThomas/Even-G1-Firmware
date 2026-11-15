/*
 * The dashboard's main page as a G2 draws it, on the whole 576 x 288 canvas (firmware 2.3.0.24:
 * dashboard init 0x501444, watchface layout 1 0x5d4a0c, the widget tiles; rendering_spec.md
 * section 4.8 and part (c)):
 *
 *   the date at the top left, the battery beside it; the clock, hour above minute, in big
 *   digits; the weather and the unread count at the bottom left; the tile dots; the widget of
 *   the tile in front on the right, in a frame of 352 x 288 (1 px, radius 6). Without a widget
 *   the clock stands alone in the middle.
 *
 * The G2's 62-px digits are the G1's dashboard clock digits drawn 8 / 3 times as large. Our text
 * font is the G1's 26 px one. A pass draws only when something it shows has changed (a
 * signature of all of it): the screen task asks every display tick.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/crc.h>
#include "main.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "comm/g2/svc_lists.h"
#include "drivers/display/jbd_panel_flush.h"
#include "drivers/display/panel_fb.h"
#include "services/notifications/notify.h"
#include "system/clock.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/screens/dashboard.h"
#include "util/date.h"

/* the G2's places (canvas pixels) */
#define TILE_X0   224
#define TILE_W    352
#define TILE_PAD  20
#define DIGIT_X   42
#define HOUR_Y    70
#define MIN_Y     156
#define DOTS_X    208
#define DOTS_Y    110
#define ROW_H     27
#define CLOCK_FONT 2 /* the G1's 39-px clock digits */

/* dashboard_ts.news_mode (svc_dashboard.c): the list is in, there is no feed */
#define NEWS_SHOWN 2
#define NEWS_NONE  4

static uint32_t drawn_sig; /* the signature of what is on the panel, 0: nothing */
/* the widget as it was last drawn: its text changes with a redraw the data asks for, not
 * with each pass (a set of quotes shows when the last of them is in, as on a G2) */
static uint8_t drawn_widget = DASH_NO_WIDGET;
static char drawn_body[400];
static uint32_t drawn_health;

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

/* a 1-px frame, its corners rounded with radius r */
static void frame(int x0, int y0, int x1, int y1, int r, uint8_t g)
{
	/* quarter circles of radius 6: the inset of each row from the corner */
	static const uint8_t inset[] = {6, 3, 2, 1, 1, 0};

	for (int x = x0 + r; x <= x1 - r; x++) {
		px(x, y0, g);
		px(x, y1, g);
	}
	for (int y = y0 + r; y <= y1 - r; y++) {
		px(x0, y, g);
		px(x1, y, g);
	}
	for (int i = 0; i < r && i < ARRAY_SIZE(inset); i++) {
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

static void fill(int x0, int y0, int x1, int y1, uint8_t g)
{
	for (int y = y0; y <= y1; y++) {
		for (int x = x0; x <= x1; x++) {
			px(x, y, g);
		}
	}
}

/* the clock font's digits drawn DIGIT_NUM / DIGIT_DEN times as large (its 23-px digits to the
 * G2's 62); returns the width */
#define DIGIT_NUM 8
#define DIGIT_DEN 3

static int big_digits(const char *s, int x, int y)
{
	int x0 = x;

	for (; *s; s++) {
		const uint8_t *data = NULL;
		int w, h;

		if (resource_manger_get(CLOCK_FONT, (uint8_t)*s, &w, &h, &data, NULL) != 0 ||
		    data == NULL) {
			continue;
		}
		for (int dy = 0; dy < h * DIGIT_NUM / DIGIT_DEN; dy++) {
			const uint8_t *row = data + (dy * DIGIT_DEN / DIGIT_NUM) * (w / 2);

			for (int dx = 0; dx < w * DIGIT_NUM / DIGIT_DEN; dx++) {
				int sx = dx * DIGIT_DEN / DIGIT_NUM;
				uint8_t g = sx & 1 ? row[sx >> 1] & 0x0f : row[sx >> 1] >> 4;

				if (g != 0) {
					px(x + dx, y + dy, g);
				}
			}
		}
		x += w * DIGIT_NUM / DIGIT_DEN + 6;
	}
	return x - x0;
}

static void text(const char *s, int x0, int y0, int x1, int y1, uint32_t lines)
{
	int ox = gui_screen_x_offset();

	gui_utf_draw(0, s, 0, ox + x0, y0, ox + x1, y1, lines, 0, 0, NULL, 0);
}

/* ---- what is shown ---- */

struct view {
	char date[24];
	char hour[8];
	char minute[8];
	char battery[8];
	char weather[12];
	char unread[8];
	uint8_t weather_icon;
	uint8_t widget;
	uint8_t tile;
	uint8_t tiles;
	char body[400]; /* the widget's text; the health widget draws its own */
};

/* the title of a news article: its text up to the line it ends at */
static size_t news_title(const struct news_item *it, char *out, size_t size)
{
	const char *nl = strchr(it->text, '\n');
	size_t n = nl ? (size_t)(nl - it->text) : strlen(it->text);

	return snprintf(out, size, "%.*s", (int)n, it->text);
}

static void widget_text(struct view *v)
{
	char *b = v->body;
	size_t n = 0, cap = sizeof(v->body);

	b[0] = '\0';
	switch (v->widget) {
	case 0: /* news: the article in front, its source; shown once the five are in */
		if (get_dashboard_state()->dashboard_ts->news_mode != NEWS_SHOWN) {
			snprintf(b, cap, "News\n%s",
				 get_dashboard_state()->dashboard_ts->news_mode == NEWS_NONE
					 ? "Add more sources in the app"
					 : "Loading...");
			return;
		}
		for (int i = 0; i < ARRAY_SIZE(news_items); i++) {
			const struct news_item *it = &news_items[(news_index + i) % ARRAY_SIZE(news_items)];

			if (it->valid) {
				n += snprintf(b + n, cap - n, "News\n");
				n += news_title(it, b + n, cap - n);
				snprintf(b + n, cap - n, "\n%s", it->source);
				return;
			}
		}
		snprintf(b, cap, "News\nNo news yet");
		break;
	case 1: /* stocks: a line each */
		n += snprintf(b, cap, "Stocks");
		for (int i = 0; i < ARRAY_SIZE(stock_items) && n < cap; i++) {
			if (stock_items[i].valid) {
				n += snprintf(b + n, cap - n, "\n%s %s %s", stock_items[i].code,
					      stock_items[i].price, stock_items[i].change_rate);
			}
		}
		break;
	case 2: /* schedule: the events, time first */
		n += snprintf(b, cap, "Schedule");
		for (int i = 0; i < ARRAY_SIZE(schedule_items) && n < cap; i++) {
			if (schedule_items[i].valid) {
				n += snprintf(b + n, cap - n, "\n%s %s", schedule_items[i].time,
					      schedule_items[i].title);
			}
		}
		break;
	case 4: /* quicklist: the first tasks */
		n += snprintf(b, cap, "Quicklist");
		for (uint8_t i = 0; i < quicklist_count() && i < 7 && n < cap; i++) {
			n += snprintf(b + n, cap - n, "\n%s", quicklist_line(i));
		}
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
	int unread = count_unread_messages();
	int hour;

	memset(v, 0, sizeof(*v));
	timestamp_to_date(get_date(), &d);
	snprintf(v->date, sizeof(v->date), "%s %d",
		 get_string(day_of_week(d.year, d.month, d.day) + 40), d.day);
	hour = d.hour;
	if (!is_24h) {
		hour = hour % 12 == 0 ? 12 : hour % 12;
	}
	snprintf(v->hour, sizeof(v->hour), "%02d", hour);
	snprintf(v->minute, sizeof(v->minute), "%02d", d.minute);
	snprintf(v->battery, sizeof(v->battery), "%d%%", gs->battery_info[0]);
	if (db->weather_icon != 0 && db->weather_icon != 0xff) {
		int t = gs->dashboard_ts->temp_unit == 0 ? db->temperature
							  : db->temperature * 9 / 5 + 32;

		v->weather_icon = db->weather_icon;
		snprintf(v->weather, sizeof(v->weather), "%d%s", t,
			 gs->dashboard_ts->temp_unit == 0 ? "\xc2\xb0" "C" : "\xc2\xb0" "F");
	}
	if (unread > 0) {
		snprintf(v->unread, sizeof(v->unread), unread > 10 ? "10+" : "%d", unread);
	}
	v->widget = dashboard_tile(&v->tile, &v->tiles);
}

/* ---- drawing ---- */

static void draw(const struct view *v)
{
	bool tile = v->widget != DASH_NO_WIDGET;
	/* without a widget the clock stands in the middle of the canvas */
	int dx = tile ? 0 : (HUB_CANVAS_W - 200) / 2;

	/* the frame buffer only: the panel gets the page whole afterwards */
	clean_fb_data(get_dashboard_state()->panel.panel_buffer, 0, 0, 0, PANEL_WIDTH - 1,
		      PANEL_FB_ROWS - 1);
	text(v->date, dx, 0, dx + 120, ROW_H, 1);
	text(v->battery, dx + 130, 0, dx + 200, ROW_H, 1);
	big_digits(v->hour, dx + DIGIT_X, HOUR_Y);
	big_digits(v->minute, dx + DIGIT_X, MIN_Y);
	if (v->weather_icon) {
		gui_bmp_bitmap_draw(weather_icon_to_bitmap(v->weather_icon),
				    gui_screen_x_offset() + dx, 258, 0, 0, 0);
		text(v->weather, dx + 32, 259, dx + 100, 259 + ROW_H, 1);
	}
	if (v->unread[0]) {
		gui_utf_draw_align_right(0, v->unread, 0, gui_screen_x_offset() + dx + 100, 259,
					 gui_screen_x_offset() + dx + 200, 259 + ROW_H, 1, 0, 0,
					 NULL, 0);
	}
	if (!tile) {
		return;
	}
	/* the tile dots, the one in front white */
	for (int i = 0; i < v->tiles && v->tiles > 1; i++) {
		fill(DOTS_X, DOTS_Y + 10 * i, DOTS_X + 3, DOTS_Y + 10 * i + 3,
		     i == v->tile ? 15 : 4);
	}
	frame(TILE_X0, 0, TILE_X0 + TILE_W - 1, HUB_CANVAS_H - 1, 6, 15);
	if (v->widget == 3) {
		int ox = gui_screen_x_offset();

		dashboard_health_draw(ox + TILE_X0 + TILE_PAD, 16,
				      ox + TILE_X0 + TILE_W - TILE_PAD, HUB_CANVAS_H - 16);
	} else {
		text(v->body, TILE_X0 + TILE_PAD, 16, TILE_X0 + TILE_W - TILE_PAD,
		     HUB_CANVAS_H - 16, 9);
	}
}

void dashboard_g2_draw(bool force)
{
	struct view v;
	uint32_t sig;

	view_get(&v);
	if (force || drawn_sig == 0 || v.widget != drawn_widget) {
		widget_text(&v);
		memcpy(drawn_body, v.body, sizeof(drawn_body));
		drawn_widget = v.widget;
	} else {
		memcpy(v.body, drawn_body, sizeof(v.body));
	}
	sig = crc32_ieee((const uint8_t *)&v, sizeof(v));
	if (v.widget == 3) {
		/* the health widget's numbers, as of the last redraw the data asked for */
		if (force || drawn_sig == 0) {
			drawn_health = 0;
			for (uint8_t t = HEALTH_STEPS; t <= HEALTH_PRODUCTIVITY; t++) {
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
	draw(&v);
	set_showing_notification_on_gui();
	reflash_fb_data_to_lcd(get_dashboard_state()->panel.current_row,
			       get_dashboard_state()->panel.current_column, 0, 0, PANEL_WIDTH - 1,
			       PANEL_FB_ROWS - 1);
}

void dashboard_g2_forget(void)
{
	drawn_sig = 0;
}
