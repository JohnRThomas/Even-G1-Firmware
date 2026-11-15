/*
 * Screen refresh thread (screen_dispatch.c).
 */
#ifndef G1_UI_SCREEN_DISPATCH_H_
#define G1_UI_SCREEN_DISPATCH_H_

#include <stdint.h>
#include <zephyr/kernel.h>
#include "system/glasses_state.h"

extern struct k_mutex screen_payload_mutex; /* guards GlassesState.ui */
extern uint8_t screen_switch_busy;          /* head gesture in progress */

void screen_dispatch_init(void); /* before any screen runs: the payload mutex */
void screen_dispatch_start(struct GlassesState *state);

#endif /* G1_UI_SCREEN_DISPATCH_H_ */
