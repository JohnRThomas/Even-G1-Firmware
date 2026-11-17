/*
 * The dashboard's widget pages as a G2 draws them: a click on the main page widens the tile in
 * front to the whole 576 x 288 canvas (the "focus frame": 1 px white, radius 6) and builds the
 * widget's page in it (firmware 2.3.0.24: Dashboard_InputEventWarp 0x500bf8 -> 0x500338;
 * ai_helpers/fw2/g2fw/notes/pages_part_widgets.md and pages_part_ql.md):
 *
 *   stocks     three quotes a page with their charts, page dots (0x503894, 0x5176c4)
 *   calendar   every event with its place and time, scrolled by lines (0x507058)
 *   health     two pages: the numbers with their goals and averages, the insights (0x5147a8)
 *   news       the list of the articles as cards, the one in focus framed (0x50c758), and an
 *              article with its text scrolled by lines (0x509ba0)
 *   quicklist  the tasks, the one in focus framed; a click ticks it (0x512d78)
 *   note       (firmware 2.3.2.14) the Note app's list of notes and a note's page, a hub page
 *              over the dashboard (comm/g2/svc_note.c: note_dashboard_open())
 *
 * The pages are views of the dashboard screen: dashboard_g2.c draws the one that is open in
 * place of the main page, on both lenses from the same view (struct dash_view) and the same
 * data. The gestures are the right lens's; it changes the view, gives it to the left lens and
 * tells the app (comm/g2/svc_dashboard.c).
 *
 * The G1 has no swipe: "next" is the tap on the left bar. Where a G2 stops at an end (the last
 * page, the bottom of a text, the last row) the next tap goes back to the start. What still
 * differs from a real G2 is listed in REAL-G2-DIFFERENCES.md.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include "main.h"
#include "comm/ble/ble_link.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "comm/g2/svc_lists.h"
#include "comm/g2/svc_note.h"
#include "system/clock.h"
#include "ui/hub/hub.h"
#include "ui/screens/dashboard.h"
#include "ui/screens/dashboard_g2.h"

#define W            HUB_CANVAS_W
#define H            HUB_CANVAS_H
#define ROW_H        DG_ROW_H
#define PITCH        DG_PITCH
/* a slide of a G2 scrolls a text by the lines its distance covers; a tap scrolls this many */
#define STEP         (4 * PITCH)
/* how long the app has to answer the request for newer news (the G2: 600 ticks of its news
 * page, about 10 s), and how long the notice of its failure stays */
#define NEWS_WAIT_MS 10000

static int64_t news_asked_ms; /* the right lens: when the app was asked for newer news */
static int16_t ql_scroll;     /* the quicklist's rows scrolled, px */

static void frame(void)
{
	dg_frame(0, 0, W - 1, H - 1, DG_WHITE);
}

/* n page dots in a column at x, around the row cy: 4 x 4, `pitch` apart, the current one
 * white, the others at `dim` */
static void page_dots(int x, int y, int n, int pitch, int current, uint8_t dim)
{
	for (int i = 0; i < n; i++) {
		dg_fill(x, y + pitch * i, x + 3, y + pitch * i + 3, i == current ? DG_WHITE : dim);
	}
}

/* a scroll bar 2 px wide at x: the thumb `len` long in the track y0..y0 + track - 1, at
 * `pos` of `range` */
static void scroll_bar(int x, int y0, int track, int len, int pos, int range)
{
	int y = y0 + (range > 0 ? (track - len) * MIN(pos, range) / range : 0);

	dg_fill(x, y, x + 1, y + len - 1, DG_LINE);
}

/* ---- stocks (stock_ext_WidgetPage_Create 0x503894) ---- */

static int stock_count(void)
{
	int n = 0;

	while (n < ARRAY_SIZE(stock_items) && stock_items[n].valid) {
		n++;
	}
	return n;
}

static int stock_pages(void)
{
	return MAX((stock_count() + 2) / 3, 1);
}

/* the chart at (x, y): the run of each column and the dashed line of the reference price
 * (draw_stock_bmp_by_index 0x5176c4) */
static void stock_chart(const struct stock_item *it, int x, int y)
{
	if (it->chart_w == 0) {
		return;
	}
	for (int c = 0; c < STOCK_CHART_W; c++) {
		if (c % 8 < 6) {
			dg_fill(x + c, y + 61 - it->chart_ref, x + c, y + 61 - it->chart_ref,
				DG_WHITE);
		}
		if (c < it->chart_w) {
			dg_fill(x + c, y + 61 - it->chart[c][1], x + c, y + 61 - it->chart[c][0],
				DG_WHITE);
		}
	}
}

