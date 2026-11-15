/*
 * The glasses' own pages that a gesture opens, as pages of the hub (ui/hub/hub.h):
 *
 * - the menu (a G2's app 3, menu_page.c): the app's list of apps (service 0x03) or the G2's
 *   built-in one, opened by "click, then long press" from an idle display or over the
 *   dashboard; a click starts the entry in focus, a double click or the gesture again closes
 *   it. The hub moves the focus: the left bar's tap goes to the next entry, wrapping.
 * - the legal page (app 0x109, legal_regulatory.c), opened by ten clicks, closed by a double
 *   click.
 * - the hint "tap then long press" (app 0x113, system_hint.c) that the dashboard shows at the
 *   second long press within 10 s (dashboard_lp_hint_on_long_press 0x4aae30).
 *
 * The hub holds one page and the dashboard is a screen of its own, so a page "over" the
 * dashboard is the dashboard making way and coming back when the page closes; the phone is
 * not told of that (sys_page_dashboard_event()). For the same reason the menu does not open
 * over another app's hub page: it would end that app.
 *
 * The pages' events come on the system work queue; what a page starts when it closes is left
 * to the screen task (sys_pages_idle()), which runs it once nothing is displayed.
 */
#include <zephyr/kernel.h>
#include "main.h"
#include "comm/ble/ble_link.h"
#include "comm/ble/report.h"
#include "comm/g2/svc_lists.h"
#include "comm/g2/svc_onboarding.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"
#include "ui/screen_task.h"
#include "ui/sys_pages.h"

#define OWNER_LEGAL (HUB_OWNER_APP_FIRST + 9)  /* the G2's app 0x109 */
#define OWNER_HINT  (HUB_OWNER_APP_FIRST + 10) /* 0x113 */

/* the menu closes by itself after this long without a gesture (a G2 dims its display; no
 * time of the menu's own was found) */
#define MENU_TIMEOUT_S  30
/* system_hint.c: gone after 4000 ms or at any click */
#define HINT_TIMEOUT_S  4
/* dashboard_lp_hint_on_long_press: the window of the two long presses */
#define HINT_WINDOW_MS  10000

/* the menu's entries: the G2's built-in table (ROM 0x6cbb64), in its order */
#define APP_SILENT_MODE 266
static const struct {
	uint16_t app;
	const char *name;
} menu_entries[] = {
	{SID_NOTIFICATION, "Notifications"},
	{SID_CONVERSATE, "Conversate"},
	{SID_TELEPROMPTER, "Teleprompt"},
	{SID_TRANSLATE, "Translate"},
	{SID_NAVIGATION, "Navigate"},
	{SID_EVEN_AI, "Even AI"},
	{SID_DASHBOARD, "Dashboard"},
	{APP_SILENT_MODE, "Silent Mode"},
	{SID_TERMINAL, "Terminal"},
};

/* what idle starts next (sp.pending) */
#define PEND_DASHBOARD BIT(0)
#define PEND_APP       BIT(1) /* sp.start_app: an app's service starts it */
#define PEND_SILENT    BIT(2)
#define PEND_CLOSED    BIT(3) /* the dashboard's "closed" report that was held back */

static struct {
	uint16_t apps[MENU_ITEMS_MAX]; /* the open menu's entries */
	atomic_t pending;
	uint8_t start_app;   /* the service id of the entry picked */
	bool over_dashboard; /* the page lies over the dashboard, which comes back after it */
	bool covered;        /* ... and the dashboard's "closed" report was held back for it */
	bool hint_off;       /* the menu was opened over this dashboard: no hint */
	uint8_t presses;     /* long presses in the hint's window */
	int64_t press_ms;    /* the first of them */
} sp;

static uint8_t screen(void)
{
	return get_dashboard_state()->dashboard_mode;
}

/* a page of ours has closed; `then`: what starts next (PEND_*), `back`: or else the dashboard
 * it lay over */
static void closed(atomic_val_t then, bool back)
{
	if (then == 0 && back && sp.over_dashboard) {
		then = PEND_DASHBOARD;
	}
	if (sp.covered && !(then & PEND_DASHBOARD)) {
		/* the dashboard does not come back: it has closed after all */
		sp.covered = false;
		then |= PEND_CLOSED;
	}
	sp.over_dashboard = false;
	atomic_or(&sp.pending, then);
}

static int open_pages(uint8_t owner, const struct hub_container_def *c, uint8_t n,
		      uint32_t flags, hub_event_cb cb, bool over)
{
	int err;

	sp.over_dashboard = over && screen() == SCREEN_DASHBOARD;
	err = hub_open_containers(owner, c, n, flags, cb);
	if (err) {
		sp.over_dashboard = false;
	} else if (screen() != SCREEN_DASHBOARD) {
		/* a dashboard that was asked for and is not up yet gives its place to the page */
		get_dashboard_state()->dashboard_ts->dashboard_hold = 0;
	}
	return err;
}

static int open_page(uint8_t owner, const struct hub_container_def *c, uint32_t flags,
		     hub_event_cb cb, bool over)
{
	return open_pages(owner, c, 1, flags, cb, over);
}

