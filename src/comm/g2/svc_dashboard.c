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
 * Which widget the dashboard shows is the layout's (the watchface file of service 0x1F,
 * svc_dashboard_ext.c), not this service's displayMode or widget order, which a G2 stores
 * and never reads. The G1 dashboard has one pane beside the clock: it shows the widget of
 * the layout's tile in front, which is the first one (the G2 changes tiles by a slide).
 * Everything a message changes is the state the screen draws from (dashboard_ts and the
 * panes' schedule_items / stock_items / news_items), so that the left lens, given the same
 * messages, draws the same; only the right lens pushes.
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/util.h>
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/svc_dashboard.h"
#include "comm/g2/svc_health.h"
#include "comm/g2/svc_lists.h"
#include "services/notifications/notify.h"
#include "services/tasks/tasks.h"
#include "system/monitor.h"
#include "system/retained_mem.h"
#include "ui/display_thread.h"
#include "ui/screen_ids.h"
#include "ui/hub/hub.h"
#include "ui/screens/dashboard.h"
#include "ui/sys_pages.h"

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
 * PageWidgetType the page state names (the G2's table: FUN_00518090).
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
};
BUILD_ASSERT(ARRAY_SIZE(widgets) == DASH_WIDGET_KINDS);

/* WeatherType -> G1 weather icon: the same list with sunny / night and thunderstorm /
 * thunder swapped, 0 no weather */
static const uint8_t weather_icons[] = {0, 16, 2, 3, 4, 5, 6, 8, 7, 9, 10, 11, 12, 13, 14, 15, 1};

/* the stock pane's chart (stock_item.image): 1 bit per pixel, rows of CHART_W / 8 bytes */
#define CHART_W 184
#define CHART_H 82
BUILD_ASSERT(CHART_W / 8 * CHART_H == sizeof(stock_items[0].image));

static struct {
	/* the layout: the widgets of the tiles, and the tile in front */
	uint8_t count;
	uint8_t seq[DASH_WIDGETS_MAX];
	uint32_t page_package;   /* packageId of the next page state */
	uint32_t status_package; /* ... of the next status */
	bool shown;              /* the dashboard is up and its pushes went out */
	uint8_t unread;          /* the unread count of the last status */
	int64_t asked_ms;        /* when the dashboard was asked for; 0: not, or it has come */
	uint32_t news_session;   /* sessionId of the articles held */
	uint32_t news_id[ARRAY_SIZE(news_items)];
	/* the calendar as it arrives, one event per message, shown once the last one came */
	struct schedule_item sched[ARRAY_SIZE(schedule_items)];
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

/* A dashboard that is up draws the changed content of its pane (on each lens: the left one
 * has taken the same message). */
static void redraw(void)
{
	if (get_dashboard_state()->dashboard_mode == SCREEN_DASHBOARD) {
		display_reflash_screen(SCREEN_DASHBOARD);
	}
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

	if (dash.count == 0) {
		ts->disp_mode = LAYOUT_MINIMAL;
	} else {
		ts->disp_mode = LAYOUT_DUAL;
		ts->area = widgets[dash.seq[view.tile]].area;
	}
}

void dashboard_set_layout(const uint8_t *seq, uint8_t count)
{
	/* a changed layout starts at its first tile (the G2 resets its saved tile) */
	if (count != dash.count || memcmp(seq, dash.seq, count) != 0) {
		view.tile = 0;
	}
	dash.count = count;
	memcpy(dash.seq, seq, count);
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
		it->valid = 1;
	}
	if (num + 1 < total) {
		return;
	}
	memcpy(schedule_items, dash.sched, sizeof(schedule_items));
	n = MIN(total, ARRAY_SIZE(schedule_items));
	if (ts->sched_num != n) {
		cleanCalenadrIndex();
	}
	ts->sched_num = n;
	ts->sched_mode = n != 0 ? SCHED_LIST : SCHED_NONE;
	redraw();
}

/* brightPrice (packed floats) as a line across the chart, from its lowest to its highest
 * point */
static void draw_chart(uint8_t *img, const uint8_t *pts, uint32_t len)
{
	uint32_t n = len / sizeof(float);
	float lo, hi, v[2];
	int prev = -1;

	memset(img, 0, CHART_W / 8 * CHART_H);
	if (n < 2) {
		return;
	}
	memcpy(&lo, pts, sizeof(lo));
	hi = lo;
	for (uint32_t i = 1; i < n; i++) {
		memcpy(v, &pts[i * sizeof(float)], sizeof(float));
		lo = MIN(lo, v[0]);
		hi = MAX(hi, v[0]);
	}
	for (int x = 0; x < CHART_W; x++) {
		float pos = (float)x * (n - 1) / (CHART_W - 1);
		uint32_t i = MIN((uint32_t)pos, n - 2);
		int y = CHART_H / 2;
		int a;

		memcpy(v, &pts[i * sizeof(float)], sizeof(v));
		if (hi > lo) {
			float p = v[0] + (v[1] - v[0]) * (pos - i);

			y = CLAMP((int)((hi - p) * (CHART_H - 1) / (hi - lo) + 0.5f), 0, CHART_H - 1);
		}
		/* joined to the previous column */
		a = prev < 0 ? y : prev;
		for (int r = MIN(a, y); r <= MAX(a, y); r++) {
			img[r * (CHART_W / 8) + x / 8] |= BIT(x & 7);
		}
		prev = y;
	}
}

/*
 * rStockWidget {1 stockTotal, 2 stockNum, 3 Stock {1 stockCode, 4 priceChangePercent,
 * 5 currentPrice, 6 companyName, 13 changingTrend, 16 brightPrice ...}}, one stock per
 * message into its slot of the pane (which holds four). With the last one the slots after
 * it are emptied; a total of 0 empties the pane ("No Data Selected").
 */
static void apply_stock(const uint8_t *m, uint32_t len)
{
	uint32_t total = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t num = (uint32_t)pb_get_varint(m, len, 2, 0);
	const uint8_t *s, *pts;
	uint32_t s_len, pts_len;

	s = pb_get_bytes(m, len, 3, &s_len);
	if (s != NULL && total != 0 && num < ARRAY_SIZE(stock_items)) {
		struct stock_item *it = &stock_items[num];
		float price = get_float(s, s_len, 5);
		float pct = get_float(s, s_len, 4);
		uint32_t trend = (uint32_t)pb_get_varint(s, s_len, 13, 0);

		pb_get_string(s, s_len, 1, it->code, sizeof(it->code));
		pb_get_string(s, s_len, 6, it->company, sizeof(it->company));
		snprintf(it->price, sizeof(it->price), "%.2f", (double)price);
		/* the change since the previous close, of which the percentage is */
		snprintf(it->price_change, sizeof(it->price_change), "%+.2f",
			 pct > -100.0f ? (double)(price * pct / (100.0f + pct)) : 0.0);
		snprintf(it->change_rate, sizeof(it->change_rate), "%+.2f%%", (double)pct);
		/* changingTrend 1 up, 2 down; the pane's arrow: 0 flat, 1 up, 2 down */
		it->change_status = trend <= 2 ? trend : 0;
		pts = pb_get_bytes(s, s_len, 16, &pts_len);
		draw_chart(it->image, pts, pts_len);
		it->image_len = sizeof(it->image);
		it->valid = 1;
	}
	if (num + 1 < total) {
		return;
	}
	for (uint32_t i = total != 0 ? num + 1 : 0; i < ARRAY_SIZE(stock_items); i++) {
		stock_items[i].valid = 0;
	}
	if (stocks_index >= MIN(total, ARRAY_SIZE(stock_items))) {
		cleanStocksIndex();
	}
	dash_ts()->stocks_mode = total != 0 ? PANE_LIST : PANE_NO_DATA;
	redraw();
}

/* No article in the news pane, which shows `mode` instead. */
static void clear_news(uint8_t mode)
{
	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		news_items[i].valid = 0;
	}
	cleanNewsIndex();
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
	size_t n;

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
	/* the title, then on the next line the article dimmed: U+200B toggles the dim text
	 * of the pane */
	n = pb_get_string(m, len, 6, it->text, sizeof(it->text) - 5);
	memcpy(&it->text[n], "\n\xe2\x80\x8b", 4);
	n += 4;
	pb_get_string(m, len, 9, &it->text[n], sizeof(it->text) - n);
	it->valid = 1;
	dash.news_id[idx] = (uint32_t)pb_get_varint(m, len, 5, 0);
	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		if (!news_items[i].valid) {
			return 0;
		}
	}
	cleanNewsIndex();
	dash_ts()->news_mode = PANE_LIST;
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

	push_begin(&w, dash.page_package++, &m6);
	m5 = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, PAGE_TYPE_DASHBOARD_MAIN);
	m2 = pb_sub_begin(&w, 2);
	put_nonzero(&w, 1, view.tile);
	pb_put_varint(&w, 2, dash.count != 0 ? widgets[dash.seq[view.tile]].widget : 1);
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