static void draw_stocks(const struct dash_view *v)
{
	const int x = 21, y = 18; /* the scroll frame: (20, 17) in the focus frame */
	int pages = stock_pages();
	int page = MIN(v->index, pages - 1);
	int count = stock_count();
	int dots = pages >= 2 ? 10 : 0; /* the texts on the right make room for the dots */

	frame();
	if (count == 0) {
		dg_placeholder(BMP_STOCKS, "No stocks", "Add your favorite stocks in the app", 4, x,
			       y, 539, 254);
		return;
	}
	for (int s = 0; s < 3 && 3 * page + s < count; s++) {
		const struct stock_item *it = &stock_items[3 * page + s];
		int y0 = y + 96 * s;
		int trend = it->change_status;

		dg_icon(trend == 1   ? BMP_UP
			: trend == 2 ? BMP_DOWN
				     : BMP_FLAT,
			x, y0 + 3, DG_WHITE);
		dg_label(it->code, x + 32, y0, 226, DG_WHITE);
		dg_label(it->company, x, y0 + 34, 240, DG_WHITE);
		stock_chart(it, x + 258, y0);
		dg_label_right(it->price[0] ? it->price : "-", x + 407 - dots, y0, 132, DG_WHITE);
		dg_label_right(it->change_rate[0] ? it->change_rate : "-", x + 446 - dots, y0 + 34,
			       93, DG_WHITE);
	}
	if (pages >= 2) {
		/* stock_create_page_dots (0x505208): x 559 in the frame, 12 px apart */
		page_dots(560, 18 + (254 - (12 * pages - 8)) / 2, pages, 12, page, 1);
	}
}

/* ---- calendar (0x507058) ---- */

#define CAL_Y 17  /* the window: (0, 16) in the focus frame, 256 high */
#define CAL_H 256

static int calendar_height(void)
{
	int h = 0;

	for (int i = 0; i < ARRAY_SIZE(schedule_items); i++) {
		if (schedule_items[i].valid) {
			h += schedule_items[i].location[0] ? 112 : 84;
		}
	}
	return h;
}

/* how far a text `height` high scrolls in a window of `window`: whole lines */
static int scroll_max(int height, int window)
{
	return height > window ? ROUND_UP(height - window, PITCH) : 0;
}

static void draw_calendar(const struct dash_view *v)
{
	int height = calendar_height();
	int y = CAL_Y - MIN(v->scroll, scroll_max(height, CAL_H));

	frame();
	if (height == 0) {
		/* the placeholders of the tile, 98 px down the box (20, 16) 539 x 256 */
		const char *l1 = !link_active()                 ? "Bluetooth disconnected"
				 : dashboard_calendar_allowed() ? "No upcoming events"
								: "No calendar";
		const char *l2 = !link_active() ? "Connect to the app to get data"
				 : dashboard_calendar_allowed()
					 ? NULL
					 : "Please link you calendar in the app";

		dg_placeholder(BMP_CALENDAR, l1, l2, 8, 21, CAL_Y + 98, 539, l2 ? 62 : ROW_H);
		return;
	}
	dg_clip(CAL_Y, CAL_Y + CAL_H - 1);
	for (int i = 0; i < ARRAY_SIZE(schedule_items); i++) {
		const struct schedule_item *it = &schedule_items[i];
		bool loc = it->location[0] != '\0';
		int ty = y + (loc ? 60 : 32);

		if (!it->valid) {
			continue;
		}
		dg_icon(BMP_CALENDAR, 21, y + 2, DG_WHITE);
		dg_label(it->title, 53, y, 507, DG_WHITE);
		if (loc) {
			dg_icon(BMP_PIN, 21, y + 34, DG_WHITE);
			dg_label(it->location, 53, y + 32, 507, DG_WHITE);
		}
		dg_icon(DG_SHAPE + SH_CLOCK, 21, ty + 2, DG_WHITE);
		dg_label(it->time, 53, ty, 507, DG_WHITE);
		y += loc ? 112 : 84;
	}
	if (height > CAL_H) {
		/* 2 px at x 564 of the window, the thumb max(20, 65536 / height) long */
		scroll_bar(565, CAL_Y, CAL_H, MAX(20, 65536 / height), v->scroll, height - CAL_H);
	}
	dg_clip(0, H - 1);
}

/* ---- health (0x5147a8) ---- */

#define HP_X 21 /* a page: (20, 0) in the scroll container at (0, 16), 536 x 256 */
#define HP_Y 17
#define HP_W 536

static int shown(enum health_type type)
{
	float v = health_metric(type)->value;

	return v > 0.0f ? (int)v : 0;
}

