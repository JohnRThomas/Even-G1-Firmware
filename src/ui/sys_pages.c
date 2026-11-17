/*
 * The glasses' own pages that a gesture opens, as pages of the hub (ui/hub/hub.h):
 *
 * - the menu (a G2's app 3, menu_page.c): the app's list of apps (service 0x03) or the G2's
 *   built-in one, opened by "click, then long press" from an idle display or over the
 *   dashboard; a click starts the entry in focus, a double click or the gesture again closes
 *   it. The slides move the focus (the left bar's tap forward, three taps back), wrapping at
 *   both ends. It is drawn by the menu's view (ui/sys_menu.h); over an app that has a menu of
 *   its own the gesture opens that one instead (sys_menu_gesture()).
 * - the legal page (app 0x109, legal_regulatory.c), opened by ten clicks, closed by a double
 *   click.
 * - the hint "tap then long press" (app 0x113, system_hint.c) that the dashboard shows at the
 *   second long press within 10 s (dashboard_lp_hint_on_long_press 0x4aae30).
 * - "Connection lost. ..." in the place of an app that the menu starts while the phone is away.
 *
 * The hub holds one page and the dashboard is a screen of its own, so a page "over" the
 * dashboard is the dashboard's screen making way and coming back when the page closes; the
 * phone is not told of that (sys_page_dashboard_event()). Meanwhile the hub draws the
 * dashboard behind the page (HUB_PF_BACKDROP), darkened where a G2 darkens it: under the menu
 * and the notifications, not under the hint. Over another app's hub page a page of these is
 * the hub's overlay: the app's page goes on under it.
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
#include "comm/g2/svc_navigation.h"
#include "comm/g2/svc_note.h"
#include "comm/g2/svc_speech.h"
#include "comm/g2/svc_teleprompter.h"
#include "comm/g2/svc_terminal.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"
#include "ui/screen_task.h"
#include "ui/sys_menu.h"
#include "ui/sys_pages.h"

#define OWNER_LEGAL (HUB_OWNER_APP_FIRST + 9)  /* the G2's app 0x109 */
#define OWNER_HINT  (HUB_OWNER_APP_FIRST + 10) /* 0x113 */
#define OWNER_LOST  (HUB_OWNER_APP_FIRST + 11) /* an app's page that says the phone is away */

/* system_hint.c: gone after 4000 ms or at any click */
#define HINT_TIMEOUT_S  4
/* how long an app's "Connection lost" stays (the exit prompt's hold, 5000 ms: 0x57432c,
 * 0x603ea4) */
#define LOST_TIMEOUT_S  5
/* dashboard_lp_hint_on_long_press: the window of the two long presses */
#define HINT_WINDOW_MS  10000

/* the menu's entries: the G2's built-in table (ROM 0x6cbb64; ten entries since firmware
 * 2.3.2.14, whose last is ID_MENU_NOTE "QuickNote", app 0x113), in its order */
#define APP_SILENT_MODE 266
#define APP_NOTE        275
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
	{APP_NOTE, "QuickNote"},
};

/* what idle starts next (sp.pending) */
#define PEND_DASHBOARD BIT(0) /* (bit 0: sys_pages_dashboard_back()) */
#define PEND_APP       BIT(1) /* sp.start_app: an app's service starts it */
#define PEND_SILENT    BIT(2)
#define PEND_CLOSED    BIT(3) /* the dashboard's "closed" report that was held back */

static struct {
	uint16_t apps[MENU_ITEMS_MAX]; /* the open menu's entries */
	atomic_t pending;
	uint8_t start_app;   /* the service id of the entry picked */
	bool over_dashboard; /* the page lies over the dashboard, which comes back after it */
	uint8_t over_owner;  /* the owner sys_page_open_over_dashboard() opened that page for */
	uint8_t under_menu;  /* the owner of the page the launcher lies over as the overlay */
	bool covered;        /* ... and the dashboard's "closed" report was held back for it */
	bool hint_off;       /* the menu was opened over this dashboard: no hint */
	uint8_t presses;     /* long presses in the hint's window */
	int64_t press_ms;    /* the first of them */
} sp;

static uint8_t screen(void)
{
	return get_dashboard_state()->dashboard_mode;
}

/* the page of this owner is one that sys_page_open_over_dashboard() opened */
static bool over_page(uint8_t owner)
{
	return owner != HUB_OWNER_NONE && owner == sp.over_owner;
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
	sp.over_owner = HUB_OWNER_NONE;
	atomic_or(&sp.pending, then);
}