struct dash_view *dashboard_view(void)
{
	return &view;
}

static void wp_kick(atomic_val_t what);

void dashboard_view_commit(uint32_t pushes)
{
	if (is_master() != 1) {
		return;
	}
	apply_layout();
	dashboard_peer_send(&view, sizeof(view));
	if (pushes != 0) {
		wp_kick(pushes);
	}
}

/* the left lens: the right lens's view (the lens bus thread) */
void dashboard_peer_rx(const uint8_t *data, size_t len)
{
	if (is_master() == 1 || len != sizeof(view)) {
		return;
	}
	memcpy(&view, data, sizeof(view));
	if (view.tile >= MAX(dash.count, 1)) {
		view.tile = 0;
	}
	apply_layout();
	redraw();
}

/* ---- the widgets' pages ---- */

/*
 * A click on the main page opens the widget of the tile in front as a page of its own
 * (Dashboard_InputEventWarp 0x500bf8 -> 0x500338): a hub page of the dashboard's that lies
 * over it (ui/sys_pages.h), and the app is told which page is shown (sPageStateSync, as the
 * main page's). Stocks, calendar and health go back on a click or a double click
 * (stock_ext_event_handler 0x503580, calendar_extWidget_ReflashEvent_handler 0x506cb8,
 * health_ext_event_handler 0x5144c4). The news list (0x50b528) opens an article on a click
 * and goes back on a double click; the article (0x50c758) goes back to the list on a double
 * click; each step is a DEV_NOTIFY_NEWS_EVENT (the news pages have no page state). The
 * quicklist (0x5130a0) ticks the task in focus on a click, and on a double click goes back
 * and tells the app of the ticks (MULT_ITEMS MODIFY on 0x0C). The left bar's tap moves the
 * focus of a list (the G2's slide).
 */
