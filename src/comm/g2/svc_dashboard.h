/*
 * Phone protocol: what the dashboard extension service (0x1F, the watchface layout
 * file) tells the dashboard service (0x01).
 */
#ifndef SVC_DASHBOARD_H_
#define SVC_DASHBOARD_H_

#include <stdbool.h>

/*
 * svc_dashboard.c: the watchface is the clock alone (a layout file with the clock
 * centred and no widget), which the dashboard draws with its minimal layout.
 */
void dashboard_set_clock_only(bool on);

#endif /* SVC_DASHBOARD_H_ */
