/*
 * The glasses' own pages that a gesture opens (sys_pages.c): the menu, the legal page and
 * the dashboard's long-press hint, each a page of the hub. Master only.
 */
#ifndef G1_UI_SYS_PAGES_H_
#define G1_UI_SYS_PAGES_H_

#include <stdbool.h>
#include <stdint.h>
#include "ui/hub/hub.h"

/* "Click, then long press": opens the menu, or closes it when it is what is shown. Input
 * thread. */
void sys_page_menu_gesture(void);
/* The menu's name of an app (its service id; the G2's ID_MENU_* texts), NULL if it has none. */
const char *sys_page_app_name(uint16_t app);
/* The app whose hub page is up ends and the app of service `sid` starts as from the menu (the
 * shortcut's question answered with YES). System work queue. */
void sys_page_switch_app(uint8_t sid);
/* Ten clicks: the legal page. Input thread. */
void sys_page_legal(void);
/* A long press on the dashboard: the second one within 10 s shows the hint that the menu is
 * opened by a click then a long press. Input thread. */
void sys_page_dashboard_long_press(void);
/*
 * A page over the dashboard, as a G2's foreground apps lie over it (a notification, Even AI's
 * frame, a widget's page): opened as hub_open_containers() opens it, with `flags` as the
 * page's HUB_PF_*. The dashboard's screen makes way without a report and comes back, again
 * without one, after sys_page_closed_back() (the owner closed the page); for the phone it
 * stays the app in the background. While the page is up the dashboard shows behind its
 * containers (HUB_PF_BACKDROP, ui/hub/hub.h), darkened if one of them has HUB_CF_DIM_UNDER. 0,
 * -EBUSY (no dashboard up, or a page is: the caller opens its page the usual way), or
 * hub_open()'s errors.
 */
int sys_page_open_over_dashboard(uint8_t owner, const struct hub_container_def *c, uint8_t n,
				 uint32_t flags, hub_event_cb cb);
void sys_page_closed_back(void);
/* Closes whichever of these pages is up; nothing comes back after it. */
void sys_pages_close(void);
/* Nothing is displayed: starts what a closed page left to start (the entry picked in the
 * menu, the dashboard a page lay over). Screen task. */
void sys_pages_idle(void);
/* The page that has just closed lay over the dashboard, which comes back: has it asked for
 * now (what sys_pages_idle() would do once nothing is displayed), so that the display need not
 * go off in between. False: nothing of that is due. Screen task. */
bool sys_pages_dashboard_back(void);
/* The menu or a page opened over the dashboard lies over it: the dashboard still counts as
 * running. Any thread. */
bool sys_page_over_dashboard(void);
/* A page that lay over the dashboard has closed and nothing is displayed while the dashboard
 * comes back (at most DASHBOARD_BACK_MS): it still counts as running, as on a G2, where the
 * page was an overlay and the dashboard never closed. Any thread. */
#define DASHBOARD_BACK_MS 2000
bool sys_page_dashboard_returning(void);
/*
 * The dashboard's screen opened (event 0x1e) or closed (0x1f) on this lens: true if that is
 * to be reported. The master reports for both lenses, and not when the dashboard only makes
 * way for a page that lies over it, or comes back from under it. Display thread.
 */
bool sys_page_dashboard_event(uint8_t event);
/* Nothing may start now (a layout upload's DispStartBlocking): what a closed page left to
 * start is forgotten, and a dashboard that was to come back from under a page has closed.
 * Screen task. */
void sys_pages_drop_starts(void);

#endif /* G1_UI_SYS_PAGES_H_ */
