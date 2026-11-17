/*
 * Phone protocol: dashboard (0x01), the content of the glasses' home screen
 * (ui/screens/dashboard.c): the weather of the status line and the calendar, stock and news
 * widgets; the right lens tells the app which page it shows.
 * A DashboardDataPackage is {1 commandId, 2 magicRandom, one member of a oneof}. As on a G2
 * (dashboard_parse_data_package 0x5164a8, the data handler 0x4acd9c) the member decides what
 * the message is, and the commandId only has to fit it:
 *   4  DashboardReceiveFromApp {1 packageId, 2 DashboardDisplaySetting, 3 DashboardContent
 *      {1 rStatusComponent {1 weather}, 2 rWidgetComponent {1 news, 2 stock, 3 schedule}},
 *      4 appRequest}                  -> 1 Dashboard_Respond, 3 {1 packageId, 2 flag}
 *   7  RequestNewsFifoCountCmd (news V2) -> 6 RESPONSE_NEWS_INFO, 8 {1 count}
 *   9  APP_REQUEST_NEWS_INFO (command 7)  -> 8, 10 DeviceResponseNewsInfo {1 count, 2 newsId[]}
 *   11 APP_SEND_NEWS_DATA (command 9)     -> 10, 12 {1 sessionId, 2 sessionTotalCount,
 *                                            3 sessionNewsIndex, 4 newsId, 5 newsStatus}
 *   15 APP_REQUEST_CLEAR_ALL_DATA (command 13) -> 14, 16 {1: 1}
 * Any other member, none at all, a commandId of 0 or one that does not fit is not answered.
 *   3  APP_Respond, 6 DashboardSendToApp: the page state and the status components, pushed
 *      when the dashboard opens (below)
 * Which widgets the dashboard shows is the layout's (the watchface file of service 0x1F,
 * svc_dashboard_ext.c), not this service's displayMode or widget order, which a G2 stores
 * and never reads. The tile in front and the widget's page that is open are the view (struct
 * dash_view): the right lens changes it by the gestures (ui/screens/dashboard_g2.c,
 * dashboard_pages.c) and gives it to the left lens, and this file tells the app.
 * Everything a message changes is the state the screen draws from (dashboard_ts and the
 * widgets' schedule_items / stock_items / news_items), so that the left lens, given the same
 * messages, draws the same; only the right lens pushes.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "comm/g2/svc_lists.h"
#include "comm/g2/svc_note.h"
#include "services/notifications/notify.h"
#include "services/tasks/tasks.h"
#include "system/monitor.h"
#include "system/retained_mem.h"
#include "ui/display_thread.h"
#include "ui/screen_ids.h"
#include "ui/screens/dashboard.h"
#include "system/clock.h"

/* eDashboardCommandId */
enum dash_cmd {
	DASH_RESPOND = 1,
	DASH_APP_RESPOND = 3,
	DASH_NEWS_COUNT_RSP = 6, /* RESPONSE_NEWS_INFO */
	DASH_NEWS_INFO = 7,
	DASH_NEWS_DATA = 9,
	DASH_CLEAR_ALL = 13,
};

/* the members of DashboardDataPackage's oneof that a G2 takes from the app */
enum dash_member {
	MEMBER_RECEIVE = 4,     /* dashboardReceive */
	MEMBER_NEWS_COUNT = 7,  /* ReqNewsCmd */
	MEMBER_NEWS_INFO = 9,   /* ReqNewsInfo */
	MEMBER_NEWS_DATA = 11,  /* SendNewsData */
	MEMBER_CLEAR_ALL = 15,  /* ResClearAllData */
	MEMBER_FIRST = 3,
	MEMBER_LAST = 16,
};

/* DashboardRespondToApp.flag */
enum dash_flag {
	DASH_OK = 0,
	DASH_PARAMETER_ERROR = 1,
};

#define NEWS_SESSION_EMPTY       1 /* AppSendNewsData.sessionStatus: the app has no news */
#define PAGE_TYPE_DASHBOARD_MAIN 1 /* PageType */
#define PAGE_TYPE_NOTE_EXPANDED  7
#define PAGE_TYPE_NOTE_DETAIL    8
/* the G2's ResponseNewsFifoMsg to the V2 count request, whose news path it refuses */
#define NEWS_V2_COUNT            0x55aa
/* the magic of every DashboardSendToApp (dashboard_send_to_app_serialize_internal 0x517094) */
#define PUSH_MAGIC               0x12345678
/* where the G2's packageId counters start: page states (RAM 0x20003ecc), status (0x200006b0) */
#define PAGE_PACKAGE_FIRST       1000
#define STATUS_PACKAGE_FIRST     2000
/* glasses event: the dashboard opened (ui_DashBoard_task) */
#define EVT_DASHBOARD_SHOWN      0x1e
/* how often an open dashboard looks for a new unread count */
#define POLL_MS                  500
/* a dashboard asked for (dashboard_request_show()) that did not come is given up */
#define SHOW_ASK_MAX_MS          3000

#define DISPLAY_SILENT 12 /* GlassesState.display_mode: silent mode */

/* dashboard_ts.disp_mode: the clock beside the widget pane, or the clock alone */
#define LAYOUT_DUAL    1
#define LAYOUT_MINIMAL 2
/* dashboard_ts sched_mode / stocks_mode / news_mode, as the screen draws them */
#define PANE_LOADING   0
#define PANE_NO_DATA   1 /* "No Data Selected" */
#define PANE_LIST      2 /* stocks, news */
#define SCHED_NONE     2 /* "No Upcoming Event" */
#define SCHED_LIST     3
#define NEWS_NO_FEED   4 /* "Add More Sources In-app" */

