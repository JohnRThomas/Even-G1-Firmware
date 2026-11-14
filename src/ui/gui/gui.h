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

#define GUI_SCREEN_WIDTH  640
#define GUI_SCREEN_HEIGHT 200
#define GUI_FB_ROWS       200          /* 4 bpp, 320 bytes per row */
#define GUI_FB_ROW_BYTES  320

typedef int (*gui_effect_cb_t)(int arg, const char *str, int font, int x, int y);

/* gui_flags bits */
#define GUI_FLAG_NOTIFICATION_SHOWING BIT(1)

/*
 * Text animation state of the Even AI / translate pages and its 0x80 byte
 * text buffer.  Only ui_even_ai.c / ui_translate.c use them; defined in gui.c.
 */
struct gui_text_anim {
	const uint8_t *text;
	uint32_t f_04;
	uint32_t f_08;
	uint32_t f_0c;
	uint32_t f_10;
	uint32_t f_14;
	uint32_t f_18;
	uint32_t buf_size;
};

struct gui_utf_adv_cfg {
	int cmd;
	int param1;
	int param2;
};

/* gui.c (frame_buffer is static there) */
extern struct gui_text_anim text_anim;
extern uint8_t text_anim_buf[0x80];
extern uint8_t text_grey_level;
extern atomic_t gui_flags;               /* GUI_FLAG_* */

/* Fade mask (gui_fade_mask.h): one bit per pixel, fade steps 1..6 only. */
#define GUI_FADE_PATTERN_ROWS 26
#define GUI_FADE_STEPS        8
#define GUI_FADE_STORED_STEPS (GUI_FADE_STEPS - 2)
#define GUI_FADE_ROW_BYTES    (GUI_FB_ROW_BYTES / 4)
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
int gui_icon_area_clear(int x, int y);
int gui_bmp_dynamic_bitmap_draw(int id, int x, int y, int a, int b, int c, uint8_t loop);
int gui_bmp_bitmap_draw(int id, int x, int y, int effect, gui_effect_cb_t cb, int no_draw);
int gui_bmp_bitmap_draw_ex(int id, int x, int y, uint8_t *buf, uint8_t level);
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
int gui_utf_draw_darkword_by_lines(int arg, const char *str, int font, int x0, int y0, int x1,
				   int y1, uint32_t max_lines, uint8_t dark_lines, int effect,
				   gui_effect_cb_t cb, int no_draw);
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
int64_t abs_diff_u64(int64_t a, int64_t b);
int gui_utf_adv_draw_reset(void);
int gui_screen_x_offset(void);
int gui_screen_y_offset(void);
int gui_utf_draw_scroll_line(int arg, const char *str, int font, int x0, int y0, int x1, int y1,
			     uint32_t max_lines, uint32_t dark_cnt);
int gui_clock_draw(uint32_t ts, int x0, int y0, int x1, int y1, int mode, bool is_24h);
int gui_screen_fade_out(void);
int hide_icon_notification_on_gui(void);
/* callers pass a 7th argument (0), so the definition takes it too */
int gui_verticalLine_process_bar(int x0, int y0, int x1, int y1, int reserved, uint8_t percent,
				 int unused);
int gui_horizontal_percentage_bar(int x0, int y0, int x1, int y1, uint8_t segments, uint8_t gap,
				  uint8_t percent);
int gui_bitmap_draw(int x0, int y0, int x1, int y1, const uint8_t *bmp, uint8_t color);
int gui_bitmps_merge_draw(int x0, int y0, int x1, int y1, const uint8_t *bmp1, const uint8_t *bmp2,
			  uint8_t color1, uint8_t color2);
int gui_1bit_bitmap_override(int x0, int y0, int x1, int y1, const uint8_t *bmp, uint8_t color);
int gui_4bit_bitmap_override(int id, uint32_t x, uint32_t y);
int gui_string_draw(int font, const char *str, int x0, int y0, int x1, int y1, int *out_w);

/*
 * Primitives of the hub renderer. Like the others they draw into the frame buffer and, when
 * GUI_FLAG_NOTIFICATION_SHOWING is set, flush what they drew at once. Coordinates are panel
 * pixels; x1 / y1 are inclusive; whatever is outside the frame buffer is clipped. grey is a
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
