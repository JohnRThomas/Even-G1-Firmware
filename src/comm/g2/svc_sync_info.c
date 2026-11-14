/*
 * Phone protocol: sync info (0x0A), which app is in front of the glasses.
 *
 * The app asks at every bring-up and reconnect ({1: 0 APP_REQUEST_SYNC_INFO, 2: magic}) and is
 * answered {2: magic, 3: sync_info_data_msg {1 the app in front}}; from then on every change of
 * the app in front is pushed as {1: 1 OS_NOTIFY_SYNC_INFO, 3: {1 app}}. Field 1 of the data is
 * left out while nothing is in front. The app in front is the running screen's, a hub page's
 * owner when it is a phone service. Changes are looked for four times a second while the app
 * listens (the screen state has no change notification).
 */
#include <zephyr/kernel.h>
#include "comm/ble/proto.h"
#include "comm/g2/service.h"
#include "ui/hub/hub.h"
#include "ui/screen_ids.h"

#define POLL_MS 250

static struct {
	bool listening; /* the app asked on this connection */
	uint8_t front;  /* the app last reported */
	struct k_timer poll;
} si;

static uint8_t app_in_front(void)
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

static void put_front(struct pb_writer *w, uint8_t app)
{
	size_t mark = pb_sub_begin(w, 3);

	if (app != 0) {
		pb_put_varint(w, 1, app);
	}
	pb_sub_end(w, mark);
}

static void handle_sync_info(struct ble_context *ctx, struct link_msg *msg, uint32_t cmd,
			     uint32_t magic)
{
	struct pb_writer w;

	if (cmd != 0) {
		link_ack(msg, FRAME_STATUS_OK);
		return;
	}
	si.front = app_in_front();
	si.listening = true;
	k_timer_start(&si.poll, K_MSEC(POLL_MS), K_MSEC(POLL_MS));
	reply_begin(&w, 0, magic);
	put_front(&w, si.front);
	reply_send(msg, &w);
}

static void sync_info_tick(struct ble_context *ctx)
{
	uint8_t buf[12];
	struct pb_writer w;
	uint8_t app;

	if (!si.listening) {
		return;
	}
	if (!link_authenticated()) {
		si.listening = false;
		k_timer_stop(&si.poll);
		return;
	}
	app = app_in_front();
	if (app == si.front) {
		return;
	}
	si.front = app;
	pb_writer_init(&w, buf, sizeof(buf));
	pb_put_varint(&w, 1, 1);
	put_front(&w, app);
	link_notify(SID_TRANSCRIBE, w.buf, w.len);
}

static void poll_fn(struct k_timer *t)
{
	link_kick();
}

static void sync_info_init(void)
{
	k_timer_init(&si.poll, poll_fn, NULL);
}

G2_SERVICE_DEFINE(sync_info, .sid = SID_TRANSCRIBE, .handle = handle_sync_info,
		  .tick = sync_info_tick, .init = sync_info_init);
