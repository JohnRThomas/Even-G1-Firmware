/*
 * GUI drawing layer (frame buffer, bitmaps, UTF-8 text) - module private header.
 */
#ifndef G1_GUI_H_
#define G1_GUI_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "system/logging.h"
#include "util/date.h"
#include "system/glasses_state.h"
#include "drivers/display/panel.h"

/* the frame buffer is PANEL_WIDTH x PANEL_FB_ROWS, PANEL_FB_STRIDE bytes a row (panel.h) */
#define GUI_SCREEN_WIDTH PANEL_WIDTH

/*
 * The screens that are not hub pages (dashboard, notifications, settings pages, binding tip,
 * production-test pictures) are laid out on GUI_LAYOUT_ROWS rows; they are drawn in the middle
 * of the frame buffer's rows, from GUI_LAYOUT_Y0 = gui_screen_y_offset() on.
 */
#define GUI_LAYOUT_ROWS 136
#define GUI_LAYOUT_Y0   ((PANEL_FB_ROWS - GUI_LAYOUT_ROWS) / 2)

/*
 * Frame-buffer rows the fades of those screens mask and send (gui_fade_rows(),
 * gui_fade_flush()): the 200 rows the frame buffer had when it held nothing but them, with the
 * layout 32 rows (the default factory offset) below their first, so a fade is the picture and
 * takes the time it did then. Every row those screens draw on is inside: the layout and the 4
 * rows the head-up calibration page reaches below it.
 */
#define GUI_FADE_ROWS 200
#define GUI_FADE_Y0   (GUI_LAYOUT_Y0 - 32)

BUILD_ASSERT(GUI_FADE_Y0 >= 0 && GUI_FADE_Y0 + GUI_FADE_ROWS <= PANEL_FB_ROWS);

typedef int (*gui_effect_cb_t)(int arg, const char *str, int font, int x, int y);

/* gui_flags bits */
#define GUI_FLAG_NOTIFICATION_SHOWING BIT(1)

struct gui_utf_adv_cfg {
	int cmd;
	int param1;
	int param2;
};

extern uint8_t text_grey_level;
extern atomic_t gui_flags;               /* GUI_FLAG_* */

/* Fade mask (gui_fade_mask.h): one bit per pixel, fade steps 1..6 only. */
#define GUI_FADE_PATTERN_ROWS 26
#define GUI_FADE_STEPS        8
#define GUI_FADE_STORED_STEPS (GUI_FADE_STEPS - 2)
#define GUI_FADE_ROW_BYTES    (PANEL_FB_STRIDE / 4)
extern const uint8_t gui_fade_mask_bits[GUI_FADE_PATTERN_ROWS][GUI_FADE_STORED_STEPS]
				       [GUI_FADE_ROW_BYTES];

/*
 * Mask for frame-buffer byte col (two 4-bit pixels) of pattern row row
 * (0..GUI_FADE_PATTERN_ROWS - 1) at fade step step: 0 clears both pixels, 7 and
 * above keeps both, 1..6 come from gui_fade_mask_bits.  Always inlined: the
 * fade loops call it once per frame-buffer byte.
 */
static ALWAYS_INLINE uint8_t gui_fade_mask_at(unsigned int row, unsigned int step, unsigned int col)
{
	static const uint8_t expand[4] = {0x00, 0x0f, 0xf0, 0xff};

	if (step == 0) {
		return 0x00;
	}
	if (step >= GUI_FADE_STEPS - 1) {
		return 0xff;
	}
	return expand[(gui_fade_mask_bits[row][step - 1][col >> 2] >> (6 - 2 * (col & 3))) & 3];
}

atomic_val_t gui_flags_get(void);
int set_frame_buffer(uint8_t **fb);
int gui_screen_clear(void);
int gui_area_clear(int x_start, int y_start, int x_end, int y_end);
int set_showing_notification_on_gui(void);
int clear_showing_notification_on_gui(void);
int gui_dynamic_bitmap_reset(void);
int gui_bmp_dynamic_bitmap_draw(int id, int x, int y, int a, int b, int c, uint8_t loop);
int gui_bmp_bitmap_draw(int id, int x, int y, int effect, gui_effect_cb_t cb, int no_draw);
int gui_text_state_reset(void);
int gui_utf_draw(int arg, const char *str, int font, int x0, int y0, int x1, int y1,
		 uint32_t max_lines, uint32_t dark_cnt, int effect, gui_effect_cb_t cb,
		 int no_draw);
