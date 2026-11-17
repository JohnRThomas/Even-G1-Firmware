/*
 * The notification page: a G2's app 4 (firmware 2.3.0.24: message_notify.c 0x4f8cf4 ..
 * 0x4f8f98, ui_msg_notif_list.c 0x56e7fc .. 0x5715f8, SVC_ANCC_NotificationMsgTreat 0x4a59e8;
 * ai_helpers/fw2/g2fw/notes/pages_part_notif.md), as a page of the hub (ui/hub/hub.h).
 *
 * One page is both the pop-up and the list: the card of one kept notification at a time,
 * the newest first, with a column of page dots at the left.
 *
 *   opened by   a new notification, while the app's "show at once" is on: on the newest
 *               card, closing by itself dispTime seconds after the last click or slide on
 *               it; or by the wearer (the menu's "Notifications", Even AI's skill): no
 *               closing time
 *   click       takes the notification shown out of the kept ones; the next one moves up,
 *               the page closes after the last
 *   next / previous   the card of the next older / newer notification (a G2's slides)
 *   double click      closes the page, the notifications stay
 *
 * The card (page init 0x571034, item 0x5705ec, fill 0x570894): 548 px wide, 1 px white, radius
 * 6, as high as its content and centred on row 99, at x 12 on the right eye and 28 on the
 * left; the app's icon in a box of 30 x 30, the app's name, the time (dim, right aligned), the
 * row "title | subtitle" and at most three lines of the message. Drawn with the G1's fonts and
 * its five notification icons; a G2's slide and fade animations are left out
 * (REAL-G2-DIFFERENCES.md).
 *
 * Where it comes up: from a dark display as the hub's page; over the dashboard, which shows
 * darkened below it and comes back after it (ui/sys_pages.h); in the place of the menu, Even
 * AI or one of the glasses' own pages (a G2's other foreground apps); and over the page of any
 * other app, which goes on under it, darkened too, as the hub's overlay.
 *
 * Everything here runs on the system work queue (the hub's events, the closing time, and
 * what other threads ask for through notification_page_changed() / notification_list_open()),
 * on the right lens; the hub shows the left lens the same page.
 */
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>

#include "main.h"
#include "comm/ble/ble_link.h"
#include "comm/g2/svc_dashboard.h"
#include "services/notifications/notify.h"
#include "services/storage/setting_store.h"
#include "ui/gui/gui.h"
#include "ui/hub/hub.h"
#include "ui/hub/hub_internal.h"
#include "ui/screen_ids.h"
#include "ui/screen_task.h"
#include "ui/screens/ui_notification.h"
#include "ui/sys_pages.h"
#include "util/date.h"

#define OWNER SID_NOTIFICATION

/* the G2's places: canvas pixels on the right eye, the left eye's 16 px further right
 * (x_shift -8 on the master, +8 on the other temple, 0x571034) */
#define EYE_DX     16
#define CARD_X     12
#define CARD_W     548
#define CARD_MID   99  /* the row a card is centred on */
#define CARD_H_MAX 198
#define PAD        17  /* border and padding: the card's content starts at (+17, +17) */
#define ICON_BOX   30
#define COL_X      63  /* the text column in the card */
#define COL_W      473
#define NAME_W     347
#define TIME_X     426
#define TIME_W     110
#define LINE_H     29  /* a line of the G2's foreground font */
#define LABEL_H    30  /* the box of a one-line label */
#define ROW_Y      59  /* title and subtitle: 12 px under the name */
#define BODY_DY    34  /* from that row to the message */
#define BODY_LINES 3
#define BODY_H_MAX 90  /* a higher message is cut to this, with "..." */
#define HALF_W     224 /* title and subtitle side by side: each at most this, or the two */
#define BOTH_W     449 /* this together; the separator between them takes 24 px */
#define SEP_W      24
#define SEP_X      11  /* the separator's line in its box: 1 x 14 px at (11, 5) */
#define SEP_Y      8   /* ... which is 3 px under the row's top */
#define SEP_H      14
#define DOTS_Y     93  /* the dot column: a window of 4 x 28 px at x 0 (left eye: 16) */
#define DOT        4
#define DOT_PITCH  12
#define DOTS_H     28
#define DOTS_SHOWN 3
#define EMPTY_Y    85  /* "No notifications" in the empty box (rows 0 .. 197) */

