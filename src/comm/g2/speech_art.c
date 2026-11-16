/*
 * The pictures of Translate and Conversate: see speech_art.h.
 */
#include <string.h>
#include <zephyr/sys/util.h>
#include "comm/g2/speech_art.h"

/* a row of an icon: bit 23 is its left pixel */
static const uint32_t icons[SPEECH_ICONS][SPEECH_ICON_W] = {
	/* SPEECH_ICON_NOTE: a sheet with lines and a pencil */
	{0x000000, 0x000000, 0x1fff80, 0x1fff80, 0x180180, 0x180188,
	 0x18019c, 0x19f98e, 0x18018c, 0x18019c, 0x1801be, 0x19f9fc,
	 0x1801f8, 0x1801f0, 0x1803e0, 0x19ffc0, 0x180f80, 0x180f80,
	 0x181f80, 0x181180, 0x1fff80, 0x1fff80, 0x000000, 0x000000},
	/* SPEECH_ICON_SKIP: an arrow to the right */
	{0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000,
	 0x000300, 0x000380, 0x0001c0, 0x0000e0, 0x000070, 0x1ffff8,
	 0x1ffff8, 0x000070, 0x0000e0, 0x0001c0, 0x000380, 0x000300,
	 0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000},
	/* TAG_TYPE_KNOWLEDGE: a book */
	{0x000000, 0x000000, 0x000000, 0x0ffff0, 0x0ffff0, 0x0d8030,
	 0x0d8030, 0x0d8030, 0x0d9fb0, 0x0d8030, 0x0d8030, 0x0d8030,
	 0x0d9fb0, 0x0d8030, 0x0d8030, 0x0d8030, 0x0d8030, 0x0d8030,
	 0x0d8030, 0x0ffff0, 0x0ffff0, 0x000000, 0x000000, 0x000000},
	/* TAG_TYPE_EXPRESSION: a question mark */
	{0x000000, 0x000000, 0x000000, 0x003c00, 0x007e00, 0x00c300,
	 0x018180, 0x018180, 0x000180, 0x000180, 0x000300, 0x001e00,
	 0x001c00, 0x001800, 0x001800, 0x001800, 0x000000, 0x000000,
	 0x001800, 0x001800, 0x001800, 0x000000, 0x000000, 0x000000},
	/* TAG_TYPE_VERIFICATION: a person */
	{0x000000, 0x000000, 0x000000, 0x003c00, 0x007e00, 0x00e700,
	 0x00c300, 0x00c300, 0x00e700, 0x007e00, 0x003c00, 0x000000,
	 0x000000, 0x007e00, 0x00ff00, 0x01c380, 0x0300c0, 0x060060,
	 0x060060, 0x0c0030, 0x0ffff0, 0x0ffff0, 0x000000, 0x000000},
	/* TAG_TYPE_COMPREHENSION: a light bulb */
	{0x000000, 0x000000, 0x003c00, 0x00ff00, 0x01c380, 0x018180,
	 0x0300c0, 0x0300c0, 0x0300c0, 0x0300c0, 0x018180, 0x01c380,
	 0x00ff00, 0x007e00, 0x007e00, 0x000000, 0x007e00, 0x007e00,
	 0x000000, 0x003c00, 0x003c00, 0x000000, 0x000000, 0x000000},
};

static void put(uint8_t *px, int stride, int x, int y, uint8_t level)
{
	px[y * stride + x / 2] |= x & 1 ? level : level << 4;
}

void speech_art_mark(uint8_t *px, bool paused, uint8_t level)
{
	memset(px, 0, SPEECH_MARK_LEN);
	for (int y = 0; y < SPEECH_MARK_W; y++) {
		for (int x = 0; x < SPEECH_MARK_W; x++) {
			bool on;

			if (paused) {
				on = (x >= 2 && x <= 5) || (x >= 14 && x <= 17);
			} else {
				on = (y == 9 || y == 10) &&
				     ((x >= 8 && x <= 11) || x == 2 || x == 3 || x == 16 || x == 17);
			}
			if (on) {
				put(px, SPEECH_MARK_W / 2, x, y, level);
			}
		}
	}
}

void speech_art_icon(uint8_t *px, enum speech_icon icon, uint8_t level)
{
	memset(px, 0, SPEECH_ICON_LEN);
	if (icon >= SPEECH_ICONS) {
		return;
	}
	for (int y = 0; y < SPEECH_ICON_W; y++) {
		for (int x = 0; x < SPEECH_ICON_W; x++) {
			if (icons[icon][y] & BIT(SPEECH_ICON_W - 1 - x)) {
				put(px, SPEECH_ICON_W / 2, x, y, level);
			}
		}
	}
}