enum wp_page { WP_NONE, WP_NEWS_LIST, WP_NEWS_TEXT, WP_STOCK, WP_CALENDAR, WP_QUICKLIST, WP_HEALTH };

/* PageType of each page, 0: none is sent */
static const uint8_t wp_type[] = {0, 0, 0, 3, 4, 5, 6};

#define DASH_NOTIFY_NEWS_EVENT 12 /* eDashboardCommandId DEV_NOTIFY_NEWS_EVENT */
#define NEWS_MAGIC             1  /* the news notices' magic (0x516344) */
/* NewsNotifyEvent */
enum { NEWS_EXPAND_LIST, NEWS_BACK_WIDGET, NEWS_LIST_SCROLL, NEWS_EXPAND_TEXT, NEWS_BACK_LIST };

/* what a page leaves for the BLE work thread */
#define WP_PUSH_PAGE  BIT(0)
#define WP_PUSH_MAIN  BIT(1)
#define WP_PUSH_NEWS  BIT(2)
#define WP_PUSH_TICKS BIT(3)

enum { WP_TITLE = 1, WP_BODY = 2, WP_LIST = 3 };

#define WP_ROWS 20

static struct {
	uint8_t page;
	uint8_t index; /* the row in focus, the page's number */
	uint8_t rows;
	uint8_t news_event[2]; /* the news notice owed: eventID, value */
	uint8_t changed[WP_ROWS]; /* the quicklist's tasks ticked */
	uint8_t n_changed;
	atomic_t push;
} wp;

static void wp_post(const struct hub_event *e);

BUILD_ASSERT(WP_PUSH_MAIN == DASH_PUSH_MAIN);

static void wp_kick(atomic_val_t what)
{
	atomic_or(&wp.push, what);
	link_kick();
}

static void wp_news(uint8_t event, uint8_t value)
{
	wp.news_event[0] = event;
	wp.news_event[1] = value;
	wp_kick(WP_PUSH_NEWS);
}

