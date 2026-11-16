/*
 * Dashboard screen (DashBoard_Reflash) - module private declarations.
 */
#ifndef G1_DASHBOARD_H_
#define G1_DASHBOARD_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "system/logging.h"
#include "util/date.h"
#include "system/glasses_state.h"
#include "ui/gui/gui.h"
#include "ui/screens/ui.h"

/*
 * Dashboard page private state (dashboard_prv), defined
 * in dashboard.c.
 */
struct dashboard_prv_data {
	uint8_t state;               /* 0 init, 1 running */
	uint8_t notes_index;
	uint8_t notes_count;
	uint8_t stocks_index;
	uint8_t stocks_count;
	uint8_t news_index;
	uint8_t news_count;
	uint8_t calendar_last_index;
	uint8_t calendar_index;
	uint8_t calendar_count;      /* calendar pages */
	uint8_t notes_shown;
	uint8_t news_shown;
	uint8_t init_done;
	uint8_t power_info_sent;
	int64_t enter_ts;
	uint8_t language;
	uint8_t display_mode;
	uint8_t pane_mode;
	uint32_t ble_connected;
	uint8_t calendar_disp_mode;
	uint8_t stocks_disp_mode;
	uint8_t news_disp_mode;
	uint8_t citywalk_disp_mode;
	uint8_t screen_cleared;      /* cleared by set_screen_cleared() */
};
extern struct dashboard_prv_data dashboard_prv;

/* every dashboard coordinate is written relative to the screen origin */
#define DB_X(n) (gui_screen_x_offset() + (n))
#define DB_Y(n) (gui_screen_y_offset() + (n))

/* dashboard data received from the phone (comm/g2/svc_dashboard.c) */
struct schedule_item {
	uint8_t valid;
	char title[0x41];
	char time[0x21];
	char location[0x41];
	uint32_t end_ts; /* Schedule.endTimestamp (UTC s) */
};

/* the stock chart: 132 columns of 62 rows (draw_stock_bmp_by_index 0x5176c4) */
#define STOCK_CHART_W 132

struct stock_item {
	uint8_t valid;
	uint8_t change_status; /* the trend arrow: 0 flat, 1 up, 2 down */
	uint8_t chart_w;       /* columns of the chart that hold a run; 0: no chart */
	uint8_t chart_ref;     /* the row of the reference price's dashed line */
	char code[0x20];
	char company[0x40];
	char price[0x10];       /* "" without a price */
	char change_rate[0x10];
	/* the lit run of each column: first and last row, row 0 at the bottom */
	uint8_t chart[STOCK_CHART_W][2];
};

/* An article. A G2 keeps 127 bytes of title and of source and 7049 of content; here the
 * content is cut at NEWS_BODY_MAX to spare the RAM (five articles are held). */
#define NEWS_BODY_MAX 2048
struct news_item {
	uint8_t valid;
	uint64_t time_ms; /* reportTime (UTC ms) */
	char source[0x40];
	char title[0x80];
	char body[NEWS_BODY_MAX];
};

extern struct stock_item stock_items[9]; /* the G2's nine quotes, three a page */
extern struct news_item news_items[5];   /* the G2's five articles */
extern struct schedule_item schedule_items[8];

/* dashboard.c */
extern uint8_t notes_index;
extern uint8_t stocks_index;
extern uint8_t news_index;
extern uint8_t calendar_index;
void dashboard_draw_add_note_hint(void);
void dashboard_draw_add_note_hint_wide(void);
/* dashboard_health.c: the health widget's tile in the box x0, y0 .. x1, y1 (frame buffer
 * pixels) */
void dashboard_health_draw(int x0, int y0, int x1, int y1);
/* dashboard_g2.c: the main page on the whole canvas, drawn when what it shows changed (or
 * `force`); dashboard_g2_forget(): the next pass draws whatever it finds */
void dashboard_g2_draw(bool force);
void dashboard_g2_forget(void);
/*
 * A gesture on the dashboard, as the G2's page events: a click (10), a slide to the next /
 * down (0x44) or to the previous / up (0x45), a double click (0x48). The right lens, any
 * thread: the display thread acts on it (dashboard_g2_input()).
 */
enum dash_gesture {
	DASH_G_CLICK = 1,
	DASH_G_NEXT,
	DASH_G_PREV,
	DASH_G_BACK,
};
void dashboard_gesture(enum dash_gesture g);
void dashboard_g2_input(void);
/* a widget's page is open: the double click is the page's and the auto-close does not run */
bool dashboard_page_open(void);
/* db_info.pane_mode / dashboard_ts.area: the health widget in the pane */
#define DB_PANE_HEALTH 5
void init_dashboard_info(void);
uint8_t getNotesIndex(void);
int setNotesIndex(int idx);
void cleanNotesIndex(void);
uint8_t get_pane_mode(void);
void update_dashboard_clock(struct GlassesState *gs, uint32_t *total_s);
int power_info_battery_ok(void);
void DashBoard_Reflash(struct db_info *db, struct GlassesState *gs, int refresh,
		       uint8_t display_mode);
uint8_t getStocksIndex(void);
int setStocksIndex(int idx);
void cleanStocksIndex(void);
uint8_t getNewsIndex(void);
int setNewsIndex(int idx);
void cleanNewsIndex(void);
uint8_t getCalenadrIndex(void);
int setCalenadrIndex(int idx);
void cleanCalenadrIndex(void);
void set_screen_cleared(void);
int ui_DashBoard_task(struct jbd_panel_context *panel, void *arg, int event);

#endif /* G1_DASHBOARD_H_ */
