/*
 * Screen task state machine (screen_task.c): which screen runs for the current
 * task, the transitions between them, what a gesture does on each of them, and the
 * message (notification) key handling.
 */
#ifndef G1_UI_SCREEN_TASK_H_
#define G1_UI_SCREEN_TASK_H_

#include <stdint.h>
#include <zephyr/sys/atomic.h>
#include "system/glasses_state.h"

/* GlassesState.display_mode */
#define DISPLAY_MODE_NORMAL 10
#define DISPLAY_MODE_SILENT 12

extern uint8_t msg_busy;
extern uint8_t new_msg_signal_received;
extern atomic_t dashboard_flags;
extern atomic_t close_app_flags;

/* sync_message_signal_to_slave(): the shown message is closed and kept */
#define MSG_SIGNAL_KEEP 4

void notification_keep_shown(void);
void set_msg_timeout_flag(void);
uint8_t take_msg_timeout_flag(void);
int sync_message_signal_to_slave(uint8_t signal);
void handle_msg_touch_key(void);
int screen_task_dispatch(struct GlassesState *state, struct imu_ctx *ctx);
void screen_task_start(struct GlassesState *state);

/*
 * Master: starts the dashboard on both lenses once nothing else is displayed (a G2's
 * RequestDisplayStartUp(1)); it stays until its auto-close time or a double click. Nothing in
 * silent mode or during an update. Any thread.
 */
void dashboard_open(void);
/* Master: silent mode switched on the glasses themselves, with its page on both lenses. */
void silent_mode_toggle(void);
/* Master: an input event (enum input_event, enum input_bar: ui/input.h) for the screen that
 * is up. Input thread. */
void screen_gesture(uint8_t event, uint8_t bar);

#endif /* G1_UI_SCREEN_TASK_H_ */
