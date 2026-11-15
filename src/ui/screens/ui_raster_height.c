/*
 * UI page: raster height / canvas distance adjustment.
 */
#include "ui/screens/ui.h"
#include "ui/screens/ui_raster_height.h"
#include "ui/screens/dashboard.h"

/* the window the screen was last drawn at (-1: not drawn since it opened) */
static int shown_x = -1;
static int shown_y = -1;

/* horizontal shift of the picture for a distance gear, on the left lens */
static int distance_shift(uint8_t gear)
{
	static const int8_t shift[] = {22, 8, 0, -4, -8, -10, -12, -14, -16};

	return gear >= 1 && gear <= ARRAY_SIZE(shift) ? shift[gear - 1] : 0;
}

void panel_window_update(struct GlassesState *gs)
{
	struct jbd_panel_context *p = &gs->panel;
	int shift = distance_shift(p->canvas_distance_gear);
	int x, y, row;

	/* the factory calibration: an unset one (both 0) or one out of range is the default */
	if (gs->canvas_x == 0 && gs->canvas_y == 0) {
		gs->canvas_x = 32;
		gs->canvas_y = 32;
	}
	if (gs->canvas_x > 64) {
		gs->canvas_x = 32;
	}
	if (gs->canvas_y > 64) {
		gs->canvas_y = 32;
	} else if (gs->canvas_y < 4) {
		gs->canvas_y = 4;
	}
	/* the lenses shift in opposite directions */
	x = gs->canvas_x + (gs->is_master == 1 ? -shift : shift);
	y = GUI_LAYOUT_Y0;
	/*
	 * The 136-row layout keeps the panel row it had in the 200-row frame buffer, 35 rows a
	 * height gear below the factory offset, as far as the window can follow.
	 */
	row = (8 - p->raster_height_offset) * 35 + gs->canvas_y - GUI_LAYOUT_Y0;
	row = CLAMP(row, 0, PANEL_WINDOW_ROW_MAX);
	if (x != p->origin_x || y != p->origin_y || row != (int)p->current_column) {
		G1_LOG_WRN("canvas_distance_gear:%d, raster_height_gear:%d: origin %d,%d row %d\n",
			   p->canvas_distance_gear, p->raster_height_offset, x, y, row);
	}
	p->current_row = 0;
	p->current_column = row;
	p->origin_x = x;
	p->origin_y = y;
}

int ui_raster_height_task(struct jbd_panel_context *panel, void *arg, int event)
{
	if (event == UI_EVT_EXIT) {
		G1_LOG_INF("ui_raster_height_task exit...\n");
		ui_DashBoard_task(panel, arg, UI_EVT_EXIT);
		shown_x = -1;
		shown_y = -1;
	} else {
		panel_window_update(get_dashboard_state());
		if (panel->origin_x == shown_x && (int)panel->current_column == shown_y) {
			return 0;
		}
		/* the whole panel is cleared: the picture goes from its old place */
		G1_LOG_INF("ui_raster_height_task reflash...\n");
		gui_screen_clear();
		set_screen_cleared();
		shown_x = panel->origin_x;
		shown_y = panel->current_column;
		get_dashboard_state()->dashboard_ts->dashboard_on = 1;
		ui_DashBoard_task(panel, arg, UI_EVT_ENTER);
		get_dashboard_state()->dashboard_cmd = 0x26;
		k_sem_give(&get_dashboard_state()->dashboard_position_sem);
	}
	return 0;
}