/* a metric with a goal: its icon and "Steps 1234", the goal dim at the right end, the bar */
static void health_goal(int shape, const char *name, enum health_type type, uint32_t dflt_goal,
			int y)
{
	uint32_t goal = health_metric(type)->goal ? health_metric(type)->goal : dflt_goal;
	int v = shown(type);
	char buf[24];

	snprintf(buf, sizeof(buf), v ? "%s %d" : "%s -", name, v);
	dg_icon(DG_SHAPE + shape, HP_X, HP_Y + y + 2, DG_WHITE);
	dg_label(buf, HP_X + 32, HP_Y + y, 380, DG_WHITE);
	snprintf(buf, sizeof(buf), "%u", goal);
	dg_label_right(buf, HP_X, HP_Y + y, HP_W, DG_DIM);
	dg_dot_bar(HP_X, HP_Y + y + 36, HP_W,
		   (int)(((int64_t)MIN((uint32_t)v, goal) * HP_W / goal + 1) / 3 * 3));
}

/* the icon of the metric an insight is about */
static int insight_icon(uint8_t type)
{
	static const uint8_t shape[] = {
		[HEALTH_STEPS] = SH_STEPS,       [HEALTH_CALORIES] = SH_FLAME,
		[HEALTH_SLEEP] = SH_MOON,        [HEALTH_HEART_RATE] = SH_HEART,
		[HEALTH_BLOOD_OXYGEN] = SH_DROP, [HEALTH_HRV] = SH_HEART,
	};

	if (type == HEALTH_PRODUCTIVITY || type == HEALTH_TEMPERATURE ||
	    type >= ARRAY_SIZE(shape)) {
		return BMP_FLAT;
	}
	return DG_SHAPE + shape[type];
}

static void draw_health(const struct dash_view *v)
{
	const struct health_metric *score = health_metric(HEALTH_PRODUCTIVITY);
	const struct health_metric *m;
	char buf[32];
	int n;

	frame();
	/* the page dots: two, 12 px apart, at the right edge's middle */
	page_dots(563, 136, 2, 12, v->index ? 1 : 0, DG_DIM);
	if (v->index != 0) {
		/* the insights: up to five lines of text, 24 px apart, each with its icon; or
		 * that there are none */
		uint8_t status, type;
		int y = HP_Y;

		n = health_insights(&status);
		if (n == 0) {
			const char *s =
				status == HEALTH_HL_ALL_NORMAL
					? "Looking good, stay steady and focused"
					: "Still gathering your health insights, please check "
					  "again later.";
			int lines = dg_para(s, 0, 0, HP_W, 4, ROW_H, false, 0);
			const char *next;

			/* LVGL's middle of the page's 256 rows */
			y = HP_Y + 256 / 2 - lines * ROW_H / 2;
			for (; *s; s = next, y += ROW_H) {
				size_t len = dg_wrap(s, HP_W, &next);

				dg_label_centre(s, len, HP_X, y, HP_W, DG_WHITE);
			}
			return;
		}
		dg_clip(HP_Y, HP_Y + 255);
		for (int i = 0; i < n; i++) {
			const char *s = health_insight(i, &type);

			dg_icon(insight_icon(type), HP_X, y + 2, DG_WHITE);
			y += dg_para(s, HP_X + 32, y, 504, 9, ROW_H, true, DG_WHITE) * ROW_H + 24;
		}
		dg_clip(0, H - 1);
		return;
	}
	dg_icon(score->trend == 1   ? BMP_UP
		: score->trend == 3 ? BMP_DOWN
				    : BMP_FLAT,
		HP_X, HP_Y + 2, DG_WHITE);
	dg_label("Productivity score", HP_X + 32, HP_Y, 400, DG_WHITE);
	n = shown(HEALTH_PRODUCTIVITY);
	snprintf(buf, sizeof(buf), n ? "%d" : "-", n);
	dg_label_right(buf, HP_X, HP_Y, HP_W, DG_WHITE);

	health_goal(SH_STEPS, "Steps", HEALTH_STEPS, 10000, 53);
	health_goal(SH_FLAME, "Calories", HEALTH_CALORIES, 2000, 115);

	/* sleep: the score, below it the time slept */
	m = health_metric(HEALTH_SLEEP);
	dg_icon(DG_SHAPE + SH_MOON, HP_X, HP_Y + 191, DG_WHITE);
	n = shown(HEALTH_SLEEP);
	snprintf(buf, sizeof(buf), n ? "%d" : "-", n);
	dg_label(buf, HP_X + 32, HP_Y + 189, 163, DG_WHITE);
	if (m->duration == 0) {
		snprintf(buf, sizeof(buf), "-h -m");
	} else {
		snprintf(buf, sizeof(buf), "%uh %um", m->duration / 3600, m->duration % 3600 / 60);
	}
	dg_label(buf, HP_X + 32, HP_Y + 220, 163, DG_WHITE);

	/* heart rate and blood oxygen: the value, below it the average */
	m = health_metric(HEALTH_HEART_RATE);
	dg_icon(DG_SHAPE + SH_HEART, HP_X + 202, HP_Y + 191, DG_WHITE);
	n = shown(HEALTH_HEART_RATE);
	snprintf(buf, sizeof(buf), n ? "%dbpm" : "-bpm", n);
	dg_label(buf, HP_X + 234, HP_Y + 189, 171, DG_WHITE);
	snprintf(buf, sizeof(buf), m->avg > 0.0f ? "Avg. %dbpm" : "Avg. -bpm", (int)m->avg);
	dg_label(buf, HP_X + 234, HP_Y + 220, 171, DG_WHITE);

	m = health_metric(HEALTH_BLOOD_OXYGEN);
	dg_icon(DG_SHAPE + SH_DROP, HP_X + 404, HP_Y + 191, DG_WHITE);
	n = MIN(shown(HEALTH_BLOOD_OXYGEN), 100);
	snprintf(buf, sizeof(buf), n ? "%d%%" : "-%%", n);
	dg_label(buf, HP_X + 436, HP_Y + 189, 100, DG_WHITE);
	snprintf(buf, sizeof(buf), m->avg > 0.0f ? "Avg. %d%%" : "Avg. -%%", MIN((int)m->avg, 100));
	dg_label(buf, HP_X + 436, HP_Y + 220, 110, DG_WHITE);
}