/*
 * widget_component_seq (the layout's widgetSeq) -> the G1 pane (dashboard_ts.area) and the
 * PageWidgetType the page state names (the G2's table: FUN_0051cf1c of firmware 2.3.2.14).
 */
static const struct {
	uint8_t area;
	uint8_t widget;
} widgets[] = {
	{2, 1},              /* 0 news */
	{1, 2},              /* 1 stock */
	{3, 3},              /* 2 schedule */
	{DB_PANE_HEALTH, 5}, /* 3 health */
	{0, 4},              /* 4 quicklist: the notes pane */
	{0, 1},              /* 5 USER_DEF: in no layout that is taken (DASH_WIDGET_KNOWN) */
	{0, 6},              /* 6 note */
};
BUILD_ASSERT(ARRAY_SIZE(widgets) == DASH_WIDGET_KINDS);

/* WeatherType -> G1 weather icon: the same list with sunny / night and thunderstorm /
 * thunder swapped, 0 no weather */
static const uint8_t weather_icons[] = {0, 16, 2, 3, 4, 5, 6, 8, 7, 9, 10, 11, 12, 13, 14, 15, 1};

/* the stock chart (draw_stock_bmp_by_index 0x5176c4): 132 x 62, of up to 185 points */
#define CHART_W          STOCK_CHART_W
#define CHART_H          62
#define CHART_POINTS_MAX 185
/* the calendar is looked through for ended events after every 3601 of the dashboard's ticks
 * (Calendar_expire_check 0x507b54), of which the auto-close time counts 65 a second
 * (0x4ad7e4): 55.4 s of a dashboard that stays up; an event goes 900 s after its end */
#define EXPIRE_CHECK_MS  55400
#define EXPIRE_AFTER_S   900
/* the view is given to the left lens again this often while the dashboard is up */
#define VIEW_RESEND_MS   2000

static struct {
	struct dash_layout layout;
	uint32_t page_package;   /* packageId of the next page state */
	uint8_t page_type;       /* the PageType of the last page state sent */
	uint32_t status_package; /* ... of the next status */
	bool shown;              /* the dashboard is up and its pushes went out */
	uint8_t unread;          /* the unread count of the last status */
	int64_t asked_ms;        /* when the dashboard was asked for; 0: not, or it has come */
	uint32_t news_session;   /* sessionId of the articles held */
	uint32_t news_id[ARRAY_SIZE(news_items)];
	/* the calendar as it arrives, one event per message, shown once the last one came */
	struct schedule_item sched[ARRAY_SIZE(schedule_items)];
	uint8_t sched_authority;
	struct dash_weather weather;
	int32_t zone_s;       /* local time - UTC */
	int64_t expire_ms; /* when the calendar is looked through next; 0: the dashboard is down */
	int64_t view_ms; /* when the left lens was last given the view */
	atomic_t data_gen;
} dash;

/* the tile in front and the page shown: the same on both lenses (svc_dashboard.h) */
static struct dash_view view;

static struct k_timer poll_timer;

static struct dashboard_ts_context *dash_ts(void)
{
	return get_dashboard_state()->dashboard_ts;
}

/* proto3 leaves zeros out */
static void put_nonzero(struct pb_writer *w, uint32_t num, uint64_t v)
{
	if (v != 0) {
		pb_put_varint(w, num, v);
	}
}

/* A dashboard that is up draws the changed content of its widgets (on each lens: the left one
 * has taken the same message). */
void dashboard_data_changed(void)
{
	atomic_inc(&dash.data_gen);
	if (get_dashboard_state()->dashboard_mode == SCREEN_DASHBOARD) {
		display_reflash_screen(SCREEN_DASHBOARD);
	}
}

uint32_t dashboard_data_gen(void)
{
	return (uint32_t)atomic_get(&dash.data_gen);
}

static void redraw(void)
{
	dashboard_data_changed();
}

void dashboard_set_zone(int8_t quarter_hours)
{
	dash.zone_s = quarter_hours * 900;
}

int32_t dashboard_zone_s(void)
{
	return dash.zone_s;
}

const struct dash_weather *dashboard_weather(void)
{
	return &dash.weather;
}

bool dashboard_calendar_allowed(void)
{
	return dash.sched_authority == 1;
}

const struct dash_layout *dashboard_layout(void)
{
	return &dash.layout;
}

/* float field (wire type 5); 0 if absent */
static float get_float(const uint8_t *msg, uint32_t len, uint32_t num)
{
	struct pb_field f;
	uint32_t bits;
	float v = 0.0f;

	if (pb_find(msg, len, num, &f) && f.wire == PB_WIRE_FIXED32) {
		bits = (uint32_t)f.varint;
		memcpy(&v, &bits, sizeof(v));
	}
	return v;
}

/* The pane shows the widget of the tile in front; a layout without widgets is the clock
 * alone. */
static void apply_layout(void)
{
	struct dashboard_ts_context *ts = dash_ts();

	if (dash.layout.count == 0) {
		ts->disp_mode = LAYOUT_MINIMAL;
	} else {
		ts->disp_mode = LAYOUT_DUAL;
		ts->area = widgets[dash.layout.seq[view.tile]].area;
	}
}