/* ANCC config byte 2 at 0: msg_notif_timer_mgr_start(10000) (0x571888) */
#define STAY_DEFAULT_S 10

/* container ids: clear of an app's own, for the card laid over an app's page, and of the
 * glasses' other overlays (ui/sys_menu.c: 236 and up), which overlay_up() must not take for
 * the card */
enum {
	C_COVER = 226, /* what the G2's page root hides: rows 0 .. 197 black, the rest darkened */
	C_CARD,
	C_ICON,
	C_NAME,
	C_TIME,
	C_TITLE,
	C_SEP,
	C_SUB,
	C_BODY,
	C_DOTS,
	C_COUNT = C_DOTS - C_COVER + 1,
};

/* ---- the app's icon ---- */

/* the G1's notification icons (resource type 4), 20 x 20 */
#define ICON_PHONE    0x36
#define ICON_MISSED   0x37
#define ICON_MESSAGE  0x38
#define ICON_CALENDAR 0x39
#define ICON_MAIL     0x3a

/*
 * The apps of the G2's icon table (ROM 0x6aa4d4, looked up by strcmp of the app identifier,
 * 0x5a6d6c) whose icon the G1 has a counterpart of. Every other app, the G2's 24 brand icons
 * included, gets the message icon, which is also the G2's icon of an unknown app.
 */
static const char *const apps_phone[] = {
	"com.apple.mobilephone",
	"com.android.even_phone",
	"com.android.dialer",
	"com.android.phone_incall",
};
static const char *const apps_missed[] = {
	"com.android.phone_missed",
	"com.apple.mobilephone_missed",
};
static const char *const apps_calendar[] = {
	"com.apple.mobilecal",         "com.android.even_calendar",    "com.google.calendar",
	"com.google.android.calendar", "com.samsung.android.calendar", "com.cron.app",
	"com.cron.calendar",
};
static const char *const apps_mail[] = {
	"com.apple.mobilemail",
	"com.apple.mail",
	"com.google.Gmail",
	"com.google.android.gm",
	"com.microsoft.Office.Outlook",
	"com.microsoft.office.outlook",
	"com.yahoo.Aerogram",
	"com.yahoo.mobile.client.mail",
	"com.yahoo.mobile.client.android.mail",
	"ch.protonmail.protonmail",
	"ch.protonmail.android",
	"com.tencent.foxmail",
	"com.tencent.android.foxmail",
	"com.samsung.android.email",
	"com.samsung.android.email.provider",
	"com.easilydo.mail",
	"com.edisonmail.ios",
	"com.edisonmail.android",
	"Mailroom.Canary-iOS",
	"io.canarymail.android",
	"com.fastmail.FastMail",
	"com.fastmail.app",
};
static const struct {
	uint8_t icon;
	uint8_t count;
	const char *const *apps;
} icon_apps[] = {
	{ICON_PHONE, ARRAY_SIZE(apps_phone), apps_phone},
	{ICON_MISSED, ARRAY_SIZE(apps_missed), apps_missed},
	{ICON_CALENDAR, ARRAY_SIZE(apps_calendar), apps_calendar},
	{ICON_MAIL, ARRAY_SIZE(apps_mail), apps_mail},
};

static int icon_of(const char *app)
{
	/* a kept identifier is cut to the record's field: the same many bytes are compared */
	const size_t field = sizeof(((struct notif_msg *)0)->app_identifier) - 1;

	for (int g = 0; g < ARRAY_SIZE(icon_apps); g++) {
		for (int i = 0; i < icon_apps[g].count; i++) {
			if (strncmp(app, icon_apps[g].apps[i], field) == 0) {
				return icon_apps[g].icon;
			}
		}
	}
	return ICON_MESSAGE;
}