int sys_page_open_over_dashboard(uint8_t owner, const struct hub_container_def *c, uint8_t n,
				 hub_event_cb cb)
{
	if (screen() != SCREEN_DASHBOARD || hub_owner() != HUB_OWNER_NONE) {
		return -EBUSY;
	}
	return open_pages(owner, c, n, 0, cb, true);
}

void sys_page_closed_back(void)
{
	closed(0, true);
}

/* ---- the menu ---- */

/* menu_inject_event (0x460698): the menu closes and the entry's app starts */
static void menu_pick(int index)
{
	atomic_val_t then = 0;

	if (index < 0 || index >= MENU_ITEMS_MAX) {
		return;
	}
	switch (sp.apps[index]) {
	case SID_DASHBOARD:
		then = PEND_DASHBOARD;
		break;
	case APP_SILENT_MODE:
		then = PEND_SILENT;
		break;
	default:
		/* an app's start is its service's: Even AI wakes the app up; the others take
		 * the event when they have a start of their own on the glasses */
		sp.start_app = (uint8_t)sp.apps[index];
		then = PEND_APP;
		break;
	}
	hub_close(SID_MENU);
	closed(then, true);
}

static void menu_event(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
		menu_pick(e->index);
		break;
	case HUB_EVT_DOUBLE_CLICK:
		/* page event 0x48: RequestDisplayStop(3) */
		hub_close(SID_MENU);
		closed(0, true);
		break;
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		/* its time is over, or another page took its place */
		closed(0, e->reason == HUB_EXIT_TIMEOUT);
		break;
	default:
		break;
	}
}

/* over another app's page the menu is the hub's overlay (the page goes on under it, covered):
 * a pick ends that app for the entry's, a double click or the gesture again takes it away */
static void menu_overlay_event(const struct hub_event *e)
{
	int index = e->index;

	switch (e->type) {
	case HUB_EVT_CLICK:
		hub_overlay_close();
		if (index < 0 || index >= MENU_ITEMS_MAX || sp.apps[index] == e->owner) {
			/* the app under it: it is running already */
			break;
		}
		/* "send reStart command to both" (0x4678a4): the app under it ends, the entry's
		 * starts once nothing is displayed */
		hub_close(HUB_OWNER_NONE);
		menu_pick(index);
		break;
	case HUB_EVT_DOUBLE_CLICK:
		hub_overlay_close();
		break;
	default:
		break;
	}
}

#define MENU_OVERLAY_ID 250 /* no app's container id */

static void menu_open(bool overlay)
{
	struct hub_str items[MENU_ITEMS_MAX];
	/* a G2's menu: a frame of 196 x 288 at the left edge, 1 px white, radius 6 */
	struct hub_container_def c = {
		.kind = HUB_KIND_LIST,
		.id = overlay ? MENU_OVERLAY_ID : 1,
		.flags = HUB_CF_CAPTURE | (overlay ? HUB_CF_OPAQUE : 0),
		.w = 212,
		.h = HUB_CANVAS_H,
		.border_width = 1,
		.border_color = 15,
		.border_radius = 6,
		.padding = 12,
		.items = items,
	};
	const uint16_t *apps;
	uint8_t n = menu_app_list(&apps);

	/* the app's list ("use ext menu items"), else the built-in one */
	for (int i = 0; i < (n ? n : ARRAY_SIZE(menu_entries)); i++) {
		for (int k = 0; k < ARRAY_SIZE(menu_entries); k++) {
			if (n == 0 ? k == i : menu_entries[k].app == apps[i]) {
				sp.apps[c.item_count] = menu_entries[k].app;
				items[c.item_count++] = (struct hub_str){menu_entries[k].name, 0};
				break;
			}
		}
	}
	if (overlay) {
		hub_overlay_open(&c, 1, menu_overlay_event);
		return;
	}
	if (open_page(SID_MENU, &c, HUB_PF_TIMEOUT(MENU_TIMEOUT_S), menu_event, true) == 0 &&
	    sp.over_dashboard) {
		/* "menu opened on dashboard, disable long press hint for this session" */
		sp.hint_off = true;
	}
}

void sys_page_menu_gesture(void)
{
	struct GlassesState *gs = get_dashboard_state();
	uint8_t owner = hub_owner();

	/* during the onboarding, on the calibration page and on the silent-mode page the
	 * gesture is that page's ("long press function is disabled!", 0x4447e8) */
	if (gs->is_master != 1 || onboarding_running() || screen() == SCREEN_ONBOARDING ||
	    screen() == SCREEN_SET_IMU_PITCH || screen() == SCREEN_DO_NOT_DISTURB) {
		return;
	}
	if (owner == SID_MENU) {
		/* with the menu in front it closes (0x44480a, event 0x11) */
		hub_close(SID_MENU);
		closed(0, true);
		return;
	}
	if (hub_overlay_up()) {
		hub_overlay_close();
		return;
	}
	if (owner != HUB_OWNER_NONE) {
		/* over an app's page (the background layer): the menu over it, the page goes on
		 * covered (0x45db64) */
		if (owner < HUB_OWNER_APP_FIRST) {
			menu_open(true);
		}
		return;
	}
	switch (screen()) {
	case SCREEN_NOTIFICATION:
	case SCREEN_NEW_MESSAGE:
		/* over another foreground app the menu takes its place: the notification's
		 * display time is over */
		gs->stay_time_left_s = 0;
		__fallthrough;
	case SCREEN_IDLE:
	case SCREEN_WAIT_HEAD_DOWN:
	case SCREEN_DASHBOARD:
		menu_open(false);
		break;
	default:
		break;
	}
}