void dashboard_set_layout(const struct dash_layout *l)
{
	/* the G2's built-in layout (ROM 0x6f7414): the watch face on the left; news, stock,
	 * schedule, quicklist, health; watch face 1 with the stacked digits, the temperature
	 * on the left and the notification count on the right */
	static const struct dash_layout builtin = {
		.count = 5, .seq = {0, 1, 2, 4, 3}, .face = 1, .n_comp = 2, .comp = {1, 4}};

	if (l == NULL) {
		l = &builtin;
	}
	/* a changed layout starts at its first tile (the G2 resets its saved tile) */
	if (memcmp(l, &dash.layout, sizeof(*l)) != 0) {
		view.tile = 0;
		dash.layout = *l;
		redraw();
	}
	apply_layout();
}

void dashboard_request_show(void)
{
	struct GlassesState *gs = get_dashboard_state();

	/* as a start request of the G2 (SVC_Settings_AppLaunchCheck 0x46f402): not in silent
	 * mode; and not while the glasses are off the head, where a G2 runs its dashboard with
	 * the graphics off and there is nothing to run here */
	if (is_master() != 1 || gs->display_mode == DISPLAY_SILENT || is_task_running(gs) ||
	    !get_wearing_state()) {
		return;
	}
	gs->dashboard_ts->dashboard_hold = DASHBOARD_HOLD_PHONE;
	dash.asked_ms = k_uptime_get();
	k_timer_start(&poll_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
}

/* DashboardDisplaySetting {1 displayMode, 2/3 statusDisplayOrder, 4/5 widgetDisplayOrder,
 * 6 halfDayFormat, 7 temperatureUnit}: a G2 uses the clock format only (its time_format
 * setting, "[dashboard]receive time_format = %d"); displayMode and temperatureUnit are never
 * read, the two orders stored and not drawn from (dashboard_async_update_data 0x4abdf4). */
static void apply_settings(const uint8_t *m, uint32_t len)
{
	/* halfDayFormat 1 is the 12-hour clock; every settings message sets it */
	dash_ts()->time_disp_mode = pb_get_varint(m, len, 6, 0) == 1;
	save_dashboard_ts_to_ncs_mem();
}

/* rWeatherStatus {1 temperature (float, Celsius), 2 unit, 3 type, 4 updateTime, 5..9 texts}:
 * the icon and the temperature of the status line. The unit it is shown in is the glasses'
 * own setting (service 0x09), not the message's, which a G2 stores and never reads. */
static void apply_weather(const uint8_t *m, uint32_t len)
{
	struct dashboard_ts_context *ts = dash_ts();
	float t = get_float(m, len, 1);
	uint32_t type = (uint32_t)pb_get_varint(m, len, 3, 0);
	int c = (int)(t < 0.0f ? t - 0.5f : t + 0.5f);

	ts->weather_icon = type < sizeof(weather_icons) ? weather_icons[type] : 0;
	ts->temperature = (uint8_t)CLAMP(c, INT8_MIN, INT8_MAX);
	save_dashboard_ts_to_ncs_mem();
	/* the texts of the sunset and next-rain complications, cut to 31 bytes as on a G2
	 * (0x515bb4), and which icon goes with each */
	dash.weather.rain_icon = (uint8_t)pb_get_varint(m, len, 6, 0);
	dash.weather.sunset = pb_get_varint(m, len, 8, 0) != 0;
	pb_get_string(m, len, 7, dash.weather.rain, sizeof(dash.weather.rain));
	pb_get_string(m, len, 9, dash.weather.sun, sizeof(dash.weather.sun));
	pb_get_string(m, len, 5, dash.weather.status, sizeof(dash.weather.status));
	redraw();
}

/*
 * rScheduleWidget {1 scheduleTotal, 2 scheduleNum, 3 Schedule {2 title, 3 location,
 * 4 time, 5 endTimestamp}, 4 scheduleAuthority}, one event per message. As on the G2 the
 * list goes to the screen once its last event came; a total of 0 empties it.
 */
static void apply_schedule(const uint8_t *m, uint32_t len)
{
	struct dashboard_ts_context *ts = dash_ts();
	uint32_t total = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t num = (uint32_t)pb_get_varint(m, len, 2, 0);
	const uint8_t *ev;
	uint32_t ev_len;
	uint8_t n;

	if (num == 0) {
		memset(dash.sched, 0, sizeof(dash.sched));
	}
	ev = pb_get_bytes(m, len, 3, &ev_len);
	if (ev != NULL && num < ARRAY_SIZE(dash.sched)) {
		struct schedule_item *it = &dash.sched[num];

		pb_get_string(ev, ev_len, 2, it->title, sizeof(it->title));
		pb_get_string(ev, ev_len, 3, it->location, sizeof(it->location));
		pb_get_string(ev, ev_len, 4, it->time, sizeof(it->time));
		it->end_ts = (uint32_t)pb_get_varint(ev, ev_len, 5, 0);
		it->valid = 1;
	}
	if (num + 1 < total) {
		return;
	}
	/* scheduleAuthority is taken with the list, the emptied one too (0x4abdf4) */
	dash.sched_authority = (uint8_t)pb_get_varint(m, len, 4, 0);
	memcpy(schedule_items, dash.sched, sizeof(schedule_items));
	n = MIN(total, ARRAY_SIZE(schedule_items));
	ts->sched_num = n;
	ts->sched_mode = n != 0 ? SCHED_LIST : SCHED_NONE;
	redraw();
}

/* float i of a packed list */
static float point(const uint8_t *pts, uint32_t i)
{
	float v;

	memcpy(&v, &pts[i * sizeof(float)], sizeof(v));
	return v;
}

/*
 * The chart of a stock as draw_stock_bmp_by_index (0x5176c4) plots it, kept as the lit run of
 * each column: brightPrice (up to 185 points) between the day's low and high, widened to
 * hold the reference price (darkPrice), whose row gets the dashed line. With fewer points
 * than columns only that many columns are used. No chart without points, with more than 185,
 * or with a high or low out of order.
 */
static void plot_chart(struct stock_item *it, const uint8_t *pts, uint32_t len, float high,
		       float low, float ref)
{
	uint32_t n = len / sizeof(float);
	uint32_t width = MIN(n, CHART_W);
	float scale;
	int prev = 0;

	it->chart_w = 0;
	if (pts == NULL || n == 0 || n > CHART_POINTS_MAX || high <= 0.0f || low < 0.0f ||
	    high < low) {
		return;
	}
	low = MIN(low, ref);
	high = MAX(high, ref);
	scale = high > low ? CHART_H / (high - low) : 0.0f;
#define ROW(v) ((uint8_t)CLAMP((int)(((v) - low) * scale), 0, CHART_H - 1))
	it->chart_ref = ROW(ref);
	for (uint32_t x = 0; x < width; x++) {
		uint32_t i0 = x * n / width;
		uint32_t i1 = MIN(MAX(i0 + 1, (x + 1) * n / width), n);
		float mn = point(pts, i0), mx = mn;
		int lo, hi;

		for (uint32_t i = i0 + 1; i < i1; i++) {
			mn = MIN(mn, point(pts, i));
			mx = MAX(mx, point(pts, i));
		}
		lo = ROW(mn);
		hi = ROW(mx);
		if (x > 0) {
			/* joined to where the column before ended */
			lo = MIN(lo, prev);
			hi = MAX(hi, prev);
		}
		prev = ROW(point(pts, i1 - 1));
		it->chart[x][0] = (uint8_t)lo;
		it->chart[x][1] = (uint8_t)hi;
	}
#undef ROW
	it->chart_w = (uint8_t)width;
}

/*
 * rStockWidget {1 stockTotal, 2 stockNum, 3 Stock {1 stockCode, 4 priceChangePercent,
 * 5 currentPrice, 6 companyName, 7 dayHigh, 8 dayLow, 13 changingTrend, 15 darkPrice,
 * 16 brightPrice ...}}, one stock per message into its slot (a G2 holds nine: "Invalid
 * stock_num" from 9 on). With the last one the slots after it are emptied; a total of 0
 * empties the widget. The texts as the G2's pages format them (0x5043b8): the price "%.2f",
 * the change "+%.2f%%" above zero and "%.2f%%" otherwise, both "-" without a price.
 */
static void apply_stock(const uint8_t *m, uint32_t len)
{
	/* the quotes of the list that is coming in: shown with its last one, as a G2's page
	 * shows them at its refresh ("Stock data accumulated, waiting for more", 0x4abdf4).
	 * Until then a redraw for anything else finds the list as it was. */
	static struct stock_item stage[ARRAY_SIZE(stock_items)];
	uint32_t total = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t num = (uint32_t)pb_get_varint(m, len, 2, 0);
	const uint8_t *s, *pts;
	uint32_t s_len, pts_len;

	s = pb_get_bytes(m, len, 3, &s_len);
	if (s != NULL && total != 0 && num < ARRAY_SIZE(stock_items)) {
		struct stock_item *it = &stage[num];
		float price = get_float(s, s_len, 5);
		float pct = get_float(s, s_len, 4);
		uint32_t trend = (uint32_t)pb_get_varint(s, s_len, 13, 0);

		pb_get_string(s, s_len, 1, it->code, sizeof(it->code));
		pb_get_string(s, s_len, 6, it->company, sizeof(it->company));
		it->price[0] = '\0';
		it->change_rate[0] = '\0';
		if (price != 0.0f) {
			snprintf(it->price, sizeof(it->price), "%.2f", (double)price);
			snprintf(it->change_rate, sizeof(it->change_rate),
				 pct > 0.0f ? "+%.2f%%" : "%.2f%%", (double)pct);
		}
		/* changingTrend 1 up, 2 down; the arrow: 0 flat, 1 up, 2 down */
		it->change_status = trend <= 2 ? trend : 0;
		pts = pb_get_bytes(s, s_len, 16, &pts_len);
		plot_chart(it, pts, pts_len, get_float(s, s_len, 7), get_float(s, s_len, 8),
			   get_float(s, s_len, 15));
		it->valid = 1;
	}
	if (num + 1 < total) {
		return;
	}
	for (uint32_t i = total != 0 ? num + 1 : 0; i < ARRAY_SIZE(stage); i++) {
		stage[i].valid = 0;
	}
	memcpy(stock_items, stage, sizeof(stock_items));
	dash_ts()->stocks_mode = total != 0 ? PANE_LIST : PANE_NO_DATA;
	redraw();
}

/* No article in the news pane, which shows `mode` instead. */
static void clear_news(uint8_t mode)
{
	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		news_items[i].valid = 0;
	}
	dash_ts()->news_mode = mode;
	redraw();
}