/* ---- the time (0x56e95c) ---- */

/* the words of the languages the G1 has them in (services/storage/setting_store.c) */
static const struct when_words {
	uint8_t language;
	const char *now;
	const char *minutes;
	const char *hours;
	const char *yesterday;
} when_words[] = {
	{0, "Now", "%dm ago", "%dh ago", "Yesterday"}, /* and every other language */
	{5, "Maintenant", "%d min", "%d h", "Hier"},
	{6, "Jetzt", "Vor %d Min.", "Vor %d Std.", "Gestern"},
	{7, "Ahora", "hace %d'", "hace %d h", "Ayer"},
	{14, "Adesso", "%d min fa", "%d ore fa", "Ieri"},
};

/* days from 1970-01-01 to a date */
static int32_t days_of(int y, int m, int d)
{
	y -= m <= 2;
	m += m <= 2 ? 9 : -3;
	return 365 * y + y / 4 - y / 100 + y / 400 + (153 * m + 2) / 5 + d - 719469;
}

static int two(const char *s)
{
	return (s[0] - '0') * 10 + s[1] - '0';
}

/*
 * A notification's time as its card shows it, from its date "YYYYMMDDTHHMMSS" (the phone's
 * local time) and the clock: "Now" within a minute, "12m ago", "2h ago" under three hours,
 * the time of day on the same day, "Yesterday", the weekday within a week, then the date in
 * the order of the date setting; ahead of the clock "Now", "in 5m", the time of day,
 * "Tomorrow", the date. A date of another form is shown as it is.
 */
static void when_text(const char *stamp, char *out, size_t size)
{
	struct GlassesState *gs = get_dashboard_state();
	const struct when_words *w = &when_words[0];
	uint32_t now = gs->dashboard_ts->ts;
	struct bp_date today = {0};
	int y, mo, d, h, mi;
	int32_t diff;

	if (strlen(stamp) < 15 || stamp[8] != 'T') {
		snprintf(out, size, "%s", stamp);
		return;
	}
	for (int i = 1; i < ARRAY_SIZE(when_words); i++) {
		if (when_words[i].language == get_current_language()) {
			w = &when_words[i];
		}
	}
	y = two(stamp) * 100 + two(stamp + 2);
	mo = two(stamp + 4);
	d = two(stamp + 6);
	h = two(stamp + 9);
	mi = two(stamp + 11);
	diff = (int32_t)(now - (uint32_t)(days_of(y, mo, d) * 86400 + h * 3600 + mi * 60 +
					  two(stamp + 13)));
	timestamp_to_date(now, &today);
	if (diff > -60 && diff < 60) {
		snprintf(out, size, "%s", w->now);
	} else if (diff < 0 && diff > -3600) {
		snprintf(out, size, "in %dm", (int)(-diff / 60));
	} else if (diff > 0 && diff < 3600) {
		snprintf(out, size, w->minutes, (int)(diff / 60));
	} else if (diff > 0 && diff < 3 * 3600) {
		snprintf(out, size, w->hours, (int)(diff / 3600));
	} else if (y == today.year && mo == today.month && d == today.day) {
		if (gs->dashboard_ts->time_disp_mode == 1) {
			snprintf(out, size, "%02d:%02d %s", h % 12 ? h % 12 : 12, mi,
				 h < 12 ? "AM" : "PM");
		} else {
			snprintf(out, size, "%02d:%02d", h, mi);
		}
	} else if (y == today.year && mo == today.month && d == today.day + (diff < 0 ? 1 : -1)) {
		/* the day before or after in the same month only, as on a G2 */
		snprintf(out, size, "%s", diff < 0 ? "Tomorrow" : w->yesterday);
	} else if (diff > 0 && diff < 7 * 86400) {
		snprintf(out, size, "%s", get_string(40 + day_of_week(y, mo, d)));
	} else {
		/* the date setting's ddMMyyyy puts the day first; ahead of the clock a G2
		 * prints it without the leading zeros */
		bool day_first = gs->dashboard_ts->date_format == 2;

		snprintf(out, size, diff < 0 ? "%d/%d" : "%02d/%02d", day_first ? d : mo,
			 day_first ? mo : d);
	}
}

