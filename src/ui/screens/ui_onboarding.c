/*
 * UI page: onboarding, the binding tip shown while the glasses are worn and not bound to a
 * phone (system/monitor.c): the request to pair, cycling through five languages.
 */
#include "ui/screens/ui.h"
#include "ui/screens/ui_onboarding.h"
#include "drivers/display/panel.h"
#include "comm/esb/esb.h"
#include "drivers/display/jbd_panel_flush.h"

static uint8_t page_redraw;
uint8_t onboarding_shown_sub_step;

static int8_t last_action = -1;
static uint8_t onboarding_languages[5] = {2, 6, 5, 7, 14};

static int fade_step;

int init_onboarding_info(void)
{
	memset(get_dashboard_state()->onboarding, 0, sizeof(struct onboarding_ctx));
	page_redraw = 1;
	return 0;
}

void onboarding_request_redraw(void)
{
	page_redraw = 1;
	last_action = get_dashboard_state()->onboarding->action;
}

/* fade the whole frame buffer in (one step per call, see fade_step) */
#define ONB_FADE_FRAME(gs)                                                                         \
	do {                                                                                       \
		for (int row = 0; row < 199; row++) {                                              \
			for (int col = 0; col < GUI_FB_ROW_BYTES; col++) {                         \
				const uint8_t steps[8] = {1, 3, 5, 7, 7, 7, 7, 7};                 \
				uint8_t *line = (gs)->panel.panel_buffer[row];                     \
                                                                                                   \
				if (line[col] != 0) {                                              \
					line[col] &=                                               \
						gui_fade_mask_at(row % 26, steps[fade_step], col); \
				}                                                                  \
			}                                                                          \
		}                                                                                  \
	} while (0)

#define ONB_REFLASH_FULL()                                                                         \
	reflash_fb_data_to_lcd(get_dashboard_state()->panel.current_row,                           \
			       get_dashboard_state()->panel.current_column, 0, 0,                  \
			       GUI_SCREEN_WIDTH, 199)

void onboarding_draw_static_page(int event)
{
	struct GlassesState *gs = get_dashboard_state();

	if (!page_redraw) {
		return;
	}
	page_redraw = 0;
	gui_screen_clear();

	if (get_dashboard_state()->onboarding->action == 0) {
		clear_showing_notification_on_gui();
		for (fade_step = 0; fade_step < 8; fade_step++) {
			gui_bmp_bitmap_draw(0x16, X0, Y0 + 0x38, 0, 0, 0);
			gui_utf_draw_middle(
				0,
				get_string_in_language(
					onboarding_languages[onboarding_shown_sub_step], 1),
				0, X0 + 0x24, Y0 + 0x37, X0 + 0x21c, Y0 + 0x88, 4, 0, 0, NULL, 0);
			ONB_FADE_FRAME(gs);
			ONB_REFLASH_FULL();
		}
		set_showing_notification_on_gui();
	}
}

void onboarding_draw_animated_page(int event)
{
	if (get_dashboard_state()->onboarding->action == 0 &&
	    k_uptime_get() - get_dashboard_state()->onboarding->ts > 4000) {
		get_dashboard_state()->onboarding->sub_step++;
		if (get_dashboard_state()->onboarding->sub_step >= 5) {
			get_dashboard_state()->onboarding->sub_step = 0;
		}
	}
}

int ui_onboarding_task(struct jbd_panel_context *panel, void *arg, int event)
{
	set_frame_buffer(panel->panel_buffer);
	set_showing_notification_on_gui();

	if (event == UI_EVT_EXIT) {
		get_dashboard_state()->onboarding->active = 0;
		get_dashboard_state()->panel.panel_brightness_level =
			get_dashboard_state()->onboarding->saved_brightness;
		gui_screen_clear();
		return 0;
	}

	if (get_dashboard_state()->onboarding->action != last_action ||
	    get_dashboard_state()->onboarding->sub_step != onboarding_shown_sub_step) {
		if (get_dashboard_state()->is_master == 1) {
			onboarding_shown_sub_step = get_dashboard_state()->onboarding->sub_step;

			uint8_t data[3] = {get_dashboard_state()->onboarding->action,
					   onboarding_shown_sub_step, 0};

			G1_LOG_INF("SYNC onboarding action_cmd %d and sub_step %d to slave\n",
				   get_dashboard_state()->onboarding->action,
				   get_dashboard_state()->onboarding->sub_step);
			onboarding_sync_data(data, 3);
			gui_dynamic_bitmap_reset_thunk();
			onboarding_request_redraw();
			get_dashboard_state()->onboarding->ts = k_uptime_get();
			get_dashboard_state()->esb_down_id =
				get_dashboard_state()->onboarding->sub_step;
		}
	} else {
		onboarding_draw_static_page(event);
		onboarding_draw_animated_page(event);
	}
	return 0;
}

int onboarding_sync_data(const uint8_t *data, uint32_t len)
{
	if (data == NULL) {
		return -1;
	}
	if (get_dashboard_state()->is_master == 1) {
		uint8_t buf[4] = {4};

		if (len > 3) {
			len = 3;
		}
		if (len) {
			memcpy(&buf[1], data, len);
		}
		if (sync_to_slave(get_dashboard_state(), 6, buf, (uint8_t)(len + 1)) >= 5000) {
			G1_LOG_ERR("onboarding sync to Slave failed...\n");
			return -1;
		}
	} else {
		uint8_t buf[2] = {4};

		if (len) {
			len = 1;
			buf[1] = data[0];
		}
		if (sync_to_master(get_dashboard_state(), 0xe, buf, (uint8_t)(len + 1)) >= 2000) {
			G1_LOG_ERR("onboarding sync to master failed...\n");
			return -1;
		}
	}
	return 0;
}

void onboarding_deactivate(void)
{
	if (get_dashboard_state()->onboarding->active) {
		get_dashboard_state()->onboarding->active = 0;
	}
}
