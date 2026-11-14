/*
 * ASCII glyph helpers of the font code; the CJK glyphs are in font_bitmap.c.
 */
#include <stdint.h>
#include <stddef.h>

#include "ui/gui/fonts/font_bitmap.h"

int check_printable_code(uint32_t code)
{
	return code > 0x1f ? 0 : -1;
}
