/*
 * UI page: raster height / canvas distance adjustment.
 */
#include "ui/screens/ui.h"
#include "ui/screens/ui_raster_height.h"
#include "ui/screens/dashboard.h"
#include "ui/hub/hub.h"

/* the window the screen was last drawn at (-1: not drawn since it opened) */
static int shown_x = -1;
static int shown_y = -1;

/* the factory calibration (canvas_x, canvas_y) of a unit that needs no correction */
#define CANVAS_CAL_DEFAULT 32
/* panel rows a height level moves the picture by: the levels span the whole panel */
#define HEIGHT_LEVEL_ROWS  16

BUILD_ASSERT(PANEL_WINDOW_ROW_MAX == HEIGHT_LEVEL_ROWS * PANEL_HEIGHT_LEVEL_MAX);

/*
 * The window is a G2's (official firmware 2.3.0.24: the level tables at 0x7c13ec and
 * 0x7c8250, the placement in FUN_00470aa0): its 576 x 288 picture sits unscaled in the 640 x
 * 480 panel frame, the top row at 192 - 16 * height level (level 12 at the panel's top, 0 at
 * its bottom), the left column at 24 / 32 / 40 for distance level 0 / 1 / 2 on the right lens
 * and 40 / 32 / 24 on the left. Here the frame buffer is the picture's rows and the panel's
 * full width: the row is where the buffer is sent to, the column where the canvas starts in
 * it. The factory calibration of the unit is added as a correction to both, relative to its
 * default, as far as the picture stays on the panel.
 */
void panel_window_update(struct GlassesState *gs)
{
	/* [0] the right lens (the master), [1] the left */
	static const uint8_t column[2][PANEL_DISTANCE_LEVEL_MAX + 1] = {{24, 32, 40}, {40, 32, 24}};
	struct jbd_panel_context *p = &gs->panel;
	uint8_t height = MIN(p->height_level, PANEL_HEIGHT_LEVEL_MAX);
	uint8_t distance = MIN(p->distance_level, PANEL_DISTANCE_LEVEL_MAX);
	int x, row;

	/* the factory calibration: an unset one (both 0) or one out of range is the default */
	if (gs->canvas_x == 0 && gs->canvas_y == 0) {
		gs->canvas_x = CANVAS_CAL_DEFAULT;
		gs->canvas_y = CANVAS_CAL_DEFAULT;
	}
	if (gs->canvas_x > 64) {
		gs->canvas_x = CANVAS_CAL_DEFAULT;
	}
	if (gs->canvas_y > 64) {
		gs->canvas_y = CANVAS_CAL_DEFAULT;
	} else if (gs->canvas_y < 4) {
		gs->canvas_y = 4;
	}
	x = column[gs->is_master != 1][distance] + gs->canvas_x - CANVAS_CAL_DEFAULT;
	/* an even column: the frame buffer holds two pixels a byte */
	x = CLAMP(x, 0, PANEL_WIDTH - HUB_CANVAS_W) & ~1;
	row = PANEL_WINDOW_ROW_MAX - HEIGHT_LEVEL_ROWS * height + gs->canvas_y - CANVAS_CAL_DEFAULT;
	row = CLAMP(row, 0, PANEL_WINDOW_ROW_MAX);
	if (x != p->origin_x || row != (int)p->current_column) {
		G1_LOG_WRN("height_level:%d, distance_level:%d: canvas at column %d, row %d\n",
			   height, distance, x, row);
	}
	p->current_row = 0;
	p->current_column = row;
	p->origin_x = x;
	p->origin_y = GUI_LAYOUT_Y0;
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
