/*
 * Phone protocol: what the settings service (0x09, svc_settings.c) offers the rest of the
 * firmware.
 */
#ifndef SVC_SETTINGS_H_
#define SVC_SETTINGS_H_

#include <stdint.h>

/* ShortcutApplicationType: what a long press on the pad with the shortcut starts */
enum shortcut_app {
	SHORTCUT_NONE = 0,
	SHORTCUT_EVEN_AI = 1,
	SHORTCUT_MENU = 2,
	SHORTCUT_QUICK_NOTE = 3,
	SHORTCUT_QUICKLIST = 4,
	SHORTCUT_NOTIFICATION = 5,
	SHORTCUT_CONVERSATE = 6,
	SHORTCUT_TRANSLATE = 7,
	SHORTCUT_TELEPROMPT = 8,
	SHORTCUT_NAVIGATE = 9,
	SHORTCUT_TERMINAL = 10,
	SHORTCUT_NOTE = 11,
};

/* The shortcut application of a pad (bar 0 the left, 1 the right): SHORTCUT_NONE when the app
 * set none for it (the default). Any thread. */
uint8_t shortcut_app(uint8_t bar);

#endif /* SVC_SETTINGS_H_ */