static int open_pages(uint8_t owner, const struct hub_container_def *c, uint8_t n,
		      uint32_t flags, hub_event_cb cb, bool over)
{
	int err;

	sp.over_dashboard = over && screen() == SCREEN_DASHBOARD;
	if (sp.over_dashboard) {
		/* the dashboard stays on the display behind the page */
		flags |= HUB_PF_BACKDROP;
	}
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
				 uint32_t flags, hub_event_cb cb)
{
	int err;

	if (screen() != SCREEN_DASHBOARD || hub_owner() != HUB_OWNER_NONE) {
		return -EBUSY;
	}
	err = open_pages(owner, c, n, flags, cb, true);
	if (err == 0) {
		sp.over_owner = owner;
	}
	return err;
}

void sys_page_closed_back(void)
{
	closed(0, true);
}

/* ---- the menu ---- */

static void lost_event(const struct hub_event *e)
{
	/* a click or a double click does nothing on it; it goes with its time */
	if (e->type == HUB_EVT_SYSTEM_EXIT || e->type == HUB_EVT_ABNORMAL_EXIT) {
		closed(0, e->reason == HUB_EXIT_TIMEOUT);
	}
}

/*
 * An app of the phone's started from the menu while the phone is away: a G2 starts the app's
 * page, which shows ID_GENERAL_BLUETOOTH_DISCONNECT alone, two centred lines of the 27-px font
 * in the middle of a black display (a label of 307 x 54 at (134, 117): teleprompter 0x57432c,
 * navigation 0x563888, conversate 0x5d26d8, translate 0x60fca4, terminal 0x603ea4), and
 * closes it again. True: the page is up in the menu's place.
 */
static bool menu_pick_lost(void)
{
	static const struct hub_container_def c = {
		.kind = HUB_KIND_TEXT,
		.id = 1,
		.flags = HUB_CF_CENTER,
		.y = 117,
		.w = HUB_CANVAS_W,
		.h = 2 * HUB_LINE_H,
		.text = HUB_S("Connection lost. To continue please\n"
			      "reconnect your glasses to the app."),
	};
	bool over = sp.over_dashboard;

	hub_close(SID_MENU);
	if (hub_open_containers(OWNER_LOST, &c, 1, HUB_PF_TIMEOUT(LOST_TIMEOUT_S), lost_event) !=
	    0) {
		return false;
	}
	/* the dashboard the menu lay over comes back after it */
	sp.over_dashboard = over;
	return true;
}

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
	case SID_TELEPROMPTER:
	case SID_TRANSLATE:
	case SID_NAVIGATION:
	case SID_CONVERSATE:
	case SID_TERMINAL:
		if (!link_active() && menu_pick_lost()) {
			return;
		}
		__fallthrough;
	default:
		/* an app's start is its service's: Even AI wakes the app up; the others take
		 * the event when they have a start of their own on the glasses ("QuickNote":
		 * the Note app, svc_note.c) */
		sp.start_app = sp.apps[index] == APP_NOTE ? SID_NOTE : (uint8_t)sp.apps[index];
		then = PEND_APP;
		break;
	}
	hub_close(SID_MENU);
	closed(then, true);
}

/* the slides move the focus (Menu_ReflashEventHandler 0x462b68: 0x44 down, 0x45 up); true if
 * the event was one */
static bool menu_slide(const struct hub_event *e)
{
	if (e->type != HUB_EVT_SCROLL_BOTTOM && e->type != HUB_EVT_SCROLL_TOP) {
		return false;
	}
	sys_menu_view_move(e->type == HUB_EVT_SCROLL_BOTTOM ? 1 : -1);
	return true;
}

static void menu_event(const struct hub_event *e)
{
	if (menu_slide(e)) {
		return;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		menu_pick(sys_menu_view_sel());
		break;
	case HUB_EVT_DOUBLE_CLICK:
		/* page event 0x48: RequestDisplayStop(3) */
		hub_close(SID_MENU);
		closed(0, true);
		break;
	case HUB_EVT_SYSTEM_EXIT:
	case HUB_EVT_ABNORMAL_EXIT:
		/* another page took its place */
		closed(0, false);
		break;
	default:
		break;
	}
}

