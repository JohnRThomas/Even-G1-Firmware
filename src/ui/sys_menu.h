/*
 * The glasses' menu as a G2 draws it (sys_menu.c), and the menu a G2 shows over a running app
 * (its "feature menu": tap, then long press over the teleprompter, navigation, translate,
 * conversate, the terminal or an EvenHub page).
 *
 * The feature menu's rows are "Display off", the app's own entries, "Brightness" and "Close"
 * (menu_fill_custom_top_level 0x45f1e0). An app's service names its entries here, as a G2's
 * calls menu_set_custom (0x45ed92), and hears what the user picks:
 *
 *     static const char *const mode_names[] = {"AI", "Manual", "Auto"};
 *     static struct sys_menu_item my_items[] = {
 *         {.name = "Scroll mode", .id = 1, .options = mode_names, .option_count = 3,
 *          .checked = 1, .pending = SYS_MENU_NONE},
 *         {.name = "End session", .id = 2, .pos = 4},
 *     };
 *     static void my_pick(uint8_t id, int option)   (system work queue: note it, link_kick())
 *     {
 *         id 1: the user asks for mode `option`: send the request, set my_items[0].pending =
 *               option and call sys_menu_update(MY_SID); when the app answers set .checked,
 *               .pending = SYS_MENU_NONE and call sys_menu_update() again
 *         id 2: option is -1: an entry without options was picked (the menu has closed)
 *     }
 *     ...when the app's page opens:
 *     sys_menu_set_app_items(MY_SID, my_items, ARRAY_SIZE(my_items), 0, my_pick);
 *
 * "Close" reaches the page's owner as the hub event HUB_EVT_EXIT_NOTIFY, 500 ms after the pick
 * (a G2's SYSTEM_EXIT_NOTIFY, 0x464700): the app ends as its close question's YES ends it,
 * and hub_question_event() says HUB_Q_YES for it. An app that registers nothing gets the app
 * launcher over its page instead, as on a G2.
 */
#ifndef G1_UI_SYS_MENU_H_
#define G1_UI_SYS_MENU_H_

#include <stdbool.h>
#include <stdint.h>
#include "ui/hub/hub.h"

#define SYS_MENU_ROWS_MAX 21   /* rows of one level: the way back and 20 options */
#define SYS_MENU_NAME_MAX 31   /* bytes of a name that are shown (the G2's item text) */
#define SYS_MENU_NONE     0xff /* sys_menu_item.checked / .pending: no option */

/* sys_menu_set_app_items() flags */
#define SYS_MENU_NO_DISPLAY_OFF 0x01 /* no "Display off" row (the G2's fixed_hide bit 0) */

/* One entry of an app. The menu reads it whenever it draws: the app may change checked and
 * pending at any time and then calls sys_menu_update(). */
struct sys_menu_item {
	const char *name;
	const char *const *options; /* NULL: the entry itself is what is picked */
	uint8_t option_count;       /* the options it opens (a sub level), at most 20 */
	uint8_t id;                 /* the callback's id */
	uint8_t checked;            /* the option that is in force: it carries the mark */
	uint8_t pending;            /* the option asked for and not yet answered: "..." */
	/* the row of the top level the entry stands in, from 1; 0: where its order puts it
	 * (after "Display off", before "Brightness"). "End session" of a G2 is row 4, after
	 * "Brightness" (a G2's menu item +0x1d) */
	uint8_t pos;
	/* the options are switches (a G2's switch submenu, menu_submenu_set_switch 0x463d16):
	 * checked is a bit mask of the ones that are on, and one that is on is picked like any
	 * other */
	uint8_t multi;
};

/* The user picked entry `id` (option -1) or its option `option`; system work queue. */
typedef void (*sys_menu_pick_cb)(uint8_t id, int option);

/*
 * The entries of the app whose hub page belongs to `owner` (items stays the caller's: static),
 * for as long as that page is open or until the next call; n 0: only the fixed rows (cb may
 * then be NULL). Any thread.
 */
void sys_menu_set_app_items(uint8_t owner, struct sys_menu_item *items, uint8_t n, uint8_t flags,
			    sys_menu_pick_cb cb);
/* The app has no menu of its own any more (menu_clear_custom 0x45ef7c). */
void sys_menu_clear_app_items(uint8_t owner);
/* The owner's items changed: the menu, if it is up, shows them anew. */
void sys_menu_update(uint8_t owner);

/* ---- for ui/sys_pages.c ---- */

/*
 * Tap, then long press over a hub page: wakes a display that "Display off" switched off, and
 * then closes the feature menu, the brightness page or the legal page if one is up, or opens
 * the feature menu when the page's owner has one. False: nothing of that (the caller's
 * launcher). Input thread.
 */
bool sys_menu_gesture(void);
/* The display that "Display off" switched off comes back (a position setting was written:
 * APP_CHANGE_X / Y_COORDINATE, 0x44480a). Any thread. */
void sys_menu_display_wake(void);
/* The legal page over an app's page (ten clicks). Input thread. */
void sys_menu_legal_over(const struct hub_container_def *c);

/*
 * The system hint (a G2's app 0x113, in firmware 2.3.2.14 0x117, system_hint.c): one line in a
 * pill at the top of the canvas, after an icon if the caller has one (the dashboard's
 * long-press hint). sys_menu_hint_build() makes its containers and returns how many (ids id,
 * id + 1, and id + 2 with icon; the definitions point to text); sys_menu_hint() shows it
 * without an icon over the hub page that is up for 4 s, or until a click, a double click or a
 * slide. Input thread.
 */
uint8_t sys_menu_hint_build(const char *text, struct hub_container_def c[3], uint8_t id,
			    bool icon);
void sys_menu_hint(const char *text);
/*
 * A question of the glasses over the hub page that is up, laid out as the close question
 * (ui/hub/hub_question.h): title, No (in focus) and Yes. The answer comes on the system work
 * queue when the user picks one or takes the question away by a double click (no); none comes
 * when the page under it closes. False: not shown. Input thread.
 */
typedef void (*sys_menu_answer_cb)(bool yes);
bool sys_menu_question(const char *title, sys_menu_answer_cb answer);
bool sys_menu_question_up(void);

/*
 * The menu's view: rows drawn as a G2's menu page draws them (frame, five rows of 50 px, the
 * row in focus white and kept on the third visible row, 0x462f66 / 0x46006c), on a page of
 * its own (owner SID_MENU) or as the overlay of the open page (HUB_OWNER_NONE). `custom`: the
 * geometry of the G2's custom menus (0x4636d0) instead of the launcher's. The names stay the
 * caller's. marks may be NULL. page_flags: the HUB_PF_* of a page of its own (HUB_PF_BACKDROP
 * over the dashboard). What shows beside the menu's panel is darkened (HUB_CF_DIM_UNDER).
 */
enum sys_menu_mark {
	SYS_MENU_MARK_NONE,
	SYS_MENU_MARK_SUB,   /* ">": the row opens a level */
	SYS_MENU_MARK_CHECK, /* the option in force */
	SYS_MENU_MARK_BUSY,  /* the option asked for */
};
int sys_menu_view_open(uint8_t owner, const char *const *names, const uint8_t *marks, uint8_t n,
		       uint8_t sel, bool custom, uint32_t page_flags, hub_event_cb cb);
/* Moves the focus by one row, wrapping at both ends (menu_inject_event 0x460698); returns the
 * row in focus. */
int sys_menu_view_move(int step);
int sys_menu_view_sel(void);

#endif /* G1_UI_SYS_MENU_H_ */