/* ---- news ---- */

static bool news_complete(void)
{
	for (int i = 0; i < ARRAY_SIZE(news_items); i++) {
		if (!news_items[i].valid) {
			return false;
		}
	}
	return true;
}

/* a card of the list (0x508a74): 554 wide at x 8, the source line and the whole headline */
#define CARD_X   8
#define CARD_W   554
#define CARD_GAP 10
#define END_H    80 /* the end item (0x508d9c) */

static int card_height(const struct news_item *it)
{
	return 45 + PITCH * MAX(dg_para(it->title, 0, 0, 534, 99, PITCH, false, 0), 1);
}

/* The list (News_Widget_ext_init 0x50c758): the cards below each other; the one in focus is
 * framed and stands in the middle of the display, with at most 30 px of the card before it
 * above; past the last one the end item stands there. */
static void draw_news_list(const struct dash_view *v)
{
	static const char *const end_text[] = {
		[DASH_NEWS_LIST] = "Scroll down to refresh news feed",
		[DASH_NEWS_END] = "Scroll down to refresh news feed",
		[DASH_NEWS_UPDATING] = "Updating news",
		[DASH_NEWS_FAILED] = "Something went wrong",
	};
	int top[ARRAY_SIZE(news_items) + 1], h[ARRAY_SIZE(news_items) + 1];
	int n = ARRAY_SIZE(news_items);
	int focus = MIN(v->index, n - 1);
	uint8_t state = v->state & ~DASH_NEWS_AT_END;
	const char *end = end_text[MIN(state, DASH_NEWS_FAILED)];
	int scroll = 0, y = 0, w;

	if (!news_complete()) {
		if (state == DASH_NEWS_UPDATING) {
			/* the new articles are on their way */
			dg_label_centre(end, strlen(end), 0, (H - ROW_H) / 2, W, DG_WHITE);
			return;
		}
		/* "no news": the frame stays, the notice in its middle; the page's words are
		 * not the tile's (ID_DASHBOARD_NEWS_DEFAULT_1 / _2) */
		frame();
		dg_placeholder(BMP_NEWS, "No news sources", "Please add new sources in the app", 6,
			       1, 1, W - 2, H - 2);
		return;
	}
	for (int i = 0; i < n; i++) {
		top[i] = y;
		h[i] = card_height(&news_items[i]);
		y += h[i] + CARD_GAP;
	}
	top[n] = y;
	h[n] = END_H;
	if (state == DASH_NEWS_END || (v->state & DASH_NEWS_AT_END)) {
		focus = n;
	}
	if (focus > 0) {
		scroll = MAX(top[focus] - (H - h[focus]) / 2, top[focus - 1] + h[focus - 1] - 30);
	}
	for (int i = 0; i < n; i++) {
		const struct news_item *it = &news_items[i];
		int cy = top[i] - scroll;
		char time[12];

		if (cy >= H || cy + h[i] <= 0) {
			continue;
		}
		dg_time_text(time, sizeof(time), it->time_ms / 1000);
		if (i == focus && state == DASH_NEWS_LIST) {
			dg_frame(CARD_X, cy, CARD_X + CARD_W - 1, cy + h[i] - 1, DG_WHITE);
		}
		dg_icon(BMP_NEWS, CARD_X + 13, cy + 9, DG_WHITE);
		dg_label_right(time, CARD_X + 13, cy + 7, 534 - 6, DG_WHITE);
		dg_label(it->source, CARD_X + 45, cy + 7, 510 - dg_text_w(time), DG_WHITE);
		dg_para(it->title, CARD_X + 13, cy + 39, 534, 99, PITCH, true, DG_WHITE);
	}
	/* the end item: [arrow] "Scroll down to refresh news feed", or what became of it */
	w = dg_text_w(end) + (state <= DASH_NEWS_END ? 32 : 0);
	y = top[n] - scroll + (END_H - ROW_H) / 2;
	if (state <= DASH_NEWS_END) {
		dg_icon(DG_SHAPE + SH_REFRESH, (W - w) / 2, y + 2, DG_WHITE);
	}
	dg_put(end, strlen(end), (W - w) / 2 + (state <= DASH_NEWS_END ? 32 : 0), y, DG_WHITE);
	/* the list's scroll bar (LVGL's own: 1 px, white at half opacity): 6 px from the right
	 * edge and from either end, as long as the display's share of the list, which counts
	 * the 288 rows of padding that let the end item reach the top */
	w = (H - 12) * H / (top[n] + END_H + H);
	y = 6 + (H - 12 - w) * scroll / (top[n] + END_H);
	dg_fill(W - 7, y, W - 7, y + w - 1, 7);
}