/* the title over a text, or over a list of `rows` items */
static int wp_layout(bool list, const char *title, const char *body)
{
	struct hub_container_def c[2] = {
		{.kind = HUB_KIND_TEXT,
		 .id = WP_TITLE,
		 .flags = HUB_CF_CENTER | HUB_CF_DOTS,
		 .font = HUB_FONT_FG29,
		 .y = 8,
		 .w = HUB_CANVAS_W,
		 .h = 32,
		 .text = {title, 0}},
		{.kind = list ? HUB_KIND_LIST : HUB_KIND_TEXT,
		 .id = list ? WP_LIST : WP_BODY,
		 .flags = list ? HUB_CF_SEL_BORDER : 0,
		 .x = 24,
		 .y = 48,
		 .w = HUB_CANVAS_W - 48,
		 .h = HUB_CANVAS_H - 56,
		 .cap = list ? WP_ROWS * (HUB_ITEM_MAX + 1) : 1024},
	};

	if (!list) {
		c[1].text = (struct hub_str){body, 0};
	}
	if (hub_owner() == SID_DASHBOARD) {
		return hub_rebuild(SID_DASHBOARD, c, 2);
	}
	return sys_page_open_over_dashboard(SID_DASHBOARD, c, 2, wp_post);
}

/* the title of article i: its text up to the line it ends at */
static struct hub_str news_title(int i)
{
	const char *nl = strchr(news_items[i].text, '\n');

	return (struct hub_str){news_items[i].text,
				nl ? (uint16_t)(nl - news_items[i].text) : 0};
}

static void wp_news_list(void)
{
	struct hub_str items[ARRAY_SIZE(news_items)];

	wp.rows = 0;
	for (int i = 0; i < ARRAY_SIZE(news_items); i++) {
		if (news_items[i].valid) {
			items[wp.rows++] = news_title(i);
		}
	}
	if (wp_layout(true, "News", NULL) == 0) {
		hub_set_list(SID_DASHBOARD, WP_LIST, items, wp.rows, wp.index);
		wp.page = WP_NEWS_LIST;
	}
}

static void wp_news_text(void)
{
	const struct news_item *it = &news_items[wp.index];
	char body[sizeof(it->text) + sizeof(it->source) + 2];
	const char *nl = strchr(it->text, '\n');

	/* the source, then the article (past the title and the pane's dim marker) */
	snprintf(body, sizeof(body), "%s\n%s", it->source, nl ? nl + 4 : "");
	if (wp_layout(false, "", body) == 0) {
		hub_set_text(SID_DASHBOARD, WP_TITLE, news_title(wp.index).s,
			     news_title(wp.index).len);
		wp.page = WP_NEWS_TEXT;
	}
}

static void wp_quicklist(void)
{
	/* quicklist_line() keeps one line: each one copied out of it */
	static char lines[WP_ROWS][HUB_ITEM_MAX + 1];
	struct hub_str items[WP_ROWS];

	wp.rows = MIN(quicklist_count(), WP_ROWS);
	for (uint8_t i = 0; i < wp.rows; i++) {
		snprintf(lines[i], sizeof(lines[i]), "%s", quicklist_line(i));
		items[i] = (struct hub_str){lines[i], 0};
	}
	if (wp.page == WP_QUICKLIST || wp_layout(true, "Quicklist", NULL) == 0) {
		hub_set_list(SID_DASHBOARD, WP_LIST, items, wp.rows, wp.index);
		wp.page = WP_QUICKLIST;
	}
}

static void wp_text_page(uint8_t page, const char *title, const char *body)
{
	if (wp_layout(false, title, body) == 0) {
		wp.page = page;
	}
}

/* the stock in front, its numbers */
static void wp_stock(void)
{
	const struct stock_item *it = &stock_items[0];
	char body[sizeof(stock_items[0].company) + 3 * sizeof(stock_items[0].price) + 8];

	snprintf(body, sizeof(body), "%s\n%s  %s  %s", it->company, it->price, it->price_change,
		 it->change_rate);
	wp_text_page(WP_STOCK, it->code, body);
}

static void wp_calendar(void)
{
	char body[512];
	size_t n = 0;

	body[0] = '\0';
	for (int i = 0; i < ARRAY_SIZE(schedule_items) && n < sizeof(body); i++) {
		if (schedule_items[i].valid) {
			n += snprintf(&body[n], sizeof(body) - n, "%s  %s\n%s\n",
				      schedule_items[i].time, schedule_items[i].title,
				      schedule_items[i].location);
		}
	}
	wp_text_page(WP_CALENDAR, "Calendar", n ? body : "No events");
}

