/*
 * Phone protocol: sync info (0x0D), which app runs on the glasses.
 *
 * The app asks at every bring-up and reconnect ({1: 0 APP_REQUEST_SYNC_INFO, 2: magic}) and
 * is answered {2: magic, 3: sync_info_data_msg {1 backgroundAppID, 2 foregroundAppID}}; every
 * change is pushed by the right lens as {1: 1 OS_NOTIFY_SYNC_INFO, 3: {...}}. The ids are the
 * apps' service ids, told apart as a G2 does (getRunningAppID 0x4451e4): an app of the
 * background kind is backgroundAppID, with what runs in front of it as foregroundAppID (Even AI
 * as the guest over an app's hub page); an app of the overlay kind (menu, notification, Even AI)
 * that runs alone is foregroundAppID; with nothing displayed both are left out. The screen state
 * has no change notification: while a phone is authenticated it is looked at four times a second.
 */
#include <zephyr/kernel.h>
#include "main.h"
#include "comm/g2/service.h"
#include "comm/g2/efs_export.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"
#include "ui/sys_pages.h"

#define POLL_MS 250

enum sync_cmd {
	SYNC_REQUEST = 0, /* APP_REQUEST_SYNC_INFO */
	SYNC_NOTIFY = 1,  /* OS_NOTIFY_SYNC_INFO */
};

static struct {
	bool polling;
	uint8_t bg; /* the apps last reported */
	uint8_t fg;
	struct k_timer poll;
} si;

/* the apps a G2 starts in front of another one (or alone in front) */
static bool app_is_overlay(uint8_t app)
{
	return app == SID_MENU || app == SID_NOTIFICATION || app == SID_EVEN_AI;
}

/* What runs now: the screen shown is the dashboard, the onboarding, a notification or a hub
 * page, which is its owner's app when that is a phone service. A notification covers the
 * page or the dashboard it came up over, which comes back when it is gone. */
static void running_apps(uint8_t *bg, uint8_t *fg)
{
	uint8_t page = hub_owner() < HUB_OWNER_APP_FIRST ? hub_owner() : 0;

	*bg = 0;
	*fg = 0;
	switch (get_dashboard_state()->dashboard_mode) {
	case SCREEN_DASHBOARD:
	/* the dashboard as it is shown while the app moves the picture (svc_settings.c): on a
	 * G2 that is its dashboard */
	case SCREEN_RASTER_HEIGHT:
		*bg = SID_DASHBOARD;
		break;
	case SCREEN_ONBOARDING:
		*bg = SID_ONBOARDING;
		break;
	case SCREEN_HUB:
		*(app_is_overlay(page) ? fg : bg) = page;
		/* the app of the overlay kind over the page (startupAppType 1: the foreground
		 * app over the background one, getRunningAppID 0x4451e4) */
		if (app_is_overlay(hub_guest())) {
			*fg = hub_guest();
		}
		/* the menu over the dashboard, which waits under it (ui/sys_pages.c) */
		if (sys_page_over_dashboard()) {
			*bg = SID_DASHBOARD;
		}
		break;
	case SCREEN_NOTIFICATION:
	case SCREEN_NEW_MESSAGE:
		*fg = SID_NOTIFICATION;
		if (page != 0 && !app_is_overlay(page)) {
			*bg = page;
		} else if (si.bg == SID_DASHBOARD) {
			*bg = SID_DASHBOARD;
		}
		break;
	default:
		break;
	}
	/* between a page that lay over the dashboard and the dashboard back from under it (the
	 * hub's screen without a page, or nothing displayed) */
	if (*bg == 0 && *fg == 0 && sys_page_dashboard_returning()) {
		*bg = SID_DASHBOARD;
	}
}

/* {3 {1 backgroundAppID, 2 foregroundAppID}}: always there, the ids at 0 left out */
static void put_sync_info(struct pb_writer *w, uint8_t bg, uint8_t fg)
{
	size_t mark = pb_sub_begin(w, 3);

	si.bg = bg;
	si.fg = fg;
	if (bg != 0) {
		pb_put_varint(w, 1, bg);
	}
	if (fg != 0) {
		pb_put_varint(w, 2, fg);
	}
	pb_sub_end(w, mark);
}

static void handle_app_sync(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	struct pb_writer w;
	uint8_t bg, fg;

	/* only the request is answered (SyncInfoService_common_data_handler 0x478b7e:
	 * "unknown cmd"); the G2's message keeps the magic in 8 bits, a larger one fails its
	 * decode */
	if (cmd != SYNC_REQUEST || !g2_header_fits(cmd, magic)) {
		return;
	}
	running_apps(&bg, &fg);
	reply_begin(&w, SYNC_REQUEST, magic);
	put_sync_info(&w, bg, fg);
	reply_send(msg, &w);
}

static void app_sync_tick(struct ble_context *ctx)
{
	uint8_t buf[12];
	struct pb_writer w;
	uint8_t bg, fg;

	if (is_master() != 1 || !link_authenticated()) {
		if (si.polling) {
			si.polling = false;
			k_timer_stop(&si.poll);
		}
		return;
	}
	running_apps(&bg, &fg);
	if (!si.polling) {
		/* a new session starts from what runs now: the app asks for it */
		si.polling = true;
		si.bg = bg;
		si.fg = fg;
		k_timer_start(&si.poll, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
		return;
	}
	if (bg == si.bg && fg == si.fg) {
		return;
	}
	/* an application started here (G2 ui_display_thread_handler 0x445410, "startup
	 * applicationID"): a file pull and the live log end */
	if ((bg != 0 && bg != si.bg) || (fg != 0 && fg != si.fg)) {
		efs_export_local_cancel();
		logger_live_cancel();
	}
	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, SYNC_NOTIFY);
	put_sync_info(&w, bg, fg);
	link_notify(SID_APP_SYNC, w.buf, w.len);
}

static void poll_fn(struct k_timer *t)
{
	link_kick();
}

static void app_sync_init(void)
{
	k_timer_init(&si.poll, poll_fn, NULL);
}

G2_SERVICE_DEFINE(app_sync, .sid = SID_APP_SYNC, .handle = handle_app_sync, .tick = app_sync_tick,
		  .init = app_sync_init);