/*
 * AppSendNewsData {1 sessionId, 2 sessionStatus, 3 sessionTotalCount, 4 sessionNewsIndex,
 * 5 newsId, 6 title, 7 reportTime, 8 source, 9 content}: one article into its slot. As on
 * the G2 (0x5164a8) there are five slots; another session than the one held, or the first
 * article of a session, empties them all; the pane shows the list once all five are filled
 * (sessionTotalCount is not looked at). Returns the newsStatus: 0 taken, 1 not (an index
 * beyond the slots).
 */
static uint32_t store_news(const uint8_t *m, uint32_t len)
{
	uint32_t session = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t idx = (uint32_t)pb_get_varint(m, len, 4, 0);
	struct news_item *it;

	if (pb_get_varint(m, len, 2, 0) == NEWS_SESSION_EMPTY) {
		/* "no news, special handling....": the widget says that there are no sources;
		 * the articles held stay in their slots */
		dash_ts()->news_mode = NEWS_NO_FEED;
		return 0;
	}
	if (idx >= ARRAY_SIZE(news_items)) {
		return 1;
	}
	if (session != dash.news_session || idx == 0) {
		clear_news(PANE_LOADING);
		dash.news_session = session;
	}
	it = &news_items[idx];
	pb_get_string(m, len, 8, it->source, sizeof(it->source));
	pb_get_string(m, len, 6, it->title, sizeof(it->title));
	pb_get_string(m, len, 9, it->body, sizeof(it->body));
	it->time_ms = pb_get_varint(m, len, 7, 0);
	it->valid = 1;
	dash.news_id[idx] = (uint32_t)pb_get_varint(m, len, 5, 0);
	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		if (!news_items[i].valid) {
			return 0;
		}
	}
	dash_ts()->news_mode = PANE_LIST;
	/* a news page that is open starts again with the new list, on each lens */
	if (view.page == DASH_PAGE_NEWS_LIST || view.page == DASH_PAGE_NEWS_TEXT) {
		view.page = DASH_PAGE_NEWS_LIST;
		view.index = 0;
		view.state = DASH_NEWS_LIST;
		view.scroll = 0;
	}
	redraw();
	return 0;
}

