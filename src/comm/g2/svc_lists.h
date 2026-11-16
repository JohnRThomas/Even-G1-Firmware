/*
 * Phone protocol: what the list-style apps (svc_lists.c) offer the rest of the firmware.
 */
#ifndef SVC_LISTS_H_
#define SVC_LISTS_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * The quicklist's tasks (service 0x0C) for the dashboard's widget, in the app's order: how
 * many there are (at most 40), and of task i its uid, its isCompleted (and the tick the user
 * gives it on the glasses), its title ("" past the end) and its due time (UTC seconds, 0:
 * none; *type: eQuicklistTsType 0 date and time, 1 date, 2 time).
 */
uint8_t quicklist_count(void);
uint32_t quicklist_uid(uint8_t i);
bool quicklist_done(uint8_t i);
void quicklist_set_done(uint8_t i, bool done);
const char *quicklist_text(uint8_t i);
int64_t quicklist_time(uint8_t i, uint8_t *type);
/* The quicklist page closes (the right lens): the app is told of the tasks ticked or unticked
 * on the glasses (MULT_ITEMS MODIFY); the ticked ones are added to `mask` (bit i: task i),
 * for quicklist_remove(). */
void quicklist_report(uint8_t *mask);
/* The tasks named in `mask` (bit i: task i) leave the list. */
void quicklist_remove(const uint8_t *mask);
/* Asks the app for the tasks before the first one (1 UPDATE_DATA_UP) or after the last
 * (2 UPDATE_DATA_DOWN); at most every 500 ms. The right lens, any thread. */
void quicklist_request(uint8_t event);
/* Sends what the two above left. BLE work thread. */
void quicklist_push_pending(void);

/*
 * The key of the note app's voice draft (service 0x12) pressed (down) and let go. Any
 * thread. (No gesture calls it: on a G2 a long press does nothing.)
 */
void note_draft_key(bool down);

/*
 * The menu (service 0x03): the built-in apps of the list the app sent last, as their app ids
 * (4 notifications, 11 conversate, 6 teleprompt, 5 translate, 8 navigate, 7 Even AI,
 * 1 dashboard, 266 silent mode, 48 terminal) in the app's order. Returns how many: 0 when no
 * list was sent (the glasses' menu then shows its own).
 */
#define MENU_ITEMS_MAX 20
uint8_t menu_app_list(const uint16_t **apps);

#endif /* SVC_LISTS_H_ */
