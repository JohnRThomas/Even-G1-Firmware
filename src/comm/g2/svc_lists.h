/*
 * Phone protocol: what the list-style apps (svc_lists.c) offer the rest of the firmware.
 */
#ifndef SVC_LISTS_H_
#define SVC_LISTS_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * The quicklist's tasks (service 0x0C) for the dashboard's widget pane, in the app's order:
 * how many there are, task i as a line (its mark, open or done, and its title) and the tasks
 * after i, a line each. The strings stay valid until the next call; "" past the end.
 */
uint8_t quicklist_count(void);
/* task i's uid, its isCompleted, and the tick the user gives it on the glasses */
uint32_t quicklist_uid(uint8_t i);
bool quicklist_done(uint8_t i);
void quicklist_set_done(uint8_t i, bool done);
/* Tells the app of the tasks idx[0..n) changed on the glasses (MULT_ITEMS MODIFY). BLE work
 * thread. */
void quicklist_push_changes(const uint8_t *idx, uint8_t n);
const char *quicklist_line(uint8_t i);
/* task i's title alone; "" past the end */
const char *quicklist_text(uint8_t i);
const char *quicklist_after(uint8_t i);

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
