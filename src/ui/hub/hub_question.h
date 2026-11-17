/*
 * The G2's close question over an app's hub page: "Close this feature?", No / Yes, with No in
 * focus (the system close popup, app 0x22, systemClose.c; opened by a double click on an
 * app's page, 0x4eee94). A slide moves the focus (forward to Yes: the left bar's tap; back to
 * No: three taps; no wrap) without an event for the page's owner, the right bar's tap picks, a
 * double tap takes the question away. While it is up the page's input is the question's.
 *
 * The page owner, master only (BLE work thread or system work queue):
 *
 *     case HUB_EVT_DOUBLE_CLICK: hub_question_open(MY_SID); break;
 *
 * and at the top of its event handler:
 *
 *     switch (hub_question_event(MY_SID, e)) {
 *     case HUB_Q_YES: ...end the app 500 ms later (the G2's fade), as a user exit...
 *     case HUB_Q_NO:
 *     case HUB_Q_TAKEN: return;
 *     case HUB_Q_NONE: break;  (not the question's: the page's own event)
 *     }
 *
 * A hub_rebuild() of the page takes the question away with the page's other containers.
 */
#ifndef G1_UI_HUB_QUESTION_H_
#define G1_UI_HUB_QUESTION_H_

#include <stdbool.h>
#include <stdint.h>
#include "ui/hub/hub.h"

enum hub_question_answer {
	HUB_Q_NONE,  /* no question up: the event is the page's */
	HUB_Q_TAKEN, /* the question took the event, it stays up */
	HUB_Q_NO,    /* the question has gone, the app goes on */
	HUB_Q_YES,   /* the question has gone and the user ends the app (its page still open) */
};

/*
 * The question's two containers for any title (lines end in "\n"), for a question put over a
 * page in another way (the hub's overlay): returns their number; opts takes the options'
 * text, which the definition points to. hub_question_input() is then what an event of the
 * page they are on (owner) means: HUB_Q_YES / HUB_Q_NO: the answer, the containers still
 * there; HUB_Q_TAKEN: the focus moved, or nothing; HUB_Q_NONE: not an input.
 */
#define HUB_QUESTION_OPTS 24
/* the container that holds the options and takes the input while the question is up */
#define HUB_QUESTION_OPTS_ID 253
uint8_t hub_question_build(const char *title, struct hub_container_def c[2],
			   char opts[HUB_QUESTION_OPTS]);
enum hub_question_answer hub_question_input(uint8_t owner, const struct hub_event *e);
/* A slide on the question (step > 0: forward, to Yes; else back, to No). The hub calls it
 * itself (hub_input()): the page's owner gets no event for a slide on the question. */
void hub_question_slide(uint8_t owner, int step);

/* Puts the question over the owner's open page; 0, or the hub's error. */
int hub_question_open(uint8_t owner);
/* Puts it back, the option that was in focus in focus again, after the owner rebuilt its page
 * under it (it went with the page's containers) where a G2's question stays over the page that
 * changes behind it. */
int hub_question_reopen(uint8_t owner);
/* Takes it away, if it is up. */
void hub_question_close(uint8_t owner);
/* True while it is over the owner's page. */
bool hub_question_up(uint8_t owner);
/* What an event of the owner's page means while the question may be up. */
enum hub_question_answer hub_question_event(uint8_t owner, const struct hub_event *e);

#endif /* G1_UI_HUB_QUESTION_H_ */
