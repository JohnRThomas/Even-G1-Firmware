/*
 * Dashboard: the health widget's tile. What a G2 shows on it (HealthWidget_MainPage_init
 * 0x5138bc), in the same order, as five lines of text in the box the caller gives:
 *   the productivity score with its trend arrow        "Productivity score"        83
 *   the steps and how far to the goal (10000 if none)  "Steps 7340"       [======    ]
 *   the calories and their goal (2000 if none)         "Calories 2610"    [==========]
 *   sleep score, heart rate, blood oxygen              "Sleep"   "Heart"   "SpO2"
 *                                                      "85"      "64bpm"   "97%"
 * A number that is not above 0 (nothing sent yet) is a dash, as on a G2, whose texts these
 * are (ID_DASHBOARD_HEALTH_*); it has icons where the last block has words here.
 * The numbers are the health service's (comm/g2/svc_health.c).
 */
#include <stdio.h>
#include <zephyr/sys/util.h>
#include "comm/g2/svc_health.h"
#include "drivers/display/panel_fb.h"
#include "main.h"
#include "ui/gui/gui.h"
#include "ui/screens/dashboard.h"

#define ROW_H   27  /* a line of the dashboard's text */
#define COL_W   131 /* the three columns of the last block, as the G2 spaces them */
#define TEXT_W  200 /* "Steps 12345" / "Calories 12345"; the bar takes the rest of the line */
#define BAR_H   6
#define BAR_OFF 4   /* grey level of the unfilled part, about the G2's 25 % */

/* trend arrows of the stock pane: flat, up (UP_TREND 1), down (DOWN_TREND 3) */
#define BMP_FLAT 0x46
#define BMP_UP   0x44
#define BMP_DOWN 0x45
#define ICON_W   28

/* the value as the G2 shows it: whole, nothing below 1 */
static int shown(enum health_type type)
{
	float v = health_metric(type)->value;

	return v > 0.0f ? (int)v : 0;
}

static void text(const char *s, int x0, int y, int x1)
{
	gui_utf_draw(0, s, 0, x0, y, x1, y + ROW_H, 1, 0, 0, NULL, 0);
}

/* "<value><unit>", or "-<unit>" without a value (the G2's "%d%s" / "-%s") */
static const char *number(char *buf, size_t size, int v, const char *unit)
{
	if (v != 0) {
		snprintf(buf, size, "%d%s", v, unit);
	} else {
		snprintf(buf, size, "-%s", unit);
	}
	return buf;
}

/* "<name> <value>" and the bar of value / goal */
static void goal_row(const char *name, enum health_type type, uint32_t dflt_goal, int x0, int y,
		     int x1)
{
	uint32_t goal = health_metric(type)->goal != 0 ? health_metric(type)->goal : dflt_goal;
	int v = shown(type);
	uint8_t **fb = get_dashboard_state()->panel.panel_buffer;
	int bar_x = (x0 + TEXT_W + 8) & ~1;
	int fill, by;
	char num[12];
	char buf[24];

	snprintf(buf, sizeof(buf), "%s %s", name, number(num, sizeof(num), v, ""));
	text(buf, x0, y, x0 + TEXT_W);
	/* in whole frame-buffer bytes (two pixels each): the bar is drawn into the frame buffer,
	 * which the dashboard sends out whole */
	fill = (int)((int64_t)MIN((uint32_t)v, goal) * (x1 - bar_x) / goal) & ~1;
	by = y + (ROW_H - BAR_H) / 2;
	if (fill > 0) {
		clean_fb_data(fb, 0xff, bar_x, by, bar_x + fill - 1, by + BAR_H - 1);
	}
	if (bar_x + fill < x1) {
		clean_fb_data(fb, BAR_OFF * 0x11, bar_x + fill, by, x1 - 1, by + BAR_H - 1);
	}
}

void dashboard_health_draw(int x0, int y0, int x1, int y1)
{
	const struct health_metric *score = health_metric(HEALTH_PRODUCTIVITY);
	int arrow = BMP_FLAT;
	char buf[16];
	int y = y0;

	/* nothing to clear: every text clears its own box and the bars are drawn whole */
	ARG_UNUSED(y1);
	if (score->trend == 1) {
		arrow = BMP_UP;
	} else if (score->trend == 3) {
		arrow = BMP_DOWN;
	}
	gui_bmp_bitmap_draw(arrow, x0, y + 2, 0, 0, 0);
	text("Productivity score", x0 + ICON_W, y, x1 - 48);
	gui_utf_draw_align_right(0, number(buf, sizeof(buf), shown(HEALTH_PRODUCTIVITY), ""), 0,
				 x1 - 48, y, x1, y + ROW_H, 1, 0, 0, NULL, 0);
	y += ROW_H;

	goal_row("Steps", HEALTH_STEPS, 10000, x0, y, x1);
	y += ROW_H;
	goal_row("Calories", HEALTH_CALORIES, 2000, x0, y, x1);
	y += ROW_H;

	text("Sleep", x0, y, x0 + COL_W);
	text("Heart", x0 + COL_W, y, x0 + 2 * COL_W);
	text("SpO2", x0 + 2 * COL_W, y, x1);
	y += ROW_H;
	text(number(buf, sizeof(buf), shown(HEALTH_SLEEP), ""), x0, y, x0 + COL_W);
	text(number(buf, sizeof(buf), shown(HEALTH_HEART_RATE), "bpm"), x0 + COL_W, y,
	     x0 + 2 * COL_W);
	text(number(buf, sizeof(buf), MIN(shown(HEALTH_BLOOD_OXYGEN), 100), "%"), x0 + 2 * COL_W, y,
	     x1);
}
