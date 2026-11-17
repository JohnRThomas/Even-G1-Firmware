/*
 * Phone protocol: what the dashboard service (0x01, svc_dashboard.c) offers the services
 * around it: the watchface layout of the dashboard extension service (0x1F,
 * svc_dashboard_ext.c) and the pushes of the dashboard's opening (service.c).
 */
#ifndef SVC_DASHBOARD_H_
#define SVC_DASHBOARD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/util.h>

/* widget_component_seq, the entries of a layout's widgetSeq: 0 news, 1 stock, 2 schedule,
 * 3 health, 4 quicklist, 6 note (firmware 2.3.2.14); 5 (USER_DEF) is no widget of a G2's */
#define DASH_WIDGET_NOTE     6
#define DASH_WIDGET_KINDS    7
/* a widget a G2 builds a tile of (FUN_0057c108: below 5, or 6) */
#define DASH_WIDGET_KNOWN(w) ((w) < 5 || (w) == DASH_WIDGET_NOTE)
/* the tiles of a layout (dashboard_layout_set 0x576d9e clamps to 5) */
#define DASH_WIDGETS_MAX  5

/*
 * A layout as dashboard_layout_set (0x576d9e) keeps it: where the watch face stands, the
 * widgets of the tiles, and the watch face (the member of watchfaceLayout and what the
 * renderers read of its cfg).
 */
struct dash_layout {
	uint8_t pos;   /* 0 LEFT, 1 CENTER, 2 RIGHT */
	uint8_t count; /* tiles, at most DASH_WIDGETS_MAX; 0: the watch face alone */
	uint8_t seq[DASH_WIDGETS_MAX];
	uint8_t face;    /* watch face layout 1..4 */
	uint8_t align;   /* layouts 2..4: alignIndex 0 left, 1 middle, 2 right */
	uint8_t clock;   /* layouts 1, 2: clockType */
	uint8_t date;    /* layouts 2, 3: dateEn */
	uint8_t temp;    /* layout 3: temperatureEn */
	uint8_t n_comp;  /* complications: layout 1 left and right, layout 2 up to three rows */
	uint8_t comp[3]; /* watchfaceComponentList: 0 none, 1 temperature, 2 sunset, 3 next rain,
			  * 4 notifications, 5 heart rate, 6 steps, 7 calories, 8 SpO2, 9 sleep */
};
/* The layout to use; NULL: the G2's built-in one (ROM 0x6f7414). */
void dashboard_set_layout(const struct dash_layout *l);
const struct dash_layout *dashboard_layout(void);
/* Has the dashboard come up from the idle display, as RequestDisplayStartUp(1) of a G2;
 * the right lens only, and only where a start request is taken. */
void dashboard_request_show(void);
/* The tile in front: its widget (widget_component_seq 0 news .. 4 quicklist, 6 note),
 * DASH_NO_WIDGET for a layout without widgets (the clock alone); *index and *count tell the
 * tile dots. Any thread. */
#define DASH_NO_WIDGET 0xff
uint8_t dashboard_tile(uint8_t *index, uint8_t *count);

/* the dashboard's pages: the main one and the widgets' (opened by a click on the tile) */
enum dash_page {
	DASH_PAGE_MAIN,
	DASH_PAGE_NEWS_LIST,
	DASH_PAGE_NEWS_TEXT,
	DASH_PAGE_STOCK,
	DASH_PAGE_CALENDAR,
	DASH_PAGE_QUICKLIST,
	DASH_PAGE_HEALTH,
};
#define DASH_QL_BYTES 5 /* a bit for each of the quicklist's 40 tasks */

/*
 * What the dashboard shows, the same on both lenses. The right lens changes it (the gestures,
 * ui/screens/dashboard_g2.c and dashboard_pages.c, on the display thread) and commits it: the
 * left lens is given it over the lens bus and draws it.
 */
