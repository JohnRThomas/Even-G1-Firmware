/*
 * Navigation (service 0x08, svc_navigation.c): its start on the glasses.
 */
#ifndef G2_SVC_NAVIGATION_H_
#define G2_SVC_NAVIGATION_H_

/*
 * Navigation starts without a route of the app, as a G2's RequestDisplayStartUp(8) without
 * data: the "Navigate" entry of the glasses' menu, or the long press of the pad that has it as
 * its shortcut. Its start page comes up and asks the app for the favourite places; without
 * the phone the notice that the connection is lost (so this start does not wait for the
 * phone's link, as the glasses' events do). Nothing happens while a navigation page is up.
 * Any thread.
 */
void navigation_menu_start(void);

#endif /* G2_SVC_NAVIGATION_H_ */