/* ---- the legal page ---- */

static void legal_event(const struct hub_event *e)
{
	if (e->type == HUB_EVT_DOUBLE_CLICK) {
		/* its input handler 0x5dc5fa: RequestDisplayStop(0x109) */
		hub_close(OWNER_LEGAL);
	}
}

void sys_page_legal(void)
{
	static const struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = 1,
		.flags = HUB_CF_CENTER,
		.y = 90,
		.w = HUB_CANVAS_W,
		.h = 4 * HUB_LINE_H,
		.text = HUB_S("Legal & Regulatory\nEven Realities G1\n"
			      "Regulatory marks: see the temples\nand the Even Realities app"),
	};
	uint8_t s = screen();

	/* RequestDisplayStartUp(0x109) from the input manager (0x4df68e); not over another
	 * app's hub page, which it would end */
	if (hub_owner() != HUB_OWNER_NONE ||
	    (s != SCREEN_IDLE && s != SCREEN_WAIT_HEAD_DOWN && s != SCREEN_DASHBOARD)) {
		return;
	}
	open_page(OWNER_LEGAL, &c, 0, legal_event, false);
}

/* ---- the dashboard's long-press hint ---- */

static void hint_event(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
	case HUB_EVT_DOUBLE_CLICK:
		/* any click dismisses it at once */
		hub_close(OWNER_HINT);
		closed(0, true);
		break;
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		closed(0, e->reason == HUB_EXIT_TIMEOUT);
		break;
	default:
		break;
	}
}

void sys_page_dashboard_long_press(void)
{
	/* a G2's hint: a pill of 42 px at the top centre, 1 px white, radius 6 */
	static const struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = 1,
		.flags = HUB_CF_CENTER,
		.x = 58,
		.w = 460,
		.h = 42,
		.border_width = 1,
		.border_color = 15,
		.border_radius = 6,
		.padding = 6,
		.text = HUB_S("Try \"Tap then long-press\" to open menus"),
	};
	int64_t now = k_uptime_get();

	if (sp.hint_off) {
		return;
	}
	if (sp.presses == 0 || now - sp.press_ms > HINT_WINDOW_MS) {
		/* the first long press starts the window */
		sp.presses = 1;
		sp.press_ms = now;
	} else if (sp.presses == 1) {
		/* the second one in it shows the hint; later ones in the same window are
		 * dropped ("hint already shown in this window") */
		sp.presses = 2;
		open_page(OWNER_HINT, &c, HUB_PF_TIMEOUT(HINT_TIMEOUT_S), hint_event, true);
	}
}

/* ---- the screen's side ---- */

void sys_pages_touched(void)
{
	hub_keepalive(SID_MENU);
}

void sys_pages_close(void)
{
	uint8_t owner = hub_owner();

	if (owner == SID_MENU || owner == OWNER_LEGAL || owner == OWNER_HINT) {
		hub_close(owner);
		closed(0, false);
	}
}

void sys_pages_idle(void)
{
	atomic_val_t p = atomic_clear(&sp.pending);

	if (p & PEND_CLOSED) {
		report_event_to_phone(0x1f);
	}
	if (p & PEND_DASHBOARD) {
		dashboard_open();
	}
	if (p & PEND_APP) {
		report_event_to_phone(REPORT_EVENT_MENU_START | sp.start_app);
	}
	if (p & PEND_SILENT) {
		silent_mode_toggle();
	}
}

void sys_pages_drop_starts(void)
{
	atomic_and(&sp.pending, ~(PEND_DASHBOARD | PEND_APP | PEND_SILENT));
	if (sp.covered) {
		/* the dashboard under a page does not come back: it has closed after all */
		sp.covered = false;
		report_event_to_phone(0x1f);
	}
}

bool sys_page_over_dashboard(void)
{
	return sp.over_dashboard && hub_owner() == SID_MENU;
}

bool sys_page_dashboard_event(uint8_t event)
{
	uint8_t owner = hub_owner();

	if (is_master() != 1) {
		return false;
	}
	if (event == 0x1f) {
		if (sp.over_dashboard &&
		    (owner == SID_MENU || owner == OWNER_HINT || owner == SID_DASHBOARD)) {
			sp.covered = true;
			return false;
		}
		/* closed: the next one starts with its hint on */
		sp.hint_off = false;
		sp.presses = 0;
		return true;
	}
	if (sp.covered) {
		sp.covered = false;
		return false;
	}
	return true;
}
