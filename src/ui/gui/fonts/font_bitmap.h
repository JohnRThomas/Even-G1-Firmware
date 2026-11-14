/* Font helpers: the printable-code check (font_ascii.c) and the demo position page's markers
 * (font_bitmap.c) */
#ifndef PD_FONT_BITMAP_H_
#define PD_FONT_BITMAP_H_

#include <stdint.h>
#include "system/glasses_state.h"

int check_printable_code(uint32_t code);

/* 6x5 pixel markers of the demo position page (4 bpp) */
extern const uint8_t demo_mark_left[15];
extern const uint8_t demo_mark_right[15];

#endif
