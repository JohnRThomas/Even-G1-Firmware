/*
 * Template page: what the panel's default task callback (draw_template_page) does for a
 * screen id without a task of its own (idle, waiting for the head to go down): the panel
 * is cleared.
 */
#include <zephyr/kernel.h>
#include "ui/screens/ui.h"
#include "ui/screens/template_pages.h"
#include "ui/screens/ui_raster_height.h"

int draw_template_page(struct jbd_panel_context *panel, int idx, void *arg)
{
	if (!CONTAINER_OF(panel, struct GlassesState, panel)->panel_on) {
		return -1;
	}
	/* blank, at the place the position settings give */
	panel_window_update(CONTAINER_OF(panel, struct GlassesState, panel));
	/* called without an argument (clear_cb takes the panel) */
	((void (*)(void))panel->clear_cb)();
	if (panel->init_done) {
		panel->draw_image_cb(panel);
	}
	return 0;
}