/* the article (widget_news_detail_load_content 0x509ba0): in the window (0, 16) 572 x 252 of
 * the frame, a column 538 wide: the source line, the headline 400 wide, the text, a blank
 * line between them */
#define ART_X 22
#define ART_Y 17
#define ART_W 538
#define ART_H 236 /* what of the column shows */

static int article_height(const struct news_item *it, int *title_lines)
{
	int t = MAX(dg_para(it->title, 0, 0, 400, 99, PITCH, false, 0), 1);
	int b = dg_para(it->body, 0, 0, ART_W, 999, PITCH, false, 0);

	*title_lines = t;
	/* a label of n lines is 28 n - 1 high, 28 between the column's labels */
	return 2 + PITCH + PITCH + t * PITCH - 1 + (b ? PITCH + b * PITCH - 1 : 0);
}

static void draw_news_text(const struct dash_view *v)
{
	const struct news_item *it = &news_items[MIN(v->index, ARRAY_SIZE(news_items) - 1)];
	int tl, height = article_height(it, &tl);
	int y = ART_Y - MIN(v->scroll, scroll_max(height, ART_H));
	char time[12];

	frame();
	if (!it->valid) {
		return;
	}
	dg_time_text(time, sizeof(time), it->time_ms / 1000);
	dg_clip(17, 17 + ART_H - 1);
	dg_icon(BMP_NEWS, ART_X, y + 4, DG_WHITE);
	dg_label_right(time, ART_X, y + 2, ART_W, DG_WHITE);
	dg_label(it->source, ART_X + 32, y + 2, ART_W - 44 - dg_text_w(time), DG_WHITE);
	y += 2 + 2 * PITCH;
	dg_para(it->title, ART_X, y, 400, 99, PITCH, true, DG_WHITE);
	y += (tl + 1) * PITCH - 1;
	dg_para(it->body, ART_X, y, ART_W, 999, PITCH, true, DG_WHITE);
	if (height > ART_H) {
		/* 2 px wide, max(16, 236 * 236 / height) long */
		scroll_bar(566, 17, ART_H, MAX(16, ART_H * ART_H / height), v->scroll,
			   height - ART_H);
	}
	dg_clip(0, H - 1);
}

/* ---- quicklist (Quicklist_ext_WidgetPage_Create 0x512d78, the rows 0x511588) ---- */

#define QL_Y    8   /* the list: rows 8..279 of the canvas */
#define QL_H    272
#define QL_X    12  /* a row: 546 wide */
#define QL_W    546
#define QL_GAP  4
#define QL_DONE 2   /* a ticked row: the whole row at opacity 0x30, which a G2 shows as level 2 */

/* task i's row: its height, and the lines of its title */
static int ql_row(int i, int *lines, char *due, size_t size)
{
	uint8_t type;
	int64_t ts = quicklist_time(i, &type);
	int n = MAX(dg_para(quicklist_text(i), 0, 0, 501, 99, ROW_H, false, 0), 1);

	due[0] = '\0';
	if (ts > 0) {
		dg_due_text(due, size, ts, type);
	}
	*lines = n;
	return 16 + MAX(26, ROW_H * n + (ts > 0 ? 28 : 0));
}