/* ---- the page ---- */

enum np_mode {
	NP_CLOSED,
	NP_PAGE,    /* the hub's page is ours */
	NP_OVERLAY, /* the card lies over an app's page, as the hub's overlay */
};

/* what another thread asked for (np.todo) */
#define TODO_ARRIVED BIT(0) /* a new notification is kept */
#define TODO_CHANGED BIT(1) /* kept ones changed or went */
#define TODO_OPEN    BIT(2) /* the wearer opens the list */

static void np_work_fn(struct k_work *work);
static void np_close_fn(struct k_work *work);

static struct {
	uint8_t mode;  /* enum np_mode */
	uint8_t index; /* the card shown: 0 the newest notification */
	bool shown;    /* a notification is on the card (not the empty box); it is np.msg */
	bool timed;    /* opened by a notification: it closes by itself */
	bool over_dashboard; /* the dashboard comes back after it */
	bool covered;  /* the menu lies over it */
	atomic_t todo;
	struct k_work work;
	struct k_work_delayable close;
	struct notif_msg msg;
} np = {
	.work = Z_WORK_INITIALIZER(np_work_fn),
	.close = Z_WORK_DELAYABLE_INITIALIZER(np_close_fn),
};

/* the G2 fonts' width of a text on one line, and its lines in a width */
static int text_width(const char *s)
{
	const struct hub_cont c = {.font = HUB_FONT_FG29, .flags = HUB_CF_NOWRAP};
	struct hub_line line = {0};

	hub_wrap(&c, s, strlen(s), INT_MAX, 0, &line, 1);
	return line.width;
}

static int text_lines(const char *s, int width)
{
	const struct hub_cont c = {.font = HUB_FONT_FG29};

	return hub_wrap(&c, s, strlen(s), width, 0, NULL, 0);
}

/* a text of the card: x from the card's left edge, y a canvas row */
#define LABEL(id_, x_, y_, w_, h_, flags_, text_)                                                  \
	(struct hub_container_def)                                                                 \
	{                                                                                          \
		.kind = HUB_KIND_TEXT, .id = (id_), .flags = (flags_), .font = HUB_FONT_FG29,      \
		.eye_dx = EYE_DX, .x = CARD_X + (x_), .y = (y_), .w = (w_), .h = (h_),             \
		.text = {(text_), 0},                                                              \
	}

/* the frame of a card or of the empty box; it takes the input (a slide reaches the page as
 * the frame's scroll end: HUB_EVT_SCROLL_BOTTOM / _TOP) */
static struct hub_container_def frame(int y, int h)
{
	struct hub_container_def c = LABEL(C_CARD, 0, y, CARD_W, h, HUB_CF_CAPTURE, NULL);

	c.border_width = 1;
	c.border_color = 15;
	c.border_radius = 6;
	return c;
}

/* The dot column (0x56fb14, 0x56fc06): a dot of 4 x 4 for each kept notification, 12 px
 * apart, three of them in the window, the one of the card shown white, the others dim. */
static void dots(uint8_t *px, uint8_t count, uint8_t index)
{
	int first = count <= DOTS_SHOWN  ? 0
		    : index == 0         ? 0
		    : index == count - 1 ? count - DOTS_SHOWN
					 : index - 1;
	/* one dot stands in the middle, two around it */
	int y = count == 1 ? DOT_PITCH : count == 2 ? DOT_PITCH / 2 : 0;

	memset(px, 0, DOTS_H * DOT / 2);
	for (int i = first; i < MIN(count, first + DOTS_SHOWN); i++, y += DOT_PITCH) {
		memset(&px[y * DOT / 2], i == index ? 0xff : HUB_LEVEL_DIM * 0x11, DOT * DOT / 2);
	}
}

