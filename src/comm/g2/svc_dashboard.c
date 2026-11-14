/*
 * Phone protocol: dashboard (0x01), the content of the glasses' home screen
 * (ui/screens/dashboard.c): its base settings, the weather of the status line and the
 * calendar, stock and news widgets; the right lens tells the app which page it shows.
 * Every message is a DashboardDataPackage {1 commandId, 2 magicRandom, commandId + 2: the
 * message of that command}:
 *   2  Dashboard_Receive, 4 DashboardReceiveFromApp {1 packageId, 2 DashboardDisplaySetting,
 *      3 DashboardContent {1 rStatusComponent {1 weather}, 2 rWidgetComponent {1 news,
 *      2 stock, 3 schedule}}}       -> 1 Dashboard_Respond, 3 {1 packageId, 2 flag}
 *   5  REQUEST_NEWS_INFO (news V2)    -> 6 RESPONSE_NEWS_INFO, 8 ResponseNewsFifoMsg
 *   7  APP_REQUEST_NEWS_INFO          -> 8, 10 DeviceResponseNewsInfo {1 count, 2 newsId[]}
 *   9  APP_SEND_NEWS_DATA, 11         -> 10, 12 {1 sessionId, 2 sessionTotalCount,
 *                                        3 sessionNewsIndex, 4 newsId, 5 newsStatus}
 *   13 APP_REQUEST_CLEAR_ALL_DATA     -> 14, 16
 *   3  APP_Respond, 6 DashboardSendToApp: the page state and the status components, pushed
 *      when the dashboard opens
 * The G1 dashboard shows one widget, the main widget (displayMode), in the pane beside the
 * clock; the order of the other widgets and of the status icons has no place on it.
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
#include "services/notifications/notify.h"
#include "system/retained_mem.h"
#include "ui/screens/dashboard.h"

enum dash_cmd {
	DASH_RESPOND = 1,
	DASH_RECEIVE = 2,
	DASH_APP_RESPOND = 3,
	DASH_NEWS_INFO_V2 = 5,
	DASH_NEWS_INFO = 7,
	DASH_NEWS_DATA = 9,
	DASH_CLEAR_ALL = 13,
};

/* DashboardRespondToApp.flag */
enum dash_flag {
	DASH_OK = 0,
	DASH_PARAMETER_ERROR = 1,
	DASH_NEWS_VERSION_ERROR = 2,
};

#define TEMP_UNIT_FAHRENHEIT     2 /* TemperatureUnit */
#define NEWS_SESSION_EMPTY       1 /* AppSendNewsData.sessionStatus: the app has no news */
#define PAGE_TYPE_DASHBOARD_MAIN 1 /* PageType */
/* the G2's ResponseNewsFifoMsg to the V2 count request, whose news path it refuses */
#define NEWS_V2_COUNT            0x55aa
/* glasses event: the dashboard opened (ui_DashBoard_task) */
#define EVT_DASHBOARD_SHOWN      0x1e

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

#define NO_PANE 0xff

/*
 * DashboardMainWidgetMode (displayMode) -> the G1 pane (dashboard_ts.area) and the
 * WidgetType the page state names. Health and map have no G1 pane the app fills: the
 * dashboard shows the clock alone.
 */
static const struct {
	uint8_t area;
	uint8_t widget;
} main_widgets[] = {
	{0, 4},       /* 0 quick note: the notes pane, WIDGET_QUICKLIST */
	{NO_PANE, 5}, /* 1 health */
	{1, 2},       /* 2 stocks */
	{3, 3},       /* 3 calendar */
	{2, 1},       /* 4 news */
	{NO_PANE, 0}, /* 5 map */
};

/* WeatherType -> G1 weather icon: the same list with sunny / night and thunderstorm /
 * thunder swapped, 0 no weather */
static const uint8_t weather_icons[] = {0, 16, 2, 3, 4, 5, 6, 8, 7, 9, 10, 11, 12, 13, 14, 15, 1};

/* the stock pane's chart (stock_item.image): 1 bit per pixel, rows of CHART_W / 8 bytes */
#define CHART_W 184
#define CHART_H 82
BUILD_ASSERT(CHART_W / 8 * CHART_H == sizeof(stock_items[0].image));

static struct {
	uint8_t main_widget; /* displayMode; ARRAY_SIZE(main_widgets) until the app sent it */
	bool clock_only;     /* the watchface (service 0x1F) is the clock alone */
	uint32_t page_package;
	uint32_t news_id[ARRAY_SIZE(news_items)];
	/* the calendar as it arrives, one event per message, shown once the last one came */
	struct schedule_item sched[ARRAY_SIZE(schedule_items)];
} dash;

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