int gui_utf_draw_dark_light_split(int arg, const char *str, int font, int x0, int y0, int x1,
				  int y1, uint32_t max_lines, uint16_t split_code, int effect,
				  gui_effect_cb_t cb, int no_draw);
int gui_utf_draw_truncate(int arg, const char *str, int font, int x0, int y0, int x1, int y1,
			  uint32_t max_lines, uint32_t dark_cnt, int effect, gui_effect_cb_t cb,
			  int no_draw);
int gui_utf_draw_middle(int arg, const char *str, int font, uint32_t x0, uint32_t y0, uint32_t x1,
			uint32_t y1, uint32_t max_lines, uint32_t dark_cnt, int effect,
			gui_effect_cb_t cb, int no_draw);
int gui_utf_draw_align_right(int arg, const char *str, int font, int x0, int y0, int x1, int y1,
			     uint32_t max_lines, uint32_t dark_cnt, int effect, gui_effect_cb_t cb,
			     int no_draw);
int gui_utf_Wordwrap_draw(int arg, const char *str, int font, int x0, int y0, int x1, int y1,
			  uint32_t max_lines, uint32_t dark_cnt, int effect, gui_effect_cb_t cb,
			  int no_draw);
int gui_utf_adv_draw_configure(struct gui_utf_adv_cfg cfg);
int gui_dynamic_bitmap_reset_thunk(void);
int gui_utf_adv_draw_reset(void);
int gui_screen_x_offset(void);
int gui_screen_y_offset(void);
int gui_clock_draw(uint32_t ts, int x0, int y0, int x1, int y1, int mode, bool is_24h);
/*
 * One step of a fade: ANDs the rows GUI_FADE_Y0 .. GUI_FADE_Y0 + GUI_FADE_ROWS - 1 of the frame
 * buffer with the mask of fade level `level` (0 clears, GUI_FADE_STEPS - 1 keeps everything).
 */
void gui_fade_rows(unsigned int level);
/* Sends the same rows to the panel, full width. */
void gui_fade_flush(void);
int gui_screen_fade_out(void);
int hide_icon_notification_on_gui(void);
int gui_bitmap_draw(int x0, int y0, int x1, int y1, const uint8_t *bmp, uint8_t color);
int gui_string_draw(int font, const char *str, int x0, int y0, int x1, int y1, int *out_w);

/*
 * Primitives of the hub renderer. Like the others they draw into the frame buffer and, when
 * GUI_FLAG_NOTIFICATION_SHOWING is set, flush what they drew at once. Coordinates are frame
 * buffer pixels; x1 / y1 are inclusive; whatever is outside the frame buffer is clipped. grey is a
 * 4 bpp level, 0..15.
 */
/* Width plus the spacing to `next` of a code point of the 26 px text font (0: no glyph). */
int gui_glyph_advance(uint16_t code, uint16_t next);
/*
 * Draws a code point of the 26 px text font at x, y unless it would end beyond x_end; its
 * pixels are ANDed with mask (0xff, or text_grey_level to dim it). Returns the advance as
 * gui_glyph_advance(), drawn or not.
 */
int gui_glyph_draw(uint16_t code, uint16_t next, int x, int y, int x_end, uint8_t mask);
void gui_hline(int x0, int x1, int y, uint8_t grey);
void gui_vline(int x, int y0, int y1, uint8_t grey);
/* Rectangle outline `width` pixels thick, corners rounded with `radius` (0: square). */
void gui_rect_draw(int x0, int y0, int x1, int y1, int width, uint8_t grey, int radius);
/*
 * Copies a w x h 4 bpp image (2 pixels a byte, high nibble left, (w + 1) / 2 bytes a row)
 * to x (rounded down to even), y, clipped to x1, y1.
 */
void gui_4bpp_blit(int x, int y, int w, int h, const uint8_t *px, int x1, int y1);

/* gui_strings.c */
const char *get_string_in_language(int language, uint32_t string_id);
const char *get_string(uint8_t string_id);

/* resource_manager.c */
const uint8_t *font39_lookup(uint16_t code, int *w, int *h);
const uint8_t *font_c_lookup(uint16_t code, int *w, int *h);
const uint8_t *font_b_lookup(uint16_t code, int *w, int *h);
const uint8_t *font26_lookup(uint16_t code, int *w, int *h);
int resource_manger_get(int type, int id, int *w, int *h, const uint8_t **data, uint8_t *frames);
int weather_icon_to_bitmap(int weather);

#endif /* G1_GUI_H_ */