static void draw_quicklist(const struct dash_view *v)
{
	int count = quicklist_count();
	int focus = MIN(v->index, MAX(count - 1, 0));
	int y = 0, fy = 0, fh = 0, total, lines;
	char due[0x28];

	if (count == 0) {
		/* the frame around the whole display, the notice in the list's middle */
		frame();
		dg_placeholder(BMP_NOTE, "No tasks",
			       "You can ask Even AI to remind\nyou of any tasks", 4, QL_X, QL_Y,
			       QL_W, QL_H);
		return;
	}
	/* where the rows are; the list scrolls as far as it takes to show the row in focus
	 * whole (0x50fa48) */
	for (int i = 0; i < count; i++) {
		int h = ql_row(i, &lines, due, sizeof(due));

		if (i == focus) {
			fy = y;
			fh = h;
		}
		y += h + QL_GAP;
	}
	total = y - QL_GAP;
	if (fy < ql_scroll) {
		ql_scroll = fy;
	} else if (fy + fh > ql_scroll + QL_H) {
		ql_scroll = fy + fh - QL_H;
	}
	ql_scroll = CLAMP(ql_scroll, 0, MAX(total - QL_H, 0));

	dg_clip(QL_Y, QL_Y + QL_H - 1);
	y = QL_Y - ql_scroll;
	for (int i = 0; i < count; i++) {
		int h = ql_row(i, &lines, due, sizeof(due));
		bool done = quicklist_done(i);
		uint8_t g = done ? QL_DONE : DG_WHITE;

		if (y < QL_Y + QL_H && y + h > QL_Y) {
			dg_check_box(done, QL_X + 8, y + 10, g);
			dg_para(quicklist_text(i), 52, y + 8, 501, 99, ROW_H, true, g);
			if (due[0]) {
				dg_label(due, 52, y + 8 + ROW_H * lines, 501, g);
			}
		}
		y += h + QL_GAP;
	}
	dg_clip(0, H - 1);
	/* the frame on the row in focus (it is not clipped by the list) */
	dg_frame(QL_X, QL_Y + fy - ql_scroll, QL_X + QL_W - 1, QL_Y + fy - ql_scroll + fh - 1,
		 DG_WHITE);
	if (total > QL_H) {
		/* 2 px at x 568, in the track y 14..273 */
		scroll_bar(568, 14, 260, MAX(8, 260 * QL_H / total), ql_scroll, total - QL_H);
	}
}

/* ---- the page that is open ---- */

void dashboard_page_draw(void)
{
	static uint8_t last_page;
	const struct dash_view *v = dashboard_view();

	if (v->page != last_page) {
		/* a page starts at its top */
		last_page = v->page;
		ql_scroll = 0;
	}
	switch (v->page) {
	case DASH_PAGE_STOCK:
		draw_stocks(v);
		break;
	case DASH_PAGE_CALENDAR:
		draw_calendar(v);
		break;
	case DASH_PAGE_HEALTH:
		draw_health(v);
		break;
	case DASH_PAGE_NEWS_LIST:
		draw_news_list(v);
		break;
	case DASH_PAGE_NEWS_TEXT:
		draw_news_text(v);
		break;
	case DASH_PAGE_QUICKLIST:
		draw_quicklist(v);
		break;
	default:
		break;
	}
}

static void commit(uint32_t pushes)
{
	dashboard_view_commit(pushes);
}

/* The right lens: the app did not send newer news in time: the end item says so, and after
 * as long again it is the "scroll to refresh" row once more. */
static void news_time_out(struct dash_view *v)
{
	int64_t since = k_uptime_get() - news_asked_ms;
	uint8_t at_end = v->state & DASH_NEWS_AT_END;
	uint8_t state = v->state & ~DASH_NEWS_AT_END;

	if (v->page != DASH_PAGE_NEWS_LIST || news_asked_ms == 0) {
		return;
	}
	if (state == DASH_NEWS_UPDATING && since > NEWS_WAIT_MS) {
		v->state = DASH_NEWS_FAILED | at_end;
		commit(0);
	} else if (state == DASH_NEWS_FAILED && since > 2 * NEWS_WAIT_MS) {
		v->state = at_end ? DASH_NEWS_END : DASH_NEWS_LIST;
		news_asked_ms = 0;
		commit(0);
	}
}