/* DeviceResponseNewsInfo {1 count, 2 newsId of each article held} */
static void put_news_info(struct pb_writer *w)
{
	uint32_t count = 0;

	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		count += news_items[i].valid;
	}
	put_nonzero(w, 1, count);
	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		if (news_items[i].valid) {
			pb_put_varint(w, 2, dash.news_id[i]);
		}
	}
}

/* DashboardReceiveFromApp; returns the DashboardRespondToApp flag */
static uint32_t receive(const uint8_t *m, uint32_t len)
{
	const uint8_t *c, *p;
	uint32_t c_len, p_len;
	uint32_t flag = DASH_OK;

	p = pb_get_bytes(m, len, 2, &p_len);
	if (p != NULL) {
		apply_settings(p, p_len);
	}
	c = pb_get_bytes(m, len, 3, &c_len);
	/* DashboardContent {1 rStatusComponent {1 weather}} */
	p = pb_get_bytes(c, c_len, 1, &p_len);
	p = pb_get_bytes(p, p_len, 1, &p_len);
	if (p != NULL) {
		apply_weather(p, p_len);
	}
	/* DashboardContent {2 rWidgetComponent {1 news, 2 stock, 3 schedule}} */
	c = pb_get_bytes(c, c_len, 2, &c_len);
	if (pb_get_bytes(c, c_len, 1, &p_len) != NULL) {
		/* news in this message (V2): dropped ("news protol has changed.drop it!") and
		 * answered with the flag 1, which the G2's handler passes for it (0x4ace8e) */
		flag = DASH_PARAMETER_ERROR;
	}
	p = pb_get_bytes(c, c_len, 2, &p_len);
	if (p != NULL) {
		apply_stock(p, p_len);
	}
	p = pb_get_bytes(c, c_len, 3, &p_len);
	if (p != NULL) {
		apply_schedule(p, p_len);
	}
	return flag;
}

/* The member of the package's oneof: of several the last one, as the G2's decoder keeps it. */
static uint32_t find_member(const struct link_msg *msg, const uint8_t **m, uint32_t *m_len)
{
	struct pb_reader r;
	struct pb_field f;
	uint32_t member = 0;

	*m = NULL;
	*m_len = 0;
	pb_reader_init(&r, msg->payload, msg->len);
	while (pb_next(&r, &f)) {
		if (f.num >= MEMBER_FIRST && f.num <= MEMBER_LAST && f.wire == PB_WIRE_BYTES) {
			member = f.num;
			*m = f.data;
			*m_len = f.len;
		}
	}
	return member;
}