/* the container with this id among the C_COUNT of a card */
#define SLOT(c, id_) ((c)[(id_) - C_COVER])

/*
 * The containers for the card np.index, or for the empty box: c[0 .. C_COUNT - 1], each id at
 * its place, the ones this card does not have empty and of no size; np.msg and np.shown
 * follow. when and dot_px: room for the time's text and the dots, used by the definitions.
 */
static void build(struct hub_container_def *c, char *when, size_t when_size, uint8_t *dot_px)
{
	static const uint8_t sep_px[SEP_H] = {[0 ... SEP_H - 1] = 0xf0};
	const struct notif_msg *m = &np.msg;
	uint8_t count = count_messages();
	bool title, sub;
	const uint8_t *icon;
	int iw, ih, lines, body_y, body_h, h, y;

	for (int i = 0; i < C_COUNT; i++) {
		c[i] = (struct hub_container_def){.kind = HUB_KIND_TEXT, .id = C_COVER + i};
	}
	/* the G2 page's root: black from row 0 to 197, whatever the card's height; below it
	 * the app's page or the dashboard under the notification shows, darkened */
	SLOT(c, C_COVER).flags = HUB_CF_OPAQUE | HUB_CF_DIM_UNDER;
	SLOT(c, C_COVER).w = HUB_CANVAS_W;
	SLOT(c, C_COVER).h = CARD_H_MAX;
	np.index = MIN(np.index, MAX(count, 1) - 1);
	np.shown = notification_get(np.index, &np.msg);
	if (!np.shown) {
		/* ID_NOTIFICATIONS_EMPTY in a box of the cards' width and largest height */
		SLOT(c, C_CARD) = frame(0, CARD_H_MAX);
		SLOT(c, C_BODY) = LABEL(C_BODY, 0, EMPTY_Y, CARD_W, LINE_H, HUB_CF_CENTER,
					"No notifications");
		return;
	}
	/* the title is left out when it only repeats the app's name; the message moves up
	 * when neither title nor subtitle is there */
	title = m->title[0] != '\0' && strcmp(m->title, m->display_name) != 0;
	sub = m->subtitle[0] != '\0';
	lines = MAX(text_lines(m->message, COL_W), 1);
	body_y = title || sub ? ROW_Y + BODY_DY : ROW_Y;
	body_h = lines > BODY_LINES ? BODY_H_MAX : lines * LINE_H;
	h = MIN(body_y + body_h + PAD, CARD_H_MAX);
	y = CARD_MID - h / 2;

	SLOT(c, C_CARD) = frame(y, h);
	if (resource_manger_get(4, icon_of(m->app_identifier), &iw, &ih, &icon, NULL) == 0) {
		/* centred in the G2's icon box */
		SLOT(c, C_ICON) = (struct hub_container_def){
			.kind = HUB_KIND_IMAGE,
			.id = C_ICON,
			.eye_dx = EYE_DX,
			.x = CARD_X + PAD + (ICON_BOX - iw) / 2,
			.y = y + PAD + (ICON_BOX - ih) / 2,
			.w = iw,
			.h = ih,
			.img_w = iw,
			.img_h = ih,
			.pixels = icon,
		};
	}
	SLOT(c, C_NAME) =
		LABEL(C_NAME, COL_X, y + PAD, NAME_W, LABEL_H, HUB_CF_DOTS, m->display_name);
	when_text(m->date, when, when_size);
	SLOT(c, C_TIME) = LABEL(C_TIME, TIME_X, y + PAD, TIME_W, LABEL_H, HUB_CF_RIGHT, when);
	SLOT(c, C_TIME).level = HUB_LEVEL_DIM;
	if (title && sub) {
		int tw = text_width(m->title), sw = text_width(m->subtitle);

		/* each as wide as its text; two long ones share the row, a long one beside a
		 * short one gets the rest */
		if (tw > HALF_W && sw > HALF_W) {
			tw = HALF_W;
			sw = HALF_W;
		} else if (sw > HALF_W) {
			sw = BOTH_W - tw;
		} else if (tw > HALF_W) {
			tw = BOTH_W - sw;
		}
		SLOT(c, C_TITLE) =
			LABEL(C_TITLE, COL_X, y + ROW_Y, tw, LABEL_H, HUB_CF_DOTS, m->title);
		SLOT(c, C_SEP) = (struct hub_container_def){
			.kind = HUB_KIND_IMAGE,
			.id = C_SEP,
			.eye_dx = EYE_DX,
			.x = CARD_X + COL_X + tw + SEP_X,
			.y = y + ROW_Y + SEP_Y,
			.w = 1,
			.h = SEP_H,
			.img_w = 1,
			.img_h = SEP_H,
			.pixels = sep_px,
		};
		SLOT(c, C_SUB) = LABEL(C_SUB, COL_X + tw + SEP_W, y + ROW_Y, sw, LABEL_H,
				       HUB_CF_DOTS, m->subtitle);
	} else if (title || sub) {
		SLOT(c, C_TITLE) = LABEL(C_TITLE, COL_X, y + ROW_Y, COL_W, LABEL_H, HUB_CF_DOTS,
					 title ? m->title : m->subtitle);
	}
	SLOT(c, C_BODY) = LABEL(C_BODY, COL_X, y + body_y, COL_W, body_h, HUB_CF_DOTS, m->message);
	dots(dot_px, count, np.index);
	SLOT(c, C_DOTS) = (struct hub_container_def){
		.kind = HUB_KIND_IMAGE,
		.id = C_DOTS,
		.eye_dx = EYE_DX,
		.y = DOTS_Y,
		.w = DOT,
		.h = DOTS_H,
		.img_w = DOT,
		.img_h = DOTS_H,
		.pixels = dot_px,
	};
}