uint32_t dashboard_page_signature(void)
{
	struct dash_view *v = dashboard_view();

	if (is_master() == 1) {
		news_time_out(v);
	}
	return crc32_ieee((const uint8_t *)v, sizeof(*v)) ^ link_active();
}

/* back to the main page; the app is told which tile is in front */
static void leave(struct dash_view *v)
{
	v->page = DASH_PAGE_MAIN;
	v->index = 0;
	v->state = 0;
	v->scroll = 0;
	commit(DASH_PUSH_MAIN);
}

/* The quicklist page closes (0x513024): the app is told of the tasks ticked or unticked in
 * it (quicklist_process_completed_items_on_exit 0x51044c), and the ticked ones leave the
 * list, on the left lens too (the view's `done` names them, its ql_seq says that it is due). */
static void quicklist_close(struct dash_view *v)
{
	memset(v->done, 0, sizeof(v->done));
	quicklist_report(v->done);
	quicklist_remove(v->done);
	v->ql_seq++;
}

/* the tasks' ticks into the view, for the left lens */
static void quicklist_ticks(struct dash_view *v)
{
	memset(v->done, 0, sizeof(v->done));
	for (int i = 0; i < quicklist_count(); i++) {
		if (quicklist_done(i)) {
			v->done[i / 8] |= BIT(i % 8);
		}
	}
}

void dashboard_page_enter(uint8_t widget)
{
	static const uint8_t page[] = {DASH_PAGE_NEWS_LIST, DASH_PAGE_STOCK, DASH_PAGE_CALENDAR,
				       DASH_PAGE_HEALTH, DASH_PAGE_QUICKLIST};
	struct dash_view *v = dashboard_view();

	if (widget == DASH_WIDGET_NOTE) {
		/* the note tile's page is the Note app's browser (0x501a14 -> 0x57cb12) */
		note_dashboard_open();
		return;
	}
	if (widget >= ARRAY_SIZE(page)) {
		return;
	}
	v->page = page[widget];
	v->index = 0;
	v->state = 0;
	v->scroll = 0;
	switch (v->page) {
	case DASH_PAGE_NEWS_LIST:
		/* the news pages have no page state: the list's opening is a news event */
		news_asked_ms = 0;
		dashboard_news_push(NEWS_EXPAND_LIST, 0);
		commit(0);
		return;
	case DASH_PAGE_STOCK:
		/* the page of quotes the tile showed */
		v->index = MIN(v->stock_page, stock_pages() - 1);
		break;
	case DASH_PAGE_QUICKLIST:
		quicklist_ticks(v);
		break;
	default:
		break;
	}
	commit(DASH_PUSH_PAGE);
}

void dashboard_page_leave(void)
{
	struct dash_view *v = dashboard_view();

	if (v->page == DASH_PAGE_MAIN) {
		return;
	}
	if (is_master() == 1 && v->page == DASH_PAGE_QUICKLIST) {
		quicklist_close(v);
	}
	if (v->page == DASH_PAGE_STOCK) {
		v->stock_page = v->index;
	}
	v->page = DASH_PAGE_MAIN;
	v->index = 0;
	v->state = 0;
	v->scroll = 0;
	if (is_master() == 1) {
		commit(0);
	}
}

/* a slide in a text `height` high in a window of `window`: STEP down, or up; past the bottom
 * back to the top */
static void scroll_by(struct dash_view *v, uint8_t g, int height, int window)
{
	int max = scroll_max(height, window);

	if (g == DASH_G_NEXT) {
		v->scroll = v->scroll >= max ? 0 : MIN(v->scroll + STEP, max);
	} else {
		v->scroll = v->scroll > STEP ? v->scroll - STEP : 0;
	}
	commit(0);
}

/* a slide through `n` pages or rows: to the next, past the last one to the first; to the
 * previous one, not past the first. True if it moved. */
static bool step(struct dash_view *v, uint8_t g, int n)
{
	uint8_t old = v->index;

	if (g == DASH_G_NEXT && n > 0) {
		v->index = (v->index + 1) % n;
	} else if (g == DASH_G_PREV && v->index > 0) {
		v->index--;
	}
	return v->index != old;
}

