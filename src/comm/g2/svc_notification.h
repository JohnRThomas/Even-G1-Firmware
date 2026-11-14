/*
 * Phone protocol: notification service (0x04), the pushes other modules make.
 */
#ifndef G2_SVC_NOTIFICATION_H_
#define G2_SVC_NOTIFICATION_H_

/*
 * Tells the phone app that the whitelist blocked a notification of this app (command 2,
 * {4 {1 app id, 2 display name}}), so that the app can offer to add it. Callable from
 * any thread; dropped while the phone is not authenticated.
 */
void notification_report_not_whitelisted(const char *app_id, const char *name);

#endif /* G2_SVC_NOTIFICATION_H_ */