static void on_event(const struct hub_event *e);

/* the card lies over an app's page still: the menu's gesture takes the overlay away
 * (ui/sys_pages.c) without a word to it */
static bool overlay_up(void)
{
	char name[2];

	return hub_overlay_up() && hub_get_name(hub_owner(), C_CARD, name, sizeof(name)) >= 0;
}

/* the page, or the card over an app's page, is up */
static bool is_open(void)
{
	if (np.mode == NP_OVERLAY && !overlay_up()) {
		np.mode = NP_CLOSED;
	}
	return np.mode != NP_CLOSED;
}

/* the page closes dispTime seconds after this, when a notification opened it (0x571888) */
static void rearm(void)
{
	uint8_t stay = get_dashboard_state()->message_stay_time;

	if (is_open() && np.timed && !np.covered) {
		k_work_reschedule(&np.close, K_SECONDS(stay ? stay : STAY_DEFAULT_S));
	} else {
		k_work_cancel_delayable(&np.close);
	}
}

/* Shows the card np.index: on the open page, or on a page opened for it. False when the
 * page cannot come up. */
static bool show(void)
{
	struct GlassesState *gs = get_dashboard_state();
	struct hub_container_def c[C_COUNT];
	uint8_t dot_px[DOTS_H * DOT / 2];
	char when[32];
	uint8_t owner = hub_owner();
	uint8_t mode = is_open() ? np.mode : NP_CLOSED;
	uint8_t n = 0;
	int err;

	build(c, when, sizeof(when), dot_px);
	if (mode == NP_OVERLAY) {
		/* this card's containers in the place of the last one's: the overlay stays */
		err = hub_overlay_replace(c, C_COUNT);
	} else if (mode == NP_CLOSED && owner != HUB_OWNER_NONE && owner != SID_MENU &&
		   owner != SID_EVEN_AI && owner != SID_DASHBOARD && owner < HUB_OWNER_APP_FIRST) {
		/* an app of a G2's background layer goes on under it (page event 0x42): the
		 * card over its page */
		err = hub_overlay_open(c, C_COUNT, on_event, 0);
		mode = NP_OVERLAY;
	} else {
		/* a page of its own: only the containers this card has */
		for (int i = 0; i < C_COUNT; i++) {
			if (c[i].w != 0) {
				c[n++] = c[i];
			}
		}
		if (mode == NP_PAGE) {
			err = hub_rebuild(OWNER, c, n);
		} else if (owner == HUB_OWNER_NONE && gs->dashboard_mode == SCREEN_DASHBOARD) {
			/* over the dashboard, which comes back after it */
			err = sys_page_open_over_dashboard(OWNER, c, n, 0, on_event);
			np.over_dashboard = err == 0;
		} else {
			/* from a dark display; and the apps of a G2's foreground layer, the
			 * glasses' own pages and a page of the dashboard give their place */
			np.over_dashboard = false;
			err = hub_open_containers(OWNER, c, n, 0, on_event);
		}
		mode = NP_PAGE;
	}
	if (err) {
		if (np.mode == NP_OVERLAY || hub_owner() != OWNER) {
			np.mode = NP_CLOSED;
		}
		return false;
	}
	np.mode = mode;
	np.covered = false;
	return true;
}