void dashboard_page_gesture(uint8_t g)
{
	struct dash_view *v = dashboard_view();
	bool slide = g == DASH_G_NEXT || g == DASH_G_PREV;
	int n;

	switch (v->page) {
	case DASH_PAGE_STOCK:
		/* stock_ext_event_handler (0x503580): a slide changes the page of quotes, a
		 * click or a double click goes back; the tile then shows that page */
		if (slide) {
			if (step(v, g, stock_pages())) {
				commit(DASH_PUSH_PAGE);
			}
		} else {
			v->stock_page = v->index;
			leave(v);
		}
		break;
	case DASH_PAGE_CALENDAR:
		/* calendar_extWidget_ReflashEvent_handler (0x506cb8) */
		if (slide) {
			scroll_by(v, g, calendar_height(), CAL_H);
		} else {
			leave(v);
		}
		break;
	case DASH_PAGE_HEALTH:
		/* health_ext_event_handler (0x5144c4), health_switch_to_page (0x513394) */
		if (slide) {
			if (step(v, g, 2)) {
				commit(DASH_PUSH_PAGE);
			}
		} else {
			leave(v);
		}
		break;
	case DASH_PAGE_NEWS_LIST:
		/* the news page's handler (0x50b528) */
		n = ARRAY_SIZE(news_items);
		if (g == DASH_G_BACK) {
			dashboard_news_push(NEWS_BACK_WIDGET, 0);
			leave(v);
		} else if (!news_complete()) {
			break;
		} else if (g == DASH_G_CLICK) {
			v->page = DASH_PAGE_NEWS_TEXT;
			v->scroll = 0;
			dashboard_news_push(NEWS_EXPAND_TEXT, v->index);
			commit(0);
		} else if (g == DASH_G_NEXT && v->state == DASH_NEWS_LIST && v->index < n - 1) {
			v->index++;
			dashboard_news_push(NEWS_LIST_SCROLL, v->index);
			commit(0);
		} else if (g == DASH_G_NEXT && v->state == DASH_NEWS_LIST &&
			   card_height(&news_items[n - 1]) > 168) {
			/* past the last article, the end item still below the display's
			 * 238th row ("Scrolling to show end_item"): it comes to the middle */
			v->state = DASH_NEWS_END;
			commit(0);
		} else if (g == DASH_G_NEXT && v->state <= DASH_NEWS_END) {
			/* past the last article with the end item in sight: the app is asked
			 * for newer news (requesetAppUpgradeNewsInfo 0x51623a) */
			v->state = DASH_NEWS_UPDATING |
				   (v->state == DASH_NEWS_END ? DASH_NEWS_AT_END : 0);
			news_asked_ms = k_uptime_get();
			dashboard_news_push(NEWS_REQUEST_UPGRADE, 0);
			commit(0);
		} else if (g == DASH_G_NEXT) {
			/* (no G2 gesture: from the end item on to the first article) */
			v->state = DASH_NEWS_LIST;
			v->index = 0;
			dashboard_news_push(NEWS_LIST_SCROLL, v->index);
			commit(0);
		} else if (g == DASH_G_PREV && v->state != DASH_NEWS_LIST) {
			/* from the end item back to the last article */
			v->state = DASH_NEWS_LIST;
			commit(0);
		} else if (g == DASH_G_PREV && v->index > 0) {
			v->index--;
			dashboard_news_push(NEWS_LIST_SCROLL, v->index);
			commit(0);
		}
		break;
	case DASH_PAGE_NEWS_TEXT:
		/* a click is dropped ("Click on detail page, drop it..."), a slide scrolls,
		 * a double click goes back to the list */
		if (g == DASH_G_BACK) {
			v->page = DASH_PAGE_NEWS_LIST;
			v->scroll = 0;
			dashboard_news_push(NEWS_BACK_LIST, v->index);
			commit(0);
		} else if (slide) {
			const struct news_item *it =
				&news_items[MIN(v->index, ARRAY_SIZE(news_items) - 1)];

			scroll_by(v, g, article_height(it, &n), ART_H);
		}
		break;
	case DASH_PAGE_QUICKLIST:
		/* quicklist_ext_event_handler (0x511100) */
		n = quicklist_count();
		if (g == DASH_G_BACK) {
			quicklist_close(v);
			leave(v);
		} else if (n == 0) {
			break;
		} else if (g == DASH_G_CLICK) {
			/* quicklist_toggle_item_completion (0x50fdb4) */
			v->index = MIN(v->index, n - 1);
			quicklist_set_done(v->index, !quicklist_done(v->index));
			quicklist_ticks(v);
			commit(0);
		} else {
			/* near an end of a long list the app is asked for the tasks beyond it,
			 * before the frame moves (quicklist_need_data_request 0x50e2a4: 20 tasks
			 * or more, the task in focus among the last / first five) */
			v->index = MIN(v->index, n - 1);
			if (n >= 20 && g == DASH_G_NEXT && n - v->index - 1 < 5) {
				quicklist_request(2);
			} else if (n >= 20 && g == DASH_G_PREV && v->index + 1 < 5) {
				quicklist_request(1);
			}
			step(v, g, n);
			commit(0);
		}
		break;
	default:
		break;
	}
}