/* over the page of an app that has no menu of its own the launcher is the hub's overlay (the
 * page goes on under it, covered): a pick ends that app for the entry's, a double click or
 * the gesture again takes it away */
static void menu_open(bool overlay, bool over, uint8_t sel);

static void menu_overlay_event(const struct hub_event *e)
{
	int index = sys_menu_view_sel();

	if (menu_slide(e)) {
		return;
	}
	switch (e->type) {
	case HUB_EVT_CLICK:
		hub_overlay_close();
		if (index < 0 || index >= MENU_ITEMS_MAX || sp.apps[index] == e->owner ||
		    (sp.apps[index] == APP_NOTE && e->owner == SID_NOTE)) {
			/* the app under it: "... is already running" (the Note app's pages are
			 * the note service's) */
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
	case HUB_EVT_SYSTEM_EXIT:
		/* the app under it rebuilt its page, which took the launcher along: on a G2 the
		 * menu stays over the app whose page changes behind it (an EvenHub app's page
		 * rebuilt), so it comes back at the same row. Not when another app's page took
		 * the place, or the page closed. */
		if (e->reason == HUB_EXIT_REPLACED && sp.under_menu != HUB_OWNER_NONE &&
		    hub_owner() == sp.under_menu && !hub_overlay_up()) {
			menu_open(true, false, index > 0 ? (uint8_t)index : 0);
		}
		break;
	default:
		break;
	}
}

/* overlay: over an app's page; over: in the place of a page that lay over the dashboard; sel:
 * the row in focus */
static void menu_open(bool overlay, bool over, uint8_t sel)
{
	/* the open menu's names: the view keeps the pointers */
	static const char *names[MENU_ITEMS_MAX];
	const uint16_t *apps;
	uint8_t n = menu_app_list(&apps);
	uint8_t count = 0;

	/* the app's list ("use ext menu items"), else the built-in one */
	for (int i = 0; i < (n ? n : ARRAY_SIZE(menu_entries)); i++) {
		for (int k = 0; k < ARRAY_SIZE(menu_entries); k++) {
			if (n == 0 ? k == i : menu_entries[k].app == apps[i]) {
				sp.apps[count] = menu_entries[k].app;
				names[count++] = menu_entries[k].name;
				break;
			}
		}
	}
	if (overlay) {
		sp.under_menu = hub_owner();
		sys_menu_view_open(HUB_OWNER_NONE, names, NULL, count, sel, false, 0,
				   menu_overlay_event);
		return;
	}
	/* a page of its own, the dashboard it lies over behind it; no time of its own closes a
	 * G2's menu (its tick, 0x464ad8 event 4, only looks after an entry that waits for its
	 * app's answer) */
	sp.over_dashboard = screen() == SCREEN_DASHBOARD;
	if (sys_menu_view_open(SID_MENU, names, NULL, count, 0, false,
			       sp.over_dashboard || over ? HUB_PF_BACKDROP : 0, menu_event) != 0) {
		sp.over_dashboard = false;
		return;
	}
	if (screen() != SCREEN_DASHBOARD) {
		/* a dashboard that was asked for and is not up yet gives its place to the page */
		get_dashboard_state()->dashboard_ts->dashboard_hold = 0;
	}
	if (sp.over_dashboard) {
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
	if (owner == SID_NOTIFICATION) {
		/* the menu takes the notification page's place; a dashboard that waits under
		 * it now waits under the menu */
		bool over = sp.over_dashboard;

		menu_open(false, over, 0);
		if (hub_owner() == SID_MENU) {
			sp.over_dashboard = over;
		}
		return;
	}
	if (owner != HUB_OWNER_NONE) {
		/* over an app's page (the background layer, 0x45db64): its own menu if it has
		 * one (the menu's INIT, 0x464ad8: "use custom menu items"), else the launcher,
		 * each over the page, which goes on covered */
		if (sys_menu_gesture()) {
			return;
		}
		if (hub_overlay_up()) {
			hub_overlay_close();
		} else if (owner < HUB_OWNER_APP_FIRST) {
			menu_open(true, false, 0);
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
		menu_open(false, false, 0);
		break;
	default:
		break;
	}
}

const char *sys_page_app_name(uint16_t app)
{
	/* the Note app's pages belong to the note service */
	if (app == SID_NOTE) {
		app = APP_NOTE;
	}
	for (int i = 0; i < ARRAY_SIZE(menu_entries); i++) {
		if (menu_entries[i].app == app) {
			return menu_entries[i].name;
		}
	}
	return NULL;
}

void sys_page_switch_app(uint8_t sid)
{
	/* the app that runs ends ("send reStart command to both", 0x4678a4), the other one
	 * starts once nothing is displayed */
	hub_close(HUB_OWNER_NONE);
	sp.start_app = sid;
	closed(PEND_APP, false);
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
	uint8_t owner = hub_owner();

	/* RequestDisplayStartUp(0x109) from the input manager (0x4df68e), whatever is
	 * displayed: over an app's page it lies as the hub's overlay (the app goes on under
	 * it), a page of these glasses' own gives way, and so does a notification */
	if (owner == OWNER_LEGAL || onboarding_running() || screen() == SCREEN_ONBOARDING ||
	    screen() == SCREEN_DO_NOT_DISTURB) {
		return;
	}
	if (owner != HUB_OWNER_NONE && owner != SID_MENU && owner != OWNER_HINT &&
	    owner != OWNER_LOST) {
		sys_menu_legal_over(&c);
		return;
	}
	sys_pages_close();
	if (screen() == SCREEN_NOTIFICATION || screen() == SCREEN_NEW_MESSAGE) {
		get_dashboard_state()->stay_time_left_s = 0;
	}
	open_page(OWNER_LEGAL, &c, 0, legal_event, false);
}

/* ---- the dashboard's long-press hint ---- */

static void hint_event(const struct hub_event *e)
{
	switch (e->type) {
	case HUB_EVT_CLICK:
	case HUB_EVT_DOUBLE_CLICK:
	case HUB_EVT_SCROLL_TOP:
	case HUB_EVT_SCROLL_BOTTOM:
		/* any click or slide dismisses it at once (0x4fef22) */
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
	/* ID_GENERAL_TAP_LONG_PRESS_HINT, after its icon (ours: a drawing of a list) */
	static const char text[] = "Try \xe2\x80\x9cTap then long-press\xe2\x80\x9d to open menus";
	struct hub_container_def c[3];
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
		open_pages(OWNER_HINT, c, sys_menu_hint_build(text, c, 1, true),
			   HUB_PF_TIMEOUT(HINT_TIMEOUT_S), hint_event, true);
	}
}

/* ---- the screen's side ---- */

void sys_pages_close(void)
{
	uint8_t owner = hub_owner();

	if (owner == SID_MENU || owner == OWNER_LEGAL || owner == OWNER_HINT ||
	    owner == OWNER_LOST) {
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
	if (p & PEND_APP && sp.start_app == SID_TELEPROMPTER) {
		/* its start shows a notice without the phone: not an event, which waits for
		 * the phone's link */
		teleprompter_menu_start();
	} else if (p & PEND_APP && sp.start_app == SID_NAVIGATION) {
		/* the same for navigation's start page */
		navigation_menu_start();
	} else if (p & PEND_APP && sp.start_app == SID_TERMINAL) {
		terminal_menu_start();
	} else if (p & PEND_APP && sp.start_app == SID_NOTE) {
		/* the Note app (the G2's 0x113, the menu's "QuickNote") */
		note_menu_start();
	} else if (p & PEND_APP &&
		   (sp.start_app == SID_TRANSLATE || sp.start_app == SID_CONVERSATE)) {
		/* the same for Translate and Conversate */
		speech_menu_start(sp.start_app);
	} else if (p & PEND_APP) {
		report_event_to_phone(REPORT_EVENT_MENU_START | sp.start_app);
	}
	if (p & PEND_SILENT) {
		silent_mode_toggle();
	}
}

bool sys_pages_dashboard_back(void)
{
	if (!atomic_test_and_clear_bit(&sp.pending, 0)) {
		return false;
	}
	dashboard_open();
	return true;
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
	uint8_t owner = hub_owner();

	return sp.over_dashboard &&
	       (owner == SID_MENU || owner == SID_NOTIFICATION || over_page(owner));
}

bool sys_page_dashboard_event(uint8_t event)
{
	uint8_t owner = hub_owner();

	if (is_master() != 1) {
		return false;
	}
	if (event == 0x1f) {
		if (sp.over_dashboard &&
		    (owner == SID_MENU || owner == OWNER_HINT || owner == SID_DASHBOARD ||
		     owner == SID_NOTIFICATION || over_page(owner))) {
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
