/*
 * Declarations of ui_raster_height.c.
 */
#ifndef G1_UI_SCREENS_UI_RASTER_HEIGHT_H_
#define G1_UI_SCREENS_UI_RASTER_HEIGHT_H_

#include "ui/screens/ui.h"

/*
 * Computes where the frame buffer is shown on the panel and the origin the screens draw at in
 * it (panel.current_row, current_column, origin_x, origin_y) from the position settings, the
 * factory calibration (canvas_x, canvas_y) and the lens. The one place these are written: call
 * it when one of its inputs changed. It does not redraw, and what the panel shows at the old
 * place stays until the panel is cleared.
 */
void panel_window_update(struct GlassesState *gs);
int ui_raster_height_task(struct jbd_panel_context *panel, void *arg, int event);

#endif /* G1_UI_SCREENS_UI_RASTER_HEIGHT_H_ */
