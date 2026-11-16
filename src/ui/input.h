/*
 * Touch input (input.c): the G2's input events from the G1's two touch bars, and the G1 pad
 * input that stands for each of a G2's gestures.
 */
#ifndef G1_UI_INPUT_H_
#define G1_UI_INPUT_H_

#include <stdbool.h>
#include <stdint.h>
#include "system/glasses_state.h"

/*
 * What a touch bar reports, the G2's input events (INPM_EventRecvHandler 0x4df68e, names
 * 0x4df1d6). A G2's touch controller makes them; here the touch thread of each lens does:
 *   PRESS / RELEASE          the bar touched and let go
 *   SINGLE_CLICK             TAP_GAP_MS after a tap that no other touch followed
 *   DOUBLE_CLICK             TAP_GAP_MS after a run of two taps, or of four to nine (a G2's
 *                            controller reports it at the second tap's release and nothing
 *                            more for the taps up to the ninth; here the run has to be over
 *                            first, to tell it from the triple click)
 *   TRIPLE_CLICK             TAP_GAP_MS after a run of exactly three taps: the G1's own
 *   LONG_PRESS               once, when a touch has lasted LONG_PRESS_MS
 *   CLICK_THEN_LONG_PRESS    instead, when that touch began within TAP_GAP_MS of one tap
 *   DECA_CLICK               after a run of ten or more taps
 * A G2's slides (input events 4 and 5, with a distance and a speed) have no input of their
 * own: the G1's bars sense no movement. The two page events a G2 makes of them have G1
 * stand-ins instead (enum page_gesture below): the left bar's tap for 0x44 (forward: the
 * next entry, down), the triple click of either bar for 0x45 (back: the previous entry, up).
 * A G2 does nothing with three taps but the double click of the first two, so the triple
 * click takes nothing away from it.
 */
enum input_event {
	INPUT_SINGLE_CLICK = 0,
	INPUT_DOUBLE_CLICK = 1,
	INPUT_LONG_PRESS = 3,
	INPUT_PRESS = 13,
	INPUT_RELEASE = 14,
	INPUT_CLICK_THEN_LONG_PRESS = 17,
	INPUT_DECA_CLICK = 18, /* 0x1010 on a G2 */
	INPUT_TRIPLE_CLICK = 19, /* no G2 event: the G1's stand-in for the slide back */
};

/* the G2's device types (0x4df23c) */
enum input_bar {
	INPUT_BAR_LEFT = 0,  /* the slave's, reported over the lens bus */
	INPUT_BAR_RIGHT = 1, /* the master's */
};

/*
 * What the page in front is given for an input event: the G2's page events
 * (inputEventDataHandler 0x44480a), and the one place that says which G1 pad input stands
 * for which G2 gesture:
 *
 *   G2 gesture (page event)        G1 input                       page_gesture
 *   click (10)                     tap, right bar; tap, left bar  PAGE_CLICK
 *                                  on a page with nothing to slide
 *   slide forward (0x44: next,     tap, left bar, on a page       PAGE_NEXT
 *   down; input event 4)           that slides
 *   slide back (0x45: previous,    triple tap, either bar         PAGE_PREV
 *   up; input event 5)
 *   double click (0x48: back,      double tap, either bar         PAGE_BACK
 *   close)
 *   long press (8) and its         a bar held 800 ms, let go      PAGE_LONG_PRESS,
 *   release (0x4a)                                                PAGE_RELEASE
 *   click then long press (0x11:   tap, then hold, either bar     taken before the page
 *   the menu)                                                     (screen_gesture())
 *   ten clicks (legal page)        ten taps, either bar           taken before the page
 *   both bars held (silent mode)   both bars held 1 s             taken by the input manager
 *
 * A hub page applies the same rule itself (ui/hub/hub.h, hub_input()): the left bar's tap
 * moves on in the container that takes the input when that has something to move through (a
 * list's selection, a text longer than its box), and is a click otherwise; the triple tap
 * moves back in it.
 */
enum page_gesture {
	PAGE_NONE,
	PAGE_CLICK,
	PAGE_NEXT,
	PAGE_PREV,
	PAGE_BACK,
	PAGE_LONG_PRESS,
	PAGE_RELEASE,
};
/* `slides`: the page in front has something a slide moves through */
enum page_gesture input_page_gesture(uint8_t event, uint8_t bar, bool slides);

/*
 * What a G2 asks before an input event (a touch, the head-up event) goes on to the screen
 * (SVC_Settings_InputEventCheck 0x46f178): false during an update, off the head with wear
 * detection on, in the case and in silent mode.
 */
bool input_allowed(void);

void check_sw0_status(void);
void input_start(struct GlassesState *state);

#endif /* G1_UI_INPUT_H_ */