static void close_page(void)
{
	k_work_cancel_delayable(&np.close);
	if (np.mode == NP_PAGE) {
		if (hub_close(OWNER) == 0 && np.over_dashboard) {
			sys_page_closed_back();
		}
	} else if (is_open()) {
		hub_overlay_close();
	}
	np.mode = NP_CLOSED;
}

/* msg_notif_timer_mgr_process_timeout (0x571822): RequestDisplayStop(4) */
static void np_close_fn(struct k_work *work)
{
	close_page();
}

/* What may start on the display now: a G2's SVC_Settings_AppLaunchCheck (0x46f402: not in
 * silent mode, not during an update) and its start blocking while a layout is uploaded; and
 * only from the screens a hub page comes up over. */
static bool may_start(void)
{
	struct GlassesState *gs = get_dashboard_state();
	uint8_t screen = gs->dashboard_mode;

	return gs->display_mode != DISPLAY_MODE_SILENT && gs->work_mode != 1 &&
	       gs->work_mode != 8 && !display_start_blocked() &&
	       (screen == SCREEN_IDLE || screen == SCREEN_WAIT_HEAD_DOWN ||
		screen == SCREEN_DASHBOARD || screen == SCREEN_HUB);
}

/*
 * A new notification is kept (SVC_ANCC_NotificationMsgTreat 0x4a59e8). With the app's "show at
 * once" off nothing is shown, not even on the open list. Else the open page goes to the new
 * card (MSG_NOTIF_EVENT_BASICINFO_UPDATE -> msg_notif_add_message 0x56ffa6), and from a
 * display that is off or shows the dashboard the page opens with its closing time; over
 * another app it opens only without the app's "do not disturb" (avoidDisturbEnable).
 */
static void arrived(void)
{
	struct GlassesState *gs = get_dashboard_state();
	uint8_t owner = hub_owner();

	/* "warn: can not show notification, calibration_ui_status" */
	if (!gs->message_mode || gs->dashboard_mode == SCREEN_SET_IMU_PITCH) {
		return;
	}
	if (is_open()) {
		/* not under the menu, which a new page would take away */
		if (!np.covered) {
			np.index = 0;
			show();
			rearm();
		}
		return;
	}
	/* an app in front that is not the dashboard (a page of it included) */
	if ((notification_avoid_disturb() && owner != HUB_OWNER_NONE && owner != SID_DASHBOARD) ||
	    !may_start()) {
		return;
	}
	/* The card is an app of a G2's foreground layer of priority 100: it does not take the
	 * place of Even AI or of the menu (255), on its own or over an app (the page manager
	 * starts a foreground app only over one of no higher priority, 0x45d1f6; priorities of
	 * the module table, ROM 0x6dd580). The notification stays in the list. The system
	 * overlays (brightness, the close question) refuse it already (hub_overlay_open()). */
	if (owner == SID_EVEN_AI || owner == SID_MENU || hub_guest() == SID_EVEN_AI) {
		return;
	}
	np.index = 0;
	np.timed = true;
	if (show()) {
		rearm();
	}
}