static void wp_health(void)
{
	static const struct {
		uint8_t type;
		const char *name;
		const char *unit;
	} rows[] = {
		{HEALTH_STEPS, "Steps", ""},       {HEALTH_CALORIES, "Calories", " kcal"},
		{HEALTH_SLEEP, "Sleep", ""},       {HEALTH_HEART_RATE, "Heart rate", " bpm"},
		{HEALTH_BLOOD_OXYGEN, "SpO2", "%"},
	};
	char body[192];
	size_t n = 0;

	for (int i = 0; i < ARRAY_SIZE(rows) && n < sizeof(body); i++) {
		int v = (int)health_metric(rows[i].type)->value;

		n += v > 0 ? snprintf(&body[n], sizeof(body) - n, "%s  %d%s\n", rows[i].name, v,
				      rows[i].unit)
			   : snprintf(&body[n], sizeof(body) - n, "%s  -\n", rows[i].name);
	}
	wp_text_page(WP_HEALTH, "Health", body);
}

/* back to the main page: the dashboard comes back (unreported) and the app is told */
static void wp_back(void)
{
	wp.page = WP_NONE;
	hub_close(SID_DASHBOARD);
	sys_page_closed_back();
	wp_kick(WP_PUSH_MAIN);
}

/* the page's events wait here for the BLE work thread, which builds the pages (their texts
 * and the hub's records want more stack than the input and work-queue threads have) */
K_MSGQ_DEFINE(wp_evq, sizeof(struct hub_event), 4, 2);
#define WP_OPEN BIT(4) /* wp.push: a click on the main page asks for the widget's page */

static void wp_post(const struct hub_event *e)
{
	k_msgq_put(&wp_evq, e, K_NO_WAIT);
	link_kick();
}

static void wp_handle(const struct hub_event *e)
{
	bool click = e->type == HUB_EVT_CLICK && e->lens != HUB_LENS_LEFT;
	bool slide = e->type == HUB_EVT_CLICK && e->lens == HUB_LENS_LEFT;
	bool twice = e->type == HUB_EVT_DOUBLE_CLICK;

	if (e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT) {
		wp.page = WP_NONE;
		return;
	}
	if (slide && (wp.page == WP_NEWS_LIST || wp.page == WP_QUICKLIST) && wp.rows > 0) {
		wp.index = (wp.index + 1) % wp.rows;
		hub_select(SID_DASHBOARD, WP_LIST, wp.index);
		if (wp.page == WP_NEWS_LIST) {
			wp_news(NEWS_LIST_SCROLL, wp.index);
		} else {
			wp_kick(WP_PUSH_PAGE);
		}
		return;
	}
	switch (wp.page) {
	case WP_STOCK:
	case WP_CALENDAR:
	case WP_HEALTH:
		if (click || slide || twice) {
			wp_back();
		}
		break;
	case WP_NEWS_LIST:
		if (click && wp.rows > 0) {
			wp_news(NEWS_EXPAND_TEXT, wp.index);
			wp_news_text();
		} else if (twice) {
			wp_news(NEWS_BACK_WIDGET, 0);
			wp_back();
		}
		break;
	case WP_NEWS_TEXT:
		if (twice) {
			wp_news(NEWS_BACK_LIST, wp.index);
			wp_news_list();
		}
		break;
	case WP_QUICKLIST:
		if (click && wp.index < wp.rows) {
			bool seen = false;

			quicklist_set_done(wp.index, !quicklist_done(wp.index));
			for (uint8_t k = 0; k < wp.n_changed; k++) {
				seen |= wp.changed[k] == wp.index;
			}
			if (!seen && wp.n_changed < WP_ROWS) {
				wp.changed[wp.n_changed++] = wp.index;
			}
			wp_quicklist();
		} else if (twice) {
			wp_kick(WP_PUSH_TICKS);
			wp_back();
		}
		break;
	default:
		break;
	}
}

uint8_t dashboard_tile(uint8_t *index, uint8_t *count)
{
	*index = view.tile;
	*count = dash.count;
	return dash.count != 0 ? dash.seq[view.tile] : DASH_NO_WIDGET;
}

/* main page, master, any thread: a click opens the widget of the tile in front */
void dashboard_widget_open(void)
{
	if (is_master() == 1) {
		wp_kick(WP_OPEN);
	}
}