static void handle_dashboard(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	/* the request fields the news data answer echoes: sessionId, sessionTotalCount,
	 * sessionNewsIndex, newsId */
	static const uint8_t news_echo[] = {1, 3, 4, 5};
	uint32_t rsp = DASH_RESPOND;
	uint32_t flag = DASH_OK;
	uint32_t package = 0;
	struct pb_writer w;
	const uint8_t *m;
	uint32_t m_len;
	uint32_t member;
	size_t mark;

	/* the G2's commandId is 8 bits wide (a larger one does not decode), and every answer
	 * of its needs one ("command_id is invalid (0)") */
	if (cmd == 0 || cmd > UINT8_MAX) {
		return;
	}
	member = find_member(msg, &m, &m_len);
	switch (member) {
	case MEMBER_RECEIVE:
		package = (uint32_t)pb_get_varint(m, m_len, 1, 0);
		flag = receive(m, m_len);
		break;
	case MEMBER_NEWS_COUNT:
		/* the deprecated count request; with another cmd value a plain answer */
		if (pb_get_varint(m, m_len, 1, 0) == 1) {
			rsp = DASH_NEWS_COUNT_RSP;
		}
		break;
	case MEMBER_NEWS_INFO:
	case MEMBER_NEWS_DATA:
	case MEMBER_CLEAR_ALL:
		/* answered under the command that belongs to the member only */
		if (cmd != member - 2) {
			return;
		}
		rsp = cmd + 1;
		break;
	default:
		/* "Unsupported command type: %d" */
		return;
	}
	reply_begin(&w, rsp, magic);
	mark = pb_sub_begin(&w, rsp + 2);
	switch (rsp) {
	case DASH_RESPOND:
		put_nonzero(&w, 1, package);
		put_nonzero(&w, 2, flag);
		break;
	case DASH_NEWS_COUNT_RSP:
		pb_put_varint(&w, 1, NEWS_V2_COUNT);
		break;
	case DASH_NEWS_INFO + 1:
		put_news_info(&w);
		break;
	case DASH_NEWS_DATA + 1: {
		uint32_t status = store_news(m, m_len);

		for (size_t i = 0; i < ARRAY_SIZE(news_echo); i++) {
			put_nonzero(&w, i + 1, pb_get_varint(m, m_len, news_echo[i], 0));
		}
		put_nonzero(&w, 5, status);
		break;
	}
	default: /* DASH_CLEAR_ALL + 1 */
		clear_news(PANE_LOADING);
		pb_put_varint(&w, 1, 1);
		break;
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/*
 * What the right lens pushes when the dashboard opens, as the G2's dashboard does at its
 * start (its UI handler 0x4ad7e4): the page state, then the device status on service 0x09
 * (svc_settings.c), then the status components. Both are DashboardDataPackage {1 commandId 3,
 * 2 magicRandom 0x12345678, 6 DashboardSendToApp {1 packageId, ...}}, each kind counting its
 * own packageId.
 */
static void push_begin(struct pb_writer *w, uint32_t package, size_t *mark)
{
	reply_begin(w, DASH_APP_RESPOND, PUSH_MAGIC);
	*mark = pb_sub_begin(w, 6);
	pb_put_varint(w, 1, package);
}

static void push_end(struct pb_writer *w, size_t mark)
{
	pb_sub_end(w, mark);
	if (!w->err) {
		link_notify(SID_DASHBOARD, w->buf, w->len);
	}
}

/* 5 sPageStateSync {1 PageType, 2 DashboardMainPageState {1 activeTileIndex,
 * 2 activeWidgetType}}: the main page and the widget of the tile in front; news when the
 * layout has no widget (send_page_state_to_app 0x5180d4, FUN_00518090) */
static void push_page_state(void)
{
	struct pb_writer w;
	size_t m6, m5, m2;

	dash.page_type = PAGE_TYPE_DASHBOARD_MAIN;
	push_begin(&w, dash.page_package++, &m6);
	m5 = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, PAGE_TYPE_DASHBOARD_MAIN);
	m2 = pb_sub_begin(&w, 2);
	put_nonzero(&w, 1, view.tile);
	pb_put_varint(&w, 2,
		      dash.layout.count != 0 ? widgets[dash.layout.seq[view.tile]].widget : 1);
	pb_sub_end(&w, m2);
	pb_sub_end(&w, m5);
	push_end(&w, m6);
}

/* 3 sStatusComponent {1 sNotificationStatus {1 unreadCount}, 2 sPowerStatus {}}: the count
 * of the notifications kept (SVC_ANCC_GetNotifCount 0x4a5558: those of an iPhone and of an
 * Android phone alike, both come in through SVC_ANCC_NotificationMsgTreat 0x4a59e8); the
 * power message is always there and always empty (dashboard_send_notification_status_to_app
 * 0x4ab0d0) */
void dashboard_push_status(void)
{
	struct pb_writer w;
	size_t m6, m3, m1;

	if (is_master() != 1) {
		return;
	}
	dash.unread = count_unread_messages();
	push_begin(&w, dash.status_package++, &m6);
	m3 = pb_sub_begin(&w, 3);
	m1 = pb_sub_begin(&w, 1);
	put_nonzero(&w, 1, dash.unread);
	pb_sub_end(&w, m1);
	pb_put_bytes(&w, 2, NULL, 0);
	pb_sub_end(&w, m3);
	push_end(&w, m6);
	/* from now on a new count is pushed (dashboard_msg_count_callback 0x4ab23a, registered
	 * while the dashboard is up) */
	dash.shown = true;
	k_timer_start(&poll_timer, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
}

/* ---- the view ---- */

/*
 * A click on the main page opens the widget of the tile in front as a page of its own
 * (Dashboard_InputEventWarp 0x500bf8 -> 0x500338); the page is a view of the dashboard screen
 * (ui/screens/dashboard_pages.c) and the app is told which page is shown (sPageStateSync, as
 * the main page's): stocks and health with their page number, at each change of it, the
 * calendar and the quicklist once at their opening. The news pages have no page state: each step in
 * them is a DEV_NOTIFY_NEWS_EVENT, and a slide past the last article asks the app for newer news
 * (DEV_REQUEST_NEWS_UPGRADE). The quicklist's ticks go to the app when its page closes
 * (MULT_ITEMS MODIFY on 0x0C, svc_lists.c).
 */

/* PageType of each dash_page, 0: none is sent */
static const uint8_t page_type[] = {0, 0, 0, 3, 4, 5, 6};

#define DASH_REQUEST_NEWS_UPGRADE 11 /* eDashboardCommandId DEV_REQUEST_NEWS_UPGRADE */
#define DASH_NOTIFY_NEWS_EVENT    12 /* ... DEV_NOTIFY_NEWS_EVENT */
#define NEWS_MAGIC                1 /* the news notices' magic (0x516344, 0x51623a) */

/* records to the left lens: the kind, then */
enum {
	PEER_VIEW = 1,
	PEER_EXPIRE = 2,
	PEER_NOTES = DASH_PEER_NOTES, /* svc_note.c */
};

static atomic_t pushes; /* DASH_PUSH_*: what the BLE work thread owes the app */
/* the news notices owed: {eventID, value} */
K_MSGQ_DEFINE(news_q, 2, 6, 1);

struct dash_view *dashboard_view(void)
{
	return &view;
}

static void peer_view(void)
{
	uint8_t rec[1 + sizeof(view)] = {PEER_VIEW};

	dash.view_ms = k_uptime_get();
	memcpy(&rec[1], &view, sizeof(view));
	dashboard_peer_send(rec, sizeof(rec));
}

void dashboard_view_commit(uint32_t what)
{
	if (is_master() != 1) {
		return;
	}
	apply_layout();
	peer_view();
	if (what != 0) {
		atomic_or(&pushes, what);
		link_kick();
	}
}

void dashboard_news_push(uint8_t event, uint8_t value)
{
	uint8_t rec[2] = {event, value};

	if (is_master() == 1) {
		k_msgq_put(&news_q, rec, K_NO_WAIT);
		link_kick();
	}
}

/* The events of `mask` have ended more than 15 minutes ago: off the list, the others move up
 * (Calendar_expire_update 0x507d94: "calendar expire mask"). */
static void calendar_expire(uint32_t mask)
{
	uint8_t n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(schedule_items); i++) {
		if (schedule_items[i].valid && !(mask & BIT(i))) {
			schedule_items[n++] = schedule_items[i];
		}
	}
	memset(&schedule_items[n], 0, (ARRAY_SIZE(schedule_items) - n) * sizeof(schedule_items[0]));
	dash_ts()->sched_num = n;
	if (n == 0) {
		dash_ts()->sched_mode = SCHED_NONE;
	}
	redraw();
}

/* the right lens, the dashboard up: the events that ended more than 900 s ago leave the
 * calendar on both lenses (Calendar_expire_check 0x507b54) */
static void calendar_check(void)
{
	uint32_t now = get_date() - dash.zone_s;
	uint32_t mask = 0;
	uint8_t rec[5] = {PEER_EXPIRE};

	for (size_t i = 0; i < ARRAY_SIZE(schedule_items); i++) {
		const struct schedule_item *it = &schedule_items[i];

		if (it->valid && it->end_ts < now && now - it->end_ts > EXPIRE_AFTER_S) {
			mask |= BIT(i);
		}
	}
	if (mask != 0) {
		sys_put_le32(mask, &rec[1]);
		dashboard_peer_send(rec, sizeof(rec));
		calendar_expire(mask);
	}
}

/* the left lens: a record of the right lens (the lens bus thread) */
void dashboard_peer_rx(const uint8_t *data, size_t len)
{
	if (is_master() == 1 || len < 1) {
		return;
	}
	if (data[0] == PEER_EXPIRE && len == 5) {
		calendar_expire(sys_get_le32(&data[1]));
	} else if (data[0] == PEER_NOTES) {
		note_peer_rx(&data[1], len - 1);
	} else if (data[0] == PEER_VIEW && len == 1 + sizeof(view)) {
		struct dash_view v;

		memcpy(&v, &data[1], sizeof(v));
		if (v.tile >= MAX(dash.layout.count, 1)) {
			v.tile = 0;
		}
		if (memcmp(&v, &view, sizeof(v)) == 0) {
			/* the view it has (the right lens repeats it) */
			return;
		}
		if (v.page == DASH_PAGE_QUICKLIST) {
			/* the ticks as the right lens shows them */
			for (uint8_t i = 0; i < quicklist_count(); i++) {
				quicklist_set_done(i, v.done[i / 8] & BIT(i % 8));
			}
		} else if ((uint8_t)(v.ql_seq - view.ql_seq) == 1) {
			/* the quicklist page has closed: its ticked tasks leave the list */
			quicklist_remove(v.done);
		}
		view = v;
		apply_layout();
		redraw();
	}
}

uint8_t dashboard_tile(uint8_t *index, uint8_t *count)
{
	*index = view.tile;
	*count = dash.layout.count;
	return dash.layout.count != 0 ? dash.layout.seq[view.tile] : DASH_NO_WIDGET;
}

/* the page state of the widget's page: {1 type, <member type + 1>: {...}} */
static void push_widget_state(void)
{
	struct pb_writer w;
	size_t m6, m5, mp;
	uint8_t page = view.page;

	if (page >= ARRAY_SIZE(page_type) || page_type[page] == 0) {
		return;
	}
	dash.page_type = page_type[page];
	push_begin(&w, dash.page_package++, &m6);
	m5 = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, page_type[page]);
	mp = pb_sub_begin(&w, page_type[page] + 1);
	if (page == DASH_PAGE_QUICKLIST) {
		/* QuicklistExpandedPageState as Quicklist_ext_Widget_init (0x5130a0) sends it,
		 * once, when the page opens: no uid list, and in focusedUidIndex (4) the uid of
		 * the first task, in focusedUidCompleted (5) whether that one is ticked */
		put_nonzero(&w, 4, quicklist_uid(0));
		put_nonzero(&w, 5, quicklist_done(0));
	} else if (page != DASH_PAGE_CALENDAR) {
		/* stocks, health: the page number from 1; the calendar's is always 0
		 * (page_state_sync_calendar_expanded(0), 0x507a80) */
		pb_put_varint(&w, 1, view.index + 1);
	}
	pb_sub_end(&w, mp);
	pb_sub_end(&w, m5);
	push_end(&w, m6);
}

