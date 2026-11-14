/*
 * Phone protocol: sync info (0x0D), which app runs on the glasses.
 *
 * The app asks at every bring-up and reconnect ({1: 0 APP_REQUEST_SYNC_INFO, 2: magic}) and
 * is answered {2: magic, 3: sync_info_data_msg {1 backgroundAppID, 2 foregroundAppID}}; every
 * change is pushed by the right lens as {1: 1 OS_NOTIFY_SYNC_INFO, 3: {...}}. The background
 * app is the running screen's (a hub page's owner when that is a phone service); nothing is
 * reported in front of it, and field 1 is left out while no app runs. The screen state has no
 * change notification: while a phone is authenticated it is looked at four times a second.
 */
#include <zephyr/kernel.h>
#include "main.h"
#include "comm/g2/service.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"

#define POLL_MS 250

enum sync_cmd {
	SYNC_REQUEST = 0, /* APP_REQUEST_SYNC_INFO */
	SYNC_NOTIFY = 1,  /* OS_NOTIFY_SYNC_INFO */
};

static struct {
	bool polling;
	uint8_t app; /* the app last reported */
	struct k_timer poll;
} si;

static uint8_t running_app(void)
{
	static const uint8_t apps[] = {
		[SCREEN_DASHBOARD] = SID_DASHBOARD,   [SCREEN_TELEPROMPTER] = SID_TELEPROMPTER,
		[SCREEN_NAVIGATION] = SID_NAVIGATION, [SCREEN_TRANSLATE] = SID_TRANSLATE,
		[SCREEN_ONBOARDING] = SID_ONBOARDING, [SCREEN_EVEN_AI] = SID_EVEN_AI,
		[SCREEN_EVEN_AI_V2] = SID_EVEN_AI,
	};
	uint8_t screen = get_dashboard_state()->dashboard_mode;

	if (screen == SCREEN_HUB) {
		return hub_owner() < HUB_OWNER_APP_FIRST ? hub_owner() : 0;
	}
	return screen < ARRAY_SIZE(apps) ? apps[screen] : 0;
}

static void put_sync_info(struct pb_writer *w, uint8_t app)
{
	size_t mark = pb_sub_begin(w, 3);

	if (app != 0) {
		pb_put_varint(w, 1, app);
	}
	pb_sub_end(w, mark);
}

static void handle_app_sync(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			    uint32_t magic)
{
	struct pb_writer w;

	if (cmd != SYNC_REQUEST) {
		link_ack(msg, FRAME_STATUS_OK);
		return;
	}
	si.app = running_app();
	reply_begin(&w, SYNC_REQUEST, magic);
	put_sync_info(&w, si.app);
	reply_send(msg, &w);
}

static void app_sync_tick(struct ble_context *ctx)
{
	uint8_t buf[12];
	struct pb_writer w;
	uint8_t app;

	if (is_master() != 1 || !link_authenticated()) {
		if (si.polling) {
			si.polling = false;
			k_timer_stop(&si.poll);
		}
		return;
	}
	app = running_app();
	if (!si.polling) {
		/* a new session starts from what runs now: the app asks for it */
		si.polling = true;
		si.app = app;
		k_timer_start(&si.poll, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
		return;
	}
	if (app == si.app) {
		return;
	}
	si.app = app;
	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, SYNC_NOTIFY);
	put_sync_info(&w, app);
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
