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
const char *quicklist_line(uint8_t i);
const char *quicklist_after(uint8_t i);

/*
 * The right touch bar held (down) and let go, outside a hub page (ui/input.c): the note
 * app's voice draft (service 0x12). Any thread.
 */
void note_draft_key(bool down);

#endif /* SVC_LISTS_H_ */
