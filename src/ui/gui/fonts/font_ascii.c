/*
 * The printable-code check of the text drawing.
 */
#include <stdint.h>

#include "ui/gui/fonts/font_bitmap.h"

int check_printable_code(uint32_t code)
{
	return code > 0x1f ? 0 : -1;
}