static void wp_open(void)
{
	uint8_t widget = dash.count != 0 ? dash.seq[view.tile] : 0;

	if (wp.page != WP_NONE || get_dashboard_state()->dashboard_mode != SCREEN_DASHBOARD) {
		return;
	}
	wp.index = 0;
	wp.n_changed = 0;
	switch (widget) {
	case 0:
		if (dash_ts()->news_mode != PANE_LIST) {
			return;
		}
		wp_news_list();
		if (wp.page != WP_NONE) {
			wp_news(NEWS_EXPAND_LIST, 0);
		}
		return;
	case 1:
		wp_stock();
		wp.index = 1;
		break;
	case 2:
		wp_calendar();
		break;
	case 3:
		wp_health();
		wp.index = 1;
		break;
	case 4:
		wp_quicklist();
		break;
	default:
		return;
	}
	if (wp.page != WP_NONE) {
		wp_kick(WP_PUSH_PAGE);
	}
}

/* the page state of the widget's page: {1 type, <member type + 1>: {...}} */
static void push_widget_state(void)
{
	struct pb_writer w;
	size_t m6, m5, mp;
	uint8_t page = wp.page;

	if (page == WP_NONE || wp_type[page] == 0) {
		return;
	}
	push_begin(&w, dash.page_package++, &m6);
	m5 = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, wp_type[page]);
	mp = pb_sub_begin(&w, wp_type[page] + 1);
	if (page == WP_QUICKLIST) {
		/* QuicklistExpandedPageState {1 count, 2 uids (packed, up to 10), 4 focused,
		 * 5 focusedCompleted} */
		uint8_t n = MIN(wp.rows, 10);
		uint8_t packed[10 * 5];
		size_t len = 0;

		for (uint8_t i = 0; i < n; i++) {
			uint32_t v = quicklist_uid(i);

			for (; v >= 0x80; v >>= 7) {
				packed[len++] = (uint8_t)(v | 0x80);
			}
			packed[len++] = (uint8_t)v;
		}
		put_nonzero(&w, 1, n);
		pb_put_bytes(&w, 2, packed, len);
		put_nonzero(&w, 4, wp.index);
		put_nonzero(&w, 5, quicklist_done(wp.index));
	} else {
		put_nonzero(&w, 1, wp.index);
	}
	pb_sub_end(&w, mp);
	pb_sub_end(&w, m5);
	push_end(&w, m6);
}

static void push_news_event(void)
{
	struct pb_writer w;
	size_t m;

	reply_begin(&w, DASH_NOTIFY_NEWS_EVENT, NEWS_MAGIC);
	m = pb_sub_begin(&w, 14);
	put_nonzero(&w, 1, wp.news_event[0]);
	put_nonzero(&w, 2, wp.news_event[1]);
	pb_sub_end(&w, m);
	link_notify(SID_DASHBOARD, w.buf, w.len);
}

static void widget_tick(void)
{
	struct hub_event e;
	atomic_val_t p;

	if (atomic_test_and_clear_bit(&wp.push, 4)) {
		wp_open();
	}
	while (k_msgq_get(&wp_evq, &e, K_NO_WAIT) == 0) {
		wp_handle(&e);
	}
	p = atomic_clear(&wp.push);

	if (p & WP_PUSH_NEWS) {
		push_news_event();
	}
	if (p & WP_PUSH_TICKS && wp.n_changed > 0) {
		quicklist_push_changes(wp.changed, wp.n_changed);
		wp.n_changed = 0;
	}
	if (p & WP_PUSH_PAGE) {
		push_widget_state();
	}
	if (p & WP_PUSH_MAIN) {
		push_page_state();
	}
}

static void dashboard_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len >= 2 && pkt[1] == EVT_DASHBOARD_SHOWN && is_master() == 1) {
		/* the left lens starts from the same tile (0x501444: "the slave adopts the
		 * master's index") */
		dashboard_peer_send(&view, sizeof(view));
		push_page_state();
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

	widget_tick();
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
	/* the G2's built-in layout (ROM 0x6f7414): news, stock, schedule, quicklist, health;
	 * the watchface service replaces it with the layout file's when it holds one */
	static const uint8_t builtin[] = {0, 1, 2, 4, 3};

	k_timer_init(&poll_timer, poll_kick, NULL);
	dash.page_package = PAGE_PACKAGE_FIRST;
	dash.status_package = STATUS_PACKAGE_FIRST;
	dashboard_set_layout(builtin, sizeof(builtin));
}

G2_SERVICE_DEFINE(dashboard, .sid = SID_DASHBOARD, .handle = handle_dashboard,
		  .event = dashboard_event, .tick = dashboard_tick, .init = dashboard_init);