/* sPageStateSync {1 type 7 NOTE_EXPANDED or 8 NOTE_DETAIL, 8 noteExpanded {}}, only when the
 * app was told of another page last (page_state_sync_note_expanded 0x51d396; the message of
 * send_page_state_to_app 0x51cf6c leaves NoteExpandedPageState empty) */
void dashboard_note_page(bool detail)
{
	uint8_t type = detail ? PAGE_TYPE_NOTE_DETAIL : PAGE_TYPE_NOTE_EXPANDED;
	struct pb_writer w;
	size_t m6, m5;

	if (is_master() != 1 || dash.page_type == type) {
		return;
	}
	dash.page_type = type;
	push_begin(&w, dash.page_package++, &m6);
	m5 = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, type);
	pb_put_bytes(&w, 8, NULL, 0);
	pb_sub_end(&w, m5);
	push_end(&w, m6);
}

static void push_news(const uint8_t *rec)
{
	struct pb_writer w;
	size_t m;

	if (rec[0] == NEWS_REQUEST_UPGRADE) {
		/* requesetAppUpgradeNewsInfo (0x51623a): {13 {1 cmd: 1}} */
		reply_begin(&w, DASH_REQUEST_NEWS_UPGRADE, NEWS_MAGIC);
		m = pb_sub_begin(&w, 13);
		pb_put_varint(&w, 1, 1);
	} else {
		reply_begin(&w, DASH_NOTIFY_NEWS_EVENT, NEWS_MAGIC);
		m = pb_sub_begin(&w, 14);
		put_nonzero(&w, 1, rec[0]);
		put_nonzero(&w, 2, rec[1]);
	}
	pb_sub_end(&w, m);
	link_notify(SID_DASHBOARD, w.buf, w.len);
}