/* The pane shows the main widget; the clock is alone when the main widget has no pane or
 * the watchface is the clock alone. */
static void apply_layout(void)
{
	struct dashboard_ts_context *ts = dash_ts();
	uint8_t area = dash.main_widget < ARRAY_SIZE(main_widgets)
			       ? main_widgets[dash.main_widget].area
			       : ts->area;

	if (area == NO_PANE || dash.clock_only) {
		ts->disp_mode = LAYOUT_MINIMAL;
	} else {
		ts->disp_mode = LAYOUT_DUAL;
		ts->area = area;
	}
}

void dashboard_set_clock_only(bool on)
{
	dash.clock_only = on;
	apply_layout();
}

/* DashboardDisplaySetting {1 displayMode, 2/3 statusDisplayOrder, 4/5 widgetDisplayOrder,
 * 6 halfDayFormat, 7 temperatureUnit} */
static void apply_settings(const uint8_t *m, uint32_t len)
{
	struct dashboard_ts_context *ts = dash_ts();
	uint32_t mode = (uint32_t)pb_get_varint(m, len, 1, 0);
	uint32_t unit = (uint32_t)pb_get_varint(m, len, 7, 0);

	if (mode < ARRAY_SIZE(main_widgets)) {
		dash.main_widget = mode;
	}
	/* halfDayFormat 1 is the 12-hour clock; as on the G2 every settings message sets it */
	ts->time_disp_mode = pb_get_varint(m, len, 6, 0) == 1;
	/* temperatureUnit 0 (unknown, what the app writes) leaves the unit as it is */
	if (unit != 0) {
		ts->temp_unit = unit == TEMP_UNIT_FAHRENHEIT;
	}
	apply_layout();
	save_dashboard_ts_to_ncs_mem();
}

/* rWeatherStatus {1 temperature (float, Celsius), 2 unit to show it in, 3 type,
 * 4 updateTime, 5..9 texts}: the icon and the temperature of the status line */
static void apply_weather(const uint8_t *m, uint32_t len)
{
	struct dashboard_ts_context *ts = dash_ts();
	float t = get_float(m, len, 1);
	uint32_t unit = (uint32_t)pb_get_varint(m, len, 2, 0);
	uint32_t type = (uint32_t)pb_get_varint(m, len, 3, 0);
	int c = (int)(t < 0.0f ? t - 0.5f : t + 0.5f);

	ts->weather_icon = type < sizeof(weather_icons) ? weather_icons[type] : 0;
	ts->temperature = (uint8_t)CLAMP(c, INT8_MIN, INT8_MAX);
	if (unit != 0) {
		ts->temp_unit = unit == TEMP_UNIT_FAHRENHEIT;
	}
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
}

/* No article in the news pane, which shows `mode` instead. */
static void clear_news(uint8_t mode)
{
	for (size_t i = 0; i < ARRAY_SIZE(news_items); i++) {
		news_items[i].valid = 0;
	}
	cleanNewsIndex();
	dash_ts()->news_mode = mode;
}

/*
 * AppSendNewsData {1 sessionId, 2 sessionStatus, 3 sessionTotalCount, 4 sessionNewsIndex,
 * 5 newsId, 6 title, 7 reportTime, 8 source, 9 content}: one article into its slot (five,
 * as on the G2). With the last article of the session the slots after it are emptied and
 * the pane shows the list. Returns the newsStatus: 0 stored, 1 not (the app sends it again).
 */