/* The wearer opens the list (MessageNotify_common_data_handler 0x4f8cf4, startup type 2 / 4):
 * on its newest card, without a closing time; an open page loses its closing time. */
static void open_list(void)
{
	np.timed = false;
	if (!is_open()) {
		if (!may_start()) {
			return;
		}
		np.index = 0;
		show();
	}
	rearm();
}

static void np_work_fn(struct k_work *work)
{
	atomic_val_t todo = atomic_clear(&np.todo);

	if (todo & TODO_OPEN) {
		open_list();
	}
	if (todo & TODO_ARRIVED) {
		arrived();
	} else if ((todo & TODO_CHANGED) && is_open() && !np.covered) {
		/* the phone took one back, or changed it: the card at the same place */
		show();
	}
}

/* a click: msg_notif_remove_current_message (0x570018); after the last one the page closes
 * (0x56fa9c), else the next card takes the place, or the one before after the oldest */
static void dismiss(void)
{
	if (!np.shown) {
		return;
	}
	notification_remove(&np.msg);
	if (count_messages() == 0) {
		close_page();
	} else {
		show();
	}
}

/* a slide: msg_notif_virtual_scroll_tileview (0x56f5f8), +1 the next older card; at either
 * end the G2's card only bounces */
static void step(int by)
{
	int to = np.index + by;

	if (np.shown && to >= 0 && to < count_messages()) {
		np.index = to;
		show();
	}
}

static void on_event(const struct hub_event *e)
{
	if (e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT) {
		/* another page took its place, or everything was closed */
		np.mode = NP_CLOSED;
		k_work_cancel_delayable(&np.close);
		return;
	}
	if (!is_open()) {
		k_work_cancel_delayable(&np.close);
		return;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		/* the left bar's tap stands for the slide to the next card (ui/input.h) */
		if (e->lens == HUB_LENS_LEFT) {
			step(1);
		} else {
			dismiss();
		}
		break;
	case HUB_EVT_SCROLL_BOTTOM:
		step(1);
		break;
	case HUB_EVT_SCROLL_TOP:
		step(-1);
		break;
	case HUB_EVT_DOUBLE_CLICK:
		/* page event 0x48: RequestDisplayStop(4) */
		close_page();
		break;
	case HUB_EVT_FOREGROUND_EXIT:
		if (hub_overlay_up()) {
			/* the menu came up over it: on a G2 it takes the notification's place */
			np.covered = true;
		} else {
			/* the display was taken away (silent mode, an update, another screen) */
			close_page();
		}
		break;
	case HUB_EVT_FOREGROUND_ENTER:
		if (np.covered) {
			/* the menu has gone, and with it what it replaced */
			close_page();
		}
		break;
	default:
		/* a long press is not the page's (0x4f8e06 takes clicks and slides only) */
		return;
	}
	/* the closing time starts when the page comes up, and again with every click and
	 * slide on it (0x4f8f98: UI_EVENT_TYPE_INIT and every refresh) */
	rearm();
}

static void ask(atomic_val_t todo)
{
	if (is_master() == 1) {
		atomic_or(&np.todo, todo);
		k_work_submit(&np.work);
	}
}

void notification_page_changed(bool added)
{
	ask(added ? TODO_ARRIVED : TODO_CHANGED);
}

void notification_list_open(void)
{
	ask(TODO_OPEN);
}