static void view_tick(void)
{
	atomic_val_t p = atomic_clear(&pushes);
	uint8_t rec[2];

	while (k_msgq_get(&news_q, rec, K_NO_WAIT) == 0) {
		push_news(rec);
	}
	/* the quicklist's ticks and its requests for more tasks */
	quicklist_push_pending();
	if (p & DASH_PUSH_PAGE) {
		push_widget_state();
	}
	if (p & DASH_PUSH_MAIN) {
		push_page_state();
	}
}

static void dashboard_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len >= 2 && pkt[1] == EVT_DASHBOARD_SHOWN && is_master() == 1) {
		/* the left lens starts from the same tile (0x501444: "the slave adopts the
		 * master's index"), and with the notes of a Note tile */
		peer_view();
		push_page_state();
		for (int i = 0; i < dash.layout.count; i++) {
			if (dash.layout.seq[i] == DASH_WIDGET_NOTE) {
				note_peer_sync();
				break;
			}
		}
	}
}

static void poll_kick(struct k_timer *timer)
{
	link_kick();
}

static void dashboard_tick(struct ble_context *ctx)
{
	struct GlassesState *gs = get_dashboard_state();
	bool up = gs->dashboard_mode == SCREEN_DASHBOARD;

	view_tick();
	if (is_master() == 1 && up) {
		int64_t now = k_uptime_get();

		if (dash.expire_ms == 0) {
			dash.expire_ms = now + EXPIRE_CHECK_MS;
		} else if (now >= dash.expire_ms) {
			dash.expire_ms = now + EXPIRE_CHECK_MS;
			calendar_check();
		}
		/* a left lens that missed a view (it was away, or started late) catches up */
		if (now - dash.view_ms >= VIEW_RESEND_MS) {
			peer_view();
		}
	} else {
		dash.expire_ms = 0;
	}
	if (dash.shown) {
		if (!up) {
			dash.shown = false;
		} else if (count_unread_messages() != dash.unread) {
			dashboard_push_status();
		}
	}
	if (dash.asked_ms != 0) {
		/* a dashboard that cannot come up now (the case, an update) is not owed */
		if (up || gs->dashboard_ts->dashboard_hold != DASHBOARD_HOLD_PHONE) {
			dash.asked_ms = 0;
		} else if (k_uptime_get() - dash.asked_ms > SHOW_ASK_MAX_MS) {
			gs->dashboard_ts->dashboard_hold = 0;
			dash.asked_ms = 0;
		}
	}
	if (!dash.shown && dash.asked_ms == 0) {
		k_timer_stop(&poll_timer);
	}
}

static void dashboard_init(void)
{
	k_timer_init(&poll_timer, poll_kick, NULL);
	dash.page_package = PAGE_PACKAGE_FIRST;
	dash.status_package = STATUS_PACKAGE_FIRST;
	/* until the watchface service has read its file */
	dashboard_set_layout(NULL);
}

G2_SERVICE_DEFINE(dashboard, .sid = SID_DASHBOARD, .handle = handle_dashboard,
		  .event = dashboard_event, .tick = dashboard_tick, .init = dashboard_init);
