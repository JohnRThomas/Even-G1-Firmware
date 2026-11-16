/*
 * The notification page (ui_notification.c): a G2's notification app, the card of one kept
 * notification at a time.
 */
#ifndef G1_UI_SCREENS_UI_NOTIFICATION_H_
#define G1_UI_SCREENS_UI_NOTIFICATION_H_

#include <stdbool.h>

/*
 * The wearer opens the list of the kept notifications (the menu's "Notifications", Even AI's
 * notification skill): it shows the newest one, or "No notifications", and stays until a
 * double click. Any thread; right lens (nothing on the left).
 */
void notification_list_open(void);
/*
 * The kept notifications changed (services/notifications/notification.c). added: a new one
 * came, which opens the page on it while the app's "show at once" is on; otherwise an open
 * page shows its card again. Any thread; right lens.
 */
void notification_page_changed(bool added);

#endif /* G1_UI_SCREENS_UI_NOTIFICATION_H_ */
