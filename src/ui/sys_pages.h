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
/* Ten clicks: the legal page. Input thread. */
void sys_page_legal(void);
/* A long press on the dashboard: the second one within 10 s shows the hint that the menu is
 * opened by a click then a long press. Input thread. */
void sys_page_dashboard_long_press(void);
/* A gesture went to the hub page in front: one of these pages stays up for its time again. */
void sys_pages_touched(void);
/*
 * A page of the dashboard's own over it (a widget's page): the dashboard makes way without a
 * report and comes back, again without one, after sys_page_closed_back() (the owner closed
 * the page). 0, -EBUSY (no dashboard up, or a page is), or hub_open()'s errors.
 */
int sys_page_open_over_dashboard(uint8_t owner, const struct hub_container_def *c, uint8_t n,
				 hub_event_cb cb);
void sys_page_closed_back(void);
/* Closes whichever of these pages is up; nothing comes back after it. */
void sys_pages_close(void);
/* Nothing is displayed: starts what a closed page left to start (the entry picked in the
 * menu, the dashboard a page lay over). Screen task. */
void sys_pages_idle(void);
/* The menu lies over the dashboard: the dashboard still counts as running. Any thread. */
bool sys_page_over_dashboard(void);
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