struct dash_view {
	uint8_t tile;  /* the tile in front */
	uint8_t page;  /* enum dash_page */
	/* stocks, health: the page of the widget shown (from 0); news list, quicklist: the row
	 * in focus; article: which one */
	uint8_t index;
	uint8_t state;   /* news list: enum dash_news_state */
	uint16_t scroll; /* calendar, article: px scrolled */
	/* the page of quotes the stock tile shows: the one its page was left on (0x5043b8) */
	uint8_t stock_page;
	/* counts the closings of the quicklist page; `done` then names the tasks that leave
	 * the list with it */
	uint8_t ql_seq;
	uint8_t done[DASH_QL_BYTES]; /* quicklist page: bit i: task i is ticked */
};
/* the end of the news list (News_Widget_ext_init 0x50c758, its end item) */
enum dash_news_state {
	DASH_NEWS_LIST,     /* the frame is on an article */
	DASH_NEWS_END,      /* past the last one, the end item in the middle: "scroll to refresh" */
	DASH_NEWS_UPDATING, /* the app was asked for newer news */
	DASH_NEWS_FAILED,   /* it did not answer in time */
	/* with the two above: the end item stands in the middle (else the last article does) */
	DASH_NEWS_AT_END = 0x80,
};
struct dash_view *dashboard_view(void);
/* The right lens, after a change: the view to the left lens, and what the app is told of it
 * (DASH_PUSH_*; sent by the BLE work thread). */
#define DASH_PUSH_PAGE BIT(0) /* the state of the widget's page that is open */
#define DASH_PUSH_MAIN BIT(1) /* the main page's state: the tile in front and its widget */
void dashboard_view_commit(uint32_t pushes);
/* DEV_NOTIFY_NEWS_EVENT {eventID, value} (NewsNotifyEvent) and DEV_REQUEST_NEWS_UPGRADE; the
 * right lens, any thread */
enum {
	NEWS_EXPAND_LIST,
	NEWS_BACK_WIDGET,
	NEWS_LIST_SCROLL,
	NEWS_EXPAND_TEXT,
	NEWS_BACK_LIST,
	NEWS_REQUEST_UPGRADE = 0x80, /* not an event: the request for newer news */
};
void dashboard_news_push(uint8_t event, uint8_t value);
/* The Note tile's page (svc_note.c, the BLE work thread): its list (detail false) or a note
 * (true) is shown; the app is told when that is another page than the one it was told of
 * last. */
void dashboard_note_page(bool detail);
/* svc_dashboard_ext.c: a record of the dashboard to the other lens (it shares the layout
 * file's lens bus channel; lens_bus_send()'s answer), and the one that came (the lens bus
 * thread). */
int dashboard_peer_send(const void *data, size_t len);
void dashboard_peer_rx(const uint8_t *data, size_t len);
/* the kind (first byte) of the record that carries the Note tile's notes (svc_note.c) */
#define DASH_PEER_NOTES 3

/* What the weather message says beside the temperature (rWeatherStatus 6..9), for the watch
 * face's sunset and next-rain complications. */
struct dash_weather {
	uint8_t rain_icon; /* rainfallProbabilityIcon: 1 the rain cloud, else the umbrella */
	uint8_t sunset;    /* sunsetSelect: not 0 the sunset, 0 the sunrise */
	char rain[32];     /* rainfallProbabilityHintString */
	char sun[32];      /* sunsetStringHint */
	char status[32];   /* weatherStatusString ("Cloudy"), watch face 3's weather line */
};
const struct dash_weather *dashboard_weather(void);
/* rScheduleWidget.scheduleAuthority: the app may read the phone's calendar */
bool dashboard_calendar_allowed(void);
/* Counts the changes of what the widgets show (the phone's data); any thread. */
uint32_t dashboard_data_gen(void);
void dashboard_data_changed(void);
/* Local time minus UTC in seconds, from the app's TimeSync (svc_devcfg.c): the widgets' time
 * stamps are UTC. */
void dashboard_set_zone(int8_t quarter_hours);
int32_t dashboard_zone_s(void);

/* The status components push of the dashboard's opening; the right lens only. */
void dashboard_push_status(void);

/*
 * svc_dashboard_ext.c: no screen may come up from the idle display, and a dashboard that
 * is up closes (the G2's DispStartBlocking, on while a layout file is uploaded). Asked by
 * the screen task of the right lens.
 */
bool display_start_blocked(void);

#endif /* SVC_DASHBOARD_H_ */
