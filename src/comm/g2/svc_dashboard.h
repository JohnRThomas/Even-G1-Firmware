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
 * 3 health, 4 quicklist */
#define DASH_WIDGET_KINDS 5
/* the tiles of a layout (dashboard_layout_set 0x576d9e clamps to 5) */
#define DASH_WIDGETS_MAX  5

/*
 * The layout in use: the widgets of its tiles (`count` valid entries of widgetSeq, at most
 * DASH_WIDGETS_MAX; 0: the clock alone). The dashboard shows the first one in its pane.
 */
void dashboard_set_layout(const uint8_t *seq, uint8_t count);
/* Has the dashboard come up from the idle display, as RequestDisplayStartUp(1) of a G2;
 * the right lens only, and only where a start request is taken. */
void dashboard_request_show(void);
/* The tile in front: its widget (widget_component_seq 0 news .. 4 quicklist), DASH_NO_WIDGET
 * for a layout without widgets (the clock alone); *index and *count tell the tile dots. Any
 * thread. */
#define DASH_NO_WIDGET 0xff
uint8_t dashboard_tile(uint8_t *index, uint8_t *count);

/*
 * What the dashboard shows, the same on both lenses. The right lens changes it (the gestures,
 * ui/screens/dashboard_g2.c, on the display thread) and commits it: the left lens is given it
 * over the lens bus and draws it.
 */
struct dash_view {
	uint8_t tile; /* the tile in front */
};
struct dash_view *dashboard_view(void);
/* The right lens, after a change: the view to the left lens, and what the app is told of it
 * (DASH_PUSH_*; sent by the BLE work thread). */
#define DASH_PUSH_MAIN BIT(1) /* the main page's state: the tile in front and its widget */
void dashboard_view_commit(uint32_t pushes);
/* svc_dashboard_ext.c: a record of the dashboard to the other lens (it shares the layout
 * file's lens bus channel), and the one that came (the lens bus thread). */
void dashboard_peer_send(const void *data, size_t len);
void dashboard_peer_rx(const uint8_t *data, size_t len);
/* A click on the dashboard's main page: the widget of the tile in front opens as a page of
 * its own. The right lens; the input thread. */
void dashboard_widget_open(void);
/* The status components push of the dashboard's opening; the right lens only. */
void dashboard_push_status(void);

/*
 * svc_dashboard_ext.c: no screen may come up from the idle display, and a dashboard that
 * is up closes (the G2's DispStartBlocking, on while a layout file is uploaded). Asked by
 * the screen task of the right lens.
 */
bool display_start_blocked(void);

#endif /* SVC_DASHBOARD_H_ */