static uint32_t store_news(const uint8_t *m, uint32_t len)
{
	uint32_t total = (uint32_t)pb_get_varint(m, len, 3, 0);
	uint32_t idx = (uint32_t)pb_get_varint(m, len, 4, 0);
	struct news_item *it;
	size_t n;

	if (pb_get_varint(m, len, 2, 0) == NEWS_SESSION_EMPTY) {
		clear_news(NEWS_NO_FEED);
		return 0;
	}
	if (idx >= ARRAY_SIZE(news_items)) {
		return 1;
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
	if (idx + 1 >= total) {
		for (size_t i = idx + 1; i < ARRAY_SIZE(news_items); i++) {
			news_items[i].valid = 0;
		}
		cleanNewsIndex();
		dash_ts()->news_mode = PANE_LIST;
	}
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
		/* news in this message (V2): refused as by the G2, the app then takes the V3 path */
		flag = DASH_NEWS_VERSION_ERROR;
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

static void handle_dashboard(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	/* the request fields the news data answer echoes: sessionId, sessionTotalCount,
	 * sessionNewsIndex, newsId */
	static const uint8_t news_echo[] = {1, 3, 4, 5};
	uint32_t rsp = DASH_RESPOND;
	struct pb_writer w;
	const uint8_t *m;
	uint32_t m_len;
	size_t mark;

	if (cmd == DASH_NEWS_INFO_V2 || cmd == DASH_NEWS_INFO || cmd == DASH_NEWS_DATA ||
	    cmd == DASH_CLEAR_ALL) {
		rsp = cmd + 1;
	}
	m = pb_get_bytes(msg->payload, msg->len, cmd + 2, &m_len);
	reply_begin(&w, rsp, magic);
	mark = pb_sub_begin(&w, rsp + 2);
	switch (cmd) {
	case DASH_RECEIVE:
		put_nonzero(&w, 1, pb_get_varint(m, m_len, 1, 0));
		put_nonzero(&w, 2, receive(m, m_len));
		break;
	case DASH_NEWS_INFO_V2:
		pb_put_varint(&w, 1, NEWS_V2_COUNT);
		break;
	case DASH_NEWS_INFO:
		put_news_info(&w);
		break;
	case DASH_NEWS_DATA: {
		uint32_t status = store_news(m, m_len);

		for (size_t i = 0; i < ARRAY_SIZE(news_echo); i++) {
			put_nonzero(&w, i + 1, pb_get_varint(m, m_len, news_echo[i], 0));
		}
		put_nonzero(&w, 5, status);
		break;
	}
	case DASH_CLEAR_ALL:
		clear_news(PANE_LOADING);
		pb_put_varint(&w, 1, 1);
		break;
	default:
		pb_put_varint(&w, 2, DASH_PARAMETER_ERROR);
		break;
	}
	pb_sub_end(&w, mark);
	reply_send(msg, &w);
}

/* DashboardSendToApp {1 packageId, 5 sPageStateSync {1 PageType, 2 DashboardMainPageState
 * {1 tile, 2 widget}}}: the main page, its first tile (the pane) on the main widget */
static void push_page_state(void)
{
	uint8_t widget = dash.main_widget < ARRAY_SIZE(main_widgets)
				 ? main_widgets[dash.main_widget].widget
				 : 0;
	struct pb_writer w;
	size_t m6, m5, m2;

	reply_begin(&w, DASH_APP_RESPOND, link_next_seq());
	m6 = pb_sub_begin(&w, 6);
	pb_put_varint(&w, 1, ++dash.page_package);
	m5 = pb_sub_begin(&w, 5);
	pb_put_varint(&w, 1, PAGE_TYPE_DASHBOARD_MAIN);
	m2 = pb_sub_begin(&w, 2);
	put_nonzero(&w, 2, widget);
	pb_sub_end(&w, m2);
	pb_sub_end(&w, m5);
	pb_sub_end(&w, m6);
	if (!w.err) {
		link_notify(SID_DASHBOARD, w.buf, w.len);
	}
}

/* The dashboard opened: the right lens reports its page state. */
/*
 * The status components, sent after the page state at each opening: {1: 3, 6: {1 packageId,
 * 3 sStatusComponent {1 sNotificationStatus {1 unreadCount}, 2 sPowerStatus {}}}}. The power
 * values are left out, as in every capture of a G2.
 */
static void push_status(void)
{
	struct pb_writer w;
	size_t m6, m3, m1;

	reply_begin(&w, DASH_APP_RESPOND, link_next_seq());
	m6 = pb_sub_begin(&w, 6);
	pb_put_varint(&w, 1, ++dash.page_package);
	m3 = pb_sub_begin(&w, 3);
	m1 = pb_sub_begin(&w, 1);
	put_nonzero(&w, 1, count_unread_messages());
	pb_sub_end(&w, m1);
	pb_put_bytes(&w, 2, NULL, 0);
	pb_sub_end(&w, m3);
	pb_sub_end(&w, m6);
	if (!w.err) {
		link_notify(SID_DASHBOARD, w.buf, w.len);
	}
}

static void dashboard_event(struct ble_context *ctx, const uint8_t *pkt, uint16_t len)
{
	if (len >= 2 && pkt[1] == EVT_DASHBOARD_SHOWN && is_master() == 1) {
		push_page_state();
		push_status();
	}
}

static void dashboard_init(void)
{
	dash.main_widget = ARRAY_SIZE(main_widgets);
}

G2_SERVICE_DEFINE(dashboard, .sid = SID_DASHBOARD, .handle = handle_dashboard,
		  .event = dashboard_event, .init = dashboard_init);
